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
#include "../player/xrr_player_manager.h"
#include "../sync/xrr_pstor_serialize.h"
#include "../sync/xrr_pstor_types.h"    // PSTOR_NIL — the task-pstor rider's empty case
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_join_sync.h"       // task locality / marker anchor / shadow meta
#include "../sync/xrr_relation_sync.h"   // xrr_proxy_apply_quest_goodwill (reward send)
#include "ai_space.h"
#include "script_engine.h"

// ── PDA / task message handlers ──────────────────────────────────────────────

// Installs the host's actor-pstor entry for this task (see write_task_pstor_var
// below). Must land before OnPlayerTask runs give_task, so the task's
// name/description functors have their generated parameters on first render.
static void apply_task_pstor_var(lua_State* L, const XrrStrView& task_id, XrrReader& rd)
{
    // Merge-aware apply (§6): the rider re-sends on every stage update, and a
    // whole-value replace was silently clobbering the peer's own mid-quest
    // fields under pstor[task_id]. Host fields win, own fields survive.
    if (xrr_pstor_apply_host_value(L, task_id.ptr, task_id.len, rd))
        Msg("[xrRazom][quest] TaskUpdate: applied pstor var for %.*s",
            int(task_id.len), task_id.ptr);
}

// Dynamic tasks keep generated params (radio freq, target map, item sections) in
// the actor pstor under task_id, written by the task's on_init effect. Peer's
// give_task never runs that effect, so title/descr functors find no var and
// render EMPTY — ship the host's pstor entry with the task (same data as JOIN_ACTOR_PSTOR).
static void write_task_pstor_var(XrrWriter& w, pcstr task_id)
{
    lua_State* L = task_id ? ai().script_engine().lua() : nullptr;
    if (!L || !xrr_lua_collect_table(L, "xrr_get_actor_pstor", nullptr))
    {
        w.w_u8(PSTOR_NIL);
        return;
    }
    lua_getfield(L, -1, task_id);
    pstor_write_value(w, L, -1, 3);
    lua_pop(L, 2);              // value, pstor table
}

void xrr_pda_send_task_update(XrrNetManager* mgr, pcstr task, u32 giver_id, u16 stage,
                              u32 target_id, pcstr title, pcstr descr)
{
    // A personal task never goes on the wire, in either direction — guarded here
    // rather than at the callers so the give, the check_task rebroadcast and the
    // target-drift rebroadcast are all covered at once.
    if (XrrJoinSync::xrr_task_is_local(task)) return;

    // Squad targets resolve to a mirrorable member (see resolve_task_marker_anchor);
    // a plain NPC / item target passes through unchanged.
    const u32 anchor = XrrJoinSync::resolve_task_marker_anchor(target_id);
    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_str(task);
    w.w_u32(giver_id);
    w.w_u16(stage);
    w.w_u8(0);  // state=0 means "in progress / newly acquired"
    w.w_u32(anchor);  // peer-mirrorable anchor for host's current_target; 0 = no target
    XrrJoinSync::write_task_shadow_meta(w, anchor);
    // The host's already-resolved text: without it, the peer re-runs title/descr
    // functors against its own machine-local state, which reads wrong or nil for
    // functors that depend on the giving machine (CGameTask::SetTitle_script gets
    // a NULL pcstr). "" means the host had none either; the peer's wrap floors it.
    w.w_str(title ? title : "");
    w.w_str(descr ? descr : "");
    write_task_pstor_var(w, task);
    mgr->send_rpc_all(XrrMsgType::TASK_UPDATE, w.buf);
}

static void handle_task_update(lua_State* L, XrrReader& rd)
{
    u64        netid       = rd.r_u64();
    XrrStrView task_id     = rd.r_str();
    u32        giver_id    = rd.r_u32();
    u16        stage       = rd.r_u16();
    u8         state       = rd.r_u8();
    u32        target_id   = rd.r_u32();  // host's current_target; 0 = no target
    XrrStrView shadow_sec  = rd.r_str();   // shadow-spawn metadata (see the sender above)
    float      shadow_x    = rd.r_f32();
    float      shadow_y    = rd.r_f32();
    float      shadow_z    = rd.r_f32();
    u32        shadow_lvid = rd.r_u32();
    u16        shadow_gvid = rd.r_u16();
    XrrStrView title       = rd.r_str();   // host's resolved text; "" = host had none
    XrrStrView descr       = rd.r_str();

    apply_task_pstor_var(L, task_id, rd);

    xrr_lua_push_u64_str(L, netid);   // steam64 → string (precision)
    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, giver_id);
    lua_pushnumber(L, target_id); 
    lua_pushnumber(L, state);
    lua_pushnumber(L, stage);
    lua_pushlstring(L, shadow_sec.ptr, shadow_sec.len);
    lua_pushnumber(L, shadow_x);
    lua_pushnumber(L, shadow_y);
    lua_pushnumber(L, shadow_z);
    lua_pushnumber(L, shadow_lvid);
    lua_pushnumber(L, shadow_gvid);
    lua_pushlstring(L, title.ptr, title.len);
    lua_pushlstring(L, descr.ptr, descr.len);
    xrr_lua_call_safe(L, "OnPlayerTask", 14);
}

