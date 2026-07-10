> **STATUS: EXECUTED — sweep run in full.** Only one (b)-class finding
> surfaced (the spine/shoulder pitch-bend gate not respecting safemode/
> unarmed state); fixed in `fc167e4c4` ("fix(avatar): restore spine/shoulder
> pitch-bend gate for safemode/unarmed peers"), user-tested. Kept for the
> evidence trail; do not re-run.

# Proxy-era behavior-gate parity sweep — session prompt

Paste-ready prompt for a session separate from `xrr_weapon_state_channel_prompt.md`
and `xrr_gl_mode_channel_prompt.md` (those are wire/receive-path gaps; this is a
visual-behavior parity audit). Written 2026-07-10.

## Why this session exists

Two post-Stage-4 bugs surfaced in testing, and they are NOT the same class of
bug:

1. **Torso aim-snap** — a genuine new avatar bug (stale `IStart.o_torso`
   interpolation vs. an unbounded wire yaw accumulator), fixed in
   `fix(avatar): peer torso aim-snap` — nothing to do with the proxy era.
2. **Spine/shoulder pitch-bend not gated in safemode/unarmed** — an actual
   **lost proxy-era behavior**. The retired `xrr_player_lean.cpp` only applied
   torso pitch-bend in the stalker's "danger" mental state; the avatar's
   native `CActor::Spin1Callback`/`ShoulderCallback` apply it unconditionally.
   Fixed in `fix(avatar): restore spine/shoulder pitch-bend gate for
   safemode/unarmed peers` (`Actor.h`'s `xrr_torso_pitch_active()`).

**The second one should have been caught by the original sweep and wasn't.**
`.claude/memory/project_peer_actor_proxy.md`'s round-1 notes explicitly
list `player_lean aim-pitch gate` as investigated and downgraded to a
harmless no-op: *"avatar already gets spine-bend natively via wire
torso_pitch"* — true as far as it went, but it only checked **whether the
behavior still happens**, not **whether it still happens under the same
condition**. That's a methodology gap, not a one-off miss: the same blind
spot could be hiding in every other proxy-era animation/behavior gate that
got dropped during the Stage-4 deletion (`git show 2e502eaac` — the
bucket-(b) commit — deleted `xrr_proxy_stalker.cpp/.h`, `xrr_proxy_anim.cpp/.h`,
`xrr_peer_anim.cpp`, and stripped the pitch half of
`xrr_player_lean.cpp`/`.h` before its move+rename to `xrr_mirror_lean.*`).

## Task

Audit the **pre-deletion** proxy animation/behavior code for every conditional
gate on stance/mental-state/safemode/zoom/crouch/moving/danger/etc. that
modulates a visual behavior (bone bend, animation/motion choice, sound,
effect, pose) — then check whether `CXrrPeerAvatar`'s current native-path
equivalent preserves the **same gating condition**, not just the same
end-state feature.

Read the pre-deletion source via git history (files no longer exist on disk):

```
git show 2e502eaac^:src/xrGame/xrRazom/player/xrr_proxy_anim.cpp
git show 2e502eaac^:src/xrGame/xrRazom/player/xrr_proxy_anim.h
git show 2e502eaac^:src/xrGame/xrRazom/player/xrr_proxy_stalker.cpp
git show 2e502eaac^:src/xrGame/xrRazom/player/xrr_proxy_stalker.h
git show 2e502eaac^:src/xrGame/xrRazom/player/xrr_peer_anim.cpp
git show 2e502eaac^:src/xrGame/xrRazom/player/xrr_player_lean.cpp
git show 2e502eaac^:src/xrGame/xrRazom/player/xrr_player_lean.h
```

For each conditional found, cross-reference the current avatar path:
`src/xrGame/xrRazom/player/xrr_peer_avatar.cpp/.h`,
`src/xrGame/ActorAnimation.cpp`, `src/xrGame/Actor.h`'s `xrr_*` virtual hooks
(`xrr_device_torso_motion`, `xrr_full_body_motion`, `xrr_torso_pitch_active`),
and `src/xrGame/xrRazom/mirror/xrr_device_torso.*`.

## Scope boundaries — don't re-do what's already covered

- **Not networking/class-identity checks** — that's the original
  `xrr_proxy_unhook_sweep_findings.md` sweep (buckets a/b/c/d), already done.
- **Not the two queued wire/receive-path prompts** —
  `xrr_weapon_state_channel_prompt.md` (reload `OnStateSwitch` vs raw
  `SetState`) and `xrr_gl_mode_channel_prompt.md` (GL-mode switch sound/anim)
  are separate, already scoped.
- **Not the already-accepted gaps** — strapped-weapon back-sling visual
  (Stage-3 candidate, `CWeapon::strapped_mode`), RPG7/RG6/SSRS flat aim
  (avatars don't use hand-bone `get_LastFD()` there), `ensure_torch`'s
  `CCustomMonster` gate (Stage-3 one-line widen, torch puppeting untouched
  since Stage 3). Don't re-flag these.
- **Mirror NPCs (real online NPCs, not peer avatars) are out of scope** —
  they never ran through `xrr_proxy_anim.cpp`/`xrr_player_lean.cpp`'s pitch
  half in the first place (that was proxy-only); `xrr_mirror_lean.cpp`'s
  roll/lean is the only piece they share, and it's unaffected by this sweep.

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot`. Read
> `docs/plans/xrr_proxy_behavior_gate_prompt.md` in full first — it explains
> why this sweep exists (a real proxy-era behavior-gate regression, the
> safemode/unarmed torso pitch-bend gate, was missed by the original sweep's
> "does the feature still happen" methodology instead of "does it still
> happen under the same condition") and lists what's already out of scope.
>
> RULES — load-bearing:
> 1. **This is a read-then-triage sweep, not a blind-fix pass.** Read the
>    pre-deletion proxy files via `git show 2e502eaac^:<path>` (listed in the
>    prompt doc) and enumerate every conditional gate on stance/mental-state/
>    safemode/zoom/crouch/moving/danger/etc. that modulates a visual
>    behavior. For each one, check the current avatar path
>    (`xrr_peer_avatar.cpp/.h`, `ActorAnimation.cpp`, `Actor.h`'s `xrr_*`
>    virtual hooks, `xrr_device_torso.*`) and classify: (a) gate preserved
>    correctly, (b) gate lost/weakened — genuine regression, (c) gate
>    intentionally dropped for a documented reason (e.g. the relaxed-unarmed
>    stance was deliberately UN-gated per user decision in round 4 — check
>    `docs/plans/xrr_actor_avatar_pivot.md` before flagging something like
>    that as a bug). Present the (b) list before fixing anything.
> 2. **Don't touch mirror-NPC (`xrr_mirror_lean.cpp`, `ai_stalker*.cpp`)
>    code** unless a genuine cross-path mismatch is found — they were never
>    proxy-anim consumers for the pitch/mental-state gates this sweep is
>    about.
> 3. **Wire-neutral.** Every gate found here is a local receive-side/render
>    concern, same as the two fixes that motivated this sweep — no protocol
>    version bump expected.
> 4. **Follow the existing xrr_torso_pitch_active pattern where it fits** —
>    a `CActor` virtual hook (default = vanilla-neutral, e.g. `return true`
>    or an invalid `MotionID`) overridden by `CXrrPeerAvatar`, so solo/vanilla
>    stays byte-for-byte untouched, matching `xrr_device_torso_motion`/
>    `xrr_full_body_motion`/`xrr_torso_pitch_active`'s established shape.
>    Don't invent a parallel mechanism if one of the three already covers it.
> 5. I build (`.\build.ps1`) and test in-game — never build or commit
>    yourself; commit only when told, `fix(avatar):` style with
>    `Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>`. Update
>    `docs/plans/xrr_actor_avatar_pivot.md` and
>    `.claude/memory/project_peer_actor_proxy.md` when this lands.
>
> **Task**: produce the classified gate list (a/b/c per gate found) first,
> then — after I confirm which (b) items to act on — implement fixes for
> those, one commit per logically-independent gate (don't bundle unrelated
> fixes into one commit).
>
> Test criteria: for each fixed gate, a concrete in-game repro comparing
> observer-visible behavior with the peer armed+ready vs. unarmed/safemode
> (or whatever the gate's actual condition is) — same shape as how the
> pitch-bend fix was verified. Solo/vanilla byte-for-byte unchanged.
