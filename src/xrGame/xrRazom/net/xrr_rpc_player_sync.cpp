#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../mirror/xrr_mirror_helpers.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../player/xrr_peer_avatar.h"
#include "../player/xrr_player_sync.h"  // xrr_player_sync_send_full, xrr_player_inventory_send_now
#include "../core/xrr_lua_call.h"
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_tag_sync.h"
#include "../sync/xrr_chat.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_container_sync.h"  // xrr_spawn_item_with_snapshot, xrr_defer_item_props
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_possession.h"      // avatar-held item destroy / mutate
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_wounded.h"         // xrr_wounded_observe (XRR_MSTATE_WOUNDED)
#include "../ai/xrr_ai_flags.h"
#include "GameObject.h"
#include "Actor.h"
#include "actor_defs.h"                 // mcClimb
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "Level.h"
#include "ai_object_location.h"
#include "Inventory.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "level_graph.h"
#include "xrServer_Objects_ALife_Items.h"
#include <steam/isteamnetworkingsockets.h>

// ── Player-sync RPC handlers (PLAYER_STATE, PLAYER_EQUIPPED, etc.) ───────────
// Extracted from xrr_dispatch_player_sync_msg switch cases.

// ── helpers ──────────────────────────────────────────────────────────────────

static void relay_reliable_to_others(XrrNetManager* mgr, HSteamNetConnection sender,
                                     const xr_vector<u8>& raw)
{
    mgr->relay_raw_reliable_except(sender, raw);
}

// One-way lag estimate from the GNS connection ping (round-trip / 2), clamped.
// Used to size the avatar's CrPr prediction steps.
static u32 gns_lag_ms(HSteamNetConnection sender)
{
    SteamNetConnectionRealTimeStatus_t status{};
    if (SteamNetworkingSockets()->GetConnectionRealTimeStatus(sender, &status, 0, nullptr) == k_EResultOK
        && status.m_nPing > 0)
    {
        int ping = status.m_nPing;
        if (ping > 400) ping = 400;
        return u32(ping) / 2u;
    }
    return 0;
}

// Sender netid → this process's live CObject for that player's avatar.
static CObject* resolve_dummy_object(XrrNetManager* mgr, u64 sender_netid, const char* tag)
{
    // One lookup for both sides: the host registers its proxy as (proxy_id,
    // proxy_id) and the peer's avatar mirror adopts that same id (wave 5), so
    // the netid→client map is the answer everywhere.
    const u16 client_id = mgr->player_dummy_client_id(sender_netid);
    if (client_id == u16(-1))
    {
        Msg("![xrRazom][player-sync] %s: no avatar for peer=%llu", tag, sender_netid);
        return nullptr;
    }

    return Level().Objects.net_Find(client_id);
}

// ── PLAYER_STATE ─────────────────────────────────────────────────────────────

// Common PLAYER_STATE epilogue: host relay + PeerDb capture, and the peer's
// one-shot initial full-state reply to the host.
static void finish_player_state(XrrNetManager* mgr, HSteamNetConnection sender,
                                const xr_vector<u8>& raw, u64 sender_netid,
                                u16 mask, const Fvector& pos, float body_yaw,
                                float torso_yaw, float health, float radiation)
{
    if (mgr->is_host())
    {
        mgr->relay_player_state_to_all_except(sender, raw);

        xr_string nick = mgr->get_player_manager()->peer_nickname(sender_netid);
        mgr->peer_db().capture_player_state(nick.c_str(), mask,
            pos, body_yaw, torso_yaw, health, radiation);
    }

    // Peer-side: on first PLAYER_STATE received from host, send our own
    // full state back reliably. Defer while inventory restore is pending —
    // sending now would report empty equipment and wipe the host's PeerDb.
    if (!mgr->is_host() && !mgr->m_player_sync.sent_initial_full_to_host)
    {
        if (!mgr->has_pending_restore())
        {
            mgr->m_player_sync.sent_initial_full_to_host = true;
            xrr_player_sync_send_full(mgr, /*to_netid (unused on peer)*/ 0);
        }
    }
}

static void handle_player_state(XrrReader& rd, HSteamNetConnection sender,
                                const xr_vector<u8>& raw)
{
    u64 sender_netid = rd.r_u64();
    u16 mask = rd.r_u16();

    Fvector pos{ 0, 0, 0 };
    Fvector vel{ 0, 0, 0 };
    float body_yaw = 0, torso_yaw = 0, torso_pitch = 0, torso_roll = 0;
    float health = 0, radiation = 0;
    u8 flags = 0, slot = 0, vtier = 0;
    u32 mstate = 0;
    u8 weapon_state = 0, weapon_substate = 0;
    bool have_vel = false;

    // PLAYER_PHYS slice.
    Fvector     phys_lin_vel { 0, 0, 0 };
    Fquaternion phys_quat;   phys_quat.x = phys_quat.y = phys_quat.z = 0.f; phys_quat.w = 1.f;
    bool        have_phys = false;

    if (mask & AI_POS)
    {
        pos.x = rd.r_f32();
        pos.y = rd.r_f32();
        pos.z = rd.r_f32();
    }
    if (mask & AI_YAW)
        body_yaw = rd.r_f32();
    if (mask & AI_AIM)
    {
        torso_yaw = rd.r_f32();
        torso_pitch = rd.r_f32();
    }
    if (mask & AI_HEALTH)
        health = rd.r_f32();
    if (mask & AI_FLAGS)
    {
        flags  = rd.r_u8();
        slot   = rd.r_u8();
        vtier  = rd.r_u8();
        mstate = rd.r_u32();   // PLAYER_STATE-only slice extension (see AiStateMask::AI_FLAGS)
    }
    if (mask & AI_WEAPON_STATE)
    {
        weapon_state    = rd.r_u8();
        weapon_substate = rd.r_u8();
    }
    if (mask & PLAYER_RADIATION)
        radiation = rd.r_f32();
    if (mask & PLAYER_LEAN)
        torso_roll = rd.r_f32();
    // PLAYER_SHOTS retired from PLAYER_STATE — player fire is on the reliable
    // ACTOR_SHOTS channel now (handle_actor_shots). Nothing to read here.
    if (mask & PLAYER_VEL)
    {
        vel.x = rd.r_f32();
        vel.y = rd.r_f32();
        vel.z = rd.r_f32();
        have_vel = true;
    }
    if (mask & PLAYER_PHYS)
    {
        phys_lin_vel.x  = rd.r_f32(); phys_lin_vel.y  = rd.r_f32(); phys_lin_vel.z  = rd.r_f32();
        phys_quat.x     = rd.r_f32(); phys_quat.y     = rd.r_f32();
        phys_quat.z     = rd.r_f32(); phys_quat.w     = rd.r_f32();
        have_phys = true;
    }
    (void)vtier;          // parsed for wire-format symmetry only — not read by the avatar
    (void)radiation;      // not yet applied to the avatar — sync wire-format only

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    // Wounded is absolute state on this stream. Recorded BEFORE the avatar
    // lookup below, which fails while that player's mirror spawn is still
    // queued — the ordering that made the old ENTER-edge push lose the race on
    // join. The party HUD and rescue targeting read this set; the crawl clip
    // reads the mstate bit straight out of g_SetAnimation's own argument.
    if (mask & AI_FLAGS)
        xrr_wounded_observe(sender_netid, (mstate & XRR_MSTATE_WOUNDED) != 0);

    // CXrrPeerAvatar consumes the delta through the native remote-actor
    // pipeline (NET/NET_A → interpolation → g_SetAnimation). The flags byte
    // drives safemode + zoom natively (m_bSafemode / IsZoomed — the exact
    // inputs g_SetAnimation reads).
    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(mgr, sender_netid, "PLAYER_STATE"));
    if (!avatar || !avatar->g_Alive()) return;

    avatar->apply_player_state(mask, pos, body_yaw, torso_yaw, torso_pitch,
                               torso_roll, health, mstate, flags, slot,
                               have_vel, vel,
                               have_phys, phys_quat, phys_lin_vel,
                               gns_lag_ms(sender));
    // Reload puppet: hold the sender's eReload + substate so multi-phase
    // reloads match the real reload's length.
    if (mask & AI_WEAPON_STATE)
        avatar->apply_weapon_state(weapon_state, weapon_substate);
    finish_player_state(mgr, sender, raw, sender_netid, mask, pos, body_yaw,
                        torso_yaw, health, radiation);
}

