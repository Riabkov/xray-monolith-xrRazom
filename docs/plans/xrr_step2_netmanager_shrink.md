# Step 2 design — shrink `XrrNetManager`

**Status:** Design. Re-derived against `architecture-cleanup` @ dcacad3ac (2026-08-31);
re-verified and corrected against @ f2aec5090 (2026-09-01), after the Step 4 merge moved
several line refs. **Widened** — the six moves below are now inputs to the decoupling
grounding in `xrr_step2_decoupling_grounding_task.md`, which asks the larger question
this step declines to ask (§2.7).
**Parent:** ADR-001 (`docs/plans/xrr_architecture_direction.md`), Action Items → Step 2
**Scope:** the whole step as one unit — one branch, five commits on it. The ADR's
2a/2b/2c lettering is abandoned: 2c ("do this regardless") is not a separate step,
it is the same question asked of four fields instead of thirteen, and nothing here
lands independently.

Every number below was reproduced against the worktree; the ADR's values are quoted
only to be checked. Extraction method: field declarations lifted from
`net/xrr_net_manager.h` by regex over the class body, then each identifier
grep-swept across `src/xrGame/**` and the result classified per site — set
extraction, not eyeballing.

## 1. Premises, re-derived mechanically (2026-08-31)

| # | Claim | ADR (08-23) | Now | Verdict |
| --- | --- | --- | --- | --- |
| 1 | `m_host_actor_wire_id` logic all in `player/xrr_peer_proxy.cpp` | asserted | field `xrr_net_manager.h:1043`; **both** method bodies `xrr_peer_proxy.cpp:48-74, 76-85`; zero other field readers | **verified** |
| 1b | `end_session()` calls `drop_host_actor_wire_id("session end")` — does that block the move? | flagged as a check | `xrr_net_manager.cpp:1681` calls the *method*, not the field. Method callers: `xrr_net_manager.cpp:1681`, `mirror/xrr_mirror_registry.cpp:463`, `xrr_peer_proxy.cpp:411` | **verified — not a blocker**; methods stay members, only the field moves |
| 2 | rank/rep + stats + condition cluster has a home in `sync/xrr_relation_sync.*` | asserted | `xrr_relation_sync.h:75-93` declares `xrr_handle_peer_progress` / `_stats` / `_condition`; `:96` declares `xrr_sync_actor_se_progress`, which the manager's own poll calls at `xrr_net_manager.cpp:1223`; the three `seed_*_baseline` methods have **exactly one caller each, all in relation_sync** (`:857`, `:893`, `:922`) | **verified** |
| 2b | the real field set | "and whatever else" | **13 fields**, `xrr_net_manager.h:1118,1119,1126,1127,1128,1132,1133,1134,1135,1138,1139,1140,1141` — full list in §2.3 | **enumerated** |
| 3 | health throttle has a home in `net/xrr_net_health.*` | asserted | module exists (`xrr_net_health.h:20-43`, 303 lines of impl) and owns evaluate/clear/set_show; `m_net_health_next_ms` has **3 sites**: `xrr_net_manager.cpp:1239, 1240, 1689` | **verified** |
| 4 | exactly four fields are public | asserted | **verified**: `m_applying_remote_info_portion` (`:252`), `m_applying_remote_achievement` (`:259`), `m_player_sync` (`:1081`), `m_item_condition_sent` (`:1087`). Public sections are `:38-923, :1038-1039, :1078-1108, :1152-1163, :1223-1230`; nothing else in them is data | **verified** |
| 4b | `m_player_sync` at `xrr_net_manager.h:1095`, 15 external raw-access sites | :1095 / 15 | field now at **`:1081`**; **14** external sites, in exactly 2 files — full table in §2.1 | **line ref refuted (drift); count refuted (14, not 15)** |
| 4c | whole-struct reassignment at `player/xrr_player_sync.cpp:874` | :874 | still `:874`, and it is the body of `xrr_player_sync_reset()` — the module's own reset, already called from `end_session` | **verified, and it re-aims the fix** (§2.1) |
| 5a | no "under 400 lines" header target | dropped | header is **1,244 lines** (ADR said 1,264 — drift, not a claim). Stays dropped | **stays dropped** |
| 5b | ~279 methods can't shrink: Lua binds raw member-function pointers | asserted | **refuted as stated.** `net/xrr_net_script.cpp` has 158 `.def(` bindings: **17** bind `&XrrNetManager::…`, **141** bind free `lua_*` adapters, 0 bind anything else. The member-pointer style covers 11% of the surface, not the surface | **refuted — see §2.6; the conclusion survives on other grounds** |
| 5c | method count | ~279 | ~288 by the same declaration regex over `:38-1233`. Approximate either way — the regex counts ctor/dtor and inline bodies | **drift, not load-bearing** |
| 5d | "~22 domain fields have no owning module" was refuted; invent no new modules | refuted | holds. **No move in this doc creates a file**; every target already exists | **stays refuted** |
| 6 | `XrrNet()` Lua facade untouched | asserted | 2 of the 17 member-pointer binds are in the move set (`SetLocalStatsBlob` `:1064`, `SetLocalConditionBlob` `:1065`). The **Lua-visible names and signatures do not change** — only what they bind to | **verified with a caveat**, §2.3 |
| — | field census | withdrawn (34 / 86 / 90) | **86** data members: 84 in `:924-1233` + the 2 public bools at `:252, :259` | reproducible now; still not load-bearing |

