#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_perf_stats.h"  // dispatch counters
#include "../core/xrr_engine_bridge.h"  // g_xrr_perf_probe cvar
#include "xrr_perf_probe.h"          // xrr_probe_note_inbound() — per-frame inbound tap
#include "xrr_host_transition.h"     // CLIENT_READY held through the settle window
#include "xrr_world_entry.h"         // LOAD_LEVEL held through a peer world build
#include "../sync/xrr_teleport_sync.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../core/xrr_id_space.h"   // lease grant/refill handlers
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_corpse_sync.h"
#include "../sync/xrr_heli_sync.h"
#include "../sync/xrr_telekinesis_sync.h"
#include "../sync/xrr_relation_sync.h"
#include "../sync/xrr_disguise_sync.h"
#include "../sync/xrr_peer_report.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_world_mdata.h"
#include "../sync/xrr_send_to_peer.h"
#include "../sync/xrr_possession.h"   // gift = avatar → avatar transfer
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"   // xrr_item_mdata_ready: the CLIENT_READY hold
#include "../sync/xrr_achievement_sync.h"
#include "../sync/xrr_route_sync.h"
#include "../sync/xrr_encyclopedia_sync.h"
#include "../sync/xrr_rename_sync.h"
#include "../sync/xrr_mutant_loot_sync.h"
#include "../sync/xrr_wounded.h"
#include "xrr_rpc_npc_trade.h"   // dispatch + ITEM_INTENT sub-ops
#include "xrr_rpc_player_sync.h" // dispatch + PEER_ANIM / MONEY_TRANSFER senders
#include "xrr_rpc_join.h"        // dispatch + character select / transition notice / difficulty
#include "xrr_rpc_pda.h"         // dispatch + task / quest / stat / ranking / pda senders
#include "xrr_rpc_world.h"       // dispatch + interact / door / time / weather / effector senders
#include "xrr_net_manager.h"
#include "ai_space.h"        // ai().get_alife() — join-flow readiness gate
#include "alife_simulator.h"
#include "Level.h"           // Level().CurrentEntity() — gift into the host actor
#include "Actor.h"           // CActor cast for the same
#include "UIGameCustom.h"
#include "string_table.h"
#include "../../../xrEngine/xr_ioconsole.h"
#include "xrr_transport.h"  // forwards SteamNetworkingSockets() to active transport
#include <unordered_map>

// Domain handlers (defined in xrr_rpc_*.cpp)
bool xrr_dispatch_alife_msg       (lua_State* L, XrrMsgType type, XrrReader& rd);
// ITEM_INTENT per-op handlers (op byte consumed by dispatch_typed below)
void xrr_handle_inv_item_op       (u8 op, XrrReader& rd, HSteamNetConnection sender);
void xrr_handle_player_item_pickup(lua_State* L, XrrReader& rd, HSteamNetConnection sender);
void xrr_handle_player_item_drop  (XrrReader& rd, HSteamNetConnection sender);
void xrr_handle_npc_hit_peer      (lua_State* L, XrrReader& rd);
void xrr_apply_monster_ability_effect(XrrReader& rd);
void xrr_handle_monster_control_edge(XrrReader& rd);
void xrr_handle_stalker_planner_edge(XrrReader& rd);

// ── RPC stats logging ─────────────────────────────────────────────────────────
// Runtime-toggled by console cvar "xrr_rpc_stats" (0 = off); accumulates inbound
// + outbound volume per XrrMsgType, dumped every 5 s ([RPC-stats] / [RPC-out]).
// Off costs only a per-message branch check.
int g_xrr_rpc_stats = 0;

// ── Slot-table self-checks ───────────────────────────────────────────────────
// The enum, the log names below and the join-flow set are all generated from
// net/xrr_msg_table.h, so they cannot disagree. Two hazards survive that: a
// duplicate log name (silently merges two stats counters) and an empty expansion.

#define XRR_MSG(name, jf, s) s,
static constexpr const char* k_all_shorts[] = {
#include "xrr_msg_table.h"
};
#undef XRR_MSG

static constexpr size_t k_msg_row_count = sizeof(k_all_shorts) / sizeof(k_all_shorts[0]);

