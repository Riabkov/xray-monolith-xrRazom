#include "stdafx.h"
#include "pch_script.h"
#include "xrr_join_sync.h"
#include "xrr_item_join.h"
#include "xrr_world_objects.h"
#include "xrr_destroyable_sync.h"
#include "xrr_telekinesis_sync.h"
#include "xrr_achievement_sync.h"
#include "xrr_artifact_sync.h"
#include "xrr_route_sync.h"
#include "xrr_encyclopedia_sync.h"
#include "xrr_zone_state_sync.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_rpc_world.h"
#include "../net/xrr_info_filter.h"
#include "../net/xrr_time_authority.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_emission_wire.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "xrr_pstor_serialize.h"
#include "xrr_pstor_essentials.h"
#include "xrr_peer_pstor.h"
#include "xrr_pda_sync.h"
#include "xrr_join_chunk.h"
#include "xrr_npc_info_sync.h"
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
#include "../../xrEngine/xr_object_list.h"
#include "../net/xrr_net_manager.h"
#include "xrr_trade_sync.h"
#include "InventoryOwner.h"
#include "Inventory.h"
#include "../../CustomZone.h"
#include "../../TorridZone.h"
#include "../../../xrEngine/objectanimator.h"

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
    for (const auto& portion : *portions)
        if (!xrr::infofilter::is_local(portion.c_str()))
            names.push_back(portion.c_str());
    if (names.empty()) return;

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_INFO_PORTIONS);
    for (const char* name : names)
    {
        chunker.next_entry();
        chunker.writer.w_str(name);
    }
    const u32 total = chunker.finish();
    Msg("[xrRazom] SyncJoinInfoPortions: %u portions (%u chunks) → peer %llu",
        total, chunker.chunks(), netid);
}

void actor_pstor(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    if (!xrr_lua_collect_table(L, "xrr_get_actor_pstor", "SyncJoinActorPstor: xrr_get_actor_pstor()"))
        return;
    // stack: pstor_table

    const bool verbose = g_xrr_pstor_dump_dropped != 0;
    u32 dropped = 0;
    xr_string dropped_keys;

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_ACTOR_PSTOR);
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
                    chunker.next_entry();
                    pstor_write_lua_str(chunker.writer, key, klen);
                    pstor_write_value(chunker.writer, L, -1, 3);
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

    const u32 total = chunker.finish();
    Msg("[xrRazom] SyncJoinActorPstor: %u essentials (%u dropped by ownership filter) (%u chunks) → peer %llu",
        total, dropped, chunker.chunks(), netid);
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

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_TASK_BULK);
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
                chunker.next_entry();
                pstor_write_lua_str(chunker.writer, task_id, id_len);
                chunker.writer.w_u32(giver_id);
                chunker.writer.w_u16(stage);
                chunker.writer.w_u32(anchor);
                task_shadow_of(anchor).write(chunker.writer);

                // Host-resolved text: the peer's own title/descr functors read
                // machine-local state. An empty string means the host had none.
                lua_getfield(L, -1, "current_title");
                size_t      t_len = 0;
                const char* t_str = lua_tolstring(L, -1, &t_len);
                pstor_write_lua_str(chunker.writer, t_str ? t_str : "", t_str ? t_len : 0);
                lua_pop(L, 1);

                lua_getfield(L, -1, "current_descr");
                size_t      d_len = 0;
                const char* d_str = lua_tolstring(L, -1, &d_len);
                pstor_write_lua_str(chunker.writer, d_str ? d_str : "", d_str ? d_len : 0);
                lua_pop(L, 1);

                Msg("[xrRazom] SyncJoinTasks: task=%.*s giver=%u stage=%u target=%u anchor=%u",
                    static_cast<int>(id_len), task_id, giver_id, stage, target_id, anchor);
            }
        }
        lua_pop(L, 1);  // pop value; keep key for next lua_next
    }

    lua_pop(L, 3);  // task_info, tm, module

    const u32 total = chunker.finish();
    if (total == 0)
    {
        Msg("[xrRazom] SyncJoinTasks: 0 tasks synced → peer %llu", netid);
        return;
    }
    Msg("[xrRazom] SyncJoinTasks: %u tasks (%u chunks) → peer %llu", total, chunker.chunks(), netid);
}