Two corrections that are worth writing down because a sibling doc depends on them:

- **`xrr_net_manager.h:480` already declares `lua_State* lua_state() const`.** The
  Step 1 doc (§D4) states this accessor must be added. It exists at dcacad3ac; Step 1's
  commit does not need it.
- **`m_last_sent_rank` / `m_last_sent_rep` are NOT reset in `end_session()`.** Only
  `m_peer_progress_inited` and `m_last_actor_ptr` are (`xrr_net_manager.cpp:1785-1786`).
  The move must preserve that asymmetry, not tidy it — see §2.3.

## 2. Design

Six moves. Each satisfies the same standard: **the destination file already contains
the logic, so relocating the state is a cut-paste with an enumerable set of call
sites.** No new files, no interfaces, no accessor pairs where a move is available —
an accessor that hands out a reference to the same member is a rename, not
encapsulation, and this step does not do renames.

The general shape is the one the codebase already uses ~70 times: **namespace-scope
`static` in the owning `.cpp`, reached through the free functions that module already
publishes.** Precedents in the exact form used below: `sync/xrr_world_items.cpp:52`
(`static xr_vector<...> s_suppress`) and `net/xrr_rpc_world.cpp:29`
(`static xr_string s_pending_news_sound`). An allocating container at namespace scope
runs its destructor against xrCore's allocator at process teardown, which is the one
non-obvious hazard in the shape — but xrRazom already carries ~30 such statics
(`xr_string`, `xr_map`, `xr_vector`, `unordered_map`), so no move below introduces it.

### 2.1 `m_player_sync` → `player/xrr_player_sync.cpp` *(re-aimed from the ADR)*

**ADR Open item 2 — verdict: neither.** Public here is not a perf decision and not
drift; it is deliberate *lifecycle parking*, documented twice and consistently:

> `xrr_net_manager.h:1079-1080` — "Owned here so reset is tied to session lifecycle (end_session)."
> `player/xrr_player_sync.h:36-38` — "Owned by `XrrNetManager::m_player_sync` so it's reset cleanly on end_session … mutated only from `xrr_player_sync.cpp`."

The perf hypothesis is refuted by the access shape, not by argument: 6 of the 14
external sites bind one reference (`auto& st = mgr->m_player_sync;`) and then work
through it, so even a non-inlined accessor would cost one call per function, not one
per field. The remaining 8 are single-field touches.

So the ADR's prescription — make it private with an accessor — treats a symptom. The
state and its reset both already live in the module: `xrr_player_sync_reset()`
(`player/xrr_player_sync.cpp:871-876`) is the whole-struct reassignment the ADR
flagged as the worst site, and `end_session` already calls it (Step 1's `SS_LATE`
row 1). Nothing about the ownership needs the manager.

**Move:** `XrrPlayerSyncState` becomes a namespace-scope static in
`player/xrr_player_sync.cpp`, published as `XrrPlayerSyncState& xrr_player_sync_state();`
declared in `player/xrr_player_sync.h` beside the functions that already operate on it.
`xrr_player_sync_reset()` keeps doing exactly what it does today.

**Full access-site enumeration (16 sites, 14 external — complete, not a sample):**