static constexpr bool xrr_msg_str_eq(const char* a, const char* b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static constexpr bool xrr_msg_shorts_unique()
{
    for (size_t i = 0; i < k_msg_row_count; ++i)
        for (size_t j = i + 1; j < k_msg_row_count; ++j)
            if (xrr_msg_str_eq(k_all_shorts[i], k_all_shorts[j])) return false;
    return true;
}

// A floor, not a count: an include guard in the table, or a macro left
// undefined, empties every expansion after the first, and nothing else here
// would fail loudly.  Deliberately not an equality — the whole point of the
// table is that adding a row costs one row.
static_assert(k_msg_row_count >= 100,  "xrr_msg_table.h: an expansion came out empty or partial");
static_assert(xrr_msg_shorts_unique(), "xrr_msg_table.h: two rows claim the same RPC-stats name");

// The fingerprint check rides INSIDE HELLO, so the receive loop recognizes a
// HELLO by raw first byte before any check can run — and every build ever
// shipped sends it as 0x00. A row filed above HELLO would land a mismatched
// peer's HELLO on whatever message owns byte 0 instead of the clean reject.
static_assert(static_cast<u8>(XrrMsgType::HELLO) == 0,
              "HELLO is matched by raw byte before the fingerprint check can run - row 0 is its wire value, forever");

// Fingerprint of the row ORDER, which is what the values are.  FNV-1a over the
// enumerator names; any row added, removed or moved changes it, and HELLO
// carries it so a peer built from a different table is rejected up front.
static constexpr u32 xrr_msg_fnv1a(const char* s, u32 h)
{
    while (*s) { h = (h ^ static_cast<u32>(static_cast<unsigned char>(*s++))) * 16777619u; }
    return h;
}

static constexpr u32 xrr_msg_table_hash()
{
    u32 h = 2166136261u;
#define XRR_MSG(name, jf, s) h = xrr_msg_fnv1a(#name, h);
#include "xrr_msg_table.h"
#undef XRR_MSG
    return h;
}

static constexpr u32 k_msg_table_hash = xrr_msg_table_hash();

u32 xrr_msg_table_fingerprint() { return k_msg_table_hash; }

static const char* xrr_msg_type_name(u8 t)
{
    switch (static_cast<XrrMsgType>(t))
    {
#define XRR_MSG(name, jf, s) case XrrMsgType::name: return s;
#include "xrr_msg_table.h"
#undef XRR_MSG
    default: return "UNKNOWN";
    }
}

struct XrrRpcStats
{
    struct Entry { u32 count; u32 bytes; u32 coalesced; u32 deferred; };
    Entry   by_type[256];
    u32     total_frames;
    u32     frames_with_deferrals;
    u32     last_log_time;

    void reset()
    {
        memset(by_type, 0, sizeof(by_type));
        total_frames = 0;
        frames_with_deferrals = 0;
        last_log_time = GetTickCount();
    }

    void log_and_reset()
    {
        string4096 buf;
        int pos = 0;
        pos += xr_sprintf(buf + pos, sizeof(buf) - pos,
                          "[xrRazom][RPC-stats] %u frames (%u deferred) | ",
                          total_frames, frames_with_deferrals);

        for (int t = 0; t < 256; ++t)
        {
            const Entry& e = by_type[t];
            if (e.count == 0) continue;
            int wrote = xr_sprintf(buf + pos, sizeof(buf) - pos,
                                   "%s:%u(%uB", xrr_msg_type_name((u8)t), e.count, e.bytes);
            pos += wrote;
            if (e.coalesced > 0)
            {
                wrote = xr_sprintf(buf + pos, sizeof(buf) - pos, ",-%u", e.coalesced);
                pos += wrote;
            }
            if (e.deferred > 0)
            {
                wrote = xr_sprintf(buf + pos, sizeof(buf) - pos, ",d%u", e.deferred);
                pos += wrote;
            }
            wrote = xr_sprintf(buf + pos, sizeof(buf) - pos, ") ");
            pos += wrote;
            if (pos >= (int)sizeof(buf) - 64) break;
        }
        Msg("%s", buf);
        reset();
    }
};

static XrrRpcStats s_rpc_stats = {};

struct XrrRpcOutStats
{
    struct Entry { u32 count; u32 bytes; };
    Entry by_type[256];
    u32   last_log_time;

    void reset()
    {
        memset(by_type, 0, sizeof(by_type));
        last_log_time = GetTickCount();
    }

    void record(XrrMsgType type, u32 payload_bytes, u32 peer_count)
    {
        u8 t = static_cast<u8>(type);
        by_type[t].count += peer_count;
        by_type[t].bytes += (1 + payload_bytes) * peer_count;
    }

    void maybe_log()
    {
        if (last_log_time == 0) last_log_time = GetTickCount();
        if (GetTickCount() - last_log_time < 5000) return;

        string4096 buf;
        int pos = 0;
        pos += xr_sprintf(buf + pos, sizeof(buf) - pos, "[xrRazom][RPC-out] ");

        bool any = false;
        for (int t = 0; t < 256; ++t)
        {
            const Entry& e = by_type[t];
            if (e.count == 0) continue;
            any = true;
            int wrote = xr_sprintf(buf + pos, sizeof(buf) - pos,
                                   "%s:%u(%uB) ", xrr_msg_type_name((u8)t), e.count, e.bytes);
            pos += wrote;
            if (pos >= (int)sizeof(buf) - 64) break;
        }
        if (any)
            Msg("%s", buf);
        reset();
    }
};

static XrrRpcOutStats s_rpc_out_stats = {};

// ── Wire helpers ──────────────────────────────────────────────────────────────

static xr_vector<u8> make_packet(XrrMsgType type, const xr_vector<u8>& payload)
{
    xr_vector<u8> buf;
    buf.reserve(1 + payload.size());
    buf.push_back(static_cast<u8>(type));
    buf.insert(buf.end(), payload.begin(), payload.end());
    return buf;
}

// ── Thread-safe inbound queue ─────────────────────────────────────────────────

// Pure type test, defined with is_join_flow_msg below; touches no world state, so
// enqueue() may call it from whatever thread it ends up running on.
static bool is_join_flow_candidate(u8 type_byte);

// Arrival stamp of the message dispatch_one is currently running. Set once per
// dispatch on the main thread; read by handlers through xrr_msg_queue_wait_ms().
static u32 s_cur_recv_ms = 0;

u32 xrr_msg_queue_wait_ms()
{
    if (!s_cur_recv_ms) return 0;
    return GetTickCount() - s_cur_recv_ms;   // u32 arithmetic rides the 49-day wrap
}

void XrrRpcDispatcher::enqueue(HSteamNetConnection sender, const void* data, u32 size)
{
    XrrRawMessage msg;
    msg.sender = sender;
    msg.recv_ms = GetTickCount();
    msg.data.assign(static_cast<const u8*>(data),
                    static_cast<const u8*>(data) + size);
    std::lock_guard<std::mutex> lk(m_mutex);
    if (size > 0 && is_join_flow_candidate(static_cast<const u8*>(data)[0]))
        m_join_flow_pending = true;
    m_queue.push(std::move(msg));
}

void XrrRpcDispatcher::flush()
{
    std::lock_guard<std::mutex> lk(m_mutex);
    std::queue<XrrRawMessage> empty;
    std::swap(m_queue, empty);
    // Budget-deferred messages are session state too — without this they replay
    // into the NEXT session (stale conns, recycled ids, wrong-level positions).
    m_deferred.clear();
    // Both latches describe the queue that just went away.
    m_join_flow_pending   = false;
    m_world_gated_pending = false;   // the parked STATIC_LIVE_SET went with the queue
}

void XrrRpcDispatcher::purge_type(XrrMsgType type)
{
    const u8 want = static_cast<u8>(type);   // data[0] is the prepended type byte
    std::lock_guard<std::mutex> lk(m_mutex);

    // std::queue has no erase — rebuild keeping everything except `want`.
    u32 dropped = 0;
    std::queue<XrrRawMessage> kept;
    while (!m_queue.empty())
    {
        XrrRawMessage& m = m_queue.front();
        if (!m.data.empty() && m.data[0] == want) ++dropped;
        else kept.push(std::move(m));
        m_queue.pop();
    }
    std::swap(m_queue, kept);

    for (auto it = m_deferred.begin(); it != m_deferred.end(); )
    {
        if (!it->data.empty() && it->data[0] == want) { ++dropped; it = m_deferred.erase(it); }
        else ++it;
    }

    if (dropped)
        Msg("[xrRazom][RPC] purged %u queued %s message(s)", dropped, xrr_msg_type_name(want));
}

// ── Outbound ──────────────────────────────────────────────────────────────────

// One reliable send of an already-framed packet, so the single-target and
// fan-out paths cannot drift. A failed reliable send is a DROP, not a retry —
// silence here once cost a stranded join, so every failure is loud.
// `payload_bytes` excludes the framed packet's extra type byte.
bool XrrRpcDispatcher::send_reliable_pkt(HSteamNetConnection conn,
                                         XrrMsgType type,
                                         const xr_vector<u8>& pkt,
                                         u32 payload_bytes)
{
    if (conn == k_HSteamNetConnection_Invalid) return false;
    if (g_xrr_rpc_stats) s_rpc_out_stats.record(type, payload_bytes, 1);
    const EResult res = SteamNetworkingSockets()->SendMessageToConnection(
        conn, pkt.data(), static_cast<u32>(pkt.size()),
        k_nSteamNetworkingSend_Reliable, nullptr);
    if (res != k_EResultOK)
        Msg("![xrRazom][RPC] RELIABLE SEND FAILED %s (%u bytes) res=%d — receiver will desync",
            xrr_msg_type_name(static_cast<u8>(type)), (u32)pkt.size(), (int)res);
    return res == k_EResultOK;
}

bool XrrRpcDispatcher::send_reliable(HSteamNetConnection conn,
                                     XrrMsgType type,
                                     const xr_vector<u8>& payload)
{
    const bool ok = send_reliable_pkt(conn, type, make_packet(type, payload),
                                      (u32)payload.size());
    if (g_xrr_rpc_stats) s_rpc_out_stats.maybe_log();
    return ok;
}

void XrrRpcDispatcher::send_unreliable(HSteamNetConnection conn,
                                       XrrMsgType type,
                                       const xr_vector<u8>& payload)
{
    if (conn == k_HSteamNetConnection_Invalid) return;
    if (g_xrr_rpc_stats) s_rpc_out_stats.record(type, (u32)payload.size(), 1);
    auto pkt = make_packet(type, payload);
    SteamNetworkingSockets()->SendMessageToConnection(
        conn, pkt.data(), static_cast<u32>(pkt.size()),
        k_nSteamNetworkingSend_Unreliable, nullptr);
    if (g_xrr_rpc_stats) s_rpc_out_stats.maybe_log();
}

bool XrrRpcDispatcher::broadcast_reliable(const xr_vector<HSteamNetConnection>& peers,
                                          XrrMsgType type,
                                          const xr_vector<u8>& payload)
{
    if (peers.empty()) return true;
    // One packet build for the whole fan-out (mirrors broadcast_unreliable) —
    // SendMessageToConnection copies synchronously, so the buffer is reusable.
    const auto pkt = make_packet(type, payload);
    const u32  payload_bytes = (u32)payload.size();
    bool all_ok = true;
    for (auto conn : peers)
        if (!send_reliable_pkt(conn, type, pkt, payload_bytes))
            all_ok = false;
    if (g_xrr_rpc_stats) s_rpc_out_stats.maybe_log();
    return all_ok;
}

void XrrRpcDispatcher::broadcast_unreliable(const xr_vector<HSteamNetConnection>& peers,
                                             XrrMsgType type,
                                             const xr_vector<u8>& payload)
{
    if (peers.empty()) return;
    if (g_xrr_rpc_stats) s_rpc_out_stats.record(type, (u32)payload.size(), (u32)peers.size());
    auto pkt = make_packet(type, payload);
    for (auto conn : peers)
    {
        if (conn != k_HSteamNetConnection_Invalid)
            SteamNetworkingSockets()->SendMessageToConnection(
                conn, pkt.data(), static_cast<u32>(pkt.size()),
                k_nSteamNetworkingSend_Unreliable, nullptr);
    }
    if (g_xrr_rpc_stats) s_rpc_out_stats.maybe_log();
}

// ── Peer-delegated save/load handlers ─────────────────────────────────────────

static bool check_peer_save_load_allowed(XrrNetManager* mgr, const char* tag)
{
    if (!mgr || !mgr->is_host()) return false;

    if (!xrr_setting(XRR_SET_ALLOW_PEER_SAVE_LOAD)) {
        Msg("[xrRazom] %s denied by the host's settings", tag);
        return false;
    }

    if (!mgr->check_peer_save_load_cooldown()) {
        Msg("[xrRazom] %s throttled (cooldown)", tag);
        return false;
    }

    return true;
}

static void handle_peer_quicksave_request(lua_State* L, XrrReader& rd)
{
    const u64 requester = rd.r_u64();
    auto* mgr = XrrNetManager::get();
    if (!check_peer_save_load_allowed(mgr, "PEER_QUICKSAVE_REQUEST")) return;
    // Requester netid so the host's own on_before_save_input chain can answer a
    // refusal to that peer alone (PEER_SCREEN_MSG kind 1).
    xrr_lua_push_u64_str(L, requester);
    if (!xrr_lua_call_safe(L, "OnPeerQuicksaveRequest", 1))
        Msg("![xrRazom] PEER_QUICKSAVE_REQUEST: Lua call failed (function missing or error)");
}

static void handle_peer_load_last_save_request()
{
    auto* mgr = XrrNetManager::get();
    if (!check_peer_save_load_allowed(mgr, "PEER_LOAD_LAST_SAVE_REQUEST")) return;
    Msg("[xrRazom] PEER_LOAD_LAST_SAVE_REQUEST accepted — executing load_last_save");
    // Arm the menu block for the whole load: a dead host pressing Space mid-load
    // opens the main menu, whose scripted page the Lua-VM reset then frees under a
    // live input-stack pointer, and the intro sequencer walks into it. Close any
    // menu already open now, while the page is still valid.
    xrr_arm_host_menu_block();
    Console->Execute("main_menu off");
    Console->Execute("load_last_save");
}

static void handle_peer_sleep_request(lua_State* L, XrrReader& rd)
{
    const u8 hours = rd.r_u8();
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host())
    {
        Msg("![xrRazom] SLEEP_REQUEST: ignored on non-host");
        return;
    }
    lua_pushinteger(L, hours);
    if (!xrr_lua_call_safe(L, "OnPeerSleepRequest", 1))
        Msg("![xrRazom] SLEEP_REQUEST: Lua call failed (function missing or error)");
}

