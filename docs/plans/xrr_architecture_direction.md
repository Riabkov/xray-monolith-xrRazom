# ADR-001: Architectural direction for xrRazom

**Status:** Proposed — revised after grounding
**Date:** 2026-08-23
**Deciders:** Riabkov

> Revision note: the first draft of this ADR was written from a quick survey and
> got several numbers and one structural claim wrong. A grounding pass over the
> real tree refuted them. Corrections are marked **[corrected]** inline so the
> mistakes are not silently laundered. One investigation (wire symmetry) failed
> and is still owed — see *Open items*.
>
> Second revision (design review, 2026-08-23): an independent verification pass
> re-checked the doc's numbers and line references against the tree — nearly all
> held — and refuted one premise: Step 4's wire-stability framing contradicted
> the enum's own contract comment. It also caught a descriptor that could not
> express its own `end_session` model and a `static_assert` scheduled before its
> prerequisites exist. Those fixes are marked **[corrected v2]**.

## Context

xrRazom is ~63,400 lines of C++ across 165 files plus ~20,500 lines of Lua across
64 scripts. It grew feature-first: every subsystem was added in whatever shape
solved that subsystem, and no global structure was ever chosen. The question is
whether to impose one, and which.

### Measured current state

| Signal | Value |
| --- | --- |
| C++ / Lua size | 63,403 lines (165 files) / 20,496 lines (64 scripts) |
| `XrrNetManager` header | 1,264 lines, ~279 methods |
| Files reaching the singleton | ~60 files, ~400 call sites |
| `XrrMsgType` slots | **[corrected v2]** 185 explicitly-numbered enumerators — 167 live + 18 `XRR_RETIRED` — `HELLO = 0x00` → `TIME_ADVANCE_REQUEST = 0xB9`. The first draft said 252 (a regex swept other enums in the same header); the second said 167, silently dropping the retired slots its own Step 4 argues from. |
| Dispatch | **[corrected]** 348 `case` labels across **7 files** — not 238 in one switch. `xrr_net_rpc.cpp` alone holds five switches (238 labels); six per-domain dispatchers hold the rest. |
| `is_host()` branch sites | 349, across 54 files |
| Engine bridge | ~190 free functions, included by ~120 engine files |
| File-scope mutable state | 72 `static` definitions, 40 files with anon namespaces |
| Executable tests | 0 |

**Field count withdrawn.** The first draft claimed 107 member fields on
`XrrNetManager`. That number is not reproducible — three counting methods give
34, 86, and 90. The structural point (the header mixes transport, session, and
domain state) stands; the precise count does not, and Step 2 below no longer
depends on it.

### Lifecycle scopes: four, not three **[corrected]**

The first draft said three hand-maintained lists. There are four, and the level
scope is two-phase:

| Scope | Where | Shape |
| --- | --- | --- |
| Per-tick | `XrrNetManager::update()` | ~40 `xrr_*_tick()` calls under **nine distinct guard expressions** |
| Level, phase 1 | `clear_level_sync_state()` | 14 calls (12 module resets + 2 member ops) |
| Level, phase 2 | `on_level_objects_removed()` (`xrr_net_level_change.cpp:300`) | fires after `CLevel::net_Stop` removes objects |
| Session | `XrrNetManager::end_session()` | ~200 lines; one contiguous 30-call block plus scattered anchors |

`clear_level_sync_state()` is **never called standalone** — its only caller,
`reset_level_state()`, wraps it with `m_mirrors.begin_level_teardown()` before and
six field resets after. So the level scope has the same before/after problem as
`end_session()`; the "clean block" is clean only in isolation.

The drift is real. `xrr_intent_clear_all_inflight()` is cascaded only from the
level path (`xrr_world_items.cpp:647`) and never from the session path — benign
today only because the state it clears self-expires. That is the failure mode:
not a crash, a latent leak whose harmlessness is accidental.

### Why the Android patterns do not port

MVC / MVP / MVVM separate a UI tree from the state that renders it. xrRazom's
entire `ui/` folder is 672 lines — five render helpers. Repository / DAO hide a
swappable persistence backend; xrRazom has one backend, the engine's live object
graph, and it is not swappable. Those templates here produce interfaces with a
single implementation: cost without benefit, against *simplicity first*.

