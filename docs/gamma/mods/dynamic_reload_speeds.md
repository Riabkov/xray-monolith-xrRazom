# Mod investigation — Dynamic Reload Speeds (Verdatim)

Investigated 2026-09-02, from `Dynamic.Reload.Speeds.7z`. Installed to
`D:\GAMMA\mods\Dynamic Reload Speeds` for reading, **not enabled**. Four files:
`ver_dynamic_reload_speeds.script`, its MCM, a motion-mark table
(`plugins\custom_reload_speed_motion_marks.ltx`) and one text file.

## 1. What it does

A reload-speed framework: mods register a functor (`add_reload_speed_increase`) that returns a
multiplier; on `actor_on_hud_animation_play` for a reload animation the script scales
`anim_table.anm_speed`, strips the camera effector on the next tick, re-plays the reload
sound at the scaled frequency, and — the part that touches game state — when the multiplier
is above 1 and the weapon is not tri-state, it **completes the reload early** at the
animation's motion mark: a time event does `SetAmmoElapsed(num)` on the weapon and
`reduce_ammo` on the actor's loose boxes (`ammo_set_count`, or `alife_release` of an
emptied box). GAMMA Mags Reloaded's `mag_reload_speed.script` registers a functor with it
(per-magazine `reload_speed_mult`), which is why the two are recommended together.

## 2. Co-op read

Everything is gated to the local actor: the animation callback bails unless
`obj:parent():id() == AC_ID`, the sound and camera work is HUD-local, and the ammo writes
target the actor's own weapon and boxes — on a peer, parent 0 is exempt from the create
gate and its own items pass the release gate. No alife spawn, no world write, no `m_data`.
Nothing here runs for mirrors or avatars. **Verdict: no patch needed.**

Two effects on our channels, both pre-existing gaps the mod merely exercises:

- **`SetAmmoElapsed` from script is not bridged** (`Weapon.cpp:3062` carries no xrRazom
  call). The other machines learn the new count when the engine's own `ReloadMagazine` runs
  at the end of the animation and fires `xrr_on_weapon_reload` with the final state — by
  then the magazine is already full, so the bridge reports the right number, just late by
  the fraction of the animation the mod skipped. Cosmetic latency on the avatar.
- **`ammo_set_count` from script is not bridged** — recorded as a general gap in
  `docs/gamma/mods/mags_reloaded.md` §3.2. With this mod every fast reload reduces a box the
  host never hears about; the box's old count comes back at the next rejoin. Boxes the mod
  empties are released, and a release of an own item is voiced, so only the partially-used
  box is affected. Same fix as there; nothing mod-specific.

## 3. Not assessed (solo-side)

With Mags Reloaded active, the mod's early reload loads the weapon from **loose boxes** at
the motion mark while Mags' `count_ammo`/`refund_ammo` pair refunds whatever the engine
reload consumed — the two touch the same boxes in the same reload. Whether that nets to a
duplicate or a loss is a GAMMA-side question, not a co-op one; it was not run.
