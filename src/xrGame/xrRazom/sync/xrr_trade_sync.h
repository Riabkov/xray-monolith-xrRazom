#pragma once
#include <steam/steam_api_common.h>
#include <steam/isteamnetworkingsockets.h>
#include "xrCore/_stl_extensions.h"

struct XrrReader;
struct XrrItemSnapshot;
struct XrrHost;

// Outbound sends (peer → host)

void xrr_send_trader_buy(u32 npc_host_id, const XrrItemSnapshot& snap);

// Peer: the host's trader is ready. Applies its trade profile and money, and opens
// the trade window this machine asked for.
void xrr_trader_ready_arrived(u16 npc_id, u32 money, const char* cfg, size_t cfg_len);

// Deferred trade UI open

void xrr_schedule_trade_open(u16 npc_id);

void xrr_trade_open_after_lock(u16 npc_id);

void xrr_tick_trade_open();

// Host-side transaction processing

// buyer_avatar_id u16(-1) = the avatar has not materialised yet.
void xrr_host_process_buy(XrrHost& host, u32 npc_host_id, const XrrItemSnapshot& snap,
                          HSteamNetConnection buyer, u16 buyer_avatar_id = u16(-1));

void xrr_host_process_sell(XrrHost& host, u32 npc_host_id, const XrrItemSnapshot& snap,
                           HSteamNetConnection seller, u16 seller_avatar_id = u16(-1));

// Trade transfer notification

void xrr_notify_trade_transfer(u16 from_id, u16 to_id, u16 item_id);

// The actor's OnItemDrop fires during a trader transfer; a DROP intent for it
// would spawn a ground ghost under the seller.
bool xrr_is_trade_transfer(u16 item_id);

// Open-pending flag for StartTrade re-entry

bool xrr_trade_is_open_pending();
bool xrr_trade_is_synced(u32 host_id);

// u16(-1) = none. Keyed on the id: the lock can be re-pointed mid-request, and a
// reply for NPC B must not consume the open asked for NPC A.
u16  xrr_trade_stock_pending_npc();
void xrr_trade_clear_stock_pending();

u16  xrr_trade_deferred_open_npc();

// Cleanup
void xrr_trade_sync_clear();