static void handle_sleep_begin(lua_State* L, XrrReader& rd)
{
    const u8 hours = rd.r_u8();
    auto* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host())
    {
        Msg("![xrRazom] SLEEP_BEGIN: ignored on host");
        return;
    }
    lua_pushinteger(L, hours);
    if (!xrr_lua_call_safe(L, "OnSleepBegin", 1))
        Msg("![xrRazom] SLEEP_BEGIN: Lua call failed (function missing or error)");
}

// ── Teleport sync handlers ────────────────────────────────────────────────────
// PEER_TELEPORT_REQUEST: host applies to itself (if in range) + re-broadcasts.
// TELEPORT_ALL: every recipient applies through the shared radius/level/dedup
// gate.  Payload read is symmetric with the writer in xrr_teleport_sync.cpp.

static void handle_peer_teleport_request(XrrReader& rd)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host())
    {
        Msg("![xrRazom][tp] PEER_TELEPORT_REQUEST: ignored on non-host");
        return;
    }
    xrr_teleport_handle_request(mgr, rd);
}

static void handle_teleport_all(XrrReader& rd)
{
    Fvector dest, origin;
    dest.x   = rd.r_f32(); dest.y   = rd.r_f32(); dest.z   = rd.r_f32();
    const float heading = rd.r_f32();
    const bool  has_dir = rd.r_u8() != 0;
    origin.x = rd.r_f32(); origin.y = rd.r_f32(); origin.z = rd.r_f32();
    const u16   gvid    = rd.r_u16();
    const float radius  = rd.r_f32();
    xrr_teleport_apply_filtered(dest, heading, has_dir, origin, gvid, radius);
}

static void handle_host_game_saved(XrrReader& rd)
{
    XrrStrView name = rd.r_str();
    xr_string s_name(name.ptr, name.len);

    if (CurrentGameUI())
    {
        StaticDrawableWrapper* s = CurrentGameUI()->AddCustomStatic("game_saved", true);
        if (s && s->wnd())
        {
            xr_string text = CStringTable().translate("st_game_saved").c_str();
            text += ": ";
            text += s_name;
            s->wnd()->TextItemControl()->SetText(text.c_str());
        }
    }
    Msg("[xrRazom] HOST_GAME_SAVED: %s", s_name.c_str());
}

// ── ITEM_INTENT GIVE (peer-to-peer gift) handler ─────────────────────────────
// Source side already destroyed the item. Host consumes locally when target is
// 0 (host-as-sender sentinel) or its own snetid, else forwards unchanged to the
// target peer. A peer always consumes; sender_nick rides along for naming.
static void notify_gift_received(lua_State* L, const xr_string& sender_nick)
{
    if (!L) return;
    lua_pushlstring(L, sender_nick.c_str(), sender_nick.size());
    if (!xrr_lua_call_safe(L, "OnPeerGiftReceived", 1))
        Msg("![xrRazom][send-to] OnPeerGiftReceived Lua call failed (handler missing?)");
}