| # | Site | Use | After |
| --- | --- | --- | --- |
| 1 | `net/xrr_net_manager.cpp:966` | pass to `m_pending_restore.tick()` | `xrr_player_sync_state()` |
| 2 | `net/xrr_net_manager.cpp:1106` | read `.last_alive` | `xrr_player_sync_state().last_alive` |
| 3 | `net/xrr_rpc_player_sync.cpp:100` | read `.sent_initial_full_to_host` | same, via free fn |
| 4 | `net/xrr_rpc_player_sync.cpp:104` | write `.sent_initial_full_to_host` | " |
| 5 | `net/xrr_rpc_player_sync.cpp:1087` | ref bind | " |
| 6 | `player/xrr_player_sync.cpp:159` | write `.last_inhand_slot` | direct static |
| 7 | `player/xrr_player_sync.cpp:199` | read `.last_inhand_slot` | " |
| 8 | `player/xrr_player_sync.cpp:567` | ref bind | " |
| 9 | `player/xrr_player_sync.cpp:790` | read `.vtier` | " |
| 10 | `player/xrr_player_sync.cpp:874` | **whole-struct reassign** | " |
| 11 | `player/xrr_player_sync.cpp:881` | read `.afk_ms` | " |
| 12 | `player/xrr_player_sync.cpp:999` | ref bind | " |
| 13 | `player/xrr_player_sync.cpp:1012` | ref bind | " |
| 14 | `player/xrr_player_sync.cpp:1215` | ref bind | " |
| 15 | `player/xrr_player_sync.cpp:1224` | write `.inv_force_send` | " |
| 16 | `player/xrr_player_sync.cpp:1235` | ref bind | " |

Sites 1–2 are inside the class (not "external"); sites 6–16 are inside the destination
file and become direct static access — 11 of the 16 stop being cross-module entirely.
Only sites 3–5 remain a cross-file call, and `net/xrr_rpc_player_sync.cpp` is the
player-sync module's own inbound half.

`xrr_net_manager.h:14` includes `../player/xrr_player_sync.h` solely for this field —
its own comment says so. `m_pending_restore` does not keep it alive:
`player/xrr_pending_restore.h:5` forward-declares `struct XrrPlayerSyncState;`, so
`void tick(XrrPlayerSyncState&)` (`:22`) needs no definition. After the move the include
is dead, and exactly one file relies on it transitively — `player/xrr_peer_avatar.cpp`,
which gains a direct include. Drop it: the header stops depending on player-sync at all.

### 2.2 `m_host_actor_wire_id` → `player/xrr_peer_proxy.cpp`

Free move, exactly as the ADR described. Field `xrr_net_manager.h:1041-1043` → a
namespace-scope `static u16` in `player/xrr_peer_proxy.cpp`, directly above the two
method bodies that are its only readers (`:48-74` mint + cache, `:76-85` drop).

The methods stay `XrrNetManager::` members and stay declared at
`xrr_net_manager.h:547-548` — they call `is_host()` and are called from three sites
that already hold a manager pointer (`xrr_net_manager.cpp:1681`,
`mirror/xrr_mirror_registry.cpp:463`, `player/xrr_peer_proxy.cpp:411`). Turning them
into free functions would buy nothing and would churn three call sites; the point of
the move is that the header stops declaring state it has no logic for.

**Access sites (complete):** `xrr_peer_proxy.cpp:50, 51, 70, 72, 73, 78, 83, 84`. All
eight are in the destination file. There are no others.

### 2.3 Peer-report cluster → `sync/xrr_relation_sync.*`

The largest move: 13 fields and 6 methods. All 13 fields are touched **only** from
`net/xrr_net_manager.cpp` — declaration plus two regions of that one file. That makes
the enumeration complete by construction.

