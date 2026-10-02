#include "stdafx.h"
#include "pch_script.h"
#include "xrr_join_sync.h"
#include "xrr_container_sync.h"
#include "xrr_item_join.h"
#include "xrr_world_objects.h"
#include "xrr_destroyable_sync.h"
#include "xrr_physics_sync.h"
#include "xrr_heli_sync.h"
#include "xrr_telekinesis_sync.h"
#include "xrr_achievement_sync.h"
#include "xrr_artifact_sync.h"
#include "xrr_route_sync.h"
#include "xrr_encyclopedia_sync.h"
#include "xrr_zone_state_sync.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_info_filter.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_emission_wire.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "xrr_pstor_serialize.h"
#include "xrr_pstor_essentials.h"
#include "xrr_peer_pstor.h"
#include "xrr_pda_sync.h"
#include "xrr_join_chunk.h"
#include "ai_space.h"
#include "script_engine.h"
#include "alife_simulator.h"
#include "alife_time_manager.h"
#include "alife_graph_registry.h"
#include "alife_registry_container.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "GamePersistent.h"
#include "GametaskManager.h"
#include "Level.h"
#include "InventoryBox.h"
#include "game_graph.h"
#include "level_graph.h"
#include "../../xrEngine/xr_object_list.h"
#include "../net/xrr_net_manager.h"
#include "xrr_trade_sync.h"
#include "ai/trader/ai_trader.h"
#include "InventoryOwner.h"
#include "Inventory.h"
#include "../../CustomZone.h"
#include "../../TorridZone.h"
#include "../../../xrEngine/objectanimator.h"
#include <cstring>

int g_xrr_pstor_dump_dropped = 0;

namespace XrrJoinSync
{

void info_portions(HSteamNetConnection conn, u64 netid)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    const CSE_ALifeCreatureActor* actor = alife->graph().actor();
    if (!actor) return;

    const KNOWN_INFO_VECTOR* portions =
        alife->registry().get<CInfoPortionRegistry>().object(actor->ID);
    if (!portions || portions->empty()) return;

    // Same filter as the live sends: the bulk replays every give the peer missed.
    xr_vector<const char*> names;
    names.reserve(portions->size());
    for (const auto& p : *portions)
        if (!xrr::infofilter::is_local(p.c_str()))
            names.push_back(p.c_str());
    if (names.empty()) return;

    JoinBulkChunker c(conn, XrrMsgType::JOIN_INFO_PORTIONS);
    for (const char* n : names)
    {
        c.next_entry();
        c.w.w_str(n);
    }
    const u32 total = c.finish();
    Msg("[xrRazom] SyncJoinInfoPortions: %u portions (%u chunks) → peer %llu",
        total, c.chunks(), netid);
}

void actor_pstor(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    if (!xrr_lua_collect_table(L, "xrr_get_actor_pstor", "SyncJoinActorPstor: xrr_get_actor_pstor()"))
        return;
    // stack: pstor_table

    const bool verbose = g_xrr_pstor_dump_dropped != 0;
    u32 dropped = 0;
    xr_string dropped_keys;

    JoinBulkChunker c(conn, XrrMsgType::JOIN_ACTOR_PSTOR);
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        if (lua_isstring(L, -2))
        {
            size_t klen = 0;
            const char* key = lua_tolstring(L, -2, &klen);
            int vt = lua_type(L, -1);

            if (vt != LUA_TFUNCTION && vt != LUA_TUSERDATA && vt != LUA_TTHREAD)
            {
                if (XrrPstorEssentials::is_essential(key, klen) &&
                    !XrrPstorEssentials::is_local_task_key(key, klen))
                {
                    c.next_entry();
                    pstor_write_lua_str(c.w, key, klen);
                    pstor_write_value(c.w, L, -1, 3);
                }
                else
                {
                    ++dropped;
                    if (verbose)
                    {
                        if (dropped_keys.size() > 200)
                        {
                            Msg("[xrRazom] SyncJoinActorPstor dropped: %s", dropped_keys.c_str());
                            dropped_keys.clear();
                        }
                        if (!dropped_keys.empty()) dropped_keys += ", ";
                        dropped_keys += key;
                    }
                }
            }
        }
        lua_pop(L, 1);
    }

    lua_pop(L, 1);  // pstor_table

    const u32 total = c.finish();
    Msg("[xrRazom] SyncJoinActorPstor: %u essentials (%u dropped by ownership filter) (%u chunks) → peer %llu",
        total, dropped, c.chunks(), netid);
    if (verbose && !dropped_keys.empty())
        Msg("[xrRazom] SyncJoinActorPstor dropped: %s", dropped_keys.c_str());
}