// Assault-task "Unknown enemy" red spot (TASK_ENEMY_SPOT). show==0 carries only
// the task id; show==1 adds anchor + shadow meta (same shape as TASK_UPDATE's
// target tail). Lua OnTaskEnemySpot stores the meta; a peer-side render loop
// resolves the anchor and maintains the level map spot with a keepalive TTL.
// Assault-task "Unknown enemy" red spot (see TASK_ENEMY_SPOT in xrr_net_rpc.h).
// squad_srv_id is the enemy squad's srv id; resolved to a mirrorable member
// (commander) exactly like task targets so the peer anchor chain applies.
void xrr_pda_send_task_enemy_spot(XrrNetManager* mgr, pcstr task_id, bool show,
                                  u32 squad_srv_id)
{
    XrrWriter w;
    w.w_u8(show ? 1 : 0);
    w.w_str(task_id ? task_id : "");
    if (show)
    {
        const u32 anchor = XrrJoinSync::resolve_task_marker_anchor(squad_srv_id);
        w.w_u32(anchor);
        XrrJoinSync::write_task_shadow_meta(w, anchor);
    }
    mgr->send_rpc_all(XrrMsgType::TASK_ENEMY_SPOT, w.buf);
}

static void handle_task_enemy_spot(lua_State* L, XrrReader& rd)
{
    u8         show    = rd.r_u8();
    XrrStrView task_id = rd.r_str();

    if (!show)
    {
        lua_pushlstring(L, task_id.ptr, task_id.len);
        lua_pushboolean(L, 0);
        xrr_lua_call_safe(L, "OnTaskEnemySpot", 2);
        return;
    }

    u32        anchor_id   = rd.r_u32();
    XrrStrView shadow_sec  = rd.r_str();
    float      shadow_x    = rd.r_f32();
    float      shadow_y    = rd.r_f32();
    float      shadow_z    = rd.r_f32();
    u32        shadow_lvid = rd.r_u32();
    u16        shadow_gvid = rd.r_u16();

    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushboolean(L, 1);
    lua_pushnumber(L, anchor_id);
    lua_pushlstring(L, shadow_sec.ptr, shadow_sec.len);
    lua_pushnumber(L, shadow_x);
    lua_pushnumber(L, shadow_y);
    lua_pushnumber(L, shadow_z);
    lua_pushnumber(L, shadow_lvid);
    lua_pushnumber(L, shadow_gvid);
    xrr_lua_call_safe(L, "OnTaskEnemySpot", 9);
}

void xrr_pda_send_forced_task_state(XrrNetManager* mgr, pcstr task_id, u8 state)
{
    if (XrrJoinSync::xrr_task_is_local(task_id)) return;
    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_str(task_id);
    w.w_u8(state);
    mgr->send_up_or_fanout(XrrMsgType::FORCED_TASK, w.buf);
}

static void handle_forced_task(lua_State* L, XrrReader& rd)
{
    u64        netid   = rd.r_u64();
    XrrStrView task_id = rd.r_str();
    u8         state   = rd.r_u8();

    xrr_lua_push_u64_str(L, netid);   // steam64 → string (precision)
    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, state);
    xrr_lua_call_safe(L, "OnForcedTaskState", 3);
}

static void handle_task_sync_with(lua_State* L, XrrReader& rd)
{
    u64        netid    = rd.r_u64();
    XrrStrView task_id  = rd.r_str();
    u32        giver_id = rd.r_u32();
    u16        stage    = rd.r_u16();

    xrr_lua_push_u64_str(L, netid);   // steam64 → string (precision)
    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, giver_id);
    lua_pushnumber(L, stage);
    xrr_lua_call_safe(L, "OnTaskSyncWith", 4);
}

