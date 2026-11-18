#pragma once

#include "xrCore/_stl_extensions.h"
#include <steam/steam_api_common.h>
#include <steam/isteamnetworkingsockets.h>

struct XrrItemSnapshot;
struct XrrHost;
struct XrrPeer;
struct lua_State;
enum   XrrIntentContKind : u8;

// ITEM_INTENT's container ops: the peer routes and sends them (TAKE batched per
// frame), the host resolves each by id and applies it.

// True while item_id carries a suppression mark (2 s).
bool xrr_is_container_transfer(u16 item_id);

// Both sides, every frame.
void xrr_tick_container_suppression();

// Routing
// Contended earns no restate (the winner's fact already reached the loser), nor
// does Dead (its destroy fact is on the way).
enum class XrrItemResolve : u8
{
    Resolved,
    NoEntity,    // the id names nothing here (divergence)
    Collision,   // the id is a different section here (divergence)
    Contended,   // right item, wrong place — someone else's intent moved it
    Dead,        // resolves but the client object is dying
};

// The sender's copy is wrong, not merely late: answer it with the item's truth.
inline bool xrr_item_resolve_diverged(XrrItemResolve c)
{
    return c == XrrItemResolve::NoEntity || c == XrrItemResolve::Collision;
}

// Host: item_id if it is held by cont_id (a container, or a trader for the buy)
// and alive; u16(-1) otherwise, with the reason in out_cause.
u16 xrr_held_item_by_id(u16 cont_id, u16 item_id, const char* section,
                        const char* channel, bool report_contention = true,
                        XrrItemResolve* out_cause = nullptr);

// Peer, every frame: sends the queued TAKEs, one message per container.
void xrr_tick_intent_takes(XrrPeer& peer);

// Peer, every frame: PUTs the chain-window creates that landed in a box or corpse.
void xrr_tick_window_creates(XrrPeer& peer);

// Session end: the marks and queues hold the ending world's item ids.
void xrr_container_intent_session_reset();

// Host: a resolve failure refuses; nothing is destroyed.
void xrr_apply_container_take(XrrHost& host, u16 cont_id,
                              const xr_vector<std::pair<u16, xr_string>>& items,
                              u16 taker_avatar_id, u32 sender_conn);

// Host: moves the item out of taker_avatar_id into the container. The sender
// already moved its own copy, so the facts exclude it.
void xrr_apply_container_put(XrrHost& host, u16 cont_id,
                             const XrrItemSnapshot& snap,
                             u16 taker_avatar_id = u16(-1),
                             u32 sender_conn = 0);

// Container addon detach (ITEM_INTENT DETACH_ADDON)
// Not local on a peer: the addon and swap-clone spawns need the alife it lacks.

// Peer → host. typ: 0=scope, 1=sil, 2=gl.
void xrr_send_container_detach_addon(u16 cont_id, u16 wpn_id, u8 typ);

// Host: runs vanilla's detach through _G.xrr_host_on_container_detach.
void xrr_host_container_detach_addon(XrrHost& host, lua_State* L, HSteamNetConnection sender,
                                     XrrIntentContKind kind, u16 cont_id,
                                     u8 typ, const XrrItemSnapshot& snap);

// Container-held field report (ITEM_INTENT CONTAINER_MUTATE)
// Peer → host: report fields the peer already wrote on a box/corpse item. Does
// nothing for a live NPC's item: only the host writes those.
void xrr_send_container_mutate(u16 cont_id, u16 item_id, u16 mask);

// Container weapon unload (ITEM_INTENT UNLOAD)
// Not local on a peer: CWeapon::SpawnAmmo would spawn rounds the host never has.

// Peer → host. Nothing changes locally until the result arrives as facts.
void xrr_send_container_unload(u16 cont_id, u16 wpn_id);

// Host: unloads into the container; kind GROUND discards the rounds.
void xrr_host_container_unload(XrrHost& host, HSteamNetConnection sender, XrrIntentContKind kind,
                               u16 cont_id, const XrrItemSnapshot& snap);

// Container-item disassembly (ITEM_INTENT DISASSEMBLE)
// Not local on a peer: the parts spawns need the alife it lacks.

// Peer → host. tool_section names the tool to find in the sender's avatar. The
// item stays in flight until its ITEM_REMOVE.
void xrr_send_container_disassemble(u16 cont_id, u16 item_id,
                                    pcstr tool_section);

// Host: runs vanilla's per-class disassembly through
// _G.xrr_host_on_container_disassemble; the parts go into the container.
void xrr_host_container_disassemble(XrrHost& host, lua_State* L, HSteamNetConnection sender,
                                    XrrIntentContKind kind, u16 cont_id, u16 item_id,
                                    pcstr section, pcstr tool_section,
                                    u16 avatar_id);
