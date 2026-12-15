# Scripted in-game tests

Dev-only. Nothing under `tools\` is staged, so none of this reaches a release or dev zip.

```powershell
.\test.ps1 -Test tools\xrr_test\tests\smoke.lua          # host only
.\test.ps1 -Test tools\xrr_test\tests\smoke.lua -Peer    # host, then peer joins over LAN
.\test.ps1 -Test tools\xrr_test\tests\squad_rows.lua -Peer -Gamma   # GAMMA host via MO2 + flattened peer
```

`-Save <name>` loads that host save instead of the test file's `save`, e.g.
`-Gamma -Save test_place` for a test written against vanilla's `29`.

`-ExtraArgs "<args>"` appends to every role's command line, for a test's own options:
`npc_stream_budget.lua` takes `-xrr_stress N`, N creatures held fighting in the peers' far band.

`-Gamma` takes the host from `$XrrGammaEnvs` (`-GammaEnv <name>`, default the Default row),
launched with `ModOrganizer.exe -p <$XrrGammaProfile> run <exe> -a <args>`, and the peer from
`$XrrGammaPeerRoot`. Deploy with `build_gamma.ps1` first; the test's `save` must exist in the
GAMMA game's `appdata\savedgames`. An MO2 the run started is closed at the end.

`test.ps1` copies `modxml_xrr_test.script` into the deployed install(s), launches with
`-ltx xrr_test.ltx -nointro -no_focus -xrr_role <role> -xrr_test "<file>"` (`-no_focus`: the
window opens behind yours, not topmost, and never clips the cursor), waits for exit
(killing stragglers at `-TimeoutSec`), removes the runner, and copies the logs to
`_build\_test\<stamp>-<test>\`. Exit code 0 only if every role logged `DONE ok`
and no `FATAL ERROR`, then exited cleanly: its log ends with
`[xrLogger] InternalCloseLog called` and the process returned 0. A role that
passed but failed that last check is reported as `CRASH at exit`.

A `-Test` (or `-Suite -Isolated`) role whose log holds a `FAIL` or `ERROR` line of its own
fails as well, whatever its `DONE` says: each Lua VM of such a run counts from zero, so the
last one's `DONE ok` knows nothing of a check that failed before a reload. A suite carries
its count from VM to VM (the `cursor` file below) and keeps its per-test verdicts (both not run †).

A role whose log holds a `![xrRazom][phase] illegal edge` line fails too; the count
and the first lines are printed like a `FATAL ERROR`. By default such an edge also
asserts and ends the process; `-PhaseAssertOff` forces `xrr_phase_assert 0` on every
role, so the edge is only logged and one launch shows every illegal edge of the run.

## Suites: many tests per launch

```powershell
.\test.ps1 -Suite base_sample -Peer                  # tools\xrr_test\suites\base_sample.txt
.\test.ps1 -Suite base_sample -Peer -From despawn_request
.\test.ps1 -Suite base_sample -Peer -Isolated        # one launch per test, to bisect a leak
```

The regression passes are suite files too, one command each:

```powershell
.\test.ps1 -Suite base_pass -Peer               # base Anomaly, 8 worlds in one launch
.\test.ps1 -Suite gamma_pass -Peer -Gamma       # GAMMA, 5 worlds in one launch
.\test.ps1 -Suite gamma_pass -Peer -Gamma -Launch 1    # only the first world
```

Neither pass holds the host-only tests (`gamma_dao_regen`, `new_game_ends_session`,
`join_trial_keeps_world`, `solo_load_no_session`, `menu_level_frame`),
the probes (`aim_point_offset`, `is_enemy_cost`, `pda_ranking`, `npc_stream_budget`,
`devtools_profile`, `gamma_coop_profile`), the three-player `reach_unification_3p`,
`fanout_one_peer_fails_3p` and `send_buffer_full_fanout_3p` (not run †), `forced_task_mixed_ready_3p`, `stash_remove_two_peers_3p`,
`companion_flag_split_3p`, `pstor_hold_two_peers_3p`, `drop_routed_3p` and `money_relay_3p` (`-Peer -Peer2 peer2`), the host + peer `scope_survives_transition`, `forced_task_during_load`,
`stash_spot_survives_transition`, `drop_answer_across_transition`, `drop_before_ready`, `credits_parked_during_load` and
`progress_flush_at_level_change` (not run †) and `redirect_keeps_barrier` (they end on Jupiter), the host + peer `corpse_drag_bone` (the refusal it looks for is logged once per connection), the host + peer
`peer_live_held_with_ready` (it changes level twice, beside `peer_transition_latch`), `save_load_discards_items`, `stale_requests_after_save_load`,
`drop_promoted_row` and `money_reported_at_once`, `peer_save_gate_identity`, `pstor_first_report` and `pstor_partial_report` (not run †), the tests under
[Pump seat and world entry](#pump-seat-and-world-entry), the host + peer `send_buffer_full` (not run †;
its peer is dropped and rejoins twice, `reloads`, so it may sit mid-world as `corpse_join` does), the host + peer
`peer_bare_disconnect` (not run †; its peer leaves with a bare `disconnect` and rejoins, `reloads`), the host + peer `row_flags_join` and `join_behind_esc_menu` (they set state in solo,
before the peer joins, so they run alone or first in a suite), the host + peer `drop_on_death` (the peer dies and quits
itself, so it ends the launch), the four tests of the `player_singletons` suite
(`-Suite player_singletons -Peer`),
or `repl`; run the others with `-Test`. `base_pass` runs `drop_refused_by_host` and `drop_routed` after
`put_sell_put_back`: each routed drop logs one `InvRemove no-op` line, capped at 40 per process, and
that test compares their counts.

The host + peer item-data tests are in no suite yet (none has run †): `item_data_applied` (`reloads`:
its peer leaves and rejoins), `item_data_npc_slot`, `item_data_host_write_pickup`, `scope_section`
(rewrites `wpn_sks`'s `scopes_sect` in memory on both machines), `se_voice_hold` and `se_data_replace`
(a received blob removes the se keys it lacks, from the host and from the holder).

A suite file holds a `save <name>` line (`-Save` overrides it), then test names in
run order; `#` starts a comment. A `---` line starts another world, which may have
its own `save` line: the host loads that save in the running game (`LOAD <save>` in
its log), a connected peer follows it, and a peer whose session ended goes back to
the menu and rejoins. A world boundary costs a save load, not a game start: on
GAMMA about 35 s against about 4 minutes. `-Launch <n>` runs only the n-th world.
The tests run like this:
- Each test logs `BEGIN <test> timeout=<s>` and `END <test> ok|failed|aborted`;
  `test.ps1` prints one row per test with each role's verdict, `NOT RUN` for
  tests the launch never reached.
