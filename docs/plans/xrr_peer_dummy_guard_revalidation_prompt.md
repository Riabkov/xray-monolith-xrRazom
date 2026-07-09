# Peer-dummy guard revalidation — session prompt

Paste-ready prompt for a session separate from the audit itself. Written 2026-07-10, companion to
`docs/plans/xrr_peer_dummy_guard_audit_findings.md` (read that in full first — this doc only adds the
task framing).

## Why this session exists

The findings doc was produced by a 7-agent static-analysis workflow (6 parallel audits + 1 synthesis), not by
in-game testing. It's a strong starting point — every claim cites file:line and traces the actual call chain —
but it has three known weaknesses worth naming up front:

1. **One sub-agent silently failed** on the first run (placeholder output despite real tool calls) and was
   caught only by inspecting raw JSON, not the synthesis prose. The re-run fixed that specific report, but it's
   a reminder that "the workflow completed with no errors" is not the same as "every finding is sound" — treat
   each claim as a hypothesis to verify, not a fact to build on.
2. **Two findings already show internal disagreement between reports.** The `bloodsucker_vampire_execute_inline.h:193`
   redirect bug was independently assessed as "solid, self-healing" by one report and "confirmed regression" by
   another (which traced further into `initialize()`/`cleanup()`) — the findings doc sided with the deeper
   trace, but neither is an in-game repro.
3. **Nothing in the findings doc has been reproduced in-game.** Every "gap" and "confirmed regression" is a
   static-code claim. Some (the HUD-eviction cluster, gap #4) are explicitly flagged as possibly dormant given
   current avatar equip paths — a static reading can't tell you whether a code path is actually reached during
   a real session.

**This session's job is to re-verify each claim against the actual current source (things may have shifted
since the audit), then decide + implement fixes for the ones that hold up — in the priority order the findings
doc lays out, not all at once.**

## Task

1. **Re-read the two claimed source files for each finding you're about to act on** — don't trust the findings
   doc's quoted line numbers or code snippets blindly; confirm against the live file first (the audit ran
   ~1M tokens of static analysis and mistakes are possible even after triage).
2. **Work top-down through the findings doc's "Gaps, ranked by likely impact" section.** Priority order:
   - Tier 1 (confirmed regressions, fix first): #1 `bloodsucker_vampire_execute_inline.h:193`, #2
     `burer.cpp:451`.
   - Tier 2 (same bug class, batch together): #3 camera-FX/accel-lock hardcoded to `Actor()`
     (`controller.cpp:422-436`, `pseudo_gigant.cpp:389-414`, `base_monster_feel.cpp:114`).
   - Tier 3 (mechanical, same fix pattern repeated): #4 HUD-eviction cluster, #5 false no-ammo callback.
   - Tier 4 (lower severity / balance-only, confirm before spending time): #6 combat-mechanic asymmetry, #7
     `xrr_patch_anomalies.script:459`.
   - Skip the "Uncertain" section unless you can actually resolve the uncertainty (e.g. by reading
     `CActorMP`'s visual-memory update path for the `enemy_manager.cpp:128` item) — don't guess-fix it.
3. **For each fix**, use the pattern the codebase has already established rather than inventing a new one:
   - Actor-singleton body hardcoded when the gate already resolved the right object → replace `Actor()` with
     the resolved pointer, or gate the `Actor()`-specific branch on `pA == Actor()` identity (see
     `burer.cpp:467-471`'s `StopGraviPrepare` for the correct independent-branch shape vs. `:451`'s broken
     `if/else if`).
   - `g_player_hud`/global-singleton call reachable by an avatar → convert to `CHudItem::ParentIsLocalActor()`
     exactly like `Artefact.cpp:439` already does.
   - Missing peer coverage for a gameplay mechanic → add an `xrr_is_player_dummy(id)` OR-clause, matching
     `poltergeist_telekinesis.cpp:192-193`'s pairing.
4. **One commit per logically-independent fix** (don't bundle Tier 1 and Tier 3 fixes into one commit) —
   matches this repo's existing discipline (see `xrr_proxy_behavior_gate_prompt.md`'s prior session for the
   precedent).
5. **Wire-neutral expectation**: every fix here is either a local C++ guard/identity-check correction or a
   reuse of an *already-wired* RPC (`xrr_send_monster_ability_effect`, already used by
   `burer.cpp:365`/`pseudo_gigant.cpp:378` for the sibling peer-routing cases). No `XrrMsgType` slot or
   `XRR_PROTOCOL_VERSION` bump should be needed for anything in this doc. If a fix seems to need a new wire
   message, stop and flag it — that means the finding was misdiagnosed.

## Scope boundaries — don't re-do what's already covered

- **Not the `ParentIsLocalActor`/`ai_stalker.cpp` sites already verified solid or already confirmed dead** in
  the findings doc's "Confirmed solid" / "Dead / vestigial" sections — don't re-audit those, just don't
  accidentally break them while touching neighboring code.
- **Not doc-104's own inventory** (`docs/plans/multithreading/104_actor_anchor_inventory.md`) — its Class
  A/B items (camera-anchored, host-only scripted logic) are a separate, already-scoped backlog; this session is
  specifically about the `xrr_is_player_dummy`/`ParentIsLocalActor`/`db.actor` guard family.
- **Not the behavior-gate parity sweep's territory** (`xrr_proxy_behavior_gate_prompt.md`, already closed,
  2026-07-10) — that was about animation/pose gating conditions, not identity/singleton correctness.
