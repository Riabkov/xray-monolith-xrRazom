#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_send.h"
#include "xrr_alife_send.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_id_space.h"
#include "../core/xrr_item_wire.h"
#include "xrr_pda_sync.h"
#include "xrr_possession.h"
#include "xrr_artifact_sync.h"
#include "xrr_container_sync.h"
#include "xrr_heli_sync.h"
#include "xrr_item_facts_host.h"
#include "xrr_mirror_map.h"
#include "xrr_world_objects.h"
#include "xrr_world_seed.h"
#include "xrr_world_rows.h"
#include "xrr_creation_rows.h"
#include "xrr_item_snapshot.h"
#include "xrr_squad_rows.h"
#include "../net/xrr_world_entry.h"
#include "xrr_destroyable_sync.h"
#include "xrr_entity_release.h"
#include "xrr_relation_sync.h"
#include "xrr_wounded.h"
#include "../player/xrr_player_sync.h"
#include "xrr_npc_lock.h"
#include "xrr_zone_state_sync.h"
#include "xrr_npc_info_sync.h"
#include "Level.h"
#include "ai/stalker/ai_stalker.h"
#include "ai_object_location.h"
#include "Inventory.h"
#include "Actor.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_spawn_registry.h"
#include "alife_time_manager.h"
#include "xrServer.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "CustomMonster.h"
#include "InventoryOwner.h"
#include "GameObject.h"
#include "ai/crow/ai_crow.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "../../xrEngine/SkeletonMotions.h"
#include <algorithm>
#include <cstring>

extern bool g_xrr_trace_prop_sync;

// A-Life entity mirroring: host -> peer broadcasts and the engine seams that fire them.

static void send_entity_online(XrrHost& host, const PendingMirrorSpawn& entry)
{
    XrrWriter writer;
    writer.w_u8(XRR_ONLINE_RECORD);
    entry.write(writer);
    xrr_send(host, XrrMsgType::ALIFE_ENTITY_ONLINE, writer.buf);
}

void xrr_alife_send_entity_released(XrrHost& host, u32 host_id)
{
    xrr_npc_flags_forget(static_cast<u16>(host_id));
    XrrWriter writer;
    writer.w_u32(host_id);
    xrr_send(host, XrrMsgType::ENTITY_RELEASED, writer.buf);
}

void xrr_send_entity_released(u16 host_id)
{
    if (XrrHost* host = xrr_host())
        xrr_alife_send_entity_released(*host, host_id);
}

// NPC flags are kept, unlike on release: the host keeps the entity, and a
// re-online with default flags would strip e.g. a trader mirror's TRADER.
static void send_entity_offline(XrrHost& host, u32 host_id)
{
    XrrWriter writer;
    writer.w_u32(host_id);
    // Connected, not Ready: a peer mid-rejoin may already hold this entity from
    // the (equally ungated) join snapshot.
    xrr_send(host, XrrMsgType::ENTITY_OFFLINE, writer.buf);
}

// id 0 names each machine's own actor, so the host actor travels as
// XRR_PARENT_HOST_ACTOR. Keyed on the id, not CurrentEntity(): possession can repoint that.
static u16 wire_killer_id(CGameObject* killer)
{
    if (!killer) return u16(-1);
    const u16 kid = static_cast<u16>(killer->ID());
    return (kid == 0) ? XRR_PARENT_HOST_ACTOR : kid;
}