void difficulty(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    lua_getglobal(L, "alife_storage_manager");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_getfield(L, -1, "get_state");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 2); return; }
    if (!xrr_lua_pcall(L, 0, 1, nullptr)) { lua_pop(L, 1); return; }
    if (lua_isnil(L, -1)) { lua_pop(L, 2); return; }

    XrrWriter writer;

    lua_getfield(L, -1, "diff_game");
    pstor_write_value(writer, L, -1, 1);
    lua_pop(L, 1);

    lua_getfield(L, -1, "diff_eco");
    pstor_write_value(writer, L, -1, 1);
    lua_pop(L, 1);

    // A standalone scalar on the alife state, not part of diff_eco.
    lua_getfield(L, -1, "trader_buy_condition_override");
    pstor_write_value(writer, L, -1, 1);
    lua_pop(L, 1);

    lua_pop(L, 2);  // state, module

    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_DIFFICULTY, writer.buf);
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

    auto num = [&](int index) -> u32 {
        lua_rawgeti(L, -1, index);                       // table stays at -2 while value at -1
        u32 value = static_cast<u32>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        return value;
    };

    auto send = [&](bool is_psy, int base) {
        XrrEmissionWire wire;
        wire.is_psy = is_psy;
        wire.active = num(base) != 0;
        wire.inited = { num(base + 1), num(base + 2), num(base + 3),
                     num(base + 4), num(base + 5), num(base + 6) };
        wire.delta  = num(base + 7);
        wire.last   = { num(base + 8),  num(base + 9),  num(base + 10),
                     num(base + 11), num(base + 12), num(base + 13) };

        XrrWriter writer;
        writer.w_u64(netid);
        wire.write(writer);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::EMISSION_SYNC_WITH, writer.buf);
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

    XrrWriter writer;
    writer.w_u64(game_time_ms);
    writer.w_f32(time_factor);
    // Join flag: the peer rebaselines its condition clock so the host's elapsed
    // playtime isn't billed as starvation. The event-driven TIME_SYNC omits it.
    writer.w_u8(1);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::TIME_SYNC, writer.buf);
    Msg("[xrRazom][JoinSync] time_sync: game_time=%llu tf=%.1f -> peer=%llu",
        game_time_ms, time_factor, netid);
}

static pcstr cycle_holding(const CEnvironment& env, const CEnvDescriptor* descriptor)
{
    for (const auto& cycle : env.WeatherCycles)
        if (std::find(cycle.second.begin(), cycle.second.end(), descriptor) != cycle.second.end())
            return cycle.first.c_str();
    return nullptr;
}

void weather_sync(HSteamNetConnection conn, u64 netid)
{
    CEnvironment& env = g_pGamePersistent->Environment();
    // The cycle, not GetWeather(): a running FX goes in the tail, with its position.
    LPCSTR weather_name = env.CurrentCycleName.c_str();
    XrrWriter writer;
    writer.w_bool(true);
    writer.w_str(weather_name ? weather_name : "");

    if (env.bWFX)
    {
        // Includes an emission's tail, which outlives the emission itself.
        writer.w_u8(u8(XrrWeatherJoinTail::Fx));
        writer.w_str(env.CurrentWeatherName.c_str());
        writer.w_f32(env.wfx_time);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::WEATHER_SYNC, writer.buf);
        Msg("[xrRazom][JoinSync] weather_sync: weather=%s fx=%s remaining=%.1f -> peer=%llu",
            weather_name ? weather_name : "(null)", env.CurrentWeatherName.c_str(), env.wfx_time, netid);
        return;
    }

    // A deferred change or a persistent-weather restore leaves the host blending
    // from another cycle's keyframe: the cycle name alone would snap the joiner ahead.
    pcstr from = nullptr;
    pcstr to = nullptr;
    if (env.Current[0] && env.Current[1])
    {
        from = cycle_holding(env, env.Current[0]);
        to = cycle_holding(env, env.Current[1]);
    }
    const float weight = env.CurrentEnv->weight;
    if (from && to)
    {
        writer.w_u8(u8(XrrWeatherJoinTail::Blend));
        writer.w_str(from);
        writer.w_str(to);
        writer.w_f32(weight);
    }
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::WEATHER_SYNC, writer.buf);
    Msg("[xrRazom][JoinSync] weather_sync: weather=%s blend=%s->%s w=%.3f -> peer=%llu",
        weather_name ? weather_name : "(null)", from ? from : "-", to ? to : "-", weight, netid);
}

void role_markers(HSteamNetConnection conn, u64 netid)
{
    Msg("[xrRazom][PDA] SyncJoinRoleMarkers: enter peer=%llu", netid);

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_MAP_SPOTS);
    XrrPdaSync::append_role_to_join_bulk(chunker);
    XrrPdaSync::append_sterrain_to_join_bulk(chunker);
    const u32 total = chunker.finish();

    Msg("[xrRazom][PDA] SyncJoinRoleMarkers: %u spots (%u chunks) → peer %llu",
        total, chunker.chunks(), netid);
}

void stash_spots(HSteamNetConnection conn, u64 netid)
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
    XrrSectionPlacement placement;
    if (target_id == 0) return placement;

    const CALifeSimulator* alife_sim = ai().get_alife();
    if (!alife_sim) return placement;

    const CSE_ALifeDynamicObject* se = alife_sim->objects().object(
        static_cast<u16>(target_id), true);
    if (!se) return placement;

    placement.section = xrr_str_view(se->s_name.c_str());
    placement.pos  = se->o_Position;
    placement.lvid = se->m_tNodeID;
    placement.gvid = se->m_tGraphID;
    return placement;
}

