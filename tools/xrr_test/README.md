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

Neither pass holds the host-only tests (`gamma_dao_regen`, `new_game_ends_session`),
the probes (`aim_point_offset`, `is_enemy_cost`, `pda_ranking`, `npc_stream_budget`,
`devtools_profile`, `gamma_coop_profile`) or `repl`; run those with `-Test`.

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

Every line is flushed immediately, so a crashed run still shows how far it got.
Saves are per-machine; a test's `save` must exist in the host install.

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
