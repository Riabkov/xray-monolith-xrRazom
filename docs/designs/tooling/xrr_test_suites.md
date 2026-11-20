# Scripted test suites: many tests per game launch

Status: stages 1–3 built. A whole pass is one launch: worlds separated by an
in-game save load, a failed test ending only itself, and the roles booting
together. Run on base Anomaly (`base_sample`, `base_pass`: 38 tests in 12 min) and
on GAMMA (§What a launch costs). Stage 4 is proposed.

`test.ps1` once launched the game per test file: host, then peer, join, run, quit.
On base Anomaly that overhead is about 20–25 s. On GAMMA it is minutes, which
makes a full pass over the 55 files in `tools/xrr_test/tests/` an afternoon. This
design lets one launch run an ordered list of tests, across several worlds. The
`-Test <file>` path keeps its behaviour.

## Decisions for the user

1. **What follows an abort, crash or stall in test *k*.** Revised in stage 3: an
   abort (a failed wait, a script error) ends only test *k*; the host tells the
   peers to drop their part and goes on with *k+1*. A crash, a stall or a peer
   lost mid-world still ends the launch, and `test.ps1` relaunches from the first
   test no role reached, so it cannot loop. `-NoRelaunch` prints that `-From` line
   instead. The first GAMMA pass spent about 20 of its 80 minutes on four
   relaunches that were aborts, not crashes.
2. **Merges and splits:** the four in §Merges and splits, nothing more.
3. **Tests that restart the Lua VM** (level change, save load, peer rejoin).
   Revised in stage 3: such a test declares `reloads = true` and re-enters from
   the top in the new VM, as it did alone, so it shares a world. A suite's world
   boundary is a host save load in the running game (§Worlds).
4. **One fixture per environment.** A suite names its fixture, and a test's
   `save` is only its default for a single run. On GAMMA this holds for the 19
   `29` tests run on `test_place`: each found what it needs (a door and a button,
   a campfire, an online stalker), and none of the failures below is a fixture
   problem. On base Anomaly the passes keep each test on the save it was written
   against, since a launch there costs seconds.

## What a launch costs

From the runs in `_build/_test/`, timestamped since `test.ps1` forces
`log_timestamps 1` (the GAMMA installs had it off).

| Run | Base Anomaly | GAMMA |
| --- | --- | --- |
| launch → host `READY` | 10–15 s | 103–122 s |
| launch → peer joined, first test | 20–34 s | 166–177 s |
| `smoke` (3 s of test) | 27 s host + peer | 83 s host only |
| `rescuer_downed_mid_hold` | 98 s | 320 s |

So a GAMMA host + peer launch spends about 3 min before its first test. The 48
files that give a verdict took 48 launches, about 2.5 h of loading. Stage 2's
`gamma_pass` took 8 launches and, with four abort relaunches, 80 min for about
15 min of tests.

| Boundary | Base Anomaly | GAMMA |
| --- | --- | --- |
| cold launch → peer joined, roles one after the other | 20–34 s | 4.1–4.5 min |
| cold launch → peer joined, roles booting together | 28 s | 4.2 min |
| host save load, the peer following on its live link | 8–15 s | 33 s (`save_load_cut`) |
| host save load after the session ended, the peer rejoining from the menu | 7–25 s | 39–43 s |
| host save load with the peer's actor dead (`player_record`) | 12 s | 38 s |
| peer leaves and rejoins (`corpse_join`) | 9 s | 30 s |
| whole pass | 12 min, 38 tests (`base_pass`) | 29 min, 46 tests, one crash relaunched (`gamma_pass`); 80 min in stage 2 |

## The tests by slot

The slot is decided by hand and recorded only by where a test sits in a suite file.