- The host starts test *k* on every peer (`xrr_t_go = <run>|<k>`) and waits for
  each peer's `xrr_t_end` (or its leaving) before *k+1*. A test with no peer
  function leaves the peer idle.
- All roles start at once. A peer waits at the menu until `test.ps1` sees the role
  before it log `READY`, then connects, retrying every 5 s until the host takes it.
- Nothing is reset between tests: a test leaves the world as it found it, or runs
  late. A test that needs the players together moves them there itself
  (`xrr_goto`), and checks the distance with `t.flat_distance`: `xrr_goto` snaps to
  the AI graph, which may lie well below where the other player stands.
- A call that makes the engine bind a script callback (an object's `use`, a door's
  or button's `use_callback`, `run_talk_dialog`, an inventory UI) goes through
  `t.main(fn)`, so the callback is bound to the main Lua thread and not to the
  test's coroutine.
- `timeout` counts from the test's `BEGIN`. `t.wait` / `t.wait_until` fail the
  test when it runs out, when the other side's part of it aborted, or when the
  host moved on (peer). The failure is raised inside the test, so its own `pcall`
  restores still run, and then every `t.defer(fn)` the test registered.
- A failed or aborted test ends only itself: the host tells the peers to drop
  their part (`<run>|<k>|skip`) and goes on with *k+1*. A test that aborts skips
  the rest of its own body, so anything a later test depends on (god mode, held
  health, spawned NPCs) is put back in `t.defer`.
- `test.ps1` holds the display on for as long as it runs (`SetThreadExecutionState`),
  so the idle screen lock does not start: behind a locked desktop both games drop to
  a few frames a second and the run is void. A lock forced by policy or by hand
  still voids it; the `[RPC-stats] N frames` lines show a throttled run (about 18
  per 5 s against 80 and up).
- Every test starts with `g_god on` on each machine (set at its `BEGIN`, where the
  exe has the command: `-dbg`). Only a test of incoming damage, or of the downed
  state, whose condition tick god mode skips, turns it off, and it clears the
  hostile NPCs it spawned before it ends. `alife_release` does nothing for a
  creature with no squad; release a lone mutant with `xrr_release_entity(id)`.
- The launch ends early only when a peer leaves outside a world's last test or a
  `reloads` test, on a crash, or on a stall (a test past its timeout + 60 s by the
  wall clock, e.g. a dead actor that no longer ticks). `test.ps1` then relaunches
  from the first test that never ran; `-NoRelaunch` prints that `-From` line instead.
- Each test body runs in a Lua thread of its own: an engine-held callback stays
  bound to the thread that set it, so one left by an earlier test must not fire
  into a later test's suspended coroutine.
- Each world load is a new Lua VM; a `cursor` file in the role's `-xrr_repl` folder
  carries where the suite stands. A test that reloads its world itself (a level
  change, a save load, a rejoin) declares `reloads = true` and is run again from
  the top in the new VM, logging `RESUME <test>`; its own markers tell the entries
  apart. Any other world restart mid-test fails that test and the suite goes on.
- A test that ends with the peer leaving, the session ending or the peer dead
  (`peer_leaves`, `host_ends`, `player_record`), or that leaves the world unusable
  (`refused_change_level`, `level_transition`), is the last of its world.
- After the suite's last test the peers quit and the host waits for them to leave.
- Test files are copied into the run folder's `suite\` and loaded at their turn.
  Only a world's first loads at the first actor update, so a test with file-scope
  code goes first in its world.

## Pump seat and world entry

Run each alone with `-Test`; none is in a suite (each needs solo, reloads its world, takes
an extra argument or a third player). The runnable ones have run on base Anomaly with every role
on one PC. The defect each one fails on:

| test | command | fails when |
| --- | --- | --- |
| `join_behind_pause` | `-Peer` | a host paused by script (`device():pause`), not by the menu, does not accept the first peer or keeps its pause; a pause nothing lifts shows as a stall, not a `FAIL` |
| `join_behind_esc_menu_3p` | `-Peer -Peer2 peer2` | the second peer, joining behind the host's open menu with the first live, is held or the host's clock stops again |
| `deferred_load_level_replay` | `-Peer` | the host's redirect, landing while the peer's ChangeLevel boot to a third level (Pripyat) is in flight, is not deferred and replayed after that world's first update; the peer refuses the host's transition first, so it ends on Jupiter (a redirect slower than the boot's tail is handled live and fails the run) |
| `late_first_update_deltas` | `-Peer` | an actor info delta reaching a peer that left and is rejoining before its binder's first update is lost or applied out of order (the window is hit by spread, not pinned), or the held state does not replay ahead of the first-update listeners, or the rejoined world does not go live once behind them |
| `late_first_update_deltas` | `-Peer -ExtraArgs "-xrr_no_xrr_first_update"` | as above with xrRazom's own `actor_on_first_update` listener unregistered in every world (the runner does it at `on_game_load`): the world must go live and the hold replay without it |
| `keep_lua_first_update` | not runnable | `-keep_lua` reruns every script's `on_game_start` in the kept VM, and xrRazom's patches wrap vanilla functions there without a wrap-once guard: `xrr_patch_meet` saves its own wrapper as the original and the first save load dies on a Lua stack overflow. Vanilla's `on_game_start`s wrap nothing; xrRazom's unguarded wraps are too many to fix here |
| `peer_drops_during_host_load` | `-Peer` | the peer leaves as the host loads (a save load, then 3 s into a level change), and the host does not unregister it between the old world's end and the new one going live, serves it a cut or `WORLD_CREATE` after the save load, or holds no peer, two, or one that never goes live again; ends on Jupiter |
| `world_live_window` | `-Peer` | across a host save load and a host level change, on either side, the old world does not go down before the next goes live, a world goes live twice, or first-update Lua does not read `GameLoaded` true and `IsGameLoaded()` false; ends on Jupiter |
| `first_update_chain_guard` | `-Peer -ExtraArgs "-xrr_throw_first_update"` | a throw at the end of the `actor_on_first_update` dispatch, in a session, is not caught and logged by xrRazom's chain guard, or the binder's first update does not run to its end (`afterFirstUpdate`); the switch makes the runner raise once per world |
| `menu_level_frame` | (host only) | a session that ends while the ESC menu is open leaves the level registered twice in `seqFrame` once the menu closes: `CLevel::OnFrame` runs twice a frame |

`save_load_resets_peer`: host save load with a peer the save does not know: the peer is
unregistered before the load, no leased id is lost at an alife load in the whole launch, and none
of its in-flight messages is logged as from an unknown sender.

`join_autosave` (`-Peer`): a new character's join writes one host autosave whose sidecar holds it,
and loading that autosave detaches the peer as a known player with no second character select.

Each command is `.\test.ps1 -Test tools\xrr_test\tests\<test>.lua` plus the column. The
Steam-overlay join from a solo ESC menu needs Steam and has no test.

## Two peers

```powershell
.\test.ps1 -Test tools\xrr_test\tests\smoke.lua -Peer -Peer2 peer2                          # all on this PC
.\test.ps1 -Test tools\xrr_test\tests\smoke.lua -Peer -Gamma -Peer2 remote -Save test_place  # 2nd peer on the other PC
```

`-Peer2 <name>` adds a role `peer2`: a `$XrrDeployTargets` row, or with `-Gamma` a
`$XrrGammaEnvs` row. It runs the test's `peer` function and logs as `[xrr_test][peer2]`.
- Every role starts at once, but each peer connects only on the previous role's first
  `READY` (a `join` file in its `-xrr_repl` folder), so the first joins come one at a
  time. Rejoins at a later world are not ordered. Two peers starting together, and a
  remote role's `join` file over the share, have not been run †.
- The host sets the peer var `xrr_t_go` on every peer once all are in and named; peers wait
  for it before `peer(t)`, so none runs and leaves before the last has joined.
- A peer whose record the host's save lacks gets character creation; the runner presses
  Start with the defaults. A save written once everyone is in (`npc_stream_budget.lua`
  writes `xrr_test_pump`) carries every peer's record, for a returning-player join.
- A peer still running 90 s after the host has exited is killed.

## Two PCs

A target whose root is a `\\server\share\...` path (`remote` in `$XrrDeployTargets` /
`$XrrGammaEnvs`) runs its role on that PC:

```powershell
.\build.ps1 -To host,remote                                      # same build on both
.\test.ps1 -Test tools\xrr_test\tests\smoke.lua -Peer -PeerTarget remote
.\test.ps1 -Test tools\xrr_test\tests\smoke.lua -Peer -HostTarget remote -PeerTarget peer
.\test.ps1 -Test tools\xrr_test\tests\squad_rows.lua -Peer -Gamma -GammaPeerEnv remote
```

The role is launched by `remote_agent.ps1`, running in the desktop session of whoever is
logged on there: a process started over WinRM gets session 0 with no desktop, and
`schtasks /S` needs admin rights and open RPC on the remote, and cannot pass a new
command line to a task without rewriting it. The agent needs only the SMB share the
deploy already uses.

One-time setup:
1. On the remote PC, allow PowerShell scripts for the session it runs in (the shortcut
   below passes `-ExecutionPolicy Bypass`).
2. Run any remote test once: `test.ps1` copies the agent to `<share root>\xrr_test_agent\`
   (`\\other-pc\d` → `D:\xrr_test_agent\` there) and stops, saying none is running.
3. On the remote PC, start it, and put a shortcut to the same line in `shell:startup`:
   `powershell -NoProfile -ExecutionPolicy Bypass -File D:\xrr_test_agent\remote_agent.ps1`.
   `test.ps1` refreshes the file whenever the repo's copy changes and refuses to run until
   the agent is restarted.
4. On the PC that hosts, Windows Firewall must allow inbound UDP 27015 to the game exe
   (the allow-rule the first-launch prompt creates for that exe is enough): the peer connects by IP (`xrr_host_steam off`), to the address of the host's route
   toward the other PC, passed to the runner as `-xrr_connect <ip>:27015`.

How a remote run differs:
- The test file and the REPL channel go to `<share root>\xrr_test_agent\<stamp>-<role>\`
  and are deleted after the run; `repl.ps1` follows the run's `repl\<role>.link` there.
- The remote log is named after that PC's Windows user, so every `xray_*.log` in its
  `appdata\logs` is moved into the run folder as `<role>-previous-<name>` before launch.
  The new one is accepted only if its own install path matches the target root.
- A warning is printed when the two installs' exes differ: a remote target receives only
  the builds that name it in `-To`.
- A test that reads its own log mid-run still works: `os.getenv("USERNAME")` is the
  remote's user.

## Test file

```lua
return {
    save      = "<host save name>",   -- loaded from the host's main menu
    connect   = "127.0.0.1:27015",     -- optional, peer's target
    timeout   = 300,                   -- seconds from the role's first update
    join_timeout = 600,                -- host waits for the peers (default 300 s each), peers for its go
    peer_grace = 120,                  -- host waits this long for peers to quit first
    keep_open = false,                 -- true: don't quit at the end (debugging)
    reloads   = false,                 -- true: the test reloads its world and re-enters from the top
    solo = function(t) ... end,        -- optional: the host, before READY, so no peer has joined (first world only)
    host = function(t) ... end,
    peer = function(t) ... end,        -- runs after the join settles
}
```

Role functions run as coroutines from `actor_on_update`, so they can block:

| call | effect |
| --- | --- |
| `t.wait(sec)` | sleep in game time |
| `t.wait_until(pred, sec, what)` | poll `pred()` each tick; fail on timeout |
| `t.check(cond, name, detail)` | log `PASS name` / `FAIL name: detail`, keep going |
| `t.fail(msg)` | log `FAIL msg` and abort the role |
| `t.cmd(c)` | run a console command |
| `t.log(msg)` | log a `[xrr_test]` line |
| `t.peers_done()` | host: wait until every peer has finished this test or left the session |
| `t.defer(fn)` | run `fn` when the test ends, passed, failed or aborted |
| `t.main(fn)` | run `fn` on the main Lua thread at the next tick, wait, return its results (errors re-raised) |
| `t.flat_distance(a, b)` | horizontal distance between two positions |
| `t.clear_hostiles(radius, opts)` | host: release every squad hostile to the actor (a monster squad, or a faction at war with the player) with a member within `radius` m (default 250) on the actor's level, online or offline; logs one `clear_hostiles` line naming up to 20 and returns the count |

`t.clear_hostiles` releases rather than kills, so nothing leaves a corpse, loot, news or a
death callback in the logs a test reads. It keeps every squad spawned since the test's
`BEGIN` (`opts.own = true` includes them), any squad holding a player's avatar, any story
squad or squad with a story member (traders, quest NPCs), and the ids
in `opts.keep` (a set). Lone creatures are never touched: a test spawns those itself. The
simulation respawns squads, so a test calls it right before the part a hostile could
disturb, not once per world. `test_place` keeps a controller (squad `simulation_controller`)
near the test spot; its psy attack blocks the host's weapon slots, and only the attack's
end (`CControllerPsyHit::deactivate`) unblocks them. Tests that teleport the host,
hold it in place or count on its weapon slots use a 250 m radius: the controller's sight
(`eye_range` 60 x `max_view_distance` 2.0 in `m_controller.ltx`) plus the 120 m `away` point
those tests send the players to, which is the default.

Every line is flushed immediately, so a crashed run still shows how far it got.
Saves are per-machine; a test's `save` must exist in the host install.

Test-only console commands exist only under `-xrr_test` / `-xrr_suite` ([COMMANDS.md](COMMANDS.md)), among them:
- `xrr_test_state` — host: optionally sets an item's ammo/launcher/addons on its record or live object, then broadcasts its `ITEM_STATE` through the normal path.
- `xrr_test_fail_send <TYPE> [count] [skip] [peer netid|any] [result]` — either role: fails reliable sends of a type, all or to one peer; with a result (`25`: send buffer full, `3`, `8`) the failure goes through the real refusal path, so `25` ends the link. Positional: a result needs a count, a skip and the peer slot (`any`) before it.

A test that reads its own log mid-run (`pstor_caps.lua`, `save_load_cut.lua`) must:
- name the file `xray_<os.getenv("USERNAME")>.log`: `user_name()` can read `player` on a
  peer, while the file keeps the Windows user's name it was opened with;
- call `flush()` and then `t.wait(1)` before reading: `flush()` only asks the logger thread.

A host save load sends each peer through the main menu on a live link (the DETACH
rebuild); the runner reconnects a peer only when `XrrNet():IsConnected()` is false,
from the menu's own `Update`. A peer in a world whose session is gone (3 s with no
link while waiting for the host's go) runs `disconnect` to get back there.

## Interactive session (REPL)

`tests\repl.lua` runs no checks of its own: each role serves Lua chunks sent by
`repl.ps1` until one calls `stop()`. Start the run in the background, then send:

```powershell
.\test.ps1 -Test tools\xrr_test\tests\repl.lua -Peer -TimeoutSec 3600
.\tools\xrr_test\repl.ps1 'level.name()'                         # host by default
.\tools\xrr_test\repl.ps1 -Role peer 'XrrPlayers():GetPeerCount()'
.\tools\xrr_test\repl.ps1 -File my_probe.lua -TimeoutSec 120
.\tools\xrr_test\repl.ps1 -Role peer 'stop()'                    # peers first, as always
.\tools\xrr_test\repl.ps1 'stop()'
```

- A chunk runs inside the role's coroutine with `t` in scope, so it may block on
  `t.wait` / `t.wait_until`. An expression's value is printed (tables to depth 3),
  as are `print(...)` lines; locals die with the chunk, globals live until the VM does.
- The channel is `<run folder>\repl\<role>\` (`cmd.lua` in, `reply.txt` out); `repl.ps1`
  uses the newest run under `_build\_test` unless given `-Run`. Every command and its
  status also lands in the role's log as `[xrr_test][<role>] repl #<id>`.
- A chunk that rebuilds the VM (level change, save load, the peer's join) never replies:
  `repl.ps1` times out saying the chunk was taken. The role restarts `repl.lua` in the
  new world; wait for a fresh `READY` in its log. The chunk is not run twice.
- Nothing answers on the main menu, a load screen, or while the game is paused.
- `t.fail` inside a chunk replies `error` but counts toward the run's failures.
