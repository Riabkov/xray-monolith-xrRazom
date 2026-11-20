#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_proxy.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_alife_send.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_id_space.h"
#include "../core/xrr_roles.h"
#include "../player/xrr_player_sync.h"
#include "../sync/xrr_online_bulk.h"
#include "../sync/xrr_squad_rows.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_item_facts_host.h"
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

static u16 host_actor_wire_id()
{
    if (s_host_actor_wire_id != 0)
        return s_host_actor_wire_id;
    if (!g_pGameLevel || !Level().Server)
        return 0;

    // A host reservation, so no peer's lease holds it and the peer's adopt probe clears.
    const u16 minted = xrr::idspace::host_mint_possession_id();
    if (minted == 0 || minted == u16(-1))
    {
        // Not cached, so the next join asks again.
        Msg("![xrRazom][idspace] host-actor wire id mint FAILED (host ids exhausted) — "
            "this join gets no host avatar");
        return 0;
    }
    s_host_actor_wire_id = minted;
    Msg("[xrRazom][idspace] host-actor wire id minted: %u (real actor id stays 0)",
        u32(s_host_actor_wire_id));
    return s_host_actor_wire_id;
}

void xrr_proxy_drop_host_actor_wire_id(const char* reason)
{
    if (!s_host_actor_wire_id)
        return;
    Msg("[xrRazom][idspace] host-actor wire id dropped (%s): %u",
        reason ? reason : "?", u32(s_host_actor_wire_id));
    s_host_actor_wire_id = 0;
}

namespace {

constexpr pcstr AVATAR_SECTION = "xrr_avatar";

} // namespace

static constexpr float OVERLAP_DIST  = 1.5f;
static constexpr float OFFSET_DIST   = 2.0f;
// vertex_id takes the highest node at or below the probe, so a probe at the feet can
// resolve to the floor below; the engine probes at body centre (new_level_vertex_id).
static constexpr float PROBE_LIFT    = 1.0f;

static u32 node_under(const CLevelGraph& lg, float x, float feet_y, float z)
{
    return lg.vertex_id(Fvector().set(x, feet_y + PROBE_LIFT, z));
}

// lvid out: the node under the returned position.
static Fvector find_free_spawn_pos(const Fvector& wanted, u32& lvid)
{
    const CLevelGraph& lg = ai().level_graph();
    lvid = node_under(lg, wanted.x, wanted.y, wanted.z);

    CObject* actor = Level().CurrentEntity();
    if (!actor || !lg.valid_vertex_id(lvid)) return wanted;

    const Fvector& actor_pos = actor->Position();
    if (wanted.distance_to_sqr(actor_pos) > OVERLAP_DIST * OVERLAP_DIST)
        return wanted;

    const u32 start = lvid;
    Fvector best = wanted;
    float   best_dist_sq = 0.f;

    for (int i = 0; i < 8; ++i)
    {
        float angle = float(i) * (PI_MUL_2 / 8.f);
        Fvector candidate;
        candidate.x = wanted.x + OFFSET_DIST * std::cosf(angle);
        candidate.y = wanted.y;
        candidate.z = wanted.z + OFFSET_DIST * std::sinf(angle);

        // A cell with no node on this floor resolves to the floor below; the walk along
        // linked cells rejects that, and walls.
        u32 vertex = node_under(lg, candidate.x, candidate.y, candidate.z);
        if (!lg.valid_vertex_id(vertex) || !lg.check_vertex_in_direction(start, wanted, vertex)) continue;

        float dist_sq = candidate.distance_to_sqr(actor_pos);
        if (dist_sq > best_dist_sq)
        {
            best = candidate;
            best.y = EPS_L + lg.vertex_plane_y(vertex, candidate.x, candidate.z);
            best_dist_sq = dist_sq;
            lvid = vertex;
        }
    }

    if (best_dist_sq == 0.f)
    {
        Msg("[xrRazom] Proxy spawn: no walkable spot beside the host, keeping (%.1f,%.1f,%.1f)",
            wanted.x, wanted.y, wanted.z);
        return wanted;
    }
    Msg("[xrRazom] Proxy spawn adjusted: (%.1f,%.1f,%.1f) -> (%.1f,%.1f,%.1f) dist_to_actor=%.1f",
        wanted.x, wanted.y, wanted.z, best.x, best.y, best.z, best.distance_to(actor_pos));
    return best;
}

// Join-time bulk

