#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_perf_stats.h"
#include "../core/xrr_engine_bridge.h"
#include "xrr_perf_probe.h"
#include "xrr_host_transition.h"
#include "xrr_world_entry.h"
#include "../sync/xrr_teleport_sync.h"
#include "../sync/xrr_alife_teleport.h"
#include "../sync/xrr_destroyable_sync.h"
#include "../core/xrr_id_space.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_corpse_sync.h"
#include "../sync/xrr_npc_use.h"
#include "../sync/xrr_heli_sync.h"
#include "../sync/xrr_mounted_gun_sync.h"
#include "../sync/xrr_vehicle_sync.h"
#include "../sync/xrr_telekinesis_sync.h"
#include "../sync/xrr_relation_sync.h"
#include "../sync/xrr_disguise_sync.h"
#include "../sync/xrr_peer_report.h"
#include "../sync/xrr_peer_pstor.h"
#include "../sync/xrr_world_mdata.h"
#include "../sync/xrr_send_to_peer.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_world_seed.h"
#include "../sync/xrr_achievement_sync.h"
#include "../sync/xrr_route_sync.h"
#include "../sync/xrr_encyclopedia_sync.h"
#include "../sync/xrr_rename_sync.h"
#include "../sync/xrr_mutant_loot_sync.h"
#include "../sync/xrr_wounded.h"
#include "../player/xrr_player_roster.h"
#include "xrr_rpc_npc_trade.h"
#include "xrr_rpc_player_sync.h"
#include "xrr_rpc_join.h"
#include "xrr_rpc_pda.h"
#include "xrr_rpc_world.h"
#include "xrr_net_manager.h"
#include "ai_space.h"
#include "game_graph.h"
#include "alife_simulator.h"
#include "Level.h"
#include "Actor.h"
#include "UIGameCustom.h"
#include "string_table.h"
#include "../../../xrEngine/xr_ioconsole.h"
#include "xrr_transport.h"
#include "xrr_dispatch_ctx.h"
#include <unordered_map>

void xrr_handle_npc_weapon_change (XrrDown& down);
bool xrr_dispatch_alife_up        (XrrMsgType type, XrrUp& up);
bool xrr_dispatch_alife_down      (XrrMsgType type, XrrDown& down);
void xrr_handle_inv_item_op       (u8 op, XrrUp& up);
void xrr_handle_player_item_pickup(XrrUp& up);
void xrr_handle_player_item_drop  (XrrUp& up);
void xrr_handle_npc_hit_peer      (XrrDown& down);
void xrr_handle_peer_npc_hit_echo (XrrReader& rd);
void xrr_apply_monster_ability_effect(XrrDown& down);
void xrr_handle_monster_control_edge(XrrDown& down);
void xrr_handle_stalker_planner_edge(XrrDown& down);

// Console cvar: per-type inbound + outbound volume, dumped every 5 s.
int g_xrr_rpc_stats = 0;

// Slot-table self-checks

#define XRR_MSG(name, jf, dir, short_name) short_name,
static constexpr const char* k_all_shorts[] = {
#include "xrr_msg_table.h"
};
#undef XRR_MSG

static constexpr size_t k_msg_row_count = sizeof(k_all_shorts) / sizeof(k_all_shorts[0]);

static constexpr bool xrr_msg_str_eq(const char* first, const char* second)
{
    while (*first && *first == *second) { ++first; ++second; }
    return *first == *second;
}

static constexpr bool xrr_msg_shorts_unique()
{
    for (size_t i = 0; i < k_msg_row_count; ++i)
        for (size_t other = i + 1; other < k_msg_row_count; ++other)
            if (xrr_msg_str_eq(k_all_shorts[i], k_all_shorts[other])) return false;
    return true;
}

// A floor, not an equality: an include guard or undefined macro empties the later
// expansions, yet adding a row must stay a one-row change.
static_assert(k_msg_row_count >= 100,  "xrr_msg_table.h: an expansion came out empty or partial");
static_assert(xrr_msg_shorts_unique(), "xrr_msg_table.h: two rows claim the same RPC-stats name");

static_assert(static_cast<u8>(XrrMsgType::HELLO) == 0,
              "HELLO is matched by raw byte before the fingerprint check can run - row 0 is its wire value, forever");

static constexpr u32 xrr_msg_fnv1a(const char* text, u32 hash)
{
    while (*text) { hash = (hash ^ static_cast<u32>(static_cast<unsigned char>(*text++))) * 16777619u; }
    return hash;
}

// jf too: builds differing only in it would drain a message on opposite sides of
// the peer's first-update gate. dir too: the dispatcher judges arrivals by it.
static constexpr u32 xrr_msg_table_hash()
{
    u32 hash = 2166136261u;
#define XRR_MSG(name, jf, dir, short_name) hash = xrr_msg_fnv1a((jf) ? #name "+" : #name, hash); hash = xrr_msg_fnv1a(#dir, hash);
#include "xrr_msg_table.h"
#undef XRR_MSG
    return hash;
}

static constexpr u32 k_msg_table_hash = xrr_msg_table_hash();

u32 xrr_msg_table_fingerprint() { return k_msg_table_hash; }

static const char* xrr_msg_type_name(u8 type_byte)
{
    switch (static_cast<XrrMsgType>(type_byte))
    {
#define XRR_MSG(name, jf, dir, short_name) case XrrMsgType::name: return short_name;
#include "xrr_msg_table.h"
#undef XRR_MSG
    default: return "UNKNOWN";
    }
}

// A byte past the last row reads as ANY, so it is never judged against a direction.
struct XrrDirTable { XrrDir by_type[256]; };

static constexpr XrrDirTable xrr_make_dir_table()
{
    XrrDirTable table = {};
    for (XrrDir& entry : table.by_type) entry = XrrDir::ANY;
#define XRR_MSG(name, jf, dir, short_name) table.by_type[static_cast<u8>(XrrMsgType::name)] = XrrDir::dir;
#include "xrr_msg_table.h"
#undef XRR_MSG
    return table;
}

static constexpr XrrDirTable k_msg_dir = xrr_make_dir_table();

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

        for (int type_index = 0; type_index < 256; ++type_index)
        {
            const Entry& entry = by_type[type_index];
            if (entry.count == 0) continue;
            int wrote = xr_sprintf(buf + pos, sizeof(buf) - pos,
                                   "%s:%u(%uB", xrr_msg_type_name((u8)type_index), entry.count, entry.bytes);
            pos += wrote;
            if (entry.coalesced > 0)
            {
                wrote = xr_sprintf(buf + pos, sizeof(buf) - pos, ",-%u", entry.coalesced);
                pos += wrote;
            }
            if (entry.deferred > 0)
            {
                wrote = xr_sprintf(buf + pos, sizeof(buf) - pos, ",d%u", entry.deferred);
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
        u8 type_byte = static_cast<u8>(type);
        by_type[type_byte].count += peer_count;
        by_type[type_byte].bytes += (1 + payload_bytes) * peer_count;
    }

    void maybe_log()
    {
        if (last_log_time == 0) last_log_time = GetTickCount();
        if (GetTickCount() - last_log_time < 5000) return;

        string4096 buf;
        int pos = 0;
        pos += xr_sprintf(buf + pos, sizeof(buf) - pos, "[xrRazom][RPC-out] ");

        bool any = false;
        for (int type_index = 0; type_index < 256; ++type_index)
        {
            const Entry& entry = by_type[type_index];
            if (entry.count == 0) continue;
            any = true;
            int wrote = xr_sprintf(buf + pos, sizeof(buf) - pos,
                                   "%s:%u(%uB) ", xrr_msg_type_name((u8)type_index), entry.count, entry.bytes);
            pos += wrote;
            if (pos >= (int)sizeof(buf) - 64) break;
        }
        if (any)
            Msg("%s", buf);
        reset();
    }
};