static void handle_peer_give_item(lua_State* L, XrrReader& rd)
{
    const u64 sender_netid = rd.r_u64();
    const u64 target_netid = rd.r_u64();
    const XrrStrView nick_sv = rd.r_str();
    const xr_string sender_nick(nick_sv.ptr, nick_sv.len);
    XrrItemSnapshot snap;
    if (!snap.read(rd)) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        // A gift is an avatar → avatar transfer: the real entity moves so the
        // id survives. Must run before the giver's ITEM_INTENT REMOVE — the
        // giver sends this message first, before tearing its copy down (see
        // xrr_item_intent_give in xrr_item_intent_send.cpp).
        const u32 giver_avatar = sender_netid ? mgr->dummies().host_id(sender_netid) : 0;
        const bool host_is_recipient =
            (target_netid == 0 || target_netid == mgr->get_my_snetid());

        u16 dst = u16(-1);
        if (host_is_recipient)
        {
            CObject* actor = g_pGameLevel ? Level().CurrentEntity() : nullptr;
            if (actor && smart_cast<CActor*>(actor))
                dst = static_cast<u16>(actor->ID());
        }
        else
        {
            const u32 rcv_avatar = mgr->dummies().host_id(target_netid);
            if (rcv_avatar) dst = static_cast<u16>(rcv_avatar);
        }

        bool moved = false;
        if (giver_avatar != 0 && dst != u16(-1) && snap.item_id != u16(-1)
            && xrr_avatar_holds_item(static_cast<u16>(giver_avatar), snap.item_id,
                                     snap.section.c_str()))
        {
            // Refresh on every transfer OUT of an avatar.
            moved = xrr_transfer_item(snap.item_id, dst, nullptr, &snap);
        }
        if (moved)
        {
            // The intent that re-homed the entity owns the record update (same
            // split as pickup: PICKUP owns the entity, ADD owns the record) —
            // a gift destroys the peer's copy rather than moving it, so the
            // giver's REMOVE never fires. Idempotent if one does turn up.
            xrr_forget_avatar_item(sender_netid, snap.item_id);

            // The reparent is already stated on the fact channel by
            // xrr_transfer_item's ownership seam, which fires DURING the
            // transfer — so recipients get dest-self ahead of the relayed GIVE
            // below, and never race the gift handler's presence check.
        }
        else
        {
            // Refuse rather than relay: the giver no longer destroys its copy
            // optimistically, so completing only on transfer success is what
            // stops duplication. Rare — needs a genuinely missing entity or a
            // dead destination.
            Msg("![xrRazom][send-to] gift %s(%u) from %llu REFUSED: no avatar-held entity to "
                "transfer (giver avatar %u, dst %u) — the giver keeps it, nothing relayed",
                snap.section.c_str(), snap.item_id, sender_netid, giver_avatar, dst);
            return;
        }

        // Host is the recipient when target == 0 (sender-side host-as-host
        // sentinel) OR when target equals the host's own snetid (peer-side
        // takes the host's netid from its dummy registry — see the
        // "register dummy peer=<host_snetid> host=0 …" log line).
        if (host_is_recipient)
        {
            // The transfer already put the entity in the host actor's hands;
            // spawning as well would duplicate it.
            if (moved)
            {
                Msg("[xrRazom][send-to] received target=host from=%llu sec=%s id=%u (transferred)",
                    sender_netid, snap.section.c_str(), snap.item_id);
                notify_gift_received(L, sender_nick);
                return;
            }
            if (xrr_spawn_gift_into_actor(snap))
            {
                Msg("[xrRazom][send-to] received target=host from=%llu sec=%s",
                    sender_netid, snap.section.c_str());
                notify_gift_received(L, sender_nick);
            }
            return;
        }

        // Forward to the target peer, re-serialising header + snapshot (which
        // already carries the per-item se_object blob, so the relay round-trips
        // it for free). The snapshot's shared id rides with it, so the
        // recipient adopts the very id we just transferred.
        XrrWriter w;
        w.w_u8(XRR_INTENT_GIVE);
        w.w_u64(sender_netid);
        w.w_u64(target_netid);
        w.w_str(sender_nick.c_str());
        snap.write(w);
        mgr->send_rpc_to(target_netid, XrrMsgType::ITEM_INTENT, w.buf);
        Msg("[xrRazom][send-to] host relay from=%llu target=%llu sec=%s id=%u moved=%d",
            sender_netid, target_netid, snap.section.c_str(), snap.item_id, moved ? 1 : 0);
        return;
    }

    // Peer side — host already validated and routed.  Spawn locally.
    if (xrr_spawn_gift_into_actor(snap))
    {
        Msg("[xrRazom][send-to] received from=%llu sec=%s",
            sender_netid, snap.section.c_str());
        notify_gift_received(L, sender_nick);
    }
}

// ── Inbound typed dispatch (main-thread only) ─────────────────────────────────

// Unwraps flush_edges's coalesced entries back into the per-type payloads
// MONSTER_CONTROL_EDGE / STALKER_PLANNER_EDGE / ALIFE_NPC_WEAPON_CHANGE carry on
// their own. Restricted to exactly those three: nested dispatch of an
// arbitrary type would bypass dispatch_typed's join-flow gating.
static void xrr_handle_npc_edge_batch(lua_State* L, XrrReader& rd)
{
    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const u8  inner = rd.r_u8();
        const u16 len   = rd.r_u16();
        if (!rd.good()) break;

        if (len > rd.remaining())
        {
            Msg("![xrRazom][RPC] NPC_EDGE_BATCH: entry %u/%u len=%u exceeds remaining bytes — dropping rest",
                i, count, len);
            return;
        }
        // The writer always frames a non-empty payload, so a zero-length entry is
        // malformed — the inner handlers would read past an exhausted sub-reader.
        if (len == 0)
        {
            Msg("![xrRazom][RPC] NPC_EDGE_BATCH: entry %u/%u type 0x%02X has zero length — skipped", i, count, inner);
            continue;
        }

        // Sub-reader over the parent buffer: this message exists to cut per-edge
        // overhead, so it must not pay a heap alloc + copy per entry.
        XrrReader sub(rd.p, len);
        rd.p += len;
        switch (static_cast<XrrMsgType>(inner))
        {
        case XrrMsgType::MONSTER_CONTROL_EDGE:    xrr_handle_monster_control_edge(sub); break;
        case XrrMsgType::STALKER_PLANNER_EDGE:    xrr_handle_stalker_planner_edge(sub); break;
        case XrrMsgType::ALIFE_NPC_WEAPON_CHANGE: xrr_dispatch_alife_msg(L, XrrMsgType::ALIFE_NPC_WEAPON_CHANGE, sub); break;
        default:
            Msg("![xrRazom][RPC] NPC_EDGE_BATCH: unknown inner type 0x%02X — skipped", inner);
            break;
        }
    }
}