static bool bulk_add_peer_avatar(XrrHost& host, CObject* obj, u16 host_id, pcstr section,
                                 u64 peer_netid, u16 joining_proxy_id)
{
    if (host_id == joining_proxy_id) return false;

    const u64 owner_netid = host.net.dummies().peer_netid(host_id);
    if (owner_netid == 0) return false;

    CGameObject*     go   = smart_cast<CGameObject*>(obj);
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj);
    if (!go || !iown) return false;

    pcstr weapon_sec  = "";
    if (PIItem item = iown->inventory().ActiveItem())
        weapon_sec = item->object().cNameSect().c_str();
    const u8 active_slot = static_cast<u8>(iown->inventory().GetActiveSlot());
    pcstr visual_name = obj->cNameVisual().c_str();
    pcstr char_name = "";
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        CSE_Abstract* se = alife->objects().object(host_id, true);
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
            char_name = trader->m_character_name_str.c_str();
    }

    PendingMirrorSpawn entry;
    entry.host_id       = host_id;
    entry.section       = xrr_wire_str(section);
    entry.pos           = go->Position();
    entry.yaw           = xrr_spawn_body_yaw(go);
    entry.gvid          = go->ai_location().game_vertex_id();
    entry.lvid          = go->ai_location().level_vertex_id();
    entry.alive         = 1;
    entry.weap_sec      = xrr_wire_str(weapon_sec);
    entry.weap_slot     = active_slot;
    entry.visual        = xrr_wire_str(visual_name);
    entry.char_name     = xrr_wire_str(char_name);
    entry.body_state    = 1;
    entry.mental_state  = 1;
    entry.movement_type = 2;
    entry.planner_state = XRR_PLANNER_PLAYER_DUMMY;
    entry.owner_netid   = owner_netid;
    host.net.online_bulk().add_entity(entry);

    // The avatar spawns from a faction-neutral section and DISGUISE_MIRROR fires
    // only on change, so a late joiner needs the community seeded.
    pcstr comm = *iown->CharacterInfo().Community().id();
    if (comm && std::strncmp(comm, "actor_", 6) == 0) comm += 6;
    xrr_send_disguise_mirror_to(peer_netid, owner_netid, comm);
    return true;
}

static void bulk_add_crow(XrrHost& host, CAI_Crow* crow)
{
    PendingMirrorSpawn entry;
    entry.host_id = crow->ID();
    entry.section = xrr_wire_str(crow->cNameSect().c_str());
    entry.pos     = crow->Position();
    entry.yaw     = xrr_spawn_body_yaw(crow);
    entry.alive   = crow->g_Alive() ? 1 : 0;
    entry.gvid    = crow->ai_location().game_vertex_id();
    entry.lvid    = crow->ai_location().level_vertex_id();
    host.net.online_bulk().add_entity(entry);
}

static void bulk_add_creature(XrrHost& host, CCustomMonster* mon)
{
    PendingMirrorSpawn entry;
    xrr_fill_creature_record(entry, mon, /*pose_observable=*/true);
    host.net.online_bulk().add_entity(entry);
}

static bool bulk_add_host_actor(XrrHost& host, u64 peer_netid)
{
    CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
    if (!actor || !actor->g_Alive()) return false;

    // Never actor->ID(): that is 0, which every receiver reads as its own actor.
    const u16 wire_id = host_actor_wire_id();
    if (!wire_id) return false;

    const Fvector& pos  = actor->Position();
    const u32      lvid = actor->ai_location().level_vertex_id();
    const u16      gvid = actor->ai_location().game_vertex_id();

    pcstr visual_name = actor->cNameVisual().c_str();
    xr_string weapon_sec;
    u8        active_slot = NO_ACTIVE_SLOT;
    xrr_resolve_avatar_weapon_view(actor, weapon_sec, active_slot);

    // The actor CSE's m_character_name is the section default, not the player's handle.
    pcstr char_name = host.net.get_nickname();

    pcstr host_faction = "";
    if (auto* iown = smart_cast<CInventoryOwner*>(actor))
        host_faction = *iown->CharacterInfo().Community().id();

    u8 host_flags = derive_player_flags(actor);

    PendingMirrorSpawn entry;
    entry.host_id       = wire_id;
    entry.section       = xrr_wire_str(AVATAR_SECTION);
    entry.pos           = pos;
    entry.yaw           = xrr_spawn_body_yaw(actor);
    entry.gvid          = gvid;
    entry.lvid          = lvid;
    entry.alive         = 1;
    entry.weap_sec      = weapon_sec;
    entry.weap_slot     = active_slot;
    entry.visual        = xrr_wire_str(visual_name);
    entry.char_name     = xrr_wire_str(char_name);
    entry.body_state    = 1;
    entry.mental_state  = 1;
    entry.movement_type = 2;
    entry.flags         = host_flags;
    entry.planner_state = XRR_PLANNER_PLAYER_DUMMY;
    entry.owner_netid   = host.net.get_my_snetid();
    host.net.online_bulk().add_entity(entry);

    pcstr host_comm = host_faction;
    if (host_comm && std::strncmp(host_comm, "actor_", 6) == 0) host_comm += 6;
    xrr_send_disguise_mirror_to(peer_netid, host.net.get_my_snetid(), host_comm);
    return true;
}