| Field | Decl | Logic sites (`xrr_net_manager.cpp`) | `end_session` reset |
| --- | --- | --- | --- |
| `m_last_sent_rank` | `:1118` | 1225, 1227, 1278 | **none** (see §1) |
| `m_last_sent_rep` | `:1119` | 1225, 1228, 1279 | **none** |
| `m_peer_progress_ctr` | `:1126` | 1210, 1211 | none |
| `m_peer_progress_inited` | `:1127` | 1206, 1209, 1281 | `:1785` |
| `m_last_actor_ptr` | `:1128` | 1203, 1205, 1280 | `:1786` |
| `m_local_stats_blob` | `:1132` | 1293, 1303, 1305, 1306 | `:1792` |
| `m_last_sent_stats_blob` | `:1133` | 1303, 1305, 1311 | `:1793` |
| `m_peer_stats_inited` | `:1134` | 1299, 1302, 1313 | `:1790` |
| `m_last_actor_ptr_stats` | `:1135` | 1296, 1298, 1312 | `:1791` |
| `m_local_condition_blob` | `:1138` | 1324, 1334, 1336, 1337 | `:1796` |
| `m_last_sent_condition_blob` | `:1139` | 1334, 1336, 1342 | `:1797` |
| `m_peer_condition_inited` | `:1140` | 1330, 1333, 1344 | `:1794` |
| `m_last_actor_ptr_condition` | `:1141` | 1327, 1329, 1343 | `:1795` |

Method bodies moving with them (all currently in `xrr_net_manager.cpp`):
`poll_peer_progress` `:1190-1230`, `seed_peer_progress_baseline` `:1276-1282`,
`set_local_stats_blob` `:1290-1307`, `seed_peer_stats_baseline` `:1309-1314`,
`set_local_condition_blob` `:1321-1338`, `seed_peer_condition_baseline` `:1340-1345`.

**Why they compile there unchanged:** `sync/xrr_relation_sync.cpp:1-33` already
includes `Actor.h`, `InventoryOwner.h`, `../net/xrr_net_manager.h`, `../net/xrr_net_rpc.h`
and `../core/xrr_buf.h`. **Zero new includes.** The bodies reach three manager privates,
all of which have exact public equivalents:

| Private use | Public equivalent |
| --- | --- |
| `m_is_host` | `is_host()` |
| `m_is_host \|\| !m_client.is_connected()` (the peer-only guard, 3×) | `!is_host() && is_session_active()` — `is_session_active()` is `m_is_host \|\| m_client.is_connected()` (`xrr_net_manager.h:45`), so the negation is exactly equivalent, not merely similar |
| `rpc_peer_*_report(...)` | already public, `xrr_net_manager.h:274, 281, 289` |

**Call sites after the move (complete):**

| Caller | Today | After |
| --- | --- | --- |
| `xrr_net_manager.cpp:990` (`update`) | `poll_peer_progress()` | `xrr_poll_peer_progress()` |
| `sync/xrr_relation_sync.cpp:857` | `mgr->seed_peer_progress_baseline(...)` | direct static call, same file |
| `sync/xrr_relation_sync.cpp:893` | `mgr->seed_peer_stats_baseline(...)` | " |
| `sync/xrr_relation_sync.cpp:922` | `mgr->seed_peer_condition_baseline(...)` | " |
| `net/xrr_net_script.cpp:1064` | `.def("SetLocalStatsBlob", &XrrNetManager::set_local_stats_blob)` | `.def("SetLocalStatsBlob", &lua_set_local_stats_blob)` |
| `net/xrr_net_script.cpp:1065` | `.def("SetLocalConditionBlob", &XrrNetManager::set_local_condition_blob)` | `.def("SetLocalConditionBlob", &lua_set_local_condition_blob)` |
| `xrr_net_manager.cpp:1785-1797` | 11 field-reset lines | one `xrr_peer_report_session_reset()` at the same position |

The two Lua binds convert from the 17-member-pointer minority to the 141-adapter
majority (`net/xrr_net_script.cpp`) — the idiomatic style in that file, not a new one.
**The Lua-visible names, arities and semantics are unchanged**, which is what ADR
claim 6 protects.

`xrr_peer_report_session_reset()` must reproduce `:1785-1797` **exactly**, including
the two fields that are deliberately *not* reset (`m_last_sent_rank`, `m_last_sent_rep`).
Whether that asymmetry is a latent bug is ADR Open item 3's question, and this step
does not answer it — a behavior-neutral migration cannot also be a fix.

### 2.4 `m_local_peer_vars` → `sync/xrr_relation_sync.*` *(not in the ADR)*

Found by the §3 sweep; it meets the same standard as §2.3 and targets the same file.