bool xrr_peek_load_level_kind(const xr_vector<u8>& raw, u8& out_kind)
{
    if (raw.empty()) return false;
    XrrReader rd(raw.data() + 1, raw.size() - 1);
    rd.r_str();                                   // level
    rd.r_u32(); rd.r_u32();                       // lvid, gvid
    rd.r_f32(); rd.r_f32(); rd.r_f32();           // x, y, z
    rd.r_str();                                   // faction
    const u8 kind = rd.r_u8();
    if (!rd.ok) return false;
    out_kind = kind;
    return true;
}

// The host's actor-scoped snapshot group plus the info deltas that interleave
// with it. PEER_PSTOR matches on every sub-action, SNAPSHOT_END included: it is
// what the first-update wait reads, so it has to sit in the replay stream at its
// true position.
static bool is_actor_state_msg(XrrMsgType type)
{
    switch (type)
    {
    case XrrMsgType::JOIN_INFO_PORTIONS:
    case XrrMsgType::INFO_PORTION_DISABLE:
    case XrrMsgType::JOIN_ACTOR_PSTOR:
    case XrrMsgType::PEER_PSTOR:
        return true;
    default:
        return false;
    }
}

static void dispatch_typed(lua_State* L, XrrMsgType type, XrrReader& rd, HSteamNetConnection sender, const xr_vector<u8>& raw)
{
    if (type == XrrMsgType::HELLO) return;

    // Peer: the actor snapshot rides behind LOAD_LEVEL, so it lands while the
    // world is still being built and db.actor does not exist — applying it here
    // drops every portion on a nil actor. Hold it in arrival order; the gate flip
    // inside the binder's first update replays it, ahead of every reader
    // (docs/plans/xrr_actor_state_before_first_update.md). Peer-only: the host
    // sees these types as peer-authored saves and peer-originated deltas, which
    // it must apply at once. Not logged per message — the replay reports the count.
    {
        auto* mgr = XrrNetManager::get();
        if (mgr && !mgr->is_host() && !mgr->is_game_loaded() && is_actor_state_msg(type))
        {
            xrr_world_entry().hold_actor_state(sender, raw);
            // The terminator releases the binder's first-update wait the moment
            // it is HELD, not when its handler runs: the replay happens inside
            // set_game_loaded(true), which on a peer is only ever reached from
            // that very first update. Waiting for the handler would deadlock the
            // flip that runs it. Holding it is the fact the wait needs — the
            // whole group is on this machine and will replay before any reader.
            if (type == XrrMsgType::PEER_PSTOR && raw.size() >= 2
                && raw[1] == XRR_PSTOR_SNAPSHOT_END)
            {
                xrr_world_entry().clear_actor_state_pending();
                Msg("[xrRazom] SNAPSHOT_END held — actor snapshot complete, first update released");
            }
            return;
        }
    }

    // Peer world build in flight: handle_load_level's branches assume a settled
    // state, so a LOAD_LEVEL landing mid-build half-applies the new target
    // (the stranded-peer / far-away-avatar class). Hold it and replay at
    // world-ready, where the in-game branches are reachable.
    if (type == XrrMsgType::LOAD_LEVEL)
    {
        auto* mgr = XrrNetManager::get();
        if (mgr && !mgr->is_host() && xrr_world_entry().boot_in_flight())
        {
            u8 kind = XRR_LOAD_TRANSITION;
            const bool have_kind = xrr_peek_load_level_kind(raw, kind);
            // The one message that must still run inline: the gear bundle a
            // running fresh rejoin is already waiting for, absorbed by its own
            // handler branch. The empty-queue clause keeps arrival order — once
            // anything is held, so is everything after it.
            const bool inline_ok = have_kind
                                && kind == XRR_LOAD_SAVE_LOAD
                                && xrr_world_entry().fresh_rejoin_in_flight()
                                && !xrr_world_entry().has_deferred_load_level();
            if (!inline_ok)
            {
                xrr_world_entry().defer_load_level(sender, raw);
                Msg("[xrRazom] deferring LOAD_LEVEL (boot in flight) kind=%u fresh_rejoin=%d",
                    have_kind ? (u32)kind : 0xFFu, (int)xrr_world_entry().fresh_rejoin_in_flight());
                return;
            }
        }
    }

    // Host: defer CLIENT_READY (and therefore sync_join_all + EmitJoinSyncTo,
    // which iterate Level().Objects) while the freshly loaded level is still
    // placing entities, so the join snapshot isn't built mid-placement — and
    // while the per-item m_data prime is pending, so the served blobs carry
    // their riders (a same-level QuickLoad raises the dispatch gate before the
    // first actor update primes the new table). Replayed from update().
    if (type == XrrMsgType::CLIENT_READY)
    {
        auto* mgr = XrrNetManager::get();
        const char* held = nullptr;
        if (mgr && mgr->host_broadcast_settling())   // already includes is_host
            held = "post-transition settle";
        else if (mgr && mgr->is_host() && !xrr_item_mdata_ready())
            held = "m_data prime pending";
        if (held)
        {
            xrr_host_transition().defer_client_ready(sender, raw);
            Msg("[xrRazom] HOST: CLIENT_READY deferred (%s)", held);
            return;
        }
    }

    // ITEM_INTENT: one envelope, op-routed. The op byte is consumed
    // HERE — every xrr_handle_* below parses only its own body.
    if (type == XrrMsgType::ITEM_INTENT)
    {
        const u8 op = rd.r_u8();
        if (!rd.good()) return;
        switch (op)
        {
        case XRR_INTENT_ADD:
        case XRR_INTENT_REMOVE:
        case XRR_INTENT_MUTATE:        xrr_handle_inv_item_op(op, rd, sender); return;
        case XRR_INTENT_TAKE_GROUND:   xrr_handle_player_item_pickup(L, rd, sender); return;
        case XRR_INTENT_DROP:          xrr_handle_player_item_drop(rd, sender); return;
        case XRR_INTENT_TAKE:
        case XRR_INTENT_PUT:
        case XRR_INTENT_DETACH_ADDON:
        case XRR_INTENT_UNLOAD:
        case XRR_INTENT_DISASSEMBLE:   xrr_handle_container_intent(L, op, rd, sender); return;
        case XRR_INTENT_BUY:
        case XRR_INTENT_SELL:          xrr_handle_trader_intent(op, rd, sender); return;
        case XRR_INTENT_GIVE:          handle_peer_give_item(L, rd); return;
        default:
            Msg("![xrRazom][RPC] ITEM_INTENT unknown op %u", op);
            return;
        }
    }

    if (xrr_dispatch_join_msg(L, type, rd, sender)) return;
    if (xrr_dispatch_alife_msg(L, type, rd)) return;
    if (xrr_dispatch_player_sync_msg(L, type, rd, sender, raw)) return;
    if (xrr_dispatch_world_msg(L, type, rd, sender, raw)) return;
    if (xrr_dispatch_pda_msg(L, type, rd, sender)) return;
    if (xrr_dispatch_npc_trade_msg(L, type, rd, sender)) return;

    switch (type)
    {
    case XrrMsgType::NPC_HIT_PEER:           xrr_handle_npc_hit_peer(L, rd); break;
    case XrrMsgType::MONSTER_ABILITY_EFFECT:  xrr_apply_monster_ability_effect(rd); break;
    case XrrMsgType::PEER_DESTROYABLE_HIT:   xrr_handle_peer_destroyable_hit(rd); break;
    case XrrMsgType::DESTROYABLE_DESTROY:    xrr_handle_destroyable_destroy(rd); break;
    case XrrMsgType::ID_LEASE_GRANT:         xrr_handle_id_lease_grant(rd); break;
    case XrrMsgType::ID_LEASE_REFILL:        xrr_handle_id_lease_refill(rd, sender); break;
    case XrrMsgType::STATIC_RELEASED:        xrr_handle_static_released(rd); break;
    case XrrMsgType::STATIC_LIVE_SET:        xrr_handle_static_live_set(rd); break;
    case XrrMsgType::EXPLOSIVE_EXPLODE:      xrr_handle_explosive_explode(rd); break;
    case XrrMsgType::PHYS_STATE_BULK:        xrr_handle_phys_state_bulk(rd); break;
    case XrrMsgType::PHYS_IMPULSE:           xrr_handle_phys_impulse(rd, sender); break;
    case XrrMsgType::CORPSE_POSE:            xrr_handle_corpse_pose(rd); break;
    case XrrMsgType::CORPSE_DRAG:            xrr_handle_corpse_drag(rd); break;
    case XrrMsgType::TELE_GRAB:              xrr_handle_tele_grab(rd); break;
    case XrrMsgType::TELE_RELEASE:           xrr_handle_tele_release(rd); break;
    case XrrMsgType::PEER_QUICKSAVE_REQUEST:      handle_peer_quicksave_request(L, rd); break;
    case XrrMsgType::PEER_LOAD_LAST_SAVE_REQUEST: handle_peer_load_last_save_request(); break;
    case XrrMsgType::HOST_GAME_SAVED:             handle_host_game_saved(rd); break;
    case XrrMsgType::RELATION_SYNC:               xrr_handle_relation_sync(rd); break;
    case XrrMsgType::COMMUNITY_RELATIONS:         xrr_handle_community_relations(rd); break;
    case XrrMsgType::NPC_COMMUNITY_CHANGE:        xrr_handle_npc_community_change(rd); break;
    case XrrMsgType::PEER_PROGRESS:               xrr_handle_peer_progress(rd, sender, L); break;
    case XrrMsgType::PEER_STATS:                  xrr_handle_peer_stats(rd, sender, L); break;
    case XrrMsgType::PEER_CONDITION:              xrr_handle_peer_condition(rd, sender, L); break;
    case XrrMsgType::PEER_VAR:                    xrr_handle_peer_var(rd, sender); break;
    case XrrMsgType::PEER_PSTOR:                  xrr_peer_pstor_handle(rd, sender, L); break;
    case XrrMsgType::PEER_DISGUISE:               xrr_handle_peer_disguise(rd, sender); break;
    case XrrMsgType::PEER_FACTION_CHANGE:         xrr_handle_peer_faction_change(rd, sender); break;
    case XrrMsgType::PLAYER_NAME_CHANGE:          xrr_handle_player_name_change(L, rd, sender); break;
    case XrrMsgType::HOST_FACTION_SET:            xrr_handle_host_faction_set(rd, L); break;
    case XrrMsgType::PEER_DISGUISE_INPUT:         xrr_handle_peer_disguise_input(rd, sender); break;
    case XrrMsgType::DISGUISE_EXPOSE:             xrr_handle_disguise_expose(rd, L); break;
    case XrrMsgType::DISGUISE_SUSPICION:          xrr_handle_disguise_suspicion(rd); break;
    case XrrMsgType::DISGUISE_MIRROR:             xrr_handle_disguise_mirror(rd); break;
    case XrrMsgType::DISGUISE_RESTORE:            xrr_handle_disguise_restore(rd, L); break;
    case XrrMsgType::SLEEP_REQUEST:               handle_peer_sleep_request(L, rd); break;
    case XrrMsgType::SLEEP_BEGIN:                 handle_sleep_begin(L, rd); break;
    case XrrMsgType::PEER_TELEPORT_REQUEST:       handle_peer_teleport_request(rd); break;
    case XrrMsgType::TELEPORT_ALL:                handle_teleport_all(rd); break;
    case XrrMsgType::MUTANT_LOOT:                 xrr_handle_mutant_loot(L, rd, sender); break;
    case XrrMsgType::ACHIEVEMENT_EARNED:          XrrAchievementSync::handle_earned(rd, L, sender); break;
    case XrrMsgType::ROUTE_OPENED:                XrrRouteSync::handle_opened(rd, L, sender); break;
    case XrrMsgType::ENCYCLOPEDIA_UNLOCKED:       XrrEncyclopediaSync::handle_unlocked(rd, L, sender); break;
    case XrrMsgType::MONSTER_CONTROL_EDGE:        xrr_handle_monster_control_edge(rd); break;
    case XrrMsgType::STALKER_PLANNER_EDGE:        xrr_handle_stalker_planner_edge(rd); break;
    case XrrMsgType::HELI_STATE:                  xrr_handle_heli_state(rd); break;
    case XrrMsgType::HELI_LIFECYCLE:              xrr_handle_heli_lifecycle(rd); break;
    case XrrMsgType::PEER_HELI_HIT:               xrr_handle_peer_heli_hit(rd); break;
    case XrrMsgType::HELI_SPAWN:                  xrr_handle_heli_spawn(rd); break;
    case XrrMsgType::HELI_REMOVE:                 xrr_handle_heli_remove(rd); break;
    case XrrMsgType::WOUNDED_STATE:               xrr_wounded_handle_msg(rd, sender, raw); break;
    case XrrMsgType::NPC_EDGE_BATCH:              xrr_handle_npc_edge_batch(L, rd); break;
    case XrrMsgType::PEER_PROGRESS_DELTA:         xrr_handle_peer_progress_delta(rd, L); break;
    case XrrMsgType::WORLD_MDATA:                 xrr_world_mdata_handle(rd, L); break;
    default:
        Msg("[xrRazom][RPC] Unhandled message type %s (0x%02X)",
            xrr_msg_type_name(static_cast<u8>(type)), static_cast<u8>(type));
        break;
    }
}

