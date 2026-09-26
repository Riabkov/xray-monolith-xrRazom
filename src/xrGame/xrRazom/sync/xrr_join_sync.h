#pragma once
#include <steam/steamnetworkingtypes.h>
// Needs xrCore.h already in the TU: xrr_buf.h is not self-contained.
#include "../core/xrr_section_placement.h"

struct lua_State;

// Host-side join-time bulk sync: each function sends current host state to conn.
namespace XrrJoinSync
{
    // Where a peer may anchor an off-level story target it cannot mirror. Empty
    // when the target has no CSE.
    XrrSectionPlacement task_shadow_of(u32 target_id);

    // Must run before every sweep whose adopts need the ids it frees.
    void static_live_set(HSteamNetConnection conn, u64 netid);

    void info_portions(HSteamNetConnection conn, u64 netid);
    void actor_pstor  (HSteamNetConnection conn, u64 netid, lua_State* L);
    void tasks        (HSteamNetConnection conn, u64 netid, lua_State* L);
    void difficulty    (HSteamNetConnection conn, u64 netid, lua_State* L);
    void emission     (HSteamNetConnection conn, u64 netid, lua_State* L);
    void time_sync    (HSteamNetConnection conn, u64 netid);
    void weather_sync (HSteamNetConnection conn, u64 netid);
    void role_markers (HSteamNetConnection conn, u64 netid, lua_State* L);
    void stash_spots  (HSteamNetConnection conn, u64 netid, lua_State* L);
    void interactables(HSteamNetConnection conn, u64 netid, lua_State* L);
    void anomaly_zones(HSteamNetConnection conn, u64 netid, lua_State* L);
    void containers         (HSteamNetConnection conn, u64 netid);
    void traders            (HSteamNetConnection conn, u64 netid);
    void world_items        (HSteamNetConnection conn, u64 netid);
    void explosives_auth    (HSteamNetConnection conn, u64 netid);
    void helis              (HSteamNetConnection conn, u64 netid);
    void artifact_paths     (HSteamNetConnection conn, u64 netid, lua_State* L);
    void destroyed_objects  (HSteamNetConnection conn, u64 netid);
    void physics_objects    (HSteamNetConnection conn, u64 netid);
    void telekinesis_objects(HSteamNetConnection conn, u64 netid);
    void torrid_zones       (HSteamNetConnection conn, u64 netid);
    void zone_states        (HSteamNetConnection conn, u64 netid);
    void achievements       (HSteamNetConnection conn, u64 netid, lua_State* L);
    void routes             (HSteamNetConnection conn, u64 netid, lua_State* L);
    void encyclopedia       (HSteamNetConnection conn, u64 netid, lua_State* L);

    // A squad target resolves to its commander: the mirror registry never indexes
    // group ids. Other targets pass through.
    u32 resolve_task_marker_anchor(u32 target_id);

    // A task in Lua _G.xrr_local_tasks never leaves the machine that gave it. The
    // wire senders consult this themselves. Safe before the registry exists.
    bool xrr_task_is_local(pcstr task_id);
}

// Sent right behind LOAD_LEVEL; the peer holds it and replays it ahead of every
// actor_on_first_update reader. Needs a live host actor: a caller without one
// marks the group owed instead.
void xrr_send_actor_snapshot(HSteamNetConnection conn, u64 netid, lua_State* L);