static XrrRpcOutStats s_rpc_out_stats = {};

static xr_vector<u8> make_packet(XrrMsgType type, const xr_vector<u8>& payload)
{
    xr_vector<u8> buf;
    buf.reserve(1 + payload.size());
    buf.push_back(static_cast<u8>(type));
    buf.insert(buf.end(), payload.begin(), payload.end());
    return buf;
}

// Inbound queue

static bool is_join_flow_candidate(u8 type_byte);

// The message dispatch_one is currently running; main-thread only.
static u32 s_cur_recv_ms = 0;
static u32 s_cur_seq     = 0;

// Queued messages up to the first are dropped at their next drain, and non-world
// ones up to the second. Never reset: sequences are monotonic, so a stale
// watermark only matches messages already gone.
static u32 s_drop_all_seq      = 0;
static u32 s_drop_nonworld_seq = 0;

u32 xrr_msg_queue_wait_ms()
{
    if (!s_cur_recv_ms) return 0;
    return GetTickCount() - s_cur_recv_ms;   // u32 arithmetic rides the 49-day wrap
}

void xrr_msg_queue_drop_preceding(bool keep_world)
{
    (keep_world ? s_drop_nonworld_seq : s_drop_all_seq) = s_cur_seq;
}

// The families a world-subscribed peer receives: they describe the persisted
// world, which a ChangeLevel reload keeps.
static bool is_world_family(u8 type_byte)
{
    switch (static_cast<XrrMsgType>(type_byte))
    {
    case XrrMsgType::ITEM_SPAWN:
    case XrrMsgType::ITEM_MOVE:
    case XrrMsgType::ITEM_REMOVE:
    case XrrMsgType::ITEM_STATE:
    case XrrMsgType::STATIC_RELEASED:
    case XrrMsgType::WORLD_OBJECT_SPAWN:
    case XrrMsgType::WORLD_OBJECT_REMOVE:
    case XrrMsgType::CONTAINER_READY:
    case XrrMsgType::DESTROYABLE_DESTROY:
    case XrrMsgType::EXPLOSIVE_EXPLODE:
    case XrrMsgType::LOGIC_SECTION:
    case XrrMsgType::WORLD_FIXTURE:
    case XrrMsgType::VEHICLE_DAMAGE:
    case XrrMsgType::ANOMALY_ZONES_SYNC:
        return true;
    default:
        return false;
    }
}

static bool is_dropped_by_watermark(const XrrRawMessage& msg)
{
    if (msg.seq == 0) return false;
    if (msg.seq <= s_drop_all_seq) return true;
    return msg.seq <= s_drop_nonworld_seq && !(!msg.data.empty() && is_world_family(msg.data[0]));
}

void XrrRpcDispatcher::enqueue(HSteamNetConnection sender, const void* data, u32 size, u32 recv_ms)
{
    XrrRawMessage msg;
    msg.sender = sender;
    msg.recv_ms = recv_ms;
    msg.data.assign(static_cast<const u8*>(data),
                    static_cast<const u8*>(data) + size);
    std::lock_guard<std::mutex> lk(m_mutex);
    msg.seq = ++m_next_seq;
    if (size > 0 && is_join_flow_candidate(static_cast<const u8*>(data)[0]))
        m_join_flow_pending = true;
    m_queue.push_back(std::move(msg));
}

bool XrrRpcDispatcher::peek_boot_message(XrrMsgType& type, xr_vector<u8>& payload) const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    // m_deferred is the older backlog, so it is walked first.
    auto match = [&](const XrrRawMessage& msg) -> bool
    {
        if (msg.data.empty() || is_dropped_by_watermark(msg)) return false;
        const XrrMsgType msg_type = static_cast<XrrMsgType>(msg.data[0]);
        if (msg_type != XrrMsgType::WORLD_CREATE && msg_type != XrrMsgType::LOAD_LEVEL
            && msg_type != XrrMsgType::SESSION_RESET)
            return false;
        type = msg_type;
        payload.assign(msg.data.begin() + 1, msg.data.end());
        return true;
    };
    for (const auto& msg : m_deferred)
        if (match(msg)) return true;
    for (const auto& msg : m_queue)
        if (match(msg)) return true;
    return false;
}

void XrrRpcDispatcher::take_boot_cut(xr_vector<XrrRawMessage>& out)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    bool boundary = false;
    auto take = [&](auto& from)
    {
        for (auto it = from.begin(); it != from.end(); )
        {
            if (it->data.empty() || is_dropped_by_watermark(*it)) { ++it; continue; }
            const XrrMsgType msg_type = static_cast<XrrMsgType>(it->data[0]);
            if (msg_type == XrrMsgType::WORLD_CREATE || msg_type == XrrMsgType::LOAD_LEVEL
                || msg_type == XrrMsgType::SESSION_RESET)
            {
                boundary = true;
                return;
            }
            if (msg_type != XrrMsgType::WORLD_ROWS) { ++it; continue; }
            out.push_back(std::move(*it));
            it = from.erase(it);
        }
    };
    take(m_deferred);
    if (!boundary) take(m_queue);
}

void XrrRpcDispatcher::flush()
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_queue.clear();
    // Budget-deferred messages are session state too.
    m_deferred.clear();
    m_join_flow_pending = false;
}

void XrrRpcDispatcher::requeue_superseded_boot(xr_vector<XrrRawMessage>& front)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    for (auto it = front.rbegin(); it != front.rend(); ++it)
        m_queue.push_front(std::move(*it));
    front.clear();

    // What preceded the newer LOAD_LEVEL belongs to the abandoned world.
    for (const XrrRawMessage& msg : m_queue)
    {
        if (msg.data.empty() || static_cast<XrrMsgType>(msg.data[0]) != XrrMsgType::LOAD_LEVEL
            || is_dropped_by_watermark(msg))
            continue;
        if (msg.seq > 1)
            s_drop_all_seq = std::max(s_drop_all_seq, msg.seq - 1);
        break;
    }
    m_join_flow_pending = true;
}

