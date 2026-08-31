# Step 1 design — subsystem lifecycle contract

**Status:** Design, grounded against `architecture-cleanup` @ dcacad3ac (2026-08-31)
**Parent:** ADR-001 (`docs/plans/xrr_architecture_direction.md`), Action Items → Step 1
**Scope:** full design for **1a (session scope)**; grounded constraints for 1b; updated
census for 1c. Implementation lands on its own branch off `architecture-cleanup`,
adversarially reviewed before merge.

## 1. Re-grounding delta vs the ADR (2026-08-23 → dcacad3ac)

All ADR line refs have shifted; the structure survived. Current anchors:

| Site | ADR ref | Now |
| --- | --- | --- |
| `update()` | — | `xrr_net_manager.cpp:739-1184` |
| `end_session()` | :1728-1894 region | `xrr_net_manager.cpp:1659-1883` |
| contiguous session block | :1862-1891 | `:1819-1850` (30 calls, still contiguous) |
| `m_is_host` flip | :1816 | `:1771` |
| `clear_level_sync_state()` | — | `xrr_net_level_change.cpp:57-73` (14 calls: 12 module + 2 member) |
| `reset_level_state()` | — | `xrr_net_level_change.cpp:274-314` |
| `on_level_objects_removed()` | :300 | `xrr_net_level_change.cpp:328-350` |
| intent-clear drift exemplar | `xrr_world_items.cpp:647` | `:560` — **still present, byte-for-byte the same drift**: `xrr_intent_clear_all_inflight()` cascades only from `xrr_world_items_reset_maps` (level), never `xrr_world_items_clear` (session) |

New since the ADR grounding (must be accounted for in the migration):
- `xrr_time_authority_reset()` (`end_session` `:1720`) — time-authority chokepoint round.
- `xrr_wounded_session_reset()` / `xrr_wounded_render_destroy()` (`:1849-1850`) — already
  counted in the 30-call block.
- `m_item_condition_sent.clear()` (`:1863`), `m_transition_notice_sent` reset
  (`reset_level_state` `:313`) — member ops.
- `xrr_cleanup_monster_ability_effects()` in phase 2 (`:346`).

Structural facts confirmed:
- `end_session()` has **exactly two callers**, both in `update()` via deferred flags
  (`:789`, `:800`) — a clean chokepoint; nothing else calls it.
- `reset_level_state()` has five callers, all through the wrapper — migrating its
  *internals* touches no caller.
- Session teardown **relies on level phase 2 running afterwards**: `end_session`
  deliberately leaves mirrors/dummies for `net_Stop` → `on_level_objects_removed`
  (comment at `:1751-1762`). This dependency becomes part of the written contract.

## 2. Design decisions

### D1 — One central table, not distributed registrars *(deviation from ADR, deliberate)*

The ADR assumed self-registration: "a 3–6 line registrar in each of ~40 module
files", a function-local-static registry sorted on first use, and an `order` int.
Its own *Consequences* section then lists exactly the costs of that model: wrong
`order` compiles fine, static-init order across TUs, ~40 files gain blocks.

A single table in one new file (`net/xrr_subsystems.cpp`) deletes all three costs:

- **Order is array position** — no `order` int to get wrong, verbatim order is
  *visible* in the diff.
- **No static-init hazard** — the array is constant-initialized function pointers.
- **No registrar blocks** — modules change not at all in 1a.

What is lost: a module's declaration doesn't live in the module's own file. That
was never the load-bearing property — the bug class is *four lists that drift
apart*, and one table that shows every scope a reset unit participates in fixes
that whether it lives centrally or not. The table cpp includes exactly the headers
`xrr_net_manager.cpp` already includes; zero new exposure.

### D2 — Rows are *reset units*, not modules; grouping deferred

Grounding kills the "one row per module" ideal for 1a: several modules own
multiple calls at non-adjacent positions in the same segment
(`idspace`: block positions 10, 13, 14; `npc_lock`: positions 2, 6), and the 1a
rule is order preserved byte-for-byte. So in 1a the table is the existing lists
made declarative and adjacent in ONE artifact — not yet one-row-per-module.
Convergence (regrouping rows by module, merging split calls) is a follow-up that
requires per-pair order-independence arguments and its own review; same situation
as the 1b order permutation (§5).

