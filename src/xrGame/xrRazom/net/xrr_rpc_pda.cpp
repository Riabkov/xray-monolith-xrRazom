#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "xrr_rpc_pda.h"
#include "../core/xrr_buf.h"
#include "../sync/xrr_pda_sync.h"
#include "../sync/xrr_news_i18n.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_map_mark_sync.h"
#include "../player/xrr_player_manager.h"
#include "../sync/xrr_pstor_serialize.h"
#include "../sync/xrr_pstor_essentials.h"
#include "../sync/xrr_pstor_types.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_join_sync.h"
#include "ai_space.h"
#include "script_engine.h"
#include <iterator>

void xrr_lua_push_section_placement(lua_State* L, const XrrSectionPlacement& placement)
{
    lua_pushlstring(L, placement.section.ptr, placement.section.len);
    lua_pushnumber(L, placement.pos.x);
    lua_pushnumber(L, placement.pos.y);
    lua_pushnumber(L, placement.pos.z);
    lua_pushnumber(L, placement.lvid);
    lua_pushnumber(L, placement.gvid);
}

// Must land before OnPlayerTask runs give_task, so the task's title/descr
// functors have their generated parameters on first render.
static void apply_task_pstor_family(lua_State* L, const XrrStrView& task_id, XrrReader& rd)
{
    const u8 count = rd.r_u8();
    for (u8 i = 0; i < count && rd.good(); ++i)
    {
        const XrrStrView suffix = rd.r_str();
        xr_string key(task_id.ptr, task_id.len);
        key.append(suffix.ptr, suffix.len);
        // A merge for the task table: the rider re-sends on every stage update,
        // and the peer's own fields under pstor[task_id] must survive it.
        if (xrr_pstor_apply_host_value(L, key.c_str(), key.size(), rd))
            Msg("[xrRazom][quest] TaskUpdate: applied pstor var %s", key.c_str());
    }
}

// Dynamic tasks keep generated params in the actor pstor, written by on_init and
// the offer setup (the fetch item), neither of which the peer's give_task runs.
static void write_task_pstor_family(XrrWriter& writer, pcstr task_id)
{
    lua_State* L = task_id ? ai().script_engine().lua() : nullptr;
    if (!L || !xrr_lua_collect_table(L, "xrr_get_actor_pstor", nullptr))
    {
        writer.w_u8(0);
        return;
    }
    writer.w_u8(static_cast<u8>(std::size(XrrPstorEssentials::TASK_KEY_SUFFIXES)));
    for (pcstr suffix : XrrPstorEssentials::TASK_KEY_SUFFIXES)
    {
        const xr_string key = xr_string(task_id) + suffix;
        writer.w_str(suffix);
        lua_getfield(L, -1, key.c_str());
        pstor_write_value(writer, L, -1, 3);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);              // pstor table
}

void xrr_pda_send_task_update(XrrNetManager* mgr, pcstr task, u32 giver_id, u16 stage,
                              u32 target_id, pcstr title, pcstr descr)
{
    if (XrrJoinSync::xrr_task_is_local(task)) return;

    const u32 anchor = XrrJoinSync::resolve_task_marker_anchor(target_id);
    XrrWriter writer;
    writer.w_u64(mgr->get_my_snetid());
    writer.w_str(task);
    writer.w_u32(giver_id);
    writer.w_u16(stage);
    writer.w_u8(0);  // state=0 means "in progress / newly acquired"
    writer.w_u32(anchor);  // 0 = no target
    XrrJoinSync::task_shadow_of(anchor).write(writer);
    // The host's resolved text: the peer's own functors would read its
    // machine-local state, wrong or nil. "" = the host had none either.
    writer.w_str(title ? title : "");
    writer.w_str(descr ? descr : "");
    write_task_pstor_family(writer, task);
    mgr->send_rpc_all(XrrMsgType::TASK_UPDATE, writer.buf);
}