| Slot | Tests |
| --- | --- |
| **first**: needs the peer's first actor update, so it must be test 1 | `peer_emission_managers`, which snapshots the managers at file load |
| **shared**: runs anywhere in a launch | `activatables_wraps`, `avatar_state_identity`, `avatar_weapon_slot`, `campfire_matches`, `code_hygiene`, `corpse_gates`, `creature_mirror_fixes`, `deferred_deadlines` (early), `despawn_request`, `downed_player_targeting`, `gamma_furniture_pickup`, `gamma_gift_after_create`, `gamma_item_mdata_riders`, `gamma_patch_fixes`, `gamma_stealth_per_player`, `irc_preconditions`, `is_enemy_peer_identity`, `item_possession`, `item_sync_gaps`, `lua_cpp_batch1`, `lua_cpp_batch2`, `mirror_lifecycle`, `net_dispatch_fixes`, `paw_switched_off_task` (host only), `peer_release_and_patch_guards`, `peer_save_load`, `pstor_caps`, `quest_reward_fixes`, `rescuer_downed_mid_hold`, `session_rules`, `smoke`, `squad_rows`, `squad_task_giver`, `task_shadow`, `upstream_2026_10_11`, `world_actions_fixes`; then, last, `new_storylines_scanner` |
| **world end**: ends the session, kills the peer or leaves the world unusable, so it is the last of its world | `peer_leaves` (§Merges and splits), `host_ends` (the `reader_guards` + `session_end` merge), `player_record` (the peer's actor dies), `refused_change_level`, `level_transition` (ends on Jupiter) |
| **reloads**: restarts the VM itself and re-enters from the top | `save_load_cut`, `gamma_offline_item_state`, `corpse_join`, `level_transition`; host only, so outside the `-Peer` passes: `gamma_dao_regen`, `new_game_ends_session` |
| **probe**: measures; its checks only confirm the measurement ran. Not in a regression suite | `aim_point_offset`, `is_enemy_cost`, `pda_ranking`, `npc_stream_budget`, `devtools_profile`, `gamma_coop_profile` |
| **tool** | `repl` |

`gamma_pass.txt` is one launch of 5 worlds:
- **World 1:** `peer_emission_managers`, the shared tests, then `peer_leaves`.
- **World 2:** `corpse_join`, `save_load_cut`, `gamma_offline_item_state`, then
  `host_ends`.
- **World 3:** `level_transition`, right after `host_ends`: its check that the
  "joined" tip shows once needs the peer on a fresh connection, and a peer that
  follows a host load keeps its connection.
- **Worlds 4–5:** `player_record`, `refused_change_level`.

`base_pass.txt` is 5 worlds: the shared `29` tests ending with `peer_leaves`, the
shared `test_place` tests with `corpse_join` and `host_ends`, then
`level_transition`, `save_load_cut` + `player_record`, and `refused_change_level`.

**Notes on the slots.**
- **`refused_change_level` ends its world.** After its refused `LOAD_LEVEL` the
  peer still applies the discarded `WORLD_CREATE`'s riders (info portions, actor
  pstor, Jupiter shadows), and the next test's peer no longer finds the host's
  avatar. Reproduced twice, on GAMMA, with `net_dispatch_fixes` after it; that
  test passes alone. Whether the host then treats the peer as on Jupiter is not
  yet confirmed †.
- **`new_storylines_scanner` goes last** because it jumps the clock to 21:30 and
  fails if its story tasks already exist.
- **Leave waits:** `activatables_wraps`, `campfire_matches`, `session_rules` and
  `lua_cpp_batch1` end their host function by waiting for
  `GetPeerCount() == 0`, only so that clearing their keys cannot race the peer's
  last read. They are shared once that wait becomes `t.peers_done()` (§Runner).

## What broke when tests shared a launch, before stage 1

- **The VM restart reruns from the top.** A host that drops to the menu reloads
  the fixture, and the runner starts again. In a suite this would silently rerun
  every earlier test.
- **The test file is loaded twice.** `on_menu` calls `load_spec()` for `save`
  and `connect`, so file-scope code also runs in the menu VM. `start_role` then
  loads the file again in the game VM.
- **Some test files act when they are loaded.** `level_transition` wraps
  `news_manager.send_tip`, `gamma_dao_regen` wraps two DAO functions, and
  `peer_emission_managers` snapshots the managers. All three run at file load.
- **The end of a test is the end of the launch.** The runner quits when the role
  function returns, and the host waits for peers to leave. Four shared tests wait
  for that departure themselves (§The tests by slot).