// ── PLAYER_EQUIPPED ──────────────────────────────────────────────────────────

static void handle_player_equipped(XrrReader& rd, HSteamNetConnection sender,
                                   const xr_vector<u8>& raw)
{
    u64        sender_netid    = rd.r_u64();
    XrrStrView visual_sv       = rd.r_str();
    XrrStrView armor_sv        = rd.r_str();
    XrrStrView weapon_sv       = rd.r_str();
    u8         active_slot     = rd.r_u8();
    u8         addon_state     = rd.r_u8();
    XrrStrView detector_sv     = rd.r_str();
    u8         fire_mode_index = rd.r_u8();
    u8         gl_mode         = rd.r_u8();
    u8         torch_on        = rd.r_u8();
    XrrStrView torch_sv        = rd.r_str();

    u32 peer_money = 0;
    if (rd.end - rd.p >= 4)
        peer_money = rd.r_u32();

    xr_string helmet;
    if (rd.good())
    {
        XrrStrView helmet_sv = rd.r_str();
        helmet.assign(helmet_sv.ptr, helmet_sv.len);
    }

    // §0.2: the sender's id for the equipped item.
    // Absent → 0xFFFF → section binding, exactly as before.
    u16 weapon_item_id = u16(-1);
    if (rd.good() && rd.end - rd.p >= 2)
        weapon_item_id = rd.r_u16();

    xr_string visual  (visual_sv.ptr,    visual_sv.len);
    xr_string armor   (armor_sv.ptr,     armor_sv.len);
    xr_string weapon  (weapon_sv.ptr,    weapon_sv.len);
    xr_string detector(detector_sv.ptr,  detector_sv.len);
    xr_string torch_sec(torch_sv.ptr,    torch_sv.len);

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    // Outfit section retained per netid on every side (host + fan-out
    // receivers) — feeds the party-HUD portrait (GetPeerOutfitAt).
    mgr->set_player_dummy_armor(sender_netid, armor.c_str());

    u16 client_id = mgr->player_dummy_client_id(sender_netid);
    if (client_id != u16(-1))
    {
        if (CObject* obj = Level().Objects.net_Find(client_id))
        {
            // This message supersedes any deferral queued while the avatar was
            // still offline — drop it, or the setup drain (which runs after RPC
            // dispatch in the same tick) replays the older snapshot on top.
            mgr->mirrors().clear_deferred_equipped(sender_netid);

            // Visual + active weapon/addons + fire/GL mode + detector/binoc/PDA
            // (mesh attach + PDA device pose) + mirror head torch.
            if (CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(obj))
                avatar->apply_equipped(visual.c_str(), weapon.c_str(),
                                       active_slot, addon_state,
                                       fire_mode_index, gl_mode,
                                       detector.c_str(),
                                       torch_sec.c_str(), torch_on,
                                       weapon_item_id);
            else
                Msg("![xrRazom] PLAYER_EQUIPPED: id %u (peer %llu) resolved to non-avatar '%s' — dropped",
                    client_id, sender_netid, obj->cNameSect().c_str());
        }
        else
        {
            mgr->mirrors().defer_player_equipped(sender_netid,
                visual.c_str(), weapon.c_str(), active_slot,
                torch_sec.c_str(), torch_on, detector.c_str(),
                addon_state, fire_mode_index, gl_mode, weapon_item_id);
        }
    }
    else if (!mgr->is_host())
    {
        mgr->mirrors().defer_player_equipped(sender_netid,
            visual.c_str(), weapon.c_str(), active_slot,
            torch_sec.c_str(), torch_on, detector.c_str(),
            addon_state, fire_mode_index, gl_mode, weapon_item_id);
    }

    if (mgr->is_host())
    {
        relay_reliable_to_others(mgr, sender, raw);

        xr_string nick = mgr->get_player_manager()->peer_nickname(sender_netid);
        mgr->peer_db().capture_player_equipped(nick.c_str(),
            visual.c_str(), armor.c_str(), helmet.c_str(),
            detector.c_str(), torch_sec.c_str(), weapon.c_str(),
            active_slot, addon_state, static_cast<s8>(fire_mode_index),
            gl_mode, peer_money);
    }
}

// ── PLAYER_GRENADE_THROW ─────────────────────────────────────────────────────
//
// Wire (always): u64 sender_netid + u32 grenade_id + str section +
//                f32×3 origin + f32×3 velocity.
//
// Semantics of grenade_id depends on direction:
//   peer → host         : vestigial (the thrower's own in-hand fake, already
//                         destroyed by CMissile::Throw — the host must not read
//                         meaning into it beyond overwriting it).
//   host → all peers    : host-canonical id (host rewrites the field before relay).
//
// The host is the only minter: it spawns the flying missile and relays the
// re-stamped packet to EVERY peer, the originator included. One entity per
// machine, all wearing the host's id — the thrower is just another receiver.