// A peer has no mirror of its own avatar, so the killing peer gets XRR_ITEM_DEST_SELF.
// The position lets a peer holding the victim offline online the corpse where it fell.
static void send_npc_died(XrrHost& host, CGameObject* victim, u16 killer_id, u64 self_netid)
{
    const Fvector pos = victim->Position();
    auto build = [&](u16 kid)
    {
        XrrWriter writer;
        writer.w_u32(victim->ID());
        writer.w_u16(kid);
        writer.w_vec3(pos);
        writer.w_u32(victim->ai_location().level_vertex_id());
        writer.w_u16(victim->ai_location().game_vertex_id());
        return writer.buf;
    };

    if (!self_netid)
    {
        xrr_send(host, XrrMsgType::NPC_DIED, build(killer_id));
        return;
    }

    const xr_vector<u8> self_buf  = build(XRR_ITEM_DEST_SELF);
    const xr_vector<u8> other_buf = build(killer_id);
    auto* pm = host.net.get_player_manager();
    for (const auto& info : pm->peers())
    {
        if (!pm->is_ready(info.netid)) continue;   // the row's Ready reach
        xrr_send_to_conn(info.conn, XrrMsgType::NPC_DIED,
                         info.netid == self_netid ? self_buf : other_buf);
    }
}

static void send_peer_npc_killed(XrrPeer& peer, u16 npc_id)
{
    XrrWriter writer;
    writer.w_u64(peer.net.get_my_snetid());
    writer.w_u16(npc_id);
    xrr_send(peer, XrrMsgType::PEER_NPC_KILLED, writer.buf);
}

void xrr_alife_send_artifact_paths()
{
    XrrHost* host = xrr_host();
    if (!host || host->net.get_player_manager()->peers().empty()) return;
    lua_State* const L = host->net.lua_state();
    if (!L) return;

    if (!xrr_lua_collect_table(L, "xrr_collect_artifact_paths",
                               "xrr_alife_send_artifact_paths: xrr_collect_artifact_paths()"))
        return;

    int idx = 1;

    lua_rawgeti(L, -1, idx++);
    const u16 count = static_cast<u16>(lua_tointeger(L, -1));
    lua_pop(L, 1);

    XrrWriter writer;
    writer.w_u16(count);

    for (u16 i = 0; i < count; ++i)
        xrr_write_artifact_path_entry(L, idx, writer);

    lua_pop(L, 1);  // result table

    xrr_send(*host, XrrMsgType::JOIN_ARTIFACT_PATHS, writer.buf);
}

void xrr_alife_send_npc_weapon_change(XrrHost& host, u32 host_id, pcstr section, u8 slot)
{
    XrrWriter writer;
    writer.w_u16(static_cast<u16>(host_id));
    writer.w_str(section);
    writer.w_u8(slot);
    host.net.ai_broadcast().queue_edge(host, XrrMsgType::ALIFE_NPC_WEAPON_CHANGE, writer.buf);
}

// NPC script animation replication

void xrr_send_npc_script_anim(u16 npc_id, pcstr anim, u8 flags)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    if (!anim || !anim[0]) return;

    if ((flags & 0x01u) && g_pGameLevel)
    {
        CObject* obj = Level().Objects.net_Find(npc_id);
        auto* ka = obj ? smart_cast<IKinematicsAnimated*>(obj->Visual()) : nullptr;
        const MotionID motion = ka ? ka->ID_Cycle_Safe(anim) : MotionID();
        if (motion.valid() && !ka->LL_GetMotionDef(motion)->StopAtEnd())
            flags |= XRR_SCRIPT_ANIM_LOOPED;
    }

    u8 name_len = static_cast<u8>(std::min(std::strlen(anim), size_t(255)));
    XrrWriter writer;
    writer.w_u16(npc_id);
    writer.w_u8(flags);
    writer.w_u8(name_len);
    writer.w_raw(anim, name_len);
    xrr_send(*host, XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, writer.buf);
}

void xrr_send_npc_script_anim_clear(u16 npc_id)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    XrrWriter writer;
    writer.w_u16(npc_id);
    writer.w_u8(0xFFu);  // sentinel: clear all script animations
    writer.w_u8(0u);
    xrr_send(*host, XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, writer.buf);
}

