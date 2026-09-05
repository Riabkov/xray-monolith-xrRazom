#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
class  XrrWriter;

// Host-side join-time bulk sync.
// Called by XrrPlayerManager::sync_join_all after the connection is resolved.
// Each function reads current host game state and sends one packet to conn.
namespace XrrJoinSync
{
    // Dead-statics reconciliation — MUST run before every sweep whose adopts
    // need the freed ids (entities, containers, stash, world items/objects):
    // first Phase B emit.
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

    // Writes shadow-spawn metadata for a task target into the provided writer:
    //   str section, f32 x, f32 y, f32 z, u32 lvid, u16 gvid
    // Empty section + zeros indicates "no shadow possible". Used by both the
    // join bulk (xrr_join_sync.cpp tasks()) and the runtime TASK_UPDATE delta
    // (xrr_rpc_pda.cpp xrr_pda_send_task_update) so peer's OnJoinTask /
    // OnPlayerTask can spawn an offline anchor for off-level story NPCs that
    // can't exist on peer due to suppressed smart-terrain respawns.
    void write_task_shadow_meta(XrrWriter& w, u32 target_id);

    // Maps a task target id to a peer-mirrorable anchor id. A target that is an
    // online_offline_group (squad) can't anchor a peer map spot: the mirror
    // registry indexes individual NPCs, never group ids, so the squad id never
    // resolves to a mirror and the marker falls back to shadow-spawning the
    // whole squad section (wrong granularity, stale). Resolve the squad to its
    // commander (lowest-id live member — the same anchor warfare faction spots
    // use) so the peer binds the marker to the already-mirrored member when the
    // squad is online, or shadow-spawns a single creature when offline. Non-
    // squad targets (NPCs, items) pass through unchanged. Host-side only.
    u32 resolve_task_marker_anchor(u32 target_id);

    // True when the task id is listed in the Lua _G.xrr_local_tasks registry — a
    // personal task that must never leave the machine that gave it (a map
    // annotation implemented as a task; see xrr_patch_paw.script). Consulted by
    // the wire senders themselves rather than by their callers, so no current or
    // future egress can forget it. Safe before the registry exists.
    bool xrr_task_is_local(pcstr task_id);
}

// Host: the actor-scoped snapshot group — info portions, host-owned pstor
// essentials, the peer's own bucket, its m_data blob, then the SNAPSHOT_END
// sentinel. Sent immediately behind LOAD_LEVEL so it reaches the peer while it
// is still building its world, where the peer holds it and replays it at the
// gate flip, ahead of every actor_on_first_update reader
// (docs/plans/xrr_actor_state_before_first_update.md). Requires a live host
// actor: actor_pstor collects through Lua db.actor and ships nothing without it,
// so the one caller that has none (the save-load bundle, flushed from the
// alife-load seam) marks the group owed and handle_client_ready pays it instead.
void xrr_send_actor_snapshot(HSteamNetConnection conn, u64 netid, lua_State* L);
