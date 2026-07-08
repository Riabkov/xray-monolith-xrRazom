#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../ai/xrr_ai_flags.h"
#include "../player/xrr_player_sync.h"  // xrr_player_sync_send_full
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_entity_release.h"
#include "Level.h"
#include "Actor.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_movement_manager_smart_cover.h"
#include "ai_object_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "Inventory.h"
#include "Weapon.h"
#include "InventoryOwner.h"
#include "CustomMonster.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "../sync/xrr_relation_sync.h"  // xrr_snapshot/restore_proxy_relations
#include "ai/monsters/control_animation_base.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/crow/ai_crow.h"
#include "xrServer.h"
#include "xrServer_Objects_Abstract.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "xrserver_objects_alife.h"
#include "xrMessages.h"
#include "../../xrEngine/xr_object_list.h"
#include "level_graph.h"
#include <cstdio>
#include <cstring>
#include <cmath>

// ── Host-side peer proxy lifecycle + join-time bulk emit ──────────────────────
// Both surfaces depend on proxy_section_for_faction (the per-faction xrr_proxy
// LTX picker), so they live together to keep that helper a translation-unit
// static.

namespace {

constexpr u8    PLANNER_PLAYER_DUMMY  = 254;  // marker so peer treats this as player avatar
constexpr u8    PLANNER_NPC           = 255;  // generic NPC (real planner state filled by AI broadcast)

// Per-faction proxy sections, defined in
// xrRazom/gamedata/configs/mod_system_xrr_proxy.ltx (DLTX overlay).
// Each variant inherits sim_default_stalker_0 with character_profile = actor_<faction>
// so the proxy spawns with the peer's truthful community (`actor_<faction>`) and
// empty <supplies>. The unsuffixed fallback uses character_profile=default
// (community = stalker) for peers whose faction is unknown / pre-select.
constexpr pcstr PROXY_SECTION_FALLBACK = "stalker_xrr_proxy";

// Actor-avatar pivot (docs/plans/xrr_actor_avatar_pivot.md): CActor-derived
// avatar section, one for all factions in Stage 0/1 (per-faction community is
// a Stage 2 concern).
constexpr pcstr AVATAR_SECTION = "xrr_avatar";

// [xrrazom] avatar_use_actor_class — the pivot's master switch. LTX-resident so
// it rides the config fingerprint CRC: a host/peer mismatch hard-rejects at
// HELLO instead of desyncing spawn classes. Read once; pSettings is immutable
// after startup.
bool avatar_class_enabled()
{
    static const bool s_enabled =
        pSettings && pSettings->line_exist("xrrazom", "avatar_use_actor_class")
            ? !!pSettings->r_bool("xrrazom", "avatar_use_actor_class")
            : false;
    return s_enabled;
}

// Whitelist mirrors xrr_proxy LTX variants. Returns a pcstr backed by a thread-unsafe
// static buffer — fine because all callers run on the host's main game thread. Faction
// names match ui_mm_faction_select.script's table_faction keys (without "actor_" prefix).
pcstr proxy_section_for_faction(pcstr faction)
{
    if (avatar_class_enabled()) return AVATAR_SECTION;

    if (!faction || !faction[0]) return PROXY_SECTION_FALLBACK;

    // Accept db.actor:character_community() ("actor_stalker") and the bare key ("stalker").
    if (std::strncmp(faction, "actor_", 6) == 0) faction += 6;

    static const char* const k_known[] = {
        "stalker", "bandit", "dolg", "freedom", "csky", "ecolog",
        "army", "monolith", "renegade", "killer", "greh", "isg", "zombied"
    };
    for (const char* k : k_known)
    {
        if (std::strcmp(faction, k) == 0)
        {
            static char s_buf[64];
            std::snprintf(s_buf, sizeof(s_buf), "stalker_xrr_proxy_%s", k);
            return s_buf;
        }
    }
    return PROXY_SECTION_FALLBACK;
}

// Stalker initial AI state for ALIFE_ONLINE_BULK. State stream corrects within ~33ms,
// so accuracy here only matters for the first frame of pose rendering on the peer.
void derive_stalker_initial_state(CAI_Stalker* s, u8& body, u8& mental, u8& movement, u8& flags)
{
    body     = static_cast<u8>(s->movement().body_state());
    mental   = static_cast<u8>(s->movement().mental_state());
    movement = static_cast<u8>(s->movement().movement_type());

    flags = 0;
    if (auto* w = smart_cast<CWeapon*>(s->inventory().ActiveItem()))
    {
        if (w->strapped_mode()) flags |= FLAG_STRAPPED;
        if (w->IsWorking())     flags |= FLAG_FIRING;
    }
}

static void derive_monster_initial_flags(CBaseMonster* m, u8& flags)
{
    flags = 0;
    if (m->anim().is_attacking())
        flags |= FLAG_MONSTER_MELEE;

    if (auto* bs = smart_cast<CAI_Bloodsucker*>(m))
    {
        auto vis = bs->get_visibility_state();
        if (vis == CAI_Bloodsucker::partial_visibility)
            flags |= FLAG_MONSTER_VIS_PARTIAL;
        else if (vis == CAI_Bloodsucker::no_visibility)
            flags |= FLAG_MONSTER_VIS_NONE;
    }
}

// Builds an ALIFE_NPC_INVENTORY payload: u16 count, then `count` XrrItemSnapshot
// blobs. Returns true if any items were written.
bool serialize_inventory_to_payload(CInventoryOwner* owner, xr_vector<u8>& out)
{
    out.clear();
    if (!owner) return false;

    XrrWriter w;
    u16 count = 0;
    const size_t count_pos = w.buf.size();
    w.w_u16(0); // placeholder

    for (PIItem item : owner->inventory().m_all)
    {
        if (!item) continue;
        XrrItemSnapshot::from_item(item).write(w);
        ++count;
    }

    if (count == 0) return false;
    memcpy(&w.buf[count_pos], &count, sizeof(u16));
    out = std::move(w.buf);
    return true;
}

} // namespace

