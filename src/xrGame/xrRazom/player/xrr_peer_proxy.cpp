#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_proxy.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_alife_send.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_id_space.h"
#include "../player/xrr_player_sync.h"
#include "../sync/xrr_online_bulk.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_container_sync.h"
#include "Level.h"
#include "Actor.h"
#include "ai/stalker/ai_stalker.h"
#include "ai_object_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "Inventory.h"
#include "InventoryOwner.h"
#include "CustomMonster.h"
#include "relation_registry.h"
#include "../sync/xrr_relation_sync.h"
#include "../sync/xrr_disguise_sync.h"
#include "../sync/xrr_peer_report.h"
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

// Host-side peer-avatar lifecycle and the join-time bulk emit.

static u16 s_host_actor_wire_id = 0;  // 0 = not minted yet for this world entry

static u16 host_actor_wire_id(XrrNetManager* mgr)
{
    if (s_host_actor_wire_id != 0)
        return s_host_actor_wire_id;
    if (!mgr->is_host() || !g_pGameLevel || !Level().Server)
        return 0;

    // Built after the joining peer's LOAD_LEVEL lease exists, so the id lands
    // above that peer's frontier and its adopt probe clears.
    const u16 minted = xrr::idspace::host_mint_possession_id();
    if (minted == 0 || minted == u16(-1))
    {
        // Not cached: that would pin the fallback for the whole world entry.
        Msg("![xrRazom][idspace][w5] host-actor wire id mint FAILED — avatar falls "
            "back to the relative id 0 this join");
        return 0;
    }
    s_host_actor_wire_id = minted;
    Msg("[xrRazom][idspace][w5] host-actor wire id minted: %u (real actor id stays 0)",
        u32(s_host_actor_wire_id));
    return s_host_actor_wire_id;
}

void xrr_proxy_drop_host_actor_wire_id(const char* reason)
{
    if (!s_host_actor_wire_id)
        return;
    Msg("[xrRazom][idspace][w5] host-actor wire id dropped (%s): %u",
        reason ? reason : "?", u32(s_host_actor_wire_id));
    s_host_actor_wire_id = 0;
}

namespace {

constexpr pcstr AVATAR_SECTION = "xrr_avatar";

pcstr proxy_section_for_faction(pcstr /*faction*/)
{
    return AVATAR_SECTION;
}

bool has_any_inventory_item(CInventoryOwner* owner)
{
    if (!owner) return false;
    for (PIItem item : owner->inventory().m_all)
        if (item) return true;
    return false;
}

} // namespace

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

// Join-time bulk

static bool bulk_add_peer_avatar(XrrNetManager* mgr, CObject* o, u16 host_id, pcstr section,
                                 u64 peer_netid, u32 joining_proxy_id)
{
    if (static_cast<u32>(host_id) == joining_proxy_id) return false;

    const u64 owner_netid = mgr->dummies().peer_netid(host_id);
    if (owner_netid == 0) return false;

    CGameObject*     go   = smart_cast<CGameObject*>(o);
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(o);
    if (!go || !iown) return false;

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
            char_name = trader->m_character_name_str.c_str();
    }

    PendingMirrorSpawn e;
    e.host_id       = host_id;
    e.section       = xrr_wire_str(section);
    e.pos           = go->Position();
    e.yaw           = xrr_spawn_body_yaw(go);
    e.gvid          = go->ai_location().game_vertex_id();
    e.lvid          = go->ai_location().level_vertex_id();
    e.alive         = 1;
    e.weap_sec      = xrr_wire_str(weapon_sec);
    e.weap_slot     = active_slot;
    e.visual        = xrr_wire_str(visual_name);
    e.char_name     = xrr_wire_str(char_name);
    e.body_state    = 1;
    e.mental_state  = 1;
    e.movement_type = 2;
    e.planner_state = XRR_PLANNER_PLAYER_DUMMY;
    e.owner_netid   = owner_netid;
    mgr->online_bulk().add_entity(e);

    // The avatar spawns from a faction-neutral section and DISGUISE_MIRROR fires
    // only on change, so a late joiner needs the community seeded.
    pcstr comm = *iown->CharacterInfo().Community().id();
    if (comm && std::strncmp(comm, "actor_", 6) == 0) comm += 6;
    xrr_send_disguise_mirror_to(mgr, peer_netid, owner_netid, comm);
    return true;
}

