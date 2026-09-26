#pragma once

#include "xrCore/_stl_extensions.h"
#include "xrCore/_vector3d.h"
#include <steam/steam_api_common.h>
#include <steam/isteamnetworkingsockets.h>

struct XrrReader;
struct XrrItemSnapshot;
struct lua_State;

// One slot per id: the latest schedule wins.
void xrr_schedule_container_refresh(u16 box_id, u32 delay_ms = 400);

void xrr_tick_container_refresh();

// Dropped if a different section wears item_id by the time it comes online.
// container_id counts as present to a concurrent reconcile.
void xrr_tick_pending_item_props();
void xrr_defer_item_props(u16 item_id, XrrItemSnapshot snap, u16 container_id = u16(-1),
                          u32 deadline_ms = 2000);

// The kind fixes the census scope, the release scope and the owner tail at once.
enum class XrrSnapKind : u8
{
    Box    = 0,
    Corpse = 1,
    Npc    = 2,   // live CInventoryOwner (trader stock / join NPC inventory)
};

// CONTAINER_SNAPSHOT wire flag bits (the u8 flags byte, per chunk).
constexpr u8 XRR_SNAP_FINAL      = 0x01;  // last chunk — reconcile runs now
constexpr u8 XRR_SNAP_SOLICITED  = 0x02;  // answer to CONTAINER_OPEN (peer latches synced TTL)
constexpr u8 XRR_SNAP_CORRECTIVE = 0x04;  // bypasses the peer's Npc reconcile cooldown
constexpr u8 XRR_SNAP_TREASURE   = 0x08;  // Box only: fires "Stash found" on first take
// Npc only, on ruck-scope (trade stock) sends: applied at once, whereas a full-list
// set always queues for the settle window the weapon arm waits on.
constexpr u8 XRR_SNAP_STOCK      = 0x10;

// Destructive: releases every in-scope id absent from host_items — never call
// with a partial set. out_spawned gets ids spawned here, still in flight on return.
void xrr_reconcile_set(XrrSnapKind kind, u16 local_id,
                       xr_vector<XrrItemSnapshot>& host_items, u32 money,
                       xr_vector<u16>* out_spawned = nullptr);

// Outbound sends

// kind: 0 = box, 1 = corpse.
void xrr_request_container_contents(u16 id, u8 kind = 0);

// flags takes SOLICITED / CORRECTIVE; the rest are stamped here.
// npc_full_list (Npc): m_all, not the ruck.
void xrr_send_container_snapshot(HSteamNetConnection peer_conn, XrrSnapKind kind,
                                 u16 id, u8 flags = 0, bool npc_full_list = false);

void xrr_broadcast_container_snapshot(u16 id, XrrSnapKind kind, bool npc_full_list = false);

void xrr_receive_container_snapshot(lua_State* L, XrrReader& rd);

// Deferred box send (host-side)
// poll (treasure): send once the box has items past pending_new's baseline.
void xrr_schedule_deferred_box_send(HSteamNetConnection peer_conn, u16 box_id,
                                    bool solicited = false,
                                    u8 kind = 0, bool poll = false,
                                    u32 pending_new = 0);
void xrr_tick_deferred_box_send();

// Deferred corpse broadcast (host-side)
void xrr_schedule_corpse_broadcast(u16 npc_id);
void xrr_tick_deferred_corpse_broadcast();

// Deferred runtime-NPC inventory broadcast (host-side)
// Broadcasts once the NPC's loadout has materialised.
void xrr_schedule_npc_snapshot(u16 npc_id);
void xrr_tick_deferred_npc_snapshots();

// Synced-container tracking (peer-side)

void xrr_mark_container_synced(u16 box_id);
bool xrr_is_container_synced(u16 box_id);
void xrr_clear_synced_containers();