// ── Free-space spawn placement ──────────────────────────────────────────────
// Adjusts spawn position away from the host actor to prevent capsule overlap.
// Tries 8 directions at OFFSET_DIST; falls back to the best candidate.

static constexpr float OVERLAP_DIST  = 1.5f;
static constexpr float OFFSET_DIST   = 2.0f;

static Fvector find_free_spawn_pos(const Fvector& wanted)
{
    CObject* actor = Level().CurrentEntity();
    if (!actor) return wanted;

    const Fvector& actor_pos = actor->Position();
    if (wanted.distance_to_sqr(actor_pos) > OVERLAP_DIST * OVERLAP_DIST)
        return wanted;

    const CLevelGraph& lg = ai().level_graph();

    Fvector best = wanted;
    float   best_dist_sq = 0.f;

    for (int i = 0; i < 8; ++i)
    {
        float angle = float(i) * (PI_MUL_2 / 8.f);
        Fvector candidate;
        candidate.x = wanted.x + OFFSET_DIST * std::cosf(angle);
        candidate.y = wanted.y;
        candidate.z = wanted.z + OFFSET_DIST * std::sinf(angle);

        u32 v = lg.vertex_id(candidate);
        if (!lg.valid_vertex_id(v)) continue;

        float d = candidate.distance_to_sqr(actor_pos);
        if (d > best_dist_sq)
        {
            best = candidate;
            best.y = lg.vertex_position(v).y;
            best_dist_sq = d;
        }
    }

    Msg("[xrRazom] Proxy spawn adjusted: (%.1f,%.1f,%.1f) -> (%.1f,%.1f,%.1f) dist_to_actor=%.1f",
        wanted.x, wanted.y, wanted.z, best.x, best.y, best.z, std::sqrtf(best_dist_sq));
    return best;
}

