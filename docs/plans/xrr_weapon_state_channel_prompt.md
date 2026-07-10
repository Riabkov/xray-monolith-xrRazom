# Weapon-state channel consolidation — session prompt

Paste-ready prompt for the next session. Scope: replace the peer avatar's
hand-rolled weapon-state puppeting with vanilla's own `OnStateSwitch` receive
path. Written 2026-07-09; read the investigation doc first:
`docs/plans/xrr_weapon_state_channel_gap.md` (same folder).

Reference style: refs into xrRazom files are **symbol anchors** (grep the
named function — that code drifts every round, don't trust remembered line
numbers). Engine `file:line` refs are as of 2026-07-09 and drift slowly;
grep the symbol if a ref doesn't land.

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot` (rounds 1–8
> committed; round 8 = df9b9a1d3, docs follow-ups after it). Read
> `docs/plans/xrr_weapon_state_channel_gap.md` first — it has the full
> investigation and file:line evidence; don't re-derive it.
>
> RULES — load-bearing:
> 1. **This is a receive-side fix only.** The wire format (`AI_WEAPON_STATE`
>    bit on `PLAYER_STATE`, `weapon_state`/`weapon_substate` bytes) does not
>    change. Do not touch `xrr_net_rpc.h`, the sender in
>    `xrr_net_manager_send.cpp`, or bump the protocol version. If you find
>    yourself wanting to add a wire field, stop — that's scope creep for this
>    session; note it instead.
> 2. **Verify before deleting.** `xrr_play_reload_sound()` (called from
>    `CXrrPeerAvatar::apply_weapon_state`, defined on `CWeaponMagazined` —
>    grep for the definition) was written to compensate for `SetState`'s
>    silence. Before
>    removing the manual call, read `CWeapon::OnStateSwitch`
>    (`Weapon.cpp:3200`, calls `inherited::OnStateSwitch` first =
>    `CHudItem::OnStateSwitch`, `HudItem.cpp:174`) and confirm its `eReload`
>    handling actually plays a sound with the same character (positional,
>    once per reload, not once per substate tick) — read the full
>    `switch(S)` block in both `CHudItem::OnStateSwitch` and any
>    `CWeapon`/`CWeaponMagazined` override before assuming parity. If vanilla
>    plays the sound differently (e.g. per-substate, or via HUD-mode audio
>    the avatar doesn't have attached), keep the manual shim and say so — do
>    not force parity that isn't there.
> 3. **Substate application.** `CHudItem::OnStateSwitch` takes `(S, oldState)`
>    and calls `SetState(S)` internally — it does not take a `sub_state`
>    parameter directly. Check how `m_sub_state` gets set on receive today
>    (the `w->SetReloadState(substate)` call in `apply_weapon_state`) and how the
>    real sender-side `CWeapon` sets `m_sub_state` before calling
>    `SwitchState` (`Weapon.cpp` reload state machine) to figure out whether
>    `SetReloadState` should still be called explicitly alongside
>    `OnStateSwitch`, or whether `OnStateSwitch`'s side effects assume
>    `m_sub_state` is already current. Get this ordering right or reloads
>    will play sounds/anims for the wrong phase.
> 4. **Guard parity.** The existing slot-switch-in-flight guard at the top of
>    `apply_weapon_state` (`if (inventory().GetActiveSlot() !=
>    inventory().GetNextActiveSlot()) return;`) stays — it protects against a
>    real wedge, unrelated to this change.
> 5. **The eIdle release-on-leave-reload branch** (the trailing else-branch
>    of `apply_weapon_state`: `else if (w->GetState() ==
>    CWeapon::eReload) w->SetState(CWeapon::eIdle);`) — decide whether this
>    should also route through `OnStateSwitch(eIdle, eReload)` for
>    consistency, or whether a raw `SetState` is actually correct here
>    because there's no meaningful "leaving reload" sound/anim to trigger
>    (check vanilla's `eIdle` case in the `switch(S)` blocks — it may be
>    empty, in which case raw `SetState` and `OnStateSwitch` are equivalent
>    and either is fine, note which you chose and why).
> 6. I build (`.\build.ps1`) and test in-game — never build or commit
>    yourself; commit only when told, `fix(avatar):`/`refactor(avatar):`
>    style with `Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>`.
>    Update `docs/plans/xrr_weapon_state_channel_gap.md` and
>    `.claude/memory/project_peer_actor_proxy.md` when this lands.
>
> **Task**: in `CXrrPeerAvatar::apply_weapon_state`
> (`src/xrGame/xrRazom/player/xrr_peer_avatar.cpp` — grep the function), replace the raw
> `SetState`/`SetReloadState` calls with `OnStateSwitch`-based application
> per rules 2–5 above, so per-state side effects (sounds, anim triggers)
> come from vanilla's own switch machinery instead of hand-reproduced shims.
> Delete `xrr_play_reload_sound()` only if rule 2's verification confirms
> `OnStateSwitch` truly subsumes it — otherwise leave it and document why in
> the gap doc. This task is incomplete without the `Weapon.cpp:3227-3228`
> `ParentIsLocalActor()` gate described below — do not ship the receive-side
> change without it.
>
> **Confirmed out of scope — verified, not just deferred** (don't touch
> these; they're already correct, folding them in would be a regression):
> - `eFire`/`eFire2`: already native. The `ACTOR_SHOTS` replay handler in
>   `xrr_rpc_player_sync.cpp`
>   confirms the avatar's shot replay runs the real chain — `inventory
>   Action → FireStart → state_Fire` — which drives `CWeapon`'s own
>   `SwitchState(eFire)` internally as a side effect of calling the actual
>   local fire action, not a puppeted state. `ACTOR_SHOTS`/
>   `fire_mirror_shells` is correct and unrelated to this session's fix.
> - `eSwitch` (draw/holster on slot change): already native.
>   `apply_player_state` calls
>   `inventory().Activate(active_slot)` directly — this is xrRazom
>   resurrecting a **dead** vanilla gate (`CActor::net_Import_Base`'s own
>   ActiveSlot-via-`Activate()` block is guarded by `OnClient()`, which is
>   hard-false in every xrRazom session), not duplicating a live one.
>   `Activate()` itself drives the real show/hide/`eSwitch` machinery
>   natively from there — nothing to fold.
> - `eAimStart`/`eAimEnd`: **deliberately NOT using vanilla's path** —
>   `CWeapon::xrr_set_zoom_state` (round 6, called from `apply_player_state`)
>   is a flag-only setter specifically because vanilla's `OnZoomIn`/
>   `OnZoomOut` carry LOCAL-player-only side effects (screen DOF, night-vision
>   effector, `g_player_hud` globals) that would be wrong to fire for a
>   third-person peer avatar. This is a justified, documented exception to
>   "align with vanilla" — do not "fix" it toward `OnStateSwitch` in a future
>   pass without re-reading this note.
>
> **The throw-animation puppet (`drive_throw_pose`) IS directly related —
> read it before writing code, it's both your proof-of-concept and your
> warning.** `CXrrPeerAvatar::drive_throw_pose`
> (shipped round 8 = df9b9a1d3) already calls
> `mis->OnStateSwitch(CMissile::eThrow, CMissile::eIdle)` directly — the
> exact pattern this session applies to `CWeapon`. It works because
> `CMissile::OnStateSwitch` (`Missile.cpp:414-419`) is unconditional. Compare
> that against `CWeapon::OnStateSwitch`'s tail
> (`Weapon.cpp:3227-3228`):
> ```cpp
> if (ParentIsActor() && smart_cast<CActor*>(H_Parent())->inventory().ActiveItem() == this && GetState() != eIdle)
>     Actor()->set_safemode(false);
> ```
> `ParentIsActor()` is true for a peer avatar too; `Actor()` always returns
> the LOCAL player's global `g_actor`. This line is currently inert only
> because `apply_weapon_state`'s raw `SetState()` never reaches
> `OnStateSwitch`. **Once you make the fix in this prompt, every peer reload
> would clear the observing host's own safemode** unless this is gated —
> read the gap doc's "Critical prerequisite" section for the full evidence
> and five existing precedent fixes (`ParentIsLocalActor()`, e.g.
> `Weapon.cpp:1274-1275`, `WeaponFire.cpp:60-61`, `Weapon.cpp:3363`).
> **Required companion change, part of this session's task, not
> follow-up**: gate `Weapon.cpp:3227-3228` with `ParentIsLocalActor()`
> matching those five precedents (guarded xrRazom engine edit per
> CLAUDE.md's engine-injection rules — comment it `// xrRazom:` like the
> others). Verify by grepping `Weapon.cpp`/`WeaponFire.cpp` for
> `ParentIsLocalActor` first so you match the established comment style
> exactly, then re-check `OnStateSwitch`'s DOF-effector block just above it
> (`Weapon.cpp:3205-3225`) — it's already gated correctly via
> `H_Parent() == Level().CurrentEntity()`, so leave that one alone; only the
> safemode tail needs the fix.
>
> **Supporting evidence the third-person receive path is well-trodden, not
> novel**: `CWeapon::SwitchState`'s send gate (`Weapon.cpp`, excerpted in the
> gap doc) has no actor check — `Local() && !getDestroy() && m_pInventory &&
> OnServer()` — so every NPC-held weapon in vanilla SP already round-trips
> `GE_WPN_STATE_CHANGE` through the `psNET_direct_connect` self-echo into
> `OnStateSwitch` in non-HUD mode, constantly. The avatar's weapon joins the
> engine's most-exercised third-person state path; the landmines are the
> local-`Actor()` globals (rule on safemode above), not the mechanism itself.
>
> **A second, related gap exists but is NOT part of this session**: `gl_mode`
> on `PLAYER_EQUIPPED` duplicates vanilla's `eSwitch`-triggered
> `OnStateSwitch → SwitchMode → PerformSwitchGL` deterministic replay the
> same way `AI_WEAPON_STATE` duplicates reload. Different sender/receiver
> functions (`xrr_player_sync.cpp`'s equip builder / `apply_equipped`, not
> `PLAYER_STATE` / `apply_weapon_state`) — see
> `docs/plans/xrr_gl_mode_channel_prompt.md` for that fix, run as a separate
> session so the two receive-path changes can be tested independently.
>
> **Design for convergence, don't ossify**: both this fix and the gl_mode fix
> are receive-side prerequisites for a later send-side consolidation — one
> vanilla-shaped `SwitchState` edge channel replacing the per-tick
> `AI_WEAPON_STATE` delta and the per-equip `gl_mode` absolute (see the gap
> doc's "Convergence target" section). Don't structure the receive path in a
> way that bakes in the assumption that the level-triggered per-tick sender
> is permanent; it's slated for replacement once both fixes are verified.
>
> Test criteria: peer reload sound/animation on the avatar is unchanged or
> improved (no double sounds, no missing sounds, correct phase timing across
> multi-stage shotgun reloads) compared to pre-change behavior. Solo/vanilla
> byte-for-byte unchanged (this only touches the avatar receive path).
