# Step 4 design — message-slot table

> **Superseded in execution (2026-09-01).** The `step4-msg-table` branch went
> further than this design: rows carry **no wire value** — the compiler numbers
> them in row order — and `xrr_msg_table_fingerprint()` in `HELLO` rejects a
> peer built from a different table. That deleted the VALUE column, all retired
> rows, the value-uniqueness assert, the "never reuse a number" rule, and §3's
> wire-neutrality proof (the transition rode a protocol bump to 90 instead).
> §1's premises stand; §2–§4 describe the abandoned fixed-value variant. What
> landed is `net/xrr_msg_table.h` and the branch commits.

**Status:** Design, re-derived against `architecture-cleanup` @ dcacad3ac (2026-08-31);
independently reviewed 2026-08-31 (adversarial pass with compile probes on the real
v143 toolchain) — nine findings folded in, marked **[rev]** where they changed a claim.
**Parent:** ADR-001 (`docs/plans/xrr_architecture_direction.md`), Action Items → Step 4
**Scope:** the whole step as one unit — one branch, table + regroup as two commits
on it. The ADR's 4a/4b/4c/4d lettering is abandoned: the name-table fix falls out
of generation, nothing lands separately.

## 1. Premises, re-derived mechanically (2026-08-31)

Extraction: enum names from `xrr_net_rpc.h`, name-table cases from
`xrr_msg_type_name()`, join-flow types from `is_join_flow_candidate()`, handler
references swept across `src/`; set-diffed, not eyeballed.

| Claim | ADR (08-23) | Now | Verdict |
| --- | --- | --- | --- |
| Enumerators | 185 = 167 live + 18 retired | **186 = 167 live-named + 19 retired** | one retirement since; counts move ~weekly, which is itself the argument for generation |
| Name-table drift | 11 live handled types missing | **same 11, none fixed since**: `MUTANT_LOOT, PDA_INFO, PDA_STASH_REVEAL, PEER_CONDITION, RANKING_REQUEST, RANKING_RESPONSE, RF_BIND, SLEEP_BEGIN, SLEEP_REQUEST, STAT_INCREMENT, WPN_STATE_EDGE` | confirmed |
| Retired entries in the name table | — | 16 present, **3 missing** (`0x0A`, `0x78`, `0x96`) — the rot reached the retired rows too **[rev]** | the drift is worse than the ADR knew |
| Name table entries not in enum | — | 0 | sane |
| Dead slots | — | **2 dead live-named slots [rev]**: `JOIN_FACTION_SPOTS 0x0E` (emit retired, `player/xrr_player_manager.cpp:134`) and `TRADER_DELTA 0x51` (comment `xrr_net_rpc.h:269`: "RETIRED … slot kept for numbering") — no reader, no writer, no reference outside the name table. An earlier revision claimed 0 via a `case`-label sweep; that method also misses 3 live types dispatched by `if`, not `case` (`HELLO`, `HELLO_MODS_DIFF` at `xrr_net_rpc.cpp:829,880`; `ITEM_INTENT` at `xrr_net_manager.cpp:544,573`) — refuted and restated | drift is not names-only |
| Value-space holes | — | **`0x2B` has no enumerator at all [rev]** — reserved only by a free comment (`xrr_net_rpc.h:98-101`, "was QUEST_FETCH_UPDATE … do not reuse without a protocol bump"). Incidentally disproves the contiguity rule empirically — the enum already has a gap and nothing broke | the table must claim it |
| Join-flow predicate | — | 11 types, plus ~30 lines of per-type rationale comments (`xrr_net_rpc.cpp:988-1019`) **[rev]** | small, easily a table column — but the comments must survive too (§2) |
| Density required? | no — stats are `Entry by_type[256]` | confirmed at `xrr_net_rpc.cpp:252,304`, indexed by raw `u8` | contiguity rule protects nothing |
| Wire contract | values internal to one build | confirmed, `xrr_net_rpc.h:13-17`: never persisted, never seen by Lua, already regrouped + renumbered 2026-05-28 | renumbering legal; stability is policy |
| `/Zc:preprocessor` | not set | confirmed absent in `xrRazom.vcxproj` and `xrGame.vcxproj` | traditional preprocessor — see §2 macro constraints |
| Other enum consumers | — | none outside `net/` — no other switch or value-keyed array over `XrrMsgType` in the tree; `xrr_msg_type_name` is TU-static; zero `XrrMsgType` references in Lua **[rev]** | three expansion sites are the complete set |