static void handle_player_grenade_throw(XrrReader& rd, HSteamNetConnection sender,
                                        const xr_vector<u8>& raw)
{
    u64        sender_netid = rd.r_u64();
    u32        grenade_id   = rd.r_u32();
    XrrStrView section      = rd.r_str();
    float ox = rd.r_f32(), oy = rd.r_f32(), oz = rd.r_f32();
    float vx = rd.r_f32(), vy = rd.r_f32(), vz = rd.r_f32();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    char sec_buf[128];
    xrr_copy_strview(sec_buf, section);

    const Fvector origin{ox, oy, oz};
    const Fvector velocity{vx, vy, vz};

    if (!mgr->is_host() && sender_netid == mgr->get_my_snetid())
    {
        // Our own throw, relayed back. There is no avatar of ourselves to
        // resolve, and no pose to drive — the swing already played locally.
        // Everything else is the ordinary receiving-peer path: adopt the host
        // id in the drain and launch from it.
        CGameObject* me = smart_cast<CGameObject*>(Level().CurrentEntity());
        if (!me) return;

        PendingPeerGrenade e;
        e.section         = sec_buf;
        e.pos             = origin;
        e.vel             = velocity;
        e.lvid            = me->ai_location().level_vertex_id();
        e.gvid            = me->ai_location().game_vertex_id();
        e.entity_id       = 0;
        e.initiator_id    = me->ID();
        e.host_grenade_id = grenade_id;
        e.deadline_ms     = 0;
        mgr->mirrors().enqueue_grenade(std::move(e));
        return;
    }

    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(mgr, sender_netid, "PLAYER_GRENADE_THROW"));
    if (!avatar) return;

    if (!mgr->is_host())
    {
        // Peer receiving relayed payload: grenade_id IS the host's canonical id,
        // adopted by the drain so PHYS_STATE_BULK and TELE_GRAB land by identity.
        avatar->apply_grenade_throw(sec_buf, grenade_id, origin, velocity);
        return;
    }

    // ── Host path ──────────────────────────────────────────────────────────
    // The inbound grenade_id is vestigial — the originator destroyed its in-hand
    // fake instead of launching it.  Spawn the one authoritative missile
    // synchronously so we know its id for the relay re-stamp.  Enqueue a
    // Phase-2-only PendingPeerGrenade so the drain activates the physics shell
    // once net_Find resolves the new entity.  Throw animation drives
    // independently via the native missile-state pose.

    avatar->drive_throw_pose(sec_buf);

    // Both failures below cost the thrower its missile outright: it already
    // destroyed the in-hand fake, and under limited bolts CBolt::State(eThrowEnd)
    // has consumed the inventory bolt too. Nothing retries, so the only trace
    // this can leave is a line naming the throw.
    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a)
    {
        Msg("![xrRazom][grenade] throw by peer %llu (%s) dropped — no a-life; the "
            "thrower's missile is lost", sender_netid, sec_buf);
        return;
    }

    CSE_Abstract* se = a->spawn_item(sec_buf, origin,
                                     avatar->ai_location().level_vertex_id(),
                                     avatar->ai_location().game_vertex_id(),
                                     u16(-1), true);
    if (!se)
    {
        Msg("![xrRazom][grenade] spawn(%s) failed for peer %llu — the thrower's "
            "missile is lost", sec_buf, sender_netid);
        return;
    }

    const u32 host_grenade_id = se->ID;
    // Spawn-only: the relay below IS this item's announcement, so its automatic
    // ITEM_SPAWN must not double it — but peers know the missile, and a bolt
    // picked back up inside the window still owes them its ITEM_MOVE.
    xrr_suppress_world_item(se->ID, 0, /*spawn_only=*/true);

    // Vanilla's thrown missile is flCanSave FALSE (spawn_fake_missile), and this
    // twin stands in for it. Without the clear, a host autosave inside the ~45 s
    // destroy_time window persists a bolt vanilla would have dropped, and it
    // resurrects on load holding an id nothing owns. Same exclusion the drain's
    // peer-side spawn applies.
    if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    // Force the alife entity online so the CObject materialises and drain
    // Phase 2 can finish in the next tick instead of waiting on the alife
    // update scheduler.  Same pattern as world-items drop spawn.
    if (CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
        if (!dyn->m_bOnline)
            a->add_online(dyn, true);

    // Phase-2-only drain entry: entity_id pre-filled so drain skips spawn and
    // jumps straight to peer_activate_throw once the CObject comes online.
    // host_grenade_id == 0 because on host the canonical id IS the local id —
    // there is nothing to adopt.
    PendingPeerGrenade e;
    e.section         = sec_buf;
    e.pos             = origin;
    e.vel             = velocity;
    e.lvid            = avatar->ai_location().level_vertex_id();
    e.gvid            = avatar->ai_location().game_vertex_id();
    e.entity_id       = u16(host_grenade_id);
    e.initiator_id    = avatar->ID();
    e.host_grenade_id = 0;
    e.deadline_ms     = Device.dwTimeGlobal + 500u;
    mgr->mirrors().enqueue_grenade(std::move(e));

    // Re-stamp the payload's grenade_id field with the host's id, then relay to
    // ALL peers — the originator included, since it holds no missile of its own
    // and learns the throw from this message like everyone else.  raw layout:
    //   [type:u8][netid:u64][grenade_id:u32][...]
    {
        xr_vector<u8> relay = raw;
        if (relay.size() >= 1 + 8 + 4)
        {
            u8* p = relay.data() + 1 + 8;
            p[0] = u8((host_grenade_id      ) & 0xFF);
            p[1] = u8((host_grenade_id >>  8) & 0xFF);
            p[2] = u8((host_grenade_id >> 16) & 0xFF);
            p[3] = u8((host_grenade_id >> 24) & 0xFF);
        }
        // Excluding a connection that matches nobody reaches every peer, the
        // originator included, in one pass over the already-stamped packet.
        mgr->relay_raw_reliable_except(k_HSteamNetConnection_Invalid, relay);
    }
    // mark_interesting deferred to drain Phase 2 — at this point spawn_item has
    // created the alife record but the CObject hasn't materialized yet (alife
    // update brings it online on a later tick).  mark_interesting'ing now would
    // immediately get erased by the on_host_tick broadcast loop because
    // net_Find returns nullptr.  Drain Phase 2 runs after the CObject is
    // online + shell active, the correct moment to begin tracking.
}

// ── PLAYER_DIED ──────────────────────────────────────────────────────────────

static void handle_player_died(XrrReader& rd, HSteamNetConnection sender,
                               const xr_vector<u8>& raw)
{
    u64 sender_netid = rd.r_u64();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    if (mgr->is_host())
    {
        // Death is the one health edge PLAYER_STATE cannot carry: the sender
        // fires this message and then STOPS the state stream
        // (xrr_player_sync_update's !is_alive arm), so the last AI_HEALTH the
        // host ever saw is the tick before the killing blow. Without this the
        // stored health stays at that pre-death value and the peer resurrects
        // at it on the next join. Zero is the mark, and it is not floored on
        // the way out — the peer seeds it onto its actor's CSE and comes back
        // dead.
        const xr_string nick = mgr->get_player_manager()->peer_nickname(sender_netid);
        if (PeerPlayerData* pd = mgr->peer_db().find(nick.c_str()))
            pd->health = 0.f;
    }

    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(mgr, sender_netid, "PLAYER_DIED"));
    if (!avatar) return;
    avatar->apply_death();

    if (mgr->is_host())
        mgr->relay_player_state_to_all_except(sender, raw);
}

// ── PLAYER_ITEM_DROP ─────────────────────────────────────────────────────────
// A drop is a possession change, not a spawn. The u32 key is the SHARED id
// (§2) and picks one of two arms: the avatar already holds the entity (join
// gear, or an item this peer picked up off the ground) → refresh it from the
// snapshot (§4.5, mandatory on every transfer out) and transfer it to the
// world, id unchanged; or no entity yet — the peer minted this item itself
// from its lease pool (bolt, craft, container/trade acquisitions) → the id is
// a bare host reservation, so promote it into a real entity (§1.4). The
// snapshot still carries everything the CSE needs (addons/upgrades/ammo/
// se_object blob) — refresh payload for the first arm, spawn payload for the
// second.
//
// ITEM_SPAWN to the OTHER peers is not sent from here: the transfer arm gets
// it from the reject hook (xrServer_process_event_reject.cpp:79 →
// xrr_on_world_item_reject) and the promotion arm from the online hook
// (xrr_on_world_item_online). Both consume the sender-scoped suppression
// entry registered below to exclude the dropper, who already has the item
// locally.