- **A runner key is reused.** `pstor_caps` uses `xrr_t_go`, the runner's own go key.
  - Other key names repeat across tests: `xrr_test_ids` in 6, `xrr_test_phase`
    and `xrr_t_phase` in 4 each, and others.
  - That only matters after an abort, because every test clears its own keys
    when it finishes; since stage 3 an abort no longer ends the launch.
  - A peer holds at most 32 vars, a cap enforced on the host and on the peer
    (`xrr_net_script.cpp`). The runner's 2 keys count against it.
    `player_record`, the one test that probes the cap, already tolerates them.
- **Three log scans have no start mark.** Most log-reading tests take a mark
  first. The exceptions read the whole log: `deferred_deadlines`
  (`check_no_drops`), `lua_cpp_batch1` and `lua_cpp_batch2`. In a shared launch
  they would see earlier tests' lines.
- **Leaks on success.**
  - Console variables: `downed_player_targeting` and `rescuer_downed_mid_hold`
    leave `g_god off` and `xrr_rescue 1`, and `mirror_lifecycle` and `squad_rows`
    leave `xrr_rpc_stats 1`, which is harmless.
  - Corpses: `corpse_gates`, `item_sync_gaps`, `mirror_lifecycle` and
    `session_end` never release theirs.
  - Actors: some tests leave an actor teleported. `downed_player_targeting`
    leaves the peer about 400 m away.
  - Inventory and money: matches from `campfire_matches`, money from
    `quest_reward_fixes`, the peer's rank from `code_hygiene`.
- **No stall is caught.** The coroutine and its deadline run only from
  `actor_on_update`, which a dead actor never gets. That is why `player_record`
  ends in the same tick as its kill. Today `test.ps1`'s `-TimeoutSec` is the only
  backstop, for a whole launch.

## Runner

Changes to `modxml_xrr_test.script` and `test.ps1`.

**Suite file.**
- `tools/xrr_test/suites/<name>.txt` has a first line `save <name>`, then one
  test file name per line, in run order. Base Anomaly and GAMMA get separate
  files, so nothing in a test says which environment it needs.
- `test.ps1 -Suite <name>` runs it as one launch. It passes the list with
  `-xrr_suite "<file>"` and the fixture with `-xrr_save`, so the menu never loads
  a test file.
- A full pass is several `test.ps1 -Suite` calls, one per launch: a wrapper
  script, or a few lines.
- Remote roles copy the listed test files into the run folder, as they copy the
  one file today.

**Loop and barrier.**
- Test 1 loads at `start_role`, where today's single test loads. That keeps a
  `first` test's file-scope code at the peer's first update. Every later test
  loads at its own `BEGIN`.
- The host starts test *k* by setting `xrr_t_go = <run>|<k>` on every peer. This
  is today's go, with an index added.
- Each peer runs *k*'s peer function and answers `xrr_t_end = <run>|<k>|<status>`.
  A test with no peer function answers at once.
- The host runs its own function, waits for every peer's `xrr_t_end` and moves
  on to *k+1*. Each key has one writer: the host writes `go` and the peer writes
  `end`. The peer stops clearing `go`, which it does today in `run_role`.
- `t.peers_done()` (host) waits until every peer has answered `xrr_t_end` for *k*
  or left the session. The four leave-waiting shared tests call it before they
  clear their keys, so they run the same alone and in a suite.
- After the suite's last test the peers quit, and the host's wait for them to
  leave ends the launch.
- A single `-Test` run is a suite of one, with no cursor.
- Each test body runs in a Lua thread of its own, resumed from the launch's
  coroutine. A luabind callback the engine holds is bound to the thread that set
  it (`docs/engine/lua-script-env.md`, callbacks). With one thread for the whole
  launch, a callback left by an earlier test fired into the thread a later test
  was suspended in. That is how `activatables_wraps` died with
  `cannot resume dead coroutine` as the eleventh test, though it passed alone.

**Abort, timeout and missing peer, all raised inside the test's coroutine.**
- `t.wait` and `t.wait_until` check after each yield, and fail the test with
  today's `error(FAIL, 0)` when:
  - the test's own `timeout`, counted from its `BEGIN`, has passed;
  - on the host, `GetPeerCount()` has dropped below `-xrr_peers` (not inside
    `t.peers_done()` on the last test);
  - on a peer, the host's `go` no longer names *k*.