bool xrr_task_is_local(pcstr task_id)
{
    if (!task_id || !*task_id) return false;
    lua_State* L = ai().script_engine().lua();
    if (!L) return false;

    lua_getglobal(L, "xrr_local_tasks");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return false; }
    lua_getfield(L, -1, task_id);
    const bool is_local = lua_toboolean(L, -1) != 0;
    lua_pop(L, 2);
    return is_local;
}

void tasks(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    lua_getglobal(L, "task_manager");
    if (!lua_istable(L, -1))
    {
        Msg("[xrRazom] SyncJoinTasks: task_manager global is type %d (not table)", lua_type(L, -1));
        lua_pop(L, 1); return;
    }

    lua_getfield(L, -1, "get_task_manager");
    if (!lua_isfunction(L, -1))
    {
        Msg("[xrRazom] SyncJoinTasks: get_task_manager field is type %d (not function)", lua_type(L, -1));
        lua_pop(L, 2); return;
    }
    if (!xrr_lua_pcall(L, 0, 1, "SyncJoinTasks: get_task_manager()"))
    {
        lua_pop(L, 1); return;  // module
    }
    if (lua_isnil(L, -1))
    {
        Msg("[xrRazom] SyncJoinTasks: get_task_manager() returned nil");
        lua_pop(L, 2); return;
    }

    lua_getfield(L, -1, "task_info");
    if (!lua_istable(L, -1))
    {
        Msg("[xrRazom] SyncJoinTasks: task_info not a table (type=%d)", lua_type(L, -1));
        lua_pop(L, 3); return;
    }
    // stack: module, tm, task_info

    JoinBulkChunker c(conn, XrrMsgType::JOIN_TASK_BULK);
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        // Values are luabind userdata; lua_getfield goes through their __index.
        if (lua_isstring(L, -2) && (lua_istable(L, -1) || lua_isuserdata(L, -1)))
        {
            size_t id_len = 0;
            const char* task_id = lua_tolstring(L, -2, &id_len);

            // The engine task registry, not the Lua entry's .t, which stays nil after a
            // host save-load until the binder's first tick. It also skips repeat-timeout
            // entries, whose Lua record outlives the engine task.
            if (task_id && !xrr_task_is_local(task_id)
                && Level().GameTaskManager().HasGameTask(task_id, true))
            {
                lua_getfield(L, -1, "task_giver_id");
                u32 giver_id = lua_isnil(L, -1) ? 65535u
                                                 : static_cast<u32>(lua_tointeger(L, -1));
                lua_pop(L, 1);

                lua_getfield(L, -1, "stage");
                u16 stage = lua_isnil(L, -1) ? u16(0)
                                              : static_cast<u16>(lua_tointeger(L, -1));
                lua_pop(L, 1);

                lua_getfield(L, -1, "current_target");
                u32 target_id = lua_isnil(L, -1) ? 0u
                                                  : static_cast<u32>(lua_tointeger(L, -1));
                lua_pop(L, 1);

                const u32 anchor = resolve_task_marker_anchor(target_id);
                c.next_entry();
                pstor_write_lua_str(c.w, task_id, id_len);
                c.w.w_u32(giver_id);
                c.w.w_u16(stage);
                c.w.w_u32(anchor);
                task_shadow_of(anchor).write(c.w);

                // Host-resolved text: the peer's own title/descr functors read
                // machine-local state. An empty string means the host had none.
                lua_getfield(L, -1, "current_title");
                size_t      t_len = 0;
                const char* t_str = lua_tolstring(L, -1, &t_len);
                pstor_write_lua_str(c.w, t_str ? t_str : "", t_str ? t_len : 0);
                lua_pop(L, 1);

                lua_getfield(L, -1, "current_descr");
                size_t      d_len = 0;
                const char* d_str = lua_tolstring(L, -1, &d_len);
                pstor_write_lua_str(c.w, d_str ? d_str : "", d_str ? d_len : 0);
                lua_pop(L, 1);

                Msg("[xrRazom] SyncJoinTasks: task=%.*s giver=%u stage=%u target=%u anchor=%u",
                    static_cast<int>(id_len), task_id, giver_id, stage, target_id, anchor);
            }
        }
        lua_pop(L, 1);  // pop value; keep key for next lua_next
    }

    lua_pop(L, 3);  // task_info, tm, module

    const u32 total = c.finish();
    if (total == 0)
    {
        Msg("[xrRazom] SyncJoinTasks: 0 tasks synced → peer %llu", netid);
        return;
    }
    Msg("[xrRazom] SyncJoinTasks: %u tasks (%u chunks) → peer %llu", total, c.chunks(), netid);
}

