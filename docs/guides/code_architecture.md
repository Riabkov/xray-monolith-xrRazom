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
sequencer that runs `update()` and `end_session()`, and the connection lists the sends in
`net/xrr_send.h` fan out over. State that lives through a lifecycle is split by role, not by layer: `XrrLink` for the socket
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
- [The sends](#the-sends)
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

- **core/**: serialisation, Lua glue. `xrr_engine_bridge.h` (every `bridge/` header at once, for
  xrRazom's own files), `xrr_buf.h` (`XrrWriter` / `XrrReader`), `xrr_lua_call.h` (`u64`-safe Lua helpers),
  `xrr_settings.h` (the co-op settings, which are engine console variables), `xrr_console_commands.cpp`
  (every `xrr_*` console command, registered from the engine's `CCC_RegisterCommands`).
- **bridge/**: the bridge's declarations, one `xrr_bridge_<area>.h` per area (`core` predicates,
  `creatures`, `world`, `items`, `social`, `session`, `player`, `vehicles`), each includable alone after `stdafx.h`.
- **net/**: transport and RPC. `xrr_msg_table.h` (one row per message), `xrr_send.*` (every send,
  [the sends](#the-sends)), `xrr_net_rpc.h` (`XrrMsgType`, `XrrDir`, `XrrReach`, `XrrRpcDispatcher`; a message's payload enums are in its domain's header, the shared ones in
  `ai/xrr_ai_flags.h`, `core/xrr_item_wire.h` and `core/xrr_id_space.h`, none of which includes the
  transport), `xrr_net_rpc.cpp` (the `dispatch_typed` chain and the residual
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

- **C++17, written like the file around it.** Every project builds `stdcpp17` on MSVC v145, so no C++20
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

Engine files include the `bridge/xrr_bridge_<area>.h` headers, only the areas they call, and nothing
else of xrRazom. The headers are declaration-only and each stands alone after `stdafx.h`, which
supplies the engine types they name: `core` (the predicates),
`creatures`, `world`, `items`, `social`, `session`, `player`, `vehicles`. `core/xrr_engine_bridge.h`
includes all eight and is for xrRazom's own files; an engine file that included it would recompile on
every bridge edit. A new bridge function goes into the header of its area, and its engine caller adds
that header if it does not include it yet. Two deliberate exceptions, each commented as a non-bridge
include: `xrEngine/x_ray.cpp` also includes two declaration-only boot
headers, `net/xrr_net_init.h` (`xrr_net_global_init` / `xrr_net_global_shutdown`) and `net/xrr_steam.h`;
`xrServerEntities/object_factory_register.cpp` includes `player/xrr_peer_avatar.h`, because its `ADD`
row needs the complete `CXrrPeerAvatar` type. No engine file includes `net/xrr_net_manager.h`, and inside
xrRazom only `.cpp` files include it, never a header.

**A widely included engine header declares its one bridge function itself** instead of including the
bridge, so a bridge edit does not recompile everything that header reaches: `xrServer.h`
(`xrr_lease_draw`), `stalker_animation_manager_impl.h` (`xrr_peer_world_live`), `monster_state_attack_inline.h` and
`bloodsucker_vampire_inline.h` (`xrr_is_player_dummy`), and `xrEngine/device.cpp`
(`xrr_session_active`). Each copy must stay equal to the bridge's line. A copy that drifts fails the
link, because MSVC's decorated names carry the parameters and the return type.

Every injection point is a free function declared in the bridge, apart from the few `xrr_`-named helpers
an engine file defines for itself (the file-static `xrr_add_peer_bone_spatials` in
`xrEngine/EngineThreading.cpp`, members such as `CActor::xrr_full_body_motion` and `CActor::xrr_head_motion`): predicates such as `xrr_is_host_session()`, `xrr_is_peer_session()`,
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
(`poll_boot_message`, `requeue_superseded_boot`, `close_peer_conn`), each commented with the reason, and
`link()`, which hands `m_link` to the sends in `net/xrr_send.cpp` for the peer's link to the host and the
raw relay path.

**Its own state** is a handful of session flags (`m_is_host`, `m_world_live`, `m_live_sent`,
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

`CLevel::OnFrame` calls `update(L, true)` through `xrr_tick` once per frame, paused frames included,
ahead of the object update, and the active menu calls `update(L, false)` through `xrr_menu_tick`; only
the first call per frame runs (`m_last_update_frame`) †. The Lua `Update` export (`tick()`) is the
menu's call too, and returns while a level is ready, where it would spend the level's frame. The menu sits behind the level
in `seqFrame`, so its call runs only in a frame no level is framed in: the main menu, a level not yet
ready, the solo ESC menu. `update` is the frame dedup and `xrr_probe_frame`, then two halves.

**`service_session`**, which needs no world: `sync_lua_session_flags`, `service_session_lifecycle`
(accepts, disconnects, the Steam join, a requested or lost session; false abandons the frame and skips
the world tick), the pull and the join-flow dispatch.

**`tick_world(L, level_frame)`:** on a level frame only, `maybe_host_auto_start` (the only place
hosting starts; never under a pause, never into an unframed level), then `live = level_frame && is_game_loaded() &&
xrr_world_ready()` (a framed, ready level and a local actor not being destroyed) and, when live,
`check_coop_boot_landing`. These work with no session. Then `xrr_host()` → `tick_host`, else
`xrr_peer()` → `tick_peer`; with no session neither list runs. At the menu the lists run with `live`
false, which is what a peer joining from there needs: the shroud, the PDA and squad updates, the
connection-health clear.

The two halves stay one call from two seats, not one seat each. The role lists' non-live half is
needed at the menu, so the menu stays a seat of the world tick whatever seats session service. The
menu runs behind the level: as the only session seat it would pull after the world tick's
`dispatch_pending`, a frame late and in the reverse order. The always-registered seat ahead of the
level, `CGamePersistent::OnFrame`, would run the join-flow handlers ahead of the binder's first update
and of `ClientReceive`, which nothing has shown safe
([networking.md](../engine/networking.md#the-inbound-queue-and-the-dispatch-pumps)).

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

After its recompute a list's `live` is fixed: a dispatch can leave the live world, and every later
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
lost link not yet torn down (`m_link.has_lost_link()`: a parked remote close, which keeps the mods-diff
salvage running after the session already reads inactive, or the peer's own `XrrLink::lose_host`). Then, in teardown order:

1. `send_final_peer_reports`: the last pstor, m_data and report flushes.
2. `notify_and_close_peer_links`: `SESSION_RESET` to every peer, Lua `OnSessionEnd`, the peer's MCM
   overlay (`XrrMcmSync::end_session`), `close_session`.
3. `reset_session_flags`: `leave_live_world` (while `m_is_host` still holds the role), the pending
   join, the role and session flags, the shroud, the world entry (`xrr_world_entry_end_session`).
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
A world that goes on after its session is not live, and no later pass makes it live: only the next
actor `net_Spawn` arms a world. Nothing reads it there: no role list runs, and
`maybe_host_auto_start`'s attempt latch re-arms only at that same `net_Spawn` †. On a peer
`handle_session_reset` leaves the live world itself, so the rest of the batch that carried
`SESSION_RESET` finds it down before `end_session` runs.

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
  (`xrr_peer_world_end`), takes the world down through `leave_live_world` (a no-op when an earlier
  leave already did), forces the Lua session flags, runs `xrr_possession_end_objects` and `xrr_monster_ability_end_objects`, then
  ends the objects lifetime †. It is not part of a session end.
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
`XrrSquadSync::invalidate_local_anchors`.

**The live world is C++ state, read from the engine.** `m_world_live` (`XrrWorldLive`) goes
`Armed` at every local actor `net_Spawn` (`on_local_actor_net_spawned`), `Opened` ahead of the next
scheduler pass and `Live` behind it. The binder's first update runs in that pass, which is the
real-time queue's: `xrr_on_world_pass_begin` / `xrr_on_world_pass_end` wrap it in
`CGamePersistent::OnFrame`, or in `GameThread` under `mt_schedulerRT 1`, on whichever thread runs it.
`on_world_pass_begin` forces the Lua session flags, applies the peer's stashed lease, takes the entry
phase out of `Booting` and replays the held actor-state group, so every `actor_on_first_update`
reader finds that state in place. `on_world_pass_end` raises `Live` (log line
`set_game_loaded(true)  was=false`), re-arms `m_live_sent` and purges `PEER_LEVEL_REQUEST`; the pump
runs live from `CLevel::OnFrame` in the same frame. Lua only reads it (`IsGameLoaded()`, and the
`GameLoaded` global `sync_lua_session_flags` writes from `actor_state_open()` for mods that poll it).
`leave_live_world` is the only writer of `Down` and ends the streams (the peer's lease pool, the
broadcasters, player sync) and forces the Lua flag push, once per world: a call that finds the world down does nothing. Its
engine-level caller is `end_objects`, at every teardown. Four callers drop it earlier, where a teardown
is accepted but still queued and the ticks before it must find no live world: `on_host_level_change`,
the two branches of `handle_load_level` that leave a live world (the deferred `disconnect`, a ChangeLevel
that returned) and `handle_session_reset` (the rest of its dispatch batch). `reset_session_flags` is
the fifth. The pending join is not the world's: `reset_session_flags`, the ChangeLevel branch and
`check_coop_boot_landing` clear it themselves †. Since only `net_Spawn` arms, a pass in a world being
left cannot raise it again. A host save load drops it at its `end_objects` †. A dead actor goes live too: vanilla skips its binder's first update, the pass does
not.

## Outside the manager

The connection, each lifecycle and each replicated domain keep their state in their own object or
module, not on `XrrNetManager`. Before adding a member to the manager, find its home here.

| What | Where | Shape |
|---|---|---|
| Sockets, poll thread, GNS / Steam callbacks, handoff queues | `net/xrr_link.{h,cpp}` `XrrLink` | A concrete class. Its header says everything the poll thread and the callbacks reach is a member there, so the thread boundary is enforced by the type, not by a comment. The main thread drains it: `drain_accepts`, `take_disconnects`, `take_session_lost`, `take_client_connected`, `take_steam_join`, `drain_lost_connection` |
| One host level transition | `net/xrr_host_transition.h` `XrrHostTransition`, a file static in `net/xrr_net_level_change.cpp` behind `xrr_host_transition()` | One phase, `Steady`, `Transitioning` or `SaveLoading`, written only by `enter()`, which logs each edge (`xrr_phase_log`). `begin()` once `LOAD_LEVEL` is out, `begin_save_load()` once a host save load passes its gate †, `on_level_live` ends either phase (`settled()` is `Steady`), `abort()` for a change that never began (barrier refusal in `xrr_level_change_refused`, or no peer left; inside a transition it changes nothing), the deferred `CLIENT_READY`, redirect counts, the save-load notify queue; `reset()` / `reset_for_level()` |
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
`reset()`. Three are neither: `m_world_live` (the manager's, live in a solo game too),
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
  (`sync/xrr_world_rows.cpp`) inside `end_session`, after its step: the third test fails, so it stays
  in its step. The PDA stash's parked adds are declared (World); its peer `s_tracked` and
  `s_pending_removal` stay session statics cleared in `XrrPdaSync::on_session_end`.

**None of the four lifetimes:** the broadcasters and player sync end with a "stream". `leave_live_world`
keeps its own resets (the peer's lease pool, the three broadcasters, `xrr_player_sync_reset`), once
per world, and `xrr_level_on_host_save_load` resets the broadcasters and player sync directly.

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

## The sends

`net/xrr_send.{h,cpp}`: free functions overloaded on the role types `XrrHost` / `XrrPeer`
(`core/xrr_roles.h`), which every writer sends through †. The role picks the direction: a peer's send goes
up to the host, a host's fans out to peers. There is no send class and no virtual call; the compiler picks
by the argument's type.

**Reach** is a typed tier, `enum class XrrReach { Ready, World, Connected, None }` (`net/xrr_net_rpc.h`),
and every row of [the message table](#the-message-table) declares one, read through `xrr_msg_reach`:

- `Ready`: peers past `CLIENT_READY`. A joining peer must not get deltas ahead of its bulk.
- `World`: adds peers that hold a row-built world but are not ready yet.
- `Connected`: adds every peer still joining; only for handlers that tolerate arriving mid-join.
- `None`: a type the host never fans out. A fan-out of one sends nothing, returns false and logs
  `![xrRazom][RPC] fan-out of msg 0x%02X, whose row declares no reach — not sent` once per type.

Every reach skips a departing peer. `XrrNetManager::ready_conns(exclude, reach)` lists the connections. It
returns a main-thread scratch buffer that the next call overwrites, so never hold it across a nested send.

| Function | Reach and behaviour |
|---|---|
| `xrr_send(peer, …)`, `xrr_send_unreliable(peer, …)` | up to the host through `XrrLink::send_to_host`, which delegates to the dispatcher's send, so peer → host traffic is in the RPC-out stats |
| `xrr_send(host, …)`, `xrr_send_except(host, exclude, …)`, `xrr_send_unreliable(host, …)` | the row's reach. A `World` row goes out per connection through `xrr_send_world_to_conn` |
| `xrr_send_reach(host, reach, …, exclude)` | a reach the call states, only for a site that narrows the row's per call: `send_item_fact` (`sync/xrr_item_facts_host.cpp`), where `ITEM_STATE` goes Ready or World per object (`item_state_reach`) |
| `xrr_send_world_to_conn(host, conn, …)` | one connection of a World fan-out, for a caller that varies the payload per peer. A failed send to a world-subscribed, not-ready peer closes it (`ui_xrr_session_lost_during_load`) and clears its subscription, because its row-built world has nothing that would repair the lost delta; a connection already closed is not closed or queued again (`XrrLink::close_peer`) |
| `xrr_send_to(host, netid, …)` | one peer; a netid with no connection is logged and dropped |
| `xrr_send_to_conn(conn, …)`, `xrr_send_to_conn_unreliable(conn, …, no_nagle)` | one connection, with no role: the join bulk, the rows cut and the replies to one request hold only a connection |
| `xrr_send_any(…, originator)` | for a writer both roles call: hosting, the row's reach except the originator; as a peer, up; with neither role, nothing |
| `xrr_relay(host, exclude, raw)`, `xrr_relay_unreliable(host, exclude, raw)` | forward an already-framed packet through `XrrLink::send_raw`, which bypasses the RPC-out stats because the packet was counted on its way in. The reach is the row of the packet's type byte (below). With a `World` row, a failed reliable relay closes a not-ready peer, as `xrr_send_world_to_conn` does; a relay refused with a full send buffer closes any peer, as a send does (below) |
| `xrr_relay_unreliable_to(conn, raw)` | one connection the caller picked, with no reach test, sent unreliable NoNagle straight through `SendMessageToConnection` (not `send_raw`, which has no NoNagle form), so it bypasses the RPC-out stats too. `PLAYER_VOICE` is a reach-`None` row whose listeners `xrr_voice_relay` chooses per packet: live, and within the voice range ([voice_chat.md](voice_chat.md#host-check-and-relay)) |

**Every reliable send returns `bool`**: a send to one recipient is false when its send failed or a peer
has no link; a fan-out is false when the row declares no reach or when every recipient's send failed,
and true with no recipient (`XrrRpcDispatcher::broadcast_reliable`, `fan_out` in `net/xrr_send.cpp`) †.
A reliable send to a listed peer fails in practice only while that peer's connection is closing, before
`drain_pending_disconnects` marks it departing, or when its send buffer is full
(`k_EResultLimitExceeded`), which closes it there: `xrr_reliable_send_refused` (`net/xrr_net_rpc.cpp`)
closes the peer on the host, or ends a peer's own session, and never on another result
([session_lifecycle.md](session_lifecycle.md#roles)) †. The close only closes the handle and queues
it for `drain_pending_disconnects` (`XrrLink::close_peer`, once per handle): it writes no player
table, calls no `ready_conns` and runs no Lua, so it is safe inside a fan-out and on `GameThread`.
So a fan-out that one peer accepted counts as sent. The
accepted residue: a peer whose copy failed while another accepted misses that report until the next
change, and that peer is closing. The unreliable sends and the relays return nothing. True means the
transport queued the message, not that it arrived.

**A poller that diffs against a baseline moves the baseline only when its reliable report was sent**,
so a failed send is retried by the next poll. `push_if_changed` (`sync/xrr_world_mdata.cpp`) is the
model; the exceptions are in [Known gaps](#known-gaps) †.

**A relay reads its row.** The host's own copy of a type and a relayed peer's copy go to the same peers.
The relayed types and their reach:

- `READY`: `PLAYER_STATE`, `PLAYER_DIED`, `PEER_ANIM`, `ACTOR_SHOTS`, `WPN_STATE_EDGE`,
  `PLAYER_GRENADE_THROW` (the relay reaches the thrower too), `WOUNDED_STATE`, `VEHICLE_STATE`,
  `MOUNTED_GUN_STATE`, `DETECTOR_BEEP`. A joiner has no avatar for them to act on, and the join bulk
  and seeds cover the state.
- `CONNECTED`: `PLAYER_CHAT`, `PLAYER_TAG`, `PLAYER_EQUIPPED`. Nothing seeds chat or tags, so a line or a
  tag sent after a peer's `LOAD_LEVEL` reaches it at its first live frame, whoever sent it. A gear change
  is parked per netid until its avatar spawns (`defer_player_equipped`), so a joiner keeps changes the
  host's seed (`host_seed_equipped`) does not cover.
- `WORLD`: `INTERACT`, `LOGIC_SECTION`. A campfire toggle, button press or logic section made after a
  joiner's rows cut is applied at its first live frame
([xrr_network_architecture.md](../designs/architecture/xrr_network_architecture.md#2-the-envelope-f1)).

Run with host + two peers (`tools/xrr_test/tests/reach_unification_3p.lua`): a joining peer gets chat from
the host and from another peer, `INTERACT` from both once world-subscribed and none before, `PEER_ANIM`
from neither, every `PLAYER_TAG` sent in its window, and the gear changes both sent
(`PLAYER_EQUIPPED`; the host's seed at avatar spawn can add one). The join-window behaviour of the
other relayed types is not run †.

Two sends call the static `XrrRpcDispatcher::send_reliable` / `broadcast_reliable` directly, because no
role fits them: `xrr_send_hello` (`net/xrr_net_handshake.cpp`) runs on the poll thread before a role
exists, and `notify_and_close_peer_links` sends `SESSION_RESET` to every peer, departing ones included.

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
   direction (`UP`, `DOWN` or `ANY`, from the roles its writers send as), the reach, the scope, the short
   log name, a comment. The enum, the RPC-stats name, the join-flow set and the direction, reach and scope
   tables are generated from it, so this is the only place a slot is declared
   ([the message table](#the-message-table)).
   The reach is who a host fan-out of the type goes to ([the sends](#the-sends)): `READY` for a delta a
   joining peer must not get ahead of its bulk, which is most types; `WORLD` for a world fact a peer
   holding a row-built world must get before it is ready; `CONNECTED` only where the handler tolerates
   arriving mid-join; `NONE` for a type the host never fans out, so every `UP` row, a reply to one peer and
   a join-bulk type.
   The scope says whether a host → peer copy still queued on the peer when a cross-level `LOAD_LEVEL`
   arrives survives it: `WORLD` for a fact about the world the peer keeps across its own level change,
   which nothing re-seeds and which is safe to apply on the new level; `LEVEL` for everything else, which
   is most types and every `UP` and `jf=1` row. A survivor is dispatched at the first live frame, after
   the `jf=1` bulks, so it can land over a newer `jf=1` bulk of the same state (why `TASK_UPDATE` is
   `LEVEL`); a re-seed by a later non-jf bulk is in wire order and harmless.
2. **The writer.** A free function in the message's owning domain module, `void xrr_<domain>_<verb>(XrrHost&
   host, …)` or `(XrrPeer& peer, …)` for the role that sends it (`xrr_send_<domain>_*` is equally
   established), declared in that module's header and sending through the `xrr_send*` functions of
   `net/xrr_send.h`. A reply to one connection takes the connection instead of a role, and a writer both
   roles call takes neither and sends through `xrr_send_any`. It must not share a name with a bridge entry point: a bridge function and an implementation of the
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
The dispatcher's send under every `xrr_send*` prepends the `XrrMsgType` byte, so the payload never
contains it. The `netproto-reviewer` agent in `.claude/agents/` checks the four pieces against each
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
  `xrr_host_item_intent_give` / `xrr_peer_item_intent_give`, `xrr_item_intent_gift_section`). There is no
  central writer TU: `net/xrr_send.cpp` holds only the sends the writers call.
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
   - Host, `CLIENT_READY` (`host_holds_client_ready`): the report-discard test
     (`host_client_ready_passes_discard`) drops one from a peer whose reports are being discarded after a
     save load unless it names the loaded level or `fake_start`; the host then defers it behind the
     test hold (`-xrr_test` only) or until the m_data prime is done †.
   - Host, `PEER_LIVE` whose sender has a `CLIENT_READY` deferred
     (`XrrHostTransition::holds_client_ready_from`): held behind it in the same list and replayed after
     it. This runs before the discard drop below, because the held `CLIENT_READY` may be the one that
     ends the discard †.
   - Host, every other type: a message from a peer whose reports are being discarded is dropped, and
     counted unless it is a stream sample (`XrrPlayerManager::drop_report`, `is_stream_sample`), so no handler checks the discard itself
     ([the host's save load](session_lifecycle.md#the-hosts-save-load)) †.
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

**A sender netid in the payload is a claim.** The connection is the sender (`XrrUp::sender`). An up
handler that acts on a netid the payload names as its sender (picks an avatar, record or killer by
it, or relays it raw) checks it with `xrr_sent_by(up, claimed,
"<TYPE>")` (`player/xrr_player_manager.cpp`) right after the read, before it relays or applies
anything, and returns on false: a raw relay forwards the payload's claim unchanged. The refusal logs
`<TYPE> refused: names <claimed>, sent by <real>` once per connection and type name. A handler that
needs the sender and nothing else from the claim reads `up.sender` instead (`host_give_item`). Fields
naming another player (a hit, push, money or gift target, a rescuer) are not claims, and a peer does
not check what the host sends. The handlers checked are listed in
[xrr_network_architecture.md](../designs/architecture/xrr_network_architecture.md#2-the-envelope-f1)
(E2); `xrr_test_forge_sender` is the test surface, and `tools/xrr_test/tests/forged_sender.lua`
saw each forged type refused once and not applied. Not run †: that a forged copy is not relayed,
which needs a second peer forging.

`NPC_EDGE_BATCH` unpacks its four inner types itself and hands each entry an `XrrDown` with no
connection. Older docs that say "the `dispatch_one` switch case" mean a case in one of these switches.

## The message table

`net/xrr_msg_table.h` declares every `XrrMsgType` slot, one row each. **Rows carry no wire value:** the
compiler numbers them in row order, so adding a message is one row with nothing to look up or bump, and
deleting or moving a row is equally free. `xrr_msg_table_fingerprint()` hashes the row order into HELLO,
and the host rejects a peer whose table differs. One row is pinned: HELLO itself is matched by its raw
first byte before that check can run, so it stays row 0. The mechanics:

- A row is `XRR_MSG(name, jf, dir, reach, scope, short_name)`: the enum name, the join-flow flag, the
  direction, the reach, the scope, the RPC-stats name. The macro is fixed-arity, because the project does not set
  `/Zc:preprocessor` and MSVC's traditional preprocessor mishandles variadics.
- `dir` is an `XrrDir` (`net/xrr_net_rpc.h`): `UP` for a message only a peer sends to the host
  (`xrr_send(peer, …)`), `DOWN` for one only the host sends to peers (a host send, the join bulk), `ANY` for
  one sent both ways or through `xrr_send_any`. A row whose sub-actions travel in different directions
  is `ANY`. The direction decides which switch holds the row's case ([inbound dispatch](#inbound-dispatch));
  the table itself is read only to name the declared direction in the no-case log line.
- `reach` is `READY`, `WORLD`, `CONNECTED` or `NONE`, an `XrrReach` ([the sends](#the-sends)). The host's
  fan-outs read it through `xrr_msg_reach`; the relays and `xrr_send_reach` pass their own. Every `UP` row
  is `NONE`.
- `scope` is `LEVEL` or `WORLD`. Only the peer reads it, in `is_dropped_by_watermark`
  (`net/xrr_net_rpc.cpp`): a cross-level `LOAD_LEVEL` drops every queued message that preceded it except
  the `WORLD` rows ([networking.md](../engine/networking.md)). Twenty rows are `WORLD`: the item facts,
  the world objects and fixtures, `STATIC_RELEASED`, `DESTROYABLE_DESTROY`, `EXPLOSIVE_EXPLODE`,
  `LOGIC_SECTION`, `VEHICLE_DAMAGE`, `ANOMALY_ZONES_SYNC`, `FORCED_TASK`, `MAP_SPOT_DELTA`,
  `SQUAD_REGISTRY`, `ACHIEVEMENT_EARNED`, `QUEST_REWARD`, `STAT_INCREMENT` and `MONEY_TRANSFER`; the
  last four are parked on the peer until its world's progress restore
  ([player_sync.md](player_sync.md#host-credits-and-the-restore)). The scope is independent of the
  reach: `INTERACT` reaches `WORLD` and is scoped `LEVEL`, because a replayed press is not idempotent
  and `JOIN_INTERACTABLES` re-seeds campfires; `SQUAD_REGISTRY` is scoped `WORLD` and still reaches
  `READY`.
  `tools/xrr_test/tests/scope_survives_transition.lua` saw `CONTAINER_READY` dropped and
  `FORCED_TASK`, `MAP_SPOT_DELTA`, `SQUAD_REGISTRY`, `ACHIEVEMENT_EARNED` and `ITEM_SPAWN` kept and
  applied on the new level; it also covers `QUEST_REWARD`, not yet run †; the other `WORLD` rows are not
  run across a transition †.
- The file has no include guard. Each expansion site defines and undefines `XRR_MSG`: the enum in
  `net/xrr_net_rpc.h`; the short-name list (`k_all_shorts`), the hash (`xrr_msg_table_hash`), the name
  lookup (`xrr_msg_type_name`), the direction table (`xrr_make_dir_table`), the reach table
  (`xrr_make_reach_table`), the scope table (`xrr_make_scope_table`) and the join-flow table in
  `net/xrr_net_rpc.cpp`. A type byte past the last row reads as `ANY` in the direction table, as `None` in
  the reach table, so a fan-out of it sends nothing, and as `LEVEL` in the scope table.
  An `__INTELLISENSE__` stub keeps the standalone parse quiet.
- `static_assert`s in `net/xrr_net_rpc.cpp`: the row count is at least 100 (an empty or partial expansion
  fails the build), short names are unique, and `HELLO` is 0.
- The fingerprint (`xrr_msg_table_fingerprint`) is FNV-1a over the row names in order, each name suffixed
  with `+` when its `jf` flag is set and followed by its `dir`, `reach` and `scope` tokens, so the join-flow
  flags, directions, reaches and scopes are covered too; the short names are not.
  `xrr_send_hello` sends it after the config fingerprint; `xrr_on_hello_received` rejects a mismatch with
  `ui_xrr_version_mismatch`, since to the player a table skew is a version skew.
- RPC stats are an array of 256 entries indexed by the raw type byte (`by_type`), so nothing needs the enum
  dense.

## The handshake and the protocol version

`net/xrr_net_handshake.cpp` owns the HELLO exchange. HELLO's first byte is `XRR_PROTOCOL_VERSION`,
defined only in that file; read it there rather than quoting a number. Changing the message *set*, or a
row's `jf`, `dir` or `reach`, needs no bump, since the table fingerprint covers it and turns a mismatched
install away at HELLO, but changing an existing message's payload, or HELLO's own
shape, does, so a stale install is turned away instead of misreading.

HELLO also carries `XRR_MOD_VERSION`, the base version plus the build tag the build scripts compile
in (`XRR_BUILD_TAG`, set by `Invoke-XrrCompile` in `lib\xrr-compile.ps1`): `-local.<commit>` for a local
build, `-dev.<commit>` or `-rc.<n>` from the release workflow, nothing for a release. The host rejects a
peer whose whole version differs, so two builds that differ in code without a protocol change cannot
meet.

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
  `_CORPSE`, `_GROUND`, `_NONE`, in `core/xrr_item_wire.h`) is the intent's. Value 2 means a different thing in
  each, and no code converts one into the other; the deferred box send stores a plain 0 / 1 and re-types it
  as `XrrSnapKind` in `xrr_tick_deferred_box_send`.
- **`xrr_container_kind` is not `xrr_classify_holder`.** The holder classifier answers Player for a peer
  avatar before liveness; the container classifier answers Corpse for a dead one, which is what lets a peer
  loot a dead peer.
- **`sync/xrr_item_facts.h` does not include `net/xrr_net_rpc.h`**, which would pull the Steam headers in
  through `xrr_transport.h`; `XrrIntentContKind` comes from `core/xrr_item_wire.h`. The classifier sits
  there rather than in the intent header so that facts-host and the intent TU need not include each other.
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
  engine console variables (`core/xrr_settings.h`, registered in `core/xrr_console_commands.cpp`), not Lua state:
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
cross-cutting by nature and stays on the manager (`unregister_peer`, run by `drain_pending_disconnects`
and by the host save load's `SESSION_RESET`).

**`update()` and `end_session()` are a cross-cut, not a responsibility.** By construction they touch most
state, and extracting them would mean extracting everything. Their steps are named instead.
`update()` routes its named steps by role (`tick_host`, `tick_peer`). `end_session()` keeps ordered steps
for everything with a side effect or an ordering constraint, with the order stated where it matters;
pure state leaves the lists and declares its lifetime ([state lifetimes](#state-lifetimes)).

**`end_session` is idempotent by a derived predicate, not a latch.** A repeat call would otherwise run
peer-only branches with `m_is_host` already false and fire `OnSessionEnd` twice.

**The singleton stays.** A writer that takes `XrrHost&` / `XrrPeer&` states its direction in its
signature; the role holds the manager, so this is explicitness, not decoupling.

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
- Don't collapse `xrr_send(host, …)` into `xrr_send_except(host, Invalid, …)`: every common call site
  would then spell out the invalid handle.
- Reliability stays in the function name (`xrr_send` / `xrr_send_unreliable`, `xrr_relay` /
  `xrr_relay_unreliable`); don't merge a pair into one with a bool.
- No abstract role with a virtual `send`: the overloads pick the direction at compile time, and the host's
  forms (one peer, an exclusion) would not fit one shared signature.
- Don't factor the shared prefix of the `LOAD_LEVEL` / `SHOW_START` writers: that would couple two
  independent wire formats.
- A relay takes no reach of its own: a relayed copy that reached other peers than the host's own copy
  would make what a joiner sees depend on who acted. A type that needs joining peers declares
  `CONNECTED` or `WORLD` on its row.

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
  `core/xrr_console_commands.cpp`.

**A move is behaviour-neutral.** A migration commit changes no wire and no Lua surface, and carries no fix
along: a migration that is also a fix is neither. Review it as a diff under a stated transform. Where a moved
sender has to replace private access with a public route, check that the route gates the same way:
`xrr_send(host, …)` reaches the row's reach and skips departing peers, which a raw per-peer loop may
not. Gate a commit that moves state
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
  `ResyncDifficulty`, `PendingJoinFaction`, `HostEcoTier` (`net/xrr_net_script.cpp`).
- **Units on the class that could be modules:**
  - the three broadcasters plus the actor-shot accumulator;
  - the scheduler peer-view cache (`PeerView`, `refresh_sched_peer_views`), still a member of the
    manager though read only by `net/xrr_sched_views.cpp`;
  - `set_pending_join_steam64` forwarded from `m_link`.
- `xrr_player_sync_state()` returns a mutable reference: any caller can write player-sync state.

**Lifecycle untidiness.** Nothing here is a live defect; each is a review hazard.
- **Resets outside the four [lifetimes](#state-lifetimes).** The "stream" resets (the three
  broadcasters, player sync) run from `leave_live_world` and `xrr_level_on_host_save_load`, owned by
  none of the seam functions. A host level change resets the physics and corpse broadcasters twice
  under two names: through `leave_live_world`, and through `xrr_physics_end_level` /
  `xrr_corpse_end_level` in `end_level` (the first also stops the peer's telekinesis effects).
- **The steps are still hand-listed** in `reset_session_modules` and `clear_level_sync_state`. Pure state
  can no longer miss its reset, but a missing step is caught only by review.
- **Several predicates mean "the peer is in the world":** `is_join_complete` (true solo and on the host),
  `world_sync_ready`,
  `XrrWorldEntry`'s phase sets (`behind_load_screen` / `bulk_landed` / `booting`), `is_game_loaded`,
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
  - `xrr_level_on_host_save_load` (`net/xrr_net_level_change.cpp`).
- **"Who is connected"** is `peers()` on the host (host-populated only) and `XrrLink::is_peer_connected`
  on a peer, joined in `has_active_peers`.
- **`XrrRpcDispatcher::m_mutex` looks vestigial.** `enqueue` is called only from `pull_inbound_messages`
  and the only `queue_size()` callers are log lines in `XrrNetManager::on_world_pass_end` and
  `leave_live_world`. `enqueue` runs on the main thread; `on_world_pass_end` runs on `GameThread`
  under `mt_schedulerRT 1`.
- `mirrors()` is a public mutable sub-object. `xrr_physics_end_level` and `xrr_corpse_end_level` reach
  through the singleton to reset objects the manager owns.

**Protocol and streams.**
- **No writer ↔ reader symmetry audit has been run.** Nobody has checked every domain writer against its
  reader in `net/xrr_rpc_*.cpp` / `net/xrr_net_rpc.cpp`, or built the `AiStateMask` bit × field-width table.
  Only spot checks exist.
- **Unreliable streams drop reordered packets, by three hand-rolled shapes and one helper.** The NPC
  bulk (by `server_tick`, `last_tick` in `mirror/xrr_mirror_apply.cpp`), `PHYS_STATE_BULK`
  (`sync/xrr_physics_sync.cpp`), `CORPSE_POSE` (`sync/xrr_corpse_sync.cpp`), `VEHICLE_STATE`
  (`xrr_kin_push`, `take_state`), `HELI_STATE` (by its host stamp, `xrr_handle_heli_state`) and
  `PLAYER_STATE` (`CXrrPeerAvatar::accept_state_seq`) each compare by hand. `ARTIFACT_POS`,
  `MOUNTED_GUN_STATE`, `PEER_DISGUISE_INPUT` and `DISGUISE_SUSPICION` carry the sender's
  `Device.dwTimeGlobal` and use `XrrStampGate` (`net/xrr_host_clock.h`), which drops any stamp no
  newer than the newest it took, however late, and never re-seeds †. `Device.dwTimeGlobal` restarts
  only with the process, so each gate's storage is reset wherever its author or that clock can
  change: the peer's `ARTIFACT_POS` gates are level state and its `DISGUISE_SUSPICION` gate session
  state, both on the host's clock; `PEER_DISGUISE_INPUT`'s is reset at each avatar incarnation in
  `restore_peer_session_state`; the host's `MOUNTED_GUN_STATE` gate is per gun and driver, reset
  when another player's snapshot passes the driver check and when the replay tick drops the gun
  (`xrr_mounted_gun_replay_tick`). The host restamps what it relays on its own clock, strictly
  ascending (`next_send_stamp`), so a peer's per-gun gate sees one clock †. The older streams are
  not moved onto it.
- **The NPC bulk stretches emit intervals under overload.** Past `XRR_EXTRACT_CEIL` extractions or a full
  packet (`ai/xrr_ai_broadcast.*`), every NPC's interval grows by the same factor (roughly, with
  several peers), latest first
  ([npc_mirror_sync.md](npc_mirror_sync.md#host-one-tick)). `late=` in `[xrr-stats]` measures it.
- **Pollers that still move their baseline or consume their queue regardless of the send** †:
  - reliable: `diff_and_broadcast` (`sync/xrr_squad_sync.cpp`, `SQUAD_REGISTRY`), `XrrMcmSync::flush`
    (`sync/xrr_mcm_sync.cpp`), the edge baselines in `XrrAiBroadcast::extract_and_dispatch_global`
    and the `NPC_SHOTS` queue cleared by `flush_npc_shots` (`ai/xrr_ai_broadcast.cpp`),
    `drain_ready_parts_resync` and `condition_changed_enough`
    (`net/xrr_item_intent_send.cpp`), the `VF_EDGE` `VEHICLE_STATE`'s `sent_flags` (`stream`,
    `sync/xrr_vehicle_sync.cpp`), and every Lua-side poller, whose bindings return nothing
    (`xrr_patch_disguise.script`, `xrr_patch_radio_fm.script`, `xrr_patch_weather.script`,
    `xrr_patch_quests.script`, the `xrr_item_mdata.script` poll);
  - unreliable change-only streams with no keepalive: `DISGUISE_SUSPICION` (`disg_push_suspicion`,
    `sync/xrr_disguise_sync.cpp`) and the settled `CORPSE_POSE` frame (`sync/xrr_corpse_sync.cpp`).

  The reverse cost: a poller whose send to its one recipient keeps failing on a live connection, or
  whose fan-out fails for every recipient, retries every poll (some every frame) and logs
  `RELIABLE SEND FAILED` each time †. A full send buffer is not such a failure: its first refusal
  ends the link.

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
- The delta encoder's `AiStateMask` is in `ai/xrr_ai_flags.h`, which includes only `xrCore/_types.h`.
