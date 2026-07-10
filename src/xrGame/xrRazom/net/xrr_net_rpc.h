#pragma once
#include <mutex>
#include <queue>
#include <vector>
// xrr_transport.h pulls in steam_api_common.h + isteamnetworkingsockets.h and
// provides our runtime-dispatching SteamNetworkingSockets() forwarder (the plain
// name is unclaimed by Valve's headers when both STEAMAPI and STANDALONELIB
// macros are defined, which is the xrRazom build mode).
#include "xrr_transport.h"

struct lua_State;

// Wire message type (1 byte, prepended by XrrRpcDispatcher::send_*).  Values are
// an internal contract between this build's writers and readers only — never
// persisted, never seen by Lua (dispatch routes to named OnXxx callbacks).  They
// were regrouped + renumbered 2026-05-28; a renumbered build cannot interop with
// an older one, which is fine since both installs are always rebuilt together.
enum class XrrMsgType : u8
{
    // --- Session & lifecycle ---
    HELLO                       = 0x00,
    SHOW_START                  = 0x01,  // initial join only: set target level + show faction UI
    LOAD_LEVEL                  = 0x02,  // level transition (no UI): reconnect or in-game zone change
    CLIENT_READY                = 0x03,
    PEER_LEVEL_REQUEST          = 0x04,  // peer → host: peer entered a level changer, request group transition
    SESSION_RESET               = 0x05,  // host → peers: session ending, clean up and disconnect
    PEER_QUICKSAVE_REQUEST      = 0x06,  // peer → host: request quicksave
    PEER_LOAD_LAST_SAVE_REQUEST = 0x07,  // peer → host: request load of most recent save
    HOST_GAME_SAVED             = 0x08,  // host → all peers: game saved notification (string name)

    // --- Join-time bulk & gates ---
    // Numeric order here is cosmetic; wire/dispatch order is set by the join-sync
    // send sequence, not by these values.
    ALIFE_ONLINE_BULK      = 0x09,  // snapshot of online stalkers/monsters on host level
    JOIN_ENTITIES_BULK     = 0x0A,  // inv boxes / corpses the host already looted
    JOIN_ACTOR_PSTOR       = 0x0B,  // actor pstor sync (full, strip list applied)
    JOIN_TASK_BULK         = 0x0C,
    JOIN_MAP_SPOTS         = 0x0D,
    JOIN_FACTION_SPOTS     = 0x0E,  // host → joining peer: bulk friendly-squad faction-spot list
    JOIN_STASH_SPOTS       = 0x0F,  // host → joining peer: bulk treasure spots with shadow meta
    JOIN_INFO_PORTIONS     = 0x10,  // host → joining peer: bulk give of all set info portions (paired with INFO_PORTION_DISABLE)
    JOIN_INTERACTABLES     = 0x11,  // host → joining peer: bulk campfire/door state
    JOIN_WORLD_ITEMS       = 0x12,  // host → joining peer: bulk of all online ground items
    JOIN_OBJECTS_AUTH      = 0x13,  // host → joining peer: full non-item world-object set (see note below)
    JOIN_DESTROYED_OBJECTS = 0x14,  // host → joining peer: bulk of already-destroyed object IDs
    JOIN_PHYS_OBJECTS      = 0x15,  // host → joining peer: displaced physics objects bulk (reliable)
    JOIN_ARTIFACT_PATHS    = 0x16,  // host → joining peer: bulk path/force data for wild artifacts
    JOIN_TORRID_ZONES      = 0x17,  // host → joining peer: torrid zone animator time sync

    // JOIN_EXPLOSIVES_AUTH — snapshot of every explosive barrel / fuelcan / gas
    // balloon ID the host currently has in its alife (online + offline, ID_Parent
    // == 0xffff).  Peer scans its own alife and releases any explosive not in this
    // set so host-destroyed/removed props don't re-online as phantoms from peer's
    // own all.spawn.  Built fresh at every join / level transition, so it survives
    // save/load on either side.
    JOIN_EXPLOSIVES_AUTH   = 0x18,

    JOIN_ACHIEVEMENTS      = 0x19,  // host → joining peer: bulk achievement unlock list (silent apply; paired with ACHIEVEMENT_EARNED)
    JOIN_ROUTES            = 0x1A,  // host → joining peer: opened_routes flag + discovered route pairs (paired with ROUTE_OPENED)
    JOIN_DIFFICULTY        = 0x1B,
    JOIN_PRE_COMPLETE      = 0x1C,  // empty: end of Phase A bulk; opens peer's first-update gate

    // JOIN_BULK_COMPLETE — sent after the full join bulk has been queued to a peer,
    // i.e. after Phase B (sync_join_all) AND the mirror-spawn snapshot (EmitJoinSyncTo
    // in OnClientReady).  Companion to JOIN_PRE_COMPLETE (which only ends Phase A).
    // The peer uses this (plus a drained mirror-spawn queue) as its "world ready"
    // signal to release the level-transition load-screen hold — see
    // XrrNetManager::world_sync_ready / xrr_should_hold_load.  Budget-exempt like
    // the other join sentinels.
    JOIN_BULK_COMPLETE     = 0x1D,  // host → peer: full join bulk delivered

    // --- World / environment ---
    TIME_SYNC              = 0x1E,
    WEATHER_SYNC           = 0x1F,
    EMISSION               = 0x20,
    EMISSION_SYNC_WITH     = 0x21,
    ANOMALY_ZONES_SYNC     = 0x22,  // host → peer(s): anomaly zone layers + dynamic anomaly states

    // --- Tasks & quests ---
    TASK_UPDATE            = 0x23,
    TASK_SYNC_WITH         = 0x24,
    FORCED_TASK            = 0x25,
    QUEST_LIST_REQUEST     = 0x26,  // peer → host: request available tasks for locked NPC
    QUEST_LIST_RESPONSE    = 0x27,  // host → peer: available + ongoing task IDs + pstor blob
    QUEST_ACCEPT           = 0x28,  // peer → host: accept a task by ID (+ chosen fetch sec/count)
    QUEST_SKIP             = 0x29,  // peer → host: decline current task offer
    QUEST_REWARD           = 0x2A,  // host → all peers: reward distribution on completion
    // 0x2B RETIRED — was QUEST_FETCH_UPDATE (peer → host fetch-item histogram).
    // The host now reads party fetch counts directly from peer_db via
    // XrrAlife():PartyItemCount(); slot left reserved so later wire values don't
    // shift. Do not reuse without a protocol bump.

    // --- Player sync ---
    PLAYER_STATE           = 0x2C,  // player position/state delta stream
    PLAYER_EQUIPPED        = 0x2D,  // player armor/weapon change event
    PLAYER_DIED            = 0x2E,  // local actor died — call Die() on proxy
    PEER_ACTOR_HIT         = 0x2F,  // peer → host: peer hit host's player-dummy (PvP/FF)
    PLAYER_GRENADE_THROW   = 0x30,  // player grenade throw event

    // PLAYER_GRENADE_LINK — after the host spawns its own grenade in response to a
    // peer-thrown PLAYER_GRENADE_THROW, the host echoes the host-assigned alife ID
    // back to the originating peer so it can record host_id ↔ peer_local_id in
    // xrr_mirror_map.  Without this, host-authoritative messages about the grenade
    // (PHYS_STATE_BULK, TELE_GRAB, ...) carry the host's id and fail to resolve on
    // the originator.  Other peers learn the host id from the relayed
    // PLAYER_GRENADE_THROW directly (no LINK needed).
    // Payload: u32 host_grenade_id, u32 peer_local_grenade_id.
    PLAYER_GRENADE_LINK    = 0x31,