Consequence: the descriptor is the ADR's `(segment, hook)` shape, not
three-nullable-hooks-per-row. With multiple rows per module anyway, the segment
field is strictly simpler.

### D3 — Session segments, grounded

The ADR's three-segment model holds, with anchors placed where the calls actually
are today:

| Segment | Anchor position | Semantic |
| --- | --- | --- |
| `SS_EARLY` | `:1671-1688` cluster — after `drain_lost_connection()`, **before** the `SESSION_RESET` broadcast and socket close | link still up, session state still readable: flush/report hooks |
| `SS_MAIN` | replaces the `:1819-1850` block | reset module state |
| `SS_LATE` | after `m_players.reset()` (`:1853`), at `:1882` | resets that must follow player-registry teardown |

Correction to the ADR: it anchored `SS_EARLY` "before the `m_is_host` flip". The
real constraint is stronger — the flush cluster must precede the **socket close**
(`:1722-1742`), which itself precedes the flip. The anchor above encodes that.

### D4 — Hook signature `void(*)()`; adapters for the rest

Most hooks are already `void()` free functions or namespace functions
(`&XrrPdaSync::on_session_end`, `&XrrSquadSync::clear` — both namespaces, plain
function pointers). Three kinds of misfits, each handled by a ~3-line static
adapter in `xrr_subsystems.cpp`, named `<unit>_session_<segment>`:

1. **Arg-taking flush hooks** — `xrr_peer_pstor_flush(mgr, L, "session end")`,
   `xrr_peer_mdata_send(mgr, L, "session end", true)`: adapter fetches
   `XrrNetManager::get()` and its `lua_State*` via the existing public
   `lua_state()` accessor (`xrr_net_manager.h:480`). *(Corrected 2026-08-31 by
   the Step 2 grounding — an earlier revision claimed this accessor had to be
   added; it already exists.)*
2. **Constant-arg calls** — `dump_mint_stats("session end")`,
   `peer_clear_lease_pool("session end")`, `xrr_dump_possession_telemetry("session end")`:
   adapter bakes the constant.
3. **Member ops interleaved inside a hook cluster** — `drop_host_actor_wire_id("session end")`
   (`:1681`, sits *between* flush hooks) and
   `disarm_peerdb_keep_live_on_next_load()` (`:1848`, sits inside the main block):
   adapter calls the member via the singleton. Both are Step-2 move candidates;
   the adapters localize them until then.

`m_net_health_next_ms = 0` (`:1689`) stays a hand-written member line immediately
after the `SS_EARLY` loop invocation — `nethealth::clear()` is the cluster's last
hook, so relative order is exactly preserved without wrapping a manager field.

### D5 — Named exceptions (module calls that stay hand-written in 1a)

Four module-level calls sit stranded between orchestration anchors and cannot
join a segment loop without changing their position:

| Call | Site | Why it can't move |
| --- | --- | --- |
| `XrrMcmSync::reset()` (peer-only) | `:1715-1716` | after the `OnSessionEnd` Lua callback, before sockets; conditional on unflipped `m_is_host` |
| `xrr_time_authority_reset()` | `:1720` | same window *(new since ADR)* |
| `xrr_clear_monster_ability_state()` | `:1763` | before the member-reset region and the `m_is_host` flip |
| `xrr_restore_always_active()` | `:1764` | same |

Each is *probably* order-insensitive enough to fold into a segment later — but
that is a behavior argument, and 1a makes none. Folding any of them is a separate,
individually-argued commit after 1a is in-game verified.

Everything else that stays hand-written is **orchestration or manager-member
state**, not an exception: diagnostics salvage, `SESSION_RESET` broadcast, rich
presence, the Lua callback, socket/poll-group teardown, all `m_*` field resets
(incl. `shroud_release` before `m_pending_world_sync = false`), `m_players.reset()`,
dummy maps, the mutex/atomic tail, `m_online_bulk.reset()`, `m_rpc.flush()`.
The registry loop never touches a manager field.