- The tick loop resumes a sleeping coroutine early once its deadline passes, so
  a test asleep in `t.wait` also hears it.
- Because the failure is raised as an error, each test's own `pcall` and
  `guarded` restores run unchanged (`refused_change_level`, `activatables_wraps`,
  `session_rules`, `lua_cpp_batch2`), and then every `t.defer(fn)` the test
  registered. `t.defer` holds what a later test depends on: god mode, held
  health, spawned NPCs (`downed_player_targeting`, `rescuer_downed_mid_hold`).
- An abort ends the test. On the host the runner sets `go = <run>|<k>|skip`, gives
  the peers 60 s to answer and starts *k+1*. A peer's `end` of `aborted` aborts
  the host's part as well, so neither side waits out the other's timeout.
- The launch ends (`go = <run>|<k>|abort`, then `DONE aborted`) only when a peer
  leaves outside a world's last test or a `reloads` test, or a role's coroutine
  breaks outside a test.

**Cursor.** Each role writes `<run>|<k>|<state>|<failures>|<test failures>` to
`cursor` in its run folder: the `-xrr_repl` directory, which already exists per
role, locally and remotely. `state` is `run` from `BEGIN`, `done` from `END`, and
`load` (host) while it loads the next world. A new Lua VM reads it at its first
actor update:
- `load`: start the world at *k*;
- `done`: go on with *k+1*;
- `run` with a `reloads` test: run *k* again from the top, logged `RESUME`;
- `run` otherwise: charge *k* `FAIL world restarted` and go on with *k+1*.

## Worlds

- A `---` line in a suite file starts a world, optionally with its own `save`.
  `test.ps1` writes it into the list as `--- <save>`; the first world's save goes
  on the command line as before.
- After a world's last test the host writes the cursor `load`, then repeats
  `load <save>` every 5 s until its VM ends with the load. The host refuses a save
  load while a peer is still joining. A peer that left in `peer_leaves` reconnects
  within about 4 s; if the host's test body is still running then, the peer joins
  the old world first and follows the load after, at the cost of one more join.
  Seen once on base.
- `test.ps1` puts the world load on the stall clock: from the host's `LOAD` line,
  420 s until the next `BEGIN`. A `RESUME` keeps its `BEGIN`'s clock, so a
  `reloads` test that never stops reloading still stalls.
- A connected peer follows the load on its live link. A peer whose session ended
  waits 3 s without a link, runs `disconnect` and reconnects from the menu.
- Every role starts its first world at once. A peer connects from the menu's own
  `Update`, retrying every 5 s by `time_continual()` (`time_global()` stands still
  at the menu, `docs/engine/lua-script-env.md`), and only once `test.ps1` has
  written `join` into its `-xrr_repl` folder on the previous role's first
  `READY`. That keeps `solo`, which runs in the first world only, and the first
  joins one at a time (`-Peer2` and remote roles not run since †). Booting
  together saves little: on GAMMA the host accepts no connection for
  about 40 s after its `READY` (its listen socket is open, its first frames are
  not), and the peer's own level load follows the join.
- `-Launch <n>` runs world *n* alone; `-From` starts at a test in whichever world
  holds it.

**No reset between tests.** A home reset (each actor put back where test 1
started, at health 1) was built and removed: it hid the position leaks the tests
should handle themselves, and it moved players under tests that expected them
where the last test left them. It was first suspected for `deferred_deadlines`'
"squad online again" timeout as a later test, but that also fails without it (1 of
3), so that failure is intermittent under load. Leaks are fixed in the tests
themselves (§Test fixes).

**Engine calls on the main thread.** `t.main(fn)` runs `fn` from the runner's tick.
A per-test thread alone did not stop `activatables_wraps` dying: the door's own
`use_callback` re-binds its scheme callbacks to the thread it runs on, so the
test's coroutine still died during its next `t.wait`. Calls that make the engine
bind a script callback go through `t.main`.

**Report and watchdog** (`test.ps1`).
- The runner logs `[xrr_test][<role>] BEGIN <test> timeout=<s>` and
  `END <test> ok|failed|aborted failures=N`. `PASS` and `FAIL` lines keep their
  format and belong to the open `BEGIN`.