    PLAYER_ITEM_DROP       = 0x32,  // player dropped an item on the ground
    PLAYER_ITEM_PICKUP     = 0x33,  // player picked up an item
    PLAYER_INVENTORY       = 0x34,  // peer → host: full inventory snapshot (recovery + on-demand)
    REQUEST_INVENTORY      = 0x35,  // host → peers: request immediate PLAYER_INVENTORY
    PLAYER_QUICKSLOTS      = 0x36,  // peer → host: consumable quickslot assignments (on change)

    // INV_ITEM_OP — per-item delta keyed by peer_item_id.  Primary PeerDb-state
    // channel for inventory changes (PLAYER_INVENTORY heartbeat demoted to
    // recovery-only).  Runs alongside PLAYER_ITEM_DROP/PICKUP, which remain the
    // world-item channel (host materializes/destroys the ground item) — this is the
    // separate PeerDb-state channel for the same drop/pickup events.
    // Payload: u8 op (0=ADD, 1=REMOVE, 2=MUTATE), u32 peer_item_id, then op-specific body.
    INV_ITEM_OP            = 0x37,

    PEER_ANIM              = 0x38,  // peer animation state (item-use / instruments)

    // PEER_PUSH — pusher detects sustained contact with an AFK proxy and sends a
    // horizontal push vector to the target.  Target accepts only if it has been AFK
    // for AFK_THRESHOLD_MS (no movement input + stationary).  Apply path is
    // AddControlVel on the target's actor capsule so walls still block —
    // displacement reaches everyone via the target's next PLAYER_STATE.
    // Routing: peer → host → peer (host consumes if target == my snetid, otherwise
    // relays to target's connection — same pattern as PEER_GIVE_ITEM).
    // Payload: u64 target_netid, f32 dx, f32 dz (unit horizontal vector).
    PEER_PUSH              = 0x39,

    // PEER_GIVE_ITEM — peer-to-peer item gift (RMB "Send To" submenu).  Source side
    // destroys the item locally then sends this message.  Host either consumes
    // locally (target == 0 || target == own snetid) or forwards unchanged to the
    // target peer's connection.  If the target peer disconnected mid-flight the
    // send_rpc_to call no-ops and the item is lost (matches drop-to-world semantics).
    // Payload: u64 sender_netid (0 = host), u64 target_netid, XrrItemSnapshot.
    PEER_GIVE_ITEM         = 0x3A,

    // --- NPC / alife sync ---
    ALIFE_ENTITY_ONLINE     = 0x3B,  // entity went online on host level → create mirror on client
    ENTITY_RELEASED         = 0x3C,  // entity TRULY released on host (corpse cleanup / scripted despawn / proxy teardown) → tear down mirror + drop uid. NOT death (NPC_DIED). Offline (keeps uid) is ENTITY_OFFLINE (0x8A). See D.1.
    ALIFE_NPC_STATE_BULK    = 0x3D,  // per-tick delta state for online stalkers/monsters
    ALIFE_NPC_SCRIPT_ANIM   = 0x3E,  // NPC play_cycle / add_animation event (sentinel flags 0xFF/0xFE/0xFD reuse it)
    ALIFE_NPC_WEAPON_CHANGE = 0x3F,  // NPC active weapon section changed
    ALIFE_NPC_INVENTORY     = 0x40,  // full inventory sync for a mirrored NPC
    GRENADE_THROW           = 0x41,  // NPC grenade throw event
    NPC_DIED                = 0x42,  // NPC died — peer ragdolls mirror via Die()
    PEER_NPC_KILLED         = 0x43,  // peer → host: peer killed an NPC (host_id), host triggers death
    PEER_NPC_HIT            = 0x44,  // peer → host: peer's actor hit a mirrored NPC
    NPC_HIT_PEER            = 0x45,  // host → peer: mirrored NPC hit the peer's player proxy

    // MONSTER_CONTROL_EDGE — one channel for every rising/falling control-state edge
    // on a mutant mirror: host detects the edge (rising edges from the per-tick
    // broadcast in xrr_ai_broadcast.cpp; falling edges from the vanilla control
    // chokepoints via engine-bridge senders), peer replays it on the mirror by
    // driving the matching vanilla CControl* so the engine's own eventAnimationEnd
    // plumbing runs the animation.  See MonsterControlEdge for the action codes and
    // which ones carry an arg byte.
    // Payload: u16 host_id, u8 action (MonsterControlEdge), u8 arg (0 if unused).
    MONSTER_CONTROL_EDGE    = 0x46,

    // STALKER_PLANNER_EDGE — reliable rising-edge signal: stalker's ObjectHandler
    // planner action state_id changed.  Drives the mirror's Layer 2 torso animation
    // override (CStalkerAnimationManager::set_mirror_planner_state) within one RTT
    // of the host transition, instead of within one bulk-broadcast tick.  Supersedes
    // the polled AI_PLANNER_STATE bit on ALIFE_NPC_STATE_BULK (kept reserved for
    // mid-version peers).
    // Payload: u16 host_id, u8 planner_state.
    STALKER_PLANNER_EDGE    = 0x47,

    MONSTER_ABILITY_EFFECT  = 0x48,  // host → peer: monster special attack effect on peer's actor
    SOUND                   = 0x49,  // NPC sound replication

    // --- NPC interaction (lock / trade / relations) ---
    NPC_LOCK              = 0x4A,  // peer → host: request exclusive dialog with NPC
    NPC_LOCK_RESULT       = 0x4B,  // host → peer: grant/deny (+ NPC pstor snapshot on grant, proto 36)
    NPC_UNLOCK            = 0x4C,  // peer → host → all: release NPC dialog lock
    TRADER_STOCK          = 0x4D,  // peer → host: request trader inventory
    TRADER_STOCK_RESP     = 0x4E,  // host → peer: full NPC inventory snapshot
    TRADER_BUY            = 0x4F,  // peer → host: peer bought item from NPC
    TRADER_SELL           = 0x50,  // peer → host: peer sold item to NPC
    TRADER_DELTA          = 0x51,  // host → all: item added/removed from trader
    RELATION_SYNC         = 0x52,  // host → peer: community goodwill + rep/rank after cascade

    // --- Map / PDA / notifications ---
    MAP_SPOT_DELTA        = 0x53,  // host → peers: real-time role/faction spot add/remove
    GAME_NEWS             = 0x54,  // host → peers: PDA notification (caption, text, texture, delay, showtime, type)
    STAT_INCREMENT        = 0x55,  // host → peer(s): increment a game_statistics counter
    RANKING_REQUEST       = 0x56,  // peer → host: request ranking list (carries actor rank)
    RANKING_RESPONSE      = 0x57,  // host → peer: top-N ranking entries (opaque Lua blob)
    PDA_INFO              = 0x58,  // host → all: NPC PDA generated info blob
    PDA_ACTION            = 0x59,  // peer → host: stash/route/rf reveal request

    // --- Containers / world items / world objects / interactables ---
    INTERACT              = 0x5A,  // door/campfire/button activate (paired with JOIN_INTERACTABLES)
    CONTAINER_REQUEST     = 0x5B,  // peer → host: request full box contents on open
    CONTAINER_CONTENTS    = 0x5C,  // host → peer: full inventory box item list
    CONTAINER_DELTA       = 0x5D,  // any → host → all: item taken/put from box or corpse
    WORLD_ITEM_SPAWN      = 0x5E,  // host → peers: ground item appeared (drop, spawn, online)
    WORLD_ITEM_REMOVE     = 0x5F,  // host → peers: ground item disappeared (pickup, destroy, offline)

    // WORLD_ITEM_LINK_LOCAL — host echoes back the host-assigned alife ID for an
    // item the dropper just sent via PLAYER_ITEM_DROP, so the dropper can record
    // host_id ↔ peer_local_id in its world-items tracking maps.  Without this,
    // host-side WORLD_ITEM_REMOVE for the dropper's item can't resolve to the
    // dropper's local entity.  Payload: u32 host_id, u32 peer_local_id.
    WORLD_ITEM_LINK_LOCAL = 0x60,