// Every enable_attachable_item call that flips the flag lands here: state_mgr props,
// sr_light's head torch, xr_effects detectors.
void xrr_on_npc_item_attach(u16 owner_id, u16 item_id)
{
    if (!xrr_host()) return;

    if (!g_pGameLevel) return;
    CObject* obj = Level().Objects.net_Find(owner_id);
    if (!obj) return;
    if (!smart_cast<CAI_Stalker*>(obj)) return;

    if (g_xrr_trace_prop_sync)
    {
        CAttachmentOwner* owner = smart_cast<CAttachmentOwner*>(obj);
        CInventoryItem*   itm   = smart_cast<CInventoryItem*>(Level().Objects.net_Find(item_id));
        Msg("[xrRazom][prop] HOST state npc=%u item=%u sec=%s %s", owner_id, item_id,
            itm ? itm->object().cNameSect().c_str() : "<none>",
            (owner && itm && owner->attached(itm)) ? "ATTACHED" : "DETACHED");
    }
    xrr_broadcast_item_state(item_id, INV_F_ATTACHED);
}

static void peer_on_object_net_spawn(XrrPeer& peer, CGameObject* obj)
{
    // Mirrors spawn flCanSave=FALSE on the SE; net_Spawn copies it into the cached
    // server flags CGrenade::Useful reads live. Only the cache is repaired: saves read the SE.
    // Held items too: a later drop does not re-run net_Spawn.
    if (smart_cast<CInventoryItem*>(obj) && !obj->TestServerFlag(CSE_ALifeObject::flCanSave))
        obj->SetServerFlag(CSE_ALifeObject::flCanSave, TRUE);

    // Zone state can arrive before its object: a creation row or the peer's own switch-online may not have spawned it yet.
    XrrZoneStateSync::apply_pending(obj);
    peer.net.mirrors().on_mirror_net_spawn(obj->ID());
    XrrNpcInfoSync::on_mirror_net_spawn(obj);
    if (smart_cast<CInventoryItem*>(obj))
        xrr_refresh_open_partner_on_arrival(obj->ID());
}

static void host_on_object_net_spawn(XrrHost& host, CGameObject* obj)
{
    // Before the CActor bail below: the dummy is CActor-derived (CXrrPeerAvatar).
    {
        const u16 dummy_id = obj->ID();
        const bool is_dummy =
            host.net.dummies().is_dummy(dummy_id) ||
            std::strcmp(obj->cNameSect().c_str(), "xrr_avatar") == 0;

        if (is_dummy)
        {
            const u64 owner_netid = host.net.dummies().peer_netid(dummy_id);
            if (owner_netid != 0)
            {
                if (auto* iown = smart_cast<CInventoryOwner*>(obj))
                {
                    pcstr weapon_sec  = "";
                    if (PIItem item = iown->inventory().ActiveItem())
                        weapon_sec = item->object().cNameSect().c_str();
                    const u8 active_slot = static_cast<u8>(iown->inventory().GetActiveSlot());
                    pcstr visual_name = obj->cNameVisual().c_str();
                    pcstr char_name   = "";
                    if (const CALifeSimulator* alife = ai().get_alife())
                    {
                        CSE_Abstract* se = alife->objects().object(dummy_id, true);
                        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                            char_name = trader->m_character_name_str.c_str();
                    }
                    PendingMirrorSpawn entry;
                    entry.host_id       = dummy_id;
                    entry.section       = xrr_wire_str(obj->cNameSect().c_str());
                    entry.pos           = obj->Position();
                    entry.yaw           = xrr_spawn_body_yaw(obj);
                    entry.gvid          = obj->ai_location().game_vertex_id();
                    entry.lvid          = obj->ai_location().level_vertex_id();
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
                    send_entity_online(host, entry);
                }
            }

            u8        qslot = 0;
            xr_string qsec;
            if (host.net.dummies().consume_proxy_weapon(dummy_id, qslot, qsec))
                host.net.mirrors().ensure_weapon(dummy_id, qslot, qsec.c_str());
            return;
        }
    }

    if (smart_cast<CActor*>(obj)) return;

    // A crow is a CEntity, not a CCustomMonster, yet mirrors as an entity.
    if (CAI_Crow* crow = smart_cast<CAI_Crow*>(obj))
    {
        PendingMirrorSpawn entry;
        entry.host_id = obj->ID();
        entry.section = xrr_wire_str(obj->cNameSect().c_str());
        entry.pos     = obj->Position();
        entry.yaw     = xrr_spawn_body_yaw(obj);
        entry.gvid    = crow->ai_location().game_vertex_id();
        entry.lvid    = crow->ai_location().level_vertex_id();
        entry.alive   = crow->g_Alive() ? 1 : 0;
        send_entity_online(host, entry);
        return;
    }

    // Both channels filter by SE type; only the matching one emits.
    if (!smart_cast<CCustomMonster*>(obj))
    {
        xrr_on_world_item_online(obj->ID());
        xrr_on_world_object_online(obj->ID());
        return;
    }
    CCustomMonster* mon = smart_cast<CCustomMonster*>(obj);

    const u16 host_id = obj->ID();

    host.net.ai_broadcast().add_alive_npc(static_cast<u32>(host_id));

    // A row creature's online went out at its a-life edge.
    const CALifeSimulator* alife = ai().get_alife();
    if (!xrr_creature_rides_rows(alife ? alife->objects().object(host_id, true) : nullptr))
    {
        PendingMirrorSpawn entry;
        // Derived-class spawn work and the script binder run after this seam: no pose yet.
        xrr_fill_creature_record(entry, mon, /*pose_observable=*/false);
        send_entity_online(host, entry);
    }

    // RELATION_SYNC covered only then-online stalkers.
    if (smart_cast<CAI_Stalker*>(obj))
        xrr_send_npc_goodwill_on_online(host_id);
}