- `test.ps1` prints one row per test, with each role's verdict.
- **Per-test clock.** `test.ps1` reads the open `BEGIN`'s timeout from each log.
  When that plus 60 s passes, it kills the launch and charges the open test
  `STALLED`. This catches a dead actor, a hung load screen and a runner that
  never ticks.
- **Exit watchdog.** Once any role has exited, the others get 60 s. The rule
  `test.ps1` applies after the host exits today then covers any role.
- **Crash.** A crashed role charges the open test `CRASH`. The tests no role
  reached are relaunched per decision 1. The exit-time checks (`DONE ok`,
  `InternalCloseLog`, exit code) still apply to each launch.
- **Options.** `-From <test>` starts a suite at a test. `-Isolated` runs each
  test of a suite in its own launch, to tell a real failure from a leak between
  tests.
- **Timeout.** In suite mode `-TimeoutSec` defaults to the sum of the test
  timeouts plus a load allowance. The per-test clock is what normally fires
  first.

## Test fixes

Small hand edits, done:
- **The four leave-waiting tests** call `t.peers_done()` in place of their
  `GetPeerCount() == 0` wait.
- **`pstor_caps`** has its own go key, and matches the nickname in either case.
- **`lua_cpp_batch2`** scans its log from the line count its peer function starts
  at. `lua_cpp_batch1` already counted before and after. `deferred_deadlines`
  keeps its whole-log scan: its gear check reads the join's materialize line, and
  a drop during the join is in scope, so it runs early in a suite instead.
- **`downed_player_targeting`, `rescuer_downed_mid_hold`** read `g_god` and
  `xrr_rescue` first and write them back at the end (the hosts' `user.ltx` has
  `g_god on`).
- **The tests that leave corpses** keep them; no later test reads them back.

## Merges and splits

Batching separate tests is where the time goes. A merge saves seconds and costs
failure isolation, so there are only these four:

- **`reader_guards` + `session_end` → `host_ends`.**
  - Both repeat the same three checks: the reset seen on the peer, the host no
    longer hosting, the host playing on solo.
  - Their setups differ: gear, money and a dropped item, or a live mirror and a
    corpse.
  - `host_ends.lua` keeps `session_end`'s fixture, `test_place`.
  - `reader_guards`' header named `Malformed message` as its subject, but nothing
    checked it. Each side of `host_ends` now scans its whole log for the reader's
    line, which audits the launch, since `host_ends` runs last.
- **`peer_leaves` (new).** It takes the two tails that need a departure, with the
  peer's `EndSession` as the one departure:
  - `lua_cpp_batch2`'s session-end blob check;
  - `net_dispatch_fixes`' teardown counts (`Peer disconnected` once, no
    `RELIABLE SEND FAILED`, no `(unregistered)`). These look at the host's
    disconnect drain, whichever way the peer leaves; before, the leave was the
    runner's plain `quit`.

  Both originals are now shared.
- **`smoke`** is the first shared test in every suite file, not a prologue. It
  needs no code.

Clusters that repeat a setup stay separate tests, because each checks different
code behind the same setup:
- squad ahead + goodwill: `squad_rows`, `squad_task_giver`, `irc_preconditions`,
  `creature_mirror_fixes`;
- a stalker killed into a corpse: `corpse_gates`, `item_sync_gaps`,
  `mirror_lifecycle`, `host_ends`, `lua_cpp_batch2`;
- peer crouch, weapon and fire: `avatar_state_identity`,
  `gamma_stealth_per_player`, `aim_point_offset`;
- peer downed at 0.08 health: `downed_player_targeting`,
  `rescuer_downed_mid_hold`.

## Stages

1. **Runner and report** (§Runner).
   - Prove the single `-Test` path gives the same verdicts as before.
   - Run a five- or six-test suite on base Anomaly: `smoke`,
     `peer_release_and_patch_guards`, `despawn_request`, `item_possession`,
     `squad_task_giver`, `session_rules`.
   - Run each `29` test alone on the GAMMA suite fixture, which settles decision 4.