    // WORLD_OBJECT_SPAWN / _REMOVE — non-item dynamic visuals (debris, lamps,
    // generic physic props, vehicles — anything CSE_PHSkeleton-derived that isn't a
    // CSE_ALifeItem or CSE_ALifeCreatureAbstract).  Parallel to the WORLD_ITEM
    // channel; shares the host_id ↔ peer_local_id translation map in xrr_mirror_map
    // so physics sync / telekinesis / artifact sync all resolve non-item mirrors
    // transparently.  JOIN_OBJECTS_AUTH carries the chunked join-bulk reconciliation
    // for this channel (each packet: u16 count, count × {u16 id, str section};
    // count == 0 terminates — mirrors JOIN_PHYS_OBJECTS chunking).
    // Payload (SPAWN): u32 host_id, str section, str visual,
    //                  f32 px,py,pz, f32 qx,qy,qz,qw, u32 lvid, u16 gvid.
    // Payload (REMOVE): u32 host_id.
    WORLD_OBJECT_SPAWN    = 0x61,  // host → peers: non-item dynamic visual came online
    WORLD_OBJECT_REMOVE   = 0x62,  // host → peers: non-item dynamic visual destroyed/offline

    PEER_STASH_DEPLOY     = 0x63,  // peer → host: forward deploy request (backpack/tent/sleepbag); host creates alife item + spot, broadcasts STASH_ADD
    DESPAWN_REQUEST       = 0x64,

    // --- Physics / destroyable / artifact / telekinesis ---
    PHYS_STATE_BULK       = 0x65,  // host → peer: batched physics correction (unreliable, 10 Hz)
    PHYS_IMPULSE          = 0x66,  // bidirectional: physics impulse event (reliable)
    PEER_DESTROYABLE_HIT  = 0x67,  // peer → host: peer hit a destroyable/explosive/breakable object
    DESTROYABLE_DESTROY   = 0x68,  // host → all: CDestroyablePhysicsObject or CBreakableObject destroyed
    EXPLOSIVE_EXPLODE     = 0x69,  // host → all: CExplosiveItem exploded
    ARTIFACT_POS          = 0x6A,  // host → peer: periodic wild artifact position correction (unreliable, 5 Hz)
    ARTIFACT_REVEAL       = 0x6B,  // bidirectional: detector revealed an artifact
    DETECTOR_BEEP         = 0x6C,  // bidirectional: detector beeped (unreliable)
    TELE_GRAB             = 0x6D,  // host → all: physics object grabbed by telekinesis (reliable)
    TELE_RELEASE          = 0x6E,  // host → all: object released or fired (reliable)

    // --- AI helicopter sync (host-authoritative kinematic mirror) ---
    // A helicopter is a CEntity (not a creature, not a physics prop) that moves
    // kinematically while alive (shell Disable()d, MoveStep writes XFORM directly)
    // and becomes a ragdoll on death.  It's a static all.spawn object, so its alife
    // id is identical on host and peer — these messages key on that shared id
    // directly (no mirror-map translation) except HELI_SPAWN (peer-mint).
    //
    // HELI_STATE (unreliable, host→peers, ~17-20 Hz): per-tick kinematic pose +
    //   combat state.  Payload: u16 count, then per heli
    //     { u16 id, f32 px,py,pz, f32 qx,qy,qz,qw, u8 flags,
    //       [if flags&0x2: f32 enemy_x, enemy_y, enemy_z] }
    //   flags: bit0 = dead, bit1 = has_enemy, bit2 = flaming.  Peer interpolates pose at now-100ms
    //   and, when has_enemy, feeds enemy_pos into the mirror's m_enemy + runs
    //   UpdateWeapons so MGun fire-trail/tracers + rockets are produced by the
    //   heli's own code (local FX + local damage to the peer).
    HELI_STATE            = 0x6F,

    // HELI_LIFECYCLE (reliable, host→peers): authoritative state edge.  Payload:
    //   u16 id, u8 event (1=DEATH, 2=EXPLODE).  DEATH also carries f32 lin_vel{3} +
    //   f32 ang_vel{3} (ragdoll seed — informational; peer keeps using the streamed
    //   transform).  Peer replays the visual death/explosion and suppresses its own
    //   local Die/Explode triggers.
    HELI_LIFECYCLE        = 0x70,

    // PEER_HELI_HIT (reliable, peer→host): peer's actor damaged the helicopter.
    //   Mirrors PEER_DESTROYABLE_HIT.  Host applies Hit to its authoritative heli
    //   (damages it + fires eHelicopterOnHit so its ph_heli brain aggros the peer's
    //   proxy).  Payload: u64 sender_netid, u16 id, f32 power, f32 dir{3}, u16 bone,
    //   u8 hit_type, f32 impulse.
    PEER_HELI_HIT         = 0x71,

    // HELI_SPAWN (reliable, host→peer + join-bulk): mint a mirror helicopter for a
    //   host-only (runtime / warfare-simulation) heli that isn't in the peer's
    //   all.spawn.  Carries the SE fields a bare alife->spawn_item won't set
    //   (startup_animation / engine_sound) so net_Spawn doesn't hit PlayCycle("").
    //   Peer mints via spawn_item, records host_id → peer_local_id in xrr_mirror_map,
    //   and onlines it.  If the peer already has the heli (static all.spawn) it's a
    //   no-op.  Payload: u16 host_id, str section, str visual, str startup_animation,
    //   str engine_sound, f32 px,py,pz, f32 qx,qy,qz,qw, u32 lvid, u16 gvid.
    HELI_SPAWN            = 0x72,

    // HELI_REMOVE (reliable, host→peer): release the mirror helicopter.  Sent when
    //   the host's heli net_Destroys (warfare despawn).  Peer resolves host_id via
    //   the mirror map and releases the local mirror.  Payload: u16 host_id.
    HELI_REMOVE           = 0x73,

    // --- Cross-cutting deltas (mid-game; bulk counterparts live in the join section) ---

    // INFO_PORTION_DISABLE — any↔any: actor disabled an info portion; re-broadcast
    // to others.  Disable half of the give/disable pair whose give path + bulk-at-
    // join snapshot is JOIN_INFO_PORTIONS (0x10).
    INFO_PORTION_DISABLE  = 0x74,

    // ACHIEVEMENT_EARNED — any↔any mid-game single unlock delta (count=1).  Peer-
    // originator sends to host; host applies the full reward path (incl. host-only
    // Bucket 3 stash spawn for "tourist") and re-broadcasts to all peers except
    // originator.  Each peer's apply runs the full per-actor reward path (news +
    // rank/rep + Bucket 2 cash / faction unlocks).  Bulk-at-join snapshot is
    // JOIN_ACHIEVEMENTS (0x19).  Payload: u16 count + count × sz-prefixed string.
    ACHIEVEMENT_EARNED    = 0x75,

    // ROUTE_OPENED — any↔any mid-game route-open delta.  Opener sends; host
    // re-broadcasts to all peers except sender; recipients apply via vanilla
    // txr_routes.open_route (shows "New path discovered" notification + sound).
    // Bulk-at-join snapshot is JOIN_ROUTES (0x1A).
    // Payload: u16 count + count × (sz map1, sz map2).
    ROUTE_OPENED          = 0x76,

    // Mines (planted explosives: mine_new / ied_new / ied_rpg_new).
    PEER_MINE_PLANT       = 0x77,  // peer → host: forward txr_mines.plant_bomb action
    MINE_SYNC             = 0x78,  // host → peer(s): register planted mine in _mines table

    // Sleep coordination (5m proximity gate + host-authoritative time skip).
    SLEEP_REQUEST         = 0x79,  // peer → host: request a sleep (u8 hours)
    SLEEP_BEGIN           = 0x7A,  // host → peer(s): begin fade-out FX (u8 hours, informational)