void XrrRpcDispatcher::purge_type(XrrMsgType type)
{
    const u8 want = static_cast<u8>(type);   // data[0] is the prepended type byte
    std::lock_guard<std::mutex> lk(m_mutex);

    u32 dropped = 0;
    std::deque<XrrRawMessage> kept;
    while (!m_queue.empty())
    {
        XrrRawMessage& msg = m_queue.front();
        if (!msg.data.empty() && msg.data[0] == want) ++dropped;
        else kept.push_back(std::move(msg));
        m_queue.pop_front();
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

// Outbound

// `payload_bytes` excludes the framed packet's type byte.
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
                                       const xr_vector<u8>& payload, bool no_nagle)
{
    if (conn == k_HSteamNetConnection_Invalid) return;
    if (g_xrr_rpc_stats) s_rpc_out_stats.record(type, (u32)payload.size(), 1);
    auto pkt = make_packet(type, payload);
    SteamNetworkingSockets()->SendMessageToConnection(
        conn, pkt.data(), static_cast<u32>(pkt.size()),
        no_nagle ? k_nSteamNetworkingSend_UnreliableNoNagle : k_nSteamNetworkingSend_Unreliable,
        nullptr);
    if (g_xrr_rpc_stats) s_rpc_out_stats.maybe_log();
}

bool XrrRpcDispatcher::broadcast_reliable(const xr_vector<HSteamNetConnection>& peers,
                                          XrrMsgType type,
                                          const xr_vector<u8>& payload)
{
    if (peers.empty()) return true;
    // SendMessageToConnection copies synchronously, so one packet serves the fan-out.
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

// Peer-delegated save/load

static bool check_peer_save_load_allowed(XrrHost& host, const char* tag)
{
    if (!xrr_setting(XRR_SET_ALLOW_PEER_SAVE_LOAD)) {
        Msg("[xrRazom] %s denied by the host's settings", tag);
        return false;
    }

    if (!host.net.check_peer_save_load_cooldown()) {
        Msg("[xrRazom] %s throttled (cooldown)", tag);
        return false;
    }

    return true;
}

static void handle_peer_quicksave_request(XrrUp& up)
{
    if (!check_peer_save_load_allowed(up.host, "PEER_QUICKSAVE_REQUEST")) return;
    const u64 requester = up.sender;

    lua_State* L = up.L;
    lua_getglobal(L, "OnPeerQuicksaveRequest");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        Msg("![xrRazom] PEER_QUICKSAVE_REQUEST: OnPeerQuicksaveRequest missing");
        return;
    }
    // Lets the host's on_before_save_input chain answer a refusal to that peer alone.
    xrr_lua_push_u64_str(L, requester);
    if (!xrr_lua_pcall(L, 1, 1, "OnPeerQuicksaveRequest")) return;
    const bool saved = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (saved) up.host.net.stamp_peer_save_load_cooldown();
}

static void handle_peer_load_last_save_request(XrrUp& up)
{
    if (!check_peer_save_load_allowed(up.host, "PEER_LOAD_LAST_SAVE_REQUEST")) return;
    up.host.net.stamp_peer_save_load_cooldown();
    Msg("[xrRazom] PEER_LOAD_LAST_SAVE_REQUEST accepted — executing load_last_save");
    // A menu opened mid-load (a dead host pressing Space) has its scripted page freed by
    // the Lua-VM reset under a live input-stack pointer. Close any open one now, while valid.
    xrr_arm_host_menu_block();
    Console->Execute("main_menu off");
    Console->Execute("load_last_save");
}

static void handle_peer_sleep_request(XrrUp& up)
{
    const u8 hours = up.rd.r_u8();
    lua_pushinteger(up.L, hours);
    if (!xrr_lua_call_safe(up.L, "OnPeerSleepRequest", 1))
        Msg("![xrRazom] SLEEP_REQUEST: Lua call failed (function missing or error)");
}

static void handle_sleep_begin(XrrDown& down)
{
    const u8 hours = down.rd.r_u8();
    lua_pushinteger(down.L, hours);
    if (!xrr_lua_call_safe(down.L, "OnSleepBegin", 1))
        Msg("![xrRazom] SLEEP_BEGIN: Lua call failed (function missing or error)");
}

// Teleport

static void handle_teleport_all(XrrDown& down)
{
    XrrTeleportWire tp;
    if (tp.read(down.rd))
        xrr_teleport_apply_filtered(tp);
}

static void handle_host_game_saved(XrrDown& down)
{
    XrrStrView name = down.rd.r_str();
    xr_string s_name(name.ptr, name.len);

    if (CurrentGameUI())
    {
        StaticDrawableWrapper* saved_static = CurrentGameUI()->AddCustomStatic("game_saved", true);
        if (saved_static && saved_static->wnd())
        {
            xr_string text = CStringTable().translate("st_game_saved").c_str();
            text += ": ";
            text += s_name;
            saved_static->wnd()->TextItemControl()->SetText(text.c_str());
        }
    }
    Msg("[xrRazom] HOST_GAME_SAVED: %s", s_name.c_str());
}

// ITEM_INTENT GIVE (peer-to-peer gift)
static void notify_gift_received(lua_State* L, const xr_string& sender_nick)
{
    if (!L) return;
    lua_pushlstring(L, sender_nick.c_str(), sender_nick.size());
    if (!xrr_lua_call_safe(L, "OnPeerGiftReceived", 1))
        Msg("![xrRazom][send-to] OnPeerGiftReceived Lua call failed (handler missing?)");
}

struct GiftMsg
{
    u64             sender_netid = 0;
    u64             target_netid = 0;
    xr_string       sender_nick;
    XrrItemSnapshot snap;

    bool read(XrrReader& rd)
    {
        sender_netid = rd.r_u64();
        target_netid = rd.r_u64();
        const XrrStrView nick_sv = rd.r_str();
        sender_nick.assign(nick_sv.ptr, nick_sv.len);
        return snap.read(rd);
    }
};

static void host_give_item(XrrUp& up)
{
    GiftMsg gift;
    if (!gift.read(up.rd)) return;
    const u64 sender_netid = gift.sender_netid;
    const u64 target_netid = gift.target_netid;
    const xr_string& sender_nick = gift.sender_nick;
    XrrItemSnapshot& snap = gift.snap;
    XrrNetManager& net = up.host.net;

    // The real entity moves so its id survives. A peer giver touches nothing
    // locally, so its avatar still holds the item here.
    const u16 giver_avatar = sender_netid ? net.dummies().avatar_id(sender_netid) : u16(-1);
    const bool host_is_recipient =
        (target_netid == 0 || target_netid == net.get_my_snetid());

    u16 dst = u16(-1);
    if (host_is_recipient)
    {
        CObject* actor = g_pGameLevel ? Level().CurrentEntity() : nullptr;
        if (actor && smart_cast<CActor*>(actor))
            dst = static_cast<u16>(actor->ID());
    }
    else
    {
        dst = net.dummies().avatar_id(target_netid);
    }

    bool moved = false;
    if (giver_avatar != u16(-1) && dst != u16(-1) && snap.item_id != u16(-1)
        && xrr_avatar_holds_item(giver_avatar, snap.item_id,
                                 snap.section.c_str()))
    {
        // Refresh on every transfer OUT of an avatar.
        moved = xrr_transfer_item(snap.item_id, dst, nullptr, &snap);
    }
    if (!moved)
    {
        // Refuse rather than relay: completing only on transfer success is
        // what stops duplication.
        Msg("![xrRazom][send-to] gift %s(%u) from %llu REFUSED: no avatar-held entity to "
            "transfer (giver avatar %u, dst %u) — the giver keeps it, nothing relayed",
            snap.section.c_str(), snap.item_id, sender_netid, giver_avatar, dst);
        return;
    }

    if (host_is_recipient)
    {
        Msg("[xrRazom][send-to] received target=host from=%llu sec=%s id=%u (transferred)",
            sender_netid, snap.section.c_str(), snap.item_id);
        notify_gift_received(up.L, sender_nick);
        return;
    }

    // The snapshot's shared id rides along, so the recipient adopts the id just transferred.
    XrrWriter writer;
    writer.w_u8(XRR_INTENT_GIVE);
    writer.w_u64(sender_netid);
    writer.w_u64(target_netid);
    writer.w_str(sender_nick.c_str());
    snap.write(writer);
    net.send_rpc_to(target_netid, XrrMsgType::ITEM_INTENT, writer.buf);
    Msg("[xrRazom][send-to] host relay from=%llu target=%llu sec=%s id=%u (transferred)",
        sender_netid, target_netid, snap.section.c_str(), snap.item_id);
}

// The host already validated and routed.
static void peer_receive_gift(XrrDown& down)
{
    GiftMsg gift;
    if (!gift.read(down.rd)) return;
    if (xrr_spawn_gift_into_actor(gift.snap))
    {
        Msg("[xrRazom][send-to] received from=%llu sec=%s",
            gift.sender_netid, gift.snap.section.c_str());
        notify_gift_received(down.L, gift.sender_nick);
    }
}

// Inbound typed dispatch (main-thread only)

// Only these three inner types: nested dispatch of an arbitrary type would bypass
// dispatch_typed's join-flow gating.
static void xrr_handle_npc_edge_batch(XrrDown& down)
{
    XrrReader& rd = down.rd;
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
        // The writer never frames an empty payload.
        if (len == 0)
        {
            Msg("![xrRazom][RPC] NPC_EDGE_BATCH: entry %u/%u type 0x%02X has zero length — skipped", i, count, inner);
            continue;
        }

        // A view over the parent buffer: no alloc + copy per entry.
        XrrReader sub(rd.cursor, len);
        rd.cursor += len;
        XrrDown entry{ down.peer, k_HSteamNetConnection_Invalid, sub, down.raw, down.L };
        switch (static_cast<XrrMsgType>(inner))
        {
        case XrrMsgType::MONSTER_CONTROL_EDGE:    xrr_handle_monster_control_edge(entry); break;
        case XrrMsgType::STALKER_PLANNER_EDGE:    xrr_handle_stalker_planner_edge(entry); break;
        case XrrMsgType::ALIFE_NPC_WEAPON_CHANGE: xrr_handle_npc_weapon_change(entry); break;
        default:
            Msg("![xrRazom][RPC] NPC_EDGE_BATCH: unknown inner type 0x%02X — skipped", inner);
            break;
        }
    }
}