`sync/xrr_relation_sync.h:94-104` already owns the PEER_VAR domain — the caps
(`XRR_PEER_VAR_KEY_MAX` / `_VALUE_MAX` / `_COUNT_MAX`) and `xrr_handle_peer_var`.
The local mirror is a 14-line key→value store with **no manager dependencies at all**:
`local_peer_var_store` (`net/xrr_net_manager_send.cpp:540-547`) and `local_peer_var`
(`:549-555`) touch nothing but the map.

**Access sites (complete):** field — `xrr_net_manager_send.cpp:544, 546, 552, 553`
and `xrr_net_manager.cpp:1798` (end_session clear). Methods — `net/xrr_net_script.cpp:279`
and `:286` (both free `lua_*` adapters, so nothing changes for Lua) and
`sync/xrr_relation_sync.cpp:962` (which becomes a same-file call). The end_session
clear folds into `xrr_peer_report_session_reset()` from §2.3, at the same textual
position (`:1798` is the line after `:1797`).

### 2.5 `m_net_health_next_ms` → `net/xrr_net_health.*`

The smallest move of the six — one `u32`. *(Its original justification was that it
deletes a line Step 1 §D4 has to name as an exception. Step 1 is deferred — `8c67fdeba`,
"no live teardown bugs" — so that argument is void and the move stands on the one below.)*

`net/xrr_net_health.h:33` tells its caller to "Throttle the caller to ~1 Hz": the module
publishes a contract it makes someone else enforce, and the manager holds the field that
enforces it. Today `xrr_net_manager.cpp:1688-1689` runs `xrr::nethealth::clear();` and
then `m_net_health_next_ms = 0;` — the module's reset cannot reach its own throttle. Fold
the throttle in and `nethealth::clear()` resets it, so the contract is self-contained.

**Move:** namespace-scope `static u32 s_next_ms` in `net/xrr_net_health.cpp`; one new
declaration in `net/xrr_net_health.h`:

```cpp
// ~1 Hz gate for the caller's gather loop. Returns false until the window
// elapses; returns true and arms the next window otherwise. clear() resets it.
bool due(u32 now_ms);
```

`update_connection_health()` stays on the manager (its gather reads `m_players`,
`m_client`, `m_game_loaded`, `m_is_host` — four privates, and exporting four accessors
to move a 38-line function is exactly the cost this step refuses). Its first two lines
become `if (!xrr::nethealth::due(Device.dwTimeGlobal)) return;`, which is
line-for-line the same test-and-arm as `:1239-1240`.

**Access sites (complete):** `xrr_net_manager.cpp:1239, 1240, 1689`. There are no others.

**Droppable.** If review judges a one-`u32` move not worth a header line, drop it —
nothing else in this doc depends on it, and the only cost is that `xrr_net_health.h`
keeps telling its caller to enforce a throttle the module cannot reset.

### 2.6 The remaining public fields

`m_item_condition_sent` (`xrr_net_manager.h:1087`) is public for one reason: its only
user, `xrr_on_item_condition_set` (`net/xrr_net_manager_send.cpp:1883-1907`), is a
**free** bridge function, and a free function cannot reach a private member — even from
the same TU. Sites: `xrr_net_manager_send.cpp:1889` and the `end_session` clear at
`xrr_net_manager.cpp:1863`. Two sites, one file each.

**Move:** namespace-scope `static std::unordered_map<u16, float>` in
`net/xrr_net_manager_send.cpp`, plus `void xrr_item_condition_cap_clear();` declared at
the bottom of `net/xrr_net_manager.h` — the file already ends with exactly this idiom
(`xrr_infoportion_diag_event`, `:1244`), so no new pattern.

*Rejected alternative:* moving the whole function to `sync/xrr_world_items.cpp` (which
owns `xrr_broadcast_item_state` and would fold the clear into `xrr_world_items_clear()`).
It depends on `xrr_own_item_to_voice`, a TU-static at `net/xrr_net_manager_send.cpp:1592`
with 10 users in that file. Moving one user would mean duplicating or exporting the
helper — not mechanical, so not done.

`m_applying_remote_info_portion` (`:252`) and `m_applying_remote_achievement` (`:259`)
are reflexive-broadcast guards, set only by RAII scopes. They **stay on the manager**
— there is no single owning module (each is written by one module and read by a
different one) — and they **stay public**. Complete site list:

