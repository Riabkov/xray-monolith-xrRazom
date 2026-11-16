#include "stdafx.h"
#include "xrr_npc_lock.h"
#include "xrr_trade_sync.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_rpc_pda.h"
#include "../../HUDManager.h"
#include "entity_alive.h"
#include "Level.h"

static constexpr u32 LOCK_TIMEOUT_MS = 300000;

struct NpcLock {
    HSteamNetConnection holder;
    u32 lock_time_ms;
};

static xr_map<u32, NpcLock> s_locks;

bool xrr_npc_lock_try(u32 npc_host_id, HSteamNetConnection holder)
{
    auto it = s_locks.find(npc_host_id);
    if (it != s_locks.end())
        return false;

    NpcLock lk;
    lk.holder       = holder;
    lk.lock_time_ms = Device.dwTimeGlobal;
    s_locks[npc_host_id] = lk;
    return true;
}

void xrr_npc_lock_release(u32 npc_host_id)
{
    s_locks.erase(npc_host_id);
}

xr_vector<u32> xrr_npc_lock_release_all(HSteamNetConnection holder)
{
    xr_vector<u32> released;
    for (auto it = s_locks.begin(); it != s_locks.end(); )
    {
        if (it->second.holder == holder)
        {
            released.push_back(it->first);
            it = s_locks.erase(it);
        }
        else
            ++it;
    }
    return released;
}

bool xrr_npc_lock_is_held(u32 npc_host_id)
{
    return s_locks.count(npc_host_id) > 0;
}

bool xrr_npc_lock_is_held_by(u32 npc_host_id, HSteamNetConnection holder)
{
    auto it = s_locks.find(npc_host_id);
    return it != s_locks.end() && it->second.holder == holder;
}

void xrr_npc_lock_tick()
{
    if (s_locks.empty()) return;

    // Collect timed-out ids first: erasing here invalidates the iterator, and
    // xrr_host_force_unlock_npc re-enters this map via xrr_npc_lock_release.
    const u32 now = Device.dwTimeGlobal;
    xr_vector<u32> timed_out;
    for (auto it = s_locks.begin(); it != s_locks.end(); )
    {
        if (now - it->second.lock_time_ms >= LOCK_TIMEOUT_MS)
        {
            timed_out.push_back(it->first);
            it = s_locks.erase(it);
        }
        else
            ++it;
    }

    for (u32 npc_host_id : timed_out)
    {
        Msg("[xrRazom] NPC lock timeout: npc_id=%u", npc_host_id);
        xrr_host_force_unlock_npc(npc_host_id);
    }
}

static u32 s_pending_lock_npc_id = 0;   // 0 = none
static XrrLockPurpose s_pending_lock_purpose = XRR_LOCK_TALK;

// Host: the NPC the HOST PLAYER locked to trade with no dialog behind it. A
// dialog's lock leaves this unset, so the trade window closing never releases it.
static u16 s_host_trade_lock_npc = u16(-1);

// Set while a trade window is on screen: a close event has to tell "my trade
// ended" from "some other menu closed while my open is still in flight".
static bool s_trade_ui_open = false;

// A grant that never arrives is covered by the host's lock timeout, whose unlock
// broadcast clears our pending entry.
static bool s_peer_trade_granted = false;

// Watchdog deadline for a trade lock with no window behind it (0 = not armed).
static u32 s_trade_watchdog_deadline = 0;
static constexpr u32 TRADE_UI_GRACE_MS = 3000;

// Local "busy NPC" set

static xr_set<u16> s_busy_npcs;

void xrr_npc_busy_add(u16 npc_id)    { s_busy_npcs.insert(npc_id); }
void xrr_npc_busy_remove(u16 npc_id) { s_busy_npcs.erase(npc_id); }
bool xrr_npc_is_busy(u16 npc_id)     { return s_busy_npcs.count(npc_id) > 0; }

// Per-NPC capability sync (NPC_FLAGS)

static xr_map<u16, u8> s_host_npc_flags;   // host: last byte per NPC (broadcast on flip)
// No per-entity erase: every mirror birth carries the current flags, so a
// recycled id is overwritten before its mirror exists.
static xr_map<u16, u8> s_peer_npc_flags;   // peer: last byte received for a mirror

void xrr_npc_flags_set(XrrHost& host, u16 npc_id, bool talkable, bool trader)
{
    const u8 v = u8((talkable ? XRR_NPC_TALKABLE : 0) | (trader ? XRR_NPC_TRADER : 0));
    auto it = s_host_npc_flags.find(npc_id);
    if (it != s_host_npc_flags.end() && it->second == v) return;
    s_host_npc_flags[npc_id] = v;

    XrrWriter w;
    w.w_u32(npc_id);
    w.w_u8(v);
    host.net.send_rpc_all(XrrMsgType::NPC_FLAGS, w.buf);
}