// PEER_PSTOR matches every sub-action so SNAPSHOT_END keeps its true replay position.
// The task bulk rides along because vanilla give_task dereferences db.actor unchecked;
// JOIN_PRE_COMPLETE keeps its place behind it.
static bool is_actor_state_msg(XrrMsgType type)
{
    switch (type)
    {
    case XrrMsgType::JOIN_INFO_PORTIONS:
    case XrrMsgType::INFO_PORTION_DISABLE:
    case XrrMsgType::JOIN_ACTOR_PSTOR:
    case XrrMsgType::PEER_PSTOR:
    case XrrMsgType::JOIN_TASK_BULK:
    case XrrMsgType::JOIN_PRE_COMPLETE:
        return true;
    default:
        return false;
    }
}

// Before the settle deferral, so the peer's reports behind it are kept: a detached
// peer's CLIENT_READY for the loaded world ends the report discard. One for another
// level is stale; its redirect would be held behind the DETACH and replace it.
static bool host_client_ready_passes_discard(XrrHost& host, u64 netid, XrrReader rd)
{
    if (!g_pGameLevel) return true;
    XrrPlayerManager* players = host.net.get_player_manager();
    if (!players->discards_reports(netid)) return true;

    rd.r_u64();                                 // snetid
    rd.r_str();                                 // visual
    rd.r_str();                                 // faction
    rd.r_f32(); rd.r_f32(); rd.r_f32();
    rd.r_u32();                                 // lvid
    const u32 gvid = rd.r_u32();
    const CGameGraph::CVertex* gv = (rd.ok && gvid < ai().game_graph().header().vertex_count())
        ? ai().game_graph().vertex(static_cast<u16>(gvid)) : nullptr;
    pcstr peer_level = gv ? *ai().game_graph().header().level(gv->level_id()).name() : nullptr;
    pcstr host_level = Level().name().c_str();

    if (peer_level && 0 == xr_strcmp(peer_level, host_level))
    {
        u32 dropped = 0;
        players->end_report_discard(netid, dropped);
        Msg("[xrRazom] HOST: peer %llu CLIENT_READY for the loaded world — %u reports from the "
            "discarded timeline were dropped", netid, dropped);
        return true;
    }
    // A boot stranded on fake_start has only the redirect to get out.
    if (!peer_level || 0 == xr_strcmp(peer_level, "fake_start"))
        return true;

    Msg("! [xrRazom] HOST: CLIENT_READY from peer %llu on level '%s' dropped — the host loaded "
        "'%s'; its save-load DETACH is outstanding", netid, peer_level, host_level);
    return false;
}

// The actor snapshot lands before db.actor exists. Held in arrival order; the binder's
// first update replays it. g_pGameLevel too: a late first update can leave
// m_game_loaded raised at the menu.
static bool peer_holds_actor_state(XrrNetManager& net, XrrMsgType type, HSteamNetConnection sender,
                                   const xr_vector<u8>& raw)
{
    if ((net.is_game_loaded() && g_pGameLevel) || !is_actor_state_msg(type))
        return false;

    // Behind a held LOAD_LEVEL it belongs to that next world, not the one being finished.
    if (xrr_world_entry().has_deferred_load_level())
    {
        xrr_world_entry().defer_load_level(sender, raw, s_cur_seq);
        return true;
    }
    xrr_world_entry().hold_actor_state(sender, raw);
    // Every boot hold waits for this terminator.
    if (type == XrrMsgType::PEER_PSTOR && raw.size() >= 2 && raw[1] == XRR_PSTOR_SNAPSHOT_END)
    {
        xrr_world_entry().clear_await_group();
        Msg("[xrRazom] SNAPSHOT_END held — actor snapshot complete");
    }
    return true;
}

// handle_load_level assumes a settled state, so mid-build it is held until world-ready.
// WORLD_CREATE runs inline (the boot hold waits for it) unless a LOAD_LEVEL is held ahead.
// The held boot's world cut goes with it: its BEGIN would reset this boot's.
static bool peer_defers_boot_msg(XrrMsgType type, HSteamNetConnection sender, const xr_vector<u8>& raw)
{
    const bool cut_msg = type == XrrMsgType::WORLD_ROWS;
    if (type != XrrMsgType::LOAD_LEVEL && type != XrrMsgType::WORLD_CREATE && !cut_msg)
        return false;
    if (!xrr_world_entry().booting()
        || (type != XrrMsgType::LOAD_LEVEL && !xrr_world_entry().has_deferred_load_level()))
        return false;

    xrr_world_entry().defer_load_level(sender, raw, s_cur_seq);
    if (!cut_msg)
        Msg("[xrRazom] deferring %s (boot in flight)",
            type == XrrMsgType::LOAD_LEVEL ? "LOAD_LEVEL" : "WORLD_CREATE");
    return true;
}

// The join snapshot must not be built while the loaded level is still placing entities,
// nor before the per-item m_data prime. A held one is replayed from update().
static bool host_holds_client_ready(XrrHost& host, u64 netid, XrrReader& rd, HSteamNetConnection sender,
                                    const xr_vector<u8>& raw)
{
    if (!host_client_ready_passes_discard(host, netid, rd)) return true;

    const char* held = nullptr;
    if (host.net.host_broadcast_settling())
        held = "post-transition settle";
    else if (!xrr_item_mdata_ready())
        held = "m_data prime pending";
    if (!held) return false;

    xrr_host_transition().defer_client_ready(sender, raw);
    Msg("[xrRazom] HOST: CLIENT_READY deferred (%s)", held);
    return true;
}