// ── Queue drain (main-thread only) ────────────────────────────────────────────

// Type-membership half of the join-flow test — no world state, so enqueue()
// may call it from the GNS poll thread to arm m_join_flow_pending. Built at
// compile time, not lazily, to avoid a thread-safe-init guard on that path.
// Why a slot is in or out of the set is documented with its row in xrr_msg_table.h.
struct XrrJoinFlowTable { bool v[256]; };

static constexpr XrrJoinFlowTable xrr_make_join_flow_table()
{
    XrrJoinFlowTable t = {};
#define XRR_MSG(name, jf, s) t.v[static_cast<u8>(XrrMsgType::name)] = (jf) != 0;
#include "xrr_msg_table.h"
#undef XRR_MSG
    return t;
}

static constexpr XrrJoinFlowTable k_join_flow = xrr_make_join_flow_table();

static bool is_join_flow_candidate(u8 type_byte)
{
    return k_join_flow.v[type_byte];
}

static bool is_join_flow_msg(u8 type_byte)
{
    if (!is_join_flow_candidate(type_byte)) return false;
    // STATIC_LIVE_SET additionally waits for the world: dispatch_pending_join
    // runs from the start of the load, and dispatch_one CONSUMES what it
    // dispatches, so draining it before the peer's world is built would no-op
    // the reconcile away entirely; it stays queued and retries instead.
    if (static_cast<XrrMsgType>(type_byte) == XrrMsgType::STATIC_LIVE_SET)
        return ai().get_alife() != nullptr;
    return true;
}