What does port is the machinery underneath: **lifecycle-scoped ownership**
(`ViewModel` + `onCleared()`), **explicit dependency edges instead of ambient
globals**, and **a seam you can execute without the whole runtime**.

### What is already right — do not "fix" these

- **`xrr_engine_bridge.h` is a genuine ports-and-adapters boundary.** One header,
  ~190 free functions, ~120 engine files see nothing else of xrRazom. Best
  structural decision in the codebase. Keep it flat C-style.
- **Keep the dispatch switches.** **[corrected]** The original justification — "one
  place shows the whole protocol" — is false; the protocol is spread over seven
  files. The conclusion survives on the jump-table argument alone: a wire tag →
  handler switch compiles to a jump table, and replacing it with a registration
  map buys indirection on an inbound-message path. Keep it, but stop claiming it
  is one place.
- **Free functions grouped per domain, not classes for everything.**
- **The `sync/` folder split by domain.** The seams are drawn in the right places;
  what is missing is a contract along them.

## Decision

No layered architecture. Four targeted invariants, smallest first:

1. A declared subsystem lifecycle contract, replacing the hand-written lists.
2. A shrunk `XrrNetManager` — narrower than the first draft claimed.
3. An executable test seam. **Proven feasible** — see Step 3.
4. A message-slot table that makes per-slot registration (name table, join-flow
   membership) impossible to skip and incapable of drifting.

## Options Considered

### Option A: Status quo — keep patching

| Dimension | Assessment |
| --- | --- |
| Complexity | None added |
| Cost | Zero up front, compounding after |
| Scalability | Poor — a new module now has four scopes to consider |
| Team familiarity | Total |

**Pros:** No risk. All effort goes to features.
**Cons:** Drift is measurable today. Nothing declares which scope a module needs.

### Option B: Android-style layering — interfaces, DI container, service/repository layers

| Dimension | Assessment |
| --- | --- |
| Complexity | High — new vocabulary across 165 files |
| Cost | Weeks of churn, no player-visible result |
| Scalability | Good in theory, unproven against a 2007 engine |
| Team familiarity | High in the abstract, zero in this codebase |

**Pros:** Familiar model. Testability in principle.
**Cons:** One implementation per interface. Virtual dispatch on per-tick paths
(`ALIFE_NPC_STATE_BULK` runs per NPC per frame) is a real cost. It fights the
engine: xrRazom's job is to *align with* vanilla, and vanilla is C-with-classes.

### Option C: Targeted invariants — lifecycle contract, ownership split, test seam

| Dimension | Assessment |
| --- | --- |
| Complexity | Low, but **not free** — see the line-count correction below |
| Cost | Incremental; each step lands independently |
| Scalability | A new module declares its scopes instead of guessing |
| Team familiarity | Uses the style already in the codebase |

**Pros:** Fixes the failure actually producing bugs. Each step justified by a
verified fact.
**Cons:** **[corrected]** The first draft claimed Step 1 was a net line *reduction*.
It is not. It deletes ~40 call lines and adds ~60 lines of registry, ~25 of guard
resolution, and a 3–6 line registrar in each of ~40 module files — roughly
**+150 to +250 lines**. Step 1 must be justified on *one declared scope per
module*, which was always the real argument.

## Trade-off Analysis

The decisive question is which structural absence produces defects. Not the lack
of layers — the lack of a **declared scope for state**. Every module invents its
own answer to "when is this cleared?", and the answer lives in whichever of four
lists someone edited.

Against Option A: the drift is in the tree today, and the recent commit history —
unwinding syncs that fought the engine — shows this codebase already pays for
missing contracts in debugging hours.

## Consequences

**Easier:** adding a module (declare scopes, done); reviewing one in isolation;
reasoning about teardown.

**Harder:**
- Ordering becomes explicit, and a wrong `order` value compiles fine and fails
  only on one disconnect path.
- Static initialisation order across TUs is unspecified, so the registry must sit
  behind a function-local static accessor with the sort on first use.
- ~40 files gain a registrar block.

**To revisit:** the 349 `is_host()` sites (most are legitimate authority checks —
fold any cleanup into modules being touched anyway); the Lua/C++ split
(`xrr_patch_quests.script` at 2,239 lines is the largest file in the project).

## Action Items

### Step 1 — Subsystem lifecycle contract

**Resequence into 1a/1b/1c.** The bug class here is *silent teardown leaks*. A
missed tick fails loudly on the first frame; a missed reset does not. So:

