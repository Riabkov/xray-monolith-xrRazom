#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_net_level_change.h"   // the two LOAD_LEVEL writers this TU defines
#include "xrr_world_entry.h"        // host-auto re-arm on a fresh net_Spawn
#include "../core/xrr_buf.h"
#include "../core/xrr_id_space.h"  // peer_virgin_frontier_block (Wave 1 lease)
#include "../sync/xrr_possession.h"   // xrr_mint_peer_gear_ids (Wave 2 Stage 1)
#include "../sync/xrr_world_seed.h"   // xrr_send_world_seed
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_destroyable_sync.h"  // xrr_build_static_live_bitset (LOAD_LEVEL block)
#include "../sync/xrr_join_sync.h"    // xrr_send_actor_snapshot (rides behind LOAD_LEVEL)
#include "../player/xrr_player_manager.h"  // peers() lookup + the owed-snapshot mark
#include "Actor.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "Weapon.h"
#include "Level.h"
#include "character_info.h"
#include "ai_object_location.h"
#include "ai_space.h"
#include "script_engine.h"
#include <steam/isteamnetworkingsockets.h>

// ── Level transition RPCs ─────────────────────────────────────────────────────
// Host → peer: tell client which level to load and spawn position.
// These are sent during the join handshake (Phase 4).