static void handle_task_update(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    u64        netid       = rd.r_u64();
    XrrStrView task_id     = rd.r_str();
    u32        giver_id    = rd.r_u32();
    u16        stage       = rd.r_u16();
    u8         state       = rd.r_u8();
    u32        target_id   = rd.r_u32();  // host's current_target; 0 = no target
    XrrSectionPlacement shadow;
    shadow.read(rd);
    XrrStrView title       = rd.r_str();   // host's resolved text; "" = host had none
    XrrStrView descr       = rd.r_str();

    apply_task_pstor_family(L, task_id, rd);

    xrr_lua_push_u64_str(L, netid);
    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, giver_id);
    lua_pushnumber(L, target_id);
    lua_pushnumber(L, state);
    lua_pushnumber(L, stage);
    xrr_lua_push_section_placement(L, shadow);
    lua_pushlstring(L, title.ptr, title.len);
    lua_pushlstring(L, descr.ptr, descr.len);
    xrr_lua_call_safe(L, "OnPlayerTask", 14);
}

void xrr_pda_send_task_enemy_spot(XrrNetManager* mgr, pcstr task_id, bool show,
                                  u32 squad_srv_id)
{
    XrrWriter writer;
    writer.w_u8(show ? 1 : 0);
    writer.w_str(task_id ? task_id : "");
    if (show)
    {
        const u32 anchor = XrrJoinSync::resolve_task_marker_anchor(squad_srv_id);
        writer.w_u32(anchor);
        XrrJoinSync::task_shadow_of(anchor).write(writer);
    }
    mgr->send_rpc_all(XrrMsgType::TASK_ENEMY_SPOT, writer.buf);
}

static void handle_task_enemy_spot(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    u8         show    = rd.r_u8();
    XrrStrView task_id = rd.r_str();

    if (!show)
    {
        lua_pushlstring(L, task_id.ptr, task_id.len);
        lua_pushboolean(L, 0);
        xrr_lua_call_safe(L, "OnTaskEnemySpot", 2);
        return;
    }

    u32 anchor_id = rd.r_u32();
    XrrSectionPlacement shadow;
    shadow.read(rd);

    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushboolean(L, 1);
    lua_pushnumber(L, anchor_id);
    xrr_lua_push_section_placement(L, shadow);
    xrr_lua_call_safe(L, "OnTaskEnemySpot", 9);
}

void xrr_pda_send_forced_task_state(XrrNetManager* mgr, pcstr task_id, u8 state)
{
    if (XrrJoinSync::xrr_task_is_local(task_id)) return;
    XrrWriter writer;
    writer.w_u64(mgr->get_my_snetid());
    writer.w_str(task_id);
    writer.w_u8(state);
    mgr->send_up_or_fanout(XrrMsgType::FORCED_TASK, writer.buf);
}

static void handle_forced_task(lua_State* L, XrrReader& rd)
{
    u64        netid   = rd.r_u64();
    XrrStrView task_id = rd.r_str();
    u8         state   = rd.r_u8();

    xrr_lua_push_u64_str(L, netid);
    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, state);
    xrr_lua_call_safe(L, "OnForcedTaskState", 3);
}

// Must match the writer's ACT_* values in XrrPdaSync.
enum MapSpotDeltaAction : u8
{
    MAP_SPOT_ROLE_ADD        = 0x01,
    MAP_SPOT_ROLE_REMOVE     = 0x02,
    // Retired and reserved, no handler.
    MAP_SPOT_FACTION_ADD     = 0x03,
    MAP_SPOT_FACTION_REMOVE  = 0x04,
    // Applied with the host's server id directly: assumes level-config smart
    // terrains get the same alife slots on both machines.
    MAP_SPOT_STERRAIN_ADD    = 0x05,
    MAP_SPOT_STERRAIN_REMOVE = 0x06,
    // ADD carries section + position so the peer can shadow-spawn an offline
    // placeholder for the stash item.
    MAP_SPOT_STASH_ADD       = 0x07,
    MAP_SPOT_STASH_REMOVE    = 0x08,
    // Any family's hint edit; the peer resolves a stash spot through its anchor.
    MAP_SPOT_HINT            = 0x09,
};

struct StashRemoveDelta
{
    u32  srv_id;
    char spot[128];
    char item[128];
};

static void read_stash_remove(XrrReader& rd, StashRemoveDelta& delta)
{
    delta.srv_id                = rd.r_u32();
    XrrStrView spot         = rd.r_str();
    XrrStrView item_section = rd.r_str();
    Msg("[xrRazom][PDA] MAP_SPOT_DELTA STASH_REMOVE srv=%u spot=%.*s item=%.*s",
        delta.srv_id, (int)spot.len, spot.ptr, (int)item_section.len, item_section.ptr);
    xrr_copy_strview(delta.spot, spot);
    xrr_copy_strview(delta.item, item_section);
}