void xrr_handle_player_item_drop(XrrReader& rd, HSteamNetConnection sender)
{
    float x = rd.r_f32(), y = rd.r_f32(), z = rd.r_f32();
    u32   lvid      = rd.r_u32();
    u16   gvid      = rd.r_u16();
    u32   shared_id = rd.r_u32();
    if (!rd.good()) return;

    XrrItemSnapshot snap;
    if (!snap.read(rd) || snap.section.empty()) return;

    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !ai().get_alife()) return;

    Fvector   pos{x, y, z};
    const u16 item_id = (shared_id <= 0xFFFFu) ? static_cast<u16>(shared_id) : u16(-1);

    const u64 netid     = mgr->get_player_manager()->netid_by_conn(sender);
    const u32 avatar_h  = netid ? mgr->player_dummy_host_id(netid) : 0;
    const u16 avatar_id = avatar_h ? static_cast<u16>(avatar_h) : u16(-1);

    // ── Arm 1: transfer the avatar-held entity out ──────────────────────────
    if (item_id != u16(-1) && avatar_id != u16(-1)
        && xrr_avatar_holds_item(avatar_id, item_id, snap.section.c_str()))
    {
        xrr_suppress_world_item(item_id, static_cast<u32>(sender));
        if (xrr_transfer_item(item_id, u16(-1), &pos, &snap, lvid, gvid))
            return;
        // Nothing was moved, so nothing will consume the suppression entry and
        // no SPAWN goes out. The ITEM_INTENT REMOVE right behind this message
        // then finds the item still parented to the avatar and destroys it —
        // consistent with the peer (which no longer has it), but the dropper's
        // own local copy is left untracked, exactly like the renumber case below.
        Msg("![xrRazom][possess] drop: %s(%u) is held by avatar %u but the transfer failed — "
            "the paired REMOVE will destroy it and the dropper keeps an untracked copy",
            snap.section.c_str(), item_id, avatar_id);
        return;
    }

    // ── Arm 2: promote the peer's own id into a world entity ────────────────
    // Falls back internally (loud) when the id is neither leased nor free.
    if (item_id == u16(-1)) return;
    CSE_Abstract* se = xrr_promote_leased_id(item_id, snap, pos, lvid, gvid);
    if (!se) return;

    // The deferred apply covers the client-only fields (remaining_uses, GL
    // round) and re-applies the se_object blob (parts/PDA-info/…) to the CSE.
    xrr_defer_item_props(se->ID, snap);

    if (se->ID == item_id)
    {
        // Identity held — the dropper's own item IS this entity, so it must not
        // receive the spawn echo.
        xrr_suppress_world_item(static_cast<u16>(se->ID), static_cast<u32>(sender));
        return;
    }

    // §1.4's "the peer re-learns the id via the transfer echo" case failed: the
    // id could not be preserved, so the dropper's local copy is now a phantom
    // nothing can reach. Retire it explicitly and leave the standing
    // ITEM_SPAWN unsuppressed, so the dropper re-adopts the host's id as an
    // ordinary ground mirror. The RETIRE goes out now, the SPAWN when the
    // entity onlines, so they arrive in that order — this is ITEM_REMOVE's one
    // targeted cause, the dropper's copy really must die, unlike a pickup,
    // which is now a MOVE.
    XrrWriter rm;
    rm.w_u16(item_id);
    rm.w_u8(XRR_ITEM_REMOVE_RETIRE);
    XrrRpcDispatcher::send_reliable(sender, XrrMsgType::ITEM_REMOVE, rm.buf);
    Msg("![xrRazom][possess] drop: id %u could not be preserved (now %u) — dropper told to "
        "retire its local %s and re-adopt the host's id", item_id, se->ID, snap.section.c_str());
}

// ── ITEM_INTENT op TAKE_GROUND ───────────────────────────────────────────────
// A pickup is a possession change. The u32 key is the SHARED id — the peer
// sends its own object id, which (post-adoption) IS the host's id for an item
// it dropped earlier.
//
// The intent is ROUTED (4b): it leaves the peer's SendPickUpEvent seam before
// any local take, the peer's world does not change, and the dest-self
// ITEM_MOVE this handler's transfer states is the picker's take. Every
// refusal below therefore refuses for EVERYONE — nothing is destroyed to
// "match" a local take, because there isn't one. The named id is answered by
// that id alone: a named id the host doesn't have means "not my entity",
// never "go find something that looks like it" — there is no fuzzy
// section+distance fallback any more. shared_id == 0 is unreachable from any
// build the handshake admits, so it can only mean a bug, and the tripwire
// below names it.

void xrr_handle_player_item_pickup(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView section_sv = rd.r_str();
    float x = rd.r_f32(), y = rd.r_f32(), z = rd.r_f32();
    u32 shared_id = rd.r_u32();
    if (!rd.good()) return;

    auto* mgr = XrrNetManager::get();
    // objects() is protected on the non-const simulator — every lookup here goes
    // through the const accessor (see the alife-lookup rule in the bridge notes).
    const CALifeSimulator* alife = ai().get_alife();
    if (!mgr || !mgr->is_host() || !alife) return;

    char sec_buf[128];
    xrr_copy_strview(sec_buf, section_sv);

    const u64 netid    = mgr->get_player_manager()->netid_by_conn(sender);
    const u32 avatar_h = netid ? mgr->player_dummy_host_id(netid) : 0;

    if (shared_id == 0 || shared_id > 0xFFFFu)
    {
        // Retired fuzzy-arm key. Unreachable from any build the handshake
        // admits — see the header comment.
        Msg("![xrRazom][possess] pickup: key %u (%s) is not a shared id — fuzzy arm "
            "retired, ignored", shared_id, sec_buf);
        return;
    }

    // The intent leaves the peer's SendPickUpEvent seam BEFORE any local take,
    // so everything arriving here is a real ground pickup and every failure
    // class below is worth naming.
    CSE_Abstract* se = alife->objects().object(static_cast<u16>(shared_id), true);
    if (!se)
    {
        // A thrown missile is the fake missile — spawned straight onto the
        // server by spawn_fake_missile, never registered in alife — and the
        // host's own thrown bolt is retrievable for ~45 s. Resolve it the way
        // vanilla's pickup did, through the server entity, which is what
        // GE_OWNERSHIP validates against anyway.
        se = xrr_server_entity(static_cast<u16>(shared_id));
    }
    if (!se)
    {
        // Divergence-adjacent: an id the host never had. Nothing moves, and the
        // item stays unpickable on that peer — so this line must stay loud.
        Msg("![xrRazom][possess] pickup: id %u (%s) names nothing here — refused",
            shared_id, sec_buf);
        return;
    }
    if (se->ID_Parent != u16(-1))
    {
        // An earlier intent won it. The winner's ITEM_MOVE already reached the
        // loser, so contention gets a counter, not a corrective.
        xrr_note_possession_contended("ground-pickup", static_cast<u16>(shared_id),
                                      se->s_name.c_str(), u16(-1), se->ID_Parent);
        return;
    }

    // Same guards try_link_existing_world_item uses: item class + section match.
    if (!smart_cast<CSE_ALifeItem*>(se)
        || xr_strcmp(se->s_name.c_str(), sec_buf) != 0)
    {
        Msg("![xrRazom][possess] pickup: shared id %u is %s on the host, peer says %s — "
            "id collision, ignored", shared_id, se->s_name.c_str(), sec_buf);
        return;
    }
    CSE_ALifeDynamicObject* best = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (!best) return;

    // Colocation. id + class + section can all agree by ACCIDENT — a peer wires
    // its LOCAL id, and its bootstrap loadout sits on numbers the host handed to
    // unrelated entities — and such a collision reaching the transfer below
    // would move an unrelated host item into the sender's avatar. A genuine
    // pickup is always colocated, so the radius only has to reject gross
    // mismatches, not adjudicate near-ties.
    //
    // The live object is resolved unconditionally: m_bOnline is meaningless on
    // an entity alife never held (the fake missile), and its o_Position is the
    // throw origin, metres from where the bolt came to rest.
    CObject* live = Level().Objects.net_Find(static_cast<u16>(best->ID));
    {
        constexpr float NAMED_ID_MATCH_DIST_SQ = 16.f * 16.f;
        Fvector host_pos = live ? live->Position() : best->o_Position;
        const Fvector pickup_pos{x, y, z};
        const float   d2 = pickup_pos.distance_to_sqr(host_pos);
        if (d2 > NAMED_ID_MATCH_DIST_SQ)
        {
            Msg("![xrRazom][possess] pickup: shared id %u (%s) sits %.0f m from the "
                "peer's pickup point — id collision, ignored",
                shared_id, sec_buf, _sqrt(d2));
            return;
        }
    }

    // No sender exclusion: the picker predicted nothing, so the ITEM_MOVE the
    // ownership seam states IS its take.
    //
    // `live` stands beside m_bOnline because it states the real precondition:
    // Process_event_ownership validates both ends against live client objects
    // (is_object_valid_on_svclient), and a non-registry entity has no online
    // flag to consult. Failing it is a REFUSAL, never a destroy — the picker's
    // feel-deny expires and it retries.
    if (avatar_h != 0 && (best->m_bOnline || live))
    {
        const u16 item_id = static_cast<u16>(best->ID);
        if (xrr_transfer_item(item_id, static_cast<u16>(avatar_h), nullptr, nullptr))
        {
            // A reparent fires no engine take callback, so id-trackers (the
            // aged-item GC, spawned-artefact tables) would keep the id forever.
            // Lua fans this out on xrRazom's own xrr_on_peer_item_take rather
            // than a vanilla take contract — each of those describes an NPC or
            // the local player, and this taker is neither.
            lua_pushnumber(L, avatar_h);
            lua_pushnumber(L, item_id);
            if (!xrr_lua_call_safe(L, "xrr_host_on_peer_item_take", 2))
                Msg("![xrRazom][possess] pickup: xrr_host_on_peer_item_take missing — "
                    "%s(%u) taken with no take callback", best->s_name.c_str(), item_id);
            return;
        }
    }

    Msg("![xrRazom][possess] pickup: %s(%u) not transferable (avatar=%u online=%d live=%d) — "
        "REFUSED, nothing moved anywhere", best->s_name.c_str(), best->ID,
        avatar_h, best->m_bOnline ? 1 : 0, live ? 1 : 0);
}