static void dispatch_up(XrrMsgType type, XrrUp& up);
static void dispatch_down(XrrMsgType type, XrrDown& down);

// A peer whose link fell drains what was queued before the teardown. Once per type.
static void note_no_session(XrrMsgType type)
{
    const u8 type_byte = static_cast<u8>(type);
    static bool s_logged[256] = {};
    if (s_logged[type_byte]) return;
    s_logged[type_byte] = true;
    Msg("![xrRazom][RPC] %s (0x%02X) dropped: no session", xrr_msg_type_name(type_byte), type_byte);
}

// A peer that left: its record goes before the queue it sent is drained. Once per type.
static void note_unknown_sender(XrrMsgType type)
{
    const u8 type_byte = static_cast<u8>(type);
    static bool s_logged[256] = {};
    if (s_logged[type_byte]) return;
    s_logged[type_byte] = true;
    Msg("![xrRazom][RPC] %s (0x%02X) dropped: sender has no player record", xrr_msg_type_name(type_byte), type_byte);
}

static void dispatch_typed(lua_State* L, XrrMsgType type, XrrReader& rd, HSteamNetConnection sender, const xr_vector<u8>& raw)
{
    if (type == XrrMsgType::HELLO) return;

    if (XrrHost* host = xrr_host())
    {
        const u64 netid = host->net.get_player_manager()->netid_by_conn(sender);
        if (netid == 0)
        {
            note_unknown_sender(type);
            return;
        }
        if (type == XrrMsgType::CLIENT_READY && host_holds_client_ready(*host, netid, rd, sender, raw))
            return;
        XrrUp up{ *host, netid, sender, rd, raw, L };
        dispatch_up(type, up);
        return;
    }

    if (XrrPeer* peer = xrr_peer())
    {
        if (peer_holds_actor_state(peer->net, type, sender, raw) || peer_defers_boot_msg(type, sender, raw))
            return;
        XrrDown down{ *peer, sender, rd, raw, L };
        dispatch_down(type, down);
        return;
    }

    note_no_session(type);
}

// A message this role has no handler for: sent against its row's direction, or a
// type byte outside the table. Once per type and role, so a stream cannot flood the log.
// An ANY row landing here is a missing case, not a wrong sender.
static void note_no_case(XrrMsgType type, bool hosting)
{
    const u8 type_byte = static_cast<u8>(type);
    static bool s_logged[256][2] = {};
    if (s_logged[type_byte][hosting]) return;
    s_logged[type_byte][hosting] = true;
    const XrrDir dir = k_msg_dir.by_type[type_byte];
    Msg("![xrRazom][RPC] %s (0x%02X, declared %s) has no case on the %s — dropped",
        xrr_msg_type_name(type_byte), type_byte,
        dir == XrrDir::UP ? "UP" : dir == XrrDir::DOWN ? "DOWN" : "ANY",
        hosting ? "host" : "peer");
}

static void dispatch_residual_up(XrrMsgType type, XrrUp& up)
{
    switch (type)
    {
    case XrrMsgType::PEER_QUICKSAVE_REQUEST:      handle_peer_quicksave_request(up); return;
    case XrrMsgType::PEER_LOAD_LAST_SAVE_REQUEST: handle_peer_load_last_save_request(up); return;
    case XrrMsgType::SLEEP_REQUEST:               handle_peer_sleep_request(up); return;
    case XrrMsgType::PEER_TELEPORT_REQUEST:       xrr_teleport_handle_request(up); return;
    case XrrMsgType::PEER_GOODWILL:               xrr_handle_peer_goodwill(up); return;
    case XrrMsgType::PEER_PROGRESS:               xrr_handle_peer_progress(up); return;
    case XrrMsgType::PEER_STATS:                  xrr_handle_peer_stats(up); return;
    case XrrMsgType::PEER_CONDITION:              xrr_handle_peer_condition(up); return;
    case XrrMsgType::PEER_VAR:                    xrr_handle_peer_var(up); return;
    case XrrMsgType::PEER_PSTOR:                  xrr_peer_pstor_handle(up); return;
    case XrrMsgType::PEER_DISGUISE:               xrr_handle_peer_disguise(up); return;
    case XrrMsgType::PEER_FACTION_CHANGE:         xrr_handle_peer_faction_change(up); return;
    case XrrMsgType::PEER_DISGUISE_INPUT:         xrr_handle_peer_disguise_input(up); return;
    case XrrMsgType::PLAYER_NAME_CHANGE:          xrr_handle_player_name_change(up); return;
    case XrrMsgType::ACHIEVEMENT_EARNED:          XrrAchievementSync::handle_earned(up); return;
    case XrrMsgType::ROUTE_OPENED:                XrrRouteSync::handle_opened(up); return;
    case XrrMsgType::ENCYCLOPEDIA_UNLOCKED:       XrrEncyclopediaSync::handle_unlocked(up); return;
    case XrrMsgType::ID_LEASE_REFILL:             xrr_handle_id_lease_refill(up); return;
    case XrrMsgType::PEER_DESTROYABLE_HIT:        xrr_handle_peer_destroyable_hit(up); return;
    case XrrMsgType::PHYS_IMPULSE:                xrr_handle_phys_impulse(up); return;
    case XrrMsgType::CORPSE_DRAG:                 xrr_handle_corpse_drag(up); return;
    case XrrMsgType::PEER_NPC_USE:                xrr_handle_peer_npc_use(up); return;
    case XrrMsgType::ALIFE_TELEPORT:              xrr_handle_alife_teleport(up); return;
    case XrrMsgType::MUTANT_LOOT:                 xrr_handle_mutant_loot(up); return;
    case XrrMsgType::PEER_HELI_HIT:               xrr_handle_peer_heli_hit(up); return;
    case XrrMsgType::MOUNTED_GUN_STATE:           xrr_handle_mounted_gun_state(up); return;
    case XrrMsgType::VEHICLE_SEAT:                xrr_handle_vehicle_seat(up); return;
    case XrrMsgType::VEHICLE_STATE:               xrr_handle_vehicle_state(up); return;
    case XrrMsgType::WOUNDED_STATE:               xrr_wounded_handle_msg(up); return;
    default: note_no_case(type, true); return;
    }
}