static void handle_map_spot_delta(XrrUp& up)
{
    u8 action = up.rd.r_u8();
    switch (action)
    {
    case MAP_SPOT_STASH_REMOVE:
    {
        StashRemoveDelta delta;
        read_stash_remove(up.rd, delta);
        XrrPdaSync::host_peer_emptied_stash(up.host, delta.srv_id, delta.spot, up.sender);
        break;
    }
    default:
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA unknown action=0x%02X", action);
        break;
    }
}

static void handle_map_spot_delta(XrrDown& down)
{
    XrrReader& rd = down.rd;
    u8 action = rd.r_u8();
    switch (action)
    {
    case MAP_SPOT_ROLE_ADD:
    {
        u32        srv_id = rd.r_u32();
        XrrStrView spot   = rd.r_str();
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA ROLE_ADD srv=%u spot=%.*s", srv_id, (int)spot.len, spot.ptr);
        char spot_buf[128];
        xrr_copy_strview(spot_buf, spot);
        XrrPdaSync::recv_delta_role_add(srv_id, spot_buf);
        break;
    }
    case MAP_SPOT_ROLE_REMOVE:
    {
        u32        srv_id = rd.r_u32();
        XrrStrView spot   = rd.r_str();
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA ROLE_REMOVE srv=%u spot=%.*s", srv_id, (int)spot.len, spot.ptr);
        char spot_buf[128];
        xrr_copy_strview(spot_buf, spot);
        XrrPdaSync::recv_delta_role_remove(srv_id, spot_buf);
        break;
    }
    case MAP_SPOT_STERRAIN_ADD:
    {
        u32        srv_id = rd.r_u32();
        XrrStrView spot   = rd.r_str();
        xr_vector<XrrNewsPart> hint_parts;
        if (!XrrNewsI18n::read_parts(rd, hint_parts)) break;
        const xr_string hint = XrrNewsI18n::rebuild(hint_parts);  // this locale
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA STERRAIN_ADD srv=%u spot=%.*s", srv_id, (int)spot.len, spot.ptr);
        char spot_buf[128];
        xrr_copy_strview(spot_buf, spot);
        XrrPdaSync::recv_delta_sterrain_add(down.peer.net,srv_id, spot_buf, hint.c_str());
        break;
    }
    case MAP_SPOT_STERRAIN_REMOVE:
    {
        u32        srv_id = rd.r_u32();
        XrrStrView spot   = rd.r_str();
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA STERRAIN_REMOVE srv=%u spot=%.*s", srv_id, (int)spot.len, spot.ptr);
        char spot_buf[128];
        xrr_copy_strview(spot_buf, spot);
        XrrPdaSync::recv_delta_sterrain_remove(srv_id, spot_buf);
        break;
    }
    case MAP_SPOT_STASH_ADD:
    {
        u32        srv_id  = rd.r_u32();
        XrrStrView spot    = rd.r_str();
        XrrSectionPlacement place;
        place.read(rd);
        xr_vector<XrrNewsPart> hint_parts;
        if (!XrrNewsI18n::read_parts(rd, hint_parts)) break;
        // Rebuild in this machine's locale; unmatched parts carry host text.
        const xr_string hint = XrrNewsI18n::rebuild(hint_parts);
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA STASH_ADD srv=%u spot=%.*s section=%.*s hint=%s",
            srv_id, (int)spot.len, spot.ptr,
            (int)place.section.len, place.section.ptr, hint.c_str());
        char spot_buf[128], sec_buf[128];
        xrr_copy_strview(spot_buf, spot);
        xrr_copy_strview(sec_buf,  place.section);
        XrrPdaSync::recv_stash_add(srv_id, spot_buf, sec_buf, hint.c_str());
        break;
    }
    case MAP_SPOT_STASH_REMOVE:
    {
        StashRemoveDelta delta;
        read_stash_remove(rd, delta);
        XrrPdaSync::recv_delta_stash_remove(delta.srv_id, delta.spot, delta.item);
        break;
    }
    case MAP_SPOT_HINT:
    {
        u32        srv_id = rd.r_u32();
        XrrStrView spot   = rd.r_str();
        xr_vector<XrrNewsPart> hint_parts;
        if (!XrrNewsI18n::read_parts(rd, hint_parts)) break;
        const xr_string hint = XrrNewsI18n::rebuild(hint_parts);  // this locale
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA HINT srv=%u spot=%.*s", srv_id, (int)spot.len, spot.ptr);
        char spot_buf[128];
        xrr_copy_strview(spot_buf, spot);
        XrrPdaSync::recv_delta_spot_hint(srv_id, spot_buf, hint.c_str());
        break;
    }
    default:
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA unknown action=0x%02X", action);
        break;
    }
}

