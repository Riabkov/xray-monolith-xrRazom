#pragma once

#include "xrCore/_stl_extensions.h"
#include "xrCore/_vector3d.h"
#include <steam/steam_api_common.h>
#include <steam/isteamnetworkingsockets.h>

struct XrrReader;
struct XrrDown;
struct XrrItemSnapshot;
struct PeerInventoryItem;
struct lua_State;
struct XrrHost;

// One slot per id: the latest schedule wins.
void xrr_schedule_container_refresh(u16 box_id, u32 delay_ms = 400);

void xrr_tick_container_refresh();

// Dropped if a different section wears item_id by the time it comes online.
// container_id is refreshed once the item has applied.
void xrr_tick_pending_item_props();
void xrr_defer_item_props(u16 item_id, XrrItemSnapshot snap, u16 container_id = u16(-1),
                          u32 deadline_ms = 2000);
// An item just placed under `holder`. Client-only fields (attached) need a client
// object: one is coming for a live holder or one queued to come online. A plain
// distance-offline holder has none, so the snapshot is baked into the item's CSE and
// the client-only fields are dropped. True = deferred.
bool xrr_defer_child_props(u16 item_id, const XrrItemSnapshot& snap, u16 holder, bool holder_live);
// A state fact for an item not online yet: the queued snapshot would undo it.
void xrr_merge_pending_item_props(u16 item_id, u16 field_mask, const PeerInventoryItem& diff);

enum class XrrSnapKind : u8
{
    Box    = 0,
    Corpse = 1,
    Npc    = 2,   // a live trader
};

// CONTAINER_READY: the host answers a CONTAINER_OPEN once the open's own creations,
// moves and releases are out. Items never ride it: rows and item facts carry them.
// u8 kind, u8 flags, u32 id, then u32 money (Corpse, Npc), then str cfg (Npc).
constexpr u8 XRR_READY_TREASURE = 0x01;  // Box: fires "Stash found" on first take
constexpr u8 XRR_READY_NONEMPTY = 0x02;  // Box: the host's box held an item at send time

// Outbound sends

void xrr_send_container_ready(HSteamNetConnection peer_conn, XrrSnapKind kind, u16 id);

void xrr_receive_container_ready(XrrDown& c);

// Deferred box / corpse reply (host-side): waits for the open's creations to go
// out. poll (treasure): also for the box to grow past pending_new's baseline.
void xrr_schedule_deferred_box_send(HSteamNetConnection peer_conn, u16 box_id,
                                    u8 kind = 0, bool poll = false,
                                    u32 pending_new = 0);
void xrr_tick_deferred_box_send();

// Deferred trader reply (host-side): sent once the trader's inventory converges.
void xrr_schedule_trader_ready(u16 npc_id, HSteamNetConnection requester);
void xrr_tick_deferred_trader_ready(XrrHost& host);

// No creation still queued for the NPC, and its client inventory lists exactly
// its server-side item children. offender: the first item that disagrees,
// 0xFFFF when a queued creation is the reason.
bool xrr_npc_inventory_converged(u16 npc_id, u16* offender = nullptr);

// Synced-container tracking (peer-side)

void xrr_mark_container_synced(u16 box_id);
bool xrr_is_container_synced(u16 box_id);
void xrr_clear_synced_containers();

// Peer: the container or trader whose panel this machine opened last. An item that
// comes online inside it refreshes that panel.
void xrr_note_open_partner(u16 id);
void xrr_refresh_open_partner_on_arrival(u16 item_id);
