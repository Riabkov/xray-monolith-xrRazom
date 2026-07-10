# Pre-merge pass — actor-avatar-pivot → develop

Paste-ready prompt for the housekeeping + merge session that formally closes
the actor-avatar pivot. Written 2026-07-10, after the launcher-aim fix
(`0fc1dbbcf`) — the last open code gap. The pivot is FEATURE-COMPLETE and
user-tested; this pass is cleanup, verification, and the merge itself.

Reference style: xrRazom-file refs are symbol anchors (grep the symbol);
engine `file:line` refs are as of 2026-07-10.

## Topology facts (verified 2026-07-10 — RE-VERIFY, develop may move)

- merge-base(develop, actor-avatar-pivot) == develop HEAD (`9ef34e960`):
  the branch is **44 ahead / 0 behind → a fast-forward merge**, no conflict
  or wire reconciliation needed *as of writing*.
- The squads work (`8078664ab` proto 34 + `39a39cb2` proto 35) is **already
  contained in develop** — the old "squads branch unmerged" memory note was
  stale. develop = proto 36, enum ends `JOIN_SQUAD_REGISTRY 0x99`; the pivot
  adds `WPN_STATE_EDGE 0x9A` + proto 37 linearly on top. Clean.
- If develop HAS moved by session time: do a real merge, then re-check that
  nothing on develop claimed slot `0x9A` or proto 37; if it did, renumber on
  the pivot side and bump proto once (canonical locations:
  `xrr_net_rpc.h` enum tail, `XRR_PROTOCOL_VERSION` in
  `xrr_net_handshake.cpp`).

## Task 1 — prompt-doc hygiene (docs/plans/)

Untracked / uncommitted docs to disposition. Recommend: keep executed
prompts as historical record with a status banner prepended
("EXECUTED <commit> / SUPERSEDED — kept for the evidence trail"), then
commit; delete nothing without asking.

- `xrr_gl_mode_channel_prompt.md` (untracked) — superseded: gl_mode receive
  shipped `df9522c4c`, then subsumed by WPN_STATE_EDGE `5b1109370`.
- `xrr_weapon_state_consolidation_prompt.md` (untracked) — executed:
  `5b1109370` (proto 37), user-tested.
- `xrr_proxy_behavior_gate_prompt.md` (untracked) — sweep already RUN; only
  finding was the pitch-bend gate, fixed `fc167e4c4`.
- `xrr_weapon_state_channel_prompt.md` (tracked, MODIFIED uncommitted) —
  review the working-tree edits and commit them.
- `xrr_actor_avatar_pivot_handoff.md` — predates completion; prepend a
  status header pointing at the final state (or mark obsolete). Same check
  for `xrr_actor_avatar_pivot.md`'s top-level status line.

## Task 2 — stale-comment sweep (no behavior changes)

`CRemotePhysSync` was deleted at Stage 4 but comments still cite it in 5
files: `xrr_player_sync.h` (predicted-state curve note), `xrr_peer_avatar.cpp`
(the CrPr arming comment), `xrr_net_rpc.h` (PLAYER_STATE phys fields
"Consumed by CRemotePhysSync"), `xrr_physics_sync.cpp` (×2) and
`xrr_physics_sync.h`. Reword each to describe the CURRENT consumer (the
avatar's native CActor NET/NET_A/CrPr pipeline) — preserve the information,
don't just delete the sentence. While there, grep for other proxy-era ghosts
worth rewording: `CProxyStalker`, `resolve_proxy`, `xrr_proxy_stalker`,
`AI_PXSTL` — comments only; any LIVE code hit is a finding to report, not
silently fix. Comment-only C++ changes still require a user build before
commit (rule 3).

## Task 3 — solo byte-for-byte spot-audit

Before merging, re-confirm the branch's engine-file edits are guarded:
`git diff develop..HEAD --stat -- src/xrGame src/xrEngine src/Layers
':(exclude)src/xrGame/xrRazom'`, then walk each touched engine file and
verify every behavioral edit sits behind an `xrr_*` predicate or a
mirror/dummy identity check. **Two** deliberate exceptions are on record, both
in `CActor::g_SetAnimation` (`ActorAnimation.cpp`), both vanilla-visible by
user decision — do not "fix" either: (1) the relaxed unarmed stance
(`6758fad7f`); (2) its same-day extension to also cover safemode/lowered-weapon
posture (`0053a8482`), confirmed in scope during the pre-merge pass
(2026-07-10) after this task's audit flagged the scope growth for sign-off. A
third extension riding the same `xrr_relaxed` flag — strapped/slung weapon
(`56941e551`) — is provably inert for the real player (no `CActor` code path
ever calls `strapped_mode(true)`; only `CAI_Stalker`/mirror/avatar code does),
so it doesn't need a decision. Anything else unguarded is a finding: report
before touching.

## Task 4 — the merge (user-gated)

Only on explicit go-ahead, after tasks 1–3 are committed and user-tested:

1. `git checkout develop && git merge --ff-only actor-avatar-pivot`
   (if `--ff-only` fails, develop moved — stop, report, do a real merge
   only after re-running the Task-3 audit against the new base).
2. User builds (`.\build.ps1`) and smoke-tests: solo (new game, weapons,
   torch — byte-for-byte feel) + co-op (join, avatar visuals/anims, torch,
   launcher aim, reload/GL edges).
3. Push only when told.

## Task 5 — post-merge bookkeeping

- MEMORY.md header: develop becomes enum-ends `WPN_STATE_EDGE 0x9A` → next
  free `0x9B`, proto 37; drop the "diverged branch" split.
- `project_peer_actor_proxy.md`: mark pivot MERGED with the merge commit.
- `docs/plans/xrr_actor_avatar_pivot.md`: final status line.
- Known non-pivot follow-up parked with the user: RPG-7 held wrong by the
  3rd-party animation mod (repros on develop; clips = `norm/cr_torso_4_*`,
  RG-6 = `torso_10`) — do NOT fold into this pass.

## Rules — load-bearing

1. Wire-neutral pass: mint NO slot, bump NO proto (unless Task-0 re-verify
   finds a genuine develop-side collision — then exactly one bump, flagged).
2. Never run build.ps1/MSBuild or push yourself; user builds and tests.
   No commit before the user has tested anything that affects the binary.
3. Report findings before fixing anything outside the enumerated scope —
   this is a closing pass, not a feature session.