// ── PLAYER_INVENTORY ─────────────────────────────────────────────────────────

static void handle_player_inventory(XrrReader& rd, HSteamNetConnection sender)
{
    u32 money      = rd.r_u32();
    u16 item_count = rd.r_u16();
    xr_vector<PeerInventoryItem> items;
    items.reserve(item_count);
    for (u16 i = 0; i < item_count && rd.good(); ++i)
    {
        PeerInventoryItem item;
        item.peer_item_id = rd.r_u32();   // v4: peer-side CGameObject::ID()
        XrrStrView sec = rd.r_str();
        item.section.assign(sec.ptr, sec.len);
        item.count          = rd.r_u16();
        item.condition      = rd.r_f32();
        item.ammo_elapsed   = rd.r_u16();
        item.ammo_type      = rd.r_u8();
        item.gl_grenades    = rd.r_u8();  // underbarrel GL packed byte
        item.addon_state    = rd.r_u8();
        item.slot           = rd.r_u8();
        item.place          = rd.r_u8();
        item.remaining_uses = rd.r_u8();  // v4
        u8 upg_count = rd.good() ? rd.r_u8() : 0;
        for (u8 ui = 0; ui < upg_count && rd.good(); ++ui)
        {
            XrrStrView sv = rd.r_str();
            item.upgrades.emplace_back(sv.ptr, sv.len);
        }
        xrr_read_se_blob_field(rd, item.se_data_blob);
        items.push_back(std::move(item));
    }
    xr_string qslots[4];
    for (int i = 0; i < 4 && rd.good(); ++i)
    {
        XrrStrView sv = rd.r_str();
        qslots[i].assign(sv.ptr, sv.len);
    }

    if (auto* mgr = XrrNetManager::get())
    {
        if (mgr->is_host())
        {
            xr_string nick = mgr->get_player_manager()->peer_nickname_by_conn(sender);
            if (!nick.empty())
            {
                mgr->peer_db().store_inventory(nick.c_str(), money, items);
                mgr->peer_db().capture_quickslots(nick.c_str(), qslots);
            }
        }
    }
}

// ── REQUEST_INVENTORY ────────────────────────────────────────────────────────

static void handle_request_inventory()
{
    if (auto* mgr = XrrNetManager::get())
    {
        if (!mgr->is_host())
            xrr_player_inventory_send_now(mgr);
    }
}

// ── ITEM_INTENT (delta inventory) ────────────────────────────────────────────
// Peer-originated per-item ADD / REMOVE / MUTATE.  Lets the host track
// magazine / addon / upgrade / condition / uses mutations the snapshot
// heartbeat can't reach in time.
//
// Wire layout:
//   u8  op                          // 0=ADD, 1=REMOVE, 2=MUTATE
//   u32 item_id                     // the SHARED id
//   ADD:    XrrItemSnapshot + u8 slot + u8 place
//   REMOVE: u8 reason (XrrInvRemoveReason)
//   MUTATE: u16 field_mask + per-bit fields in InvFieldMask order

// Line cap for the REMOVE no-op diagnostic below — the same shape as the
// creation/state drop caps in xrr_world_items.cpp. Session-scoped: this is a
// question about one investigation, not a running counter.
static u32 s_inv_remove_noop_lines = 0;
static constexpr u32 XRR_INV_REMOVE_MAX_LINES = 40;