void XrrRpcDispatcher::dispatch_pending_join(lua_State* L)
{
    std::queue<XrrRawMessage> local;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        // Steady state: no join-flow candidate since the last drain — skip the
        // swap-and-resplice. A parked world-gated candidate (STATIC_LIVE_SET
        // before the peer's world exists) deliberately does NOT hold this latch
        // — that would force a full swap every frame — and waits on m_world_gated_pending.
        if (!m_join_flow_pending)
        {
            if (!m_world_gated_pending) return;
            if (ai().get_alife() == nullptr) return;
            m_world_gated_pending = false;
        }
        else
            m_join_flow_pending = false;
        std::swap(m_queue, local);
    }
    std::queue<XrrRawMessage> keep;
    bool keep_has_candidate = false;   // world-gated candidate (STATIC_LIVE_SET) must retry
    while (!local.empty())
    {
        auto& msg = local.front();
        if (!msg.data.empty() && is_join_flow_msg(msg.data[0]))
            dispatch_one(L, msg.sender, msg.data, msg.recv_ms);
        else
        {
            if (!msg.data.empty() && is_join_flow_candidate(msg.data[0]))
                keep_has_candidate = true;
            keep.push(std::move(msg));
        }
        local.pop();
    }
    if (!keep.empty())
    {
        // Put them back IN FRONT of whatever arrived while we were dispatching.
        // m_queue was swapped empty above and the GNS poll thread keeps filling
        // it throughout, so a plain re-push would demote every non-join message
        // behind a whole burst it actually preceded.
        std::lock_guard<std::mutex> lk(m_mutex);
        while (!m_queue.empty())
        {
            keep.push(std::move(m_queue.front()));
            m_queue.pop();
        }
        std::swap(m_queue, keep);
        // Only a world-gated candidate can survive the dispatch loop (every
        // other candidate type passes is_join_flow_msg unconditionally), so it
        // re-arms the cheap world-watch flag, never the full-swap latch —
        // enqueue() still arms that one for genuinely new arrivals.
        if (keep_has_candidate)
            m_world_gated_pending = true;
    }
}

// Budget: max ms spent in dispatch_pending per frame. Prevents the feedback
// loop where slow processing → lower FPS → more messages pile up → even slower.
static const u32 DISPATCH_BUDGET_MS = 4;

