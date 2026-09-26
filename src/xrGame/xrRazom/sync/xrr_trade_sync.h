#pragma once
#include <steam/steam_api_common.h>
#include <steam/isteamnetworkingsockets.h>
#include "xrCore/_stl_extensions.h"

struct XrrReader;
struct XrrItemSnapshot;

// Outbound sends (peer → host)

void xrr_request_trader_stock(u16 local_npc_id);
void xrr_send_trader_buy(u32 npc_host_id, const XrrItemSnapshot& snap);
void xrr_send_trader_sell(u32 npc_host_id, const XrrItemSnapshot& snap);

// Npc-kind snapshot arrival (peer side)

// stock=false (join full-list) always queues, never applies inline.
void xrr_npc_snapshot_arrived(u32 host_id,
                              xr_vector<XrrItemSnapshot>&& items,
                              u32 money, const char* cfg, size_t cfg_len,
                              bool corrective, bool stock);

void xrr_apply_npc_snapshot(u16 local_id, u32 host_id,
                            xr_vector<XrrItemSnapshot>& items,
                            u32 money, const char* cfg, size_t cfg_len,
                            bool stock);

void xrr_trade_note_stock_recipient(u16 npc_id, HSteamNetConnection peer);

// Deferred trade UI open

void xrr_schedule_trade_open(u16 local_npc_id);

void xrr_trade_open_after_lock(u16 local_npc_id);

void xrr_tick_trade_open();

// Host-side transaction processing

// buyer_avatar_id u16(-1) = the avatar has not materialised yet.
void xrr_host_process_buy(u32 npc_host_id, const XrrItemSnapshot& snap,
                          HSteamNetConnection buyer, u16 buyer_avatar_id = u16(-1));

void xrr_host_process_sell(u32 npc_host_id, const XrrItemSnapshot& snap,
                           HSteamNetConnection seller, u16 seller_avatar_id = u16(-1));

// Trade transfer notification

void xrr_notify_trade_transfer(u16 from_id, u16 to_id, u16 item_id);

// The actor's OnItemDrop fires during a trader transfer; a DROP intent for it
// would spawn a ground ghost under the seller.
bool xrr_is_trade_transfer(u16 item_id);

// Open-pending flag for StartTrade re-entry

void xrr_trade_set_open_pending(bool v);
bool xrr_trade_is_open_pending();
bool xrr_trade_is_synced(u32 host_id);

// u16(-1) = none. Keyed on the id: the lock can be re-pointed mid-request, and a
// snapshot for NPC B must not consume the open asked for NPC A.
u16  xrr_trade_stock_pending_npc();
void xrr_trade_clear_stock_pending();

u16  xrr_trade_deferred_open_npc();

// Host: restock resync

void xrr_host_restock_schedule(u16 npc_id);

void xrr_tick_restock_diffs();

bool xrr_host_restock_pending(u16 npc_id);

void xrr_host_defer_stock_send(u16 npc_id, HSteamNetConnection requester);

// Connection handles are recycled; a stale entry would send a new peer the stock
// of a trader it never opened.
void xrr_trade_forget_peer(HSteamNetConnection conn);

// Cleanup
void xrr_trade_sync_clear();