// MAP_SPOT_DELTA action codes — kept in sync with xrr_pda_sync.script.
enum MapSpotDeltaAction : u8
{
    MAP_SPOT_ROLE_ADD        = 0x01,
    MAP_SPOT_ROLE_REMOVE     = 0x02,
    // 0x03 / 0x04 RETIRED — were MAP_SPOT_FACTION_ADD / _REMOVE. Squad marks
    // moved to the host-authoritative SQUAD_REGISTRY channel. Codes left
    // reserved so the remaining sterrain/stash values don't shift; no handler.
    MAP_SPOT_FACTION_ADD     = 0x03,
    MAP_SPOT_FACTION_REMOVE  = 0x04,
    // Smart-terrain warfare circles. Peer applies with the host's server id
    // directly — assumes alife slots are deterministic for static level
    // entities (smart terrains spawned from level config). See
    // docs/impl_smart_terrain_sync.md for the full-mirror alternative.
    MAP_SPOT_STERRAIN_ADD    = 0x05,
    MAP_SPOT_STERRAIN_REMOVE = 0x06,
    // Stash / treasure spots. Anchor is a dynamic alife item (online when
    // actor near, offline cross-level). Peer resolves via mirror →
    // direct → shadow chain so the marker works even on a level the host
    // isn't on. ADD carries section + position so peer can shadow-spawn an
    // offline placeholder if needed.
    MAP_SPOT_STASH_ADD       = 0x07,
    MAP_SPOT_STASH_REMOVE    = 0x08,
};

static void handle_map_spot_delta(lua_State* L, XrrReader& rd)
{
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
        XrrPdaSync::recv_delta_sterrain_add(srv_id, spot_buf, hint.c_str());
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
        XrrStrView section = rd.r_str();
        float      x       = rd.r_f32();
        float      y       = rd.r_f32();
        float      z       = rd.r_f32();
        u32        lvid    = rd.r_u32();
        u16        gvid    = rd.r_u16();
        xr_vector<XrrNewsPart> hint_parts;
        if (!XrrNewsI18n::read_parts(rd, hint_parts)) break;
        // Rebuild in this machine's locale; unmatched parts carry host text.
        const xr_string hint = XrrNewsI18n::rebuild(hint_parts);
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA STASH_ADD srv=%u spot=%.*s section=%.*s hint=%s",
            srv_id, (int)spot.len, spot.ptr, (int)section.len, section.ptr, hint.c_str());
        char spot_buf[128], sec_buf[128];
        xrr_copy_strview(spot_buf, spot);
        xrr_copy_strview(sec_buf,  section);
        XrrPdaSync::recv_delta_stash_add(srv_id, spot_buf, sec_buf, x, y, z, lvid, gvid, hint.c_str());
        break;
    }
    case MAP_SPOT_STASH_REMOVE:
    {
        u32        srv_id       = rd.r_u32();
        XrrStrView spot         = rd.r_str();
        XrrStrView item_section = rd.r_str();
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA STASH_REMOVE srv=%u spot=%.*s item=%.*s",
            srv_id, (int)spot.len, spot.ptr, (int)item_section.len, item_section.ptr);
        char spot_buf[128];
        xrr_copy_strview(spot_buf, spot);
        char item_buf[128];
        xrr_copy_strview(item_buf, item_section);
        XrrPdaSync::recv_delta_stash_remove(srv_id, spot_buf, item_buf);
        break;
    }
    default:
        Msg("[xrRazom][PDA] MAP_SPOT_DELTA unknown action=0x%02X", action);
        break;
    }
}

