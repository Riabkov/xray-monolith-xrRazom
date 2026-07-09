# Weapon-state channel consolidation — session prompt

Paste-ready prompt for the next session. Scope: replace the peer avatar's
hand-rolled weapon-state puppeting with vanilla's own `OnStateSwitch` receive
path. Written 2026-07-09; read the investigation doc first:
`docs/plans/xrr_weapon_state_channel_gap.md` (same folder).

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot` (rounds 1–7
> committed through a9ae7b130 / ff57bbe7a). Read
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
> 2. **Verify before deleting.** `xrr_play_reload_sound()`
>    (`xrr_peer_avatar.cpp:250`, defined on `CWeaponMagazined` — grep for the
>    definition) was written to compensate for `SetState`'s silence. Before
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
>    (`w->SetReloadState(substate)` at `xrr_peer_avatar.cpp:252`) and how the
>    real sender-side `CWeapon` sets `m_sub_state` before calling
>    `SwitchState` (`Weapon.cpp` reload state machine) to figure out whether
>    `SetReloadState` should still be called explicitly alongside
>    `OnStateSwitch`, or whether `OnStateSwitch`'s side effects assume
>    `m_sub_state` is already current. Get this ordering right or reloads
>    will play sounds/anims for the wrong phase.
> 4. **Guard parity.** The existing slot-switch-in-flight guard
>    (`xrr_peer_avatar.cpp:242`: `if (inventory().GetActiveSlot() !=
>    inventory().GetNextActiveSlot()) return;`) stays — it protects against a
>    real wedge, unrelated to this change.
> 5. **The eIdle release-on-leave-reload branch**
>    (`xrr_peer_avatar.cpp:254-260`, `else if (w->GetState() ==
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
> (`src/xrGame/xrRazom/player/xrr_peer_avatar.cpp:234-261`), replace the raw
> `SetState`/`SetReloadState` calls with `OnStateSwitch`-based application
> per rules 2–5 above, so per-state side effects (sounds, anim triggers)
> come from vanilla's own switch machinery instead of hand-reproduced shims.
> Delete `xrr_play_reload_sound()` only if rule 2's verification confirms
> `OnStateSwitch` truly subsumes it — otherwise leave it and document why in
> the gap doc.
>
> **Confirmed out of scope — verified, not just deferred** (don't touch
> these; they're already correct, folding them in would be a regression):
> - `eFire`/`eFire2`: already native. `xrr_rpc_player_sync.cpp:1077-1079`
>   confirms the avatar's shot replay runs the real chain — `inventory
>   Action → FireStart → state_Fire` — which drives `CWeapon`'s own
>   `SwitchState(eFire)` internally as a side effect of calling the actual
>   local fire action, not a puppeted state. `ACTOR_SHOTS`/
>   `fire_mirror_shells` is correct and unrelated to this session's fix.
> - `eSwitch` (draw/holster on slot change): already native.
>   `apply_player_state` (`xrr_peer_avatar.cpp:129-130`) calls
>   `inventory().Activate(active_slot)` directly — this is xrRazom
>   resurrecting a **dead** vanilla gate (`CActor::net_Import_Base`'s own
>   ActiveSlot-via-`Activate()` block is guarded by `OnClient()`, which is
>   hard-false in every xrRazom session), not duplicating a live one.
>   `Activate()` itself drives the real show/hide/`eSwitch` machinery
>   natively from there — nothing to fold.
> - `eAimStart`/`eAimEnd`: **deliberately NOT using vanilla's path** —
>   `CWeapon::xrr_set_zoom_state` (round 6, `xrr_peer_avatar.cpp:144-145`)
>   is a flag-only setter specifically because vanilla's `OnZoomIn`/
>   `OnZoomOut` carry LOCAL-player-only side effects (screen DOF, night-vision
>   effector, `g_player_hud` globals) that would be wrong to fire for a
>   third-person peer avatar. This is a justified, documented exception to
>   "align with vanilla" — do not "fix" it toward `OnStateSwitch` in a future
>   pass without re-reading this note.
>
> Also out of scope, unrelated: the throw-animation puppet from
> `xrr_avatar_anims_followup_prompt.md` Item 2 (related — `CMissile` shares
> the same base `CHUDState` enum — but its own prompt/session).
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
> Test criteria: peer reload sound/animation on the avatar is unchanged or
> improved (no double sounds, no missing sounds, correct phase timing across
> multi-stage shotgun reloads) compared to pre-change behavior. Solo/vanilla
> byte-for-byte unchanged (this only touches the avatar receive path).