## 3. The contract artifacts

`core/xrr_subsystem.h` — pure, no includes:

```cpp
#pragma once
// Subsystem lifecycle contract (ADR-001 Step 1). A row = one reset unit; the
// table in net/xrr_subsystems.cpp is the single source of teardown order.
// Session teardown relies on level phase 2 (on_level_objects_removed) running
// afterwards via net_Stop — mirrors/dummies are deliberately not session-scoped.

enum XrrSessionSegment : unsigned char
{
    SS_EARLY,   // end_session, link still up: flush/report while state is readable
    SS_MAIN,    // end_session, main reset block
    SS_LATE,    // end_session, after m_players.reset()
};

struct XrrSubsystem
{
    const char*       name;
    XrrSessionSegment session_segment;
    void (*on_session_end)();
    // 1b adds: void (*on_level_end)();              // phase 1 — reset_level_state
    //          void (*on_level_objects_removed)();  // phase 2 — after net_Stop
};

// Runs every row of the given segment, in table order.
void xrr_run_session_segment(XrrSessionSegment seg);
```

`net/xrr_subsystems.cpp` — adapters + the table + the runner. `end_session()`
shrinks to: orchestration skeleton + three `xrr_run_session_segment(...)` calls.

## 4. 1a migration map (verbatim, from dcacad3ac)

### SS_EARLY — 6 rows (replaces `:1671-1688`)

| # | Row | Today | Hook |
| --- | --- | --- | --- |
| 1 | peer_pstor_flush | `:1671` | adapter → `xrr_peer_pstor_flush(m, L, "session end")` |
| 2 | peer_mdata_flush | `:1675` | adapter → `xrr_peer_mdata_send(m, L, "session end", true)` |
| 3 | idspace_mint_stats | `:1679` | adapter → `xrr::idspace::dump_mint_stats("session end")` |
| 4 | host_actor_wire_id | `:1681` | adapter → member `drop_host_actor_wire_id("session end")` |
| 5 | possession_telemetry | `:1684` | adapter → `xrr_dump_possession_telemetry("session end")` |
| 6 | nethealth | `:1688` | `&xrr::nethealth::clear` |

Followed by hand-written `m_net_health_next_ms = 0;` (D4).

### SS_MAIN — 30 rows (replaces `:1819-1850`, order verbatim)

1 `xrr_clear_synced_containers` · 2 `xrr_clear_pending_npc_lock` ·
3 `xrr_world_items_clear` · 4 `xrr_world_objects_clear` ·
5 `xrr_artifact_sync_clear` · 6 `xrr_npc_lock_clear` · 7 `xrr_trade_sync_clear` ·
8 `xrr_destroyed_clear` · 9 `xrr_released_statics_clear` ·
10 `xrr::idspace::host_free_all_leases` · 11 `xrr_drop_all_gear_reservations` ·
12 `xrr_possession_clear_pending` ·
13 adapter → `xrr::idspace::peer_clear_lease_pool("session end")` ·
14 `xrr::idspace::peer_drop_stashed_lease` · 15 `xrr_peer_drop_static_live_set` ·
16 `xrr::worldseed::peer_drop_stashed_seed` · 17 `xrr_world_seed_clear` ·
18 `xrr_physics_sync_reset` · 19 `xrr_corpse_sync_reset` · 20 `xrr_heli_sync_reset` ·
21 `&XrrPdaSync::on_session_end` · 22 `&XrrSquadSync::clear` ·
23 `xrr_nameplates_reset` · 24 `xrr_tags_clear` · 25 `xrr_chat_clear` ·
26 `xrr_peer_pstor_reset` · 27 `xrr_world_mdata_reset` ·
28 adapter → member `disarm_peerdb_keep_live_on_next_load()` ·
29 `xrr_wounded_session_reset` · 30 `xrr_wounded_render_destroy`