// Peer → host: forward deploy request. Host's Lua handler creates the alife
// item at the requested coords + places the requested map spot, which goes
// through the host wrapper and rebroadcasts STASH_ADD to all peers.
static void handle_peer_stash_deploy(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView section      = rd.r_str();
    float      x            = rd.r_f32();
    float      y            = rd.r_f32();
    float      z            = rd.r_f32();
    u32        lvid         = rd.r_u32();
    u16        gvid         = rd.r_u16();
    XrrStrView hint         = rd.r_str();
    XrrStrView spot_type    = rd.r_str();
    XrrStrView item_section = rd.r_str();
    Msg("[xrRazom][PDA] PEER_STASH_DEPLOY recv: section=%.*s spot=%.*s item=%.*s pos=(%.1f,%.1f,%.1f)",
        (int)section.len, section.ptr, (int)spot_type.len, spot_type.ptr,
        (int)item_section.len, item_section.ptr, x, y, z);
    lua_pushlstring(L, section.ptr, section.len);
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, z);
    lua_pushnumber(L, lvid);
    lua_pushnumber(L, gvid);
    lua_pushlstring(L, hint.ptr, hint.len);
    lua_pushlstring(L, spot_type.ptr, spot_type.len);
    lua_pushlstring(L, item_section.ptr, item_section.len);
    xrr_lua_call_safe(L, "OnPeerStashDeploy", 9);
    (void)sender;
}

// ── Quest sync handlers ─────────────────────────────────────────────────────

void xrr_pda_send_quest_list_request(XrrNetManager* mgr, u32 npc_host_id)
{
    XrrWriter w;
    w.w_u32(npc_host_id);
    mgr->send_to_host_reliable(XrrMsgType::QUEST_LIST_REQUEST, w.buf);
}

void xrr_pda_send_quest_list_response(XrrNetManager* mgr, HSteamNetConnection conn,
                                      u32 npc_host_id, const char* blob, size_t blob_len)
{
    XrrWriter w;
    w.w_u32(npc_host_id);
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    mgr->send_rpc_to_conn(conn, XrrMsgType::QUEST_LIST_RESPONSE, w.buf);
}

void xrr_pda_send_quest_accept(XrrNetManager* mgr, pcstr task_id, u32 npc_host_id,
                               pcstr fetch_sec, u32 fetch_count)
{
    // Peer → host: a peer's own personal task is never asked for either. Pseudo-ids
    // (__barrier_*, __companion_*) are never in the registry and pass through.
    if (XrrJoinSync::xrr_task_is_local(task_id)) return;
    XrrWriter w;
    w.w_str(task_id);
    w.w_u32(npc_host_id);
    // Peer-chosen fetch item (lttz_ll_medical_supplies & any on_init=setup_fetch_task
    // task): the host adopts it so the shared journal agrees. Empty for non-fetch tasks.
    w.w_str(fetch_sec ? fetch_sec : "");
    w.w_u32(fetch_count);
    mgr->send_to_host_reliable(XrrMsgType::QUEST_ACCEPT, w.buf);
}

void xrr_pda_send_quest_skip(XrrNetManager* mgr, u32 npc_host_id)
{
    XrrWriter w;
    w.w_u32(npc_host_id);
    mgr->send_to_host_reliable(XrrMsgType::QUEST_SKIP, w.buf);
}

void xrr_pda_send_quest_reward(XrrNetManager* mgr, pcstr task_id, s32 money,
                               pcstr items_blob, pcstr gw_blob)
{
    XrrWriter w;
    w.w_str(task_id);
    w.w_s32(money);
    w.w_str(items_blob);
    w.w_str(gw_blob);
    mgr->send_rpc_all(XrrMsgType::QUEST_REWARD, w.buf);

    // Host-authoritative: the reward goodwill the peers just applied to their
    // local actors must also land on their proxies (the canonical store), so a
    // later snapshot/restore carries it and RELATION_SYNC doesn't clobber it.
    xrr_proxy_apply_quest_goodwill(gw_blob);
}

static void handle_quest_list_request(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    u32 npc_host_id = rd.r_u32();
    Msg("[xrRazom][Quest] QUEST_LIST_REQUEST npc=%u", npc_host_id);
    lua_pushnumber(L, static_cast<lua_Number>(sender));
    lua_pushnumber(L, npc_host_id);
    xrr_lua_call_safe(L, "OnQuestListRequest", 2);
}

static void handle_quest_list_response(lua_State* L, XrrReader& rd)
{
    u32 npc_host_id = rd.r_u32();
    size_t blob_len = rd.end - rd.p;
    const char* blob = reinterpret_cast<const char*>(rd.p);
    rd.p = rd.end;

    lua_pushnumber(L, npc_host_id);
    lua_pushlstring(L, blob, blob_len);

    Msg("[xrRazom][Quest] QUEST_LIST_RESPONSE npc=%u blob=%u",
        npc_host_id, (u32)blob_len);
    xrr_lua_call_safe(L, "OnQuestListResponse", 2);
}

