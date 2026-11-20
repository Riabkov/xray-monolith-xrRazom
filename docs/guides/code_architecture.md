# Code architecture: how xrRazom's C++ is organised

How xrRazom's own C++ (`src/xrGame/xrRazom/`) is cut into pieces, and why: the folders, the engine
boundary, what `XrrNetManager` holds and what lives outside it, how to add a message and where its writer
and reader live, how an inbound message reaches its handler, the message table and handshake, the Lua
side, and the item and container module map. The rules a change must meet are in
[CONTRIBUTING.md](../../CONTRIBUTING.md); terms are defined in the [glossary](../glossary.md). Which hook
runs on which thread is in [threads-timing.md](../engine/threads-timing.md); what the network threads do
is in [networking.md](../engine/networking.md).

Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise.

**In short:** the engine sees one flat header of free functions. Behind it, each replicated domain is a
module of free functions that holds its own state, its reader and its writers. `XrrNetManager` is only
the glue: a process-lifetime composition root that owns the shared sub-objects, the session
sequencer that runs `update()` and `end_session()`, and the routing primitives every writer sends
through. State that lives through a lifecycle is split by role, not by layer: `XrrLink` for the socket
thread, `XrrHostTransition` for the host's level change, and `XrrWorldEntry` for a peer's entry into a
world. The inbound path is a chain of plain switches, not a registry.

## Contents