    // Intra-level quest/dialog actor teleport (radius-gated party follow).
    // Patched xr_effects.teleport_actor resolves its destination from the patrol
    // path (deterministic on every client) but does NOT move the local actor;
    // instead it routes the move through the host so nearby teammates follow.
    //   PEER_TELEPORT_REQUEST (peer → host): peer reached a teleport effect.  Host
    //     applies to itself if in range, then re-broadcasts TELEPORT_ALL to all
    //     peers (incl. originator) verbatim.
    //   TELEPORT_ALL (host → peers): authoritative move.  Each recipient applies iff
    //     dest level == current level AND dist(actor, origin) <= radius AND not
    //     within the dedup cooldown of the same dest.  Apply path fires Lua
    //     OnTeleportApply.
    // Identical payload for both: f32 dest_x,y,z, f32 heading, u8 has_dir,
    //                             f32 orig_x,y,z, u16 gvid, f32 radius.
    PEER_TELEPORT_REQUEST = 0x7B,  // peer → host: reached a teleport effect
    TELEPORT_ALL          = 0x7C,  // host → peers: authoritative radius-gated move

    // NPC_SHOTS — reliable, host → all peers, per-tick coalesced.  One shell-count
    // delta per host-owned NPC stalker that fired bullets this tick, sourced from the
    // host's per-shell CWeaponMagazined::OnShot chokepoint (see xrr_on_weapon_shot).
    // Replaces the lossy shot_delta sampling that rode the unreliable, view-gated
    // ALIFE_NPC_STATE_BULK (PLAYER_SHOTS bit) — discrete-fire weapons (shotguns,
    // pistols) under-fired because their FLAG_FIRING pulses aliased away at the
    // sample rate and the ammo-delta clamp/cap dropped shells.  Reliable +
    // un-gated = exact counts.  Peer replays via the magazined fire machine
    // (refill + SetQueueSize(N) + kWPN_FIRE), one source of truth.
    // Payload: u16 count, count × { u32 host_id, u8 shells }.
    NPC_SHOTS             = 0x7D,

    // ACTOR_SHOTS — player counterpart to NPC_SHOTS. Reliable, per-tick coalesced
    // shell count for ONE actor (the local player), sourced from the same
    // CWeaponMagazined::OnShot chokepoint (xrr_on_weapon_shot → note_actor_shot).
    // Routing mirrors PLAYER_STATE: peer → host (host relays to the other peers),
    // host → all. Receiver resolves the sender's dummy (resolve_dummy_object)
    // and replays the exact count via the shared fire_mirror_shells — the SAME
    // path mirror NPCs use. Replaces the lossy shot_delta that PLAYER_STATE's
    // PLAYER_SHOTS bit used to carry (one source of truth).
    // Payload: u64 sender_netid, u8 shells.
    ACTOR_SHOTS           = 0x7E,

    // PULSE_ANOMALY — any↔any "The Pulse" sky-thunderbolt strike event (reliable).
    // Vanilla bind_anomaly_field rolls these per-machine around the local actor
    // with independent RNG / weather / 2-min timer and applies them purely locally
    // (particle + script light + sound + a direct actor hit; no alife entity), so
    // co-located players never saw each other's strikes.  Symmetric model: each
    // machine keeps generating its own pulses (xrr_patch_anomalies overrides
    // bind_anomaly_field.pulse_anomaly_update) AND broadcasts the chosen strike
    // position; recipients replay the same particle/light/sound/hit via the shared
    // do_pulse, gated on their own current level + the per-hit distance checks.
    // Originator → host; host re-broadcasts to all peers except sender (same
    // fan-out as ROUTE_OPENED).  Payload: str level_name, f32 x, f32 y, f32 z.
    PULSE_ANOMALY         = 0x7F,

    // PEER_PROGRESS — actor rank + reputation, host-persisted but peer-authored.
    // Rank/rep are a recorded scalar (engine character_rank/reputation), NOT derived
    // from stats on load, and the peer accumulates them entirely on its own actor —
    // kills via its local relation cascade on the mirror NPC, plus local
    // game_statistics sources (tasks_completed, donations, …) the host never sees.
    // So the peer owns the live value; the host only persists it.
    //   peer → host: report current rank/rep. Host stores in PeerDb (save sidecar /
    //     rejoin restore) and mirrors onto the proxy (AI strength).
    //   host → peer: restore rank/rep on (re)spawn from PeerDb onto the recreated
    //     actor. RELATION_SYNC no longer carries rank/rep, so it can't clobber the
    //     live value mid-session.
    // Payload: s32 rank, s32 rep.
    PEER_PROGRESS         = 0x80,

    // PEER_STATS — actor PDA game_statistics counts (killed_monsters, boxes_smashed,
    // level_changes, stashes_found, … + the visited-level set), host-persisted but
    // peer-authored. Like PEER_PROGRESS the peer owns the live value — it self-credits
    // most stats locally (kills on its mirror NPCs, emissions, level changes, …) — but
    // it has no save file of its own, so game_statistics resets on every level
    // transition / rejoin. The host only persists the blob so the peer's Statistics tab
    // survives those resets.
    //   peer → host: report current counts (opaque Lua-serialized string). Host stores
    //     it in PeerDb (save sidecar / rejoin restore).
    //   host → peer: restore the stored blob onto the recreated actor's game_statistics
    //     on (re)spawn — applied by SET, never increment (restoring N kills must not
    //     re-award N× rank/rep).
    // Payload: str blob.  Format is a Lua-private contract (xrr_collect_stats_blob /
    // OnPeerStatsRestore); C++ carries it opaque.
    PEER_STATS            = 0x81,

    // WARFARE_TIP — host → one peer: show a warfare auto-capture screen message
    // (actor_menu.set_msg) on the peer who walked into a capturable base. The
    // capture sim is host-only (smart_terrain_warfare.smart_terrain_on_update is
    // NOP on the peer), so the host detects peer proximity in the multi-actor
    // process_manual_capture override (xrr_patch_warfare) and pushes the
    // already-resolved message text to the in-range peer here.
    // Payload: str text.
    WARFARE_TIP           = 0x82,

    // PEER_CHARACTER_SELECT — peer → host (pre-game, from the faction/loadout menu).
    // Carries the peer's chosen faction + starting money + the expanded loadout item
    // list (weapons already ammo-expanded peer-side). The host builds/owns the peer's
    // PeerPlayerData from it (single source of truth — the same record reconnect
    // restores), marks has_character, and replies with LOAD_LEVEL (0x02) to drive the
    // engine boot + inventory restore at the host's position. Replaces the old peer-
    // local StartGame path (vanilla on_game_load new-game character setup) for the
    // initial join, so initial-join and reconnect share one LOAD_LEVEL path.
    // Payload: u64 snetid, str faction, u32 money, u16 count,
    //          count × { str section, u16 count }.
    PEER_CHARACTER_SELECT = 0x83,

    // PLAYER_TAG — any↔any co-op ping/tag marker (reliable). A player aims at an
    // NPC/monster or a world spot and presses the kXRR_TAG bind; everyone sees a
    // floating tag icon there (hostile = red, neutral = yellow). One tag per
    // owner (a new PLACE replaces the owner's previous tag everywhere) and one
    // tag per target (PLACE on an entity/spot already tagged by someone else
    // replaces that tag). Re-tagging your own current target removes it (op
    // REMOVE). Expiry runs per-machine from receive time (duration carried in
    // the message, 0 = until replaced). Routing matches PULSE_ANOMALY:
    // originator applies locally then sends to host; host applies and
    // re-broadcasts to all peers except the sender. Entity tags key on the
    // host-space id (peer translates its mirror id before sending; render
    // resolves back via MirrorRegistry). Spot tags carry the level name —
    // recipients on another level drop the message.
    // Payload: u8 op (0=PLACE, 1=REMOVE), u64 owner_netid (0 = host),
    //   PLACE: str owner_nick, u8 kind (0=spot, 1=entity), u8 hostile,
    //          u16 duration_sec, then kind-specific:
    //            entity → u16 host_id
    //            spot   → str level_name, f32 x, f32 y, f32 z.
    PLAYER_TAG            = 0x84,