- **Mirror NPCs (real online NPCs, not peer avatars) are out of scope** unless a fix genuinely needs to touch
  shared code (e.g. `xrr_is_mirror_npc`-paired OR-clauses) — don't change mirror-only behavior while fixing a
  player-dummy gap.

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot`. Read
> `docs/plans/xrr_peer_dummy_guard_audit_findings.md` in full first, then
> `docs/plans/xrr_peer_dummy_guard_revalidation_prompt.md` (this doc) for the task framing and priority order.
>
> RULES — load-bearing:
> 1. **Re-verify each finding against the live source before acting on it.** The findings doc came from a
>    7-agent static-analysis workflow; one sub-agent silently returned placeholder data on its first run
>    (caught and fixed), and two findings show disagreement between independent reports. Don't propagate a
>    stale line number or a misread call chain into a fix.
> 2. **Work the priority tiers in order** (see "Task" above) — Tier 1 first
>    (`bloodsucker_vampire_execute_inline.h:193`, `burer.cpp:451`), don't jump to the mechanical Tier 3 cleanup
>    just because it's easy.
> 3. **Follow the codebase's own established fix patterns** — `pA == Actor()` identity gating,
>    `ParentIsLocalActor()` conversion, `xrr_is_player_dummy(id)` OR-clauses — don't invent a parallel
>    mechanism. Contrast pairs already exist in the source for several of these (e.g. `burer.cpp:451` vs `:467`)
>    — read the working sibling before writing the fix.
> 4. **Wire-neutral.** No `XrrMsgType`/`XRR_PROTOCOL_VERSION` bump expected for anything in this doc. Stop and
>    flag if a fix seems to need one.
> 5. I build (`.\build.ps1`) and test in-game — never build or commit yourself; commit only when told, one
>    commit per logically-independent fix, `fix(avatar):` style with
>    `Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>`. Update
>    `docs/plans/xrr_actor_avatar_pivot.md` and `.claude/memory/project_peer_actor_proxy.md` when fixes land.
>
> **Task**: for each finding you act on, first show me the re-verified current source (confirming or
> correcting the findings doc's claim), THEN propose the fix. Don't silently fix — I want to see the diff
> between what the audit claimed and what you actually found before you change anything, since this is
> exactly the class of doc that can go stale or be wrong in detail even when its overall shape is right.
>
> Test criteria: for each fixed gap, a concrete in-game repro — e.g. for the bloodsucker fix, a bloodsucker
> biting a peer avatar directly (not the host) with a second peer/host nearby to exercise the redirect path;
> for the burer fix, a burer targeting a peer for gravi-prepare with the peer able to confirm they see the
> warning particle on their own screen; for the HUD-eviction cluster, a peer switching to a detector/PDA/torch
> while the host has an item drawn, confirming the host's own HUD item survives. Solo/vanilla byte-for-byte
> unchanged in every case (all fixes are ID-based or identity-based, gated on a session actually being active).