// The a-life's online set, not Level().Objects: a creature whose client spawn
// antifreeze still holds is online, and its a-life edge went out before Ready.
static void bulk_add_creature_rows(XrrHost& host, u32& entities, u32& creatures, u32& bytes,
                                   xr_vector<u16>& rowed)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;
    for (const auto& kv : alife->objects().objects())
    {
        CSE_ALifeDynamicObject* se = kv.second;
        if (!se->m_bOnline || !xrr_creature_rides_rows(se) || host.net.dummies().is_dummy(static_cast<u16>(se->ID)))
            continue;
        CCustomMonster* live = smart_cast<CCustomMonster*>(Level().Objects.net_Find(static_cast<u16>(se->ID)));
        bytes += host.net.online_bulk().add_creature_rows(se, live && !live->getDestroy() ? live : nullptr);
        rowed.push_back(static_cast<u16>(se->ID));
        ++entities;
        ++creatures;
    }
}

void xrr_proxy_emit_join_sync_to(u64 peer_netid)
{
    XrrHost* const host = xrr_host();
    if (!host || !g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32    count    = list.o_count();

    const u16 joining_proxy_id = host->net.dummies().avatar_id(peer_netid);

    host->net.online_bulk().begin(peer_netid);
    u32 bulk_count = 0;

    for (u32 i = 0; i < count; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj) continue;

        const u16 host_id = obj->ID();
        pcstr     section = obj->cNameSect().c_str();

        // Before the class gates: the avatar is CActor-derived and would be dropped.
        // The section check catches one whose registration hasn't landed yet.
        const bool is_dummy =
            host->net.dummies().is_dummy(host_id) ||
            std::strcmp(section, AVATAR_SECTION) == 0;

        if (is_dummy)
        {
            if (bulk_add_peer_avatar(*host, obj, host_id, section, peer_netid, joining_proxy_id))
                ++bulk_count;
            continue;
        }

        if (smart_cast<CActor*>(obj)) continue;

        if (CAI_Crow* crow = smart_cast<CAI_Crow*>(obj))
        {
            bulk_add_crow(*host, crow);
            ++bulk_count;
            continue;
        }

        CCustomMonster* mon = smart_cast<CCustomMonster*>(obj);
        if (!mon) continue;

        const CALifeSimulator* alife = ai().get_alife();
        if (xrr_creature_rides_rows(alife ? alife->objects().object(host_id, true) : nullptr))
            continue;
        bulk_add_creature(*host, mon);
        ++bulk_count;
    }

    u32 creatures = 0, creature_bytes = 0;
    xr_vector<u16> rowed;
    bulk_add_creature_rows(*host, bulk_count, creatures, creature_bytes, rowed);
    // After the creatures: a squad links members already registered.
    const u32 squads = xrr::squadrows::host_add_join_bulk(host->net.online_bulk());
    bulk_count += squads;

    if (bulk_add_host_actor(*host, peer_netid))
        ++bulk_count;

    host->net.online_bulk().flush();
    // After the flush: a fact must not overtake its holder's rows.
    for (const u16 id : rowed)
        xrr_send_unrowed_children_to(peer_netid, id);
    Msg("[xrRazom][Server] EmitJoinSync: %u entities → peer %llu (%u creatures as rows, %u B; %u squads)",
        bulk_count, peer_netid, creatures, creature_bytes, squads);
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
static void restore_peer_session_state(XrrHost& host, u64 peer_netid, u16 proxy_id,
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
        xrr_send_disguise_mirror(peer_netid, applied_comm);

    xrr_send_disguise_restore(peer_netid,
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
        xrr_send_peer_progress_restore(&host.net, peer_netid, pd->rank, pd->reputation, pd->money);

    if (pd)
        xrr_send_peer_stats_restore(&host.net, peer_netid, pd->stats_blob.c_str());

    if (pd)
        xrr_send_peer_condition_restore(&host.net, peer_netid, pd->condition_blob.c_str());

    if (pd)
        for (const auto& var : pd->vars)
            xrr_send_peer_var_push(&host.net, peer_netid, var.first.c_str(), var.second.c_str());

    // The party-HUD portrait source; PLAYER_EQUIPPED fires only on change.
    if (pd)
        host.net.dummies().set_armor(peer_netid, pd->armor_section.c_str());

    xrr_player_sync_send_full(peer_netid);
}

void xrr_proxy_spawn(u64 peer_netid, pcstr nickname, pcstr visual,
                     pcstr faction, pcstr weapon_section, u8 active_slot,
                     float x, float y, float z, u32 lvid, u32 gvid)
{
    XrrHost* const host = xrr_host();
    if (!host || !g_pGameLevel) return;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    Fvector pos; pos.set(x, y, z);
    pos = find_free_spawn_pos(pos, lvid);

    CSE_Abstract* se = alife->spawn_item(AVATAR_SECTION, pos, lvid, gvid,
                                         ALife::_OBJECT_ID(-1), true, u16(-1));
    if (!se)
    {
        Msg("![xrRazom][Server] xrr_proxy_spawn: alife create failed for peer %llu", peer_netid);
        return;
    }

    const u16 proxy_id = se->ID;

    PeerPlayerData* pd = host->net.peer_db().find(nickname);
    seed_proxy_cse(se, nickname, visual, pd);

    // Before switch_online, so CharacterInfo().Init picks it up.
    pcstr applied_comm = resolve_proxy_community(pd, faction);
    if (applied_comm[0])
        xrr_seed_cse_community(se, applied_comm);

    host->net.register_player_dummy(peer_netid, proxy_id);

    if (weapon_section && weapon_section[0] && active_slot > 0)
        host->net.dummies().register_proxy_weapon(proxy_id, active_slot, weapon_section);

    pin_proxy_online(alife, se);
    restore_peer_session_state(*host, peer_netid, proxy_id, pd, applied_comm);

    Msg("[xrRazom][Server] Spawned peer proxy id=%u nick=%s section=%s comm=%s for peer %llu",
        proxy_id, nickname ? nickname : "?", AVATAR_SECTION,
        applied_comm[0] ? applied_comm : "(none)", peer_netid);
}

void xrr_proxy_release(u64 peer_netid)
{
    XrrHost* const host = xrr_host();
    if (!host) return;
    XrrNetManager& net = host->net;

    const u16 host_id = net.dummies().avatar_id(peer_netid);
    if (host_id == u16(-1))
    {
        net.release_player_dummy(peer_netid);  // clears any partial state
        return;
    }

    xr_string nick = net.get_player_manager()->peer_nickname(peer_netid);
    PeerPlayerData* pd = net.peer_db().find(nick.c_str());
    if (pd && g_pGameLevel)
    {
        xrr_snapshot_proxy_relations(host_id, *pd);
        xrr_absorb_proxy_progress_drift(host_id, *pd);
    }
    else
        Msg("![xrRazom] xrr_proxy_release: cannot snapshot relations — nick='%s' pd=%p level=%p",
            nick.c_str(), pd, g_pGameLevel);

    // Not a raw alife->release: on an online proxy that leaves it in the world
    // while its id gets recycled.
    if (const CALifeSimulator* ca = ai().get_alife())
    {
        if (ca->objects().object(host_id, true))
            xrr_release_entity(host_id);
    }

    xrr_alife_send_entity_released(&net, host_id);

    net.release_player_dummy(peer_netid);
    u8 dummy_slot; xr_string dummy_sec;
    net.dummies().consume_proxy_weapon(host_id, dummy_slot, dummy_sec);

    Msg("[xrRazom][Server] Released peer proxy id=%u for peer %llu", host_id, peer_netid);
}

void xrr_proxy_snapshot_all_relations()
{
    XrrHost* const host = xrr_host();
    if (!host || !g_pGameLevel) return;
    XrrNetManager& net = host->net;

    for (const auto& peer : net.get_player_manager()->peers())
    {
        const u16 host_id = net.dummies().avatar_id(peer.netid);
        if (host_id == u16(-1)) continue;
        PeerPlayerData* pd = net.peer_db().find(peer.nickname.c_str());
        if (pd)
            xrr_snapshot_proxy_relations(host_id, *pd);
    }
}

u32 xrr_proxy_host_avatar_host_id(const XrrNetManager* mgr)
{
    const u64 host_netid = mgr->online_bulk().inbound_source_netid();
    const u16 id = host_netid ? mgr->dummies().avatar_id(host_netid) : u16(-1);
    return id != u16(-1) ? id : 0;
}