// Wave 2 Stage 1 (§4.4 direction flip): the gear bundle still rides LOAD_LEVEL,
// but its per-item key is now a HOST-minted shared id instead of the peer's old
// (meaningless to the host) local object id.
//
// Minting here — before the peer's avatar exists — is deliberate. LOAD_LEVEL is
// the last message that reaches the peer BEFORE its world is built, and the peer
// needs the ids that early: it injects the bundle as offline CSE children of its
// actor inside net_start2, so the actor comes online already carrying its gear
// through the engine's own add_online_impl path (vanilla NPC-loadout mechanism)
// instead of spawning items into a live actor after first update. The ids are
// therefore bare generator reservations for the duration of the peer's level
// load; handle_client_ready materializes the host-side avatar copies at exactly
// those ids once the avatar spawns, and drop_gear_reservations frees them if the
// peer never arrives.
void xrr_level_send_load_level(XrrNetManager* mgr, u64 peer_netid, pcstr level_name,
                               u32 lvid, u32 gvid,
                               float x, float y, float z, pcstr faction,
                               bool with_seed,
                               PeerPlayerData* pd,
                               u8 kind,
                               float health)
{
    XrrWriter w;
    w.w_str(level_name);
    w.w_u32(lvid);
    w.w_u32(gvid);
    w.w_f32(x);
    w.w_f32(y);
    w.w_f32(z);
    w.w_str(faction ? faction : "");
    // XrrLoadKind. Always written right after faction so the peer reads it even
    // when no inventory block follows — which is precisely how the DETACH kind
    // is carried. (Proto 24 wrote a bare bool here; widened to the enum at 62.)
    w.w_u8(kind);

    // Actor health for the join. The host owns it: callers source it from
    // PeerPlayerData::health, fed by PLAYER_STATE's AI_HEALTH at ~17 Hz and
    // persisted in the sidecar, so it is both current and save-durable. The peer
    // seeds it onto its actor's CSE at world-create and the engine applies it in
    // CEntity::net_Spawn, AFTER CEntityAlive::net_Spawn's conditions().reinit()
    // — the same order vanilla uses, which is why nothing needs a deferred
    // re-apply.
    //
    // NOT floored. Zero is meaningful: it is the mark handle_player_died writes,
    // and CEntity::net_Spawn bringing the actor up dead on it is the point — a
    // peer that died does not resurrect by rejoining. Every other value is the
    // peer's real health and travels verbatim.
    //
    // Fixed width and written ahead of the lease, so the bundle-presence test on
    // the reading side ("are there bytes left") is undisturbed and a bundle-less
    // DETACH still carries it.
    w.w_f32(health);

    // Re-key PeerDb to freshly minted shared ids (host-side, synchronous — no
    // wire round-trip). Every bundle entry the peer is about to restore now
    // names the id its avatar copy will hold on the host.
    //
    // Minted BEFORE the lease although it is written after it: both draw the
    // same bounded window, and a window too tight for both must short the lease
    // (the peer then falls back to generator-fresh mints, i.e. merely today's
    // behaviour) rather than drop gear entries, which loses the player's items.
    u32 inv_count = 0;
    if (pd && !pd->inventory.empty())
        inv_count = xrr_mint_peer_gear_ids(peer_netid, *pd);

    // The peer's ID lease (proto 63). Written ahead of the bundle and always
    // present — count 0 when there is none — so the bundle-presence test on the
    // reading side stays "are there bytes left".
    //
    // Must ship from here, not handle_client_ready: net_start2 is where the peer
    // reserves both the lease and the gear-mint block, and a lease that hasn't
    // arrived yet lets the peer's generator resume at its bootstrap tail and
    // squat ids the host just handed out. LOAD_LEVEL is the last message
    // guaranteed to land before net_start2.
    //
    // Not on the DETACH: that one is sent from the world the host is discarding,
    // whose generator is the wrong one to mint against — the same reason the
    // gear bundle is deferred to the alife-load seam.
    xr_vector<u16> lease_ids;
    if (kind != XRR_LOAD_SAVE_LOAD_DETACH)
        xrr::idspace::host_mint_lease_inline(peer_netid, xrr_peer_frontier_block(peer_netid),
                                             2048, lease_ids);
    w.w_u16(static_cast<u16>(lease_ids.size()));
    for (u16 id : lease_ids)
        w.w_u16(id);

    // Static live set: the dead-statics bitset, so the peer sweeps its ghost
    // statics at world-create — before anything goes online and can leave a
    // doomed CObject for the join adopts to collide with. Always present
    // (bit_count 0 when skipped), keeping the bundle test "are there bytes left".
    // Not on the DETACH — unlike the lease's generator reason, this one is world
    // identity: the bitset describes the world the host is DISCARDING, and a
    // sweep only releases, never resurrects. The SAVE_LOAD that follows carries
    // the loaded world's own set.
    {
        xr_vector<u8> live_bits;
        u32 live_count = 0, live_bit_count = 0;
        if (kind != XRR_LOAD_SAVE_LOAD_DETACH)
            live_bit_count = xrr_build_static_live_bitset(live_bits, live_count);
        w.w_u32(live_bit_count);
        w.buf.insert(w.buf.end(), live_bits.begin(), live_bits.end());
    }

    if (inv_count)
    {
        w.w_u32(pd->money);
        w.w_u16(static_cast<u16>(pd->inventory.size()));
        for (const auto& kv : pd->inventory)
        {
            const PeerInventoryItem& item = kv.second;
            // Shared id (§2). u32 on the wire — the field, the PeerDb map key and
            // the sidecar all stay u32; only the meaning changed.
            w.w_u32(item.peer_item_id);
            w.w_str(item.section.c_str());
            w.w_u16(item.count);
            w.w_f32(item.condition);
            w.w_u16(item.ammo_elapsed);
            w.w_u8(item.ammo_type);
            w.w_u8(item.gl_grenades);       // underbarrel GL packed byte
            w.w_u8(item.addon_state);
            w.w_u8(item.slot);
            w.w_u8(item.place);
            w.w_u8(item.remaining_uses);    // v4: CEatableItem uses
            u8 upg_count = item.upgrades.size() < 255 ? static_cast<u8>(item.upgrades.size()) : u8(255);
            w.w_u8(upg_count);
            for (u8 ui = 0; ui < upg_count; ++ui)
                w.w_str(item.upgrades[ui].c_str());
            xrr_write_se_blob_field(w, item.se_data_blob);
        }

        w.w_str(pd->armor_section.c_str());
        w.w_str(pd->weapon_section.c_str());
        w.w_u8(pd->active_slot);
        w.w_str(pd->helmet_section.c_str());

        for (int i = 0; i < 4; ++i)
            w.w_str(pd->quick_slots[i].c_str());
    }

    // World seed: buffered ahead of LOAD_LEVEL on the same reliable stream so
    // the peer's world-create seam has the full set when it builds. The caller
    // decides: only a peer building a fresh world needs it — a cross-level
    // transition's autosave already persists every entry, and a DETACH is sent
    // from the world the host is discarding, whose registry is the wrong one
    // to walk (docs/plans/xrr_seed_transition_skip.md).
    if (with_seed)
        for (const auto& p : mgr->get_player_manager()->peers())
            if (p.netid == peer_netid)
            {
                xrr_send_world_seed(p.conn, peer_netid);
                break;
            }

    mgr->send_rpc_to(peer_netid, XrrMsgType::LOAD_LEVEL, w.buf);

    // The actor-scoped snapshot rides straight behind LOAD_LEVEL, on the same
    // reliable stream, so the peer's hold is armed by the LOAD_LEVEL it follows
    // before the first group message is looked at. Excluded on a DETACH for the
    // seed's reason — that message is sent from the world the host is discarding.
    // Excluded again with no live host actor: XrrJoinSync::actor_pstor collects
    // through Lua db.actor, so the group would go out missing its essentials.
    // That is the save-load bundle, flushed from the alife-load seam before the
    // host's own actor exists; it marks the group owed and handle_client_ready
    // pays it before Phase A instead.
    const char* snapshot_state = "none";
    if (kind != XRR_LOAD_SAVE_LOAD_DETACH)
    {
        if (Actor())
        {
            for (const auto& p : mgr->get_player_manager()->peers())
                if (p.netid == peer_netid)
                {
                    xrr_send_actor_snapshot(p.conn, peer_netid, ai().script_engine().lua());
                    // Settles any debt from an earlier actor-less send (a bundle
                    // followed by a wrong-level redirect), so CLIENT_READY does
                    // not pay for a group that just went out.
                    mgr->get_player_manager()->take_snapshot_owed(peer_netid);
                    snapshot_state = "sent";
                    break;
                }
        }
        else
        {
            mgr->get_player_manager()->mark_snapshot_owed(peer_netid);
            snapshot_state = "owed";
            Msg("[xrRazom] actor snapshot owed to peer %llu (no host actor at send)", peer_netid);
        }
    }

    static const char* kKind[] = { "transition", "save-load", "save-load detach" };
    Msg("[xrRazom] Sent LOAD_LEVEL to peer %llu: level=%s faction=%s inv=%u lease=%u kind=%s seed=%d snapshot=%s",
        peer_netid, level_name, faction ? faction : "", inv_count,
        (u32)lease_ids.size(), kind < 3 ? kKind[kind] : "?", with_seed ? 1 : 0,
        snapshot_state);
    if (pd)
        Msg("[xrRazom] LOAD_LEVEL equip: armor=%s weapon=%s helmet=%s slot=%u qs=[%s][%s][%s][%s]",
            pd->armor_section.c_str(), pd->weapon_section.c_str(), pd->helmet_section.c_str(),
            pd->active_slot,
            pd->quick_slots[0].c_str(), pd->quick_slots[1].c_str(),
            pd->quick_slots[2].c_str(), pd->quick_slots[3].c_str());
}