// ── Join-time bulk: online entities + inventories → single peer ───────────────
// Replaces the Lua emit_online_entities_to_peer + send_inventories_to_peer pair
// from xrr_net_server.script. Walks Level().Objects directly so there's no
// per-entity Lua round-trip. Inventory packets are sent immediately after the
// entity bulk; the peer's drain_pending_inventories holds them until each
// mirror is online.

void XrrNetManager::emit_join_sync_to(u64 peer_netid)
{
    if (!is_host() || !is_session_active() || !g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32    n    = list.o_count();

    // Joining peer's own proxy host id — skipped from the bulk so the peer
    // doesn't spawn a mirror of itself. Other peer proxies ARE emitted as
    // player-dummies so the joining peer sees existing peers.
    const u32 joining_proxy_id = player_dummy_host_id(peer_netid);

    // ── Phase 1: ALIFE_ONLINE_BULK ───────────────────────────────────────────
    m_online_bulk.begin(peer_netid);
    u32 bulk_count = 0;

    for (u32 i = 0; i < n; ++i)
    {
        CObject* o = list.o_get_by_iterator(i);
        if (!o) continue;

        const u16 host_id = o->ID();
        pcstr     section = o->cNameSect().c_str();

        // Player-dummy proxy entries (other peers' avatars) — handled BEFORE the
        // class gates below: under avatar_use_actor_class the dummy is
        // CActor-derived (CXrrPeerAvatar), which the CActor skip / CCustomMonster
        // gate would silently drop from the bulk. is_player_dummy is ID-based so
        // it identifies both avatar classes; the section checks catch a dummy
        // whose registration hasn't landed yet. Emit with PLANNER_PLAYER_DUMMY +
        // owner_netid so the joining peer registers each dummy under the correct
        // peer netid.
        const bool is_dummy =
            is_player_dummy(host_id) ||
            std::strncmp(section, "stalker_xrr_proxy", 17) == 0 ||
            std::strcmp(section, AVATAR_SECTION) == 0;

        if (is_dummy)
        {
            // Skip the joining peer's own proxy — the peer doesn't need a mirror
            // of itself. Other peer proxies still need to be emitted.
            if (static_cast<u32>(host_id) == joining_proxy_id) continue;

            const u64 owner_netid = player_dummy_peer_netid(host_id);
            if (owner_netid == 0) continue;  // not registered yet — skip

            // Class-agnostic reads: CProxyStalker and CXrrPeerAvatar are both
            // CGameObject + CInventoryOwner.
            CGameObject*     go   = smart_cast<CGameObject*>(o);
            CInventoryOwner* iown = smart_cast<CInventoryOwner*>(o);
            if (!go || !iown) continue;

            pcstr weapon_sec  = "";
            if (PIItem item = iown->inventory().ActiveItem())
                weapon_sec = item->object().cNameSect().c_str();
            const u8 active_slot = static_cast<u8>(iown->inventory().GetActiveSlot());
            pcstr visual_name = o->cNameVisual().c_str();
            pcstr char_name = "";
            if (const CALifeSimulator* alife = ai().get_alife())
            {
                CSE_Abstract* se = alife->objects().object(host_id, true);
                if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                    char_name = trader->m_character_name.c_str();
            }

            const Fvector& pos  = go->Position();
            const u32      lvid = go->ai_location().level_vertex_id();
            const u16      gvid = go->ai_location().game_vertex_id();

            m_online_bulk.add_entity(host_id, section,
                                     pos.x, pos.y, pos.z, gvid, lvid, /*alive=*/1,
                                     weapon_sec, active_slot,
                                     visual_name, char_name,
                                     /*body*/1, /*mental*/1, /*movement*/2,
                                     /*flags*/0, PLANNER_PLAYER_DUMMY,
                                     /*invulnerable*/0, owner_netid);
            ++bulk_count;
            continue;
        }

        // The host's own actor (never a dummy — dummies handled above).
        if (smart_cast<CActor*>(o)) continue;

        if (CAI_Crow* crow = smart_cast<CAI_Crow*>(o))
        {
            const Fvector& pos = crow->Position();
            const u8 alive = crow->g_Alive() ? 1 : 0;
            u32 lvid = 0;
            u16 gvid = 0;
            if (CActor* a = smart_cast<CActor*>(Level().CurrentEntity()))
            {
                lvid = a->ai_location().level_vertex_id();
                gvid = a->ai_location().game_vertex_id();
            }
            m_online_bulk.add_entity(o->ID(), o->cNameSect().c_str(),
                                     pos.x, pos.y, pos.z, gvid, lvid, alive,
                                     "", 0, "", "", 0, 0, 0, 0, 0);
            ++bulk_count;
            continue;
        }

        CCustomMonster* mon = smart_cast<CCustomMonster*>(o);
        if (!mon) continue;

        const Fvector& pos     = mon->Position();
        const u32      lvid    = mon->ai_location().level_vertex_id();
        const u16      gvid    = mon->ai_location().game_vertex_id();
        const u8       alive   = mon->g_Alive() ? 1 : 0;

        pcstr weapon_sec  = "";
        u8    active_slot = 0;
        pcstr visual_name = "";
        pcstr char_name   = "";
        u8    body_state = 0, mental_state = 0, movement_type = 0, flags = 0;
        u8    planner_state  = PLANNER_NPC;
        u8    invulnerable   = mon->invulnerable() ? 1 : 0;

        if (CAI_Stalker* st = smart_cast<CAI_Stalker*>(o))
        {
            // Snapshot the host NPC's *actual* drawn weapon. ActiveItem() is null
            // when the host has stowed its weapon (scripted idle/sit/talk) — those
            // NPCs render no weapon on the host, so the mirror must be weaponless too.
            // A relaxed stalker that strapped its rifle is still the active item (in
            // strapped pose), so it reads non-null here and is carried normally.
            // The transient null of a fresh-spawned NPC mid-draw is covered by the
            // runtime ALIFE_NPC_WEAPON_CHANGE, which now survives the spawn race via
            // the host-id-keyed deferral (MirrorRegistry::apply_weapon_change).
            if (PIItem item = st->inventory().ActiveItem())
                weapon_sec = item->object().cNameSect().c_str();
            active_slot = static_cast<u8>(st->inventory().GetActiveSlot());
            visual_name = o->cNameVisual().c_str();

            if (const CALifeSimulator* alife = ai().get_alife())
            {
                CSE_Abstract* se = alife->objects().object(host_id, true);
                if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                    char_name = trader->m_character_name.c_str();
            }

            derive_stalker_initial_state(st, body_state, mental_state, movement_type, flags);
        }
        else if (auto* bm = smart_cast<CBaseMonster*>(o))
        {
            derive_monster_initial_flags(bm, flags);
        }

        m_online_bulk.add_entity(host_id, section,
                                 pos.x, pos.y, pos.z, gvid, lvid, alive,
                                 weapon_sec, active_slot,
                                 visual_name, char_name,
                                 body_state, mental_state, movement_type, flags, planner_state,
                                 invulnerable);
        ++bulk_count;
    }

    // Host actor as a player-dummy proxy entry so the peer sees the host avatar.
    if (CActor* a = smart_cast<CActor*>(Level().CurrentEntity()))
    {
        if (a->g_Alive())
        {
            const Fvector& pos  = a->Position();
            const u32      lvid = a->ai_location().level_vertex_id();
            const u16      gvid = a->ai_location().game_vertex_id();

            pcstr visual_name = a->cNameVisual().c_str();
            // Weapon via the SAME resolution the PLAYER_EQUIPPED poll baseline
            // uses (resolve_proxy_weapon): in-hand weapon/grenade, incoming
            // weapon mid-switch, or — when holstered — the last-held strappable
            // weapon slung on the back. PDA filtering lives inside the resolver
            // (its pose flows through the detector channel; see 88676ef7).
            // Reading ActiveItem() raw here shipped a weaponless entry on a
            // join-while-holstered, while the host's poll baseline already held
            // the slung weapon — so the host's later re-draw of that same
            // weapon changed nothing in the poll and no PLAYER_EQUIPPED fired:
            // the joiner's host-dummy stood empty-handed until a real switch.
            xr_string weapon_sec;
            u8        active_slot = NO_ACTIVE_SLOT;
            xrr_resolve_proxy_weapon_view(a, weapon_sec, active_slot);

            // Use the host's own nickname rather than the actor CSE's
            // m_character_name — the latter is the actor section's default
            // ("Marked One" etc.), not the player's chosen handle.
            pcstr char_name = get_nickname();

            // Host actor's community is "actor_<faction>" (set by faction-select).
            // Pick the matching proxy section so peer mirror's community lines up
            // with what host-side NPCs already see.
            pcstr host_faction = "";
            if (auto* iown = smart_cast<CInventoryOwner*>(a))
                host_faction = *iown->CharacterInfo().Community().id();

            u8 host_flags = derive_player_flags(a);

            m_online_bulk.add_entity(a->ID(), proxy_section_for_faction(host_faction),
                                     pos.x, pos.y, pos.z, gvid, lvid, /*alive=*/1,
                                     weapon_sec.c_str(), active_slot,
                                     visual_name, char_name,
                                     /*body*/1, /*mental*/1, /*movement*/2,
                                     host_flags, PLANNER_PLAYER_DUMMY,
                                     /*invulnerable*/0, /*owner_netid*/get_my_snetid());
            ++bulk_count;
        }
    }

    m_online_bulk.flush();
    Msg("[xrRazom][Server] EmitJoinSync: %u entities → peer %llu", bulk_count, peer_netid);

    // ── Phase 2: per-stalker inventory ───────────────────────────────────────
    // Sent immediately; the peer queues each packet until its mirror is online
    // (drain_pending_inventories runs every tick).
    u32 inv_count = 0;
    for (u32 i = 0; i < n; ++i)
    {
        CObject* o = list.o_get_by_iterator(i);
        if (!o) continue;
        if (smart_cast<CActor*>(o)) continue;

        CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
        if (!st) continue;

        const u16 host_id = o->ID();
        if (is_player_dummy(host_id)) continue;
        if (std::strncmp(o->cNameSect().c_str(), "stalker_xrr_proxy", 17) == 0) continue;

        xr_vector<u8> payload;
        if (!serialize_inventory_to_payload(static_cast<CInventoryOwner*>(st), payload))
            continue;

        // client_id is unknown to the host (peer assigns it on receive); send 0
        // and let the peer resolve via mirror_client_id(host_id).
        send_npc_inventory(peer_netid, host_id, /*client_id*/0, payload);
        ++inv_count;
    }
    Msg("[xrRazom][Server] EmitJoinSync: inventory for %u stalkers → peer %llu", inv_count, peer_netid);
}

// ── Peer proxy lifecycle (host side) ──────────────────────────────────────────
// Spawn: creates the server entity, sets nickname/visual on the CSE before it
// goes online, registers it as a player dummy, queues the initial weapon, and
// fires a full PLAYER_STATE so the peer doesn't wait up to ~2s for the heartbeat.
// Release: tears all of the above down on disconnect.

void XrrNetManager::spawn_peer_proxy(u64 peer_netid, pcstr nickname, pcstr visual,
                                     pcstr faction, pcstr weapon_section, u8 active_slot,
                                     float x, float y, float z, u32 lvid, u32 gvid)
{
    if (!is_host() || !is_session_active() || !g_pGameLevel) return;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    pcstr proxy_section = proxy_section_for_faction(faction);

    Fvector pos; pos.set(x, y, z);
    pos = find_free_spawn_pos(pos);
    lvid = ai().level_graph().vertex_id(pos);
    CSE_Abstract* se = alife->spawn_item(proxy_section, pos, lvid, gvid, ALife::_OBJECT_ID(-1));
    if (!se)
    {
        Msg("![xrRazom][Server] spawn_peer_proxy: alife create failed for peer %llu", peer_netid);
        return;
    }

    const u16 proxy_id = se->ID;

    // Set character name on the trader CSE so the host UI shows the peer's nickname.
    if (nickname && nickname[0])
    {
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            trader->m_character_name_str = nickname;
            trader->m_character_name     = TranslateName(nickname);
        }
    }

    // Set visual on the CSE before net_Spawn so the proxy comes online wearing
    // the peer's selected outfit instead of the section default.
    if (visual && visual[0])
    {
        if (auto* sev = smart_cast<CSE_Visual*>(se))
            sev->set_visual(visual, false);
    }

    // Set rep/rank on the SE entity BEFORE switch_online so that
    // CharacterInfo().Init(pTrader) during net_Spawn picks up the correct
    // values. SetReputation/SetRank need the CObject which doesn't exist yet.
    PeerPlayerData* pd = m_peer_db.find(nickname);
    if (pd)
    {
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            if (pd->reputation != 0) trader->m_reputation = pd->reputation;
            if (pd->rank != 0)       trader->m_rank       = pd->rank;
        }
    }

    register_player_dummy(peer_netid, proxy_id, proxy_id);

    if (weapon_section && weapon_section[0] && active_slot > 0)
        register_proxy_spawn_weapon(proxy_id, active_slot, weapon_section);

    // Force online immediately — on revisited levels the alife update loop has
    // 100+ entities queued for switch_online from the level load burst.  The proxy
    // would sit behind them for several seconds, dropping every PLAYER_STATE packet
    // in the meantime. Calling switch_online here triggers Process_spawn in the
    // same frame, so the CProxyStalker CObject exists before the next RPC dispatch.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
        alife->switch_online(dyn);

    // Proxies are re-synced from the peer on every level — never persist one into
    // a host save. Clearing flCanSave (after switch_online, so it's save-path only,
    // never the create() m_bALifeControl branch) excludes the proxy + its child
    // subtree from serialization, so a transition autosave / manual save reload
    // resurrects no stale proxy. Same treatment as mirror NPCs (xrr_mirror_spawn);
    // the engine's net_Stop/Unload frees the live CObject on quit/transition.
    if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    // Pin the proxy online: its position is authoritative from the owning peer
    // (PLAYER_STATE), so the host's own a-life switch must never take it offline
    // when the host actor wanders — that would drop PLAYER_STATE (net_Find null)
    // and let the avatar freeze / resurrect from stale CSE. The per-player bubble
    // already keeps it online (the proxy sits at its peer's position), but pinning
    // removes the dependency on that distance math for the avatars. Same treatment
    // as mirror NPCs (xrr_mirror_spawn). release_player_dummy + GE_DESTROY tear it
    // down directly, not via a switch.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
    {
        dyn->can_switch_offline(false);
        dyn->can_switch_online(false);
    }

    // Restore persisted community/personal relations for the new proxy ID.
    if (pd)
        xrr_restore_proxy_relations(proxy_id, *pd);

    // Re-assert a still-active disguise onto the freshly-spawned proxy. disguise_faction
    // is runtime-only (never serialized — the proxy spawns from the TRUE `faction` above),
    // so a host save/load comes back un-disguised; a mid-session proxy recreate (level
    // transition) or a PEER_DISGUISE that arrived before the proxy existed is covered here.
    if (pd && !pd->disguise_faction.empty())
        xrr_apply_disguise_community(proxy_id, pd->disguise_faction.c_str());

    // Sync current community goodwill to the peer so its faction UI is correct.
    xrr_send_relation_sync(proxy_id);

    // Restore the peer's persisted rank/reputation onto its recreated actor.
    // Rank/rep are peer-authored (a dozen local game_statistics sources the host
    // never sees), so they live in PeerDb and are seeded here — not via the
    // continuous RELATION_SYNC, which would clobber the live value mid-session.
    if (pd)
        rpc_peer_progress_restore(peer_netid, pd->rank, pd->reputation);

    // Restore the peer's persisted PDA game_statistics counts onto its recreated
    // actor's game_statistics tables (peer-authored, same rationale as rank/rep).
    // Always send — even an empty blob — so the peer ARMS its periodic reporter
    // (set_local_stats_blob stays disarmed until this RESTORE seeds the baseline).
    if (pd)
        rpc_peer_stats_restore(peer_netid, pd->stats_blob.c_str());

    // Restore the peer's persisted survival condition (satiety/thirst/sleep) onto its
    // recreated actor. Always send — even an empty blob — so the peer ARMS its periodic
    // reporter (set_local_condition_blob stays disarmed until this RESTORE seeds it).
    if (pd)
        rpc_peer_condition_restore(peer_netid, pd->condition_blob.c_str());

    // Push host's current actor state immediately — peer renders the host avatar
    // at the correct pose without waiting for the ~2s heartbeat.
    xrr_player_sync_send_full(this, peer_netid);

    Msg("[xrRazom][Server] Spawned peer proxy id=%u nick=%s section=%s for peer %llu",
        proxy_id, nickname ? nickname : "?", proxy_section, peer_netid);
}