void difficulty(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    lua_getglobal(L, "alife_storage_manager");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_getfield(L, -1, "get_state");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 2); return; }
    if (!xrr_lua_pcall(L, 0, 1, nullptr)) { lua_pop(L, 1); return; }
    if (lua_isnil(L, -1)) { lua_pop(L, 2); return; }

    XrrWriter w;

    lua_getfield(L, -1, "diff_game");
    pstor_write_value(w, L, -1, 1);
    lua_pop(L, 1);

    lua_getfield(L, -1, "diff_eco");
    pstor_write_value(w, L, -1, 1);
    lua_pop(L, 1);

    // A standalone scalar on the alife state, not part of diff_eco.
    lua_getfield(L, -1, "trader_buy_condition_override");
    pstor_write_value(w, L, -1, 1);
    lua_pop(L, 1);

    lua_pop(L, 2);  // state, module

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_DIFFICULTY, w.buf);
    Msg("[xrRazom] SyncJoinDifficulty → peer %llu", netid);
}

// Must run after time_sync, so both diffSec() bases match the host. The table holds
// 14 numbers per manager, surge then psi: active, inited Y M D h mi s, delta, last
// Y M D h mi s.
void emission(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    if (!xrr_lua_collect_table(L, "xrr_collect_emission_state",
                               "XrrJoinSync::emission: xrr_collect_emission_state()"))
        return;

    auto num = [&](int i) -> u32 {
        lua_rawgeti(L, -1, i);                       // table stays at -2 while value at -1
        u32 v = static_cast<u32>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        return v;
    };

    auto send = [&](bool is_psy, int base) {
        XrrEmissionWire e;
        e.is_psy = is_psy;
        e.active = num(base) != 0;
        e.inited = { num(base + 1), num(base + 2), num(base + 3),
                     num(base + 4), num(base + 5), num(base + 6) };
        e.delta  = num(base + 7);
        e.last   = { num(base + 8),  num(base + 9),  num(base + 10),
                     num(base + 11), num(base + 12), num(base + 13) };

        XrrWriter w;
        w.w_u64(netid);
        e.write(w);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::EMISSION_SYNC_WITH, w.buf);
    };
    send(false, 1);    // surge
    send(true,  15);   // psi

    lua_pop(L, 1);  // result table
}

// A correction for the load's duration: WORLD_CREATE carries the join's clock.
void time_sync(HSteamNetConnection conn, u64 netid)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    const u64   game_time_ms = xrr_game_time_now_ms();
    const float time_factor  = alife->time_manager().time_factor();

    XrrWriter w;
    w.w_u64(game_time_ms);
    w.w_f32(time_factor);
    // Join flag: the peer rebaselines its condition clock so the host's elapsed
    // playtime isn't billed as starvation. The periodic TIME_SYNC omits it.
    w.w_u8(1);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::TIME_SYNC, w.buf);
    Msg("[xrRazom][JoinSync] time_sync: game_time=%llu tf=%.1f -> peer=%llu",
        game_time_ms, time_factor, netid);
}

void weather_sync(HSteamNetConnection conn, u64 netid)
{
    // The cycle, not GetWeather(): a running FX would start on the joiner from zero.
    LPCSTR weather_name = g_pGamePersistent->Environment().CurrentCycleName.c_str();
    XrrWriter w;
    w.w_bool(true);
    w.w_str(weather_name ? weather_name : "");
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::WEATHER_SYNC, w.buf);
    Msg("[xrRazom][JoinSync] weather_sync: weather=%s -> peer=%llu",
        weather_name ? weather_name : "(null)", netid);
}

void role_markers(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    (void)L;
    Msg("[xrRazom][PDA] SyncJoinRoleMarkers: enter peer=%llu", netid);

    JoinBulkChunker c(conn, XrrMsgType::JOIN_MAP_SPOTS);
    XrrPdaSync::append_role_to_join_bulk(c);
    XrrPdaSync::append_sterrain_to_join_bulk(c);
    const u32 total = c.finish();

    Msg("[xrRazom][PDA] SyncJoinRoleMarkers: %u spots (%u chunks) → peer %llu",
        total, c.chunks(), netid);
}

