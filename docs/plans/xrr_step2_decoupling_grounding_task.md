# Grounding task — `XrrNetManager` decoupling (widened Step 2)

**Status:** Task specification, ready to run
**Parent:** ADR-001 (`docs/plans/xrr_architecture_direction.md`), Action Items → Step 2
**Widens:** `docs/plans/xrr_step2_netmanager_shrink.md` — the narrow six-field version,
whose moves become inputs here rather than the whole step
**Output:** `docs/plans/xrr_step2_netmanager_decoupling.md`

Why this exists: the narrow Step 2 moves 18 fields and takes the header from 1,244 to
~1,215 lines. It leaves ~197 method definitions across 8 TUs and does not make the class
stop being a god class — its own §2.7 declines to target that. This task is the grounding
pass for the wider question, run before any code is written.

---

## Role split

**Orchestrator and decision maker: Fable.** Sequences the waves, arbitrates
contradictions between reports, makes the architectural call, writes the design doc.
Does not gather facts directly.

**Analysis agents: opus.** Clustering, seam design, cost judgment, adversarial review.

**Extraction agents: sonnet.** Greps, enumerations, per-method state-touch sets.

> This overrides the `CLAUDE.md` "never Fable" subagent rule, at the user's explicit
> direction for this task only. The standing rule is unchanged.

Expected fan-out: **~13–14 agents** across three waves.

---

## Goal

Answer, with evidence: **what responsibilities does `XrrNetManager` actually hold, and
which of them can leave?** Not "how do we make the header shorter."

---

## Output contract

`docs/plans/xrr_step2_netmanager_decoupling.md`, in the style of
`docs/plans/xrr_step2_netmanager_shrink.md` — that doc is the quality bar and the
template. Its virtues, which yours must match:

- A **premises table** where every claim carries a verdict: verified / refuted / drift.
- Per-move sections with **complete** call-site enumerations, never samples. The narrow
  doc's enumerations survived independent re-derivation; yours must too.
- An **execution table** with a review method per commit.
- **In-game gates** naming the state each exercises (host + 1 peer, and a second world
  entry to show the reset half — a migration slip in this area is silent).
- An **Unsettled** section stating honestly what the grounding did not resolve.

A claim with no enumeration behind it does not go in the doc.

---

## Read first — do not re-derive what these establish

- `docs/plans/xrr_architecture_direction.md` — ADR-001, the governing decision. It has
  already rejected specific options; see Constraints.
- `docs/plans/xrr_step2_netmanager_shrink.md` — the narrow version being widened.
- `CLAUDE.md` — project rules. *Align with vanilla, don't reinvent it.* *Simplicity
  first.* Both bind this design.
- The fact base and corrections below.

---

## Fact base (verified 2026-09-01 against `architecture-cleanup` @ `f2aec5090`)

Established by three independent extraction agents. Inputs, not open questions.

| Fact | Value |
| --- | --- |
| `XrrNetManager` header | 1,244 lines (exact); **~85 data members and ~288 declarations — approximate**. Three counting regexes give 81/84/86 for members; the count is regex-sensitive and ADR-001 already withdrew it as a metric. Wave 1 task C must produce the authoritative list by enumeration, not by counting. |
| Method **definitions** | 197 across 8 TUs — `net/xrr_net_manager_send.cpp` 112, `net/xrr_net_manager.cpp` 52, `net/xrr_net_level_change.cpp` 11, `sync/xrr_alife_send.cpp` 9, `player/xrr_peer_proxy.cpp` 6, `net/xrr_net_send_level.cpp` 4, `sync/xrr_grenade_send.cpp` 2, `net/xrr_net_script.cpp` 1 |
| Method name histogram | 88 `rpc_*`, 29 `send_*`, 20 `set_*`, 7 `is_*`, 7 `clear_*` |
| Member density in `send.cpp` | 112 method defs, **~55 total `m_*` references** — `m_is_host` (19), `m_players` (11), `m_rpc` (10), `m_client` (9), rest in single digits |
| Transmit chokepoint | ~10 routing primitives carry ~100 senders: `send_to_host_reliable` (36 call sites), `send_rpc_all` (25), `send_rpc_to` (13), `send_up_or_fanout` (9), `send_rpc_to_conn` (6), + variants. Declared `xrr_net_manager.h:825-854` and `:490` |
| **Existing seam** | `class XrrNetManager : public XrrSendChannel` (`xrr_net_manager.h:36`). `net/xrr_send_channel.h` = 4 pure virtuals (`send_rpc_to`, `send_rpc_all`, `send_rpc_all_unreliable`, `get_my_snetid`), with **one implementation and one consumer** (`OnlineBulkAccumulator`, `sync/xrr_online_bulk.h:24`) |
| Singleton reach | **402** `XrrNetManager::get()` call sites; heaviest `mirror/xrr_mirror_registry.cpp` (27), `sync/xrr_relation_sync.cpp` (24), `sync/xrr_world_items.cpp` (21) |
| Public data members | exactly 4 — `:252`, `:259`, `:1081`, `:1087`. Public ranges `:38-923`, `:1038-1039`, `:1078-1108`, `:1152-1163`, `:1223-1230` |
| Lua bind split | `net/xrr_net_script.cpp`: 158 `.def(` — **17** bind `&XrrNetManager::…`, **141** bind free `lua_*` adapters |
| Namespace-static idiom | ~30 existing `static xr_vector` / `xr_map` / `xr_string` / `unordered_map` at namespace scope across `xrRazom/` — the established shape for module-owned state |