### SS_LATE — 1 row (replaces `:1882`)

1 `xrr_player_sync_reset` — currently the function's last statement, after
`m_players.reset()` and `m_rpc.flush()`. A one-row segment is fine: the segment
is the declared slot for future "must follow player-registry teardown" resets.

### Known drift, deliberately NOT fixed in 1a

`xrr_intent_clear_all_inflight()` remains level-path-only (via
`xrr_world_items_reset_maps`). The migration is behavior-neutral; classifying the
orphan/asymmetric resets is ADR Open item 3 and happens after 1b, when both
scopes are rows in one table and the asymmetry is visible per row.

## 5. 1b grounding (design constraints, not yet a migration map)

- Descriptor grows `on_level_end` (phase 1) + `on_level_objects_removed` (phase 2);
  both required-nullable — phase 2 exists because emptying mirror maps in phase 1
  CTDs (`xrr_net_level_change.cpp:280-292`).
- `reset_level_state()` keeps its skeleton: `m_mirrors.begin_level_teardown()`
  first, then the phase-1 loop, then member resets (`clear_pending_restore`,
  `m_pending_world_sync`/`m_join_bulk_received`/`m_join_complete`,
  `m_deferred_client_ready.clear()`, `m_transition_notice_sent`).
  `m_npc_inv_queue.clear()` and `m_online_bulk.reset()` are member ops and stay
  hand-written (in the session scope they live in the LATE tail region anyway).
- `on_level_objects_removed()` keeps `m_mirrors.clear()` + `clear_player_dummy_maps()`
  hand-written; phase-2 rows: `xrr_world_items_drop_stale_peer_destroys`,
  `&XrrZoneStateSync::reset`, `xrr_cleanup_monster_ability_effects`.
- **The gating problem: session order ≠ level order.** The 12 shared module hooks
  run as
  - level: containers, pending_npc_lock, **trade, npc_lock, destroyed, artifact,
    world_items, world_objects**, physics, corpse, heli, tags
  - session: containers, pending_npc_lock, **world_items, world_objects, artifact,
    npc_lock, trade, destroyed**, physics, corpse, heli, tags

  — the bolded six are a permutation of each other. One table order cannot serve
  both scopes verbatim. 1b must pick one of:
  1. **Argue order-independence of the six** (all are self-contained container
     clears except `xrr_world_items_reset_maps`'s intent cascade) and run the
     level loop in table order — the argument goes in the 1b review, pair by pair.
  2. Add a per-scope order key — reintroduces exactly the `order`-int hazard D1
     deleted; last resort.

  Leaning (1); decide at 1b time with the pairs in front of the reviewer.

## 6. 1c census update (defer stands)

The ADR counted nine guard expressions in `update()`; the current tree has **~11**
distinct ones (grown by the mdata-fire gate `:1084` and the parts-resync gate
`:1153` with its inner peer-only branch; the five-condition kill seam `:1105`,
crow if/else `:1023`, ternary player-sync gate `:1125` all still present). Every
addition since the ADR landed as *another distinct guard*, which reinforces the
ADR's own doubt: a guard enum that needs a new value per feature is a census, not
a contract. Recommendation stays: **do 1c last or not at all**; re-evaluate after
1b ships.

## 7. Execution plan

1. Branch `step1a-session-scope` off `architecture-cleanup`.
2. Commit 1: `core/xrr_subsystem.h` + `net/xrr_subsystems.cpp` (+ vcxproj entries)
   + `end_session()` rewritten to skeleton + three loop calls + the `lua_state()`
   accessor. Nothing else.
3. Adversarial review against this doc: every deleted line of `end_session`
   accounted for as (a) a row, (b) an adapter, (c) skeleton, or (d) a D5
   exception — one-to-one, order identical; no other file drifted.
4. User builds; in-game gates (host + 1 peer): peer leave, host quit,
   level transition, save-load, quit-to-menu, re-host. These paths are the only
   place a transcription slip shows.
5. Merge to `architecture-cleanup` only after the gates pass.
6. Then 1b on its own branch, starting from §5's order decision.