- **1a — session scope first.** `end_session()` contains one genuinely contiguous
  30-call block (`xrr_net_manager.cpp:1862-1891`) with no interleaved field
  assignments. This is the clean win; take it first.
- **1b — level scope second**, both phases.
- **1c — `update()` last, or not at all.** If Step 1 gets trimmed, trim this.

**The descriptor needs more than three pointers.**

```cpp
enum XrrGuard : u8 { G_ALWAYS, G_GAME_LIVE, G_GAME_LIVE_CONNECTED,
                     G_HOST_WITH_PEERS, G_HOST_SETTLED, G_PEER_CONNECTED };

// Which of end_session's three loop invocations runs on_session_end (see below).
enum XrrSessionSegment : u8 { SS_EARLY, SS_MAIN, SS_LATE };

struct XrrSubsystem {
    const char* name;
    int      order;                     // migration: current list position, verbatim
    XrrGuard guard;                     // resolved ONCE per frame, not per module
    XrrSessionSegment session_segment;  // default SS_MAIN — the contiguous block
    void (*tick)();
    void (*on_level_end)();             // phase 1 — reset_level_state
    void (*on_level_objects_removed)(); // phase 2 — after net_Stop removes objects
    void (*on_session_end)();
};
```

Both level hooks are required, not optional: phase 2 exists because emptying the
mirror maps in phase 1 crashes (documented at `xrr_net_level_change.cpp:258-273`).
The `guard` field is required because `update()`'s ~40 calls run under nine
different conditions — a flat loop would be silently wrong. The six `XrrGuard`
values are the expected common set, not a census: 1c's migration must enumerate
the nine expressions and account for each one as either an `XrrGuard` value or a
named-exception site — an expression that fits neither grows the enum or stays
hand-written.

**Named exception list — these stay hand-written outside the loop.** Writing this
into the ADR matters more than "preserve order verbatim":

- `update()`: the crow-view `if/else` (`:1078-1089`) — a nullable `tick()` expresses
  "call or skip", not "call A or call B"; the five-condition kill seam (`:1160`);
  the ternary player-sync tick (`:1180`); the weapon-change → slot-activation
  producer/consumer pair (`:1030-1033`).
- `end_session()`: `XrrMcmSync::reset()` (`:1764`, must read `m_is_host` before it
  flips at `:1816`); `shroud_release()` (`:1849`, must precede
  `m_pending_world_sync = false`); the `SESSION_RESET` broadcast (`:1741`) /
  `m_players.reset()` (`:1894`) pair; `dump_mint_stats()` (`:1728`).

Model `end_session` as **three loop invocations between named anchors**, not one
unbounded `order` range. A single int cannot encode "before the flip" vs "after
the broadcast" vs "before the flush" — that is what `session_segment` carries
**[corrected v2: the first revision stated this model but gave the descriptor no
field to express it]**. `end_session()` keeps its hand-written anchors and runs
the registry loop three times — `SS_EARLY` before the `m_is_host` flip (`:1816`),
`SS_MAIN` replacing the contiguous block, `SS_LATE` after `m_players.reset()`
(`:1894`) — each invocation running its segment's subsystems in `order`. A
segment field beats three separate session hooks (three pointers in every
registrar for what is almost always `SS_MAIN`) and beats order bands (magic
ranges — exactly the silently-wrong-`order` hazard named under *Consequences*).

1. [ ] Add `core/xrr_subsystem.h` with the descriptor above.
2. [ ] Migrate 1a with order preserved byte-for-byte; change nothing else in that commit.
3. [ ] In-game verify: host + peer, covering disconnect, level transition,
       save-load, quit-to-menu, re-host. These paths are the only place a mistake shows.
4. [ ] Then 1b. Then decide whether 1c is worth it.

### Step 2 — Shrink `XrrNetManager` **[corrected: smaller and re-aimed]**

The first draft's "move ~40 domain fields to their owning modules" was optimistic —
and its follow-on claims were wrong. Dropped: the "under 400 lines" target (the
header's bulk is ~279 methods and their comments, not fields) and "the 279-method
surface shrinks" (Lua binds raw member-function pointers in `xrr_net_script.cpp`,
so those methods must remain as forwarders).