static void handle_quest_accept(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView task_id     = rd.r_str();
    u32        npc_host_id  = rd.r_u32();
    XrrStrView fetch_sec    = rd.r_str();   // peer-chosen fetch item, "" for non-fetch tasks
    u32        fetch_count  = rd.r_u32();
    Msg("[xrRazom][Quest] QUEST_ACCEPT task=%.*s npc=%u fetch=%.*s x%u",
        (int)task_id.len, task_id.ptr, npc_host_id,
        (int)fetch_sec.len, fetch_sec.ptr, fetch_count);
    lua_pushnumber(L, static_cast<lua_Number>(sender));
    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, npc_host_id);
    lua_pushlstring(L, fetch_sec.ptr, fetch_sec.len);
    lua_pushnumber(L, fetch_count);
    xrr_lua_call_safe(L, "OnQuestAccept", 5);
}

static void handle_quest_skip(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    u32 npc_host_id = rd.r_u32();
    Msg("[xrRazom][Quest] QUEST_SKIP npc=%u", npc_host_id);
    lua_pushnumber(L, static_cast<lua_Number>(sender));
    lua_pushnumber(L, npc_host_id);
    xrr_lua_call_safe(L, "OnQuestSkip", 2);
}

static void handle_quest_reward(lua_State* L, XrrReader& rd)
{
    XrrStrView task_id    = rd.r_str();
    s32        money      = rd.r_s32();
    XrrStrView items_blob = rd.r_str();
    XrrStrView gw_blob    = rd.r_str();

    lua_pushlstring(L, task_id.ptr, task_id.len);
    lua_pushnumber(L, money);
    lua_pushlstring(L, items_blob.ptr, items_blob.len);
    lua_pushlstring(L, gw_blob.ptr, gw_blob.len);

    Msg("[xrRazom][Quest] QUEST_REWARD task=%.*s money=%d items_len=%u gw_len=%u",
        (int)task_id.len, task_id.ptr, money, items_blob.len, gw_blob.len);
    xrr_lua_call_safe(L, "OnQuestReward", 4);
}

// ── PDA statistics / rankings / NPC messages ────────────────────────────────

void xrr_pda_send_stat_increment(XrrNetManager* mgr, u64 target_netid, pcstr key,
                                 u8 count, s16 rank_delta, s16 rep_delta)
{
    XrrWriter w;
    w.w_str(key);
    w.w_u8(count);
    w.w_i16(rank_delta);
    w.w_i16(rep_delta);
    if (target_netid == 0)
        mgr->send_rpc_all(XrrMsgType::STAT_INCREMENT, w.buf);
    else
        mgr->send_rpc_to(target_netid, XrrMsgType::STAT_INCREMENT, w.buf);
}

void xrr_pda_send_stat_increment_all(XrrNetManager* mgr, pcstr key, u8 count,
                                     s16 rank_delta, s16 rep_delta)
{
    XrrWriter w;
    w.w_str(key);
    w.w_u8(count);
    w.w_i16(rank_delta);
    w.w_i16(rep_delta);
    mgr->send_rpc_all(XrrMsgType::STAT_INCREMENT, w.buf);
}

static void handle_stat_increment(lua_State* L, XrrReader& rd)
{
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
    XrrWriter w;
    w.w_u32(actor_rank);
    mgr->send_to_host_reliable(XrrMsgType::RANKING_REQUEST, w.buf);
}

void xrr_pda_send_ranking_response(XrrNetManager* mgr, HSteamNetConnection conn,
                                   const char* blob, size_t blob_len)
{
    XrrWriter w;
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    mgr->send_rpc_to_conn(conn, XrrMsgType::RANKING_RESPONSE, w.buf);
}

void xrr_pda_send_info(XrrNetManager* mgr, const char* blob, size_t blob_len)
{
    XrrWriter w;
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    mgr->send_rpc_all(XrrMsgType::PDA_INFO, w.buf);
}

// peer → host: a looted NPC PDA revealed stash `box_id` (static all.spawn
// invbox — identity id on both machines). Host assigns the authoritative
// content and places its own map spot, which the stash channel then
// broadcasts to every peer.
void xrr_pda_send_stash_reveal(XrrNetManager* mgr, u32 box_id, pcstr spot_type, pcstr hint)
{
    XrrWriter w;
    w.w_u32(box_id);
    w.w_str(spot_type ? spot_type : "");
    w.w_str(hint ? hint : "");
    mgr->send_to_host_reliable(XrrMsgType::PDA_STASH_REVEAL, w.buf);
}