| Field | Sites |
| --- | --- |
| `m_applying_remote_info_portion` | write `net/xrr_rpc_join.cpp:40, 44` (`InfoPortionApplyScope`); read `net/xrr_net_manager_send.cpp:1076, 1090`, `net/xrr_net_script.cpp:114` |
| `m_applying_remote_achievement` | write `sync/xrr_achievement_sync.cpp:20, 24` (`AchievementApplyScope`); read `net/xrr_net_manager_send.cpp:1116`, `net/xrr_net_script.cpp:110` |

An earlier revision made them private behind a getter/setter pair each — four inline
one-liners, eight call-site edits. **Dropped at review**, on this doc's own reasoning:
§2.1 rules that "an accessor that hands out a reference to the same member is a rename,
not encapsulation, and this step does not do renames," and a getter/setter pair over a
bool is exactly that. Its only motive was reaching zero public data members in the
header, which is the kind of metric target §4 forbids. The coupling would be identical
afterwards, spelled with parentheses. The two bools keep their documented RAII scopes
and no failure history; leave them alone.

### 2.7 What §2.6/5b means for the method count

Claim 5b's *mechanism* is refuted (11% of bindings, not the surface), so record the
conclusion's real basis: **this step does not target the method count at all.** The
~288 methods are overwhelmingly `rpc_*` senders and session/level API — the manager's
actual job. Six of them relocate here as a side effect of their state relocating
(§2.3), which is a consequence, not a goal. Nobody should re-derive a header-size
target from the fact that 5b's reason was wrong.

## 3. Sweep for other movable clusters

Every one of the 86 fields was grep-swept and each non-manager file that touches it
recorded. Result: **the fields whose code lives outside `xrr_net_manager.{h,cpp}` are,
with two exceptions, touched only from other `XrrNetManager::` implementation TUs** —
`net/xrr_net_manager_send.cpp`, `net/xrr_net_level_change.cpp`, `net/xrr_net_send_level.cpp`,
`net/xrr_rpc_*.cpp`, `sync/xrr_alife_send.cpp`. Those are the manager's own body split
across files, not external access, and they are not move candidates.

The two exceptions are `m_host_actor_wire_id` → `player/xrr_peer_proxy.cpp` (§2.2) and
`m_player_sync` → `player/xrr_player_sync.*` (§2.1). Both are already in the plan.

Candidates examined and **rejected**, with the evidence that disqualified them:

| Field(s) | Apparent home | Why not |
| --- | --- | --- |
| `m_show_marks` (`:1047`) | `sync/xrr_pda_*` (MAP_SPOT_DELTA) | Different domain. Its logic is the `green_location` spot loop inside `set_draw_player_marks` (`xrr_net_manager.cpp:411-425`) and `register_player_dummy` (`:1368-1375`), both driven by `m_dummies`. No existing module owns peer map marks; a move needs a new file. |
| `m_last_tp_dest`, `m_last_tp_ms` (`:1049-1050`) | a teleport module | There is none. `grep -l teleport sync/ player/` returns only unrelated files; the dedup lives at `net/xrr_net_manager_send.cpp:2448-2452`, a manager TU. |
| `m_pending_actor_shots` (`:1068`) | `player/xrr_player_sync.*` | ACTOR_SHOTS is player-domain, but no module contains the logic: the accumulator is `xrr_net_manager.h:1107`, the drain is `XrrNetManager::flush_actor_shots` (`net/xrr_net_manager_send.cpp:48-56`), the producer is `ai/xrr_ai_broadcast.cpp:634`. Moving it relocates logic, not state. |
| `m_sched_peer_views` (`:1149`) | `mirror/xrr_mirror_registry.*` (its only reader, `:584`, `:701`) | The **producer** `refresh_sched_peer_views` (`xrr_net_manager.cpp:628-655`) reads `m_players` and `m_dummies`. Moving the field without the producer splits it; moving the producer needs two registry accessors. Not mechanical. |
| `m_news_broadcast` (`:1048`) | `sync/xrr_news_i18n.*` | Already fully encapsulated — private, one setter/getter pair (`:914-915`), one reader (`net/xrr_rpc_world.cpp:82`). Nothing to fix. |
| `m_lan_id`, `m_had_peers`, `m_is_lan`, all `m_pending_*`, `m_join_*`, the thread/atomic tail | — | Session, transport and orchestration state. This is the manager's own domain; moving it would be the "invent a module for orphan fields" the ADR already refuted (claim 5d). |
| `m_players`, `m_mirrors`, `m_peer_db`, `m_client`, `m_server`, `m_rpc`, `m_ai_broadcast`, `m_phys_broadcast`, `m_corpse_broadcast`, `m_online_bulk`, `m_dummies`, `m_npc_inv_queue` | — | Owned sub-objects, already encapsulated in their own types. Not fields to relocate. |