void xrr_on_object_net_spawn(CGameObject* obj)
{
    if (!obj) return;

    // A spawn on a destroyed-objects id means the id was recycled; prune before
    // any session gate so a late joiner's replay never sees the stale entry.
    xrr_destroyed_prune(obj->ID());

    // CActor::net_Spawn assigns g_actor before this seam. Ahead of the session
    // gate: the wounded debug gate arms the feature solo too.
    if (obj == static_cast<CGameObject*>(g_actor))
        xrr_wounded_on_local_actor_spawn();

    if (XrrHost* host = xrr_host())
        host_on_object_net_spawn(*host, obj);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_object_net_spawn(*peer, obj);
}

// ENTITY_OFFLINE is explicit: save-load and transitions offline entities inside
// the bubble, where peer-side distance offlining would strand a frozen mirror.
// The class test is on the entity: a creature whose client spawn antifreeze still
// holds has no object yet, but its online already went out.
static void xrr_on_alife_npc_offline(u16 id)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    if (host->net.dummies().is_dummy(id)) return;

    if (!g_pGameLevel) return;
    const CALifeSimulator* alife = ai().get_alife();
    CSE_Abstract* se = alife ? alife->objects().object(id, true) : nullptr;
    if (!se || !se->cast_creature_abstract() || smart_cast<CSE_ALifeCreatureActor*>(se)) return;

    host->net.ai_broadcast().prune_entity(static_cast<u32>(id));
    send_entity_offline(*host, static_cast<u32>(id));
}

void xrr_on_alife_object_offline(u16 id)
{
    xrr_on_world_item_offline(id);
    xrr_on_world_object_offline(id);
    xrr_on_alife_npc_offline(id);
}

void xrr_on_server_object_destroy(u16 object_id, u16 parent_at_destroy)
{
    xrr_on_world_item_destroy(object_id, parent_at_destroy);
    xrr_on_world_object_destroy(object_id);
}

void xrr_on_server_item_reject(u16 item_id, u16 parent_id)
{
    xrr_on_world_item_reject(item_id, parent_id);
    xrr_note_avatar_item_reject(item_id, parent_id);
}