### Corrections to `xrr_step2_netmanager_shrink.md`

Applied to that doc; listed here so no wave re-derives the old wrong values.

- **Line drift from the Step 4 merge:** `net/xrr_rpc_player_sync.cpp:1151` → **`:1087`**;
  `xrr_on_item_condition_set` `:1928-1951` → **`:1883-1907`**, its field site `:1934` →
  **`:1889`**; reflexive-guard reads `xrr_net_manager_send.cpp:1086, 1100` →
  **`:1076, :1090`**, and `:1126` → **`:1116`**.
- **§2.1's reason for keeping `xrr_net_manager.h:14` was wrong.**
  `player/xrr_pending_restore.h:5` forward-declares `struct XrrPlayerSyncState;`, so
  after the move that include is dead. Only `player/xrr_peer_avatar.cpp` relies on the
  transitive include — one line to add, and the header stops depending on player-sync.
- **§2.6's two bools were dropped** by user decision: a getter/setter pair over a bool is
  the "accessor that is a rename, not encapsulation" §2.1 itself rejects, and its only
  motive ("zero public data members") is the metric target §4 forbids.
- **§2.5's justification was void** (it cited a Step 1 exception; Step 1 is deferred per
  `8c67fdeba`, "no live teardown bugs"). It survives on its own merit: `net/xrr_net_health.h`
  tells its caller to "Throttle the caller to ~1 Hz" — a module publishing a contract it
  makes someone else enforce.

---

## Wave 1 — extraction (sonnet, ~9 agents, parallel)

Partition: 3 agents over `net/xrr_net_manager_send.cpp` (112 defs), 2 over
`net/xrr_net_manager.cpp` (52), 1 over the remaining six TUs (33), plus one each for D,
E, F. **Every agent returns tables. No prose conclusions.**

### A. Method census with transitive state-touch sets

For every `XrrNetManager::` definition: name, TU, line range, and the exact set of
manager members it touches.

**Transitive closure is mandatory.** A `rpc_foo` that touches no member directly but
calls `send_up_or_fanout` — which touches `m_rpc` / `m_players` / `m_is_host` — is
coupled to those three. Report direct and transitive sets in separate columns.

A method whose transitive set is empty, or is exactly the routing primitives, is a
relocation candidate. Producing that distinction reliably is the whole point of the wave.

### B. The routing layer

Full bodies and member-touch sets of the ~10 transmit primitives
(`xrr_net_manager.h:825-854`, `:490`), plus every caller. This layer is the chokepoint:
if it can take an explicit context instead of `this`, ~100 senders can follow it out of
the class.

### C. State census by consumer

For each data member: which methods (from A) touch it. Produce the authoritative member
list here by enumeration — the ~85 figure in the fact base is regex-sensitive and is not
to be trusted or restated. A member touched by one
cluster is movable; one touched by many is core.

### D. External surface

Every call site outside the class, grouped by caller file and by method called. Which
would change under a split, and which are reached via the 402 `XrrNetManager::get()`
sites versus a held pointer.

### E. Lua and engine-bridge surface

The 17 member-pointer binds and 141 free adapters in `net/xrr_net_script.cpp`; every
`core/xrr_engine_bridge.h` free function whose body reaches the manager. These are the
two surfaces that must not change shape — Lua-visible names/arities/semantics, and the
bridge's flat C-style API.