void xrr_level_send_show_start(XrrNetManager* mgr, u64 peer_netid, pcstr level_name,
                               u32 lvid, u32 gvid,
                               float x, float y, float z, u8 game_mode_flags, u8 eco_tier)
{
    XrrWriter w;
    w.w_str(level_name);
    w.w_u32(lvid);
    w.w_u32(gvid);
    w.w_f32(x);
    w.w_f32(y);
    w.w_f32(z);
    w.w_u8(game_mode_flags);
    w.w_u8(eco_tier);
    mgr->send_rpc_to(peer_netid, XrrMsgType::SHOW_START, w.buf);
    Msg("[xrRazom] Sent SHOW_START to peer %llu: level=%s game_mode_flags=0x%02X eco_tier=%u",
        peer_netid, level_name, game_mode_flags, eco_tier);
}

void XrrNetManager::send_client_ready(pcstr visual, pcstr faction,
                                      float x, float y, float z, u32 lvid, u32 gvid)
{
    if (!m_link.is_peer_connected()) return;

    // Get current weapon info for initial sync
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    xr_string weapon_section;
    u8 active_slot = 0;

    if (actor)
    {
        active_slot = static_cast<u8>(actor->inventory().GetActiveSlot());
        CInventoryItem* active_item = actor->inventory().ActiveItem();
        if (active_item)
            weapon_section = active_item->object().cNameSect().c_str();
    }

    CInventoryOwner* inv_owner = smart_cast<CInventoryOwner*>(actor);

    XrrWriter w;
    w.w_u64(get_my_snetid());
    w.w_str(visual  ? visual  : "");
    w.w_str(faction ? faction : "");
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(lvid);
    w.w_u32(gvid);
    w.w_str(weapon_section.c_str());
    w.w_u8(active_slot);
    w.w_s32(inv_owner ? inv_owner->Reputation() : 0);
    w.w_s32(inv_owner ? inv_owner->Rank()       : 0);
    // Shared ID space (Wave 1): virgin frontier — the block above which this
    // peer's generator has never allocated. Host mints the ID lease above it.
    // Known here because CLIENT_READY always follows the world bootstrap.
    w.w_u16(static_cast<u16>(xrr::idspace::peer_virgin_frontier_block()));
    send_to_host_reliable(XrrMsgType::CLIENT_READY, w.buf);
    Msg("[xrRazom] ClientReady sent: visual=%s faction=%s pos=(%.1f,%.1f,%.1f) lvid=%u gvid=%u weapon=%s slot=%u",
        visual, faction, x, y, z, lvid, gvid, weapon_section.c_str(), active_slot);
}