void interactables(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    if (!xrr_lua_collect_table(L, "xrr_collect_interactable_states",
                               "SyncJoinInteractables: xrr_collect_interactable_states()"))
        return;

    const int len = static_cast<int>(lua_objlen(L, -1));
    if (len < 3) { lua_pop(L, 1); return; }

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_INTERACTABLES);
    for (int i = 1; i <= len; i += 3)
    {
        lua_rawgeti(L, -1, i);
        const u16 obj_id = static_cast<u16>(lua_tointeger(L, -1));
        lua_pop(L, 1);

        lua_rawgeti(L, -1, i + 1);
        const u8 type = static_cast<u8>(lua_tointeger(L, -1));
        lua_pop(L, 1);

        chunker.next_entry();
        chunker.writer.w_u16(obj_id);
        chunker.writer.w_u8(type);

        lua_rawgeti(L, -1, i + 2);
        chunker.writer.w_bool(lua_toboolean(L, -1) != 0);
        lua_pop(L, 1);
    }

    lua_pop(L, 1);  // result table

    const u32 total = chunker.finish();
    Msg("[xrRazom] SyncJoinInteractables: %u entries (%u chunks) -> peer %llu",
        total, chunker.chunks(), netid);
}

void player_items(HSteamNetConnection conn, u64 netid)
{
    xrr_send_join_player_items(conn, netid);
}

void destroyed_objects(HSteamNetConnection conn, u64 netid)
{
    xrr_send_join_destroyed_objects(conn, netid);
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

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_ARTIFACT_PATHS);
    for (u16 i = 0; i < count; ++i)
    {
        chunker.next_entry();
        xrr_write_artifact_path_entry(L, idx, chunker.writer);
    }

    lua_pop(L, 1);  // result table

    chunker.finish();
}

float torrid_phase_shifted(CObjectAnimator* anim, float anim_time, s32 shift_ms)
{
    const SAnimParams& params = anim->anim_param();
    const float len = params.max_t - params.min_t;
    if (len <= EPS) return params.min_t;

    float phase = fmodf(anim_time + float(shift_ms) / 1000.f - params.min_t, len);
    if (phase < 0.f) phase += len;
    return params.min_t + phase;
}

void torrid_zones(HSteamNetConnection conn, u64 netid)
{
    if (!g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32 count = list.o_count();
    const u32 now_ms = Device.TimerAsync();

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_TORRID_ZONES);
    for (u32 i = 0; i < count; ++i)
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

        chunker.next_entry();
        chunker.writer.w_u16(static_cast<u16>(obj->ID()));
        chunker.writer.w_f32(torrid_phase_shifted(anim, anim->anim_param().t_current, since_update_ms));
        chunker.writer.w_u8(flags);
    }

    const u32 total = chunker.finish();
    if (total == 0) return;
    Msg("[xrRazom] SyncJoinTorridZones: %u zones (%u chunks) -> peer %llu",
        total, chunker.chunks(), netid);
}

// Zones never switch offline, so the online set is complete. Wider than the anomaly
// family on purpose: a static zone a mod toggled arrives too.
void zone_states(HSteamNetConnection conn, u64 netid)
{
    if (!g_pGameLevel) return;

    CObjectList& list = Level().Objects;
    const u32 count = list.o_count();

    JoinBulkChunker chunker(conn, XrrMsgType::ZONE_STATE);
    for (u32 i = 0; i < count; ++i)
    {
        CObject* obj = list.o_get_by_iterator(i);
        if (!obj) continue;

        CCustomZone* cz = smart_cast<CCustomZone*>(obj);
        if (!cz) continue;

        chunker.next_entry();
        chunker.writer.w_u16(static_cast<u16>(obj->ID()));
        chunker.writer.w_u8(static_cast<u8>(cz->ZoneState()));
        chunker.writer.w_u32(XrrZoneStateSync::section_crc(obj->cNameSect().c_str()));
    }

    const u32 total = chunker.finish();
    if (total == 0) return;
    Msg("[xrRazom][zonestate] join bulk: %u zones (%u chunks) -> peer %llu",
        total, chunker.chunks(), netid);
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
    XrrNpcInfoSync::send_snapshot(conn, netid);
    XrrJoinSync::actor_pstor  (conn, netid, L);
    xrr_peer_pstor_send_restore(conn, netid);

    XrrWriter writer;
    writer.w_u8(XRR_PSTOR_SNAPSHOT_END);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::PEER_PSTOR, writer.buf);
    Msg("[xrRazom] actor snapshot → peer %llu (SNAPSHOT_END)", netid);
}