u8 xrr_npc_flags_get(u16 npc_id)
{
    // Default talkable (vanilla's EnableTalk), trader clear: a fresh online is
    // written before its binder runs xr_logic, so the flip channel raises the bit.
    auto it = s_host_npc_flags.find(npc_id);
    return it == s_host_npc_flags.end() ? u8(XRR_NPC_TALKABLE) : it->second;
}

void xrr_npc_flags_forget(u16 npc_id)      { s_host_npc_flags.erase(npc_id); }
void xrr_npc_flags_apply(u16 npc_id, u8 v) { s_peer_npc_flags[npc_id] = v; }

bool xrr_npc_is_trader(XrrPeer&, u16 npc_id)
{
    // The flags map is never erased per entity, so without the mirror guard a
    // recycled id would read back its old mirror's byte.
    if (!xrr_is_npc_mirror(Level().Objects.net_Find(npc_id))) return false;

    auto it = s_peer_npc_flags.find(npc_id);
    return it != s_peer_npc_flags.end() && (it->second & XRR_NPC_TRADER) != 0;
}

// Hint only: the flag is computed against the nearest proxy, so it can be wrong
// for another peer; gating the F-press on it would silently block that peer.
bool xrr_npc_talk_allowed(u16 npc_id)
{
    if (!xrr_peer()) return true;
    CObject* obj = Level().Objects.net_Find(npc_id);
    if (!xrr_is_npc_mirror(obj)) return true;

    auto it = s_peer_npc_flags.find(npc_id);
    if (it != s_peer_npc_flags.end() && (it->second & XRR_NPC_TALKABLE) == 0) return false;

    CEntityAlive* npc = smart_cast<CEntityAlive*>(obj);
    CEntityAlive* me  = smart_cast<CEntityAlive*>(Level().CurrentEntity());
    if (npc && me && npc->is_relation_enemy(me)) return false;

    return true;
}

void xrr_npc_lock_clear()
{
    s_locks.clear();
    s_busy_npcs.clear();
    s_host_npc_flags.clear();
    s_peer_npc_flags.clear();
    s_pending_lock_npc_id   = 0;
    s_pending_lock_purpose  = XRR_LOCK_TALK;
    s_host_trade_lock_npc   = u16(-1);
    s_trade_watchdog_deadline = 0;
    s_trade_ui_open         = false;
    s_peer_trade_granted    = false;
}

void xrr_host_forget_trade_lock(u16 npc_id)
{
    if (s_host_trade_lock_npc == npc_id) s_host_trade_lock_npc = u16(-1);
}

void xrr_peer_forget_lock(u32 npc_host_id)
{
    if (s_pending_lock_npc_id == 0 || s_pending_lock_npc_id != npc_host_id) return;
    Msg("[xrRazom] peer_forget_lock: host unlocked npc=%u — dropping our claim", npc_host_id);
    xrr_clear_pending_npc_lock();
    xrr_trade_clear_stock_pending();
}

// Peer-side pending lock

u32  xrr_pending_npc_lock_host_id()  { return s_pending_lock_npc_id; }
XrrLockPurpose xrr_pending_npc_lock_purpose() { return s_pending_lock_purpose; }
void xrr_clear_pending_npc_lock()
{
    s_pending_lock_npc_id   = 0;
    s_pending_lock_purpose  = XRR_LOCK_TALK;
    s_peer_trade_granted    = false;
}

static void request_npc_lock(XrrPeer& peer, u16 npc_id, XrrLockPurpose purpose = XRR_LOCK_TALK)
{
    Msg("[xrRazom] request_npc_lock: id=%u for=%s (mirror=%s)", npc_id,
        purpose == XRR_LOCK_TRADE ? "trade" : "talk",
        xrr_is_npc_mirror(Level().Objects.net_Find(npc_id)) ? "yes" : "no");

    s_pending_lock_npc_id   = npc_id;
    s_pending_lock_purpose  = purpose;

    XrrWriter w;
    w.w_u16(npc_id);
    w.w_u8(static_cast<u8>(purpose));
    peer.net.send_to_host_reliable(XrrMsgType::NPC_LOCK, w.buf);
}

static void host_send_npc_unlock(XrrHost& host, u32 npc_host_id)
{
    XrrWriter w;
    w.w_u32(npc_host_id);
    host.net.send_rpc_all(XrrMsgType::NPC_UNLOCK, w.buf);
}