### F. `XrrSendChannel` forensics

Full history (`git log -p -- src/xrGame/xrRazom/net/xrr_send_channel.h`), why it was
introduced, and the complete set of its users. One implementation, one consumer today.

---

## Wave 2 — analysis (opus, ~3 agents)

### G. Cluster the 197 methods into named responsibilities

Driven by the Wave 1 state-touch data, not by intuition. Candidate axes to **test and
accept or reject on evidence**: session lifecycle, transport/socket ownership, join
orchestration, level change, outbound RPC by domain, player/dummy registry, mirror
registry, Lua facade, diagnostics.

A cluster is real only if its methods share state that other clusters do not touch.

**Report the clusters that do not separate cleanly, and why.** That negative result is as
valuable as the positive one and must survive into the doc.

### H. Cost each candidate seam

Per cluster: what state it needs, what the interface would be, how many call sites change,
whether it still needs the singleton, whether it needs a new file. Rank by
defect-reduction over churn. Name explicitly the clusters that should stay.

### I. The `XrrSendChannel` verdict

With the Wave 1 F data: is it the seam a decoupling builds on — the thing relocated
`rpc_*` free functions take as a parameter — or is it a single-implementation interface
that ADR-001's own rejection of Option B says to delete? **Argue one way.** Both answers
are defensible; an unargued one is not.

---

## Wave 3 — adversarial review (opus, 1–2 agents)

Given only the proposed design and the tree, attack it:

- Does any proposed move change behavior?
- Is any call-site enumeration incomplete?
- Does any proposal reintroduce a pattern ADR-001 rejected?
- Is any cluster boundary drawn by naming rather than by state?

---

## Constraints — these bound the design, not just the code

- **Behavior-neutral.** No wire change, so no `XRR_PROTOCOL_VERSION` bump. No Lua-visible
  change: names, arities and semantics byte-identical. No fixes riding along — a
  migration that is also a fix is neither.
- **ADR-001 governs and has already rejected things:** no DI container, no
  interface-per-module, no service/repository layer, no replacement for the dispatch
  switches, no object-orientation of `xrr_engine_bridge.h`. If the analysis concludes
  ADR-001 was wrong about one of these, that is a finding to **argue explicitly in the
  doc** — never something to quietly build.
- **Prefer the idiom the codebase already has:** free functions grouped per domain,
  namespace-scope statics in the owning `.cpp`, state living where its logic lives. ~30
  precedents exist.
- **New files are permitted here** — unlike the narrow Step 2, whose §4 forbade them.
  That permission is much of what widening means. But each new file must be justified by
  a cluster the data shows exists, never by one invented to hold orphans; ADR-001 already
  refuted "invent a module for orphan fields."
- **Virtual dispatch is not free.** `ALIFE_NPC_STATE_BULK` runs per NPC per frame. Any
  proposal putting a virtual call on a per-tick path must say so and justify it.
- **Toolchain:** MSVC v143, `/std:c++17`, no `/Zc:preprocessor`. The user builds — never
  run `build.ps1`.
- **The narrow Step 2's verified moves are inputs.** Decide whether they land as-is, get
  absorbed into a larger move, or resequence — but do not re-derive them, and do not
  silently drop them.

---

## Anti-patterns — reject these in review if a wave produces them

- A `XrrNetManagerFacade`, `INetManager`, or any interface with one implementation.
- Splitting by architectural layer (transport / service / domain) rather than by state
  ownership. The codebase splits by domain everywhere else; a layer split is an imported
  vocabulary — Option B under a new name.
- Line-count or method-count as a success measure. The measure is whether each cluster's
  state and logic can be named, and whether the split makes a defect class impossible.
- Any proposal that cannot be verified by a complete enumeration of its call sites.
- Deferring the hard clusters to "a later step" without naming what makes them hard.

---

## Acceptance

The finished doc must let a reader decide whether to build it, then build it commit by
commit without re-deriving anything. Before it is accepted:

1. **Spot-check three enumerations at random** against the tree — one method from the
   census, one member from the state census, one external call site. Confirm by grep.
2. **Confirm the corrections above are absorbed**, not silently restated in their old
   wrong form.
3. **Check the negative results are present.** A cluster map with no rejected clusters
   means the analysis fit the data to a conclusion.
4. **Run `/design-review`** on the finished doc.

Only then implement. The user builds and runs the in-game gates; per repo rule, no commit
before in-game testing.