Also dropped: the grounding's own claim that "~22 domain fields have no owning
module." Several already have homes — `sync/xrr_relation_sync.h` owns the peer
progress/stats/condition domain, `net/xrr_net_health.h` owns connection health.
**Do not create new modules for them.** That ban is about *orphan fields* — state
whose logic lives elsewhere, where a new file only reparks the orphan. It does not
ban a module for a **complete domain**, where logic, serializer, wire pair and state
all travel together; that is a cohesion decision, not a parking spot.
`sync/xrr_teleport_sync.*` is the worked example — the `TELEPORT_ALL` /
`PEER_TELEPORT_REQUEST` pair, its payload writer, the four functions that use it and
their dedup state leave the manager as one piece.

**[corrected v3, 2026-09-01]** A later grounding pass measured what actually regrew
since the 2026-05 decomposition, and it is not fields: sender-shaped out-of-line
`XrrNetManager::` definitions went 64 → 121 over 3.6 months, **+13 to +16 net per
month**, and they are stateless — 65% of everything added to the class. No relocation
fixes a growth rate; only a filing rule does. That rule is CLAUDE.md *Message protocol
→ Adding a message*, step 2: a new sender is a free function in its domain module
unless it must touch manager-private state.

5. [x] **2a — free move.** `m_host_actor_wire_id` → `player/xrr_peer_proxy.cpp`,
       which already contains all of its logic.
6. [x] **2b — move into modules that already exist.** The rank/rep + stats-blob +
       condition-blob cluster → `sync/xrr_relation_sync.*`; the health throttle →
       `net/xrr_net_health.*`. No new files.
7. [x] **2c — encapsulation fix; do this regardless of whether 2a/2b happen.**
       Four fields are public. The worst is `m_player_sync` (`xrr_net_manager.h:1095`)
       with 15 external raw-access sites including whole-struct reassignment at
       `player/xrr_player_sync.cpp:874`. Make all four private with accessors.
       **Answered differently:** the fields left the class entirely, so there is
       nothing to make private. `m_player_sync` became a file static behind
       `xrr_player_sync_state()` — the same write surface as before, relocated,
       not narrowed. Narrowing it is a separate decision, not this step.
8. [ ] Leave the `XrrNet()` Lua facade untouched.

### Step 3 — Executable test seam **[proven feasible]**

A probe was compiled, linked against the real prebuilt `xrCore.lib`, and **run**:

```
mem_initialized=0 ok=1   (exit 0)
```

`XrrWriter`/`XrrReader` round-trip correctly with **no** `Core._initialize()` or
`Memory._initialize()` call. The "does xrCore need booting first" risk is closed.

**Tier 1 recipe — record it so it is not re-derived:**
- New `ConfigurationType=Application` vcxproj — the first non-`xrEngine` app in `engine.sln`.
- Include path: `xrCore` + the pure xrRazom headers only.
- Link the prebuilt `xrCore.lib` for the target config **with `/LTCG`** (xrCore builds `/GL`).
- Add `user32 / comdlg32 / ole32 / advapi32`.
- One ~10-line stub `.cpp` for six symbols xrCore references upward into
  xrEngine/xrServerEntities (`is_console_mark`, `printLuaStack`, `build_date`,
  `build_id`, `get_modded_exes_name`, `get_modded_exes_version_string`), clearly
  commented as linker satisfaction only.
- Assert on return values and buffer bytes — **never** on `VERIFY`, which is inert
  under these defines.

**Compile the tested `.cpp` files directly into the harness — do not link
`xrRazom.lib`.** Linking the prebuilt lib pins tests to whatever commit last built
it, so a green harness could be testing stale code.

**Ranked test list:**

| # | Target | Blockers | Why |
| --- | --- | --- | --- |
| 1 | `XrrWriter`/`XrrReader`: every width, embedded nulls, truncated buffer → `!good()`, over-read | None — proven | Green on day one |
| 2 | `xrr_str_to_u64` (`core/xrr_lua_call.h:18`): 2^53±1, `UINT64_MAX`, empty, non-numeric | None (pure `strtoull`) | Guards the bug class CLAUDE.md says we keep regressing into |
| 3 | `pstor_strip_key` (`sync/xrr_pstor_serialize.cpp:30`) | `lua_*` no-op stubs | 23 lines of hand-rolled `memcmp` boundary math with a hardcoded length — highest defect density per line in the pure set |
| 4 | `pstor_patch_u16` + the reserve/patch interaction | Same stubs | Silent corruption if offset math drifts |
| 5 | `compute_delta_mask` / `write_state_wire` (`ai/xrr_ai_broadcast.cpp:707,752`) | Two-line unblock, below | Per-NPC-per-frame path; a wrong delta bit is the "silent, visible hours later" class |
| 6 | `pstor_write_value` ↔ `pstor_read_value` over a real `lua_State` | Link `lua51.lib` (exists and is current) | Highest value, most setup; its own commit |