static void handle_peer_stash_deploy(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    XrrSectionPlacement place;
    place.read(rd);
    XrrStrView hint         = rd.r_str();
    XrrStrView spot_type    = rd.r_str();
    XrrStrView item_section = rd.r_str();
    Msg("[xrRazom][PDA] PEER_STASH_DEPLOY recv: section=%.*s spot=%.*s item=%.*s pos=(%.1f,%.1f,%.1f)",
        (int)place.section.len, place.section.ptr, (int)spot_type.len, spot_type.ptr,
        (int)item_section.len, item_section.ptr, place.pos.x, place.pos.y, place.pos.z);
    xrr_lua_push_section_placement(L, place);
    lua_pushlstring(L, hint.ptr, hint.len);
    lua_pushlstring(L, spot_type.ptr, spot_type.len);
    lua_pushlstring(L, item_section.ptr, item_section.len);
    xrr_lua_call_safe(L, "OnPeerStashDeploy", 9);
}

// Quest sync

void xrr_pda_send_quest_list_request(XrrNetManager* mgr, u32 npc_host_id)
{
    XrrWriter writer;
    writer.w_u32(npc_host_id);
    mgr->send_to_host_reliable(XrrMsgType::QUEST_LIST_REQUEST, writer.buf);
}

void xrr_pda_send_quest_list_response(XrrNetManager* mgr, HSteamNetConnection conn,
                                      u32 npc_host_id, const char* blob, size_t blob_len)
{
    XrrWriter writer;
    writer.w_u32(npc_host_id);
    const auto* bytes = reinterpret_cast<const u8*>(blob);
    writer.buf.insert(writer.buf.end(), bytes, bytes + blob_len);
    mgr->send_rpc_to_conn(conn, XrrMsgType::QUEST_LIST_RESPONSE, writer.buf);
}

void xrr_pda_send_quest_accept(XrrNetManager* mgr, pcstr task_id, u32 npc_host_id,
                               pcstr fetch_sec, u32 fetch_count)
{
    // Pseudo-ids (__barrier_*, __companion_*) are never in the registry and pass.
    if (XrrJoinSync::xrr_task_is_local(task_id)) return;
    XrrWriter writer;
    writer.w_str(task_id);
    writer.w_u32(npc_host_id);
    // The host adopts the peer-chosen fetch item so the shared journal agrees.
    writer.w_str(fetch_sec ? fetch_sec : "");
    writer.w_u32(fetch_count);
    mgr->send_to_host_reliable(XrrMsgType::QUEST_ACCEPT, writer.buf);
}

void xrr_pda_send_quest_skip(XrrNetManager* mgr, u32 npc_host_id)
{
    XrrWriter writer;
    writer.w_u32(npc_host_id);
    mgr->send_to_host_reliable(XrrMsgType::QUEST_SKIP, writer.buf);
}

void xrr_pda_send_quest_reward(XrrNetManager* mgr, pcstr task_id, s32 money,
                               pcstr items_blob)
{
    if (XrrJoinSync::xrr_task_is_local(task_id)) return;
    XrrWriter writer;
    writer.w_str(task_id);
    writer.w_s32(money);
    writer.w_str(items_blob);
    mgr->send_rpc_all(XrrMsgType::QUEST_REWARD, writer.buf);
}

static void handle_quest_list_request(XrrUp& up)
{
    lua_State* L = up.L;
    u32 npc_host_id = up.rd.r_u32();
    Msg("[xrRazom][Quest] QUEST_LIST_REQUEST npc=%u", npc_host_id);
    lua_pushnumber(L, static_cast<lua_Number>(up.conn));
    lua_pushnumber(L, npc_host_id);
    xrr_lua_call_safe(L, "OnQuestListRequest", 2);
}

static void handle_quest_list_response(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    u32 npc_host_id = rd.r_u32();
    size_t blob_len = rd.end - rd.cursor;
    const char* blob = reinterpret_cast<const char*>(rd.cursor);
    rd.cursor = rd.end;

    lua_pushnumber(L, npc_host_id);
    lua_pushlstring(L, blob, blob_len);

    Msg("[xrRazom][Quest] QUEST_LIST_RESPONSE npc=%u blob=%u",
        npc_host_id, (u32)blob_len);
    xrr_lua_call_safe(L, "OnQuestListResponse", 2);
}