## 4. Non-goals

- **No new files.** Every destination exists today. If a move needs one, it is not a
  move — it is a design change, and it is out of scope.
- **No new interfaces, base classes, or virtual dispatch.** Free functions and
  namespace-scope statics, matching the surrounding code.
- **No header line-count or method-count target** (§1 claim 5a, §2.7).
- **No `XrrNet()` facade change.** Lua-visible names, arities and semantics are
  byte-identical; only two binding expressions change file-internally (§2.3).
- **No behavior fixes riding along.** Specifically: `m_last_sent_rank` / `m_last_sent_rep`
  keep their missing `end_session` reset, and the `m_show_marks` / `m_sched_peer_views`
  couplings stay as they are. Behavior-neutral means neutral in both directions.
- **No dispatch, protocol, or wire change.** Nothing here touches `XrrMsgType`, so no
  `XRR_PROTOCOL_VERSION` bump. A peer built before this step and a host built after
  interoperate; that is the cheap sanity check if anything looks off.
- **No renaming of moved functions beyond the `XrrNetManager::` prefix drop.**
  `poll_peer_progress` → `xrr_poll_peer_progress`, and so on — nothing more, so the
  diff reads as a move.

### Interaction with Step 1

**Step 1 is deferred** (`8c67fdeba` — grounded, then shelved for want of a live
teardown bug), so Step 2 goes first and this section is now a note for whoever revives
Step 1: its §4 migration map is a list of `end_session` line refs, and Step 2 moves
them. Re-run the extraction rather than trusting the map.

The original ordering argument, kept because it still describes the overlap: both steps
branch off `architecture-cleanup` and both edit `end_session()`. They do not conflict
semantically, only textually.

- §2.3's `xrr_peer_report_session_reset()` replaces `:1785-1797`, which sits in the
  member-reset region *between* the `m_is_host` flip and the `SS_MAIN` loop. It lands
  as a hand-written call at that exact position. Whether it later becomes a table row
  is a follow-up, argued separately — this step does not move it.
- §2.5 removes the `m_net_health_next_ms = 0;` line that Step 1 §D4 has to keep
  hand-written; when Step 1 revives, that exception is already gone.
- §2.1 changes nothing for Step 1: `xrr_player_sync_reset` is already `SS_LATE` row 1
  and keeps its signature.

## 5. Execution

Branch `step2-netmanager` off `architecture-cleanup`. Five commits, each one move so a
bisect lands on a single relocation.

| # | Commit | Contents | Review method |
| --- | --- | --- | --- |
| 1 | player-sync state moves to its module | §2.1 | The 16-row table in §2.1 is the checklist: every row accounted for as (a) direct static access in the destination file, (b) a `xrr_player_sync_state()` call, one-to-one. Then re-run the extraction — `grep -rn m_player_sync src/xrGame` must return only `player/xrr_player_sync.h:36` (a comment). |
| 2 | two fields move to the TUs that already hold their logic | §2.2 + §2.6's `m_item_condition_sent` | Both site lists are ≤8 entries and enumerated in full. Post-condition: `grep -rn m_host_actor_wire_id\|m_item_condition_sent src/xrGame` returns nothing. |
| 3 | peer-report state moves to relation_sync | §2.3 | Largest diff. Two mechanical proofs: (i) the 13-row field table — every listed line accounted for, no unlisted line touched; (ii) `xrr_peer_report_session_reset()` diffed line-for-line against `git show HEAD~:.../xrr_net_manager.cpp` `:1785-1797`, including the two absent resets. Plus: the three privates→publics substitution table in §2.3 read against the actual guards, and `git diff --stat` showing no new `#include` in `xrr_relation_sync.cpp`. |
| 4 | peer-var mirror moves to relation_sync | §2.4 | 5 field sites + 3 method callers, all listed. Confirm `net/xrr_net_script.cpp:279, 286` still bind free adapters (they already did — no Lua-facing change). |
| 5 | health throttle moves into its module | §2.5 | 3 sites, all listed. Post-condition: `grep -rn m_net_health_next_ms src/xrGame` returns nothing, and `update_connection_health`'s first two lines are one `xrr::nethealth::due(...)` test. Update the "Throttle the caller to ~1 Hz" line in `net/xrr_net_health.h` — the contract it describes has moved. |

