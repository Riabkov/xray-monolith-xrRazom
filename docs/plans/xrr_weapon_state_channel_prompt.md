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
> **Explicitly out of scope for this session** (note as open items in the
> gap doc, don't implement): folding `eFire`/`eFire2` into this same receive
> path (there's a working `ACTOR_SHOTS` channel already — see the gap doc's
> "why this happened" section for why duplicating it would be wrong), and
> the throw-animation puppet from `xrr_avatar_anims_followup_prompt.md`
> Item 2 (related — `CMissile` shares the same base `CHUDState` enum — but a
> separate piece of work with its own prompt).
>
> Test criteria: peer reload sound/animation on the avatar is unchanged or
> improved (no double sounds, no missing sounds, correct phase timing across
> multi-stage shotgun reloads) compared to pre-change behavior. Solo/vanilla
> byte-for-byte unchanged (this only touches the avatar receive path).