static void bulk_add_crow(XrrNetManager* mgr, CAI_Crow* crow)
{
    PendingMirrorSpawn e;
    e.host_id = crow->ID();
    e.section = xrr_wire_str(crow->cNameSect().c_str());
    e.pos     = crow->Position();
    e.yaw     = xrr_spawn_body_yaw(crow);
    e.alive   = crow->g_Alive() ? 1 : 0;
    e.gvid    = crow->ai_location().game_vertex_id();
    e.lvid    = crow->ai_location().level_vertex_id();
    mgr->online_bulk().add_entity(e);
}

static void bulk_add_creature(XrrNetManager* mgr, CCustomMonster* mon)
{
    PendingMirrorSpawn e;
    xrr_fill_creature_record(e, mon, /*pose_observable=*/true);
    mgr->online_bulk().add_entity(e);
}

static bool bulk_add_host_actor(XrrNetManager* mgr, u64 peer_netid)
{
    CActor* a = smart_cast<CActor*>(Level().CurrentEntity());
    if (!a || !a->g_Alive()) return false;

    const Fvector& pos  = a->Position();
    const u32      lvid = a->ai_location().level_vertex_id();
    const u16      gvid = a->ai_location().game_vertex_id();

    pcstr visual_name = a->cNameVisual().c_str();
    xr_string weapon_sec;
    u8        active_slot = NO_ACTIVE_SLOT;
    xrr_resolve_avatar_weapon_view(a, weapon_sec, active_slot);

    // The actor CSE's m_character_name is the section default, not the player's handle.
    pcstr char_name = mgr->get_nickname();

    pcstr host_faction = "";
    if (auto* iown = smart_cast<CInventoryOwner*>(a))
        host_faction = *iown->CharacterInfo().Community().id();

    u8 host_flags = derive_player_flags(a);

    // Not a->ID(): that is 0, which every receiver reads as its own actor.
    const u16 minted  = host_actor_wire_id(mgr);
    const u16 wire_id = minted ? minted : a->ID();
    PendingMirrorSpawn e;
    e.host_id       = wire_id;
    e.section       = xrr_wire_str(proxy_section_for_faction(host_faction));
    e.pos           = pos;
    e.yaw           = xrr_spawn_body_yaw(a);
    e.gvid          = gvid;
    e.lvid          = lvid;
    e.alive         = 1;
    e.weap_sec      = weapon_sec;
    e.weap_slot     = active_slot;
    e.visual        = xrr_wire_str(visual_name);
    e.char_name     = xrr_wire_str(char_name);
    e.body_state    = 1;
    e.mental_state  = 1;
    e.movement_type = 2;
    e.flags         = host_flags;
    e.planner_state = XRR_PLANNER_PLAYER_DUMMY;
    e.owner_netid   = mgr->get_my_snetid();
    mgr->online_bulk().add_entity(e);

    pcstr host_comm = host_faction;
    if (host_comm && std::strncmp(host_comm, "actor_", 6) == 0) host_comm += 6;
    xrr_send_disguise_mirror_to(mgr, peer_netid, mgr->get_my_snetid(), host_comm);
    return true;
}