void XrrNetManager::release_peer_proxy(u64 peer_netid)
{
    if (!is_host()) return;

    const u32 host_id = player_dummy_host_id(peer_netid);
    if (host_id == 0)
    {
        // No proxy was registered (peer disconnected before reaching CLIENT_READY).
        release_player_dummy(peer_netid);  // idempotent — clears any partial state
        return;
    }

    // Snapshot proxy relations before destroying the entity.
    xr_string nick = get_player_manager()->peer_nickname(peer_netid);
    PeerPlayerData* pd = m_peer_db.find(nick.c_str());
    if (pd && g_pGameLevel)
        xrr_snapshot_proxy_relations(static_cast<u16>(host_id), *pd);
    else
        Msg("![xrRazom] release_peer_proxy: cannot snapshot relations — nick='%s' pd=%p level=%p",
            nick.c_str(), pd, g_pGameLevel);

    // Release the alife server entity. xrr_release_entity sends GE_DESTROY for the
    // online proxy (engine recursively rejects + destroys its inventory children
    // before the parent), or alife->release when offline. A raw alife->release on
    // an online proxy is a no-op for our needs — the proxy wouldn't leave the world
    // and its id would be recycled under the live CObject.
    if (const CALifeSimulator* ca = ai().get_alife())
    {
        if (ca->objects().object(static_cast<u16>(host_id), true))
            xrr_release_entity(static_cast<u16>(host_id));
    }

    // Notify peers so their mirror copies of this proxy go away too.
    rpc_entity_released(host_id);

    // Drop the player-dummy registration and any queued initial weapon.
    release_player_dummy(peer_netid);
    u8 dummy_slot; xr_string dummy_sec;
    consume_proxy_spawn_weapon(static_cast<u16>(host_id), dummy_slot, dummy_sec);

    Msg("[xrRazom][Server] Released peer proxy id=%u for peer %llu", host_id, peer_netid);
}

// Snapshot every live proxy's relations into PeerDb. Called right before the
// sidecar is serialized (host save) so a mid-session save persists current
// reputation/rank/goodwill instead of the stale values left from the last
// release_peer_proxy. Without this, a save→reload re-seeds peers from a snapshot
// taken whenever they last disconnected.
void XrrNetManager::snapshot_all_proxy_relations()
{
    if (!is_host() || !g_pGameLevel) return;

    for (const auto& peer : get_player_manager()->peers())
    {
        const u32 host_id = player_dummy_host_id(peer.netid);
        if (host_id == 0) continue;
        PeerPlayerData* pd = m_peer_db.find(peer.nickname.c_str());
        if (pd)
            xrr_snapshot_proxy_relations(static_cast<u16>(host_id), *pd);
    }
}