// op (XRR_INTENT_ADD/REMOVE/MUTATE) is consumed by the ITEM_INTENT dispatcher
// in xrr_net_rpc.cpp before this is called.
void xrr_handle_inv_item_op(u8 op, XrrReader& rd, HSteamNetConnection sender)
{
    const u32 pid = rd.r_u32();
    if (!rd.good()) return;

    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    xr_string nick = mgr->get_player_manager()->peer_nickname_by_conn(sender);
    if (nick.empty()) return;

    // The key is a shared id, so it resolves against the sender's avatar
    // inventory. u16(-1) when the peer has no live avatar (pre-CLIENT_READY)
    // — the entity half is then simply skipped.
    const u64 sender_netid = mgr->get_player_manager()->netid_by_conn(sender);
    const u32 avatar_host  = sender_netid ? mgr->player_dummy_host_id(sender_netid) : 0;
    const u16 avatar_id    = avatar_host ? static_cast<u16>(avatar_host) : u16(-1);
    const u16 item_id      = (pid <= 0xFFFFu) ? static_cast<u16>(pid) : u16(-1);

    switch (op)
    {
    case 0:  // ADD
    {
        XrrItemSnapshot snap;
        if (!snap.read(rd)) return;
        const u8 slot  = rd.r_u8();
        const u8 place = rd.r_u8();
        if (!rd.good()) return;

        const PeerInventoryItem it = xrr_peer_item_from_snapshot(pid, snap, slot, place);
        // Overwrites by pid, so this is a confirmation when the host already
        // recorded the transfer it performed itself (xrr_transfer_item).
        mgr->peer_db().on_item_add(nick.c_str(), pid, it);
        if (item_id != u16(-1) && avatar_id != u16(-1))
        {
            // Two dispositions, and which one applies is decided by whether the
            // ENTITY is already here.
            //
            // Held — a ground pickup moved it into the avatar already
            // (PLAYER_ITEM_PICKUP rides just ahead of this on the same reliable
            // stream), as did the container / trade / gift channels. This is
            // then the record half alone, without which the item dies with the
            // avatar at the next level transition and the equip channel
            // fallback-spawns a duplicate of it.
            //
            // Not held — the peer made this item inside its own inventory and
            // nothing on the host ever would. Promote it, or the avatar's real
            // inventory silently falls behind the peer's. The promotion writes
            // the record itself: its entity is still queued, so the held-guard
            // xrr_record_avatar_item applies would drop the entry.
            //
            // Except a bolt: machine-local on every machine, so the id names an
            // unrelated entity on the host and the promote can only refuse it
            // loudly. The PeerDb entry above still stands — it is what carries a
            // peer's bolts, which no save ever does.
            if (xrr_avatar_holds_item(avatar_id, item_id))
                xrr_record_avatar_item(sender_netid, avatar_id, item_id, it);
            else if (!xrr_section_is_bolt(snap.section.c_str()))
                xrr_promote_peer_item_into_avatar(sender_netid, avatar_id, item_id, snap, it);
        }
        break;
    }
    case 1:  // REMOVE
    {
        const u8 reason = rd.good() ? rd.r_u8() : u8(XRR_INV_RM_TRANSFERRED);
        // §1.5: the avatar's copy dies iff it is still parented to the avatar.
        // A channel that already re-homed the entity leaves it elsewhere, and
        // this becomes a no-op by design.
        if (item_id != u16(-1))
        {
            // The no-op leg is diagnosed, not silent: it is the expected outcome
            // when a preceding intent already re-homed the entity (a drop
            // transfer, a container put), but it is indistinguishable from a
            // stale id unless something logs — nothing on this path does
            // otherwise.
            if (!xrr_destroy_avatar_item(avatar_id, item_id, reason)
                && avatar_id != u16(-1)
                && s_inv_remove_noop_lines < XRR_INV_REMOVE_MAX_LINES)
            {
                ++s_inv_remove_noop_lines;
                CSE_Abstract* se = xrr_server_entity(item_id);
                Msg("[xrRazom][diag] InvRemove no-op: '%s' id=%u reason=%u — avatar %u does not "
                    "hold it (entity %s, parent %d)", nick.c_str(), item_id, (u32)reason,
                    avatar_id, se ? se->s_name.c_str() : "<none>", se ? int(se->ID_Parent) : -1);
            }
            // Out of the peer's hands either way — destroyed above, or moved
            // elsewhere by the intent that preceded this (a drop transfer). The
            // record must not re-materialise it into the next avatar.
            xrr_forget_avatar_item(sender_netid, item_id);
        }
        mgr->peer_db().on_item_remove(nick.c_str(), pid);
        break;
    }
    case 2:  // MUTATE
    {
        const u16 mask = rd.r_u16();
        if (!rd.good()) return;

        // Shared codec: ONE definition of the InvFieldMask field order, used by
        // this message and by ITEM_STATE going the other way (§2.2).
        PeerInventoryItem diff{};
        if (!xrr_read_inv_fields(rd, mask, diff)) return;

        // Drift recovery: MUTATE for an unknown id means peer and host disagree
        // on which items exist. Demand a fresh snapshot, but rate-limit so a
        // burst of stale MUTATEs (e.g. just after a remove race) doesn't storm.
        PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());
        const bool unknown = pd && pd->inventory.find(pid) == pd->inventory.end();
        if (unknown)
        {
            // …except that an item ENTERING the inventory is always placed
            // before its owner is told about it: CInventory::Take runs
            // Ruck()/Slot()/Belt() — each firing xrr_on_actor_item_place_changed
            // → MUTATE(SLOT|PLACE) (Inventory.cpp:443/484/548) — and only then
            // calls m_pOwner->OnItemTake, which is where the ADD that registers
            // the item is sent. So a mutate for an unknown id is never drift
            // when every field it carries is one the ADD one message behind it
            // states itself: SLOT and PLACE (its own trailing bytes) and SE_DATA
            // (snap.se_data_blob, the ADD case above). Dropping those loses
            // nothing at all — every OTHER field is a real disagreement about
            // which items exist, and falls through to the detector below.
            if (0 == (mask & ~u16(INV_F_SLOT | INV_F_PLACE | INV_F_SE_DATA)))
                return;

            // The detector is a host-side CACHE-MISS report, not a repair of the
            // peer: PeerDb mirrors state the peer owns, so the authority restates
            // it wholesale. Rate-limited against a burst, and the suppressed
            // count is carried into the next line — without it a steady stream
            // and a single event read identically.
            static std::unordered_map<HSteamNetConnection, u32> s_last_recover_ms;
            static std::unordered_map<HSteamNetConnection, u32> s_suppressed;
            const u32 now = Device.dwTimeGlobal;
            u32& last = s_last_recover_ms[sender];
            u32& hidden = s_suppressed[sender];
            if (last == 0 || (now - last) >= 5000)
            {
                last = now;
                mgr->send_rpc_to_conn(sender, XrrMsgType::REQUEST_INVENTORY, xr_vector<u8>{});
                // The mask names the channel that raised it — the field set is
                // what tells a benign acquisition window from a real hole.
                Msg("[xrRazom][INV] MUTATE for unknown pid=%u mask=0x%03X from '%s' — "
                    "REQUEST_INVENTORY (drift recovery, %u suppressed since the last)",
                    pid, u32(mask), nick.c_str(), hidden);
                hidden = 0;
            }
            else
                ++hidden;
            return;
        }

        mgr->peer_db().on_item_mutate(nick.c_str(), pid, mask, diff);
        // §4.5 (first half): the avatar-held entity is a state MIRROR of the
        // peer's item — refresh it here so the host's copy (corpse loot, host
        // save) tracks the real one instead of freezing at join state.
        if (item_id != u16(-1))
        {
            xrr_mutate_avatar_item(avatar_id, item_id, mask, diff);

            // …the other half: every OTHER machine mirrors this same entity
            // inside its copy of the sender's avatar, so it needs telling too.
            // The sender is excluded — it owns the item and is where the diff
            // came from.
            xrr_broadcast_item_state(item_id, mask, static_cast<u32>(sender));
        }

        // …and the possession record, which is what re-materialises the avatar
        // after a CROSS-LEVEL transition — the one path that reuses the record
        // instead of rebuilding it (send_load_level passes `same_level ? pd :
        // nullptr`, xrr_net_level_change.cpp:345, so no gear re-mint happens
        // there). Drift therefore accumulates across every transition until the
        // next fresh join or same-level rejoin; without this the re-materialised
        // entities come back at their state as of the last mint.
        //
        // PeerDb is the merge engine — it has just applied `diff` under the same
        // shared id, so copying its entry avoids a third transcription of the
        // field list. It cannot serve this role at materialise time instead:
        // PeerDb's lifetime is the WORLD, not the session (xrr_peer_db.h), so a
        // host level change clears it and rebuilds it from the sidecar, whose
        // per-item keys are arbitrary indices — the record has to be the id
        // authority instead.
        //
        // Gated on the same "no applicable field" test xrr_mutate_avatar_item
        // uses: snapshot_of() carries neither SLOT nor PLACE, and the peer's
        // post-restore equip sweep is almost all SLOT|PLACE-only mutates.
        if (item_id != u16(-1) && avatar_id != u16(-1) && pd
            && (mask & ~u16(INV_F_SLOT | INV_F_PLACE)))
        {
            auto pit = pd->inventory.find(pid);
            if (pit != pd->inventory.end())
                xrr_record_avatar_item(sender_netid, avatar_id, item_id, pit->second);
        }
        break;
    }
    default:
        Msg("! [xrRazom][INV] ITEM_INTENT from '%s' with unknown op=%u pid=%u",
            nick.c_str(), (u32)op, pid);
        break;
    }
}