// Full list, equipped items included: the mirror spawns empty. The peer queues
// each set until its mirror comes online.
static void send_join_inventories(XrrNetManager* mgr, u64 peer_netid, CObjectList& list, u32 n)
{
    HSteamNetConnection join_conn = k_HSteamNetConnection_Invalid;
    for (const auto& p : mgr->get_player_manager()->peers())
        if (p.netid == peer_netid) { join_conn = p.conn; break; }

    if (join_conn == k_HSteamNetConnection_Invalid)
        Msg("![xrRazom] EmitJoinSync: no connected peer %llu — inventory sweep dropped",
            peer_netid);

    u32 inv_count = 0;
    if (join_conn != k_HSteamNetConnection_Invalid)
        for (u32 i = 0; i < n; ++i)
        {
            CObject* o = list.o_get_by_iterator(i);
            if (!o) continue;
            if (smart_cast<CActor*>(o)) continue;

            CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
            if (!st) continue;

            const u16 host_id = o->ID();
            if (mgr->dummies().is_dummy(host_id)) continue;
            if (std::strncmp(o->cNameSect().c_str(), "stalker_xrr_proxy", 17) == 0) continue;
            if (!has_any_inventory_item(static_cast<CInventoryOwner*>(st))) continue;

            xrr_send_container_snapshot(join_conn, XrrSnapKind::Npc, host_id,
                                        /*flags=*/0, /*npc_full_list=*/true);
            ++inv_count;
        }
    Msg("[xrRazom][Server] EmitJoinSync: inventory for %u stalkers → peer %llu", inv_count, peer_netid);
}

void xrr_proxy_emit_join_sync_to(XrrNetManager* mgr, u64 peer_netid)
{
    if (!mgr->is_host() || !mgr->is_session_active() || !g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32    n    = list.o_count();

    const u32 joining_proxy_id = mgr->dummies().host_id(peer_netid);

    mgr->online_bulk().begin(peer_netid);
    u32 bulk_count = 0;

    for (u32 i = 0; i < n; ++i)
    {
        CObject* o = list.o_get_by_iterator(i);
        if (!o) continue;

        const u16 host_id = o->ID();
        pcstr     section = o->cNameSect().c_str();

        // Before the class gates: the avatar is CActor-derived and would be dropped.
        // The section checks catch one whose registration hasn't landed yet.
        const bool is_dummy =
            mgr->dummies().is_dummy(host_id) ||
            std::strncmp(section, "stalker_xrr_proxy", 17) == 0 ||
            std::strcmp(section, AVATAR_SECTION) == 0;

        if (is_dummy)
        {
            if (bulk_add_peer_avatar(mgr, o, host_id, section, peer_netid, joining_proxy_id))
                ++bulk_count;
            continue;
        }

        if (smart_cast<CActor*>(o)) continue;

        if (CAI_Crow* crow = smart_cast<CAI_Crow*>(o))
        {
            bulk_add_crow(mgr, crow);
            ++bulk_count;
            continue;
        }

        CCustomMonster* mon = smart_cast<CCustomMonster*>(o);
        if (!mon) continue;

        bulk_add_creature(mgr, mon);
        ++bulk_count;
    }

    if (bulk_add_host_actor(mgr, peer_netid))
        ++bulk_count;

    mgr->online_bulk().flush();
    Msg("[xrRazom][Server] EmitJoinSync: %u entities → peer %llu", bulk_count, peer_netid);

    send_join_inventories(mgr, peer_netid, list, n);
}

// Peer avatar lifecycle

// Written to the CSE before the avatar goes online: CharacterInfo().Init() reads
// them off the trader during net_Spawn, and SetRank/SetReputation need a CObject.
static void seed_proxy_cse(CSE_Abstract* se, pcstr nickname, pcstr visual,
                           const PeerPlayerData* pd)
{
    if (nickname && nickname[0])
    {
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            trader->m_character_name_str = nickname;
            trader->m_character_name     = TranslateName(nickname);
        }
    }

    if (visual && visual[0])
    {
        if (auto* sev = smart_cast<CSE_Visual*>(se))
            sev->set_visual(visual, false);
    }

    if (pd)
    {
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            if (pd->reputation != 0) trader->m_reputation = pd->reputation;
            if (pd->rank != 0)       trader->m_rank       = pd->rank;
        }
    }
}