static void peer_send_npc_unlock(XrrPeer& peer, u32 npc_host_id)
{
    XrrWriter w;
    w.w_u32(npc_host_id);
    peer.net.send_to_host_reliable(XrrMsgType::NPC_UNLOCK, w.buf);
}

void xrr_send_npc_unlock(u32 npc_host_id)
{
    if (XrrHost* host = xrr_host())
        host_send_npc_unlock(*host, npc_host_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_send_npc_unlock(*peer, npc_host_id);
}

void xrr_on_talk_dialog_opened()
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;

    const u32 host_id = xrr_pending_npc_lock_host_id();
    if (!host_id)
    {
        Msg("[xrRazom][quest] talk dialog opened without an NPC lock");
        return;
    }
    Msg("[xrRazom][quest] talk dialog opened -> quest list request npc=%u", host_id);
    xrr_pda_send_quest_list_request(&peer->net, host_id);
}

static void host_on_talk_dialog_closed(XrrHost& host, u16 npc_id)
{
    if (s_host_trade_lock_npc == npc_id) s_host_trade_lock_npc = u16(-1);
    xrr_npc_lock_release(npc_id);
    xrr_npc_busy_remove(npc_id);
    host_send_npc_unlock(host, static_cast<u32>(npc_id));
}

static void peer_on_talk_dialog_closed(XrrPeer& peer)
{
    // A trade-purpose lock is not this dialog's to give up: the peer can be
    // mid-remote-trade while an unrelated NPC-initiated talk window closes.
    if (s_pending_lock_npc_id == 0 || s_pending_lock_purpose != XRR_LOCK_TALK) return;

    peer_send_npc_unlock(peer, s_pending_lock_npc_id);
    xrr_clear_pending_npc_lock();

    // A late stock response must not pop the trade window open after the
    // peer walked away; clearing the pending flag makes it reconcile silently.
    xrr_trade_clear_stock_pending();
}

void xrr_on_talk_dialog_closed(u16 npc_id)
{
    if (XrrHost* host = xrr_host())
        host_on_talk_dialog_closed(*host, npc_id);
    else if (XrrPeer* peer = xrr_peer())
        peer_on_talk_dialog_closed(*peer);
}

// Bridge functions for actor_communication.cpp

XrrTalkResult xrr_talk_peer_request(u16 npc_id)
{
    XrrPeer* peer = xrr_peer();
    if (!peer)
        return XRR_TALK_PROCEED;

    const u32 pending = s_pending_lock_npc_id;
    if (pending != 0 && pending == npc_id)
        return XRR_TALK_BLOCKED;

    if (pending != 0 && pending != npc_id)
    {
        peer_send_npc_unlock(*peer, pending);
        xrr_clear_pending_npc_lock();
    }
    Msg("[xrRazom] xrr_talk_peer_request: requesting NPC lock for local_id=%u", npc_id);
    request_npc_lock(*peer, npc_id);
    return XRR_TALK_REQUEST_SENT;
}

bool xrr_talk_host_is_locked(u16 npc_id)
{
    return xrr_host() && xrr_npc_lock_is_held(npc_id);
}

static void host_lock_npc(XrrHost& host, u16 npc_id)
{
    xrr_npc_lock_try(npc_id, k_HSteamNetConnection_Invalid);
    xrr_npc_busy_add(npc_id);

    XrrWriter bcast;
    bcast.w_u16(npc_id);
    host.net.send_rpc_all(XrrMsgType::NPC_LOCK, bcast.buf);
    Msg("[xrRazom] xrr_talk_host_lock: self-locked NPC %u, broadcast to peers", npc_id);
}

void xrr_talk_host_lock(u16 npc_id)
{
    if (XrrHost* host = xrr_host())
        host_lock_npc(*host, npc_id);
}

void xrr_talk_release_pending()
{
    if (s_pending_lock_npc_id != 0)
    {
        xrr_send_npc_unlock(s_pending_lock_npc_id);
        xrr_clear_pending_npc_lock();
    }
}

// Trade-initiated interaction lock (CUIGameSP::StartTrade)

static bool host_acquire_trade_lock(XrrHost& host, u16 npc_id)
{
    // Already ours — the dialog took it, or this is the trade window being
    // re-opened. Either way the purpose it was taken for still stands.
    if (xrr_npc_lock_is_held_by(npc_id, k_HSteamNetConnection_Invalid))
        return false;

    if (xrr_npc_lock_is_held(npc_id))
    {
        Msg("[xrRazom] trade_acquire_lock: npc=%u held by a peer — trade refused", npc_id);
        if (lua_State* L = host.net.lua_state())
            xrr_lua_call_safe(L, "xrr_on_npc_lock_denied", 0);
        return true;
    }

    host_lock_npc(host, npc_id);
    s_host_trade_lock_npc = npc_id;
    return false;
}