static void dispatch_residual_down(XrrMsgType type, XrrDown& down)
{
    switch (type)
    {
    case XrrMsgType::HOST_GAME_SAVED:      handle_host_game_saved(down); return;
    case XrrMsgType::SLEEP_BEGIN:          handle_sleep_begin(down); return;
    case XrrMsgType::TELEPORT_ALL:         handle_teleport_all(down); return;
    case XrrMsgType::RELATION_SYNC:        xrr_handle_relation_sync(down); return;
    case XrrMsgType::COMMUNITY_RELATIONS:  xrr_handle_community_relations(down.rd); return;
    case XrrMsgType::NPC_COMMUNITY_CHANGE: xrr_handle_npc_community_change(down.rd); return;
    case XrrMsgType::PEER_PROGRESS:        xrr_handle_peer_progress(down); return;
    case XrrMsgType::PEER_STATS:           xrr_handle_peer_stats(down); return;
    case XrrMsgType::PEER_CONDITION:       xrr_handle_peer_condition(down); return;
    case XrrMsgType::PEER_VAR:             xrr_handle_peer_var(down); return;
    case XrrMsgType::PEER_PSTOR:           xrr_peer_pstor_handle(down); return;
    case XrrMsgType::PEER_PROGRESS_DELTA:  xrr_handle_peer_progress_delta(down.rd, down.L); return;
    case XrrMsgType::HOST_FACTION_SET:     xrr_handle_host_faction_set(down.rd, down.L); return;
    case XrrMsgType::DISGUISE_EXPOSE:      xrr_handle_disguise_expose(down.rd, down.L); return;
    case XrrMsgType::DISGUISE_SUSPICION:   xrr_handle_disguise_suspicion(down.rd); return;
    case XrrMsgType::DISGUISE_MIRROR:      xrr_handle_disguise_mirror(down); return;
    case XrrMsgType::DISGUISE_RESTORE:     xrr_handle_disguise_restore(down.rd, down.L); return;
    case XrrMsgType::PLAYER_NAME_CHANGE:   xrr_handle_player_name_change(down); return;
    case XrrMsgType::PLAYER_ROSTER:        xrr_player_roster_receive(down); return;
    case XrrMsgType::ACHIEVEMENT_EARNED:   XrrAchievementSync::handle_earned(down); return;
    case XrrMsgType::ROUTE_OPENED:         XrrRouteSync::handle_opened(down); return;
    case XrrMsgType::ENCYCLOPEDIA_UNLOCKED: XrrEncyclopediaSync::handle_unlocked(down); return;
    case XrrMsgType::WORLD_MDATA:          xrr_world_mdata_handle(down.rd, down.L); return;
    case XrrMsgType::ID_LEASE_GRANT:       xrr_handle_id_lease_grant(down.rd); return;
    case XrrMsgType::STATIC_RELEASED:      xrr_handle_static_released(down.rd); return;
    case XrrMsgType::WORLD_FIXTURE:        xrr::worldseed::peer_handle_fixture(down.rd); return;
    case XrrMsgType::NPC_HIT_PEER:         xrr_handle_npc_hit_peer(down); return;
    case XrrMsgType::PEER_NPC_HIT_ECHO:    xrr_handle_peer_npc_hit_echo(down.rd); return;
    case XrrMsgType::MONSTER_ABILITY_EFFECT: xrr_apply_monster_ability_effect(down); return;
    case XrrMsgType::DESTROYABLE_DESTROY:  xrr_handle_destroyable_destroy(down.rd); return;
    case XrrMsgType::EXPLOSIVE_EXPLODE:    xrr_handle_explosive_explode(down.rd); return;
    case XrrMsgType::PHYS_STATE_BULK:      xrr_handle_phys_state_bulk(down); return;
    case XrrMsgType::PHYS_IMPULSE:         xrr_handle_phys_impulse(down); return;
    case XrrMsgType::CORPSE_POSE:          xrr_handle_corpse_pose(down); return;
    case XrrMsgType::TELE_GRAB:            xrr_handle_tele_grab(down.rd); return;
    case XrrMsgType::TELE_RELEASE:         xrr_handle_tele_release(down.rd); return;
    case XrrMsgType::ALIFE_TELEPORT:       xrr_handle_alife_teleport(down); return;
    case XrrMsgType::MUTANT_LOOT:          xrr_handle_mutant_loot(down); return;
    case XrrMsgType::MONSTER_CONTROL_EDGE: xrr_handle_monster_control_edge(down); return;
    case XrrMsgType::STALKER_PLANNER_EDGE: xrr_handle_stalker_planner_edge(down); return;
    case XrrMsgType::HELI_STATE:           xrr_handle_heli_state(down.rd); return;
    case XrrMsgType::HELI_LIFECYCLE:       xrr_handle_heli_lifecycle(down.rd); return;
    case XrrMsgType::MOUNTED_GUN_STATE:    xrr_handle_mounted_gun_state(down); return;
    case XrrMsgType::VEHICLE_SEAT:         xrr_handle_vehicle_seat(down); return;
    case XrrMsgType::VEHICLE_STATE:        xrr_handle_vehicle_state(down); return;
    case XrrMsgType::VEHICLE_DAMAGE:       xrr_handle_vehicle_damage(down.rd); return;
    case XrrMsgType::WOUNDED_STATE:        xrr_wounded_handle_msg(down); return;
    case XrrMsgType::NPC_EDGE_BATCH:       xrr_handle_npc_edge_batch(down); return;
    default: note_no_case(type, false); return;
    }
}

// The op byte is consumed here; each handler parses only its own body.
static void dispatch_item_intent_up(XrrUp& up)
{
    const u8 op = up.rd.r_u8();
    if (!up.rd.good()) return;
    switch (op)
    {
    case XRR_INTENT_ADD:
    case XRR_INTENT_REMOVE:
    case XRR_INTENT_MUTATE:        xrr_handle_inv_item_op(op, up); return;
    case XRR_INTENT_TAKE_GROUND:   xrr_handle_player_item_pickup(up); return;
    case XRR_INTENT_DROP:          xrr_handle_player_item_drop(up); return;
    case XRR_INTENT_TAKE:
    case XRR_INTENT_PUT:
    case XRR_INTENT_DETACH_ADDON:
    case XRR_INTENT_UNLOAD:
    case XRR_INTENT_DISASSEMBLE:
    case XRR_INTENT_CONTAINER_MUTATE: xrr_handle_container_intent(op, up); return;
    case XRR_INTENT_BUY:
    case XRR_INTENT_SELL:          xrr_handle_trader_intent(op, up); return;
    case XRR_INTENT_GIVE:          host_give_item(up); return;
    default:
        Msg("![xrRazom][RPC] ITEM_INTENT unknown op %u", op);
        return;
    }
}

static void dispatch_item_intent_down(XrrDown& down)
{
    const u8 op = down.rd.r_u8();
    if (!down.rd.good()) return;
    if (op == XRR_INTENT_GIVE)
    {
        peer_receive_gift(down);
        return;
    }
    Msg("![xrRazom][RPC] %s sub %u has no case on the %s — dropped", "ITEM_INTENT", op, "peer");
}

static void dispatch_up(XrrMsgType type, XrrUp& up)
{
    if (type == XrrMsgType::ITEM_INTENT)
    {
        dispatch_item_intent_up(up);
        return;
    }
    if (xrr_dispatch_join_up(type, up)) return;
    if (xrr_dispatch_alife_up(type, up)) return;
    if (xrr_dispatch_player_sync_up(type, up)) return;
    if (xrr_dispatch_world_up(type, up)) return;
    if (xrr_dispatch_pda_up(type, up)) return;
    if (xrr_dispatch_npc_trade_up(type, up)) return;
    dispatch_residual_up(type, up);
}

static void dispatch_down(XrrMsgType type, XrrDown& down)
{
    if (type == XrrMsgType::ITEM_INTENT)
    {
        dispatch_item_intent_down(down);
        return;
    }
    if (xrr_dispatch_join_down(type, down)) return;
    if (xrr_dispatch_alife_down(type, down)) return;
    if (xrr_dispatch_player_sync_down(type, down)) return;
    if (xrr_dispatch_world_down(type, down)) return;
    if (xrr_dispatch_pda_down(type, down)) return;
    if (xrr_dispatch_npc_trade_down(type, down)) return;
    dispatch_residual_down(type, down);
}