// Never null. Aliases pd's strings, and the caller still reads it after
// switch_online has run Lua: a handler rewriting them would dangle it.
static pcstr resolve_proxy_community(const PeerPlayerData* pd, pcstr faction)
{
    if (pd && !pd->disguise_faction.empty())
        return pd->disguise_faction.c_str();

    pcstr true_faction = (pd && !pd->faction.empty()) ? pd->faction.c_str() : faction;
    if (true_faction && std::strncmp(true_faction, "actor_", 6) == 0)
        true_faction += 6;
    return true_faction ? true_faction : "";
}

static void pin_proxy_online(CALifeSimulator* alife, CSE_Abstract* se)
{
    // The a-life update queue can hold a level-load burst for seconds; the avatar
    // must exist before the next PLAYER_STATE.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
        alife->switch_online(dyn);

    // Never saved: the peer re-syncs it every level. Cleared after switch_online
    // so create()'s m_bALifeControl branch never sees it.
    if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
        ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    // Position belongs to the owning peer; going offline would drop its PLAYER_STATE.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
    {
        dyn->can_switch_offline(false);
        dyn->can_switch_online(false);
    }
}

// A rejoin is a fresh new_game on the peer, so everything it owned is pushed
// back here. Each RESTORE also arms the matching peer reporter, so an empty
// blob is still sent.
static void restore_peer_session_state(XrrNetManager* mgr, u64 peer_netid, u16 proxy_id,
                                       PeerPlayerData* pd, pcstr applied_comm)
{
    // Nothing unregisters an avatar's RELATION_DATA; a reused id would inherit it.
    RELATION_REGISTRY().ClearRelations(proxy_id);

    if (pd)
    {
        xrr_restore_proxy_relations(proxy_id, *pd);
        pd->proxy_host_id = proxy_id;
    }

    if (applied_comm[0])
        xrr_send_disguise_mirror(mgr, peer_netid, applied_comm);

    xrr_send_disguise_restore(mgr, peer_netid,
                              pd ? pd->disguise_faction.c_str() : "");

    // The evaluator's suspicion inputs belong to the previous incarnation until
    // this one's first PEER_DISGUISE_INPUT.
    if (pd)
        pd->disguise_input_seen = false;

    // Re-seeded lazily against the live post-Init rank/rep: the pre-spawn CSE
    // values read NO_RANK until InitSpecificCharacter, which would ship as fake progress.
    if (pd)
        pd->fwd_base_valid = false;

    // Ahead of the goodwill sync on the same reliable stream.
    xrr_send_community_relations_snapshot(peer_netid);

    xrr_send_relation_sync(proxy_id);

    // Rank/rep are peer-authored; RELATION_SYNC would clobber the live value.
    if (pd)
        xrr_send_peer_progress_restore(mgr, peer_netid, pd->rank, pd->reputation);

    if (pd)
        xrr_send_peer_stats_restore(mgr, peer_netid, pd->stats_blob.c_str());

    if (pd)
        xrr_send_peer_condition_restore(mgr, peer_netid, pd->condition_blob.c_str());

    if (pd)
        for (const auto& var : pd->vars)
            xrr_send_peer_var_push(mgr, peer_netid, var.first.c_str(), var.second.c_str());

    // The party-HUD portrait source; PLAYER_EQUIPPED fires only on change.
    if (pd)
        mgr->dummies().set_armor(peer_netid, pd->armor_section.c_str());

    xrr_player_sync_send_full(mgr, peer_netid);
}

