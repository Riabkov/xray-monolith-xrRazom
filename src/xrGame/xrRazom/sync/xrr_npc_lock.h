#pragma once
#include <steam/steam_api_common.h>
#include <steam/isteamnetworkingsockets.h>
#include "xrCore/_stl_extensions.h"

// NPC interaction lock: one player at a time talks or trades with an NPC; the
// host arbitrates.

bool xrr_npc_lock_try(u32 npc_host_id, HSteamNetConnection holder);
void xrr_npc_lock_release(u32 npc_host_id);
// Returns the freed ids so the caller can finish the unlock for a peer that
// dropped without sending NPC_UNLOCK.
xr_vector<u32> xrr_npc_lock_release_all(HSteamNetConnection holder);
bool xrr_npc_lock_is_held(u32 npc_host_id);
bool xrr_npc_lock_is_held_by(u32 npc_host_id, HSteamNetConnection holder);

// Host: drops the lock, clears busy and broadcasts NPC_UNLOCK, for a holder
// that can no longer send the unlock itself.
void xrr_host_force_unlock_npc(u32 npc_host_id);

// Every frame: auto-releases stale locks.
void xrr_npc_lock_tick();

void xrr_npc_lock_clear();

// What the holder opened the lock FOR: a dialog's lock must outlive a trade
// window nested inside it (closing trade mid-conversation leaves you still talking).
enum XrrLockPurpose : u8 { XRR_LOCK_TALK, XRR_LOCK_TRADE };

// Peer-side pending lock state
// The peer has one interaction at a time, so "pending" doubles as "held": the
// entry survives the grant and is what the unlock later names.

void xrr_request_npc_lock(u16 local_npc_id, XrrLockPurpose purpose = XRR_LOCK_TALK);
void xrr_send_npc_unlock(u32 npc_host_id);
u32  xrr_pending_npc_lock_host_id();
u16  xrr_pending_npc_lock_local_id();
XrrLockPurpose xrr_pending_npc_lock_purpose();
void xrr_clear_pending_npc_lock();

// NPCs locked on THIS machine: a record Anomaly scripts re-enabling talk cannot undo.

void xrr_npc_busy_add(u16 local_id);
void xrr_npc_busy_remove(u16 local_id);
bool xrr_npc_is_busy(u16 local_id);

// NPC_FLAGS: host-computed facts a mirror cannot derive, because the schemes
// producing them never run on it.
enum XrrNpcFlag : u8
{
    XRR_NPC_TALKABLE = 1 << 0,   // xr_meet `use` vs the nearest peer proxy
    XRR_NPC_TRADER   = 1 << 1,   // the NPC's logic section has a `trade` line
};

void xrr_npc_flags_set(u16 npc_id, bool talkable, bool trader);  // host: Lua-fed, sends on change
u8   xrr_npc_flags_get(u16 npc_id);                 // host: snapshot writers (default: talkable)
void xrr_npc_flags_forget(u16 npc_id);              // host: entity released (NOT offlined — flags outlive that)
void xrr_npc_flags_apply(u16 npc_id, u8 flags);     // peer: inbound edge / spawn entry
bool xrr_npc_is_trader(u16 local_id);

// Trade takes the same lock without a dialog, at CUIGameSP::StartTrade.

// True = do NOT open the trade window: a lock request is in flight (its grant
// re-enters the open), or the NPC is taken by someone else.
bool xrr_trade_acquire_lock(u16 npc_local_id);

// Close releases only a lock this machine took FOR the trade and whose window
// actually opened.
void xrr_trade_ui_opened();
void xrr_on_trade_ui_closed();

// Peer: arms the watchdog below; before the grant the host holds nothing for us.
void xrr_trade_lock_granted();

// Every frame: reclaims a trade lock whose window neither opened nor is coming;
// Anomaly's Lua trade window can be vetoed without ever appearing.
void xrr_trade_lock_tick();

// Host: forget a trade lock we no longer hold (the timeout force-released it),
// so the eventual window close cannot release whoever inherited the NPC.
void xrr_host_forget_trade_lock(u16 npc_id);

// Peer: the host unlocked this NPC. The peer has no lock timeout of its own, so a
// stale claim would refuse every further F-press on it.
void xrr_peer_forget_lock(u32 npc_host_id);