void stash_spots(HSteamNetConnection conn, u64 netid, lua_State* /*L*/)
{
    XrrPdaSync::emit_stash_join_bulk(conn, netid);
}

u32 resolve_task_marker_anchor(u32 target_id)
{
    if (target_id == 0) return target_id;
    if (!ai().get_alife()) return target_id;
    CSE_ALifeDynamicObject* se = ai().alife().objects().object(
        static_cast<u16>(target_id), true);
    if (!se) return target_id;
    CSE_ALifeOnlineOfflineGroup* grp = se->cast_online_offline_group();
    if (!grp) return target_id;
    const u16 cid = grp->commander_id();           // 0xffff when the squad is empty
    if (cid != u16(-1) && ai().alife().objects().object(cid, true))
    {
        Msg("[xrRazom] task target squad %u -> member anchor %u", target_id, cid);
        return static_cast<u32>(cid);
    }
    return target_id;
}

XrrSectionPlacement task_shadow_of(u32 target_id)
{
    XrrSectionPlacement m;
    if (target_id == 0) return m;

    const CALifeSimulator* alife_sim = ai().get_alife();
    if (!alife_sim) return m;

    const CSE_ALifeDynamicObject* se = alife_sim->objects().object(
        static_cast<u16>(target_id), true);
    if (!se) return m;

    m.section = xrr_str_view(se->s_name.c_str());
    m.pos  = se->o_Position;
    m.lvid = se->m_tNodeID;
    m.gvid = se->m_tGraphID;
    return m;
}

void interactables(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    if (!xrr_lua_collect_table(L, "xrr_collect_interactable_states",
                               "SyncJoinInteractables: xrr_collect_interactable_states()"))
        return;

    const int len = static_cast<int>(lua_objlen(L, -1));
    if (len < 3) { lua_pop(L, 1); return; }

    JoinBulkChunker c(conn, XrrMsgType::JOIN_INTERACTABLES);
    for (int i = 1; i <= len; i += 3)
    {
        lua_rawgeti(L, -1, i);
        const u16 obj_id = static_cast<u16>(lua_tointeger(L, -1));
        lua_pop(L, 1);

        lua_rawgeti(L, -1, i + 1);
        const u8 type = static_cast<u8>(lua_tointeger(L, -1));
        lua_pop(L, 1);

        c.next_entry();
        c.w.w_u16(obj_id);
        c.w.w_u8(type);

        lua_rawgeti(L, -1, i + 2);
        if (type == 1)
        {
            // Doors and restrictors carry their active xr_logic section (e.g.
            // "ph_door@open") so the peer's scheme reset matches the host.
            size_t sect_len = 0;
            const char* sect = lua_tolstring(L, -1, &sect_len);
            const u16 wire_len = sect_len > 65535 ? 65535 : static_cast<u16>(sect_len);
            c.w.w_u16(wire_len);
            if (sect && wire_len) c.w.w_raw(sect, wire_len);
        }
        else
        {
            // Campfires (type 0): on/off bool.
            c.w.w_bool(lua_toboolean(L, -1) != 0);
        }
        lua_pop(L, 1);
    }

    lua_pop(L, 1);  // result table

    const u32 total = c.finish();
    Msg("[xrRazom] SyncJoinInteractables: %u entries (%u chunks) -> peer %llu",
        total, c.chunks(), netid);
}