2. **Test fixes, the merges and splits, and the suite files** for base Anomaly
   and GAMMA. Built: `base_pass.txt` and `gamma_pass.txt` are whole passes in
   one file each, launches separated by `---`, so one `test.ps1 -Suite` call runs
   a pass. Then the first full GAMMA pass.
3. **One launch per pass**, asked for once stage 2's GAMMA pass took 80 min:
   an abort ends only its test, the roles boot together, and a suite's launches
   became worlds behind an in-game save load, with `reloads` tests resumed from
   the cursor (§Worlds). Built; `base_sample` covers every way a world ends.
4. **Proposed:**
   - a helper library for the roster, spawn, log and phase code repeated across
     tests (45 files walk the roster by hand). It saves no launches, and every
     test it touches needs re-verifying on both environments;
   - log scans that apply to every launch.

## Findings from the first GAMMA runs

Each failure was rerun alone on GAMMA to tell a real failure from a leak between tests.

| Test | Alone | Finding |
| --- | --- | --- |
| `deferred_deadlines` | fails | The peer logs `[xrRazom][PDA] gave up on role srv=… spot=ui_pda2_mechanic_location`: a deferred PDA role gives up on GAMMA. Open. |
| `session_rules` | aborts | Fair Fast Travel's `utils_catspaw_mapspots.script:135` calls `pairs(nil)` on the `get_all_mapspots` result while the test runs. Open, for mod triage. |
| `pstor_caps` | failed, now passes | The test matched the host's PeerPstor line by the lowercased nickname; GAMMA's default `Peer` is logged as typed. Fixed in the test. |
| `activatables_wraps` | passes | Died in a suite with `cannot resume dead coroutine`. Fixed in the runner (one Lua thread per test). |
| `net_dispatch_fixes` | passes | Fails right after `refused_change_level`; that test now runs alone. |
| `item_possession` | — | Aborted once ("the dropped gift on the ground"), passed in the same slot in another run. Intermittent, not yet looked at. |
| `is_enemy_peer_identity` | — | Its "verdicts mostly agree" threshold fails about every other suite run on base Anomaly (10 of 24–28 differ, a quarter allowed). Intermittent; a check failure, so the launch goes on. |
| `deferred_deadlines` (base) | passes | As a later test of a launch, "the squad online again on the host" times out about 1 run in 2. Intermittent; not yet looked at. |
| `rescuer_downed_mid_hold` | passes | Once, "host carries a weapon" failed at its first line: the host's slots 2 and 3 were empty, cause not found. |
| `lua_cpp_batch2` | passes | In a suite the freshly spawned talker was not yet talkable and the host refused the peer's talk lock. The host now waits for `is_talk_enabled()`. |
| `downed_player_targeting` | passes | After earlier tests' `xrr_goto`, the peer stood on the AI graph 15 m below a raised host, and the dog took it. The peer now steps beside the host first. |
| `creature_mirror_fixes`, `mirror_lifecycle` | pass | "The peer's avatar next to the host" (3D, 15 m) never held after an earlier test's `xrr_goto`; now horizontal (`t.flat_distance`), as in six other tests. |
| `host_ends` | — | A wandering monster killed the host's own stalker late in a long launch; it is now invulnerable. On base, as a world's last test, it died once more although invulnerable; passes alone and after `corpse_join`. Open. |
| (peer crash) | — | GAMMA, stage 3: at the first world boundary, after `peer_leaves`, the peer ended its session, went back to the menu and reconnected; the host had already loaded the next world. The peer died entering it, in `CScriptStorage::reinit` → `lua_close` → `gc_finalize` → `delete_s<CScriptIniFile>` → `luabind::weak_ref::impl::~impl` → `get_weak_table` → `lua_pushlstring`: a `weak_ref` released while its state is being closed. `corpse_join` takes the same path (end session, disconnect, rejoin) and has not crashed in any run; the relaunch ran the rest. The cause is known: a Lua class on a wrapped C++ class (a script window) built inside a coroutine keeps that coroutine's `lua_State*` in its luabind back-reference (`class_rep::super_callback`, `weak_ref::impl`) and in its instance-table reference; once the coroutine is collected, releasing the object in the next `lua_close` runs Lua calls on freed memory. `gamma_patch_fixes` builds the sleep dialog inside its test coroutine on the peer, and `tests/lua_thread_refs.lua` (host only, in no suite) reproduces the crash on base Anomaly in two runs of two. Keeping the state's main thread in both references removes it, but an exe built that way ended every host-only save, load and quit with a heap-corruption exit code, also with no script window built, and that was not explained, so the change is not in the tree. Open. |
| `creature_mirror_fixes` | passes | "enemy_callback accepts the avatar: false" in both suites (base: first of world 2; GAMMA: mid world 1), and in stage 2's GAMMA run. Passes alone; after a peer rejoin its fight checks passed and it aborted on "the squad released on the host". A leak from an earlier test, not yet found. The abort is a second defect, of the test: it also fires alone and in base suites, while the host logs the squad's release (`[idspace] STATIC_RELEASED`) every time. The wait read `sq.id` from the squad record after `remove_squad()` had freed it, and tested only that the id was unused, though a fresh mint takes the lowest free id, which the squad's just was. The test now reads the id first, tests the section too, and logs what took the id. One run alone passed, the wait ending 63 ms after the release, and no id was taken again; the abort was intermittent, so one run does not show it gone. |
| `npc_stream_budget` | aborts | On base Anomaly the probe ended at setup, in the frame it began: "no smart terrain on k00_marsh with an 80 m grid spot", with its fixture save loaded and the peer joined. `mar_smart_terrain_5_8` is on the sim board and on the level; the longest of the ten grid walks (`level.vertex_in_direction`, 120 m asked) from its level vertex reached 7 m, so no bearing gives the 80 m the probe needs. Why the walk stops there is not known: no earlier run of the probe on base Anomaly is kept to compare with. Open. |
| (peer crash at the menu) | — | Base, once in a suite and once in a single run on an earlier exe: a process that left a world for the main menu died in `CMainMenu::Activate` → `full_memory_stats` → `CInifile::GetCacheStats`, inside the insert into that function's local string set. No xrRazom frame. The row is in [code_issues_to_revalidate.md](../../plans/code_issues_to_revalidate.md). Open. |
| `save_load_cut` | — | On GAMMA in `base_sample` (world 3, after `host_ends`) the host saw "0 dropped" discarded-timeline reports; it passed in `gamma_pass` world 2. The check needs the peer's KEY2 to ride the flush at the DETACH, a timing. Open. |
| `level_transition` | passes | Counts one "joined" tip, which only a fresh connection gets; a peer that follows a host load keeps its link. It now runs in the world right after `host_ends`. |
| `session_rules` (base) | passes | First in a world, the peer could not step clear of the host: four axis directions from the host's vertex all hit the navmesh edge at the Bar spawn. Now eight directions and three step lengths. |
| `corpse_gates`, `gamma_gift_after_create`, `gamma_stealth_per_player`, `downed_player_targeting`, `item_sync_gaps` | — | Failed in the stage 3 GAMMA pass's world 1, which ended with 8 red rows, after aborts that no longer end the launch. `item_sync_gaps` ("the bolt on the ground") and `corpse_gates` also failed in stage 2's relaunches, as `session_rules` (Fair Fast Travel) aborts in every GAMMA run. Not yet rerun alone. |

## Risks

- **A long launch puts more at stake per crash.** The relaunch from the first
  test no role reached bounds the loss to the test that crashed.
- **A world shares the process with the worlds before it.** A save load rebuilds
  the Lua VM but keeps xrRazom's C++ state, the host's session and a following
  peer's connection, as in real play. A test written for a fresh launch may meet
  that: `level_transition` counts the "joined" tip, which a following peer never
  gets. `-Isolated` still tells a leak from a real failure.
- **An abort skips the rest of its test.** What a later test depends on goes in
  `t.defer`; a key left set can give the next test that reuses its name a stale
  value (`xrr_test_phase`, `xrr_test_ids`).
- **Leaks between tests:** positions, world state, inventory, money, rank, the
  clock and story state, and the living world itself (a long launch lets A-Life
  bring wandering monsters in; one killed `host_ends`' stalker, which is now
  invulnerable). Mitigation: a fixed order, so a leak reproduces; `-Isolated` to
  bisect; and the tests that change what they cannot restore run last.