    // ── Shared PDA encyclopedia (craft recipes / manuals + articles) ──
    // Craft & cooking recipes are gated on encyclopedia NOTES (ui_workshop /
    // item_cooking re-check ui_pda_encyclopedia_tab.is_unlocked_note live on
    // every UI open); articles (mutants/anomalies/items/...) unlock the same
    // way via unlock_article. Both persist only in the host save
    // (m_data.game_statistics.actor_notes/actor_articles → .scoc), so without
    // sync a manual read by one player is neither shared nor restored for a
    // rejoining peer. Routing matches ROUTE_OPENED: the Lua wrapper around
    // unlock_note/unlock_article announces genuine local unlocks; recipients
    // apply via the SAVED originals (never the wrappers — structurally
    // loop-free); host re-broadcasts to all peers except sender.

    // ENCYCLOPEDIA_UNLOCKED — any↔any mid-game unlock delta. Notes show the
    // vanilla PDA-note notification on recipients (rare + meaningful: a
    // teammate read a recipe/letter); articles apply silently (chatty: they
    // fire on every first-time item pickup / mutant loot / anomaly contact).
    // Payload: u16 count + count × (sz section).
    ENCYCLOPEDIA_UNLOCKED = 0x85,

    // JOIN_ENCYCLOPEDIA — host → joining peer: bulk unlocked encyclopedia
    // section list (notes + articles), applied fully silently (paired with
    // ENCYCLOPEDIA_UNLOCKED). Payload: u16 count + count × (sz section).
    JOIN_ENCYCLOPEDIA     = 0x86,

    // DOOR_STATE — any↔any runtime door state change (reliable). Carries the
    // door's active xr_logic section name (e.g. "ph_door@open"), NOT a bool.
    // The peer applies it via xr_logic.switch_to_section (xrr_apply_join_door_state),
    // the SAME path JOIN_INTERACTABLES uses for doors — one source of truth. Syncing
    // the section (vs the old INTERACT bool that called action_door:open_door/
    // close_door raw) keeps st.closed + active_section in step with the host, so the
    // peer's own door binder + on_actor_in_zone transitions don't fight the synced
    // state, and the physics never welds shut out-of-band (the "door stuck until you
    // hit it" bug — a hit fired hit_callback → switch_to_section, the clean reset).
    // Routing matches INTERACT: originator → host; host applies + re-broadcasts to
    // all peers except sender. Payload: u32 obj_id, str section.
    DOOR_STATE            = 0x87,

    // PLAYER_CHAT — any↔any text chat line (reliable). A player opens the Lua
    // input box (kXRR_CHAT bind), types, and submits; the line shows
    // in the C++ chat overlay (xrr_render_chat) on every machine. Routing
    // matches PLAYER_TAG: originator pushes a local echo + sends; host applies
    // (pushes to its own overlay) and re-broadcasts to all peers except the
    // sender. Global scope — survives level transitions (no level filter),
    // unlike tags. Display history lives in C++ (xrr_chat.cpp ring buffer); the
    // sender identity travels as a nick string (no id translation needed).
    // Payload: u64 sender_netid (0 = host), str nick, str text.
    PLAYER_CHAT           = 0x88,

    // PEER_CONDITION — peer-authored survival-condition blob: engine satiety
    // (hunger) + Lua last_drink (thirst) + last_sleep (sleepiness). Same pattern
    // as PEER_STATS: peer reports its live blob to the host (persisted in PeerDb
    // for re-save), host restores the stored blob onto the recreated actor on
    // (re)spawn. The fresh new-game actor resets these to defaults, so without
    // restore a rejoining peer loses hunger/thirst/sleep. Opaque string; the Lua
    // collector/applier own the format. Payload: str blob.
    PEER_CONDITION        = 0x89,

    // Host → all peers, UNGATED (reaches a peer still mid-rejoin): an a-life
    // creature/crow that a peer may hold a mirror of went OFFLINE on the host —
    // it left every player's bubble OR a save-load / level-transition a-life
    // reconciliation offlined it INSIDE the shared bubble. The peer tears its
    // mirror down (an AI-gated host-driven visual it can't self-simulate would
    // otherwise strand as a frozen, unkillable orphan), or cancels its still-queued
    // join-snapshot spawn via note_pending_released. Offline counterpart to
    // ENTITY_RELEASED (0x3C); unlike release, the host KEEPS the host_id↔uid pair
    // so a re-online re-mirrors cleanly. Payload: u32 host_id, u32 uid. Sent from
    // xrr_on_alife_npc_offline → rpc_entity_offline.
    ENTITY_OFFLINE        = 0x8A,

    // PEER_DISGUISE — peer → host: the peer's disguise community changed (vanilla
    // gameplay_disguise swaps the local actor's character_community when a faction
    // outfit is equipped; the equip gate — anybody_see / anybody_remember — runs on
    // the peer against engine-populated mirror perception, so the peer's LOCAL
    // decision is authoritative and trustworthy). The host re-applies the reported
    // community to that peer's PROXY (SetCommunity + ChangeTeam), so the host-run
    // NPCs around the peer — which decide hostility against the proxy, not the peer's
    // own (mirror, AI-suppressed) NPCs — treat the disguised peer correctly.
    //   The carried community is the one to APPLY right now: the disguise faction
    //   while disguised, the true faction when reverting/exposed — so the host just
    //   applies whatever arrives (no separate revert message). Stored host-side as a
    //   RUNTIME-ONLY PeerPlayerData::disguise_faction (NEVER serialized — the save
    //   sidecar keeps the true `faction`, so a disguise can't bake in as the real one).
    //   v1 is peer→host→proxy only; the host's own disguise works natively, and
    //   multi-peer mirror cosmetics + peer-side suspicion/exposure are deferred to v2.
    // Payload: u8 is_disguised, str community (bare, e.g. "dolg"; no "actor_" prefix).
    PEER_DISGUISE         = 0x8B,

    // PEER_DISGUISE_INPUT — peer → host (v2): the actor-owned half of the vanilla
    // suspicion formula, reported periodically (~2 Hz) WHILE DISGUISED so the host
    // can evaluate suspicion against the peer's proxy. The host owns the NPC-side
    // half (awareness / distance / stay_time / best_enemy) and derives speed from
    // the proxy's own movement, so only the inputs the host cannot see cross the
    // wire. item_factor is the 100 − weighted-average of vanilla's six examinate_*
    // values (computed peer-side with the peer's own MCM weights); spike is the
    // transient "sudden action" bump (item take/drop = 15, weapon-zoom = 30).
    // Runtime-only on the host (PeerPlayerData::disguise_item_factor / _spike, never
    // serialized). No-op off a session.
    // Payload: u8 item_factor (0..100), u8 spike (0/15/30).
    PEER_DISGUISE_INPUT   = 0x8C,

    // DISGUISE_EXPOSE — host → peer (v2): the host's suspicion evaluator decided an
    // NPC saw through this peer's disguise (highest suspicion > break_point). The
    // host has already reverted the proxy's community to the true faction and applied
    // the host-authoritative faction-matrix relation/goodwill hits; this tells the
    // peer to run the LOCAL half of vanilla expose_actor — revert the actor community
    // (set_comm → drops the disguise), apply the personal reputation hit (peer-owned,
    // PEER_PROGRESS picks it up), and show the exposed banner. is_enem mirrors vanilla
    // (an enemy faction catching you carries no reputation/relation penalty, so
    // rep_hit arrives 0). npc_community is the exposing NPC's bare community (for the
    // banner / future news tip).
    // Payload: u8 is_enem, s32 rep_hit, str npc_community.
    DISGUISE_EXPOSE       = 0x8D,