Feasibility facts established by compile probe (v143, `/std:c++17`, traditional
preprocessor) rather than reasoning **[rev]**: `identifier ## pp-number` pasting
(`XRR_RETIRED_ ## 0x13`) is valid and matches the existing naming, which is uniform
across all 19 retired slots (`XRR_RETIRED_0x%02X`, uppercase hex); a constexpr
pairwise uniqueness assert over 186 values compiles at MSVC's default constexpr
step limit; a constexpr-built `bool[256]` join-flow table compiles and reproduces
exactly today's 11 members.

## 2. Design

### The table

`net/xrr_msg_table.inc` — the single source for slot identity. Fixed-arity rows:

```c
//        NAME                    VALUE  JOINFLOW  SHORT (log name)
XRR_MSG(  HELLO,                  0x00,  0,        "HELLO"        )
XRR_MSG(  SHOW_START,             0x01,  1,        "SHOW_START"   )
XRR_MSG(  ALIFE_NPC_STATE_BULK,   0x36,  0,        "AI_STATE_B"   )
XRR_MSG_RETIRED( 0x13 )
```

Macro constraint: the traditional preprocessor handles `__VA_ARGS__` but
mis-expands it through forwarding macros **[rev — corrected justification]**;
fixed-arity avoids that hazard class entirely and is all this table needs.

- **`SHORT` is a fourth column, not `#NAME` stringization — settled by the data
  [rev]:** 123 of 156 live name-table entries are hand-abbreviated today, and the
  longest SHORT is 16 chars against a 27-char longest enum name. The packed
  one-line RPC-stats dump is why the abbreviations exist; log comparability
  across builds is this step's stated policy. The 11 currently-missing types get
  SHORT names chosen once, at table introduction.
- **`XRR_MSG_RETIRED(0x13)`** token-pastes to `XRR_RETIRED_0x13 = 0x13` (probed,
  valid). Its generated log name is the stringized `"RETIRED_0x13"` — today's
  table prints `"RETIRED_13"`, so the 16 retired slots present in it reshape.
  **Accepted (decided 2026-08-31):** retired types are never sent by a current
  build, so these strings effectively never print; a second string parameter to
  preserve them byte-for-byte would be ceremony. §3 states the true delta instead
  of claiming byte-identity **[rev]**.
- **Two dead slots retire in commit 1 [rev] (decided 2026-08-31):**
  `JOIN_FACTION_SPOTS` → `XRR_MSG_RETIRED(0x0E)`, `TRADER_DELTA` →
  `XRR_MSG_RETIRED(0x51)`. Wire-neutral (values unchanged, neither is ever sent);
  avoids minting SHORT names and join-flow decisions for slots that are dead.
  Their two log-string changes are listed in the commit message.
- **The `0x2B` hole gets `XRR_MSG_RETIRED(0x2B)` [rev]** — once the table is the
  single record of claimed values and the rule is "next free number, never reuse",
  a free-comment reservation is the wrong place for it.
- **Every existing per-slot comment moves into the `.inc` verbatim** — the enum's
  payload docs, section headers and block comments, **and**
  `is_join_flow_candidate()`'s ~30 lines of per-type rationale **[rev]**, which
  migrate as comments on their rows; the "deliberately NOT join-flow" note for
  `WORLD_MDATA` rides its `jf=0` row. The `.inc` is an included file; comment
  lines and trailing `//` comments on rows pass through untouched.

Resulting census: **187 rows = 165 live + 22 retired** (19 existing + `0x0E` +
`0x51` + `0x2B`).

### Three expansions, and their hygiene **[rev — was unspecified]**

1. `xrr_net_rpc.h` — the enum body: `#define XRR_MSG(name, value, jf, s) name = value,`
   / `#define XRR_MSG_RETIRED(value) XRR_RETIRED_##value = value,`
2. `xrr_net_rpc.cpp`, `xrr_msg_type_name()` — `case XrrMsgType::name: return s;`
   (retired → stringized `"RETIRED_" #value`).
3. `xrr_net_rpc.cpp`, join-flow — a **constexpr-built** `bool[256]`
   (constexpr builder function filling a struct-wrapped array from an `XRR_MSG`
   expansion; probed, C++17-clean). Not "one-time init": `is_join_flow_candidate`
   is called from the **GNS poll thread** (`xrr_net_rpc.cpp:383`, comment
   `:361-362`), so runtime initialization would put a magic-static guard or a
   dynamic-init static on a cross-thread path. Constexpr removes the question
   **[rev]**.

Hygiene rules, mandatory:
- The `.inc` carries **no include guard and no `#pragma once`** — it is expanded
  at five sites in one TU chain (enum, name table, join-flow, values array,
  SHORT array). A stray guard makes every expansion after the first empty, and
  the failure is *warning-level* (probed: C4065 on the caseless switch, empty
  join-flow array, `/WX` not set) — a near-silent build that prints UNKNOWN for
  everything and corrupts join ordering, precisely this step's target bug class.