void xrr_proxy_spawn(XrrNetManager* mgr, u64 peer_netid, pcstr nickname, pcstr visual,
                     pcstr faction, pcstr weapon_section, u8 active_slot,
                     float x, float y, float z, u32 lvid, u32 gvid)
{
    if (!mgr->is_host() || !mgr->is_session_active() || !g_pGameLevel) return;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    pcstr proxy_section = proxy_section_for_faction(faction);

    Fvector pos; pos.set(x, y, z);
    pos = find_free_spawn_pos(pos);
    lvid = ai().level_graph().vertex_id(pos);

    // A minted id lets other peers adopt the avatar. The mint returns a reservation
    // and spawning onto a taken id asserts, hence the free. Failure is u16(-1).
    const u16  want    = xrr::idspace::host_mint_possession_id();
    const bool bounded = (want != u16(-1));
    if (bounded)
        Level().Server->FreeID(want, 0);
    CSE_Abstract* se = alife->spawn_item(proxy_section, pos, lvid, gvid,
                                         ALife::_OBJECT_ID(-1), true,
                                         bounded ? want : u16(-1));
    if (!se)
    {
        Msg("![xrRazom][Server] xrr_proxy_spawn: alife create failed for peer %llu", peer_netid);
        return;
    }

    const u16 proxy_id = se->ID;

    PeerPlayerData* pd = mgr->peer_db().find(nickname);
    seed_proxy_cse(se, nickname, visual, pd);

    // Before switch_online, so CharacterInfo().Init picks it up.
    pcstr applied_comm = resolve_proxy_community(pd, faction);
    if (applied_comm[0])
        xrr_seed_cse_community(se, applied_comm);

    mgr->register_player_dummy(peer_netid, proxy_id, proxy_id);

    if (weapon_section && weapon_section[0] && active_slot > 0)
        mgr->dummies().register_proxy_weapon(proxy_id, active_slot, weapon_section);

    pin_proxy_online(alife, se);
    restore_peer_session_state(mgr, peer_netid, proxy_id, pd, applied_comm);

    Msg("[xrRazom][Server] Spawned peer proxy id=%u nick=%s section=%s comm=%s for peer %llu",
        proxy_id, nickname ? nickname : "?", proxy_section,
        applied_comm[0] ? applied_comm : "(none)", peer_netid);
}

void xrr_proxy_release(XrrNetManager* mgr, u64 peer_netid)
{
    if (!mgr->is_host()) return;

    const u32 host_id = mgr->dummies().host_id(peer_netid);
    if (host_id == 0)
    {
        mgr->release_player_dummy(peer_netid);  // clears any partial state
        return;
    }

    xr_string nick = mgr->get_player_manager()->peer_nickname(peer_netid);
    PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());
    if (pd && g_pGameLevel)
    {
        xrr_snapshot_proxy_relations(static_cast<u16>(host_id), *pd);
        xrr_absorb_proxy_progress_drift(static_cast<u16>(host_id), *pd);
    }
    else
        Msg("![xrRazom] xrr_proxy_release: cannot snapshot relations — nick='%s' pd=%p level=%p",
            nick.c_str(), pd, g_pGameLevel);

    // Not a raw alife->release: on an online proxy that leaves it in the world
    // while its id gets recycled.
    if (const CALifeSimulator* ca = ai().get_alife())
    {
        if (ca->objects().object(static_cast<u16>(host_id), true))
            xrr_release_entity(static_cast<u16>(host_id));
    }

    xrr_alife_send_entity_released(mgr, host_id);

    mgr->release_player_dummy(peer_netid);
    u8 dummy_slot; xr_string dummy_sec;
    mgr->dummies().consume_proxy_weapon(static_cast<u16>(host_id), dummy_slot, dummy_sec);

    Msg("[xrRazom][Server] Released peer proxy id=%u for peer %llu", host_id, peer_netid);
}

void xrr_proxy_snapshot_all_relations(XrrNetManager* mgr)
{
    if (!mgr->is_host() || !g_pGameLevel) return;

    for (const auto& peer : mgr->get_player_manager()->peers())
    {
        const u32 host_id = mgr->dummies().host_id(peer.netid);
        if (host_id == 0) continue;
        PeerPlayerData* pd = mgr->peer_db().find(peer.nickname.c_str());
        if (pd)
            xrr_snapshot_proxy_relations(static_cast<u16>(host_id), *pd);
    }
}

u32 xrr_proxy_host_avatar_host_id(const XrrNetManager* mgr)
{
    const u64 h = mgr->online_bulk().inbound_source_netid();
    return h ? mgr->dummies().host_id(h) : 0;
}