    // DISGUISE_SUSPICION — host → peer (v2): the host-computed highest suspicion against
    // this peer's proxy (0..100), so the peer's vanilla disguise bar (gameplay_disguise
    // hud_update, the green bar_disguise static) reflects reality. The peer's own
    // highest_suspicion never moves (its mirror NPCs don't run npc_on_update), so the bar
    // would otherwise sit empty. Sent on change while the proxy is disguised (≤ host eval
    // rate); the peer overrides hud_update to read this (peer-in-session only — solo /
    // host keep vanilla, which reads their working local meter). Stored peer-side as a
    // single value (a peer has exactly one proxy: itself).
    // Payload: u8 suspicion (0..100).
    DISGUISE_SUSPICION    = 0x8E,

    // DISGUISE_MIRROR — host → peers (v2 cosmetic): apply player <netid>'s current
    // disguise community onto every OTHER client's local copy of that player, so a
    // disguised teammate shows the disguise faction on everyone's screen — not just on
    // the host (whose NPCs already react via the proxy community swap). Receiver maps
    // netid → its local avatar object (player_dummy_client_id) and applies the community.
    // Carries the community to apply right now (disguise faction, or true faction on
    // revert), like PEER_DISGUISE — the receiver just applies whatever arrives. Sent to
    // all peers except the player it describes (a client never mirrors its own disguise;
    // its own actor community is swapped locally by vanilla). Cosmetic only — the
    // receiver's player mirror has no live AI, so this just drives faction colour /
    // nameplate / crosshair tint.
    // Payload: u64 player_netid, str community (bare).
    DISGUISE_MIRROR       = 0x8F,

    // PEER_FACTION_CHANGE — peer → host: the peer's TRUE faction changed (vanilla
    // set_actor_true_community, fired by a faction-leader task / dialog). Distinct
    // from PEER_DISGUISE: a disguise swaps the live character_community temporarily,
    // while this is a PERMANENT change to vanilla's stored "default" community
    // (gameplay_disguise.default_comm, read peer-side via get_actor_true_community()).
    // The host writes it to the PERSISTED PeerPlayerData::faction (the sidecar already
    // serializes that field, so save/load, level transition and rejoin all carry it),
    // and — when the peer isn't currently disguised — applies it onto the live proxy
    // (SetCommunity + ChangeTeam) and mirrors it to the other peers' local copies, so
    // every client and the host-run NPCs see the new faction immediately. While
    // disguised, only the persisted field updates; the disguise revert/expose path then
    // applies the (now new) true faction.
    // Payload: str community (bare, e.g. "dolg"; no "actor_" prefix).
    PEER_FACTION_CHANGE   = 0x90,

    // HOST_FACTION_SET — host → one peer: command that peer to set its TRUE faction
    // locally. Used for the DRX faction-change task (drx_sl_change_factions): that task
    // is host-delegated, so its on_complete effect runs on the HOST's db.actor and would
    // wrongly change the host. The host instead detects which peer owns the completing
    // cf-task, SUPPRESSES its own change, and sends this so the owning peer changes its
    // own actor community (vanilla gameplay_disguise.update_default). The peer's existing
    // PEER_FACTION_CHANGE poll then reports the result back, so the host persists
    // PeerPlayerData::faction + applies the proxy + mirrors to other peers through the
    // same path a self-initiated change uses — no separate persist here.
    // Payload: str community (bare).
    HOST_FACTION_SET      = 0x91,

    // RF_BIND — host → all peers: the RF-receiver (item_radio "detector_radio")
    // frequency tables. The device itself is a pure client-side sensor — each
    // player scans their own world and mixes white-noise↔signal locally — but the
    // per-SOURCE frequency is assigned host-side (random for the auto-selected
    // stash set built in item_radio.actor_on_first_update; designer-fixed for quest
    // targets via add_target). Without this each peer's item_radio rolls its own
    // RNG, so the SAME physical stash/target reads a different frequency host vs
    // peer. Host-authoritative single source of truth: the host owns RF_stashes /
    // RF_targets, the peer never builds its own (a bulk REPLACE wipes any it rolled).
    // Opaque Lua blob — xrr_patch_radio packs/unpacks and resolves host→local ids
    // via XrrAlife():GetLocalItemIDByHostID (all.spawn stashes are identity; runtime
    // quest targets get a mirror-mapped local id). Leading u8 is_bulk: 1 = REPLACE
    // peer tables (join snapshot, sent from OnClientReady), 0 = append one delta
    // (mid-game add_target / add_stash). The blob also carries a target-removal list:
    // the host diffs its own RF_targets and broadcasts whatever vanished (pickup /
    // turn-in / clear_target) so the peer's target set always mirrors the host's.
    // Payload: opaque blob (see xrr_patch_radio.pack_rf).
    RF_BIND               = 0x92,

    // WORLD_HUD_TIMER — host → all peers (cosmetic): mirror a vanilla sr_timer
    // on-screen countdown onto the peers' HUD. The sr_timer scheme (sr_timer.script)
    // renders its countdown via get_hud():AddCustomStatic only on the machine whose
    // restrictor enters the sr_timer section — that is host-only for any
    // host-authoritative restrictor (e.g. the lostzone_oa heli-decode event,
    // zat_a2_sr_light :: sr_timer@decryption), so the peer never sees the timer even
    // when the peer is the one who tripped the trigger. The host wraps
    // sr_timer.set_scheme (start) / action_timer:deactivate (stop) and broadcasts
    // here; the peer (OnHudTimer) runs a standalone HUD countdown for `value_ms`,
    // purely visual — it drives NO state (completion still arrives via the synced
    // info portion). action 1 = start, 0 = stop. type 0 = inc, 1 = dec.
    // Payload: u8 action, str timer_id, str string_id, u8 type, u32 value_ms.
    WORLD_HUD_TIMER       = 0x93,

    // WORLD_EFFECTOR — host → all peers (cosmetic): mirror a scripted camera /
    // post-process / complex effector, a 2D actor sound, or an actor particle stop.
    // The xr_effects.script condlist effects (run_cam_effector, run_postprocess,
    // play_sound_on_actor, the lab/quest shakes & fades, …) act on the local
    // machine's db.actor / level only — they fire on the machine whose
    // host-authoritative condlist runs them (host-only), so a peer in the same
    // scripted scene sees and hears nothing. The host wraps those xr_effects entry
    // points (xrr_patch_effects) and broadcasts here; the peer (OnWorldEffector)
    // replays the same level.* primitive. Purely visual/audible — drives NO state
    // (quest completion still flows through the synced info portion). Same pattern
    // as WORLD_HUD_TIMER, one layer out. Generic — every wrapped effect is mirrored.
    // kind: 0 stop_cam, 1 cam, 2 pp, 3 remove_pp, 4 complex, 5 remove_complex,
    //       6 sound2d_on_actor, 7 stop_particle, 8 set_pp_effector_factor.
    // The handler (handle_world_effector) is kind-agnostic — it forwards
    // kind/name/id/loop/param to Lua OnWorldEffector, so new kinds are Lua-only.
    // Payload: u8 kind, str name, u16 id, u8 loop, f32 param (fov for cam / factor
    //          for kind 8, else 0).
    WORLD_EFFECTOR        = 0x94,

    // PARTY_ITEM_CONSUME — host → one peer: consume `count` items of `section`
    // from that peer's inventory. Host-authoritative fetch turn-in: when the host
    // completes a <tid>_fetch task, the vanilla removal only strips the host's own
    // share; the host then distributes the remainder across peers by what peer_db
    // says each holds (XrrAlife():ConsumePartyItems), sending each its exact slice
    // so a peer's spare copy of a non-unique item is never wrongly taken.
    // Payload: str section, u16 count.
    PARTY_ITEM_CONSUME    = 0x95,

