#include "stdafx.h"
#include "xrr_npc_lock.h"
#include "xrr_trade_sync.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lua_call.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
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

struct HostNpcLockLevelState
{
    xr_map<u32, NpcLock> locks;
    // The NPC the HOST PLAYER locked to trade with no dialog behind it. A dialog's
    // lock leaves this unset, so the trade window closing never releases it.
    u16 trade_lock_npc = u16(-1);
    xr_map<u16, u8> npc_flags;   // last byte per NPC (broadcast on flip)
};

struct PeerPendingNpcLock
{
    u32 npc_id = 0;   // 0 = none
    XrrLockPurpose purpose = XRR_LOCK_TALK;
    // A grant that never arrives is covered by the host's lock timeout, whose unlock
    // broadcast clears our pending entry.
    bool trade_granted = false;
};

struct PeerNpcLockLevelState
{
    PeerPendingNpcLock pending;
    // No per-entity erase: every mirror birth carries the current flags, so a
    // recycled id is overwritten before its mirror exists.
    xr_map<u16, u8> npc_flags;   // last byte received for a mirror
};

struct NpcLockLevelState
{
    xr_set<u16> busy_npcs;
    // Set while a trade window is on screen: a close event has to tell "my trade
    // ended" from "some other menu closed while my open is still in flight".
    bool trade_ui_open = false;
    u32 trade_watchdog_deadline = 0;   // trade lock with no window behind it (0 = not armed)
};

static XrrPerLevel<HostNpcLockLevelState> s_host_level;
static XrrPerLevel<PeerNpcLockLevelState> s_peer_level;
static XrrPerLevel<NpcLockLevelState>     s_level;

bool xrr_npc_lock_try(u32 npc_host_id, HSteamNetConnection holder)
{
    auto it = s_host_level->locks.find(npc_host_id);
    if (it != s_host_level->locks.end())
        return false;

    NpcLock lock;
    lock.holder       = holder;
    lock.lock_time_ms = Device.dwTimeGlobal;
    s_host_level->locks[npc_host_id] = lock;
    return true;
}

void xrr_npc_lock_release(u32 npc_host_id)
{
    s_host_level->locks.erase(npc_host_id);
}

xr_vector<u32> xrr_npc_lock_release_all(HSteamNetConnection holder)
{
    xr_map<u32, NpcLock>& locks = s_host_level->locks;
    xr_vector<u32> released;
    for (auto it = locks.begin(); it != locks.end(); )
    {
        if (it->second.holder == holder)
        {
            released.push_back(it->first);
            it = locks.erase(it);
        }
        else
            ++it;
    }
    return released;
}

bool xrr_npc_lock_is_held(u32 npc_host_id)
{
    return s_host_level->locks.count(npc_host_id) > 0;
}

bool xrr_npc_lock_is_held_by(u32 npc_host_id, HSteamNetConnection holder)
{
    auto it = s_host_level->locks.find(npc_host_id);
    return it != s_host_level->locks.end() && it->second.holder == holder;
}