void anomaly_zones(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    if (!xrr_lua_collect_table(L, "xrr_collect_anomaly_zone_states",
                               "SyncJoinAnomalyZones: xrr_collect_anomaly_zone_states()"))
        return;

    // Flat table: [1] = zone count, then id, layer_num per zone.
    int idx = 1;

    lua_rawgeti(L, -1, idx++);
    const u16 zone_count = static_cast<u16>(lua_tointeger(L, -1));
    lua_pop(L, 1);

    // Every chunk is a complete message: the receiver applies entries independently.
    XrrWriter w;
    u16 chunk_cnt = 0;
    u32 zone_chunks = 0;

    auto begin_zone_chunk = [&]() { w.buf.clear(); w.w_u16(0); chunk_cnt = 0; };
    auto flush_zone_chunk = [&]() {
        std::memcpy(w.buf.data(), &chunk_cnt, 2);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::ANOMALY_ZONES_SYNC, w.buf);
        ++zone_chunks;
    };

    begin_zone_chunk();
    for (u16 i = 0; i < zone_count; ++i)
    {
        lua_rawgeti(L, -1, idx++);
        const u16 zone_id = static_cast<u16>(lua_tointeger(L, -1));
        lua_pop(L, 1);

        lua_rawgeti(L, -1, idx++);
        const u8 layer = static_cast<u8>(lua_tointeger(L, -1));
        lua_pop(L, 1);

        if (w.buf.size() > XRR_BULK_CHUNK_BYTES - 16)
        {
            flush_zone_chunk();
            begin_zone_chunk();
        }
        w.w_u16(zone_id);
        w.w_u8(layer);
        ++chunk_cnt;
    }
    if (chunk_cnt > 0)
        flush_zone_chunk();

    lua_pop(L, 1);  // result table

    Msg("[xrRazom] SyncJoinAnomalyZones: %d zones (%u chunks) -> peer %llu",
        zone_count, zone_chunks, netid);
}

void containers(HSteamNetConnection conn, u64 netid)
{
    if (!g_pGameLevel) return;
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    u32 count = 0;
    for (u32 i = 0; i < Level().Objects.o_count(); ++i)
    {
        CObject* obj = Level().Objects.o_get_by_iterator(i);
        if (!obj) continue;
        CInventoryBox* box = smart_cast<CInventoryBox*>(obj);
        if (!box || box->m_items.empty()) continue;

        xrr_send_container_snapshot(conn, XrrSnapKind::Box, box->ID());
        ++count;
    }

    // Offlined boxes are absent from Level().Objects, and re-onlining fires no
    // creation seam, so otherwise a late joiner never learns their contents.
    u32 offline = 0;
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        const CGameGraph& gg = ai().game_graph();
        const GameGraph::_LEVEL_ID here = ai().level_graph().level_id();
        for (const auto& kv : alife->objects().objects())
        {
            CSE_ALifeInventoryBox* se = smart_cast<CSE_ALifeInventoryBox*>(kv.second);
            if (!se || se->children.empty()) continue;
            if (Level().Objects.net_Find(se->ID)) continue;   // the live walk owns it
            if (!gg.valid_vertex_id(se->m_tGraphID)
                || gg.vertex(se->m_tGraphID)->level_id() != here) continue;

            xrr_send_container_snapshot(conn, XrrSnapKind::Box, static_cast<u16>(se->ID));
            ++offline;
        }
    }

    if (count + offline > 0)
        Msg("[xrRazom] SyncJoinContainers: %u boxes (%u offline) -> peer %llu",
            count + offline, offline, netid);
}

void traders(HSteamNetConnection conn, u64 netid)
{
    if (!g_pGameLevel) return;

    u16 count = 0;
    for (u32 i = 0; i < Level().Objects.o_count(); ++i)
    {
        CObject* obj = Level().Objects.o_get_by_iterator(i);
        if (!obj) continue;

        // Static traders only: stalker traders are mirror-spawned and their equipment
        // races pending stock, so they sync on first trade open.
        CAI_Trader* trader = smart_cast<CAI_Trader*>(obj);
        if (trader)
        {
            CInventoryOwner* owner = smart_cast<CInventoryOwner*>(trader);
            if (owner && !owner->inventory().m_all.empty())
            {
                xrr_send_container_snapshot(conn, XrrSnapKind::Npc, trader->ID());
                ++count;
            }
        }
    }
    if (count > 0)
        Msg("[xrRazom] SyncJoinTraders: %u traders -> peer %llu", count, netid);
}

void world_items(HSteamNetConnection conn, u64 netid)
{
    xrr_send_join_world_items(conn, netid);
    xrr_send_join_player_items(conn, netid);
}

void explosives_auth(HSteamNetConnection conn, u64 netid)
{
    xrr_send_join_explosives_auth(conn, netid);
}

void helis(HSteamNetConnection conn, u64 netid)
{
    xrr_send_join_helis(conn, netid);
}

void destroyed_objects(HSteamNetConnection conn, u64 netid)
{
    xrr_send_join_destroyed_objects(conn, netid);
    xrr_send_join_released_statics(conn, netid);
}

void static_live_set(HSteamNetConnection conn, u64 netid)
{
    xrr_send_static_live_set(conn, netid);
}

void physics_objects(HSteamNetConnection conn, u64 netid)
{
    xrr_send_join_physics_objects(conn, netid);
}