// Runs on the a-life thread with mtALife, as the offline edge does; it never
// overlaps FrameMove. A host level load onlines every creature before any peer is ready.
void xrr_on_alife_npc_online(u16 id)
{
    XrrHost* host = xrr_host();
    if (!host || !g_pGameLevel) return;

    const CALifeSimulator* alife = ai().get_alife();
    CSE_ALifeDynamicObject* root = alife ? alife->objects().object(id, true) : nullptr;
    if (!xrr_creature_rides_rows(root) || host->net.dummies().is_dummy(id)) return;
    // Its loadout rides this edge or a joiner's bulk, never single creation rows.
    xrr_creation_rows_forget_subtree(root);

    auto* pm = host->net.get_player_manager();
    bool any_ready = false;
    for (const auto& info : pm->peers())
        if (pm->is_ready(info.netid)) { any_ready = true; break; }
    if (!any_ready) return;

    XrrWriter writer;
    xrr_write_creature_online_entry(writer, root, nullptr);
    if (writer.buf.size() > XRR_ONLINE_ENTRY_MAX_BYTES)
    {
        Msg("![xrRazom][rows] creature online: id=%u sec=%s is %u B, over the message cap — not sent",
            u32(id), root->s_name.c_str(), u32(writer.buf.size()));
        return;
    }
    for (const auto& info : pm->peers())
        if (pm->is_ready(info.netid))
            xrr_send_to_conn(info.conn, XrrMsgType::ALIFE_ENTITY_ONLINE, writer.buf);
    Msg("[xrRazom][rows] creature online: id=%u sec=%s, %u B", u32(id), root->s_name.c_str(), u32(writer.buf.size()));
}

// STATIC_RELEASED

static constexpr u32 RELEASE_LOGS_PER_SECOND = 16;

// A host mod sweep releases hundreds in one burst. Returns the slot's 1-based count
// this second.
struct ReleaseLogBudget { u32 second = 0, logged = 0; };
static u32 release_log_tick(ReleaseLogBudget& budget)
{
    const u32 second = Device.dwTimeGlobal / 1000;
    if (second != budget.second) { budget.second = second; budget.logged = 0; }
    return ++budget.logged;
}

// The section rides along so a stale id can't kill an unrelated successor.
static void xrr_broadcast_static_released(XrrHost& host, u16 id, pcstr section)
{
    if (!host.net.has_active_peers()) return;

    XrrWriter writer;
    writer.w_u16(1);
    writer.w_u16(id);
    writer.w_str(section);
    // A joiner's rows were cut before this release.
    xrr_send(host, XrrMsgType::STATIC_RELEASED, writer.buf);

    static ReleaseLogBudget s_budget;
    const u32 count = release_log_tick(s_budget);
    if (count <= RELEASE_LOGS_PER_SECOND)
        Msg("[xrRazom][idspace] STATIC_RELEASED: id=%u section=%s", u32(id), section);
    else if (count == RELEASE_LOGS_PER_SECOND + 1)
        Msg("[xrRazom][idspace] STATIC_RELEASED: more this second, not logged");
}

// Peer build (CALifeSurgeManager::spawn_new_objects)

// Main thread only, between xrr_peer_build_begin and xrr_peer_build_end.
static bool s_build_active = false;