static bool peer_acquire_trade_lock(XrrPeer& peer, u16 npc_id)
{
    // The pending entry doubles as "held": the dialog already has the lock, or
    // this is the grant re-entering through StartTrade.
    if (s_pending_lock_npc_id != 0 && s_pending_lock_npc_id == npc_id) return false;

    if (s_pending_lock_npc_id != 0)
    {
        peer_send_npc_unlock(peer, s_pending_lock_npc_id);
        xrr_clear_pending_npc_lock();
    }
    request_npc_lock(peer, npc_id, XRR_LOCK_TRADE);
    return true;   // grant re-enters via xrr_trade_open_after_lock
}

bool xrr_trade_acquire_lock(u16 npc_id)
{
    if (XrrHost* h = xrr_host()) return host_acquire_trade_lock(*h, npc_id);
    if (XrrPeer* p = xrr_peer()) return peer_acquire_trade_lock(*p, npc_id);
    return false;
}

static void host_release_trade_lock(XrrHost& host, const char* why)
{
    const u16 npc = s_host_trade_lock_npc;
    s_host_trade_lock_npc = u16(-1);
    // Only if still ours — the timeout may have handed it to a peer that is
    // trading right now.
    if (!xrr_npc_lock_is_held_by(npc, k_HSteamNetConnection_Invalid)) return;
    xrr_npc_lock_release(npc);
    xrr_npc_busy_remove(npc);
    host_send_npc_unlock(host, static_cast<u32>(npc));
    Msg("[xrRazom] trade lock released (%s): host, npc=%u", why, npc);
}

static void peer_release_trade_lock(XrrPeer& peer, const char* why)
{
    Msg("[xrRazom] trade lock released (%s): peer, npc=%u", why, s_pending_lock_npc_id);
    peer_send_npc_unlock(peer, s_pending_lock_npc_id);
    xrr_clear_pending_npc_lock();

    // A deferred stock response must not pop the window open after the player left.
    xrr_trade_clear_stock_pending();
}

// Taking the lock is the grant on the host; a peer holds only once granted.
static bool host_holds_trade_lock(XrrHost&)
{
    return s_host_trade_lock_npc != u16(-1);
}

static bool peer_holds_trade_lock(XrrPeer&)
{
    return s_pending_lock_npc_id != 0 && s_pending_lock_purpose == XRR_LOCK_TRADE
        && s_peer_trade_granted;
}

void xrr_trade_lock_granted() { s_peer_trade_granted = true; }

void xrr_trade_ui_opened() { s_trade_ui_open = true; }

void xrr_on_trade_ui_closed()
{
    const bool was_open = s_trade_ui_open;
    s_trade_ui_open = false;
    if (!was_open) return;

    if (XrrHost* host = xrr_host())
    {
        if (host_holds_trade_lock(*host)) host_release_trade_lock(*host, "window closed");
    }
    else if (XrrPeer* peer = xrr_peer())
    {
        if (peer_holds_trade_lock(*peer)) peer_release_trade_lock(*peer, "window closed");
    }
}

static bool trade_watchdog_expired()
{
    if (s_trade_watchdog_deadline == 0)
    {
        s_trade_watchdog_deadline = Device.dwTimeGlobal + TRADE_UI_GRACE_MS;
        return false;
    }
    if (Device.dwTimeGlobal < s_trade_watchdog_deadline) return false;

    s_trade_watchdog_deadline = 0;
    return true;
}

static void host_trade_lock_tick(XrrHost& host)
{
    if (s_trade_ui_open || !host_holds_trade_lock(host)) { s_trade_watchdog_deadline = 0; return; }

    if (!trade_watchdog_expired()) return;
    host_release_trade_lock(host, "no trade window appeared");
}

static void peer_trade_lock_tick(XrrPeer& peer)
{
    if (s_trade_ui_open || !peer_holds_trade_lock(peer)) { s_trade_watchdog_deadline = 0; return; }

    // A trade open is still on its way — the lock is doing its job.
    const u16 npc = static_cast<u16>(s_pending_lock_npc_id);
    if (xrr_trade_stock_pending_npc() == npc || xrr_trade_deferred_open_npc() == npc)
    {
        s_trade_watchdog_deadline = 0;
        return;
    }

    if (!trade_watchdog_expired()) return;
    peer_release_trade_lock(peer, "no trade window appeared");
}

void xrr_trade_lock_tick()
{
    if (XrrHost* host = xrr_host())
        host_trade_lock_tick(*host);
    else if (XrrPeer* peer = xrr_peer())
        peer_trade_lock_tick(*peer);
    else
        s_trade_watchdog_deadline = 0;
}