// host → all peers: opaque RF-receiver frequency-table blob (see RF_BIND).
void xrr_pda_send_rf_bind(XrrNetManager* mgr, const char* blob, size_t blob_len)
{
    XrrWriter w;
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    mgr->send_rpc_all(XrrMsgType::RF_BIND, w.buf);
}

static void handle_ranking_request(lua_State* L, XrrReader& rd,
                                   HSteamNetConnection sender)
{
    u32 actor_rank = rd.r_u32();
    lua_pushnumber(L, static_cast<lua_Number>(sender));
    lua_pushnumber(L, actor_rank);
    xrr_lua_call_safe(L, "OnRankingRequest", 2);
}

static void handle_ranking_response(lua_State* L, XrrReader& rd)
{
    size_t blob_len = rd.end - rd.p;
    const char* blob = reinterpret_cast<const char*>(rd.p);
    rd.p = rd.end;
    lua_pushlstring(L, blob, blob_len);
    xrr_lua_call_safe(L, "OnRankingResponse", 1);
}

static void handle_pda_info(lua_State* L, XrrReader& rd)
{
    size_t blob_len = rd.end - rd.p;
    const char* blob = reinterpret_cast<const char*>(rd.p);
    rd.p = rd.end;
    lua_pushlstring(L, blob, blob_len);
    xrr_lua_call_safe(L, "OnPdaInfo", 1);
}

// peer → host: stash reveal from a looted NPC PDA. box_id is a static
// all.spawn invbox id (identity on both machines); the handler validates it
// against treasure_manager.caches before assigning content.
static void handle_pda_stash_reveal(lua_State* L, XrrReader& rd)
{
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

// host → peer: RF-receiver frequency table. Opaque blob — xrr_patch_radio unpacks
// it (host→local id resolution + table fill); C++ just hands the bytes to Lua.
static void handle_rf_bind(lua_State* L, XrrReader& rd)
{
    size_t blob_len = rd.end - rd.p;
    const char* blob = reinterpret_cast<const char*>(rd.p);
    rd.p = rd.end;
    lua_pushlstring(L, blob, blob_len);
    xrr_lua_call_safe(L, "OnRfBind", 1);
}

// ── Dispatcher ───────────────────────────────────────────────────────────────

bool xrr_dispatch_pda_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                          HSteamNetConnection sender)
{
    switch (type)
    {
    case XrrMsgType::TASK_UPDATE:          handle_task_update(L, rd); return true;
    case XrrMsgType::TASK_ENEMY_SPOT:      handle_task_enemy_spot(L, rd); return true;
    case XrrMsgType::FORCED_TASK:          handle_forced_task(L, rd); return true;
    case XrrMsgType::TASK_SYNC_WITH:       handle_task_sync_with(L, rd); return true;
    case XrrMsgType::MAP_SPOT_DELTA:       handle_map_spot_delta(L, rd); return true;
    case XrrMsgType::SQUAD_REGISTRY:       XrrSquadSync::recv_delta(rd); return true;
    case XrrMsgType::PEER_STASH_DEPLOY:    handle_peer_stash_deploy(L, rd, sender); return true;
    case XrrMsgType::QUEST_LIST_REQUEST:   handle_quest_list_request(L, rd, sender); return true;
    case XrrMsgType::QUEST_LIST_RESPONSE:  handle_quest_list_response(L, rd); return true;
    case XrrMsgType::QUEST_ACCEPT:         handle_quest_accept(L, rd, sender); return true;
    case XrrMsgType::QUEST_SKIP:           handle_quest_skip(L, rd, sender); return true;
    case XrrMsgType::QUEST_REWARD:         handle_quest_reward(L, rd); return true;
    case XrrMsgType::STAT_INCREMENT:       handle_stat_increment(L, rd); return true;
    case XrrMsgType::RANKING_REQUEST:      handle_ranking_request(L, rd, sender); return true;
    case XrrMsgType::RANKING_RESPONSE:     handle_ranking_response(L, rd); return true;
    case XrrMsgType::PDA_INFO:             handle_pda_info(L, rd); return true;
    case XrrMsgType::PDA_STASH_REVEAL:     handle_pda_stash_reveal(L, rd); return true;
    case XrrMsgType::RF_BIND:              handle_rf_bind(L, rd); return true;
    default: return false;
    }
}