    // CORPSE_POSE — host → peers (unreliable, ~30 Hz, awake-only): per-element
    // ragdoll pose stream for a dead NPC, so corpses rest in the same place on
    // every machine and react to pushes/shots/grenades (which resolve on the
    // host and echo back through this stream). Streamed only while the ragdoll
    // is awake (ODE object active); one final SETTLED frame is sent when it
    // sleeps, then the corpse is dormant (zero traffic) until re-disturbed.
    // The peer replays onto a frozen (set_State enabled=false) mirror shell —
    // the vanilla SaveNetState/RestoreNetState bone-state model — so it is pure
    // host-authoritative playback, never a second simulation. Corpses key on the
    // never-recycled sync-uid (peer resolves via client_id_by_uid, which persists
    // across the mirror's death). Peer bullet reactions ride the PEER_NPC_HIT
    // corpse branch (dead target → shove host ragdoll, skip damage/goodwill).
    // Payload: u32 server_ms, u16 corpse_count, then per corpse
    //   { u32 uid, u8 flags (bit0 SETTLED), u8 elem_count,
    //     elem_count × { f32 px,py,pz, q8 qx,qy,qz,qw } }.
    CORPSE_POSE           = 0x96,

    // CORPSE_DRAG — peer → host (reliable): the peer grabbed/released a corpse via
    // the physics-capture drag (LSHIFT+use on a ph_capture_visuals body). The peer's
    // mirror corpse is host-authoritative playback, so it can't drag it locally; it
    // relays the intent and the host makes that peer's PROXY PHCapture/PHRelease the
    // authoritative ragdoll — the proxy then drags it as it follows the peer, and the
    // motion streams back via CORPSE_POSE. Corpse keyed on sync-uid; element is the
    // captured bone. action: 1 = grab, 0 = release.
    // Payload: u64 sender_netid, u32 uid, u8 action, u16 element.
    CORPSE_DRAG           = 0x97,

    // --- Squad registry (Map/PDA domain) ---
    // Host-authoritative mirror of every stalker squad (id, faction, commander,
    // graph position) on all peers. Replaces the retired host-perspective
    // faction-spot pipeline (JOIN_FACTION_SPOTS + MAP_SPOT_DELTA FACTION_*).
    // The host scan-diffs its a-life squad set every ~2 s and broadcasts
    // UPSERT/MOVE/REMOVE deltas; each peer renders vanilla-parity squad map
    // spots from its own registry copy. See docs/plans/xrr_squad_registry_sync.md.

    // SQUAD_REGISTRY — host → peers (reliable): squad delta. Leading u8 sub:
    //   sub=1 UPSERT: u16 count × { u32 squad, u32 comm, u8 fac, u16 gvid, f32 x,y,z }
    //   sub=2 MOVE:   u16 count × { u32 squad, u16 gvid, f32 x,y,z }
    //   sub=3 REMOVE: u16 count × { u32 squad }
    SQUAD_REGISTRY        = 0x98,

    // JOIN_SQUAD_REGISTRY — host → joining peer (chunked): full squad snapshot,
    // one [u16 count] × UPSERT-entry chunk per message. Sent once per connected
    // peer; a level-transition re-join gets a delta-only catch-up on
    // SQUAD_REGISTRY instead (the peer's registry survives transitions).
    JOIN_SQUAD_REGISTRY   = 0x99,

    // --- Player weapon-state edge ---
    // WPN_STATE_EDGE — any↔any (reliable, ordered): one SwitchState edge for the
    // LOCAL player's held item, carrying vanilla's GE_WPN_STATE_CHANGE 5-byte
    // payload. Consolidated replacement for the per-tick AI_WEAPON_STATE
    // reload delta (PLAYER_STATE) and the per-equip gl_mode absolute
    // (PLAYER_EQUIPPED) — both of those retire from the steady-state stream into
    // join-seed absolutes (send_full weapon_state + apply_equipped/deferred-drain
    // gl_mode); live reload/GL-toggle/bore now ride this ONE edge. Allowlist
    // (sender side, CWeapon::SwitchState): eReload, eBore, and the leave-reload
    // eIdle release. eSwitch (GL toggle) relays from CWeaponMagazinedWGrenade::
    // OnStateSwitch's SwitchMode() SUCCESS branch instead — the point where the
    // flip actually happens (SwitchState-time cur==eIdle sampling raced the
    // deferred GE self-echo and dropped post-fire toggles) — with the ammo_type
    // byte repurposed to carry the POST-flip m_bGrenadeMode as an absolute; the
    // receiver converges idempotently (native SwitchMode when idle, silent
    // SetGrenadeLauncherMode fallback when busy). EXCLUDES eFire/eFire2
    // (ACTOR_SHOTS is the per-shell source of truth) and eAim*
    // (xrr_set_zoom_state flag-only).
    // CMissile::SwitchState additionally relays the held grenade/bolt's
    // eThrowStart/eThrow edges with sub_state = XRR_WSE_SUB_MISSILE — CMissile
    // and CWeapon extend the same base enum, so the sentinel disambiguates the
    // colliding state values (eThrowStart==eFire, eThrow==eReload); the avatar
    // replays them through its missile's native machine, and the projectile
    // spawn stays on PLAYER_GRENADE_THROW (same ordered lane, sent at the
    // release motion-mark — by then the avatar is already mid-swing). Scope
    // is the PLAYER's held item only — mirror-NPC weapon state stays on
    // ALIFE_NPC_STATE_BULK's AI_WEAPON_STATE (separate writer/reader), untouched.
    // Routing mirrors ACTOR_SHOTS: peer→host (host relays to the other peers via
    // relay_reliable_to_others), host→all. Receiver resolves the sender's avatar
    // (resolve_dummy_object) and applies via OnStateSwitch (CXrrPeerAvatar::
    // apply_weapon_edge) — the SAME receive machinery the reload/gl_mode receive
    // fixes installed; only the trigger moved here. RELIABLE + ORDERED is
    // load-bearing: an edge is loss-intolerant (unlike the old absolute deltas),
    // and it shares PLAYER_EQUIPPED's reliable channel (send_up_or_fanout, default
    // GNS lane) so the equip that draws a weapon can't be overtaken by a state
    // edge for it. Payload: u64 sender_netid, u8 S, u8 sub_state, u8 ammo_type,
    // u8 ammo_elapsed(&0xff), u8 set_next_ammoType_on_reload.
    WPN_STATE_EDGE        = 0x9A,
};

// Field-mask bits for INV_ITEM_OP MUTATE payload.
// Only fields whose bit is set are present in the wire after (op, peer_item_id, mask).
// Mirrored verbatim in XrrPeerDb::on_item_mutate so the bit values are the wire.
enum InvFieldMask : u16
{
    INV_F_CONDITION      = 0x0001,  // f32 — peer-side current condition
    INV_F_COUNT          = 0x0002,  // u16 — CWeaponAmmo box stack
    INV_F_AMMO_ELAPSED   = 0x0004,  // u16 — CWeaponMagazined loaded magazine
    INV_F_ADDON_STATE    = 0x0008,  // u8  — scope/silencer/GL bitfield
    INV_F_SLOT           = 0x0010,  // u8  — inventory slot (0xFF unslotted)
    INV_F_PLACE          = 0x0020,  // u8  — eItemPlace
    INV_F_REMAINING_USES = 0x0040,  // u8  — CEatableItem uses
    INV_F_UPGRADES       = 0x0080,  // u8 cnt + sz-prefixed string[] — full list resend
    INV_F_AMMO_TYPE      = 0x0100,  // u8  — CWeapon::m_ammoType (loaded ammo index)
    INV_F_SE_DATA        = 0x0200,  // flag-gated se_object blob (parts/…); deferred
                                    // resync after a discrete condition write — see
                                    // xrr_tick_pending_parts_resync. Read LAST.
    INV_F_GL_GRENADES    = 0x0400,  // u8  — underbarrel GL packed byte (type<<6 | count).
                                    // Read immediately after AMMO_TYPE and BEFORE the
                                    // variable-length SE_DATA blob, despite the higher
                                    // bit value — no message ever combines GL + SE_DATA.
};