void telekinesis_objects(HSteamNetConnection conn, u64 netid)
{
    xrr_send_join_tele_objects(conn, netid);
}

void artifact_paths(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    if (!xrr_lua_collect_table(L, "xrr_collect_artifact_paths",
                               "SyncJoinArtifactPaths: xrr_collect_artifact_paths()"))
        return;

    int idx = 1;

    lua_rawgeti(L, -1, idx++);
    const u16 count = static_cast<u16>(lua_tointeger(L, -1));
    lua_pop(L, 1);

    JoinBulkChunker c(conn, XrrMsgType::JOIN_ARTIFACT_PATHS);
    for (u16 i = 0; i < count; ++i)
    {
        c.next_entry();
        xrr_write_artifact_path_entry(L, idx, c.w);
    }

    lua_pop(L, 1);  // result table

    c.finish();
}

float torrid_phase_shifted(CObjectAnimator* anim, float t, s32 shift_ms)
{
    const SAnimParams& p = anim->anim_param();
    const float len = p.max_t - p.min_t;
    if (len <= EPS) return p.min_t;

    float r = fmodf(t + float(shift_ms) / 1000.f - p.min_t, len);
    if (r < 0.f) r += len;
    return p.min_t + r;
}

void torrid_zones(HSteamNetConnection conn, u64 netid)
{
    if (!g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32 n = list.o_count();
    const u32 now_ms = Device.TimerAsync();

    JoinBulkChunker c(conn, XrrMsgType::JOIN_TORRID_ZONES);
    for (u32 i = 0; i < n; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj) continue;

        CTorridZone* tz = smart_cast<CTorridZone*>(obj);
        if (!tz) continue;

        // A disabled zone's animator is frozen, and enabling it restarts the loop
        // on every machine.
        if (!tz->IsEnabled()) continue;

        CObjectAnimator* anim = tz->animator();
        if (!anim) continue;

        // The animator stands at its last update, which is not now.
        const s32 since_update_ms = tz->animator_time() ? s32(now_ms - tz->animator_time()) : 0;
        const u8 flags = anim->IsPlaying() ? 1u : 0u;

        c.next_entry();
        c.w.w_u16(static_cast<u16>(obj->ID()));
        c.w.w_f32(torrid_phase_shifted(anim, anim->anim_param().t_current, since_update_ms));
        c.w.w_u8(flags);
    }

    const u32 total = c.finish();
    if (total == 0) return;
    Msg("[xrRazom] SyncJoinTorridZones: %u zones (%u chunks) -> peer %llu",
        total, c.chunks(), netid);
}

// Zones never switch offline, so the online set is complete. Wider than the anomaly
// family on purpose: a static zone a mod toggled arrives too.
void zone_states(HSteamNetConnection conn, u64 netid)
{
    if (!g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32 n = list.o_count();

    JoinBulkChunker c(conn, XrrMsgType::ZONE_STATE);
    for (u32 i = 0; i < n; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj) continue;

        CCustomZone* cz = smart_cast<CCustomZone*>(obj);
        if (!cz) continue;

        c.next_entry();
        c.w.w_u16(static_cast<u16>(obj->ID()));
        c.w.w_u8(static_cast<u8>(cz->ZoneState()));
        c.w.w_u32(XrrZoneStateSync::section_crc(obj->cNameSect().c_str()));
    }

    const u32 total = c.finish();
    if (total == 0) return;
    Msg("[xrRazom][zonestate] join bulk: %u zones (%u chunks) -> peer %llu",
        total, c.chunks(), netid);
}

void achievements(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    XrrAchievementSync::emit_join_bulk(conn, netid, L);
}

void routes(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    XrrRouteSync::emit_join_bulk(conn, netid, L);
}

void encyclopedia(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    XrrEncyclopediaSync::emit_join_bulk(conn, netid, L);
}

}  // namespace XrrJoinSync

// Precedence is stream order: the essentials overlay the peer's carried pstor, and
// the peer's own bucket overlays a disjoint key set after them.
void xrr_send_actor_snapshot(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    XrrJoinSync::info_portions(conn, netid);
    XrrJoinSync::actor_pstor  (conn, netid, L);
    xrr_peer_pstor_send_restore(conn, netid);

    XrrWriter w;
    w.w_u8(XRR_PSTOR_SNAPSHOT_END);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::PEER_PSTOR, w.buf);
    Msg("[xrRazom] actor snapshot → peer %llu (SNAPSHOT_END)", netid);
}