// Queue drain (main-thread only)

// Built at compile time, so the per-message lookup needs no static-init guard.
struct XrrJoinFlowTable { bool by_type[256]; };

static constexpr XrrJoinFlowTable xrr_make_join_flow_table()
{
    XrrJoinFlowTable table = {};
#define XRR_MSG(name, jf, dir, short_name) table.by_type[static_cast<u8>(XrrMsgType::name)] = (jf) != 0;
#include "xrr_msg_table.h"
#undef XRR_MSG
    return table;
}

static constexpr XrrJoinFlowTable k_join_flow = xrr_make_join_flow_table();

static bool is_join_flow_candidate(u8 type_byte)
{
    return k_join_flow.by_type[type_byte];
}

// Host: a discarding peer's reports (PEER_PSTOR) keep their wire order behind the
// CLIENT_READY that ends the discard, which this pump does not dispatch.
static bool keeps_wire_order(HSteamNetConnection sender)
{
    XrrHost* host = xrr_host();
    if (!host) return false;
    XrrPlayerManager* players = host->net.get_player_manager();
    return players->discards_reports(players->netid_by_conn(sender));
}

// By type: a bare count can't tell a lost join bulk from stale world deltas.
struct WatermarkDrops
{
    u32 by_type[256] = {};
    u32 total = 0;

    void add(const XrrRawMessage& msg)
    {
        ++total;
        if (!msg.data.empty()) ++by_type[msg.data[0]];
    }

    void log() const
    {
        if (!total) return;
        char desc[160] = {0};
        int  pos = 0;
        for (int type_index = 0; type_index < 256 && pos < (int)sizeof(desc) - 32; ++type_index)
            if (by_type[type_index])
                pos += xr_sprintf(desc + pos, sizeof(desc) - pos, " %s:%u", xrr_msg_type_name((u8)type_index), by_type[type_index]);
        Msg("[xrRazom] inbound queue: dropped %u messages that preceded LOAD_LEVEL on the wire:%s", total, desc);
    }
};

void XrrRpcDispatcher::dispatch_pending_join(lua_State* L)
{
    PROF_EVENT("xrr::dispatch_join");
    std::deque<XrrRawMessage> local;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (!m_join_flow_pending) return;
        m_join_flow_pending = false;
        std::swap(m_queue, local);
    }
    std::deque<XrrRawMessage> keep;
    WatermarkDrops dropped;
    while (!local.empty())
    {
        auto& msg = local.front();
        if (is_dropped_by_watermark(msg))
            dropped.add(msg);
        else if (!msg.data.empty() && is_join_flow_candidate(msg.data[0]) && !keeps_wire_order(msg.sender))
        {
            dispatch_one(L, msg.sender, msg.data, msg.recv_ms, msg.seq);
            // This message discarded the world (LOAD_LEVEL moved the watermark
            // onto itself): everything kept so far preceded it on the wire.
            if ((s_drop_all_seq == msg.seq || s_drop_nonworld_seq == msg.seq) && !keep.empty())
            {
                std::deque<XrrRawMessage> survivors;
                for (XrrRawMessage& kept : keep)
                {
                    if (is_dropped_by_watermark(kept)) dropped.add(kept);
                    else survivors.push_back(std::move(kept));
                }
                keep.swap(survivors);
            }
        }
        else
            keep.push_back(std::move(msg));
        local.pop_front();
    }
    dropped.log();
    if (!keep.empty())
    {
        // Back IN FRONT of whatever arrived meanwhile: they preceded it on the wire.
        std::lock_guard<std::mutex> lk(m_mutex);
        while (!m_queue.empty())
        {
            keep.push_back(std::move(m_queue.front()));
            m_queue.pop_front();
        }
        std::swap(m_queue, keep);
    }
}

// Breaks the loop of slow processing → lower FPS → bigger backlog per frame.
static const u32 DISPATCH_BUDGET_MS = 4;

// write_player_state's leading fields.
struct PsHead
{
    u64 netid;
    u16 seq;
    u16 mask;
};

static PsHead ps_head(const xr_vector<u8>& framed)
{
    XrrReader rd(framed.data() + 1, framed.size() - 1);
    PsHead head;
    head.netid = rd.r_u64();
    head.seq   = rd.r_u16();
    head.mask  = rd.r_u16();
    return head;
}

