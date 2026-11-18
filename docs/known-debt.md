# Known structural debt

Structural debt in xrRazom's C++ that is known and deliberately not fixed yet. The list is about
structure, what makes the code harder to read, review or extend; defects, including ones this debt
causes, are tracked elsewhere ([plans/code_issues_to_revalidate.md](plans/code_issues_to_revalidate.md)
and the designs linked below). Each entry says where the debt lives and the intended direction; where
no design exists yet, it says so. Smaller
filing and lifecycle residue is in [guides/code_architecture.md](guides/code_architecture.md#known-gaps).

Paths are under `src/xrGame/xrRazom/`. Code is cited by file and function; counts are from a grep of
the tree and drift as the code changes.

## Contents

- [Deferred queues with their own clocks](#deferred-queues-with-their-own-clocks)
- [Join and boot state as boolean latches](#join-and-boot-state-as-boolean-latches)
- [Two squad systems](#two-squad-systems)
- [Two creation-pending ledgers](#two-creation-pending-ledgers)
- [Oversized functions and files](#oversized-functions-and-files)
- [Null checks on the manager, and hand-kept module lists](#null-checks-on-the-manager-and-hand-kept-module-lists)
- [Use gestures keyed by section name](#use-gestures-keyed-by-section-name)
- [Mixed conventions](#mixed-conventions)

## Deferred queues with their own clocks

`sync/` holds about twenty queues that hold an entry until something exists, plus several id-to-time
maps. One shared shape exists, `XrrDeferred` with `xrr_drain_deferred` (`sync/xrr_item_facts.h`): a
frame deadline, a retry each tick, and a loud drop at the deadline. Six queues use it: the item-facts
queues in `sync/xrr_item_facts_host.cpp` and `sync/xrr_item_facts_peer.cpp`, and `pending_explosions`
in `sync/xrr_destroyable_sync.cpp`. Every other queue rolls its own expiry, in one of these ways:
- a wall-clock deadline on `Device.dwTimeGlobal`: `pending_refresh`, `pending_props` and
  `deferred_trader_ready` in `sync/xrr_container_sync.cpp`;
- a millisecond and a frame bound together: `deferred_box_sends` (`sync/xrr_container_sync.cpp`),
  the creation-row `s_parked` (`sync/xrr_creation_rows.cpp`) and the role-spot `pending`
  (`sync/xrr_pda_role.cpp`);
- a frame stamp or frame deadline outside `XrrDeferred`: `window_creates`
  (`sync/xrr_container_intent.cpp`), `s_pending_avatar_drops` and `s_pending_settles`
  (`sync/xrr_possession.cpp`), `pending_fixups` (`sync/xrr_world_objects.cpp`) and
  `s_pending_mutations` (`sync/xrr_world_seed.cpp`);
- a millisecond-stamped map: the squad-row `s_parked` (`sync/xrr_squad_rows.cpp`), and the TTL maps
  `suppressed_items` (`sync/xrr_container_intent.cpp`), `synced_containers`
  (`sync/xrr_container_sync.cpp`), `intent_inflight` and `s_gear_inflight` (`sync/xrr_possession.cpp`);
- no deadline, cleared by an event: `s_pending` in `sync/xrr_zone_state_sync.cpp`, `pending` in
  `sync/xrr_heli_sync.cpp`, `s_parked_adds` (`sync/xrr_pda_stash.cpp`), `s_pending_materialize`
  (`sync/xrr_possession.cpp`), `s_pending_blobs` (`sync/xrr_world_seed.cpp`).

Each scheme drops, retries and logs differently, so two queues waiting for the same thing can behave
differently under a slow join.

**Direction:** one primitive for "wait until it exists". The full inventory, what each queue waits for
and where each one goes under the target model is in
[designs/architecture/xrr_network_architecture.md](designs/architecture/xrr_network_architecture.md)
§4.3; the wall-clock deadlines that still drop one-shot state are
[designs/ids/xrr_deferred_queue_deadlines.md](designs/ids/xrr_deferred_queue_deadlines.md).

## Join and boot state beside the entry phase

A peer's progress into a world is one phase (`XrrEntryPhase`, `net/xrr_world_entry.h`) with one
writer and a table of legal edges
([designs/architecture/xrr_session_structure.md](designs/architecture/xrr_session_structure.md) §4.4)
†. What is left as `bool` latches beside it is what the phase cannot hold: `m_await_bundle`,
`m_await_group`, `m_coop_boot_latch`, `m_pending_auto_rejoin`, `m_shroud_on` and the manager's
`m_game_loaded`, `m_live_sent` and `m_host_directed_level_change`, each written by hand on the paths
of `handle_load_level` (`net/xrr_rpc_join.cpp`). `m_game_loaded` has three writers with three
meanings, and the boot latch outlives the session it reports on.

On top of the phase and the latches, the inbound path has its own layers of hold and defer:
- the pre-gates at the top of `dispatch_typed` (`net/xrr_net_rpc.cpp`);
- the sequence watermark, `is_dropped_by_watermark` (`net/xrr_net_rpc.cpp`);
- the boot cut and its requeue, `XrrRpcDispatcher::take_boot_cut` and
  `XrrRpcDispatcher::requeue_superseded_boot` (`net/xrr_net_rpc.cpp`);
- the deferred-message replays, `XrrNetManager::replay_deferred_load_level` and
  `XrrNetManager::replay_deferred_client_ready` (`net/xrr_net_manager.cpp`).

**Direction:** one explicit state for the peer's world entry (idle, rejoin queued, booting, holding,
live), with the holds keyed on it instead of on latch combinations.
[guides/code_architecture.md](guides/code_architecture.md#known-gaps) lists the same gap under
"Lifecycle untidiness" and makes it conditional: the change is to be made only if it proves to help. No
design yet.

## Two squad systems

Squads reach a peer through two mechanisms: `XrrSquadSync` (`sync/xrr_squad_sync.*`), which keeps a
map spot on the commander's mirror or on an inert beacon object, and the squad rows `xrr::squadrows`
(`sync/xrr_squad_rows.*`), built as scope A of the squad-row design.

**Direction:** scope B of [designs/world/xrr_squad_rows.md](designs/world/xrr_squad_rows.md) puts every
squad in the cut; the squad record replaces the beacon, and the squad registry shrinks to a position
feed.

## Two creation-pending ledgers

The host keeps two lists of newly created objects waiting to be announced, both with a struct named
`PendingCreation`:
- `sync/xrr_creation_rows.cpp`: every registered, saved item outside a player (creatures are skipped),
  queued from `xrr_on_alife_object_added` and sent as creation rows;
- `sync/xrr_item_facts_host.cpp`: the items creation rows leave out (player inventories, items the
  registry never holds, registered unsaved items), queued from `xrr_on_item_created_in_parent` and
  sent as `ITEM_SPAWN` facts.

The split is by holder class, and each side repeats the classification to know what the other one
takes.

**Direction:** open. One ledger that classifies once and hands each entry to its channel would remove
the repeat, but no design proposes it, and
[designs/architecture/xrr_network_architecture.md](designs/architecture/xrr_network_architecture.md)
§4.3 keeps `pending_creations` unchanged.

## Oversized functions and files

- `XrrRpcDispatcher::dispatch_pending` (`net/xrr_net_rpc.cpp`), about 250 lines.
- `xrr_move_item` (`sync/xrr_possession.cpp`), about 315 lines.
- `mirror/xrr_mirror_registry.cpp`, about 930 lines. Beside `MirrorRegistry` it holds the session
  predicates (`xrr_is_host`, `xrr_session_active`, `xrr_peer_world`), the save and load seams
  (`xrr_on_alife_save`, `xrr_on_alife_load`, `xrr_on_host_save_load`), the frame ticks (`xrr_tick`,
  `xrr_menu_tick`), player targeting (`xrr_find_nearest_proxy`, `xrr_any_player_sees`,
  `xrr_nearest_peer_dist_sq`) and the crow set (`xrr_crow_set_rebuild`).
- `handle_load_level` and `handle_client_ready` (`net/xrr_rpc_join.cpp`), listed in
  [guides/code_architecture.md](guides/code_architecture.md#known-gaps).

**Direction:** split by job, under the filing rules in
[guides/code_architecture.md](guides/code_architecture.md): the registry file keeps the mirror
registry, the session predicates and save seams move to session modules, targeting to its own unit.
No design yet.

## Null checks on the manager, and hand-kept module lists

About 340 call sites take the manager through `XrrNetManager::get()`, which returns `s_instance` as is.
It stays null until the first `XrrNetManager::instance()`, which comes from Lua's `XrrNet()`, a Steam
join or the player manager (`net/xrr_net_script.cpp`, `net/xrr_steam.cpp`,
`player/xrr_player_manager.cpp`), and again after `xrr_net_global_shutdown`. So
callers test it: 76 bare `if (!mgr)` and about 360 `!mgr` tests in all, including code that runs only
from the dispatcher or a manager tick, where the manager always exists. Not every check is dead: helpers
such as `host_session()` (`sync/xrr_creation_rows.cpp`, `sync/xrr_item_facts_host.cpp`) return null on
purpose when no host session is running.

`XrrNetManager::run_host_frame_polls` and `run_peer_frame_polls` (`net/xrr_net_manager.cpp`) are
hand-kept lists of about twenty module ticks each. A new module adds its tick line by hand, and
nothing flags one that is missing. The reset lists are smaller: pure state declares its lifetime and
needs no line, so `XrrNetManager::reset_session_modules` and `clear_level_sync_state` list only the
steps with a side effect or an order constraint; a missing step is still caught only by review.

**Direction:** no design yet. Creating the manager at boot and keeping it to shutdown would make
`get()` non-null and let the dispatcher-only checks go. The stated rule for the tick lists is in
[guides/code_architecture.md](guides/code_architecture.md) ("`update()` and `end_session()` are a
cross-cut"); the rule for resets is its [state lifetimes](guides/code_architecture.md#state-lifetimes)
section.

## Use gestures keyed by section name

`send_use_gesture` (`player/xrr_player_sync.cpp`) picks the third-person clip for a consumable from
the section's `kind` (`i_medical`, `i_food`, `i_drink`, `i_mutant_cooked`), then refines it by
hard-coded section substrings and names (`drug_`, `cigar`, `bandage`, `medkit`, `antirad_kalium`,
`yadylin`, …). A mod's item whose name matches none of them falls to the catch-all for its kind (any
medical item plays the drug clip), and any other kind plays nothing; fixing either means editing C++.
That runs against the [mod-support goal](../CONTRIBUTING.md#mod-compatibility).

**Direction:** take the clip from config (a key on the item section or a table keyed by kind) so a mod
can add one without code. No design yet.

## Mixed conventions

- **Namespaces:** `xrr::<module>::` (`xrr::squadrows`, `xrr::worldseed`, `xrr::nethealth`),
  `Xrr<Module>::` (`XrrSquadSync`, `XrrZoneStateSync`; eleven of them) and free `xrr_*` functions sit
  side by side.
- **Log throttles:** `xrr_log_budget` (a line cap, `sync/xrr_item_facts.h`), `ReleaseLogBudget` with
  `release_log_tick` (a per-second count, `sync/xrr_alife_send.cpp`), last-log-time gates
  (`s_last_error_log_ms` in `sync/xrr_squad_sync.cpp`, `last_stutter_log_ms` in
  `net/xrr_perf_probe.cpp`), next-log-time gates (`next_block_log_ms` in
  `net/xrr_time_authority.cpp`) and value-change gates (`s_logged_steps` in
  `player/xrr_peer_avatar.cpp`).
- **Calls into Lua:** the by-name helpers in `core/xrr_lua_call.h` (`xrr_lua_call_safe`,
  `xrr_lua_pcall`, `xrr_lua_collect_table`, `xrr_lua_call_bool`), raw `lua_pcall` (in
  `net/xrr_net_script.cpp`, `sync/xrr_item_se_data.cpp`, `sync/xrr_mutant_loot_sync.cpp`) and
  `luabind::functor<>` (in eight files, among them `net/xrr_rpc_world.cpp` and `sync/xrr_wounded.cpp`).

**Direction:** no convention has been chosen for any of the three. No design yet.