void xrr_peer_build_begin(xr_vector<ALife::_SPAWN_ID>& spawns)
{
    s_build_active = false;
    if (!xrr_peer() || !xrr::worldrows::peer_rows_ok()) return;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;
    const auto& graph = alife->spawns().spawns();

    // The rows bring every non-creature; the only creature leaf is the actor.
    xr_vector<ALife::_SPAWN_ID> kept;
    for (ALife::_SPAWN_ID sid : spawns)
    {
        const auto* vertex = graph.vertex(sid);
        if (vertex && vertex->data()->object().cast_creature_abstract())
            kept.push_back(sid);
    }
    Msg("[xrRazom][rows] peer build: %u of %u spawn points kept (creatures), the rest from rows",
        u32(kept.size()), u32(spawns.size()));
    spawns.swap(kept);

    xrr::idspace::peer_prepare_world_ids("peer build (rows)");

    // Rows carry host-timeline CTime fields. game_sv_Single::alife() is still null
    // inside new_game, so the clock moves here directly; the world step keeps tf.
    u64 host_ms = 0; float tf = 1.f; u32 recv_ms = 0;
    if (xrr_world_entry().peek_pending_clock(host_ms, tf, recv_ms))
    {
        CALifeTimeManager& tm = const_cast<CALifeSimulator*>(alife)->time_manager();
        const u64 local = tm.game_time();
        u64 delta = host_ms > local ? host_ms - local : 0;
        Msg("[xrRazom][rows] peer build: clock %+.3f game-sec to the host's", double(delta) / 1000.0);
        while (delta)
        {
            const u32 chunk = delta > 0xFFFFFFFFull ? 0xFFFFFFFFu : u32(delta);
            tm.change_game_time(chunk);
            delta -= chunk;
        }
    }

    s_build_active = true;
}

void xrr_peer_build_end()
{
    xrr_peer_build_rows();
    s_build_active = false;
}

bool xrr_peer_world_build_active()
{
    return s_build_active;
}

void xrr_handle_static_released(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    if (!ai().get_alife()) return;

    u16 applied = 0;
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const u16 id = rd.r_u16();
        XrrStrView section = rd.r_str();

        // Before the presence test: a queued fixture has no local entity yet.
        xrr::creationrows::peer_forget(id);
        xrr::worldseed::forget_pending_mutation(id);
        XrrZoneStateSync::forget(id);
        xrr_heli_forget(id);
        XrrPdaSync::forget_stash_object(id);
        xrr::squadrows::peer_forget(id);
        xrr_world_objects_peer_forget(id);

        CSE_Abstract* se = ai().alife().objects().object(id, true);
        if (!se) continue;
        if (0 != std::strncmp(se->s_name.c_str(), section.ptr, section.len)
            || se->s_name.size() != section.len)
        {
            Msg("![xrRazom][idspace] STATIC_RELEASED id=%u section mismatch (local=%s wire=%.*s) — skipped",
                u32(id), se->s_name.c_str(), (int)section.len, section.ptr);
            continue;
        }
        xrr_release_entity(id);
        ++applied;
    }
    static ReleaseLogBudget s_budget;
    if ((count > 1 || applied) && release_log_tick(s_budget) <= RELEASE_LOGS_PER_SECOND)
        Msg("[xrRazom][idspace] STATIC_RELEASED: %u/%u applied", applied, count);
}

// ENTITY_RELEASED also invalidates everything queued against the id, ahead of any
// re-mint. Takes the SE, not the id, so the creature test works offline.
void xrr_on_alife_entity_release(class CSE_Abstract* se)
{
    if (!se) return;
    xrr_task_shadow_forget(static_cast<u16>(se->ID));
    xrr_world_rows_forget(static_cast<u16>(se->ID));
    xrr_forget_pending_scope(static_cast<u16>(se->ID));
    xrr::worldseed::forget_pending_blob(static_cast<u16>(se->ID));
    XrrPdaSync::forget_stash_object(static_cast<u16>(se->ID));

    if (xrr_peer_world())
        xrr::squadrows::peer_forget_links(static_cast<u16>(se->ID));
    XrrHost* host = xrr_host();
    if (!host) return;

    // An offline release never reaches Process_event_destroy's forget. Before the
    // level-unload guard: a recycled id must not inherit the suppression.
    xrr_world_seed_forget(static_cast<u16>(se->ID));
    xrr_creation_rows_forget(static_cast<u16>(se->ID));

    // g_pGameLevel goes null first in level unload; skip that release flood.
    if (!g_pGameLevel) return;

    // Most fixture classes have no remove message, and a parentless offline release
    // has no other voice; children ride their root's or ITEM_REMOVE.
    if (!se->cast_creature_abstract())
    {
        const CSE_ALifeObject* obj = smart_cast<const CSE_ALifeObject*>(se);
        const bool squad = smart_cast<const CSE_ALifeOnlineOfflineGroup*>(se) != nullptr;
        const bool offline_root = obj && !obj->m_bOnline && se->ID_Parent == u16(-1) && !squad;
        // The host releases many sim squads no peer ever held.
        const bool held_squad = squad && xrr::squadrows::host_held(static_cast<u16>(se->ID));
        if (squad)
            xrr::squadrows::host_forget(static_cast<u16>(se->ID));
        if (se->m_tSpawnID != ALife::_SPAWN_ID(-1) || xrr_is_static_world_seed_se(se)
            || offline_root || held_squad)
            xrr_broadcast_static_released(*host, static_cast<u16>(se->ID), se->s_name.c_str());
        return;
    }

    const u16 id = static_cast<u16>(se->ID);
    if (host->net.dummies().is_dummy(id)) return;   // proxy teardown owns dummy release

    host->net.ai_broadcast().prune_entity(static_cast<u32>(id));
    host->net.corpse_broadcast().on_object_removed(static_cast<u16>(id));
    xrr_alife_send_entity_released(*host, static_cast<u32>(id));
}