// ── PLAYER_QUICKSLOTS ────────────────────────────────────────────────────────

static void handle_player_quickslots(XrrReader& rd, HSteamNetConnection sender)
{
    xr_string slots[4];
    for (int i = 0; i < 4 && rd.good(); ++i)
    {
        XrrStrView sv = rd.r_str();
        slots[i].assign(sv.ptr, sv.len);
    }
    if (auto* mgr = XrrNetManager::get())
    {
        if (mgr->is_host())
        {
            xr_string nick = mgr->get_player_manager()->peer_nickname_by_conn(sender);
            if (!nick.empty())
            {
                mgr->peer_db().capture_quickslots(nick.c_str(), slots);
                Msg("[xrRazom] PLAYER_QUICKSLOTS from %s: [%s] [%s] [%s] [%s]",
                    nick.c_str(), slots[0].c_str(), slots[1].c_str(),
                    slots[2].c_str(), slots[3].c_str());
            }
        }
    }
}

// ── PEER_ANIM ────────────────────────────────────────────────────────────────

static void handle_peer_anim(lua_State* L, XrrReader& rd, HSteamNetConnection sender,
                             const xr_vector<u8>& raw)
{
    u64        sender_netid = rd.r_u64();
    XrrStrView motion      = rd.r_str();
    u8         flags        = rd.r_u8();
    float      duration     = rd.r_f32();
    XrrStrView sound        = rd.r_str();
    XrrStrView item_sv     = rd.r_str();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    // The avatar plays the motion as its native one-shot torso/full-body
    // overlay — clips the actor OMF set lacks are skipped with a log line (sound
    // still plays below).
    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(mgr, sender_netid, "PEER_ANIM"));
    if (!avatar || !avatar->g_Alive())
    {
        Msg("![xrRazom][peer-anim] recv '%.*s' from %llu dropped - avatar %s",
            (int)motion.len, motion.ptr, sender_netid, avatar ? "dead" : "missing");
        return;
    }

    char motion_buf[128];
    xrr_copy_strview(motion_buf, motion);

    char item_buf[128];
    xrr_copy_strview(item_buf, item_sv);

    avatar->play_use_anim(motion_buf, flags, duration, item_buf);

    if (sound.len > 0)
    {
        lua_pushlstring(L, sound.ptr, sound.len);
        Fvector p = avatar->Position();
        lua_createtable(L, 0, 3);
        lua_pushnumber(L, p.x); lua_setfield(L, -2, "x");
        lua_pushnumber(L, p.y); lua_setfield(L, -2, "y");
        lua_pushnumber(L, p.z); lua_setfield(L, -2, "z");
        lua_pushnumber(L, avatar->ID());
        xrr_lua_call_safe(L, "OnPlaySound", 3);
    }

    if (mgr->is_host())
        relay_reliable_to_others(mgr, sender, raw);
}

// ── PEER_PUSH ────────────────────────────────────────────────────────────────
// Host consumes locally if target == my snetid, otherwise relays to the target
// peer's connection (same routing pattern as PEER_GIVE_ITEM).  Target applies
// the push to its local actor only when AFK; the next PLAYER_STATE broadcasts
// the displacement.

static void handle_peer_push(XrrReader& rd)
{
    const u64   target_netid = rd.r_u64();
    const float dx           = rd.r_f32();
    const float dz           = rd.r_f32();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    if (target_netid != mgr->get_my_snetid())
    {
        // Relay only on the host — peers shouldn't forward.
        if (mgr->is_host())
        {
            XrrWriter w;
            w.w_u64(target_netid);
            w.w_f32(dx);
            w.w_f32(dz);
            mgr->send_rpc_to(target_netid, XrrMsgType::PEER_PUSH, w.buf);
        }
        return;
    }

    if (!xrr_player_sync_is_afk()) return;

    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor || !actor->g_Alive()) return;
    if (actor->Holder()) return;                                // in vehicle
    if (actor->MovingState() & (mcClimb | mcJump | mcFall)) return;

    // Wire is supposed to be a unit horizontal vector — clamp out anything wild.
    const float mag = std::sqrtf(dx * dx + dz * dz);
    if (mag < 0.01f || mag > 2.0f) return;

    // PHSimpleCharacter::ApplyAcceleration normalises AddControlVel's magnitude
    // into one frame of standard walking force, so a single call only shoves
    // the actor ~1 cm.  xrr_player_sync_tick re-feeds the direction every tick
    // for PUSH_RESIDUAL_MS to produce a sustained nudge.
    constexpr u32 PUSH_RESIDUAL_MS = 250;

    auto& st = mgr->m_player_sync;
    const float inv = 1.0f / mag;
    st.push_residual_dir.set(dx * inv, 0.f, dz * inv);
    st.push_residual_ms = PUSH_RESIDUAL_MS;
}

// ── MONEY_TRANSFER ───────────────────────────────────────────────────────────
// Receive/relay/refund half — the sender already clamped and deducted (see
// send_money_transfer in xrr_net_manager_send.cpp). Host: credit own actor
// when it is the target, else relay to the target's connection; a target
// missing from the registry gets the amount back as kind=refund on the
// sender's own connection. Registry lookups only — no entity derefs, so a
// mid-dialog disconnect can't crash the host.

static void credit_local_actor_money(u32 amount)
{
    CActor* actor = g_pGameLevel ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
    if (!actor)
    {
        Msg("![xrRazom][money] credit: no local actor — %u lost", amount);
        return;
    }
    const u32 room = u32(-1) - actor->get_money();
    actor->set_money(actor->get_money() + (amount < room ? amount : room), true);
}

static void handle_money_transfer(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    const u8  kind          = rd.r_u8();
    const u64 sender_netid  = rd.r_u64();
    const u64 target_netid  = rd.r_u64();
    const XrrStrView nick_sv = rd.r_str();
    const u32 amount        = rd.r_u32();
    if (!rd.good() || amount == 0) return;

    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Refund is terminal: credit back on the original sender's machine.
    if (kind == XRR_MONEY_REFUND)
    {
        credit_local_actor_money(amount);
        if (L)
        {
            lua_pushnumber(L, amount);
            xrr_lua_call_safe(L, "OnMoneyRefunded", 1);
        }
        Msg("[xrRazom][money] refunded %u (target %llu unreachable)", amount, target_netid);
        return;
    }

    const auto notify_received = [&]()
    {
        if (!L) return;
        lua_pushlstring(L, nick_sv.ptr, nick_sv.len);
        lua_pushnumber(L, amount);
        xrr_lua_call_safe(L, "OnMoneyReceived", 2);
    };

    if (mgr->is_host())
    {
        if (target_netid == 0 || target_netid == mgr->get_my_snetid())
        {
            credit_local_actor_money(amount);
            notify_received();
            Msg("[xrRazom][money] received %u from %llu", amount, sender_netid);
            return;
        }

        for (const auto& p : mgr->get_player_manager()->peers())
        {
            if (p.netid != target_netid) continue;
            XrrWriter w;
            w.w_u8(XRR_MONEY_SEND);
            w.w_u64(sender_netid);
            w.w_u64(target_netid);
            w.w_str(xr_string(nick_sv.ptr, nick_sv.len).c_str());
            w.w_u32(amount);
            mgr->send_rpc_to_conn(p.conn, XrrMsgType::MONEY_TRANSFER, w.buf);
            Msg("[xrRazom][money] relayed %u: %llu -> %llu", amount, sender_netid, target_netid);
            return;
        }

        // Target left between the sender's confirm and this receipt.
        XrrWriter w;
        w.w_u8(XRR_MONEY_REFUND);
        w.w_u64(0);
        w.w_u64(target_netid);
        w.w_str("");
        w.w_u32(amount);
        mgr->send_rpc_to_conn(sender, XrrMsgType::MONEY_TRANSFER, w.buf);
        Msg("![xrRazom][money] target %llu not connected — refunded %u to %llu",
            target_netid, amount, sender_netid);
        return;
    }

    // Peer: the host already validated and routed this to us.
    credit_local_actor_money(amount);
    notify_received();
    Msg("[xrRazom][money] received %u from %llu", amount, sender_netid);
}

