> **STATUS: SUPERSEDED — kept for the evidence trail.** Shipped as
> `df9522c4c` (direct `SetGrenadeLauncherMode` + positional `sndSwitch`, per
> rule 3's second bullet below), then subsumed by the send-side
> consolidation `5b1109370` (WPN_STATE_EDGE, proto 37) which replaced the
> direct apply with `OnStateSwitch(eSwitch)` per that session's rule 5. Both
> commits user-tested. Do not re-run this prompt as written.

# GL-mode channel consolidation — session prompt

Paste-ready prompt for a session separate from
`xrr_weapon_state_channel_prompt.md` (different sender/receiver functions,
independently testable). Written 2026-07-09; read
`docs/plans/xrr_weapon_state_channel_gap.md`'s "Correction" section first —
it has the full vanilla-mechanism evidence, don't re-derive it.

Reference style: refs into xrRazom files are symbol anchors (grep the named
function — that code drifts every round). Engine `file:line` refs are as of
2026-07-09; grep the symbol if one doesn't land.

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot`. Read
> `docs/plans/xrr_weapon_state_channel_gap.md`'s "Correction (2026-07-09,
> same day)" section first — it has the file:line evidence for the vanilla
> mechanism this session aligns with. Summary: `CWeapon::ToggleGrenadeLauncher`
> (`Weapon.cpp:468-481`) only broadcasts `GE_WPN_STATE_CHANGE(eSwitch)` — the
> actual mutation (`PerformSwitchGL`: swaps `m_bGrenadeMode`, `m_ammoType`,
> magazines) plus its sound/animation side effects live entirely in
> `CWeaponMagazinedWGrenade::OnStateSwitch`'s `case eSwitch` →
> `SwitchMode()` (`WeaponMagazinedWGrenade.cpp:190-213,593-606`).
>
> RULES — load-bearing:
> 1. **Wire format does not need to change.** `PLAYER_EQUIPPED`'s `gl_mode`
>    byte is already sent edge-detected at the app layer (`poll_equipped`
>    in `xrr_player_sync.cpp` only resends on change). The fix is
>    receive-side: how `apply_equipped` applies that byte, not what's on the
>    wire. Don't bump the protocol version for this.
> 2. **The actual bug is more subtle than "wrong function called" — read
>    this before writing code.** `CXrrPeerAvatar::apply_equipped`
>    (`xrr_peer_avatar.cpp`) calls `glw->SetGrenadeLauncherMode(mode)`
>    directly. That setter (`WeaponMagazinedWGrenade.h:97-104`) ALREADY
>    guards on `mode != m_bGrenadeMode` before calling `PerformSwitchGL()` —
>    so it's not spuriously re-triggering. The real gap is that it calls
>    `PerformSwitchGL()` directly instead of going through `SwitchMode()`
>    (`WeaponMagazinedWGrenade.cpp:190-213`), which ALSO plays
>    `PlaySound("sndSwitch", ...)` and `PlayAnimModeSwitch()` — i.e. today
>    the receiving peer's avatar silently snaps into/out of GL mode with
>    zero sound or animation feedback for the observer.
> 3. **The real design risk — resolve this BEFORE implementing, don't
>    discover it after a failed test.** `OnStateSwitch`'s `case eSwitch` calls
>    plain `SwitchMode()` with `force=false` (default,
>    `WeaponMagazinedWGrenade.h:57`), which internally requires
>    `GetState() == eIdle && !IsPending()` to actually perform the switch —
>    otherwise it returns `false` silently and `OnStateSwitch` falls through
>    to `SwitchState(eIdle)` **without flipping `m_bGrenadeMode`**. If you
>    naively replace the direct `SetGrenadeLauncherMode` call with
>    `w->OnStateSwitch(CWeapon::eSwitch, w->GetState())` and the avatar's
>    weapon happens to not be idle when `apply_equipped` runs (e.g. mid
>    reload-puppet or mid `ACTOR_SHOTS` replay), the mode switch is dropped
>    on the floor with no retry — `PLAYER_EQUIPPED` only re-sends `gl_mode`
>    on the NEXT change, so the receiver can end up permanently on the wrong
>    barrel until the sender toggles again. Investigate options and pick one,
>    documenting why in the gap doc:
>    - Guard like `apply_weapon_state` already does for the slot-switch race
>      (the `GetActiveSlot() != GetNextActiveSlot()` guard at its top): skip
>      the state-switch application when
>      not idle, but make sure `apply_equipped`'s change-detection doesn't
>      just silently drop it forever — may need the receive side to retry on
>      a subsequent `PLAYER_EQUIPPED` even if `gl_mode` itself hasn't changed
>      again (compare against local `m_bGrenadeMode`, not just "did the wire
>      byte change").
>    - Call `PerformSwitchGL()` + the two side effects
>      (`PlaySound`/`PlayAnimModeSwitch`) directly instead of going through
>      `OnStateSwitch`/`SwitchMode`, sidestepping the idle-gate entirely —
>      simpler, but re-diverges slightly from "ride vanilla's own entry
>      point"; note this tradeoff explicitly if you choose it.
>    - Something else you find while reading `SwitchMode`'s full body —
>      don't assume one of the above without checking whether `force=true`
>      is actually safe to pass in a receive-side context (it bypasses the
>      `bUsefulStateToSwitch` check entirely, which exists for a reason on
>      the input side — verify it's not there to prevent something like
>      firing mid-switch before assuming it's safe to force).
> 4. I build (`.\build.ps1`) and test in-game — never build or commit
>    yourself; commit only when told, `fix(avatar):` style with
>    `Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>`. Update
>    `docs/plans/xrr_weapon_state_channel_gap.md` and
>    `.claude/memory/project_peer_actor_proxy.md` when this lands.
>
> **Task**: fix `CXrrPeerAvatar::apply_equipped`'s `gl_mode` application
> (grep the function in `xrr_peer_avatar.cpp`) per rule 3's resolved
> approach, so a remote observer sees/hears the GL-toggle sound and
> animation instead of a silent snap, without introducing a dropped-switch
> failure mode.
>
> **Design for convergence, don't ossify**: this fix and the weapon-state
> fix are receive-side prerequisites for a later send-side consolidation —
> one vanilla-shaped `SwitchState` edge channel replacing both the per-tick
> `AI_WEAPON_STATE` delta and the per-equip `gl_mode` absolute (see the gap
> doc's "Convergence target" section). Whichever rule-3 option you pick,
> don't bake in the assumption that the `PLAYER_EQUIPPED` absolute byte is
> the permanent steady-state carrier; it's slated to retire into the
> join-seed snapshot once the edge channel lands.
>
> Test criteria: peer toggles UGL on/off repeatedly, including while
> mid-fire/mid-reload on the avatar (stress the race from rule 3) — observer
> always converges to the correct barrel mode within one `PLAYER_EQUIPPED`
> cycle, with sound/animation feedback, never stuck on the wrong mode. Solo/
> vanilla byte-for-byte unchanged (avatar-only receive path).