// Action codes for MONSTER_CONTROL_EDGE (the `action` byte).  Only JUMP_BEGIN
// and ROT_JUMP_BEGIN carry a meaningful `arg`; the rest send arg=0.
enum MonsterControlEdge : u8
{
    MCE_JUMP_BEGIN     = 0,  // arg = entry_state (cur<<4)|prev (EStateAnimJump)
    MCE_JUMP_GROUND    = 1,  // arg unused
    MCE_JUMP_END       = 2,  // arg unused
    MCE_ROT_JUMP_BEGIN = 3,  // arg = flags: bit0 right, bit1 eStopAtOnce, bit2 eRotateOnce
    MCE_ROT_JUMP_END   = 4,  // arg unused
    MCE_PSY_HIT_BEGIN  = 5,  // arg unused
    MCE_PSY_HIT_END    = 6,  // arg unused
    MCE_THREATEN_BEGIN = 7,  // arg unused
    MCE_THREATEN_END   = 8,  // arg unused
};

// Delta-mask bits for ALIFE_NPC_STATE_BULK entries.
// Only fields whose bit is set are present in the wire payload after (host_id, mask).
enum AiStateMask : u16
{
    AI_POS          = 0x0001,  // position changed > threshold
    AI_YAW          = 0x0002,  // body (model) yaw changed
    AI_AIM          = 0x0004,  // torso yaw or pitch changed
    AI_HEALTH       = 0x0008,  // health changed
    AI_FLAGS        = 0x0010,  // body_state_flags / active_slot / velocity_tier changed.
                               // PLAYER_STATE extends this slice with a trailing u32 mstate
                               // (full actor Moving() bitfield) consumed by the proxy's ported
                               // g_SetAnimation body driver. NPC bulk's AI_FLAGS slice is
                               // unchanged (3 bytes) — separate writer/reader.
    AI_TORCH         = 0x0020, // stalker-only: NPC head-torch on/off (u8 0/1). Reuses the
                               // freed AI_DEAD bit. NPCs have no default torch — sr_light
                               // CREATES device_torch on them at night, so the join inventory
                               // snapshot can't carry it; this delta channel does. Peer drives
                               // MirrorRegistry::ensure_torch/release_torch (Slot + enable(true)
                               // + Switch) so the dynamic-light cone is bone-positioned.
    // AI_ANIM = 0x0040 — REMOVED: MotionID is engine-instance-local, not portable to peer.
    //                    Crashes with _Xrange when played on separately-loaded skeleton.
    //                    Semantic-key approach used instead (AI_PLANNER_STATE).
    AI_PLANNER_STATE = 0x0080, // DEPRECATED — superseded by reliable STALKER_PLANNER_EDGE.
                               // Bit kept reserved so mid-version peers' bulk payloads
                               // decode cleanly.
    AI_WEAPON_STATE  = 0x0100, // weapon state machine (eReload, eFire, etc.) + reload substate
    PLAYER_RADIATION = 0x0200, // player-specific: radiation level (f32)
    PLAYER_LEAN      = 0x0400, // player-specific: torso roll (Q/E peek lean) — f32 radians
    AI_INVULN        = 0x0800, // NPC invulnerability flag (u8 0/1) — mirrors engine invulnerable()
    PLAYER_SHOTS     = 0x1000, // RETIRED 2026-05-29 — kept reserved (do not reuse the bit).
                               // Was the sampled shots-fired delta on PLAYER_STATE / NPC bulk.
                               // ALL bullet fire (player + NPC) now uses the reliable per-shell
                               // ACTOR_SHOTS / NPC_SHOTS commands. Neither stream sets this bit.
    PLAYER_VEL       = 0x2000, // player-specific: peer's commanded acceleration (NET_SavedAccel,
                               // Fvector f32×3 — wire field name kept for legacy; semantic is accel)
    PLAYER_PHYS      = 0x4000, // player-specific: full SPHNetState slice for the predicted-state
                               // pipeline — previous_position (f32×3) + linear_vel (f32×3) +
                               // quaternion (f32×4).  Consumed by CXrrPeerAvatar::apply_player_state's
                               // net_update_A (CActorMP's native NET_A/CrPr pipeline).
    AI_AIM_TARGET    = 0x8000, // stalker-only: u16 host_id of CSightAction target object
                               // (sentinel 0xFFFF = clear).  Sent on edge only (target
                               // changed or cleared).  Peer overrides head yaw/pitch
                               // per frame via sight().SetPointLookAngles against the
                               // target's live position.  Body yaw stays under wire-angle
                               // control; only head/aim is overridden.
};

// AI_AIM_TARGET sentinel: the aim target is the RECEIVING peer's own avatar.
// A peer has no local object for its own proxy (the join bulk skips it — no
// mirror of yourself — and it is never in the local dummy registry), so the raw
// proxy host id is unresolvable exactly when an NPC aims at that peer, and the
// mirror fell back to bulk-rate wire angles instead of per-frame tracking
// (doc-100 §9.3.1a). The host substitutes this value per receiver in the bulk
// writer; xrr_resolve_aim_target maps it to the local Actor(). Older peers that
// don't know the sentinel fail resolve and keep the previous wire-angle
// fallback, so the change is degradation-safe. 0xFFFF stays "no object target".
constexpr u16 XRR_AIM_TARGET_SELF = 0xFFFE;

struct XrrRawMessage
{
    HSteamNetConnection     sender;
    xr_vector<u8>           data;
};

// Thread-safe inbound message queue.
// enqueue() is called from the GNS poll thread.
// dispatch_pending() is called from the main game tick — dispatches to Lua callbacks.
class XrrRpcDispatcher
{
public:
    void enqueue(HSteamNetConnection sender, const void* data, u32 size);
    void dispatch_pending(lua_State* L);
    // Drain only join-flow messages (SHOW_START, LOAD_LEVEL, SESSION_RESET)
    // from the queue, re-queuing everything else.  Called before the
    // game-loaded gate so the peer can join from the main menu.
    void dispatch_pending_join(lua_State* L);
    void flush();
    u32  queue_size() const { std::lock_guard<std::mutex> lk(m_mutex); return (u32)m_queue.size() + (u32)m_deferred.size(); }

    // Called from dispatch_pending — exposed for XrrNetManager to call directly for HELLO
    void dispatch_one(lua_State* L, HSteamNetConnection sender, const xr_vector<u8>& raw);

    // Outbound helpers — called from XrrNetManager RPC methods
    static void send_reliable(HSteamNetConnection conn, XrrMsgType type,
                              const xr_vector<u8>& payload);
    // Unreliable single-connection send — per-peer counterpart to send_reliable,
    // used by the per-peer AI bulk broadcast.
    static void send_unreliable(HSteamNetConnection conn, XrrMsgType type,
                                const xr_vector<u8>& payload);
    static void broadcast_reliable(const xr_vector<HSteamNetConnection>& peers,
                                   XrrMsgType type, const xr_vector<u8>& payload);
    static void broadcast_unreliable(const xr_vector<HSteamNetConnection>& peers,
                                     XrrMsgType type, const xr_vector<u8>& payload);

private:
    mutable std::mutex          m_mutex;
    std::queue<XrrRawMessage>   m_queue;

    // Messages deferred from previous frame's budget-limited dispatch.
    xr_vector<XrrRawMessage>    m_deferred;
};