static void host_on_entity_die(XrrHost& host, CGameObject* victim, CGameObject* killer)
{
    Msg("[xrRazom] xrr_on_entity_die HOST: id=%u section=%s",
        victim->ID(), victim->cNameSect().c_str());

    host.net.ai_broadcast().prune_entity(static_cast<u32>(victim->ID()));

    // A dummy's death rides PLAYER_DIED; NPC_DIED too would Die() it twice on peers.
    if (host.net.dummies().is_dummy(victim->ID())) return;

    // An avatar killer is the one case the recipient cannot address itself.
    const u16 kid = killer ? static_cast<u16>(killer->ID()) : u16(-1);
    const u64 self_netid = (killer && host.net.dummies().is_dummy(kid))
                           ? host.net.dummies().peer_netid(kid) : 0;
    send_npc_died(host, victim, wire_killer_id(killer), self_netid);

    // Safe before the ragdoll shell is active: the tick re-validates.
    host.net.corpse_broadcast().register_corpse(victim->ID());
}

// A mirror that died locally. A host-driven death is not echoed back.
static void peer_on_entity_die(XrrPeer& peer, CGameObject* victim)
{
    if (!xrr_is_npc_mirror(victim) || xrr_host_death_in_flight(victim->ID())) return;
    send_peer_npc_killed(peer, victim->ID());
}

void xrr_on_entity_die(CGameObject* victim, CGameObject* killer)
{
    if (!victim) return;
    xrr_wounded_notify_death(victim);
    if (smart_cast<CActor*>(victim))
    {
        // Avatars are CActor too; only the local player's death goes out.
        if (victim == static_cast<CGameObject*>(g_actor))
            xrr_player_sync_on_local_death();
        return;
    }

    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;

    XrrNetManager& net = host ? host->net : peer->net;
    net.phys_broadcast().on_object_destroyed(victim->ID());

    XrrPdaSync::on_entity_died(victim->ID());

    if (host)
        host_on_entity_die(*host, victim, killer);
    else
        peer_on_entity_die(*peer, victim);
}

static void peer_on_crow_die(XrrPeer& peer, CGameObject* crow)
{
    if (!xrr_is_npc_mirror(crow) || xrr_host_death_in_flight(crow->ID())) return;

    peer.net.mirrors().on_mirror_died(crow->ID());
    send_peer_npc_killed(peer, crow->ID());
}

// CAI_Crow is not a CEntityAlive, so xrr_on_entity_die never fires for it.
void xrr_on_crow_die(CGameObject* crow)
{
    if (!crow) return;

    // No killer: CAI_Crow::Die's caller is not on this seam, and nothing reads it.
    if (XrrHost* host = xrr_host())
        send_npc_died(*host, crow, u16(-1), 0);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_crow_die(*peer, crow);
}