**Two-line unblock for #5:** move `enum AiStateMask` out of `xrr_net_rpc.h:1534`
into its own include-free header — that header currently pulls in `xrr_transport.h`,
which unconditionally includes the Steam SDK. Then give the two encode functions
external linkage. Copying the enum constants by hand instead would drift.

9. [ ] Land tests 1–2 as **Step 3a** and stop.
10. [ ] Tests 3–6 as **Step 3b**, separately.

### Step 4 — Message-slot table

**Diagnosis — [corrected v2].** The first revision framed this as "the wire
address wants permanent stability, the source organization wants regrouping;
they share one token, so regrouping breaks the wire." That premise is false in
this codebase, and the enum's own contract comment (`xrr_net_rpc.h:12`) says so:
the values are "an internal contract between this build's writers and readers
only — never persisted, never seen by Lua," and the enum was already regrouped
**and renumbered** once (2026-05-28). Renumbering is legal; its cost is an
`XRR_PROTOCOL_VERSION` bump so a stale build rejects cleanly at HELLO instead of
mis-parsing — and that version moves nearly every feature anyway. The
`XRR_RETIRED_0xNN` placeholders are not proof of permanence either: they guard
against reusing a number *without* a bump (a silent mis-parse), not against
renumbering with one. Keeping numbers stable is a **policy choice** — comparable
logs across builds, no churn in docs and memories — and this ADR keeps the
policy, as a choice, not as a wire constraint.

The real problems are two:

**First: append-only filing, forced by a CLAUDE.md rule that protects nothing.**
"Numbered contiguously (no gaps), append at the end of its matching section" —
but the RPC stats array is `Entry by_type[256]` (`xrr_net_rpc.cpp:251,303`),
indexed by the raw `u8`, sized for the whole range; no code requires a dense
enum. The result is visible in the enum: the first twelve sections are real
domains, and everything after `xrr_net_rpc.h:816` is a chronological feature
log — *Squad registry*, *Player weapon-state edge*, *Mid-game player rename*,
*Mutant-corpse loot*, *Shared ID space Wave 1 / Wave 2 Stage 0.5 / Wave 6 stage
5a / Wave 6 stage 5c*. One section header reads
`// --- Squad registry (Map/PDA domain) ---`: it names the section the message
belongs to, because it could not be filed there.

**Second: a slot must be registered in up to five places, and nothing checks the set:**

| # | Place | Failure if forgotten |
| --- | --- | --- |
| 1 | `XrrMsgType` enum | — (identity) |
| 2 | `xrr_msg_type_name()` table | logs `UNKNOWN` — cosmetic |
| 3 | `is_join_flow_candidate()` | **silent join-order corruption** |
| 4 | handler switch (one of 7 files) | message dropped via `default:` |
| 5 | writer, `xrr_net_manager_send.cpp` | field-shift corruption |

Place 2 carries a `ROT WARNING` comment about silent drift — and has drifted:
**11 live, handled types are missing from it** (`MUTANT_LOOT 0x9F`,
`SLEEP_REQUEST 0x79`, `WPN_STATE_EDGE 0x9B`, `RANKING_REQUEST 0x56`, `PDA_INFO`,
`PDA_STASH_REVEAL`, `PEER_CONDITION`, `RANKING_RESPONSE`, `RF_BIND`,
`SLEEP_BEGIN`, `STAT_INCREMENT`). The comment was written; the rot happened anyway.

**Decision.** One declarative table, `net/xrr_msg_table.inc`, included three times
with different `XRR_MSG` definitions to generate the enum, the name table, and the
join-flow predicate:

```c
//        NAME                   VALUE  JOINFLOW
XRR_MSG(  HELLO,                 0x00,  0 )
XRR_MSG(  LOAD_LEVEL,            0x01,  1 )
XRR_MSG(  JOIN_WORLD_SEED,       0x02,  1 )
XRR_MSG_RETIRED( 0x13 )
```