- [Folders](#folders)
- [C++ conventions](#c-conventions)
- [The engine boundary](#the-engine-boundary)
- [Runtime at a glance](#runtime-at-a-glance)
- [XrrNetManager](#xrrnetmanager)
- [Outside the manager](#outside-the-manager)
- [State lifetimes](#state-lifetimes)
- [Routing primitives](#routing-primitives)
- [Adding a message](#adding-a-message)
- [Writers beside readers](#writers-beside-readers)
- [Inbound dispatch](#inbound-dispatch)
- [The message table](#the-message-table)
- [The handshake and the protocol version](#the-handshake-and-the-protocol-version)
- [`u64` across the Lua boundary](#u64-across-the-lua-boundary)
- [Reflexive-broadcast guards](#reflexive-broadcast-guards)
- [Item and container modules](#item-and-container-modules)
- [The Lua side](#the-lua-side)
- [Decisions that stand](#decisions-that-stand)
- [Known gaps](#known-gaps)

## Folders

One line per folder; `ls` it for the current files. The named files are the anchors worth knowing.

- **core/**: engine bridge, serialisation, Lua glue. `xrr_engine_bridge.h` (the engine's only view of
  xrRazom), `xrr_buf.h` (`XrrWriter` / `XrrReader`), `xrr_lua_call.h` (`u64`-safe Lua helpers),
  `xrr_settings.h` (the co-op settings, which are engine console variables).
- **net/**: transport and RPC. `xrr_msg_table.h` (one row per message), `xrr_net_rpc.h` (`XrrMsgType`,
  `AiStateMask`, `XrrRpcDispatcher`), `xrr_net_rpc.cpp` (the `dispatch_typed` chain and the residual
  handlers), `xrr_net_manager.*` (`XrrNetManager`), `xrr_transport.*` (the Steam SDK or standalone GNS),
  `xrr_net_handshake.*` (HELLO and the fingerprints), `xrr_sched_views.*` (the host's readers of the
  scheduler peer-view cache, and the crow set). `xrr_rpc_*.cpp` are per-domain inbound handlers.
- **player/**: the peer avatar. `xrr_peer_avatar.*` (`CXrrPeerAvatar`), `xrr_peer_proxy.cpp` (its spawn),
  `xrr_player_manager.*` (netid ↔ avatar registry), `xrr_peer_db.*` (persistent per-player data and its
  save sidecar), `xrr_player_targeting.cpp` (which player a monster ability or sight check aims at).
- **mirror/**: the peer's copies of the host's online creatures. `xrr_mirror_registry.*` (per-mirror
  state, the spawn and setup queues, the peer-world flag, task shadows), `xrr_mirror_apply.*` (applying
  incoming NPC state).
- **sync/**: one `xrr_<domain>_sync.*` per replicated subsystem. `xrr_mirror_map.*` is host-id adoption
  and id diagnostics (ids are shared host ids; the translation map it is named for no longer exists);
  `xrr_pstor_*` serializes pstor.
- **ai/**: `xrr_ai_broadcast.*`, the per-tick `ALIFE_NPC_STATE_BULK` delta encoder.

## C++ conventions

- **C++17, written like the file around it.** Every project builds `stdcpp17` on MSVC v143, so no C++20
  (`<span>`, `<format>`, concepts). Use `std::optional` or structured bindings only where the file already
  does.
- **Engine types in signatures:** `u8`…`u64`, `f32`, `xr_vector`, `shared_str`, `LPCSTR`.
- **No exceptions.** The projects build with `ExceptionHandling` off, so nothing throws and no destructor
  runs on an unwinding error ([reflexive-broadcast guards](#reflexive-broadcast-guards) has the Lua case).
- **`R_ASSERT` checks in every build; `VERIFY` only in debug.** A check that must hold in a release build
  is an `R_ASSERT`.
- **Engine files stay as they are.** A fix in `xrGame/` outside xrRazom is a hook or a fix, not a
  restructuring ([the engine boundary](#the-engine-boundary)).
- **The role is asked through `core/xrr_roles.h`.** `xrr_host()` is non-null exactly when this process
  hosts a session and `xrr_peer()` exactly when it is a peer with a live link; in a solo game, at the menu
  and before the manager exists both are null. They return a context (`XrrHost`, `XrrPeer`) that the
  manager holds for its whole life, so the pointer never dangles. An entry point (an engine hook, the
  tick, the dispatcher, a Lua bind) asks once; code under it is meant to take the context as a parameter
  instead of asking again †.

## The engine boundary

Engine files include `core/xrr_engine_bridge.h` and nothing else of xrRazom. The deliberate exception is
`xrEngine/x_ray.cpp`, which also includes two declaration-only boot headers, `net/xrr_net_init.h`
(`xrr_net_global_init` / `xrr_net_global_shutdown`) and `net/xrr_steam.h`, each commented as a
non-bridge include. No engine file includes `net/xrr_net_manager.h`, and inside xrRazom only `.cpp` files
include it, never a header.

Every injection point is a free function declared in the bridge, apart from the few `xrr_`-named helpers
an engine file defines for itself (the file-static `xrr_add_peer_bone_spatials` in
`xrEngine/EngineThreading.cpp`, members such as `CActor::xrr_full_body_motion`): predicates such as `xrr_is_host_session()`, `xrr_is_peer_session()`,
`xrr_peer_world()`, `xrr_peer_world_live(entity)`, `xrr_is_npc_mirror(obj)`, `xrr_is_host_creature_se(se)`,
`xrr_is_remote_authored(obj)`, `xrr_is_player_dummy(id)`, and event hooks such as
`xrr_on_object_net_spawn`, `xrr_on_entity_die`, `xrr_on_mirror_hit`. The bridge declares what engine
files call, plus the few an engine file defines and the halves kept beside an engine-called partner; a
function used only inside xrRazom is declared in its module's header. A co-op branch in an engine file is
a call and a few lines; anything longer goes behind a bridge function. When the lifted block reads
protected or private members, the function is a `friend` of the class, as `xrr_heli_mirror_update_cl` is
of `CHelicopter` (`helicopter.h`).

**Detecting mirrors and avatars.** Never with `Local()` / `Remote()`, and never by clearing the bit.
- Every object on every xrRazom machine is `Local()`, because each machine runs its own server, so the
  test tells nothing apart.
- The bit answers five engine questions at once (who thinks, who exports, who may die or destroy
  itself, whose input and HUD, vanilla MP game modes), and a mirror answers them differently: remote
  for the first, local for the third. The sites are in
  [mirror-npcs.md](../engine/mirror-npcs.md#which-predicate-a-site-asks).

Inside a creature-class method, `xrr_peer_world()` is enough, because on a peer every
`CCustomMonster` and `CAI_Crow` is the host's; there is no mirror set to look up. In generic code use
`xrr_is_npc_mirror(obj)` or `xrr_is_remote_authored(obj)`; avatars by class or `xrr_is_player_dummy(id)`.
Where an upstream branch on `Local()` already does what a mirror needs, append the predicate to that
branch, as `CCustomMonster::UpdateCL` does, and the mirror takes vanilla's path with no second one
written beside it.

## Runtime at a glance

- **One manager.** `XrrNetManager::instance()` is a process singleton; Lua sees it as `XrrNet()`.
  `XrrNetManager::is_host()` is true on the hosting process. `IsGameTypeSingle()` is always true in
  Anomaly and says nothing about co-op.
- **One dispatching thread.** Only the main thread reads the sockets and dispatches; the GNS poll thread
  only runs callbacks. Which pump runs when, and what may dispatch before the world is live:
  [networking.md](../engine/networking.md).
- **A two-phase join.** In phase A the host sends bulk snapshots, closed by `JOIN_PRE_COMPLETE`. The peer
  holds that message with the actor-state messages (`is_actor_state_msg`) and replays it at the actor
  binder's first update, which marks the join complete. Phase B follows `JOIN_PRE_COMPLETE`: a fixed
  list of join snapshots (difficulty, time, weather, emission, …; `XrrPlayerManager::sync_join_all`),
  and then the live delta stream. What each phase sends:
  [world_sync_overview.md](world_sync_overview.md#a-join-end-to-end).
- **Peer avatars.** The host spawns a `CXrrPeerAvatar` per peer: `CActorMP` → `CActor`, section
  `[xrr_avatar]`, clsid `XRRAVATR`. It is actor-derived, not a stalker, and rides the engine's own
  remote-player machinery; the spawn strips `M_SPAWN_OBJECT_ASPLAYER`, so it is never *the* player. Its
  script clsid differs from `clsid.actor`, so vanilla `IsStalker` / `character_community` do not
  recognise it, and `xrr_patch_common.script` handles that per site. `register_player_dummy` /
  `release_player_dummy` keep the netid ↔ avatar id mapping; the id is the same on host and peer.
- **Mirror NPCs.** A peer spawns local copies of the host's online creatures. `MirrorRegistry` holds their
  per-id state, and their live state arrives in `ALIFE_NPC_STATE_BULK` (unreliable, delta-encoded each
  tick, with `AiStateMask` bits saying which fields are present; only set bits are serialised, and
  `PLAYER_RADIATION`, `PLAYER_LEAN`, `PLAYER_VEL` and `PLAYER_PHYS` are used only for avatars).

## XrrNetManager

`net/xrr_net_manager.{h,cpp}`. One instance for the whole process (`XrrNetManager::instance`, which
creates it on first call, `get`, `destroy`; `xrr_net_global_shutdown` in `net/xrr_net_init.cpp` destroys
it). The class comment states the contract: pointers into it stay valid, and `end_session` clears what
they point at. Lua sees it as `XrrNet()`, whose binds cover session, connection and config only (see
[Known gaps](#known-gaps) for the few strays).

**What it owns, by value**, each handed out whole through one accessor, never re-exported method by
method: `XrrPlayerManager m_players` (`get_player_manager`), `XrrPeerDb` (`peer_db`), the dispatcher
`XrrRpcDispatcher m_rpc`, the three broadcasters `XrrAiBroadcast` / `XrrPhysBroadcast` /
`XrrCorpseBroadcast` (`ai_broadcast`, `phys_broadcast`, `corpse_broadcast`), `OnlineBulkAccumulator`
(`online_bulk`), `MirrorRegistry` (`mirrors`), `XrrPlayerDummyRegistry` (`dummies`), `XrrPendingJoin`
(`pending_join`), `XrrPendingRestore` (`pending_restore`), and `XrrLink m_link`. `m_link` is declared
**last**: its constructor starts the poll thread, so every sibling must already exist, and its destructor
joins that thread before any sibling dies. The dummy registry cannot add or remove on its own:
`register_player_dummy` / `release_player_dummy` are its only writers (`friend class XrrNetManager` in
`player/xrr_player_dummy_registry.h`), because they also keep the mirror registry, map markers and the
wounded set in step. `m_rpc` and `m_link` stay private; the few outside needs go through named forwards
(`poll_boot_message`, `requeue_superseded_boot`, `close_peer_conn`), each commented with the reason.

**Its own state** is a handful of session flags (`m_is_host`, `m_game_loaded`, `m_live_sent`,
`m_host_directed_level_change`, `m_peer_chain_window`, the save/load cooldown), the actor-shot
accumulator (`note_actor_shot`, `take_actor_shots`), the scheduler's peer-view cache (`PeerView`,
`sched_peer_views`), queued join notices, the pending error, and the Lua session-flag mirror. The class has
no `std::thread`, `std::atomic` or `std::mutex` member. Most outside calls on it ask "who am I":
`is_host()` and `is_session_active()`.

**`lua_state()` is never cached.** It returns `ai().script_engine().lua()` on every call, because the
engine re-creates the VM on every new game and load. `sync_lua_session_flags` writes the Lua globals
`XrrSessionActive` / `XrrHosting` / `XrrPeerCount` / `XrrPeering` / `XrrOwnsWorld` only on change, and
is forced after a VM rebuild.

### `update()`

Every `CActor::UpdateCL` (the host actor and each avatar) calls it; only the first call per frame runs
(`m_last_update_frame`). It is a prologue that every machine runs, then one of two lists, picked by
role. With no session neither list runs.

**Prologue:** the frame dedup, `xrr_probe_frame`, `sync_lua_session_flags`,
`service_session_lifecycle` (accepts, disconnects, the Steam join, a requested or lost session;
returns false to abandon the tick), the pull and the join-flow dispatch, `maybe_host_auto_start` (the
only place hosting starts), then `live = m_game_loaded && g_pGameLevel` and, when live,
`check_coop_boot_landing`. These either work with no session or decide whether there is one. Then
`xrr_host()` → `tick_host`, else `xrr_peer()` → `tick_peer`.

**`tick_host(XrrHost&, L, live)`:**
1. When live: `replay_deferred_client_ready`, then `live` recomputed.
2. When live: `fire_pending_join_notices`, `dispatch_pending`, `drain_mirror_queues`, the vehicle
   host tick, the mounted-gun replay tick, `run_host_frame_polls`.
3. Always: `refresh_host_peer_views` (rebuilds with peers in a live world, clears otherwise),
   `run_host_broadcasts`, `flush_host_npc_edges`, `run_host_player_streams`, the squad host update,
   `update_host_connection_health`, the stats, the unpause edge.

**`tick_peer(XrrPeer&, L, live)`:**
1. Always, first: `shroud_reconcile` (the hold shroud's whole window is the load screen).
2. When live: `replay_deferred_load_level`, then `live` recomputed, because a replayed `LOAD_LEVEL`
   leaves the world.
3. When live: the pending-restore tick, `send_peer_live_if_settled`, `dispatch_pending`,
   `drain_mirror_queues`, the vehicle peer tick, the mounted-gun replay tick, `run_peer_frame_polls`.
4. Always: `run_peer_physics`, `tick_peer_world_entry`, `run_peer_player_streams`, the PDA update,
   the squad peer update, `update_peer_connection_health`, the stats.

After its recompute a list's `live` is fixed: a dispatch can flip `m_game_loaded`, and every later
gate in one tick must agree. The steps test liveness, peers and their own state, never the role: the
list proves it, and a module tick that needs the role takes the list's `XrrHost&` or `XrrPeer&`. A
tick with no role test inside (a drain of a queue only one role fills) keeps a plain signature and
sits in that role's list. `drain_mirror_queues` is a template over the role so the grenade drain
below it gets the host or the peer form. Two ticks have a second caller and keep their own test:
`xrr_creation_rows_host_tick` and `xrr_player_inventory_tick`.

The order inside each list is load-bearing (the creation rows first, weapon changes before slot
activations, the NPC lock timeout before the trade watchdog, edges before shells), so the lists stay
hand-written: a new tick is added by hand, in the list of the role that needs it.

A peer's link can drop on the poll thread between the role read and a later step. The rest of
`tick_peer` then runs on a dead link for that frame (`XrrLink::send_to_host` returns with no client
handle), and `service_session_lifecycle` ends the session at the top of the next one.

`pump_join_flow` is the join-flow half alone, for the loading pump where `update()` never runs.

### `end_session()`

The header says "Idempotent", and it is: it returns at once unless a session is active or the link holds a
parked lost connection (`m_link.has_parked_lost_conn()`, which keeps the mods-diff salvage running after
the session already reads inactive). Then, in teardown order:

1. `send_final_peer_reports`: the last pstor, m_data and report flushes.
2. `notify_and_close_peer_links`: `SESSION_RESET` to every peer, Lua `OnSessionEnd`, the peer's MCM
   overlay (`XrrMcmSync::end_session`), `close_session`.
3. `reset_session_flags`: the role and session flags, the shroud, the world entry
   (`xrr_world_entry_end_session`).
4. `end_world("session end", "session end")`, which runs `end_level` first.
5. `reset_session_modules`: the session steps.
6. `reset_owned_subsystems`: the player manager, the dummies, the peer views and crow set, the link's
   hand-off, the NPC broadcaster, the dispatcher flush. It runs after the module steps because several of
   them read the maps it clears.
7. `sync_lua_session_flags(true)`, `xrr_player_sync_reset`, and the session lifetime's end.

The reports and the peer notify read `m_is_host`, which `reset_session_flags` clears, so they come
first. `end_world` comes after the role is cleared on purpose: the session is over but the level is not,
so its level steps run as for a solo world that goes on. `reset_session_modules` holds only steps with a
side effect or an order constraint: the id leases and gear reservations returned, the possession queues,
the peer's lease pool and stash, the world-seed and squad-row queues, the PDA and squad spots and beacons,
the tags, map focus, the host transition, the wounded set and its render resources. Pure session state
is declared and ends with the session lifetime ([state lifetimes](#state-lifetimes)).
`set_game_loaded(false)` also runs inside step 2, nested: `OnSessionEnd` calls `xrr_session_cleanup`
(`xrr_core.script`), which calls `SetGameLoaded(false)`.

`request_session_reset()` defers the whole thing to the next `update()`, so
a session never tears down in the middle of a dispatch batch. `m_peer_save_load_cooldown_ms`,
`m_show_marks` and `m_last_update_frame` are deliberately not reset: a 3 s anti-spam window, the drawn-marks
state that `set_draw_player_marks` acts on as an edge, and the per-frame dedup key.

### Level teardown

Four seam functions on the manager (`net/xrr_net_level_change.cpp`, `end_session` in
`net/xrr_net_manager.cpp`) end the four [state lifetimes](#state-lifetimes); a wider one runs the narrower
one first. A level unloads in two phases ([threads-timing.md](../engine/threads-timing.md) has the level
loader):

- `end_level(level_reason)` (phase 1) runs `m_mirrors.begin_level_teardown()`,
  `m_dummies.drop_deferred_equipped()`, `clear_level_sync_state` (the level steps of the modules),
  `m_pending_restore.clear()` and `XrrHostTransition::reset_for_level()`, then ends the level lifetime.
  Callers: `on_host_level_change` (a hosting host's level change, with peers or without),
  `handle_session_reset` (a peer's
  `SESSION_RESET`; the session itself ends at the next `update()`), and `end_world`.
- `end_world(level_reason, world_reason)` runs `end_level`, then `xrr_world_seed_end_world` (the
  squad-row sets, under their lock) and `xrr::worldrows::peer_reset`, then ends the world lifetime.
  Callers: `xrr_level_on_host_save_load` (a host's save load, with or without peers), `handle_load_level`
  (every peer `LOAD_LEVEL`), and `end_session`. A host's world outlives its own level change, which runs
  `end_level` alone. It tests no role: each step clears host or peer state that is empty on the other
  role.
- `end_objects()` (phase 2) runs from `xrr_on_level_objects_removed` at the end of
  `CLevel::remove_objects`, after every `CObject` is destroyed: at `net_Stop` and at a same-level quick
  load, in a solo game too. It clears the mirrors and the dummies, ends the peer world
  (`xrr_peer_world_end`), forces the Lua session flags, runs `xrr_possession_end_objects` and
  `xrr_monster_ability_end_objects`, then ends the objects lifetime. It is not part of a session end.
- `end_session()`, [above](#end_session).

```mermaid
flowchart LR
    HLC["host level change<br/>on_host_level_change"] --> EL["end_level"]
    SR["peer SESSION_RESET<br/>handle_session_reset"] --> EL
    HSL["host save load<br/>xrr_level_on_host_save_load"] --> EW["end_world"]
    LL["peer LOAD_LEVEL<br/>handle_load_level"] --> EW
    SE["session end"] --> ES["end_session"]
    ES --> EW
    EW --> EL
    RO["CLevel::remove_objects done<br/>xrr_on_level_objects_removed"] --> EO["end_objects"]
```

The peer-world flag stays set until the objects die, or un-gated vanilla `UpdateCL` on a live mirror
crashes. The peer's entry phase is not reset by a seam: `handle_load_level` and `handle_session_reset`
enter the phase their teardown leaves. `handle_load_level` also keeps the two prunes only a `LOAD_LEVEL`
needs after its `end_world`: `XrrPdaSync::invalidate_stale_stash_anchors` and
`XrrSquadSync::invalidate_local_anchors`. The host's own transition writes `m_game_loaded = false`
directly in `on_host_level_change`, because the host never calls `set_game_loaded(false)` for its own
change.

## Outside the manager

The connection, each lifecycle and each replicated domain keep their state in their own object or
module, not on `XrrNetManager`. Before adding a member to the manager, find its home here.

| What | Where | Shape |
|---|---|---|
| Sockets, poll thread, GNS / Steam callbacks, handoff queues | `net/xrr_link.{h,cpp}` `XrrLink` | A concrete class. Its header says everything the poll thread and the callbacks reach is a member there, so the thread boundary is enforced by the type, not by a comment. The main thread drains it: `drain_accepts`, `take_disconnects`, `take_session_lost`, `take_client_connected`, `take_steam_join`, `drain_lost_connection` |
| One host level transition | `net/xrr_host_transition.h` `XrrHostTransition`, a file static in `net/xrr_net_level_change.cpp` behind `xrr_host_transition()` | One phase, `Steady` or `Transitioning`, written only by `enter()`, which logs each edge (`xrr_phase_log`). `begin()` once `LOAD_LEVEL` is out, `on_level_live` ends the transition and arms the settle deadline (`XRR_TRANSITION_SETTLE_MS`, a field beside the phase), `abort()` for a change that never began (barrier refusal in `xrr_level_change_refused`, or no peer left; inside a transition it changes nothing), the deferred `CLIENT_READY`, redirect counts, the save-load notify queue; `reset()` / `reset_for_level()`. The manager keeps one wrapper with content, `host_broadcast_settling()` |
| One peer's entry into a world | `net/xrr_world_entry.h` `XrrWorldEntry`, a file static in `net/xrr_rpc_join.cpp` behind `xrr_world_entry()` | join health, faction and eco tier, the boot latches, the await-bundle hold, the deferred `LOAD_LEVEL`, the held actor-state group, the hold shroud, and one `XrrEntryPhase` written only by `enter()`, which logs each edge (`xrr_phase_log`) and which readers ask through `booting()`, `behind_load_screen()`, `joined()`, `bulk_landed()`; `reset()` |
| The `LOAD_LEVEL` target | `net/xrr_pending_join.h` `XrrPendingJoin` | level, lvid, gvid, position, yaw |
| Rank and reputation, stats and condition blobs, peer vars | `sync/xrr_peer_report.{h,cpp}` | `xrr_peer_progress_poll`, `xrr_handle_peer_progress`, `xrr_send_peer_stats_restore`, `xrr_send_peer_condition_restore`; the reporters and vars are session state (`PeerReportSessionState`, `LocalPeerVarSessionState`) |
| Connection-health throttle | `net/xrr_net_health.{h,cpp}`, `xrr::nethealth` | the manager keeps only `update_host_connection_health` / `update_peer_connection_health` |
| Player-sync state | `player/xrr_player_sync.h` `XrrPlayerSyncState`, a file static behind `xrr_player_sync_state()` | reset by `xrr_player_sync_reset` |
| Teleport | `sync/xrr_teleport_sync.{h,cpp}` | the `TELEPORT_ALL` / `PEER_TELEPORT_REQUEST` pair, `XrrTeleportWire`, the dedup state (session state, `TeleportSessionState`) |
| Peer-proxy coordination | `player/xrr_peer_proxy.{h,cpp}` | free functions (`xrr_proxy_spawn`, `xrr_proxy_release`, `xrr_proxy_emit_join_sync_to`, …); the host actor's wire id is a file static |
| Level-transition writers and seams | `net/xrr_net_level_change.{h,cpp}`, `net/xrr_net_send_level.cpp` | `xrr_level_send_load_level`, `xrr_level_send_world_create`, `xrr_level_send_show_start`, `xrr_level_on_host_save_load`, `xrr_level_handle_peer_request`, … |
| The reflexive-broadcast guards | the module that owns each message | [Reflexive-broadcast guards](#reflexive-broadcast-guards) |
| The Lua bind table | `net/xrr_net_script.cpp` `xrr_script_register(lua_State*)` | one `module(L)[…]` for all seven accessors; not a class member |
| MCM and the actor's PDA record in Lua | `XrrMcm()`, `XrrPda()`; teleport and the blobs on `XrrPlayers()` | [the Lua side](#the-lua-side) |

Nearly every lifecycle latch here is host-only or peer-only, so each role gets one object with one
`reset()`. Three are neither: `m_game_loaded` (the manager's, raised in a solo game too),
`XrrWorldEntry::m_host_auto_attempted` (read by `maybe_host_auto_start` on any machine) and
`XrrHostTransition::m_notice_sent` (`xrr_join_notify_transition_pending` latches it on a peer as well).
Staggered lifetimes inside a role stay explicit. For example, `XrrWorldEntry` keeps the join faction apart
from `XrrPendingJoin`, because the engine's `ChangeLevel` path clears the target before the new level's
`on_game_load` reads the faction.

## State lifetimes

Co-op state ends with one of four lifetimes: a **level** (phase 1 of a level unload), a **world** (a
host's save load, a peer's `LOAD_LEVEL`), the **level objects** (every `CObject` destroyed) and a
**session**. The mechanism is `core/xrr_lifetime.{h,cpp}`; the seam functions are under
[level teardown](#level-teardown). The rule has three parts.

1. **One function ends each lifetime, and a wider one runs the narrower.** `end_session` runs
   `end_world`, which runs `end_level`; `end_objects` stands alone. Level state therefore dies with the
   session too, since a level goes on solo after it.
2. **Pure state declares its lifetime.** A module groups it into structs with default member
   initialisers and declares each in its own `.cpp` with `XrrPerLevel`, `XrrPerWorld`, `XrrPerObjects`
   or `XrrPerSession`. The wrapper registers itself at static init. The last statement of the seam
   function, `xrr_lifetime_end`, assigns a default value to every registered entry of that lifetime, in
   no stated order. Such state has no reset function and no list entry.
3. **A reset that does more than clear is an explicit, ordered step** named `xrr_<module>_end_<lifetime>`
   (`xrr_vehicle_end_level`, `xrr_possession_end_objects`, `xrr_tags_end_session`), called by hand from
   its seam function or the list it runs (`clear_level_sync_state`, `reset_session_modules`). A side
   effect (a send, a Lua call, an engine object stopped or freed, a map spot removed), an order
   constraint, or a clear that logs what it drops makes a step.

**Adding state to a module**, as `sync/xrr_npc_lock.cpp` does:
- group the fields by role and lifetime into structs with default initialisers
  (`HostNpcLockLevelState`, `PeerNpcLockLevelState`, and `NpcLockLevelState` for both roles);
- declare each in the `.cpp`, beside the functions that use it, with `core/xrr_lifetime.h` included:
  `static XrrPerLevel<PeerNpcLockLevelState> s_peer_level;`
- reach the fields through the wrapper (`s_host_level->locks`, or `*s_peer_level` for a reference);
- write no reset: the seam function ends it;
- if the end must also do something, write the `xrr_<module>_end_<lifetime>` step and call it at its
  place in the seam.

**A static is declared only if it passes three tests:** its reset is a pure clear to its initial value;
it is reset at exactly its lifetime's seams; and nothing between its old reset point and the end of the
seam function reads or writes it, including what the steps in between re-enter (Lua, engine release
hooks). One that fails the third stays in its step.

**Deliberately not declared:**
- survivors: the coop boot latch, `m_live_sent` (reset at the start of a world), the vehicle's
  `s_saved_seat`, PeerDb (it belongs to the loaded save), the dispatcher's drop sequences;
- state under a lock, whose clear takes the lock: the squad-row host sets, the link's hand-off, the
  dispatcher's queues;
- engine resources, where a default value would leak rather than free: the file-static sounds, the tag
  icons and the wounded shader held by raw pointer;
- the objects that hold two lifetimes: `XrrWorldEntry`, `XrrHostTransition`, `MirrorRegistry`,
  `XrrPlayerDummyRegistry`; each class comment says which seam function calls which method;
- state the beacon release in `XrrSquadSync::end_session` writes. Releasing a beacon that never went
  online fires the release hook at once, and its forget calls write `s_row_owned`
  (`sync/xrr_world_rows.cpp`) and the PDA stash's peer half inside `end_session`, after their steps:
  the third test fails, so both stay in their steps.

**None of the four lifetimes:** the broadcasters and player sync end with a "stream". `set_game_loaded(false)`
keeps its own resets (the peer's lease pool, the pending join, the three broadcasters,
`xrr_player_sync_reset`), and `on_host_level_change` and `xrr_level_on_host_save_load` reset the
broadcasters and player sync directly.

**The log line.** Each lifetime's end logs `[xrRazom] lifetime end: <lifetime> (<n> entries)`. The count
is the number of registered wrappers, fixed per build, and `objects` prints in a solo game too. Host and
peer of one build print the same counts; a different count means the linker dropped a translation unit.
xrRazom is a static library with no whole-archive link, so a wrapper lives in a `.cpp` that is linked for
other reasons, beside the functions that use it.

**Threads.** A lifetime ends on the main thread, inside a frame step or a loading event, while the game
thread is not running, so the unlocked writers on that thread (the creation-row and item-fact queues,
the task shadows) never race a reset. One path is unproven †: a silent level changer that sends
`M_CHANGE_LEVEL` from `shedule_Update` would run `on_host_level_change`, and its `end_level`, on the game
thread ([code_issues_to_revalidate.md](../plans/code_issues_to_revalidate.md#session-join-transitions-and-saves)).

## Routing primitives

The manager's public send surface (block "Routing primitives" in the header), which every writer uses.

**Reach** is a typed tier, `enum class XrrReach { Ready, World, Connected }`:

- `Ready`: peers past `CLIENT_READY`.
- `World`: adds peers that hold a row-built world but are not ready yet.
- `Connected`: adds every peer still joining.

`ready_conns(exclude, reach)` lists the connections. It returns a main-thread scratch buffer that the next
call overwrites, so never hold it across a nested send.

| Primitive | Reach and behaviour |
|---|---|
| `send_rpc_all`, `send_rpc_all_except`, `send_rpc_all_unreliable` | Ready. A joining peer must not get deltas ahead of its bulk |
| `send_rpc_all_incl_joining` | Connected; only for handlers that tolerate arriving mid-join |
| `send_rpc_world`, `send_rpc_world_to_conn` | World. A failed send to a world-subscribed, not-ready peer closes it, because its row-built world has nothing that would repair the lost delta |
| `send_rpc_to`, `send_rpc_to_conn`, `send_rpc_to_conn_unreliable` | one peer |
| `send_to_host_reliable`, `send_to_host_unreliable` | peer → host through `XrrLink::send_to_host`, which delegates to the dispatcher's send, so peer → host traffic is in the RPC-out stats |
| `send_up_or_fanout` | host `send_rpc_all`, peer sends up |
| `route_any_to_any` | host fans out excluding the originator (Ready, or Connected with `include_joining`), peer sends up. This and `send_up_or_fanout` reach the host through `send_to_host_reliable`, so there is one peer → host lane |
| `relay_player_state_to_all_except` | always Connected |
| `relay_raw_reliable_except` | Connected by default; with `World` it closes a not-ready peer whose send failed, like `send_rpc_world` |

Both relays forward an already-framed packet through `XrrLink::send_raw`, which bypasses the stats because
the packet was counted on its way in.

`XrrRpcDispatcher::send_reliable` / `send_unreliable` are static, so a writer can send without the manager
(`xrr_send_hello`, `net/xrr_net_handshake.cpp`, does).

## Adding a message

**Reuse before minting a slot.** Most new needs fit an existing message:

- a *sentinel flag* when the wire shape and the domain match exactly: `ALIFE_NPC_SCRIPT_ANIM` uses
  `flags = 0xFF` for "clear all";
- a *leading sub-action byte* to group variants of one domain: `MAP_SPOT_DELTA` (role, faction,
  smart-terrain and stash spots, add and remove), `MONSTER_ABILITY_EFFECT` (`effect_type`),
  `MONSTER_CONTROL_EDGE` (jump, rotation, psy and threaten edges).

A mod-compat fix that seems to need its own message almost always belongs to a class of mod behaviour;
design the one message that covers the class, and state that design before adding the row.

**A new message is four symmetric changes:**

1. **The row.** One line in `net/xrr_msg_table.h`, filed in its section: the name, the join-flow flag, the
   direction (`UP`, `DOWN` or `ANY`, from the primitives its writers send through), the short log name, a
   comment. The enum, the RPC-stats name, the join-flow set and the direction table are generated from it,
   so this is the only place a slot is declared ([the message table](#the-message-table)).
2. **The writer.** A free function in the message's owning domain module,
   `void xrr_<domain>_<verb>(XrrNetManager* mgr, …)` (`xrr_send_<domain>_*` is equally established),
   declared in that module's header and sending through `mgr->send_rpc_*()` / `mgr->send_to_host_*()`.
   It must not share a name with a bridge entry point: a bridge function and an implementation of the
   same name in one TU form an overload set, which is how `xrr_send_*` / `xrr_relay_*` / `xrr_on_*` names
   go wrong. It goes on `XrrNetManager` only if it must touch manager-private state, and its declaration
   comment names that state; adding a public accessor so it can leave does not count.
3. **The reader.** A case in the switch its direction names, in the domain's `net/xrr_rpc_*.cpp` or the
   residual pair in `net/xrr_net_rpc.cpp`: the `_up` switch for an `UP` row, the `_down` switch for a `DOWN`
   row, both for `ANY`. The handler is `void handle_x(XrrUp&)` or `void handle_x(XrrDown&)`
   ([inbound dispatch](#inbound-dispatch)).
4. **The Lua handler**, if Lua must see it: `xrr_net_client.script` (peer side) or
   `xrr_net_server.script` (host side).

**Payloads** are written and read with `XrrWriter` / `XrrReader` (`core/xrr_buf.h`).
`XrrRpcDispatcher::send_reliable` / `send_unreliable` prepend the `XrrMsgType` byte, so the payload
never contains it. The `netproto-reviewer` agent in `.claude/agents/` checks the four pieces against each
other.

## Writers beside readers

The filing rule is step 2 of [adding a message](#adding-a-message): a writer is a free function in its
domain module, and a manager method only if it must touch manager-private state. Two things it does not
spell out:

- **The destination is the domain module that parses the message**, so a protocol review finds writer and
  reader together (`netproto-reviewer` checks the pair). Usually that is one file:
  `sync/xrr_teleport_sync.cpp` holds the teleport pair; `sync/xrr_mutant_loot_sync.h` holds the
  `xrr_mutant_loot_send_*` writers beside `xrr_handle_mutant_loot`. Some domains split the send half into a
  sibling TU: `sync/xrr_alife_send.*` beside `net/xrr_rpc_alife.cpp`, `net/xrr_net_send_level.cpp` beside
  `net/xrr_rpc_join.cpp`, and the container writers in `sync/xrr_container_intent.cpp` /
  `sync/xrr_container_sync.cpp` beside their readers in `net/xrr_rpc_npc_trade.cpp`. The item-intent writers
  for the actor's own items are `net/xrr_item_intent_send.{h,cpp}` (`xrr_item_intent_pickup`,
  `xrr_host_item_intent_give` / `xrr_peer_item_intent_give`, `xrr_item_intent_gift_section`). There is no central send TU.
- **Some writers are bridge entry points**, so they carry a bridge name and have no domain header:
  `xrr_relay_npc_hit_to_peer` (defined in `net/xrr_rpc_npc_hit.cpp`), `xrr_send_grenade_throw` /
  `xrr_send_player_grenade_throw` (`sync/xrr_grenade_send.cpp`), `xrr_on_npc_sound_play`
  (`sync/xrr_sound_send.cpp`).

Senders that stay on the class for a private-state reason: `take_actor_shots` (the shot accumulator; each tick list sends its payload),
`stamp_peer_save_load_cooldown` (writes the cooldown), `send_peer_live_if_settled` (writes `m_live_sent`;
the only one whose declaration comment says so). The rest stay without one ([Known gaps](#known-gaps)).

## Inbound dispatch

`XrrRpcDispatcher::dispatch_one` (`net/xrr_net_rpc.cpp`) is a wrapper. It sets the current receive time
and sequence, builds the reader past the type byte, calls `dispatch_typed`, and logs the message as
malformed if the handler read past its end. `dispatch_typed` skips HELLO, then runs in four stages †:

1. **The role, asked once.** Hosting (`xrr_host()`), `dispatch_typed` resolves the sender's netid from the
   connection and builds an `XrrUp` (`net/xrr_dispatch_ctx.h`: the host context, that netid, the
   connection, the reader, the raw packet, the Lua state) for `dispatch_up`. A connection with no player
   record, which is a peer that left with messages still queued, is dropped there
   (`note_unknown_sender`), so `XrrUp::sender` is never 0. As a peer with a live link (`xrr_peer()`), it
   builds an `XrrDown` holding the `XrrPeer` for `dispatch_down`. With neither, which is a peer whose
   link dropped and has not been torn down yet, the message is dropped (`note_no_session`). Both drops
   log once per type. Every handler takes one of the two contexts and tests neither the role, the
   session nor the sender.
2. **That role's gates**, before the chain.
   - Host, `CLIENT_READY` only (`host_holds_client_ready`): the report-discard test
     (`host_client_ready_passes_discard`) drops one from a peer whose reports are being discarded after a
     save load unless it names the loaded level or `fake_start`; the host then defers it while settling or
     before the m_data prime.
   - Peer: the actor-state hold (`peer_holds_actor_state`, `is_actor_state_msg`), and with a boot in
     flight `LOAD_LEVEL` is held (`peer_defers_boot_msg`); `WORLD_CREATE` and `WORLD_ROWS` are held only
     behind an already-held `LOAD_LEVEL`, and otherwise run inline because the boot waits for them.
3. **The `ITEM_INTENT` op switch**, first in each chain. `dispatch_item_intent_up` routes every op:
   container ops to `xrr_handle_container_intent` and buy and sell to `xrr_handle_trader_intent` (both
   `net/xrr_rpc_npc_trade.cpp`), add / remove / mutate to `xrr_handle_inv_item_op`, ground take and drop
   to `xrr_handle_player_item_pickup` / `_drop` (`net/xrr_rpc_player_sync.cpp`), and give to
   `host_give_item`. `dispatch_item_intent_down` takes a give alone (`peer_receive_gift`).
4. **The switches, by direction.** The per-domain pairs are chained, each returning false for a message
   that is not its own: `xrr_dispatch_join_up` / `_down`, and the same pair for `alife`, `player_sync`,
   `world`, `pda` and `npc_trade` (in `net/xrr_rpc_*.cpp`); `dispatch_residual_up` / `_down`
   (`net/xrr_net_rpc.cpp`) hold the rest. A row's case sits in an `_up` switch, a `_down` switch or both
   by its `dir`, so a message that arrives against its direction has no handler: it ends in
   `note_no_case`, which logs `"![xrRazom][RPC] %s (0x%02X, declared %s) has no case on the %s —
   dropped"` once per type and role. A handler that ran on both machines is a host function and a peer
   function, usually over a shared apply; a host relay stays in the host function. A sub-action byte
   whose values travel different ways is cut the same way inside the handler (`MAP_SPOT_DELTA`,
   `MAP_MARK`, `MONEY_TRANSFER`, `TRANSITION_PENDING`, `PEER_PSTOR`, `PLAYER_NAME_CHANGE`, `MUTANT_LOOT`),
   and a sub-action on the wrong side logs there.

`NPC_EDGE_BATCH` unpacks its three inner types itself and hands each entry an `XrrDown` with no
connection. Older docs that say "the `dispatch_one` switch case" mean a case in one of these switches.

## The message table

`net/xrr_msg_table.h` declares every `XrrMsgType` slot, one row each. **Rows carry no wire value:** the
compiler numbers them in row order, so adding a message is one row with nothing to look up or bump, and
deleting or moving a row is equally free. `xrr_msg_table_fingerprint()` hashes the row order into HELLO,
and the host rejects a peer whose table differs. One row is pinned: HELLO itself is matched by its raw
first byte before that check can run, so it stays row 0. The mechanics:

- A row is `XRR_MSG(name, jf, dir, short_name)`: the enum name, the join-flow flag, the direction, the
  RPC-stats name. The macro is fixed-arity, because the project does not set `/Zc:preprocessor` and MSVC's
  traditional preprocessor mishandles variadics.
- `dir` is an `XrrDir` (`net/xrr_net_rpc.h`): `UP` for a message only a peer sends to the host (`send_to_host_*`),
  `DOWN` for one only the host sends to peers (`send_rpc_*`, the join bulk), `ANY` for one sent both ways or
  through `send_up_or_fanout` / `route_any_to_any`. A row whose sub-actions travel in different directions
  is `ANY`. The direction decides which switch holds the row's case ([inbound dispatch](#inbound-dispatch));
  the table itself is read only to name the declared direction in the no-case log line.
- The file has no include guard. Each expansion site defines and undefines `XRR_MSG`: the enum in
  `net/xrr_net_rpc.h`; the short-name list (`k_all_shorts`), the hash (`xrr_msg_table_hash`), the name
  lookup (`xrr_msg_type_name`), the direction table (`xrr_make_dir_table`) and the join-flow table in
  `net/xrr_net_rpc.cpp`. A type byte past the last row reads as `ANY` in the direction table. An
  `__INTELLISENSE__` stub keeps the standalone parse quiet.
- `static_assert`s in `net/xrr_net_rpc.cpp`: the row count is at least 100 (an empty or partial expansion
  fails the build), short names are unique, and `HELLO` is 0.
- The fingerprint (`xrr_msg_table_fingerprint`) is FNV-1a over the row names in order, each name suffixed
  with `+` when its `jf` flag is set and followed by its `dir` token, so the join-flow flags and directions
  are covered too; the short names are not.
  `xrr_send_hello` sends it after the config fingerprint; `xrr_on_hello_received` rejects a mismatch with
  `ui_xrr_version_mismatch`, since to the player a table skew is a version skew.
- RPC stats are an array of 256 entries indexed by the raw type byte (`by_type`), so nothing needs the enum
  dense.

## The handshake and the protocol version

`net/xrr_net_handshake.cpp` owns the HELLO exchange. HELLO's first byte is `XRR_PROTOCOL_VERSION`,
defined only in that file; read it there rather than quoting a number. Changing the message *set* needs no
bump, since the table fingerprint covers it, but changing an existing message's payload, or HELLO's own
shape, does, so a stale install is turned away instead of misreading.

HELLO also carries a `u32` config fingerprint, computed once in `xrr_local_config_fingerprint()`: a CRC32
over the merged `pSettings` without the per-install `[string_table]` section, plus the load-time rewrite
files ([session_lifecycle.md](session_lifecycle.md#connect-the-hello-checks)). The host closes the connection of a peer whose fingerprint differs (a
mod or add-on mismatch). The reason reaches the peer's main menu through `m_pending_error`, which
`xrr_menu.script` polls with `PendingError()` in its `Update`.

## `u64` across the Lua boundary

luabind passes a `u64` through a `lua_Number`, a double, and a real Steam id (about 57 bits) loses its low
bits past the 53-bit mantissa ([lua-script-env.md](../engine/lua-script-env.md), luabind binding rules).
Netids therefore cross as decimal strings, with the helpers in `core/xrr_lua_call.h`:

- `xrr_lua_push_u64_str(L, v)` pushes one from an RPC handler;
- `xrr_str_to_u64(s)` parses one from a luabind `pcstr` parameter;
- a luabind function that returns one formats it into a function-static `char buf[32]` with `snprintf`
  and returns `const char*`; luabind copies it into a Lua string before returning.

Never `lua_pushnumber(L, (lua_Number)netid)`, and never a `double netid` parameter.

## Reflexive-broadcast guards

"Don't echo what you are applying from the wire." Each guard is a file static in the module that owns the
message, read through a function:

- **Info portions.** `InfoPortionApplyScope` sets `s_applying_remote_info_portion`, read by
  `xrr_applying_remote_info_portion()` (`net/xrr_rpc_join.{h,cpp}`).
- **Achievements.** `AchievementApplyScope` sets `s_applying_remote_achievement`, read by
  `XrrAchievementSync::applying_remote()` (`sync/xrr_achievement_sync.{h,cpp}`).
- Lua reads both through `XrrPda():IsApplyingRemoteInfo()` / `IsApplyingRemoteAchievement()`.
- **News.** `XrrNewsBroadcastSuppress` and `XrrNewsBroadcastShare` (`net/xrr_rpc_world.{h,cpp}`) are
  **depth counts**, not bools, because they wrap arbitrary re-entrant Lua: a bool's inner scope would
  re-enable broadcast under a live outer one. Lua enters them only through `xrr_without_news_broadcast(fn,
  …)` / `xrr_with_news_broadcast(fn, …)` (`lua_news_scope`, `net/xrr_net_script.cpp`). Which news crosses
  is [quest_task_sync.md](quest_task_sync.md)'s subject.

Two rules hold for the news scopes:

- **`lua_error` is raised outside the scope block** (commented in `lua_news_scope`). x64 LuaJIT unwinds a
  Lua error as a foreign SEH exception, and under `/EH-` MSVC runs no destructor, so an error raised inside
  would pin news off for the whole process.
- **The message handler is a print-only traceback (`news_scope_traceback`), not
  `CScriptEngine::lua_pcall_failed`.** That function `Debug.fatal`s in builds without `XRAY_EXCEPTIONS`
  (`xrServerEntities/script_engine.cpp`) and would turn an error an outer `pcall` catches into a crash.

## Item and container modules

Which file owns what; the mechanisms are in [item_sync.md](item_sync.md) and
[world_sync_objects.md](world_sync_objects.md). The split is by side and concern: shared vocabulary, host
emit, peer apply, join.

| File | Owns |
|---|---|
| `sync/xrr_item_facts.{h,cpp}` | The shared vocabulary of the fact channel (`ITEM_SPAWN` / `MOVE` / `REMOVE` / `STATE`). Includes the one parent classifier both ends ask (`xrr_classify_holder`, `XrrHolder`), the live-container classifier `xrr_container_kind`, `XrrItemPlacement`, the frame-clocked queue shape (`XrrDeferred` + `xrr_drain_deferred`: waits a frame, retried per tick, dropped loudly at its deadline), the log budget `xrr_log_budget`, and the level step `xrr_item_facts_end_level` (the host's and the peer's censuses; the fact queues and the in-flight intents are `XrrPerLevel` state) |
| `sync/xrr_item_facts_host.{h,cpp}` | The host's emit side: every entry point is a no-op off-host, outside a session or with no world (`host_session()`). The suppression ledger, channel membership (`xrr_item_rides_world_channel`), the engine seams (`xrr_on_world_item_*`, `xrr_on_item_created_in_parent`, …), the one `ITEM_SPAWN` writer, `ITEM_STATE` broadcast, eager box loot, `xrr_item_facts_host_tick` |
| `sync/xrr_item_facts_peer.{h,cpp}` | The peer's apply side: the fact handlers, parent resolution, ground copies, parented spawns and their park queue, placement fixups. A copy that cannot take a fact is kept, not replaced; ids are the host's on both machines |
| `sync/xrr_item_join.{h,cpp}` | Player inventories only (`xrr_send_join_player_items`); everything else reaches a joiner as rows (`sync/xrr_world_rows.*`) and, mid-session, as creation rows (`sync/xrr_creation_rows.*`) |
| `sync/xrr_possession.*` | The parent-transfer verbs (`xrr_transfer_item` on the host, `xrr_move_item` on the peer) |
| `sync/xrr_item_snapshot.*` | `XrrItemSnapshot`, `xrr_spawn_item_with_snapshot` |
| `sync/xrr_item_se_data.*` | Per-item Lua state that travels with an item |
| `sync/xrr_entity_release.*` | Online-safe teardown: `xrr_release_entity`, `xrr_destroy_client_object` (Lua keeps the name `xrr_force_destroy_object`, bound to a gated wrapper) |
| `sync/xrr_container_sync.{h,cpp}` | The open channel, peer request to host answer: `CONTAINER_OPEN` → `CONTAINER_READY` (flags, money, trade config; items never ride it). Host `xrr_send_container_ready` with the deferred box and trader replies, peer `xrr_receive_container_ready`, UI refresh, synced-container TTL, the open-partner refresh, the deferred item-props queue |
| `sync/xrr_container_intent.{h,cpp}` | Every container `ITEM_INTENT` op (its inbound switch, `xrr_handle_container_intent`, is in `net/xrr_rpc_npc_trade.cpp`). Peer: the in-transfer suppression map, routing seams (`xrr_route_transfer_item`, `xrr_route_ground_pickup`, `xrr_route_weapon_unload`), per-frame take batching (a Take-All is one message per container), the put notify, detach / mutate / unload / disassemble. Host: `xrr_held_item_by_id` + `XrrItemResolve` (shared with `sync/xrr_trade_sync.cpp`), the take / put apply and the host halves |
| `net/xrr_item_intent_send.{h,cpp}` | The `ITEM_INTENT` send half for the actor's own items |

Shape rules that keep this split from collapsing back into one file:

- **Two kind vocabularies, never merged.** `XrrSnapKind` (`Box`, `Corpse`, `Npc`,
  `sync/xrr_container_sync.h`) is the open / ready kind byte; `XrrIntentContKind` (`XRR_CONT_BOX`,
  `_CORPSE`, `_GROUND`, `_NONE`, in `net/xrr_net_rpc.h`) is the intent's. Value 2 means a different thing in
  each, and no code converts one into the other; the deferred box send stores a plain 0 / 1 and re-types it
  as `XrrSnapKind` in `xrr_tick_deferred_box_send`.
- **`xrr_container_kind` is not `xrr_classify_holder`.** The holder classifier answers Player for a peer
  avatar before liveness; the container classifier answers Corpse for a dead one, which is what lets a peer
  loot a dead peer.
- **`sync/xrr_item_facts.h` does not include `net/xrr_net_rpc.h`**, which would pull the Steam headers in
  through `xrr_transport.h`. It forward-declares `XrrIntentContKind` with its fixed underlying type. The
  classifier sits there rather than in the intent header so that facts-host and the intent TU need not
  include each other.
- **The container deferrals stay millisecond-clocked**, per queue, rather than moving onto the
  frame-clocked `xrr_drain_deferred`. Changing the clock would change timing by frame rate inside a join
  window.
- **Two suppression ledgers with the same 2 s TTL**: the intent's in-transfer map and the facts-host
  sender exclusion. They answer different questions, so both stay. The intent map expires on its own tick
  (`xrr_tick_container_suppression`), because `xrr_tick_intent_takes` returns on an empty batch.
- **A bridge function and a same-named implementation never share a TU** ([CLAUDE.md](../../CLAUDE.md)).
  That is why the id-taking teardown is `xrr_destroy_client_object`: the bridge already declares
  `xrr_force_destroy_object(CObject*, const Fvector&)`.

## The Lua side

xrRazom's scripts are in `xrRazom/gamedata/scripts/`; `ls` it for the set. The anchors:

- `xrr_core.script`: init, module registration, the seeds of the five session globals
  (`XrrSessionActive`, `XrrHosting`, `XrrPeerCount`, `XrrPeering`, `XrrOwnsWorld`, which C++ rewrites
  on change), the functions `XrrIsConnected()` and `XrrWillHost()`, the role wrappers, and
  `bind_avatar`, the avatar's binder (wired through `[xrr_avatar] script_binding`).
- The role wrappers `xrr_wrap_host(owner, key, fn)` and `xrr_wrap_session` replace `owner[key]` with a
  function that runs `fn(orig, ...)` while the role holds and the original otherwise; the role is
  read per call, since hosting starts and stops inside one VM. Peer-only behaviour is installed, not
  tested: a peer VM stays a peer VM until it unloads, so it goes in under `if XrrPeering then` at
  `on_game_start` and there is no `xrr_wrap_peer`.
- `xrr_callbacks.script`: lifecycle callbacks such as `actor_on_first_update`.
- `xrr_net_client.script` / `xrr_net_server.script`: peer-side and host-side RPC handlers.
- `modxml_xrr_options.script`: the Settings → xrRazom Co-op pages and the keybind group. The settings are
  engine console variables (`core/xrr_settings.h`, registered in `console_commands.cpp`), not Lua state:
  read one with `get_console_cmd`, write one with `exec_console_cmd` and `cfg_save`.
- `xrr_menu.script`: the main-menu host and join UI, patched onto vanilla's `ui_main_menu.script`.
- `xrr_patch_*.script`: per-domain patches of vanilla scripts; patches of third-party mods are in
  `mod_patches/`, which the build flattens into one `scripts\` folder.

The accessors are registered in `net/xrr_net_script.cpp`. Their methods are in [lua_api.md](lua_api.md);
what backs each one:

| Accessor | Backed by |
| --- | --- |
| `XrrNet()` | `XrrNetManager` (session, connection, config only) |
| `XrrPlayers()` | a facade over `XrrNetManager` |
| `XrrMirrors()` | a facade over `XrrNpcInfoSync` (the companion roster) |
| `XrrAlife()` | a facade over `XrrNetManager` |
| `XrrWorld()` | a facade over the sync modules |
| `XrrMcm()` | a facade over `XrrMcmSync` |
| `XrrPda()` | a facade over the achievement, route, encyclopedia, info-filter and PDA syncs |

There is no `_G.GameManager` global; scripts call the accessors directly.

Two rules shape what goes where. **No DLL → Lua → DLL round-trips:** a Lua callback that C++ fires and
whose only work is to call back into C++ is a loop, and the logic moves to C++. **Heavy sync logic is
C++:** Lua keeps callbacks, MCM and thin wrappers, and a Lua prototype is promoted once it needs
performance, stability or isolation from the scripting environment.

## Decisions that stand

**No layered architecture.** No interfaces with one implementation, no DI container, no service or
repository layer, no `INetManager`, no sender class or grown send interface.
- Each such interface would have exactly one implementation.
- Virtual dispatch would sit on per-tick paths: the NPC bulk runs per NPC per frame.
- It fights an engine that is C with classes, which xrRazom has to align with.
- The one send interface that existed (`XrrSendChannel`) got no uptake and was deleted rather than grown.
- What does port from those patterns is lifecycle-scoped ownership, explicit dependencies and an
  executable seam, and the code takes those instead.

**The bridge stays flat.** One header of free functions is the only boundary the engine sees. Never wrap
it in objects.

**The dispatch switches stay.** A tag-to-handler switch compiles to a jump table; a registration map would
add indirection on the inbound path. The protocol is not in one place: it is spread over the pre-gates,
the per-domain dispatchers and a residual switch, so don't claim otherwise.

**Free functions grouped per domain; `sync/` split by domain.** Split by who owns the state, never by
architectural layer. Measure a split by whether its state and logic can be named and whether it makes a
defect class impossible, not by line or method count.

**A filing rule, not a relocation, stops the class regrowing.** What grew on `XrrNetManager` was stateless
senders, and no one-off move fixes a growth rate. The rule ([adding a message](#adding-a-message), step 2) did:
writers live beside the reader TU. Adding a public accessor so a sender can leave does not count as a
private-state reason.

**A complete domain gets a file; orphan fields do not.** A new module is right when its logic, its
serializer, its wire pair and its state travel together; `sync/xrr_teleport_sync.*` is the example. A file
that only re-parks a field whose logic lives elsewhere is not.

**State splits by role.** Nearly every lifecycle latch is host-only or peer-only (the three exceptions
are listed under [Outside the manager](#outside-the-manager)), so `XrrHostTransition` and
`XrrWorldEntry` each own one role with one `reset()`. Join and level change are one cluster (a transition
is a re-join, and both write the same latches), so they were not split from each other. A disconnect is
cross-cutting by nature and stays on the manager (`drain_pending_disconnects`).

**`update()` and `end_session()` are a cross-cut, not a responsibility.** By construction they touch most
state, and extracting them would mean extracting everything. Their steps are named instead.
`update()` routes its named steps by role (`tick_host`, `tick_peer`). `end_session()` keeps ordered steps
for everything with a side effect or an ordering constraint, with the order stated where it matters;
pure state leaves the lists and declares its lifetime ([state lifetimes](#state-lifetimes)).

**`end_session` is idempotent by a derived predicate, not a latch.** A repeat call would otherwise run
peer-only branches with `m_is_host` already false and fire `OnSessionEnd` twice.

**The singleton stays.** Passing `XrrNetManager* mgr` into a writer is a filing and explicitness choice,
not decoupling.

**Lua facades split by domain owner, never renamed.** `XrrNet()` keeps session, connection and config;
anything else goes to the facade of the module that owns it (`XrrMcm()`, `XrrPda()`, `XrrPlayers()`). A
renamed catch-all would refill the way `XrrNet()` did.

**Hand out owned objects; never re-export them member by member** (`mgr->pending_join().x()`, not
`pending_join_x()`). A run of forwards on the class is the sign of an unextracted unit. Fix it by
extracting the unit, never by reordering access blocks to look tidy. To decide whether a member can leave,
read its body: a member can leave only if every field it names has a public accessor. Also check its bare
calls. A bare call to another member that still compiles because a same-named free function is visible
silently runs a different function.

**Routing refusals.**
- Don't collapse `send_rpc_all` into `send_rpc_all_except(Invalid)`: every common call site would then
  spell out the invalid handle.
- Don't merge the `send_to_host_*` pair into one with a bool.
- Don't factor the shared prefix of the `LOAD_LEVEL` / `SHOW_START` writers: that would couple two
  independent wire formats.
- The relays reach joining peers on purpose: a mid-join peer still needs a relayed packet. Filtering them
  would be a behaviour change, not a dedup.

**`on_host_level_change` keeps its raw `m_game_loaded = false`.** A narrow setter would be a third spelling
of `set_game_loaded(false)`. Splitting `set_game_loaded`, the hinge between world entry, host transition and
broadcasts, was refused as standalone work.

**Slot numbers are not kept stable.** With no value column and the fingerprint in HELLO ([the message
table](#the-message-table)), a
stable-numbers policy and retired-slot placeholders buy nothing; don't reintroduce them.

**Migrations are hard cut-overs.** A migration is one gated stage per commit, each deleting what it
replaces, and never two models behind a runtime flag. The possession rewrite is the example. It replaced
four destroy-and-re-mint channels with one parent transfer of the host's item, in stages, and each stage
retired the machinery it superseded.
- A session flag would have doubled every possession seam: drop, pickup, container take and put, trade,
  death loot, PeerDb restore, avatar materialise and the `flCanSave` toggles.
- Both readers would have stayed on the wire.
- Host and peer would have had to agree on the flag, and bugs would hide in how the two models interact.
- The rollback unit is `git revert`. No legacy toggle exists in `core/xrr_settings.h` or
  `console_commands.cpp`.

**A move is behaviour-neutral.** A migration commit changes no wire and no Lua surface, and carries no fix
along: a migration that is also a fix is neither. Review it as a diff under a stated transform. Where a moved
sender has to replace private access with a public route, check that the route gates the same way:
`send_rpc_all` adds an `is_ready` filter that a raw per-peer loop does not. Gate a commit that moves state
with a second world entry, because a slip in reset code stays silent until re-entry.

## Known gaps

**Filing-rule residue.**
- **Senders on `XrrNetManager` with no private-state reason:**
  - `rpc_sleep_request` and `rpc_sleep_begin`;
  - `send_peer_quicksave_request`, `send_peer_load_last_save_request` and `broadcast_game_saved`;
  - `send_client_ready` (in `net/xrr_net_send_level.cpp`);
  - `send_peer_goodwill`. Every input it reads has a public accessor, and its only caller is
    `sync/xrr_relation_sync.cpp`, which already holds the reader.

  They are owed a move to their domain modules.
- **A few `XrrNet()` binds are not session or connection:** `PackI18nText` / `UnpackI18nText`,
  `ResyncDifficulty`, `SetClientCreateGate`, `PendingJoinFaction`, `HostEcoTier` (`net/xrr_net_script.cpp`).
- **Units on the class that could be modules:**
  - the three broadcasters plus the actor-shot accumulator;
  - the scheduler peer-view cache (`PeerView`, `refresh_sched_peer_views`), still a member of the
    manager though read only by `net/xrr_sched_views.cpp`;
  - `set_pending_join_steam64` forwarded from `m_link`.
- `OnlineBulkAccumulator` holds a back-reference to the manager (`m_online_bulk{ *this }`,
  `sync/xrr_online_bulk.h`).
- `xrr_player_sync_state()` returns a mutable reference: any caller can write player-sync state.

**Lifecycle untidiness.** Nothing here is a live defect; each is a review hazard.
- **Resets outside the four [lifetimes](#state-lifetimes).** The "stream" resets (the three
  broadcasters, player sync) run from `set_game_loaded(false)`, `on_host_level_change` and
  `xrr_level_on_host_save_load`, owned by none of the seam functions. A host level change resets the
  physics and corpse broadcasters twice under two names: directly, and through `xrr_physics_end_level` /
  `xrr_corpse_end_level` in `end_level` (the first also stops the peer's telekinesis effects).
- **`set_game_loaded(false)` runs nested inside `end_session`**, through Lua `OnSessionEnd` →
  `xrr_session_cleanup`, in the middle of the teardown.
- **The steps are still hand-listed** in `reset_session_modules` and `clear_level_sync_state`. Pure state
  can no longer miss its reset, but a missing step is caught only by review.
- **Several predicates mean "the peer is in the world":** `is_join_complete` (true solo and on the host),
  `world_sync_ready`,
  `XrrWorldEntry`'s phase sets (`behind_load_screen` / `bulk_landed` / `booting`), `m_game_loaded`,
  `XrrPlayerManager::is_ready`, `has_character`. A `game_live` step runs behind the load screen unless it
  also tests `xrr_world_entry().behind_load_screen()`. `dispatch_pending`, the mirror drains, the restore
  tick and `PEER_LIVE` run there on purpose; a step that shows or plays something tests it.
- **"Not handleable yet" has three owners with three replay rules:** the dispatcher (queue, join-flow
  resplice, boot cut), `XrrWorldEntry` (deferred `LOAD_LEVEL`, newest wins; the actor-state hold) and
  `XrrHostTransition` (deferred `CLIENT_READY`).
- **Ordering constraints are held by comment and position, none asserted.** Examples: `flush_edges` before
  `flush_npc_shots` in `flush_host_npc_edges`, the close reason before the session-lost store in `XrrLink`,
  and the `end_session` step order.
- **Long multi-job bodies:**
  - `handle_load_level` and `handle_client_ready` (`net/xrr_rpc_join.cpp`);
  - `xrr_level_on_host_save_load` (`net/xrr_net_level_change.cpp`);
  - `set_game_loaded(bool)`, which is still two procedures under one name.
- **"Who is connected"** is `peers()` on the host (host-populated only) and `XrrLink::is_peer_connected`
  on a peer, joined in `has_active_peers`.
- **`XrrRpcDispatcher::m_mutex` looks vestigial.** `enqueue` is called only from `pull_inbound_messages`
  and the only `queue_size()` caller is a log line in `XrrNetManager::set_game_loaded`, both on the main
  thread.
- `mirrors()` is a public mutable sub-object. `xrr_physics_end_level` and `xrr_corpse_end_level` reach
  through the singleton to reset objects the manager owns.

**Protocol and streams.**
- **No writer ↔ reader symmetry audit has been run.** Nobody has checked every domain writer against its
  reader in `net/xrr_rpc_*.cpp` / `net/xrr_net_rpc.cpp`, or built the `AiStateMask` bit × field-width table.
  Only spot checks exist.
- **Two unreliable streams carry no sequence check.** The NPC bulk (by `server_tick`, `last_tick` in
  `mirror/xrr_mirror_apply.cpp`), `PHYS_STATE_BULK` (`sync/xrr_physics_sync.cpp`), `CORPSE_POSE`
  (`sync/xrr_corpse_sync.cpp`), `VEHICLE_STATE` (`xrr_kin_push`, `take_state`), `HELI_STATE` (by its host
  stamp, `xrr_handle_heli_state`) and `PLAYER_STATE` (`CXrrPeerAvatar::accept_state_seq`) drop reordered
  packets. `ARTIFACT_POS` and `MOUNTED_GUN_STATE` do not; a late one gives one wrong correction or aim
  frame, which the next packet overwrites.
- **The NPC bulk stretches emit intervals under overload.** Past `XRR_EXTRACT_CEIL` extractions or a full
  packet (`ai/xrr_ai_broadcast.*`), every NPC's interval grows by the same factor (roughly, with
  several peers), latest first
  ([npc_mirror_sync.md](npc_mirror_sync.md#host-one-tick)). `late=` in `[xrr-stats]` measures it.

**Peer-side world logic is muted by enumeration.** Stalker planners never run on a peer, but binder-driven
Lua that authors world state still does. `xrr_patch_client.script` mutes it row by row, so a mod's new
world-authoring Lua runs on the peer until it gets a row, or until the C++ create gate
(`xrr_client_alife_create_blocked`, `sync/xrr_entity_release.cpp`) refuses its spawn.

**Later investigation: a C++ test seam.** There is no executable C++ test. Tests today are the in-game
Lua harness (`test.ps1`, `tools/xrr_test/`). A unit-test exe was sketched but never built: it would test
`XrrWriter` / `XrrReader`, `xrr_str_to_u64`, the pstor key and patch math and the NPC delta encoder. The
recipe:
- Compile the tested `.cpp` into the harness; never link `xrRazom.lib`, or a green run could be testing
  stale code.
- Link the prebuilt `xrCore.lib` with `/LTCG`, and stub the few symbols xrCore needs from upward modules.
- Assert on return values, never on `VERIFY`.
- Testing the delta encoder needs `AiStateMask` moved out of `net/xrr_net_rpc.h`, whose includes pull in
  the Steam SDK.
