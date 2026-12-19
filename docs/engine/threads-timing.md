# Threads and timing

Engine behaviour to know before you touch threads or anything that depends on frame time, in vanilla
X-Ray (the multithreaded `develop-mt` engine) and in xrRazom: which thread runs what in a frame, what may
touch the Lua state where, which threading switches exist, how a level loads, and how long a join's
frames really are. Each fact names the file and function it describes, so you can re-check it against
the tree. **Vanilla** marks engine behaviour, including the upstream MT engine; **xrRazom** marks what
this repo adds.

[networking.md](networking.md) covers the network threads, the message pumps and keeping the clock in
step across machines; [alife-objects-ids.md](alife-objects-ids.md) covers the world and its entities,
[lua-script-env.md](lua-script-env.md) the script layer, and
[mirror-npcs.md](mirror-npcs.md#npc-refresh-and-interpolation) the per-NPC side of the
scheduler, crows and bones. The multithreading track's standing decisions and merge record are in
[docs/mt/](../mt/README.md). Where files live:
- `device.cpp`, `EngineThreading.cpp`, `xrSheduler.cpp`, `xr_object.cpp` and `xr_object_list.cpp` are
  in `src/xrEngine/`. Other bare engine files are in `src/xrGame/`.
- `core/`, `net/`, `sync/`, `mirror/`, `ai/` and `ui/` are under `src/xrGame/xrRazom/`.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua.

## Contents

- [Threads and what runs where](#threads-and-what-runs-where) — the MT frame, the temporal-separation
  rule, the a-life tick, the scheduler's two queues, Lua on workers, the destroy queue and physics,
  crows and bones across threads.
- [xrRazom code on worker threads](#xrrazom-code-on-worker-threads) — which of our hooks run on a
  worker, what they share, and the rules for a new one.
- [Threading console variables](#threading-console-variables) — which switches exist in a shipped
  build, what each moves, and what diverges between co-op machines.
- [The level loader](#the-level-loader) — the load task, the `bReady` latch, the join seed, the
  peer's load-screen hold, the shader Lua state.
- [Frame time during a join](#frame-time-during-a-join) — the frozen load clock, the multi-second
  apply frame and later stall frames, message age.
- [Merging the MT upstream](#merging-the-mt-upstream) — what to diff against, what to keep.

## Threads and what runs where

**Vanilla (MT engine): a frame is main-thread logic, then workers overlapping the render, then one
join.** `CRenderDevice::on_idle` (`device.cpp`) runs a frame in this order:
1. Main thread: the `seqParallelBeforRender` callbacks queued by the previous frame, under
   `Device.seqParallelBeforRenderCS`.
2. Main thread: `FrameMove` — input, `Objects.Update` (the crows' `UpdateCL`, see
   [NPC refresh](mirror-npcs.md#npc-refresh-and-interpolation)), the `seqFrame` callbacks, the
   scheduler's main-thread part.
3. Main thread: the particle update; then `PreRenderThread` (rain items, the particle worker) starts on
   `Device.secondary_tasks`, a PPL task group.
4. Main thread: the view matrices, and the camera snapshot that workers read (`vCameraPosition_saved`,
   `mFullTransform_saved`).
5. Workers start: `PreRenderPostTransformsThread` (`seqParallelRender`), `CalculateBonesThread` (run
   inline on the main thread instead when `mt_calc_bones` is 0), then `GameThread` (`EngineThreading.cpp`).
6. `GameThread` runs, in order:
   1. `CHUDManager::OnFrameMT` and `SoundEvent_Dispatch`;
   2. the deferred scheduler (`Sheduler.UpdateDeferred` and `UpdateFinalize`; skipped while paused),
      that is every normal-queue object's `shedule_Scale` and `shedule_Update`, and the Lua they call;
   3. every `Device.seqParallel` callback;
   4. `seqFrameMT`: the physics step, `CLevel::net_Update` (`NET_processor`) and the sound processor;
   5. the start of the Lua GC task, on another pool thread.

   The GC task starts after `seqFrameMT`, since physics contact callbacks there can enter Lua (upstream
   since 2026.11.27; it used to start before and overlap it).
7. Main thread, at the same time: `seqRender` and Present.
8. `secondary_tasks.wait()` joins every worker before the next frame starts.

**Vanilla: correctness across threads is temporal, not locked.** Main-thread `FrameMove` work and the
workers' render-window work never overlap, because step 8 joins them. Almost nothing shared between the
two has a lock: the object list, the scheduler queues, xrRazom's registries. So code is safe on a
worker only while main-thread code that touches the same state stays inside `FrameMove`. Thread
functions also keep their scratch in function `static`s (`CalculateBonesThread`'s spatial lists,
`ProcessStep`'s batch), which is safe only because each runs once per frame. Which xrRazom code runs on
a worker is [below](#xrrazom-code-on-worker-threads).

**Vanilla: the workers overlap one another, not only the render.** `GameThread` is the only worker
that runs game logic. But `CalculateBonesThread`, `PreRenderThread`, `PreRenderPostTransformsThread`,
the Lua GC task and the per-NPC `feel_vision_update` tasks (`CCustomMonster::eye_pp_s2`) run at the
same time as it. The join separates the main thread's `FrameMove` from all of them, not the workers
from each other.

**Vanilla: the a-life tick runs on a worker.** `CALifeUpdateManager` is a normal-queue scheduled
object (`shedule_register` in `alife_update_manager.cpp`), so with `mt_scheduler` on, its
`shedule_Update` already runs on `GameThread`. With `mtALife` in `g_mt_config` (`console_commands.cpp`,
on by default) it pushes the update into `Device.seqParallel` instead of running it inline.
`GameThread` drains `seqParallel` unconditionally. So `mt_scheduler 0` alone leaves the update on the
worker, `mtALife` off alone only moves it inline on `GameThread`, and only both off together run it on
the main thread. A shipped build has no console command for `mtALife` at all (see
[Threading console variables](#threading-console-variables)). The same holds for every other
`seqParallel` consumer: the map manager, level sounds, `CLevel::script_gc`, bullets, weapon sound
positions and `CCustomMonster::update_sound_player`. What runs in the a-life tick:
- the switch edge, `CALifeSwitchManager::add_online` / `remove_online` (`alife_switch_manager.cpp`),
  and with it xrRazom's `xrr_on_alife_npc_online`, `xrr_on_world_item_offline`,
  `xrr_on_world_object_offline` and `xrr_on_alife_npc_offline`, plus the sends they make
  (`ENTITY_OFFLINE` for a creature);
- the server-side destroy and id re-reservation: `remove_online` calls `Perform_destroy` and then
  `PerformIDgen(object_id)`, which reserves the same id again at once, so the id is kept (see
  [alife-objects-ids.md](alife-objects-ids.md#ids)).

The client side of the same switch does not run on a worker. A server spawn or destroy reaches the
client through `net_Queue`, which `CLevel::ClientReceive` drains on the main thread. So `CGameObject::net_Spawn`,
`net_Destroy` and xrRazom's `xrr_on_object_net_spawn` run on the main thread, one queue drain after the
server-side edge.

**Vanilla: on the host, the local server processes a client event in the sender's thread, with no
lock.** `IPureServer::Connect` (`NET_Server.cpp`) sets `psNET_direct_connect` for a `/single` server,
which every Anomaly game is. `CLevel::Send` (`Level_network.cpp`) then calls `Server->OnMessage` at
once; only the other branch takes a lock. So `Process_event_destroy`, `Process_event_ownership`,
`Process_event_reject` and `Process_spawn` run on `GameThread` when an NPC's scheduler tick, its
binder Lua or a physics contact sends the event, and on the main thread otherwise. The client half
returns through `net_Queue`, so `net_Spawn`, `net_Destroy` and `OnEvent` stay on the main thread.

**Vanilla: the scheduler has a main-thread real-time queue and a worker-side deferred queue.**
`CSheduler` (`xrSheduler.cpp`) splits its update into `UpdateInit`, `UpdateRT`, `UpdateDeferred` and
`UpdateFinalize`. Two console variables decide where they run:
- `mt_scheduler 0`: the whole update on the main thread, in `CGamePersistent::OnFrame`.
- `mt_scheduler 1`, `mt_schedulerRT 0` (the defaults): `UpdateInit` and `UpdateRT` on the main thread,
  `UpdateDeferred` and `UpdateFinalize` on `GameThread` during the render.
- `mt_schedulerRT 1`: the whole update on `GameThread`.

The real-time queue ticks every frame. Its members register with `Register(obj, TRUE)`: `CActor`
(`Actor_Network.cpp`), so every peer avatar as well, and `CTorridZone`. NPCs, weapons, zones and every
other `CObject` are in the deferred queue, so their `shedule_Update` and the Lua it calls run on the
worker. One chain that does: `CAI_Stalker::shedule_Update` / `CAI_Trader::shedule_Update` →
`CInventory::Update` (`Inventory.cpp`) → `_G.CActor_OnChangedSlot` → the `actor_on_changed_slot` callback
(repo-root `callbacks_gameobject.script`). Since 2026.11.27 it fires only for an owner of class
`CActor`, so no longer for NPCs but still for every peer avatar; the actor's own call comes from
`CActor::UpdateCL`, on the main thread.

**Vanilla: the deferred queue runs one bounded batch per frame.** `CSheduler::ProcessStep` takes due
items off the heap under `ItemsLock`, up to `scheduler_batch_size` (256). It runs them outside the lock
and pushes them back with their next due time. Items it did not reach go back with their old due time,
so they run first next frame. The step stops early when its time budget is spent:
- The budget is `psShedulerCurrent` ms from the start of `UpdateDeferred`. It is checked while
  collecting and at every 8th item.
- An overrun raises `psShedulerTarget` by 0.3 ms, and every step lowers it by 0.1 ms. `UpdateFinalize`
  clamps it to 3–66 ms and moves `psShedulerCurrent` a tenth of the way towards it (`fShedulerLoad` in
  the stats overlay).
- `shedule_Update` receives the elapsed time clamped to `max(t_max, 1000)` ms, so an item that runs
  later than that loses simulated time.

So with a standing backlog of due items the budget climbs until the step stops overrunning, up to
66 ms, and the main thread waits for it at the frame join: the deferred scheduler fills whatever frame
time the backlog sustains. Frame time then tracks where the budget settled, not how much work ran. On a
GAMMA host with 40 extra fighters the step did the same work per 10 s (5.2 s) at 13.5 and at 17.3 ms
per frame, and the same phase differed by 5–8 ms between runs (`docs/perf/87_*`). The 66 ms cap has no
console variable.

`scheduler_log 1` prints one line per step. `level.scheduler_flush(true)` raises the cap to 65536 (see
[The level loader](#the-level-loader)).

**Vanilla: an item whose `shedule_Needed()` is false leaves the deferred queue.** `ProcessStep` pops it
and does not push it back. For a `CGameObject` the test is `!getDestroy()`, so only a dying object drops
out. The real-time queue keeps such an item and skips it.

**Vanilla: `CSheduler::Unregister` waits for the worker to finish the object.** It spins while the
object is the step's `m_current_step_obj`. An object that unregisters itself from its own deferred
`shedule_Update` would wait on itself forever; nothing does that today.

**Vanilla: Lua runs on the main thread and on workers, and the VM has no lock.** The main game
`lua_State` is entered from:
- the main thread, inside `FrameMove` (binders' `UpdateCL`, script callbacks, xrRazom's dispatch);
- the `GameThread` worker: deferred NPC scheduler ticks, and the a-life tick, whose scripted server
  entities (`sim_squad_scripted` and the like) route `update()` to Lua through the luabind wrappers in
  `xrServer_script_macroses.h`;
- the Lua GC task (`LuaGC` in `XRay::Engine::GameThread`, gated on `lua_parallel_gc`), which steps the
  collector while `Device.isRendering` is true;
- with `mt_level_call`, `mt_task_manager` or `mt_ui` set (all off by default), level scripts, task
  updates or the game UI's `OnFrame` from `GameThread` as well.

So anything that runs during the render (`CLevel::OnRender` and every `seqRender` registrant) must
never touch the Lua state. Concurrent access tears the VM's tables. The symptom is an unrelated script
failing later with `attempt to call a nil value`, or a hang with no stack. Nothing asserts on a
cross-thread entry: `CScriptEngine` has no owner-thread check. Why Lua is not being made multicore is
in [decisions.md](../mt/decisions.md).

**xrRazom: render-path code reads C++ state, never Lua.** Player-facing toggles live in C++ console
variables (`core/xrr_settings.cpp`) read directly from the render path (for example,
`xrr_render_nameplates` checks `xrr_setting(XRR_SET_SHOW_NAMES)` in `CHUDManager::RenderUI`), or in
main-thread caches pushed from `FrameMove` (for example, `xrr::nethealth::set_show` for
`xrr_render_net_health`). If a value is ever written from a worker thread, push it through an atomic.

Do not "fix" a render-path Lua read with a mutex: the worker's Lua work would stall the render instead.

**Vanilla: the object destroy queue runs a frame late, and physics steps on a worker.**
- `CObjectList::Update` (`xr_object_list.cpp`) drains `force_destroy_queue` at once. With
  `mt_scheduler` on, it pushes `ProcessDestroyQueue` into `seqParallelBeforRender` under
  `seqParallelBeforRenderCS`. An object queued for destroy is then freed on the main thread at the top
  of the next frame, before `FrameMove`, so `net_Destroy` and `net_Relcase` land one frame later than
  in the single-threaded engine. With `mt_scheduler 0` the queue drains in the same call.
  `CObjectList::Unload` removes the pending callback and drains both queues itself.
- With `mt_physics` on (the default device flag), `CPHWorld` registers through
  `CRenderDevice::AddSeqFrame` on `seqFrameMT`, so the physics step runs on the `GameThread` worker.
  The flag is read when the level's physics world is created.

The destroy and the step are therefore separated by the frame's join. So a use-after-free of a
`ph_ref_object` (the physics shell's back-pointer to its game object) inside the step is a double
teardown, not a thread race. Something released the object twice, or destroyed its shell while the
shell still updates (see [alife-objects-ids.md](alife-objects-ids.md#release-and-destroy)).

**Vanilla: crows marked off the main thread go to a second list.** `CObject::MakeMeCrow`
(`xr_object.cpp`) deduplicates per frame with an interlocked compare-exchange on `dwFrame_AsCrow`.
`CObjectList::get_crows` hands the main thread `m_crows[0]` and any other thread `m_crows[1]`. The two
are merged at the start of the next `CObjectList::Update`. The second list has no lock, so it is safe
only while `GameThread` is the one worker that crows.

**Vanilla: `CalculateBonesThread` writes bones while the render and `GameThread` read them.**
`CKinematics::CalculateBones` (`SkeletonRigid.cpp`) takes the skeleton's `UCalc_Mutex`, so two callers
never compute the same skeleton at once. A non-exact caller that arrives after the frame's recompute
(nameplates and tags from `CLevel::OnRender`) returns without recomputing. The `_safed` readers
(`LL_GetTransform_safed`, `LL_GetBoneWorldPosition`, `Bone_GetAnimPos`, …) take the mutex too, but plain
`LL_GetTransform` reads do not: AI code on `GameThread` can read a skeleton mid-update.
`CCF_Skeleton::BuildState` (`xr_collide_form.cpp`) only try-locks a neighbour skeleton, because it runs
inside an IK callback that already holds its own. Which objects the pass covers is in
[Bones on the host](mirror-npcs.md#bones-on-the-host).

The network threads (the link's poll thread and the transport pump) are in
[networking.md](networking.md#network-threads).

## xrRazom code on worker threads

**xrRazom: the dispatch pump and every handler run on the main thread.** `xrr_tick` is called once per
frame from `CLevel::OnFrame` (`Level.cpp`), paused frames included, ahead of `Objects.Update`, inside
`FrameMove`, and drives `XrrNetManager::update`, the inbound dispatch and the per-frame ticks †. In a
frame with no level framed (the main menu, the solo ESC menu) `xrr_menu_tick` from
`CMainMenu::OnFrame`, also inside `FrameMove`, drives the same `update` with no live world †. None of it is reachable from `Sheduler.UpdateDeferred` or a `seq*MT`
callback. Also on the main thread inside `FrameMove`: client spawn and destroy, `UpdateCL` (including
`AlwaysTheCrow` and `xrr_peer_wants_crow_id`), hits (they arrive as `GE_HIT` events or from
`CBulletManager::CommitEvents`), input, UI, load and save. The actor and every avatar tick in the
real-time queue, so their `shedule_Update` is main-thread too. The `xrr_render_*` functions run on the
main thread during the render and call no Lua. xrRazom registers nothing on `seqFrame`, `seqFrameMT`,
`seqParallel` or `seqRender` itself.

**xrRazom: these hooks run off the main thread.** The list covers everything in
the `bridge/` headers that a worker can reach.

| Where | Hooks | State they touch |
| --- | --- | --- |
| `GameThread`, scheduler | `xrr_nearest_peer_dist_sq` (`shedule_Scale`); the `shedule_Update` gates `xrr_peer_world_live`, `xrr_is_remote_authored`, `xrr_server_entity_lost` (`CGameObject::shedule_Update`); the enemy checks `xrr_is_player_dummy`, `xrr_find_nearest_proxy`; monster ability and telekinesis sends; a monster's control-com edges, begin edges included (`xrr_send_monster_*`, from the com's `activate()`); a host stalker's `CWeapon::SwitchState` (`xrr_on_weapon_state_switch` → `xrr_send_npc_weapon_state_edge`); `xrr_on_npc_sound_play`; `xrr_on_zone_state_switch` for a zone that is not crowed | reads the peer views and `dummies()`; writes the host's telekinesis `grabs`, `XrrAiBroadcast::queue_edge` and the `phys_broadcast` marks, which the main thread drains |
| `GameThread`, a-life tick | the switch gates `xrr_nearest_actor_distance`, `xrr_peer_blocks_online`, `xrr_peer_online_waits`; the switch edges `xrr_on_alife_npc_online` and `xrr_on_alife_object_offline` (`xrr_on_world_item_offline`, `xrr_on_world_object_offline`, `xrr_on_alife_npc_offline`); `xrr_on_alife_squad_changed`, `xrr_on_alife_object_added`, `xrr_on_item_created_in_parent`, `xrr_on_alife_entity_release`, `xrr_lease_draw` | writes the creation-row and item-creation queues, the `ai_broadcast` and `phys_broadcast` maps and the task shadows, all drained or iterated on the main thread. The squad-row sets take `s_lock` (`sync/xrr_squad_rows.cpp`), because their seam also runs on the main thread |
| `GameThread`, physics | `xrr_vehicle_is_kinematic` (`CCar::PhDataUpdate`), `xrr_is_peer_kinematic_prop` (`CPHCollisionDamageReceiver::CollisionHit`) | reads the car table and `phys_broadcast` |
| the sender's thread | the local-server event hooks `xrr_on_server_object_destroy` (`xrr_on_world_item_destroy`, `xrr_on_world_object_destroy`), `xrr_on_server_item_reject` (`xrr_on_world_item_reject`, `xrr_note_avatar_item_reject`), `xrr_on_world_item_taken`, `xrr_on_item_created_in_parent` (`Process_spawn`) | item-fact state, `phys_broadcast`, the item-creation queue |
| `CalculateBonesThread` | `xrr_peer_anchors` | reads the peer views |
| the link's poll thread | `xrr_send_hello` | see [networking.md](networking.md#network-threads) |
| the caller's thread | every luabind-exported hook: the gated `alife()` thunks (`alife_simulator_script.cpp`), map spots and time (`level_script.cpp`), `script_game_object*.cpp` (the invulnerability setter's `xrr_on_npc_invulnerable_set` writes `queue_edge`), `TransferInfo`, `relation_registry.cpp`, `stalker_animation_script.cpp` | NPC binders and the a-life tick's scripted `update()` call them on `GameThread` |

`CLevel::net_Update`, on `seqFrameMT`, reaches no xrRazom hook in Anomaly's single-player game type:
`SendUpdatesToAll` returns at once, and no `net_Export` or `UPDATE_Read` has xrRazom code. `CLevel::ClientSend`
exports every `net_Relevant()` object, mirrors and avatars included, so a hook added there or in any
object's `net_Export`, `net_Relevant` or `UPDATE_Read` would run on `GameThread` during the render.

**xrRazom: Lua is entered from `GameThread` too.** `xrr_on_alife_npc_online` writes the creature's row
with `Spawn_Write`, whose `STATE_Write` is Lua for script-derived server classes, and bakes each offline
plain degradable child's condition through Lua `xrr_item_saved_condition` (`xrr_item_condition_of_se`). NPC binders and the
enemy callback run vanilla Lua that xrRazom wraps: `xr_combat_ignore.is_enemy` in
`xrr_patch_common.script`, `xr_meet.Cmeet_manager.update` in `xrr_patch_meet.script`. The wrappers call
`XrrPlayers()` readers. All of this is the window vanilla already uses for scheduler Lua, before the
Lua GC task starts.

**Vanilla (MT engine): a bullet's update callback runs on `GameThread`.** With `mt_bullets` on (the default)
`CBulletManager::CommitEvents` (`Level_Bullet_Manager.cpp`) pushes `UpdateWorkload` into `Device.seqParallel`,
and its trajectory update calls `_G.CBulletOnUpdate` there. `CBulletOnInit` runs on the shooter's thread;
`CBulletOnImpact` and `CBulletOnRemove` run on the main thread. A handler for `bullet_on_update` is
therefore under the worker rules.

**Rules for a new hook:**
- Find its caller in the table first. A hook in `shedule_Update`, `shedule_Scale`, the a-life tick,
  physics, the local server's event processing or a luabind export can run on `GameThread`.
- A hook on a worker may read session state and registries, and it may send. If main-thread code
  iterates a container the hook writes (the frame polls, the host broadcasts), that container must be
  a queue the main thread drains, or be locked.
- Nothing on `seqRender` or the bones thread may enter Lua: the Lua GC task overlaps them.
- Add no function-static scratch to a send path. `XrrNetManager::ready_conns` already returns one
  static vector to both main-thread and `GameThread` senders; that is safe only because the two never
  send at the same time.
- Destroy through `GE_DESTROY` events, never inline from a worker. The `feel_vision_update` tasks walk
  the object graph until the frame join.
- Nothing checks any of this at run time: no owner-thread assertion exists.

`mt_schedulerRT 1` would move the actor's and the avatars' `shedule_Update` onto `GameThread` as well;
nobody has audited that configuration.

**xrRazom: the world goes live on the thread that runs the real-time pass.**
`xrr_on_world_pass_begin` / `xrr_on_world_pass_end` (`bridge/xrr_bridge_session.h`) bracket the
scheduler pass that runs the real-time queue, and so the local actor binder's first update: in
`CGamePersistent::OnFrame` around `Sheduler.Update()` or `UpdateInit` + `UpdateRT`, and in
`XRay::Engine::GameThread` around `Sheduler.Update()` under `mt_schedulerRT 1`. Their first call after
a local actor `net_Spawn` replays the peer's held actor state (Lua) and the second takes the world live.
With the defaults both run on the main thread, ahead of `CLevel::OnFrame`, so the pump is live in the
same frame. Under `mt_schedulerRT 1` they run on `GameThread` during the render, as the Lua raise they
replace did, before that thread starts the Lua GC task. `CRenderDevice` starts that task after
`seqFrame` and waits for it (`secondary_tasks.wait()`) before the next frame, so the pump and the hooks
never overlap; the pump sees the world live one frame later. That configuration stays unaudited and
not run †.

**xrRazom: the nameplate and tag head-bone read can tear.** `xrr_render_nameplates`
(`ui/xrr_nameplates.cpp`) and the tag renderer (`ui/xrr_tag_render.cpp`) run during the render. They
call `CalculateBones()`, then read the avatar's head bone with plain `LL_GetTransform`. The read is not
locked against `CalculateBonesThread`, so it can tear for a frame. `LL_GetTransform_safed` takes
`UCalc_Mutex`.

**xrRazom: the peer views are rebuilt on the main thread and read by two workers.**
`XrrNetManager::refresh_host_peer_views` (`net/xrr_net_manager.cpp`) refills the peer positions,
facings and scope flags, then rebuilds the crow set. It runs from `CLevel::OnFrame` ahead of
`Objects.Update`, so every object updates against this frame's set †. The crow set itself
is read only on the main thread, from `UpdateCL`. The views are read on `GameThread` (`shedule_Scale`
through `xrr_nearest_peer_dist_sq`) and on `CalculateBonesThread` (`xrr_peer_anchors`). That is safe
because both start after `FrameMove`. `xrr_stat_sched_bubble_hit`, the bubble counter, is a plain `u32`
incremented on the worker and read on the main thread; it is a statistic and may tear.

## Threading console variables

**Vanilla: most threading switches have no console command in a shipped build.** `console_commands.cpp`
registers the `g_mt_config` family (`mt_alife`, `mt_map`, `mt_level_sounds`, `mt_script_gc`,
`mt_sound_player`, `mt_level_path`, `mt_detail_path`, `mt_object_handler`, `mt_ai_vision`) under
`#ifndef MASTER_GOLD`. `xr_ioc_cmd.cpp` registers `mt_physics`, `mt_sound` and `mt_network` under
`#ifdef DEBUG`. `xrCore.h` defines `MASTER_GOLD` whenever `DEBUG` is undefined, and no engine
configuration defines `DEBUG`. So those switches are their compiled defaults, all on: `g_mt_config` in
`console_commands.cpp`, `psDeviceFlags` in `defines.cpp`. `mt_object_handler` and `mt_ai_vision` have no
reader left. `al_switch_distance` and `al_switch_factor` sit behind the same guard; Lua still reaches
them through `alife():set_switch_distance`.

| Console variable | Default | What it moves, read in |
| --- | --- | --- |
| `mt_scheduler` | 1 | The deferred NPC `shedule_Update` and `UpdateFinalize`, to `GameThread`; 0 keeps all of `Sheduler.Update()` on the main thread (`CGamePersistent::OnFrame`). Also defers the destroy queue (`CObjectList::Update`). |
| `mt_schedulerRT` | 0 | With `mt_scheduler`, the real-time queue (the actor and the avatars) on `GameThread` too. |
| `scheduler_batch_size` | 256 (32–65536) | Items per `CSheduler::ProcessStep` batch. |
| `mt_calc_bones` | 1 | `CalculateBonesThread` on a worker; 0 runs it on the main thread before `GameThread` starts (`device.cpp`). |
| `mt_update_weapon_sounds` | 1 | `CWeaponMagazined::UpdateSoundsPositions` via `seqParallel`. |
| `mt_bullets` | 1 | `CBulletManager::UpdateWorkload` via `seqParallel` (`Level_Bullet_Manager.cpp`); the only `g_mt_config` bit with a command. |
| `mt_particles` | 1 | The particle update in `PreRenderThread` (`ParticlesAsyncManager.cpp`); 0 runs it inline. |
| `mt_level_call` | 0 | The level script processor and `m_ph_commander` updates, moved from `CLevel::OnFrame` into `CLevel::script_gc` (`Level.cpp`), which runs on a worker: **Lua on a worker**. |
| `mt_task_manager`, `mt_ui` | 0 | `UpdateTasks` and `pUIGame->OnFrame` in `CHUDManager::OnFrameMT` (`HUDManager.cpp`): **Lua on a worker**. |
| `lua_parallel_gc` (`_gcstep` 75, `_call_amount` 25, `_debug` 0) | 1 | Lua GC steps while `isRendering` (`GameThread`, `CLevel::LuaGC`); when on, `CLevel::script_gc` skips its serial step. |
| `monster_stuck_fix` | 0 | 1 runs the level and detail path builders inline (`CMovementManager::can_use_distributed_computations`). |
| `r2_mt` | 1 | Render: threaded `CDetailManager` and `HOM` calculation. |

Compiled in, with no command: the a-life tick, map, level sounds, `CLevel::script_gc`,
`update_sound_player` and the two path builders, all via `seqParallel`. The physics step and
`CLevel::net_Update` (`ClientSend` and `Server->Update()`) run on `seqFrameMT` and are read once per
level in `Level_network_start_client.cpp`. The sound processor is read at startup (`x_ray.cpp`). The
Modded Exes options page (`gamedata/scripts/options_modded_exes_optimizations.script`) exposes the
registered variables through `get_console_cmd` / `exec_console_cmd`, so a player can change them in the
middle of a session.

**xrRazom: nothing forces a threading variable off, or compares one, in a session.** No xrRazom code
reads or writes `g_mt_config`, an `mt_*` variable or a threading bit of `psDeviceFlags` (`mtSound`,
`mtPhysics`, `mtNetwork`, `mtParticles`); the perf probe reads `rsConstantFPS` / `rsStatistic`
(`xrr_probe_frame`) and a session forces `psDeviceFlags2` `rsAlwaysActive` (`xrr_force_always_active`).
Co-op runs the MT defaults (the
decision is in [decisions.md](../mt/decisions.md)). The only session-aware part of the threading is the
bones pass's peer bubble.

**xrRazom: no console variable is covered by the HELLO fingerprint or synced from host to peer.**
`xrr_local_config_fingerprint()` (`net/xrr_net_handshake.cpp`) hashes the merged `pSettings` and the
load-time rewrite files (`configs/xrr_rewrites/*.ltx`), not `.script` files. The other HELLO checks are
the message table, the task ltx and `all.spawn`. `XrrMcmSync` (`sync/xrr_mcm_sync.*`) carries only MCM
keys that `xrr_mcm_authority.script` declares host-authored. The Modded Exes panels read and write
console variables directly, not through MCM. So a console variable that differs between machines falls
in one of three classes:
- **Authority-affecting: the peer's value reaches the host.** The host applies a peer's hit as the peer
  computed it (`xrr_on_mirror_hit` and `xrr_handle_peer_npc_hit`, `net/xrr_rpc_npc_hit.cpp`): power,
  direction, bone, impulse and the before-hit damage scales, with no clamp. So the ballistics variables
  (`g_firepos`, `g_firepos_zoom`, `g_aimpos`, `g_aimpos_zoom`, `g_firedir_third_person`, `g_nearwall`,
  `g_nearwall_trace`, `g_bullet_time_factor`) and `mt_bullets` change authoritative damage.
- **Host-defined.** The AI variables (`ai_aim_*`, `ai_fire_*`, `ai_cover_*`, `ai_grenade_throw_*`,
  `ai_reload_threshold`, `ai_die_in_anomaly`, `g_ai_unlimited_ammo`) are read by AI only the host runs.
  A stalker mirror still runs vision and memory on the peer
  ([what a mirror still runs](mirror-npcs.md#what-a-mirror-still-runs)), so `ai_vision_speed_boost`,
  `ai_enhanced_vision`, `ai_enemy_inertia_*` and `g_npcs_look_at_actor*` also act on the peer's local
  verdicts. Those are not sent back, but they feed the peer's before-hit seam.
- **Local.** Every other threading variable, `scheduler_batch_size`, `r_*`: free to differ, with no
  wire effect. The Lua-on-a-worker variables are a crash risk on either machine, not a desync.

Neither the session start nor `[xrr-stats]` logs any of these values, so two machines' logs cannot be
compared on their threading configuration.

## The level loader

**Vanilla (MT engine): a level load starts when the actor's server entity first registers, runs on a
task group, and is joined at the end of the a-life load.** `CALifeGraphRegistry::update`
(`alife_graph_registry.cpp`) calls `setup_current_level()` the first time an object flagged
`M_SPAWN_OBJECT_ASPLAYER` registers. That function:
1. reads the level of the actor's `m_tGraphID`;
2. starts `Level().Load(levelid)` on the file-scope task group `level_load`;
3. carries on on the main thread: it builds `CALifeLevelRegistry`, adds the level's objects and calls
   `ai().load(name)`.

`CALifeUpdateManager::load` ends with `level_load.wait()`, which rethrows a worker exception.
`setup_current_level` is the only caller of `Level().Load`. The whole sequence is the `CALifeSimulator`
constructor, called from `game_sv_Single::Create` (from `xrServer::Connect`) or from `restart_simulator`.
On a peer it is the `net_start2` loading event, so no frame runs between `run` and `wait`.
`Level().Load` itself first waits for the model and texture prefetch task (`prefetch_task`).

**Vanilla: `IGame_Level::Load` is latched by `bReady`; a second call is a silent no-op.** `Load`
(`IGame_Level.cpp`) returns at once while `bReady` is true, and `net_Stop` clears it. The latch is
relied on. A same-level save load (`Game:QuickLoad`, deferred in `CGamePersistent::OnEvent`) calls
`remove_objects` and `restart_simulator`, which reaches `setup_current_level` again. The worker's `Load`
no-ops and the geometry stays. So the level a boot lands on must be decided before the first
`setup_current_level` reads the actor's vertex; a relocation afterwards cannot move the geometry.

**xrRazom: the join target is seeded into the actor's server entity before the load starts.**
`CALifeGraphRegistry::update` calls `xrr_relocate_join_actor` (`net/xrr_net_level_change.cpp`) right
before `setup_current_level()`. It writes the pending join's game vertex, level vertex, position and
yaw onto the actor, and clears the pending join and the `host_directed_level_change` flag. The pending
join is an `XrrNetManager` member set by `handle_load_level` / `handle_show_start`, so it survives the
Lua VM restart of the boot; with none, the call does nothing. Health rides `WORLD_CREATE` and is seeded
later, by `xrr_seed_join_health` from `CLevel::xrr_net_start_world` (through `xrr_apply_join_world`). If the seed never applied and the
actor spawns on `fake_start`, `on_local_actor_net_spawned` sends `CLIENT_READY` anyway and the host
redirects the peer ([networking.md](networking.md#gates-around-a-transition)). Route every level change
through the seed; do not add a reload.

**xrRazom: what runs between `run` and `wait` runs alongside geometry, shader and file streaming.**
On host and peer that is the rest of `new_game` or the storage load, plus two hooks:
- `xrr_on_alife_ids_restored`, which re-reads the PeerDb sidecar through `xrr_level_on_alife_load`,
  except on a host transition that keeps the PeerDb live;
- `xrr_on_alife_load`, which begins the peer world (`xrr_peer_world_begin`).

None of it may touch `Level().Objects`, the geometry or the renderer. `Load` creates `g_hud`, loads the
object list and the render level, and sets `bReady` only at its end.

**Vanilla: the renderer's shader Lua state is shared with the level loader.** The renderer keeps its
own `lua_State`, `LSVM` (`dx10ResourceManager_Scripting.cpp`), for shader scripts. It is never the game
VM. The loader can create shaders while the main thread does too, so `CResourceManager::_lua_HasShader`
and `_lua_Create` take `creationGuard`, as the generic renderer variant does.

**Vanilla: stopping the load screen arms the spawn antifreeze.** `CLoadScreenRenderer::stop`
(`device.cpp`) calls `CApplication::destroy_loading_shaders`, which sets `g_bootComplete`; only
`CApplication::LoadBegin` clears it. While it is set, `CLevel::ProcessGameEvents` hands every `M_SPAWN`
with a visual to the prefetch thread (except `[spawn_antifreeze_ignore]` sections, which include bolts, and
the classes `G_RPG7`, `G_FAKE` and `C_HLCP`) and spawns the rest at once, so a zone (no visual) can be
scheduled before the actor is `CurrentControlEntity`. `CCustomZone::shedule_Update` dereferences that
entity unchecked. Vanilla stops the load screen only after the load (`update_game_loaded` on the
prompt's key press, or `CGamePersistent::OnFrame` once no intro is pending), so a load's spawns run in
order. A load screen left registered across a reconnect is stopped by that `OnFrame` line in the
new load's first frame, after `LoadBegin`, and the whole load then spawns under the antifreeze.

**Engine feature: the antifreeze spawns on a per-frame budget.** The prefetch thread hands its whole
batch back at once, and upstream's `CLevel::ProcessSpawnEvents` runs every `cl_Process_Spawn` in it in
one frame, so a squad switching online (each member and its whole inventory) is one hitch. Here the
budget is spent per family: the queue is sorted parentless first, and once `spawn_antifreeze_budget`
microseconds are spent (checked only before a parentless spawn, at least one spawn a frame), the
remaining parentless spawns and the children of parents not yet on the level wait for the next frame.
A child whose parent is already on the level spawns now, whether the parent came online in this frame
or long before (an item bought into the actor's inventory does not wait behind a squad's backlog). An
object and its inventory therefore come online in the same frame, before either runs an update, as
upstream guarantees: `xr_motivator`'s first update on a corpse runs `death_manager.decide_items_to_keep`
over the inventory once, and an item spawned after it is never checked. The waiting spawns go back at
the front of `spawn_events` with their `spawn_events_data` entries so `SpawnQueued` still sees them.
`ProcessSpawnEvents` sorts the batch after taking it from the queue, not `OnFrame` before the call
(upstream's `SortSpawnEventsQueue`, now unused): between the two the prefetch thread can append spawns,
and an unsorted child ahead of its parent was dropped by the parent-left check.

**Engine feature: an event waits for its object's spawn.** Upstream drops an `M_EVENT` whose target is
not on the level at `cl_Process_Event`'s `unknown dest`; its own hold-back in `ProcessGameEvents` is
commented out. With the budget a spawn can wait several frames, so `ProcessGameEvents` now holds an
event while `EventWaitsForSpawn` sees its target, or the item of an ownership event (`GE_OWNERSHIP_TAKE`,
`_MP_FORCED`, `GE_OWNERSHIP_REJECT`, `GE_TRADE_SELL`, `GE_TRADE_BUY`, `GE_DESTROY_REJECT`; the item id
leads the payload), anywhere in the antifreeze pipeline (`SpawnQueued`). Held events go back at the front
of `game_events` in arrival order and are delivered the frame after the spawn ran, since
`ProcessGameEvents` runs before `ProcessSpawnEvents`. A spawn that is dropped instead (its object or parent
went offline) leaves `SpawnQueued`, so the event is delivered and drops at `unknown dest` as before.
`spawn_antifreeze_debug 1` logs each hold and, in release builds, the `unknown dest` line.
`spawn_antifreeze_budget 0` drains the whole queue as upstream does; the setting can change mid-game. †

**xrRazom: the peer's load screen outlives the load; frames and workers run behind it.**
`xrr_should_hold_load()` (`net/xrr_net_level_change.cpp`) is the first statement of
`CGamePersistent::game_loaded`. While it returns true, `m_intro_event` stays bound, so
`load_screen_renderer.stop()` is skipped and the "press any key" prompt never appears, while
`FrameMove` and `GameThread` run normally. It is true while the peer's entry phase is behind the load screen
(`XrrWorldEntry::behind_load_screen()`) and `world_sync_ready()` is false, that is, until
`JOIN_BULK_COMPLETE` has landed and the mirror spawn queue has drained. A `LOAD_LEVEL` or
`SESSION_RESET` teardown and the session-end reset end it too. The hold
has no timeout. Unlike the `g_loading_events`
steps, it does not freeze `dwTimeGlobal`.

While the hold is up, `XrrNetManager::shroud_reconcile` (run on every `update`, above the `game_live`
gate) mutes master volume, sets `g_bDisableAllInput` and `AF_GODMODE_RT`. `shroud_release` undoes all
three when the hold clears or the session ends. `xrr_intercept_level_change` drops a level-changer
touch that arrives during the hold. Details:
- Input needs sealing because the hold suppresses vanilla's prompt `CUISequencer`, which would
  otherwise `IR_Capture()` input (`ui/UIGameTutorial.cpp`), so `CLevel` stays the input receiver. The
  sequencer ignores `g_bDisableAllInput`, so the prompt works on the frame the hold releases.
- The shroud is re-asserted every tick, not set once: `CRenderDevice` restores master volume to 1.0 when
  precache ends (`src/xrEngine/device.cpp`), and a load-time script's `show_indicators()` clears
  `AF_GODMODE_RT`.
- `AF_GODMODE_RT` is vanilla's scripted-sequence invulnerability bit (`CActorCondition::GodMode` tests
  it with `AF_GODMODE`), not console-backed. The release clears it unconditionally, as
  `show_indicators()` does, and never touches the player's `g_god` (`AF_GODMODE`).
- `xrr_should_hold_load`'s ready branch releases the shroud inside the same `game_loaded()` call that
  then creates the prompt, so input returns on the prompt's frame. `reset_session_flags` releases it at
  `end_session`, where `update` may never run again; the per-tick reconcile catches any other clear.
- Logged on the edges: `hold shroud ON — input locked, god RT set, sound muted` and
  `hold shroud OFF (<reason>)`.

**Vanilla (script): `scheduler_flush` lifts the scheduler's item cap for the level's first seconds.**
`level.scheduler_flush(true)` (`level_script.cpp`) sets `IGame_Level::schedulerFlush`.
`CSheduler::ProcessStep` then takes up to 65536 items per step instead of `scheduler_batch_size`; the
time budget still applies. The repo-root `gamedata/scripts/aaaa_script_fixes_mp.script` sets it at
`actor_on_first_update` and clears it through a time event 8 s after `on_loading_screen_dismissed`. On
a peer the dismissal comes only after the hold releases, so the flag spans the whole join bulk.
`schedulerFlush` is not initialised by any constructor, so before the first script call its value is
whatever the level's memory held.

## Frame time during a join

**Vanilla: `Device.dwTimeGlobal` is frozen for the whole load.** Only `CRenderDevice::FrameMove`
writes it, from `TimerGlobal`. During a load `on_idle` returns before `FrameMove` (see the
[loading-screen pump](networking.md#the-inbound-queue-and-the-dispatch-pumps)), so `dwTimeGlobal` keeps the value of
the last frame before the load. On the first frame after the load,
`dwTimeDelta = dwTimeGlobal - _old_global` covers the whole load in one step. `fTimeDelta` is smoothed
and clamped to 0.1 s; `dwTimeDelta` is not. Anything that advances by `dwTimeDelta`, including the
[a-life clock](networking.md#the-world-clock), therefore jumps by the load's length.

**Vanilla: `dwTimeGlobal` is the frame's start, not "now".** It is set once per frame. Inside a frame
that lasts long, every read of it is stale by the frame's age. `Device.TimerAsync()` reads the same
timer live.

**xrRazom: on a peer, the frame that applies the join can last seconds.** The first live frame after a
load drains the held actor state and the join bulk. On GAMMA that frame has been measured at about 4 s.
Neither the join-flow drain nor the held replay has a budget, and the bulk handlers are heavy. Two
consequences:
- A handler that compensates a host sample with "now" double-counts. The objects it seeds advance by
  frame delta on their next update, which adds the whole long frame again.
- Objects updated in the same frame sit on either side of the dispatch: some have already updated this
  frame, some have not.

Frames after the apply stall too. On a GAMMA peer, the 15.7 s from `JOIN_PRE_COMPLETE` to the first
mirror spawn held one 11.3 s frame and others of 2.4–3.9 s, and a 30.4 s step came just before
`JOIN_PRE_COMPLETE`. One such
frame crosses any wall-clock deadline of a few seconds in one step, which is why queues of one-shot
wire state are bounded by edges or frame counts instead
([alife-objects-ids.md](alife-objects-ids.md#deferred-and-id-keyed-queues)).

The rule: seed a frame-integrated value (one the object advances by frame delta on each update) from
the clock the object was last advanced to, not from now. The peer's handler computes:
- `local = host_value + (object_clock - arrival_time)`;
- the arrival on the `TimerGlobal` clock as `Device.TimerAsync() - xrr_msg_queue_wait_ms()`.

The torrid-zone phase sync does this: `JOIN_TORRID_ZONES` in `net/xrr_rpc_join.cpp`, anchored on
`CTorridZone::animator_time()`. Its host side, in `sync/xrr_join_sync.cpp`, corrects for the host
animator's own age the same way.

**xrRazom: `xrr_msg_queue_wait_ms()` is the message's age since the transport received it.**
It is `GetTickCount() - recv_ms` for the message `dispatch_one` is running (`net/xrr_net_rpc.cpp`);
0 for a synthesised dispatch. Because `recv_ms` comes from GNS's arrival stamp, the wait includes the
time a message sat in the socket while a load frame pulled nothing, which is often seconds. The value
is meaningful only inside a handler, on the main thread. Handlers also use it to drop stale input
(`sync/xrr_vehicle_sync.cpp`, `sync/xrr_mounted_gun_sync.cpp`), and the host's `PLAYER_STATE` relay
counts it into the sample's upstream lag (`relay_player_state`, `net/xrr_rpc_player_sync.cpp`) †.

## Merging the MT upstream

**xrRazom: diff a rewritten engine function against the MT upstream, not against vanilla.** A three-way
merge silently keeps one side's deletion of a guard (no conflict is raised), so a lost guard looks like an upstream
defect. The renderer's `creationGuard` ([shader Lua state](#the-level-loader)) was lost this way. The
checks every merge runs to catch this are in [upstream/00_plan.md](../mt/upstream/00_plan.md) §5.

**xrRazom: the DX10 sampler binding is a deliberate superset.** `adopt_dx10sampler`
(`src/Layers/xrRenderDX10/dx10ResourceManager_Scripting.cpp`) binds 18 sampler methods (`clamp`, `wrap`,
`mirror`, the filter and min/mip/mag setters), where upstream keeps only `clamp` active. Keep the
superset when merging.