static void handle_quest_accept(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    XrrStrView task_id     = rd.r_str();
    u32        npc_host_id  = rd.r_u32();
    XrrStrView fetch_sec    = rd.r_str();   // "" for non-fetch tasks
    u32        fetch_count  = rd.r_u32();
    Msg("[xrRazom][Quest] QUEST_ACCEPT task=%.*s npc=%u fetch=%.*s x%u",
        (int)task_id.len, task_id.ptr, npc_host_id,
        (int)fetch_sec.len, fetch_sec.ptr, fetch_count);
    lua_pushnumber(L, static_cast<lua_Number>(up.conn));
    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, npc_host_id);
    lua_pushlstring(L, fetch_sec.ptr, fetch_sec.len);
    lua_pushnumber(L, fetch_count);
    xrr_lua_call_safe(L, "OnQuestAccept", 5);
}

static void handle_quest_skip(XrrUp& up)
{
    lua_State* L = up.L;
    u32 npc_host_id = up.rd.r_u32();
    Msg("[xrRazom][Quest] QUEST_SKIP npc=%u", npc_host_id);
    lua_pushnumber(L, static_cast<lua_Number>(up.conn));
    lua_pushnumber(L, npc_host_id);
    xrr_lua_call_safe(L, "OnQuestSkip", 2);
}

static void handle_quest_reward(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    XrrStrView task_id    = rd.r_str();
    s32        money      = rd.r_s32();
    XrrStrView items_blob = rd.r_str();

    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, money);
    lua_pushlstring(L, items_blob.ptr, items_blob.len);

    Msg("[xrRazom][Quest] QUEST_REWARD task=%.*s money=%d items_len=%u",
        (int)task_id.len, task_id.ptr, money, items_blob.len);
    xrr_lua_call_safe(L, "OnQuestReward", 3);
}

// PDA statistics / rankings / NPC messages

void xrr_pda_send_stat_increment(XrrNetManager* mgr, u64 target_netid, pcstr key,
                                 u8 count, s16 rank_delta, s16 rep_delta)
{
    XrrWriter writer;
    writer.w_str(key);
    writer.w_u8(count);
    writer.w_i16(rank_delta);
    writer.w_i16(rep_delta);
    if (target_netid == 0)
        mgr->send_rpc_all(XrrMsgType::STAT_INCREMENT, writer.buf);
    else
        mgr->send_rpc_to(target_netid, XrrMsgType::STAT_INCREMENT, writer.buf);
}

static void handle_stat_increment(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    XrrStrView key = rd.r_str();
    u8  count      = rd.r_u8();
    s16 rank_delta = rd.r_i16();
    s16 rep_delta  = rd.r_i16();
    lua_pushlstring(L, key.ptr, key.len);
    lua_pushnumber(L, count);
    lua_pushnumber(L, rank_delta);
    lua_pushnumber(L, rep_delta);
    xrr_lua_call_safe(L, "OnStatIncrement", 4);
}

void xrr_pda_send_ranking_request(XrrNetManager* mgr, u32 actor_rank)
{
    XrrWriter writer;
    writer.w_u32(actor_rank);
    mgr->send_to_host_reliable(XrrMsgType::RANKING_REQUEST, writer.buf);
}

void xrr_pda_send_ranking_response(XrrNetManager* mgr, HSteamNetConnection conn,
                                   const char* blob, size_t blob_len)
{
    XrrWriter writer;
    const auto* bytes = reinterpret_cast<const u8*>(blob);
    writer.buf.insert(writer.buf.end(), bytes, bytes + blob_len);
    mgr->send_rpc_to_conn(conn, XrrMsgType::RANKING_RESPONSE, writer.buf);
}

void xrr_pda_send_stash_reveal(XrrNetManager* mgr, u32 box_id, pcstr spot_type, pcstr hint)
{
    XrrWriter writer;
    writer.w_u32(box_id);
    writer.w_str(spot_type ? spot_type : "");
    writer.w_str(hint ? hint : "");
    mgr->send_to_host_reliable(XrrMsgType::PDA_STASH_REVEAL, writer.buf);
}