void XrrNetManager::on_local_actor_net_spawned()
{
    // Re-arm the host auto-start decision window for this fresh world-entry. Fires
    // for every local-player net_Spawn (new game, save load, level transition) —
    // the legitimate points at which auto-host should be re-evaluated — but NOT on
    // a mid-game disconnect (end_session leaves the existing actor in place, no
    // net_Spawn), so a peer that just left a session no longer re-hosts on 27015 and
    // blocks its own reconnect. Runs before the not-connected early return below so
    // it also re-arms a fresh solo/host actor.
    xrr_world_entry().rearm_host_auto();

    if (!m_link.is_peer_connected())  return;  // solo or host — nothing to send

    if (m_pending_join.has())
    {
        // Normally the pending target's own net_Spawn is the one that reports.
        // The exception: we spawned in fake_start with the target still armed,
        // which means xrr_override_actor_level never applied it (design doc
        // §1.3). Staying silent here is what strands the peer forever — report
        // instead and let the host's CLIENT_READY level check redirect us.
        const bool stranded_in_fake_start =
            g_pGameLevel
            && 0 == xr_strcmp("fake_start", Level().name().c_str())
            && 0 != xr_strcmp("fake_start", m_pending_join.level.c_str());
        if (!stranded_in_fake_start) return;
        Msg("! [xrRazom] actor spawned on fake_start with pending join to '%s' — "
            "override failed, sending CLIENT_READY for redirect", m_pending_join.level.c_str());
    }

    CActor* actor = Actor();
    if (!actor) return;

    pcstr      visual_pc  = actor->cNameVisual().c_str();
    shared_str fac_id     = actor->CharacterInfo().Community().id();
    pcstr      faction_pc = (fac_id.size() > 0) ? *fac_id : "stalker";
    const Fvector& pos    = actor->Position();
    u32 lvid              = actor->ai_location().level_vertex_id();
    u32 gvid              = static_cast<u32>(actor->ai_location().game_vertex_id());

    send_client_ready(visual_pc ? visual_pc : "", faction_pc,
                      pos.x, pos.y, pos.z, lvid, gvid);

    Msg("[xrRazom] on_local_actor_net_spawned: CLIENT_READY sent  game_loaded=%d  auto_rejoin=%d",
        (int)m_game_loaded, (int)xrr_world_entry().auto_rejoin_pending());
}