Commit 4 is individually droppable if review rejects it (§2.4); 1–3 are the step.
§2.6's two bools are **not** a commit — dropped at review, reasoning in §2.6.

**Static review gate, all commits:** the diff must be a move. For each commit, the set
of deleted lines and the set of added lines should match under "prefix dropped /
`mgr->` dropped / `m_x` → `s_x`". Anything that is neither is a behavior change and
needs its own argument in the commit message.

**Build:** the user builds. Nothing here is testable without one — five of the six
moves change linkage.

### In-game gates (user-run, host + 1 peer)

Each gate names the state it exercises. A migration slip in this step is silent —
the wrong baseline ships or a reset stops firing — so the gates all need a **second**
world entry to show the reset half.

| Commit | Flow | What a failure looks like |
| --- | --- | --- |
| 1 | Peer moves, aims, swaps weapon *and* outfit *and* helmet, toggles torch, changes fire mode, uses a quickslot; then dies once; then a level transition; then save-load. | Host sees the peer's avatar stuck in a pose, wearing the spawn visual, or not registering the death (the `last_alive` edge at `xrr_net_manager.cpp:1106` drives PLAYER_DIED). |
| 2 | Peer joins — confirm the `host-actor wire id minted: N` log line; a level transition (mint must survive it); host quit to menu and re-host, then peer rejoins — confirm a *fresh* mint and a `dropped (session end)` line between. Separately: fire a weapon to depletion and do one workshop repair on each side. | A second `minted` line inside one world entry, or none at all on rejoin. For the condition cap: repairs not propagating, or per-shot spam on the wire. |
| 3 | Peer earns a rank increase (a kill) and a reputation change; PDA statistics counts move; satiety/thirst/sleep move. Then a level transition, then quit-to-menu and rejoin. All three must come back from PeerDb, and must **not** be overwritten by the recreated actor's defaults. | The classic failure this cluster's arming guards exist for: peer rejoins at rank 0 / full satiety, and the host's PeerDb is clobbered with it. Check before/after in the peer's PDA, not only the log. |
| 4 | Any Lua consumer of `SetPeerVar` / `GetPeerVar` — the sleep-party gate is the live one on GAMMA. Set a var, level-transition, rejoin: value restored from the host's push. | Var reads empty after rejoin, or the sleep gate stops recognising the party. |
| 5 | Live link required, so it cannot be checked solo: induce a stall (pause the peer process, or a lossy link) and confirm the health indicator appears, then quit to the main menu and confirm it clears. Re-host and stall again — the throttle must re-arm, not stay latched from the previous session. | Indicator lingering into the menu, or the second stall taking up to a second longer to appear than the first (throttle not reset by `nethealth::clear()`). |

Merge to `architecture-cleanup` only after the gates pass. Per repo rule: no commit
before the user has tested in-game.

## 6. Unsettled

- **The `m_last_sent_rank` / `m_last_sent_rep` reset asymmetry** (§1, §2.3) is
  reproduced faithfully, not judged. Whether it is a real leak across a rejoin
  depends on whether `seed_peer_progress_baseline` always runs before the first
  post-rejoin poll — which is ADR Open item 3's classification work, not this step's.
- **The 141 free `lua_*` adapters were not audited** for whether any *other* one
  reaches a manager private in a way that would block a future move. The sweep in §3
  was field-driven, and a field-driven sweep finds every access by construction — but
  it says nothing about which adapters would have to change if a *method* moved later.
- **`sync/xrr_relation_sync.cpp` has no session-reset entry point today** — it is not
  among Step 1's 30 `SS_MAIN` rows. §2.3 gives it one. Its other module statics (the
  disguise suspicion cache reached by `xrr_peer_disguise_suspicion`,
  `xrr_relation_sync.cpp:1219`) are *not* reset by it and were not investigated; that
  is a pre-existing question, and folding it into this step would break behavior
  neutrality.