What this buys, in order of importance **[corrected v2: the first revision ranked
regrouping first — but 4a alone already unblocks regrouping, since moving
hand-written enumerator lines preserves their values; the table's real value is
drift-proofing]**:

1. **Places 2 and 3 become incapable of drifting.** ~170 lines of name table and
   ~40 of join-flow list collapse into the table; the 11-name drift documented
   above is the standing proof of why. Net line-negative, unlike Step 1.
2. **No optional columns.** You cannot add a message without deciding its
   join-flow membership. No table can *compute* that membership — it is semantic —
   but it can refuse to let you skip the decision, which is what place 3 needs.
3. **A regrouped file stays legible.** After 4a, rows are filed where they belong
   with the next free number, so numbering goes non-monotonic; the value column
   keeps that readable, and the uniqueness assert (4c) keeps it safe.
4. Zero runtime cost — still a jump table. No vtables, no registration order, no
   static-init hazard.

**Limits, stated plainly.** It fixes 3 of the 5 places. It cannot generate the
handler body (place 4) or the writer (place 5) — and place 5 is where the
field-shift bugs live; that is Step 3's job, not this one.

**Constraints.**
- The project does not set `/Zc:preprocessor`, so MSVC's traditional preprocessor
  applies — keep `XRR_MSG` **fixed-arity, no variadics**.
- There is no X-macro precedent in `xrGame` (only inside xrCore's vendored LZO
  headers). This introduces an idiom rather than matching one.
- Macro-expanded code steps worse in the debugger.
- *Lower-risk alternative if the idiom is unwelcome:* keep the enum hand-written
  and add a `constexpr` descriptor array plus `static_assert` for completeness.
  Drift becomes a build error instead of a silent `UNKNOWN`; each slot is still
  written twice, but never forgotten. Strictly weaker, strictly less alien.

11. [ ] **4a — drop the contiguity rule.** Replace "numbered contiguously (no gaps),
        append at the end of its matching section" in `CLAUDE.md` with "next free
        number, never reuse a retired one; file the line where it belongs." This
        alone unblocks regrouping and costs nothing. **[corrected v2]** The
        uniqueness `static_assert` moves to 4c: duplicate enum values are legal
        C++, so asserting uniqueness needs a value list to iterate — and only the
        table provides one. Putting it here would mean hand-maintaining exactly
        the list 4c generates.
12. [ ] **4b — patch the 11 missing name entries.** Mechanical, safe, independent
        of everything else.
13. [ ] **4c — introduce the table**, generating enum + name table + join-flow
        predicate, plus the `static_assert` for value uniqueness — once density
        is gone, a duplicate is no longer visually obvious. Land with values
        byte-for-byte identical to today, so the protocol version does not move
        and the diff is provably wire-neutral.
14. [ ] **4d — regroup the taxonomy** as a separate commit. 4a already permits it;
        sequencing it after 4c means the shuffle happens once, as table rows.
15. [ ] Once Step 3a exists, assert name-table completeness there — it is a pure
        property and needs no game launch.

### Explicitly not doing

- No DI container, no interface-per-module, no service/repository layer.
- No replacement for the dispatch switches — Step 4 generates the *tables around*
  them, not the dispatch itself.
- No object-orientation of `xrr_engine_bridge.h`.
- No renumbering of existing slots in 4c — the migration diff must be provably
  wire-neutral. Beyond that it is policy, not physics **[corrected v2: was
  "Ever."]**: renumbering is legal with an `XRR_PROTOCOL_VERSION` bump, but
  churns logs and docs for nothing the table doesn't already deliver.

## Open items

1. **The wire-symmetry investigation never ran** — the agent assigned to it
   returned a stub. Still owed: the full `AiStateMask` bit × stream width table,
   and a writer↔reader symmetry audit between `xrr_net_manager_send.cpp` and the
   seven dispatch sites. A manual spot check found the two `AiStateMask` pairs
   symmetric today, but that is a spot check, not an audit.
2. **Is `m_player_sync` being public deliberate** (perf across `player/`) or drift?
   Fixing it is a real diff.
3. **Which of the orphan reset functions are intentional?** The registry cannot
   decide this — each needs classifying as level-scoped, cascaded, or missing.
4. Whether Step 1c (`update()`) is worth its guard machinery at all.
