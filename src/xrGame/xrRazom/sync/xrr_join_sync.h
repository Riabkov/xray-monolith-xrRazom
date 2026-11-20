#pragma once
#include <steam/steamnetworkingtypes.h>
// Needs xrCore.h already in the TU: xrr_buf.h is not self-contained.
#include "../core/xrr_section_placement.h"

struct lua_State;
class CObjectAnimator;

// Host-side join-time bulk sync: each function sends current host state to conn.
namespace XrrJoinSync
{
    // Where a peer may anchor an off-level story target it cannot mirror. Empty
    // when the target has no CSE.
    XrrSectionPlacement task_shadow_of(u32 target_id);

    void info_portions(HSteamNetConnection conn, u64 netid);
    void actor_pstor  (HSteamNetConnection conn, u64 netid, lua_State* L);
    void tasks        (HSteamNetConnection conn, u64 netid, lua_State* L);
    void difficulty    (HSteamNetConnection conn, u64 netid, lua_State* L);
    void emission     (HSteamNetConnection conn, u64 netid, lua_State* L);
    void time_sync    (HSteamNetConnection conn, u64 netid);
    void weather_sync (HSteamNetConnection conn, u64 netid);
    void role_markers (HSteamNetConnection conn, u64 netid);
    void stash_spots  (HSteamNetConnection conn, u64 netid);
    void interactables(HSteamNetConnection conn, u64 netid, lua_State* L);
    // The avatars' carried items: the world rows hold no player inventory.
    void player_items       (HSteamNetConnection conn, u64 netid);
    void artifact_paths     (HSteamNetConnection conn, u64 netid, lua_State* L);
    void destroyed_objects  (HSteamNetConnection conn, u64 netid);
    void telekinesis_objects(HSteamNetConnection conn, u64 netid);
    void torrid_zones       (HSteamNetConnection conn, u64 netid);
    // Loop phase t moved by shift_ms of real time, either sign, wrapped into the loop.
    float torrid_phase_shifted(CObjectAnimator* anim, float anim_time, s32 shift_ms);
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