- Every include site `#undef`s both macros immediately after the include.
- A **row-count `static_assert`** (`k_msg_row_count == 187`) turns an empty or
  partial expansion into a hard build error instead of that warning.

### Compile-time checks

- **Value uniqueness** — constexpr pairwise scan over a generated
  `constexpr u8 k_all_values[]`, `static_assert`'d (probed at default step
  limits). Once density is gone (post-regroup), a duplicate is no longer
  visually obvious; this is the guard.
- **SHORT uniqueness** — same shape over the SHORT strings **[rev]**; two rows
  sharing a log name would silently merge in stats output.
- **Row count** — the hygiene assert above.
- **Completeness needs no check** — enum, name table, and join-flow are the same
  rows by construction. The `ROT WARNING` comment at `xrr_net_rpc.cpp:66-68` is
  deleted, not preserved: the rot it warns about becomes impossible.

### Why the X-macro over the ADR's lower-risk alternative **[rev — was unargued]**

The ADR offers a fallback: keep the enum hand-written, add a constexpr descriptor
array plus completeness `static_assert` — drift becomes a build error, no new
idiom. **Rejected (decided 2026-08-31), for one load-bearing reason:** the
alternative still writes every slot twice and keeps the ~170-line name table as
hand-maintained text, so it converts drift into friction instead of deleting it;
the table is the only design that is net line-negative and single-writing per
slot. The ADR's two stated X-macro costs are accepted with eyes open: no X-macro
precedent exists in `xrGame` (this introduces the idiom), and macro-expanded code
steps worse in the debugger — tolerable for a table whose expansions are one
`case`/enumerator per row.

### What this deliberately does not fix (unchanged from ADR)

The handler switches (7 files) and the writers (`xrr_net_manager_send.cpp`)
stay hand-written — the table cannot generate semantics, and the field-shift bug
class between writer and reader is a test-seam problem (Step 3), not a
registration problem. The dispatch switches themselves stay per the ADR's
"already right" list.

## 3. Wire neutrality and its proof

Commit 1 lands with **values byte-for-byte identical to today** — no
`XRR_PROTOCOL_VERSION` bump, no renumbering, no change to which bytes any build
sends (the three new retired rows were never sendable).

Log-name deltas, stated in full instead of a false byte-identity claim **[rev]**:
11 live types UNKNOWN→named (the drift fix); 16 retired names reshaped
(`RETIRED_13` → `RETIRED_0x13`); 3 retired + the `0x2B` hole UNKNOWN→named;
2 dead live names → retired names (`0x0E`, `0x51`). Everything else byte-identical.

**Proof mechanism [rev — was named but not executable]:** run `cl /P` (or `/E`)
on `xrr_net_rpc.cpp` before and after (before = `git show HEAD:` materialized),
then diff three extractions from the preprocessed output: the enum body's
`(name, value)` pairs (must be identical except the three retirements named
above), the name-table switch's `(value, string)` pairs (must differ exactly by
the delta list above), and the join-flow value set (must be exactly today's 11).
A source-level regex cannot do this job once the header is generated; the
preprocessed diff can, and it would catch every failure mode found in review.

## 4. Execution

Branch `step4-msg-table` off `architecture-cleanup`.

**Commit 1 — the table, wire-neutral.** `xrr_msg_table.inc` (187 rows, all
comments migrated, values identical, the 11 missing SHORT names chosen, `0x0E`/
`0x51`/`0x2B` as retired rows) + three expansions with the hygiene rules + the
three asserts + vcxproj entry. **Also this commit [rev]:** the CLAUDE.md "four
symmetric changes" list reworded (enum entry → table row) — commit 1 is what
makes the old wording wrong, so the fix rides with it. Review = §3's preprocessed
diffs plus a read of the migrated comments.

**Commit 2 — regroup + filing rule.** Refile rows into the real domain sections
(the first twelve are genuine; the chronological-changelog half re-files into
them). Values untouched; numbering goes non-monotonic, which the VALUE column
keeps readable and the value assert keeps safe. Same commit replaces CLAUDE.md's
contiguity rule with "next free number, never reuse a retired one; file the row
where it belongs."

**Verification.** Static proof carries the weight (§3). In-game: user-run host +
1 peer smoke — join completes, `xrr_rpc_stats` dump shows named (non-UNKNOWN)
entries for traffic covering some of the 11. No broader gates: no behavior changed.

**Out of scope, explicit:** no renumbering (policy stands); no handler/writer
generation; no Lua changes (Lua never sees the byte — confirmed, zero references);
the name-table completeness assert in a test harness arrives with Step 3, not here.