void XrrRpcDispatcher::dispatch_pending(lua_State* L)
{
    PROF_EVENT("xrr::dispatch");
    // This frame's arrivals only: re-merging the backlog would grow per-frame work with it.
    xr_vector<XrrRawMessage> msgs;
    {
        std::deque<XrrRawMessage> local;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            std::swap(m_queue, local);
        }
        msgs.reserve(local.size());
        WatermarkDrops dropped;
        while (!local.empty())
        {
            if (is_dropped_by_watermark(local.front()))
                dropped.add(local.front());
            else
                msgs.push_back(std::move(local.front()));
            local.pop_front();
        }
        // Whole backlog, on a moved watermark: a kept world delta can head it
        // while what follows still drops.
        static u32 s_filtered_all = 0, s_filtered_nonworld = 0;
        if (!m_deferred.empty()
            && (s_filtered_all != s_drop_all_seq || s_filtered_nonworld != s_drop_nonworld_seq))
        {
            s_filtered_all      = s_drop_all_seq;
            s_filtered_nonworld = s_drop_nonworld_seq;
            const auto it = std::remove_if(m_deferred.begin(), m_deferred.end(),
                                           [&dropped](const XrrRawMessage& queued) {
                                               if (!is_dropped_by_watermark(queued)) return false;
                                               dropped.add(queued);
                                               return true;
                                           });
            m_deferred.erase(it, m_deferred.end());
        }
        dropped.log();
    }
    const size_t backlog_at_start = m_deferred.size();

    if (msgs.empty() && m_deferred.empty())
    {
        // So a later stutter isn't blamed on a stale flood record.
        if (g_xrr_perf_probe) xrr_probe_note_inbound(0, "", 0);
        return;
    }

    if (g_xrr_rpc_stats)
    {
        // The backlog is re-counted each frame it survives.
        for (const auto& queued : m_deferred)
            if (!queued.data.empty())
            {
                s_rpc_stats.by_type[queued.data[0]].count++;
                s_rpc_stats.by_type[queued.data[0]].bytes += (u32)queued.data.size();
            }
        for (const auto& queued : msgs)
            if (!queued.data.empty())
            {
                s_rpc_stats.by_type[queued.data[0]].count++;
                s_rpc_stats.by_type[queued.data[0]].bytes += (u32)queued.data.size();
            }
    }

    // Tallied before dispatch clears msgs[].data; reported to the probe at the end.
    char      probe_inb_desc[96] = {0};
    const u32 probe_inb_total    = (u32)(backlog_at_start + msgs.size());
    if (g_xrr_perf_probe)
    {
        static u32 tally[256];   // main-thread only; re-zeroed each use
        memset(tally, 0, sizeof(tally));
        for (const auto& queued : m_deferred)
            if (!queued.data.empty()) ++tally[queued.data[0]];
        for (const auto& queued : msgs)
            if (!queued.data.empty()) ++tally[queued.data[0]];
        int busiest = -1, runner_up = -1;      // indices of the two busiest types
        for (int type_index = 0; type_index < 256; ++type_index)
        {
            if (!tally[type_index]) continue;
            if (busiest < 0 || tally[type_index] > tally[busiest]) { runner_up = busiest; busiest = type_index; }
            else if (runner_up < 0 || tally[type_index] > tally[runner_up]) { runner_up = type_index; }
        }
        int pos = 0;
        if (busiest >= 0) pos += xr_sprintf(probe_inb_desc + pos, sizeof(probe_inb_desc) - pos,
                                      "%s:%u", xrr_msg_type_name((u8)busiest), tally[busiest]);
        if (runner_up >= 0)        xr_sprintf(probe_inb_desc + pos, sizeof(probe_inb_desc) - pos,
                                      " %s:%u", xrr_msg_type_name((u8)runner_up), tally[runner_up]);
    }

    static const u8 PS_TYPE = static_cast<u8>(XrrMsgType::PLAYER_STATE);
    static const u8 AI_BULK = static_cast<u8>(XrrMsgType::ALIFE_NPC_STATE_BULK);

    // Coalesce PLAYER_STATE to the newest sequence per avatar, not per connection (a host
    // relays every player's stream over its one connection to a peer) and not by arrival
    // (a reordered frame can end on an older one). Function-static, main-thread only.
    static std::unordered_map<u64, size_t> last_ps;
    last_ps.clear();
    for (size_t i = 0; i < msgs.size(); ++i)
    {
        if (msgs[i].data.empty() || msgs[i].data[0] != PS_TYPE) continue;
        const PsHead head = ps_head(msgs[i].data);
        auto it = last_ps.find(head.netid);
        if (it == last_ps.end())
            last_ps.emplace(head.netid, i);
        else if (static_cast<s16>(static_cast<u16>(head.seq - ps_head(msgs[it->second].data).seq)) > 0)
            it->second = i;
    }

    // Thin AI_BULK per sender, but not to one: the host's 16 ms tick beats against a
    // 16.7 ms peer frame, so two ticks often share a frame and both are real samples.
    static const u32 XRR_AI_BULK_KEEP = 4;
    {
        static std::unordered_map<HSteamNetConnection, u32> ai_total, ai_seen;  // main-thread only
        ai_total.clear();
        ai_seen.clear();
        // Backlog bulks share the window; being oldest, the cap drops them first.
        for (const auto& queued : m_deferred)
            if (!queued.data.empty() && queued.data[0] == AI_BULK)
                ++ai_total[queued.sender];
        for (const auto& queued : msgs)
            if (!queued.data.empty() && queued.data[0] == AI_BULK)
                ++ai_total[queued.sender];
        if (!ai_total.empty())
        {
            auto thin_one = [](XrrRawMessage& queued,
                               std::unordered_map<HSteamNetConnection, u32>& total,
                               std::unordered_map<HSteamNetConnection, u32>& seen) {
                if (queued.data.empty() || queued.data[0] != AI_BULK) return;
                const u32 idx = seen[queued.sender]++;
                if (total[queued.sender] - idx > XRR_AI_BULK_KEEP)
                {
                    if (g_xrr_rpc_stats) s_rpc_stats.by_type[AI_BULK].coalesced++;
                    queued.data.clear();
                }
            };
            for (auto& queued : m_deferred) thin_one(queued, ai_total, ai_seen);
            for (auto& queued : msgs)       thin_one(queued, ai_total, ai_seen);
        }
    }

    // PLAYER_STATE is never deferred: the newest per avatar runs now, the older ones are
    // dropped rather than left for the budgeted pass to run after it. The join seed
    // always runs: its weapon state is sent nowhere else.
    for (size_t i = 0; i < msgs.size(); ++i)
    {
        auto& msg = msgs[i];
        if (msg.data.empty() || msg.data[0] != PS_TYPE) continue;
        const PsHead head = ps_head(msg.data);
        if (last_ps[head.netid] == i || (head.mask & AI_WEAPON_STATE))
            dispatch_one(L, msg.sender, msg.data, msg.recv_ms, msg.seq);
        else if (g_xrr_rpc_stats)
            s_rpc_stats.by_type[PS_TYPE].coalesced++;
        msg.data.clear();
    }

    // Budget-exempt so a PLAYER_STATE stream can't starve it. JOIN_BULK_COMPLETE is not:
    // it must run in wire order after the online bulks ahead of it.
    static constexpr u8 JPC_TYPE = static_cast<u8>(XrrMsgType::JOIN_PRE_COMPLETE);
    for (size_t i = 0; i < msgs.size(); ++i)
    {
        auto& msg = msgs[i];
        if (msg.data.empty()) continue;
        if (msg.data[0] != JPC_TYPE) continue;
        dispatch_one(L, msg.sender, msg.data, msg.recv_ms, msg.seq);
        msg.data.clear();
    }

    // Everything else, time-budgeted. Device.dwTimeGlobal moves once per frame, so
    // intra-frame budgeting needs GetTickCount().
    bool did_defer = false;
    const DWORD t0 = GetTickCount();

    // Backlog first: it precedes this frame's arrivals on the wire.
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
        const u32 seq     = m_deferred[def_done].seq;
        payload.clear();
        payload.swap(m_deferred[def_done].data);
        dispatch_one(L, sender, payload, recv_ms, seq);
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
                for (size_t rest = i; rest < msgs.size(); ++rest)
                {
                    if (!msgs[rest].data.empty())
                    {
                        if (g_xrr_rpc_stats) s_rpc_stats.by_type[msgs[rest].data[0]].deferred++;
                        ++xrr_stats().dispatch_deferred;
                        m_deferred.push_back(std::move(msgs[rest]));
                    }
                }
                did_defer = true;
                break;
            }

            dispatch_one(L, msg.sender, msg.data, msg.recv_ms, msg.seq);
        }
    }
    else
    {
        // Budget died inside the backlog: compact it and append the arrivals behind.
        xr_vector<XrrRawMessage> keep;
        keep.reserve((m_deferred.size() - def_done) + msgs.size());
        for (size_t rest = def_done; rest < m_deferred.size(); ++rest)
            if (!m_deferred[rest].data.empty())
            {
                if (g_xrr_rpc_stats) s_rpc_stats.by_type[m_deferred[rest].data[0]].deferred++;
                ++xrr_stats().dispatch_deferred;
                keep.push_back(std::move(m_deferred[rest]));
            }
        for (auto& queued : msgs)
            if (!queued.data.empty())
            {
                if (g_xrr_rpc_stats) s_rpc_stats.by_type[queued.data[0]].deferred++;
                ++xrr_stats().dispatch_deferred;
                keep.push_back(std::move(queued));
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

    // The total outstanding backlog, not only this frame's new deferrals.
    if (g_xrr_perf_probe)
        xrr_probe_note_inbound(probe_inb_total, probe_inb_desc, (u32)m_deferred.size());
}

void XrrRpcDispatcher::dispatch_one(lua_State* L, HSteamNetConnection sender,
                                    const xr_vector<u8>& raw, u32 recv_ms, u32 seq)
{
    if (raw.empty()) return;
    s_cur_recv_ms = recv_ms;
    s_cur_seq     = seq;
    const u8 type_byte = raw[0];
    XrrReader rd(raw.data() + 1, raw.size() - 1);
    dispatch_typed(L, static_cast<XrrMsgType>(type_byte), rd, sender, raw);
    if (!rd.good())
        Msg("[xrRazom][RPC] Malformed message type=0x%02X (truncated payload)", type_byte);
}