void xrr_npc_lock_tick()
{
    xr_map<u32, NpcLock>& locks = s_host_level->locks;
    if (locks.empty()) return;

    // Collect timed-out ids first: erasing here invalidates the iterator, and
    // xrr_host_force_unlock_npc re-enters this map via xrr_npc_lock_release.
    const u32 now = Device.dwTimeGlobal;
    xr_vector<u32> timed_out;
    for (auto it = locks.begin(); it != locks.end(); )
    {
        if (now - it->second.lock_time_ms >= LOCK_TIMEOUT_MS)
        {
            timed_out.push_back(it->first);
            it = locks.erase(it);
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

static constexpr u32 TRADE_UI_GRACE_MS = 3000;

// Local "busy NPC" set

void xrr_npc_busy_add(u16 npc_id)    { s_level->busy_npcs.insert(npc_id); }
void xrr_npc_busy_remove(u16 npc_id) { s_level->busy_npcs.erase(npc_id); }
bool xrr_npc_is_busy(u16 npc_id)     { return s_level->busy_npcs.count(npc_id) > 0; }

// Per-NPC capability sync (NPC_FLAGS)

void xrr_npc_flags_set(XrrHost& host, u16 npc_id, bool talkable, bool trader)
{
    xr_map<u16, u8>& npc_flags = s_host_level->npc_flags;
    const u8 flags = u8((talkable ? XRR_NPC_TALKABLE : 0) | (trader ? XRR_NPC_TRADER : 0));
    auto it = npc_flags.find(npc_id);
    if (it != npc_flags.end() && it->second == flags) return;
    npc_flags[npc_id] = flags;

    XrrWriter writer;
    writer.w_u32(npc_id);
    writer.w_u8(flags);
    host.net.send_rpc_all(XrrMsgType::NPC_FLAGS, writer.buf);
}

u8 xrr_npc_flags_get(u16 npc_id)
{
    // Default talkable (vanilla's EnableTalk), trader clear: a fresh online is
    // written before its binder runs xr_logic, so the flip channel raises the bit.
    const xr_map<u16, u8>& npc_flags = s_host_level->npc_flags;
    auto it = npc_flags.find(npc_id);
    return it == npc_flags.end() ? u8(XRR_NPC_TALKABLE) : it->second;
}

void xrr_npc_flags_forget(u16 npc_id)          { s_host_level->npc_flags.erase(npc_id); }
void xrr_npc_flags_apply(u16 npc_id, u8 flags) { s_peer_level->npc_flags[npc_id] = flags; }

bool xrr_npc_is_trader(XrrPeer&, u16 npc_id)
{
    // The flags map is never erased per entity, so without the mirror guard a
    // recycled id would read back its old mirror's byte.
    if (!xrr_is_npc_mirror(Level().Objects.net_Find(npc_id))) return false;

    const xr_map<u16, u8>& npc_flags = s_peer_level->npc_flags;
    auto it = npc_flags.find(npc_id);
    return it != npc_flags.end() && (it->second & XRR_NPC_TRADER) != 0;
}

// Hint only: the flag is computed against the nearest proxy, so it can be wrong
// for another peer; gating the F-press on it would silently block that peer.
bool xrr_npc_talk_allowed(u16 npc_id)
{
    if (!xrr_peer()) return true;
    CObject* obj = Level().Objects.net_Find(npc_id);
    if (!xrr_is_npc_mirror(obj)) return true;

    const xr_map<u16, u8>& npc_flags = s_peer_level->npc_flags;
    auto it = npc_flags.find(npc_id);
    if (it != npc_flags.end() && (it->second & XRR_NPC_TALKABLE) == 0) return false;

    CEntityAlive* npc = smart_cast<CEntityAlive*>(obj);
    CEntityAlive* me  = smart_cast<CEntityAlive*>(Level().CurrentEntity());
    if (npc && me && npc->is_relation_enemy(me)) return false;

    return true;
}

void xrr_host_forget_trade_lock(u16 npc_id)
{
    if (s_host_level->trade_lock_npc == npc_id) s_host_level->trade_lock_npc = u16(-1);
}

void xrr_peer_forget_lock(u32 npc_host_id)
{
    const u32 pending_npc = s_peer_level->pending.npc_id;
    if (pending_npc == 0 || pending_npc != npc_host_id) return;
    Msg("[xrRazom] peer_forget_lock: host unlocked npc=%u — dropping our claim", npc_host_id);
    xrr_clear_pending_npc_lock();
    xrr_trade_clear_stock_pending();
}

// Peer-side pending lock

u32  xrr_pending_npc_lock_host_id()  { return s_peer_level->pending.npc_id; }
XrrLockPurpose xrr_pending_npc_lock_purpose() { return s_peer_level->pending.purpose; }
void xrr_clear_pending_npc_lock()     { s_peer_level->pending = {}; }

static void request_npc_lock(XrrPeer& peer, u16 npc_id, XrrLockPurpose purpose = XRR_LOCK_TALK)
{
    Msg("[xrRazom] request_npc_lock: id=%u for=%s (mirror=%s)", npc_id,
        purpose == XRR_LOCK_TRADE ? "trade" : "talk",
        xrr_is_npc_mirror(Level().Objects.net_Find(npc_id)) ? "yes" : "no");

    s_peer_level->pending.npc_id  = npc_id;
    s_peer_level->pending.purpose = purpose;

    XrrWriter writer;
    writer.w_u16(npc_id);
    writer.w_u8(static_cast<u8>(purpose));
    peer.net.send_to_host_reliable(XrrMsgType::NPC_LOCK, writer.buf);
}

static void host_send_npc_unlock(XrrHost& host, u32 npc_host_id)
{
    XrrWriter writer;
    writer.w_u32(npc_host_id);
    host.net.send_rpc_all(XrrMsgType::NPC_UNLOCK, writer.buf);
}

static void peer_send_npc_unlock(XrrPeer& peer, u32 npc_host_id)
{
    XrrWriter writer;
    writer.w_u32(npc_host_id);
    peer.net.send_to_host_reliable(XrrMsgType::NPC_UNLOCK, writer.buf);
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
    if (s_host_level->trade_lock_npc == npc_id) s_host_level->trade_lock_npc = u16(-1);
    xrr_npc_lock_release(npc_id);
    xrr_npc_busy_remove(npc_id);
    host_send_npc_unlock(host, static_cast<u32>(npc_id));
}

static void peer_on_talk_dialog_closed(XrrPeer& peer)
{
    // A trade-purpose lock is not this dialog's to give up: the peer can be
    // mid-remote-trade while an unrelated NPC-initiated talk window closes.
    const PeerPendingNpcLock& pending = s_peer_level->pending;
    if (pending.npc_id == 0 || pending.purpose != XRR_LOCK_TALK) return;

    peer_send_npc_unlock(peer, pending.npc_id);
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

    const u32 pending = s_peer_level->pending.npc_id;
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
    const u32 pending_npc = s_peer_level->pending.npc_id;
    if (pending_npc != 0)
    {
        xrr_send_npc_unlock(pending_npc);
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
    s_host_level->trade_lock_npc = npc_id;
    return false;
}

static bool peer_acquire_trade_lock(XrrPeer& peer, u16 npc_id)
{
    // The pending entry doubles as "held": the dialog already has the lock, or
    // this is the grant re-entering through StartTrade.
    const u32 pending_npc = s_peer_level->pending.npc_id;
    if (pending_npc != 0 && pending_npc == npc_id) return false;

    if (pending_npc != 0)
    {
        peer_send_npc_unlock(peer, pending_npc);
        xrr_clear_pending_npc_lock();
    }
    request_npc_lock(peer, npc_id, XRR_LOCK_TRADE);
    return true;   // grant re-enters via xrr_trade_open_after_lock
}

bool xrr_trade_acquire_lock(u16 npc_id)
{
    if (XrrHost* host = xrr_host()) return host_acquire_trade_lock(*host, npc_id);
    if (XrrPeer* peer = xrr_peer()) return peer_acquire_trade_lock(*peer, npc_id);
    return false;
}

static void host_release_trade_lock(XrrHost& host, const char* why)
{
    const u16 npc = s_host_level->trade_lock_npc;
    s_host_level->trade_lock_npc = u16(-1);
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
    const u32 pending_npc = s_peer_level->pending.npc_id;
    Msg("[xrRazom] trade lock released (%s): peer, npc=%u", why, pending_npc);
    peer_send_npc_unlock(peer, pending_npc);
    xrr_clear_pending_npc_lock();

    // A deferred stock response must not pop the window open after the player left.
    xrr_trade_clear_stock_pending();
}

// Taking the lock is the grant on the host; a peer holds only once granted.
static bool host_holds_trade_lock(XrrHost&)
{
    return s_host_level->trade_lock_npc != u16(-1);
}

static bool peer_holds_trade_lock(XrrPeer&)
{
    const PeerPendingNpcLock& pending = s_peer_level->pending;
    return pending.npc_id != 0 && pending.purpose == XRR_LOCK_TRADE && pending.trade_granted;
}

void xrr_trade_lock_granted() { s_peer_level->pending.trade_granted = true; }

void xrr_trade_ui_opened() { s_level->trade_ui_open = true; }

void xrr_on_trade_ui_closed()
{
    const bool was_open = s_level->trade_ui_open;
    s_level->trade_ui_open = false;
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
    u32& deadline = s_level->trade_watchdog_deadline;
    if (deadline == 0)
    {
        deadline = Device.dwTimeGlobal + TRADE_UI_GRACE_MS;
        return false;
    }
    if (Device.dwTimeGlobal < deadline) return false;

    deadline = 0;
    return true;
}

void xrr_host_trade_lock_tick(XrrHost& host)
{
    if (s_level->trade_ui_open || !host_holds_trade_lock(host)) { s_level->trade_watchdog_deadline = 0; return; }

    if (!trade_watchdog_expired()) return;
    host_release_trade_lock(host, "no trade window appeared");
}

void xrr_peer_trade_lock_tick(XrrPeer& peer)
{
    if (s_level->trade_ui_open || !peer_holds_trade_lock(peer)) { s_level->trade_watchdog_deadline = 0; return; }

    // A trade open is still on its way — the lock is doing its job.
    const u16 npc = static_cast<u16>(s_peer_level->pending.npc_id);
    if (xrr_trade_stock_pending_npc() == npc || xrr_trade_deferred_open_npc() == npc)
    {
        s_level->trade_watchdog_deadline = 0;
        return;
    }

    if (!trade_watchdog_expired()) return;
    peer_release_trade_lock(peer, "no trade window appeared");
}