void xrr_pda_send_rf_bind(XrrNetManager* mgr, const char* blob, size_t blob_len)
{
    XrrWriter writer;
    const auto* bytes = reinterpret_cast<const u8*>(blob);
    writer.buf.insert(writer.buf.end(), bytes, bytes + blob_len);
    mgr->send_rpc_all(XrrMsgType::RF_BIND, writer.buf);
}

static void handle_ranking_request(XrrUp& up)
{
    lua_State* L = up.L;
    u32 actor_rank = up.rd.r_u32();
    lua_pushnumber(L, static_cast<lua_Number>(up.conn));
    lua_pushnumber(L, actor_rank);
    xrr_lua_call_safe(L, "OnRankingRequest", 2);
}

static void handle_ranking_response(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    size_t blob_len = rd.end - rd.cursor;
    const char* blob = reinterpret_cast<const char*>(rd.cursor);
    rd.cursor = rd.end;
    lua_pushlstring(L, blob, blob_len);
    xrr_lua_call_safe(L, "OnRankingResponse", 1);
}

static void handle_pda_stash_reveal(XrrUp& up)
{
    lua_State* L  = up.L;
    XrrReader& rd = up.rd;
    u32        box_id    = rd.r_u32();
    XrrStrView spot_type = rd.r_str();
    XrrStrView hint      = rd.r_str();
    lua_pushnumber(L, box_id);
    lua_pushlstring(L, spot_type.ptr, spot_type.len);
    lua_pushlstring(L, hint.ptr, hint.len);
    Msg("[xrRazom][PDA] PDA_STASH_REVEAL box=%u spot=%.*s",
        box_id, (int)spot_type.len, spot_type.ptr);
    xrr_lua_call_safe(L, "OnPdaStashReveal", 3);
}

static void handle_rf_bind(XrrDown& down)
{
    lua_State* L  = down.L;
    XrrReader& rd = down.rd;
    size_t blob_len = rd.end - rd.cursor;
    const char* blob = reinterpret_cast<const char*>(rd.cursor);
    rd.cursor = rd.end;
    lua_pushlstring(L, blob, blob_len);
    xrr_lua_call_safe(L, "OnRfBind", 1);
}

bool xrr_dispatch_pda_up(XrrMsgType type, XrrUp& up)
{
    switch (type)
    {
    case XrrMsgType::FORCED_TASK:          handle_forced_task(up.L, up.rd); return true;
    case XrrMsgType::MAP_SPOT_DELTA:       handle_map_spot_delta(up); return true;
    case XrrMsgType::MAP_MARK:             xrr_map_mark_receive(up); return true;
    case XrrMsgType::PEER_STASH_DEPLOY:    handle_peer_stash_deploy(up); return true;
    case XrrMsgType::QUEST_LIST_REQUEST:   handle_quest_list_request(up); return true;
    case XrrMsgType::QUEST_ACCEPT:         handle_quest_accept(up); return true;
    case XrrMsgType::QUEST_SKIP:           handle_quest_skip(up); return true;
    case XrrMsgType::RANKING_REQUEST:      handle_ranking_request(up); return true;
    case XrrMsgType::PDA_STASH_REVEAL:     handle_pda_stash_reveal(up); return true;
    default: return false;
    }
}

bool xrr_dispatch_pda_down(XrrMsgType type, XrrDown& down)
{
    switch (type)
    {
    case XrrMsgType::TASK_UPDATE:          handle_task_update(down); return true;
    case XrrMsgType::TASK_ENEMY_SPOT:      handle_task_enemy_spot(down); return true;
    case XrrMsgType::FORCED_TASK:          handle_forced_task(down.L, down.rd); return true;
    case XrrMsgType::MAP_SPOT_DELTA:       handle_map_spot_delta(down); return true;
    case XrrMsgType::SQUAD_REGISTRY:       XrrSquadSync::recv_delta(down.rd); return true;
    case XrrMsgType::MAP_MARK:             xrr_map_mark_receive(down); return true;
    case XrrMsgType::QUEST_LIST_RESPONSE:  handle_quest_list_response(down); return true;
    case XrrMsgType::QUEST_REWARD:         handle_quest_reward(down); return true;
    case XrrMsgType::STAT_INCREMENT:       handle_stat_increment(down); return true;
    case XrrMsgType::RANKING_RESPONSE:     handle_ranking_response(down); return true;
    case XrrMsgType::RF_BIND:              handle_rf_bind(down); return true;
    default: return false;
    }
}