void XrrRpcDispatcher::dispatch_pending(lua_State* L)
{
    // `msgs` holds THIS frame's arrivals only. The deferred backlog is not
    // re-merged and re-scanned every frame — PLAYER_STATE and JOIN_PRE_COMPLETE
    // never defer, so it only ever carries pass-3b traffic — because re-merging
    // made a flood's per-frame bookkeeping grow with the backlog the budget couldn't drain.
    xr_vector<XrrRawMessage> msgs;
    {
        std::queue<XrrRawMessage> local;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            std::swap(m_queue, local);
        }
        msgs.reserve(local.size());
        while (!local.empty())
        {
            msgs.push_back(std::move(local.front()));
            local.pop();
        }
    }
    const size_t backlog_at_start = m_deferred.size();

    if (msgs.empty() && m_deferred.empty())
    {
        // Note a zero inbound frame so a later unrelated stutter isn't mis-attributed
        // to a stale flood record.
        if (g_xrr_perf_probe) xrr_probe_note_inbound(0, "", 0);
        return;
    }

    if (g_xrr_rpc_stats)
    {
        // Backlog is re-counted each frame it survives — same shape as the old
        // merged-vector count, so the 5 s stat lines stay comparable.
        for (const auto& m : m_deferred)
            if (!m.data.empty())
            {
                s_rpc_stats.by_type[m.data[0]].count++;
                s_rpc_stats.by_type[m.data[0]].bytes += (u32)m.data.size();
            }
        for (const auto& m : msgs)
            if (!m.data.empty())
            {
                s_rpc_stats.by_type[m.data[0]].count++;
                s_rpc_stats.by_type[m.data[0]].bytes += (u32)m.data.size();
            }
    }

    // Perf-probe inbound tap: tally this frame's inbound BEFORE dispatch
    // clears msgs[].data. The formatted top-2 types + total are handed to the probe
    // at the END of dispatch (below) together with the final deferred count, so a
    // [xrr-stutter] line can name the flood (e.g. the join ITEM_INTENT burst).
    char      probe_inb_desc[96] = {0};
    const u32 probe_inb_total    = (u32)(backlog_at_start + msgs.size());
    if (g_xrr_perf_probe)
    {
        static u32 tally[256];   // main-thread only; re-zeroed each use
        memset(tally, 0, sizeof(tally));
        for (const auto& m : m_deferred)
            if (!m.data.empty()) ++tally[m.data[0]];
        for (const auto& m : msgs)
            if (!m.data.empty()) ++tally[m.data[0]];
        int a = -1, b = -1;      // indices of the two busiest types
        for (int t = 0; t < 256; ++t)
        {
            if (!tally[t]) continue;
            if (a < 0 || tally[t] > tally[a]) { b = a; a = t; }
            else if (b < 0 || tally[t] > tally[b]) { b = t; }
        }
        int pos = 0;
        if (a >= 0) pos += xr_sprintf(probe_inb_desc + pos, sizeof(probe_inb_desc) - pos,
                                      "%s:%u", xrr_msg_type_name((u8)a), tally[a]);
        if (b >= 0)        xr_sprintf(probe_inb_desc + pos, sizeof(probe_inb_desc) - pos,
                                      " %s:%u", xrr_msg_type_name((u8)b), tally[b]);
    }

    static const u8 PS_TYPE = static_cast<u8>(XrrMsgType::PLAYER_STATE);
    static const u8 AI_BULK = static_cast<u8>(XrrMsgType::ALIFE_NPC_STATE_BULK);

    // Pass 1: coalesce PLAYER_STATE — keep only last per sender.
    // Function-static (main-thread only): clear() keeps the bucket array, so
    // steady-state frames stop paying a map construction.
    static std::unordered_map<HSteamNetConnection, size_t> last_ps;
    last_ps.clear();
    for (size_t i = 0; i < msgs.size(); ++i)
        if (!msgs[i].data.empty() && msgs[i].data[0] == PS_TYPE)
            last_ps[msgs[i].sender] = i;

    // Pass 2: thin AI_BULK — keep the last XRR_AI_BULK_KEEP per sender, drop
    // older. Not keep-only-last: the host's 16 ms tick beats against a 16.7 ms
    // peer frame, so two broadcast ticks periodically land in one frame and
    // dropping one punches a hole in the NPC sample timeline.
    static const u32 XRR_AI_BULK_KEEP = 4;
    {
        static std::unordered_map<HSteamNetConnection, u32> ai_total, ai_seen;  // main-thread only
        ai_total.clear();
        ai_seen.clear();
        // Backlog bulks count toward the same per-sender window as arrivals —
        // they're the oldest, so they're the first the cap drops (identical to
        // the old merged-vector pass).
        for (const auto& m : m_deferred)
            if (!m.data.empty() && m.data[0] == AI_BULK)
                ++ai_total[m.sender];
        for (const auto& m : msgs)
            if (!m.data.empty() && m.data[0] == AI_BULK)
                ++ai_total[m.sender];
        if (!ai_total.empty())
        {
            auto thin_one = [](XrrRawMessage& m,
                               std::unordered_map<HSteamNetConnection, u32>& total,
                               std::unordered_map<HSteamNetConnection, u32>& seen) {
                if (m.data.empty() || m.data[0] != AI_BULK) return;
                const u32 idx = seen[m.sender]++;
                if (total[m.sender] - idx > XRR_AI_BULK_KEEP)
                {
                    if (g_xrr_rpc_stats) s_rpc_stats.by_type[AI_BULK].coalesced++;
                    m.data.clear();
                }
            };
            for (auto& m : m_deferred) thin_one(m, ai_total, ai_seen);
            for (auto& m : msgs)       thin_one(m, ai_total, ai_seen);
        }
    }

    if (g_xrr_rpc_stats)
        for (size_t i = 0; i < msgs.size(); ++i)
        {
            if (msgs[i].data.empty()) continue;
            if (msgs[i].data[0] == PS_TYPE)
            {
                auto it = last_ps.find(msgs[i].sender);
                if (it != last_ps.end() && it->second != i)
                    s_rpc_stats.by_type[PS_TYPE].coalesced++;
            }
        }

    // Pass 3: dispatch — PLAYER_STATE first (always), then everything else
    // within a time budget.

    // 3a. PLAYER_STATE — always processed, never deferred.
    for (size_t i = 0; i < msgs.size(); ++i)
    {
        auto& msg = msgs[i];
        if (msg.data.empty()) continue;
        if (msg.data[0] != PS_TYPE) continue;
        auto it = last_ps.find(msg.sender);
        if (it != last_ps.end() && it->second != i) continue;
        dispatch_one(L, msg.sender, msg.data, msg.recv_ms);
        msg.data.clear();
    }

    // 3a½. Critical join sentinel — budget-exempt so a continuous PLAYER_STATE
    // stream can't starve it. JOIN_BULK_COMPLETE is deliberately NOT exempt: it
    // must run in wire order (pass 3b) after the ALIFE_ONLINE_BULK /
    // ALIFE_ENTITY_ONLINE ahead of it, or world_sync_ready() drops the load-screen hold early.
    static constexpr u8 JPC_TYPE = static_cast<u8>(XrrMsgType::JOIN_PRE_COMPLETE);
    for (size_t i = 0; i < msgs.size(); ++i)
    {
        auto& msg = msgs[i];
        if (msg.data.empty()) continue;
        if (msg.data[0] != JPC_TYPE) continue;
        dispatch_one(L, msg.sender, msg.data, msg.recv_ms);
        msg.data.clear();
    }

    // 3b. Everything else — time-budgeted.
    // NOTE: Device.dwTimeGlobal is updated once per frame — useless for
    // intra-frame budgeting.  GetTickCount() gives real wall-clock ms.
    bool did_defer = false;
    const DWORD t0 = GetTickCount();

    // Backlog first (FIFO) — it precedes this frame's arrivals on the wire.
    // Emptied in place; only compacted when the budget dies mid-backlog.
    size_t def_done = 0;
    xr_vector<u8> payload;   // buffers rotate through here — no free per message
    for (; def_done < m_deferred.size(); ++def_done)
    {
        if (m_deferred[def_done].data.empty()) continue;
        if (GetTickCount() - t0 >= DISPATCH_BUDGET_MS) { did_defer = true; break; }
        // Taken out of the container before dispatching, and size() re-read every
        // iteration: a handler may reach flush() or purge_type().
        const HSteamNetConnection sender = m_deferred[def_done].sender;
        const u32 recv_ms = m_deferred[def_done].recv_ms;
        payload.clear();
        payload.swap(m_deferred[def_done].data);
        dispatch_one(L, sender, payload, recv_ms);
    }

    if (!did_defer)
    {
        m_deferred.clear();
        for (size_t i = 0; i < msgs.size(); ++i)
        {
            auto& msg = msgs[i];
            if (msg.data.empty()) continue;

            if (GetTickCount() - t0 >= DISPATCH_BUDGET_MS)
            {
                for (size_t j = i; j < msgs.size(); ++j)
                {
                    if (!msgs[j].data.empty())
                    {
                        if (g_xrr_rpc_stats) s_rpc_stats.by_type[msgs[j].data[0]].deferred++;
                        ++xrr_stats().dispatch_deferred;
                        m_deferred.push_back(std::move(msgs[j]));
                    }
                }
                did_defer = true;
                break;
            }

            dispatch_one(L, msg.sender, msg.data, msg.recv_ms);
        }
    }
    else
    {
        // Budget died inside the backlog: compact the survivors (dropping the
        // dispatched prefix and thinned husks) and append the arrivals behind
        // them — the one splice this path pays.
        xr_vector<XrrRawMessage> keep;
        keep.reserve((m_deferred.size() - def_done) + msgs.size());
        for (size_t j = def_done; j < m_deferred.size(); ++j)
            if (!m_deferred[j].data.empty())
            {
                if (g_xrr_rpc_stats) s_rpc_stats.by_type[m_deferred[j].data[0]].deferred++;
                ++xrr_stats().dispatch_deferred;
                keep.push_back(std::move(m_deferred[j]));
            }
        for (auto& m : msgs)
            if (!m.data.empty())
            {
                if (g_xrr_rpc_stats) s_rpc_stats.by_type[m.data[0]].deferred++;
                ++xrr_stats().dispatch_deferred;
                keep.push_back(std::move(m));
            }
        m_deferred.swap(keep);
    }
    xrr_stats().dispatch_msgs += static_cast<u32>(backlog_at_start + msgs.size());

    if (g_xrr_rpc_stats)
    {
        s_rpc_stats.total_frames++;
        if (did_defer) s_rpc_stats.frames_with_deferrals++;
        if (s_rpc_stats.last_log_time == 0)
            s_rpc_stats.last_log_time = GetTickCount();
        if (GetTickCount() - s_rpc_stats.last_log_time >= 5000)
            s_rpc_stats.log_and_reset();
    }

    // Perf-probe inbound tap: hand the pre-tallied top-types + total and
    // the backlog size to the probe. Since the backlog persists across frames now,
    // this is the TOTAL outstanding backlog, not just messages first-deferred this
    // frame — the more useful number for naming a flood.
    if (g_xrr_perf_probe)
        xrr_probe_note_inbound(probe_inb_total, probe_inb_desc, (u32)m_deferred.size());
}

void XrrRpcDispatcher::dispatch_one(lua_State* L, HSteamNetConnection sender,
                                    const xr_vector<u8>& raw, u32 recv_ms)
{
    if (raw.empty()) return;
    s_cur_recv_ms = recv_ms;
    const u8 type_byte = raw[0];
    XrrReader rd(raw.data() + 1, raw.size() - 1);
    dispatch_typed(L, static_cast<XrrMsgType>(type_byte), rd, sender, raw);
    if (!rd.good())
        Msg("[xrRazom][RPC] Malformed message type=0x%02X (truncated payload)", type_byte);
}