// ── ACTOR_SHOTS ──────────────────────────────────────────────────────────────
// Reliable per-shell fire for a player's dummy — the player counterpart to NPC
// mirror NPC_SHOTS. Routed like PLAYER_STATE: a peer's shells reach the host,
// which relays them to the other peers; the host's own shells fan out via
// send_rpc_all. Each receiver resolves the sender's dummy (fire_mirror_shells
// is CInventoryOwner-level) and replays the exact count. The whole chain is
// native: inventory Action → FireStart → state_Fire (muzzle flash / sound /
// shells / tracers), bullets damage-free via SendHitAllowed's non-control-
// actor gate, fire torso pose via g_SetAnimation's eFire case.
static void handle_actor_shots(XrrReader& rd, HSteamNetConnection sender,
                               const xr_vector<u8>& raw)
{
    u64 sender_netid = rd.r_u64();
    u8  shells       = rd.r_u8();
    if (!rd.good()) return;

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    // Host fans the originating peer's shells out to the other peers (so their
    // dummy of that player fires too), then applies to its own dummy below.
    if (mgr->is_host())
        relay_reliable_to_others(mgr, sender, raw);

    CObject* dummy_obj = resolve_dummy_object(mgr, sender_netid, "ACTOR_SHOTS");
    CEntityAlive* ea = smart_cast<CEntityAlive*>(dummy_obj);
    if (!ea || !ea->g_Alive()) return;
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(dummy_obj);
    if (!io) return;

    fire_mirror_shells(mgr, io, shells);
}

// ── WPN_STATE_EDGE ───────────────────────────────────────────────────────────
// The consolidated state edge for the player's held item: one reliable, ordered
// SwitchState transition — CWeapon (reload / GL-toggle / bore / leave-reload) or
// CMissile (eThrowStart / eThrow, sub_state = XRR_WSE_SUB_MISSILE sentinel) —
// carrying vanilla's GE_WPN_STATE_CHANGE 5-byte payload. Replaces
// the per-tick AI_WEAPON_STATE reload delta (PLAYER_STATE) and the per-equip
// gl_mode absolute (PLAYER_EQUIPPED) for LIVE play; both survive as join-seed
// absolutes. Routing mirrors ACTOR_SHOTS: peer→host (host relays to the other
// peers), host→all. The receiver applies via OnStateSwitch on the sender's avatar
// (apply_weapon_edge) — the same receive machinery the reload/gl_mode receive
// fixes installed; only the trigger moved here. ammo_type/ammo_elapsed/set_next
// are carried for vanilla-shape fidelity but not applied (the avatar's mag/ammo
// is synced on the inventory channel; the third-person reload anim needs neither).
static void handle_weapon_state_edge(XrrReader& rd, HSteamNetConnection sender,
                                     const xr_vector<u8>& raw)
{
    u64 sender_netid = rd.r_u64();
    u8  S            = rd.r_u8();
    u8  sub_state    = rd.r_u8();
    u8  ammo_type    = rd.r_u8();   // repurposed per-state: eSwitch = post-flip GL mode absolute
    u8  ammo_elapsed = rd.r_u8();
    u8  set_next     = rd.r_u8();
    if (!rd.good()) return;
    (void)ammo_elapsed; (void)set_next;

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    // Host fans the originating peer's edge out to the other peers (so their
    // avatar of that player follows too), then applies to its own avatar below.
    if (mgr->is_host())
        relay_reliable_to_others(mgr, sender, raw);

    CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(
        resolve_dummy_object(mgr, sender_netid, "WPN_STATE_EDGE"));
    if (!avatar || !avatar->g_Alive()) return;

    avatar->apply_weapon_edge(S, sub_state, ammo_type);
}

// Co-op ping/tag.  Parse + apply lives in xrr_tag_sync.cpp (one file owns the
// wire format for both directions); host relays the raw message to the other
// peers — same any↔any fan-out as PULSE_ANOMALY.
static void handle_player_tag(XrrReader& rd, HSteamNetConnection sender,
                              const xr_vector<u8>& raw)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (!xrr_tag_apply_wire(rd)) return;   // malformed — don't relay
    if (mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
        relay_reliable_to_others(mgr, sender, raw);
}

// Co-op text chat.  Parse + push lives in xrr_chat.cpp (one file owns the wire
// format for both directions); host relays the raw message to the other peers
// — same any↔any fan-out as PLAYER_TAG.
static void handle_player_chat(XrrReader& rd, HSteamNetConnection sender,
                               const xr_vector<u8>& raw)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (!xrr_chat_apply_wire(rd)) return;  // malformed — don't relay
    if (mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
        relay_reliable_to_others(mgr, sender, raw);
}

// ── Dispatch ─────────────────────────────────────────────────────────────────

bool xrr_dispatch_player_sync_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                  HSteamNetConnection sender, const xr_vector<u8>& raw)
{
    switch (type)
    {
    case XrrMsgType::PLAYER_STATE:          handle_player_state(rd, sender, raw);    return true;
    case XrrMsgType::PLAYER_EQUIPPED:       handle_player_equipped(rd, sender, raw); return true;
    case XrrMsgType::PLAYER_GRENADE_THROW:  handle_player_grenade_throw(rd, sender, raw); return true;
    case XrrMsgType::PLAYER_DIED:           handle_player_died(rd, sender, raw);     return true;
    // ITEM_INTENT (drop / pickup / inv ops) is routed by the op-byte dispatcher
    // in xrr_net_rpc.cpp straight to the xrr_handle_* functions above.
    case XrrMsgType::PLAYER_INVENTORY:      handle_player_inventory(rd, sender);     return true;
    case XrrMsgType::REQUEST_INVENTORY:     handle_request_inventory();              return true;
    case XrrMsgType::PLAYER_QUICKSLOTS:     handle_player_quickslots(rd, sender);    return true;
    case XrrMsgType::PEER_ANIM:             handle_peer_anim(L, rd, sender, raw);    return true;
    case XrrMsgType::PEER_PUSH:             handle_peer_push(rd);                    return true;
    case XrrMsgType::MONEY_TRANSFER:        handle_money_transfer(L, rd, sender);    return true;
    case XrrMsgType::ACTOR_SHOTS:           handle_actor_shots(rd, sender, raw);     return true;
    case XrrMsgType::WPN_STATE_EDGE:        handle_weapon_state_edge(rd, sender, raw); return true;
    case XrrMsgType::PLAYER_TAG:            handle_player_tag(rd, sender, raw);      return true;
    case XrrMsgType::PLAYER_CHAT:           handle_player_chat(rd, sender, raw);     return true;
    default:                                return false;
    }
}
