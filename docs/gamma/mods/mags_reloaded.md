# Mod investigation — GAMMA Mags Reloaded 1.05

Investigated 2026-09-02, from `GAMMA.Mags.Reloaded-1.05.zip` as recommended on the GAMMA
Discord. Installed to `D:\GAMMA\mods\GAMMA Mags Reloaded 1.05` for reading, **not enabled**
in the `G.A.M.M.A` profile. Companion mod investigated alongside it:
`docs/gamma/mods/dynamic_reload_speeds.md`.

Predecessor: `docs/gamma/mods/mags_redux.md` (Anomaly Magazines Redux) and its patch
`xrr_patch_mags_redux.script` — unbuilt and untested at the time of writing.

## 1. What it is

A fork of Anomaly Magazines Redux with the same script names plus fifteen new files, 335 ltx
files (magazine definitions per caliber, trade presets, pouch and side-saddle items) and the
QAW / bone-hider addons folded in. Of the 19 scripts it shares with the Redux copy read for the
earlier investigation, 13 are byte-identical modulo line endings; the six that differ:

| Script | Real changed lines | What changed |
| --- | --- | --- |
| `magazines.script` | 101 | `mag_reload_speed.set_pending_mag/clear_pending_mag` hooks around reload; `ext_ammo_box` and `fast_load_magazine` hold **object refs** instead of ids (so container items resolve); "active ammo by mag" fill-mode option; mag blacklist per weapon |
| `magazine_binder.script` | 82 | loadout bonus providers (for pouches), `get_mags_for_weapon`, blacklist, `get_magazine_caliber` logs instead of erroring, `type_correction` made public |
| `mags_patches.script` | 103 | tooltip rewrite + jam-chance line, bone-hider calls in the four reload paths, different bar-arena magazine sets, `set_data` used directly at `:400` |
| `magazines_loot.script` | 50 | the trader restock block is **removed** (trade ltx presets replace it) |
| `actor_stash_patch.script` | 5 | medical items allowed in the backpack stash; map spot `treasure_player` |
| `magazines_mcm.script` | 6 | two new options |

Gone: `ammo_check_mcm.script`, `ui_encyclopedia_autoinject.script`. New: `big_mags_jam`,
`dynamic_mag_stat_changer`, `mag_bone_hider`, `mag_pouches`, `mag_reload_speed`,
`magazines_loadout_sounds`, `mags_arti_jamming_patch`, `mags_bone_hider_qaw_patch`,
`mags_ui_details`, `qaw_mags_ammo_display_patch`, `scripted_mag_reload_speed_patch`,
`speed_loaders`, `stamina`, `zzz_haru_storage_mags_monkey`, and a stray
`_codex_backups/speed_loaders_before_….script`. The stray file is inert: `axr_main` sweeps
`$game_scripts$` with `FS_RootOnly` (repo `gamedata/scripts/axr_main.script:317`, and GAMMA's
Tactical Compass override keeps the flag), so a subfolder script is never compiled.

**The tester's crash is this build.** The peer log in the Redux investigation names
`magazines.script:510`; the unguarded `return se_mag.id` is at `:507` in the Redux copy and
at **`:510` here**. The reporting tester runs Mags Reloaded or this exact revision.

## 2. `xrr_patch_mags_redux.script` against this build

Every symbol the patch captures, wraps or re-registers exists here with the same signature:

| Patch dependency | Mags Reloaded | Note |
| --- | --- | --- |
| `magazines.eject_magazine(weapon)` / `check_eject_magazine(weapon, bag, mode)` | `:478` / `:469` | unguarded `return se_mag.id` at `:510` — the crash |
| `custom_functor_autoinject.add_functor("mags_load", …)` | `magazines.script:1114`, file identical | functor re-registration unchanged |
| `mags_patches.eject` / `.set_data` (file-scope aliases by value) | `:15` / `:5` | |
| `magazines.func_unload_ammo` / `fast_unload_magazine` | `:931` / `:867` | same box-vs-corpse branch |
| `magazines.fast_load_magazine(magazine, box, load_one)` | `:818` | now iterates **object refs**; `host_drag` already passes objects |
| `magazines.on_item_drag_dropped(item, weapon, from, to)` | `:208` | same slot-pair dispatch; registered callback, re-asserted per `on_game_start` as before |
| `magazines.action_in_progress` / `set_mag_data` alias | `:91` / `:8` | |
| `magazine_binder.set_data/get_data/is_magazine/get_magazine_caliber` | `:79/:70/:516/:530` | `set_data` still re-aliases `carried_mags` |
| `magazines_loot.set_data` | `:6` | |
| `ammo_check_mcm.set_data` | absent | the patch guards `if ammo_check_mcm` |

So the patch installs unchanged. Two things it does *not* cover in this build:

- **`mags_arti_jamming_patch.script`** takes `local set_mag_data = magazine_binder.set_data`
  at **file scope**, before any `on_game_start` runs, so its writes bypass the patch's
  `set_data` wraps and are never marked dirty. Inert today — `zzzz_arti_jamming_repairs`
  is not installed in this profile, and the file returns early without it — but it is the
  first concrete instance of the failure mode the setter-wrap design has and the polled
  design in `docs/plans/xrr_item_mdata.md` §4.4 does not.
- `mags_patches.script:400` calls `set_data` (the file-scope alias) rather than
  `set_mag_data` for the clone-weapon hand-off; the alias is one the patch wraps, so no
  change.

## 3. New seams, walked the same way as the Redux investigation

Every `alife_create*` / `alife_release*` / `create_ammo` / `ammo_set_count` in the 34 scripts,
against the peer create gate (`alife_simulator_script.cpp:631` — `id_parent == 0`, the local
actor, is exempt) and the release gate (`xrr_entity_release.cpp` `host_owns`):

| Site | On a peer | Verdict |
| --- | --- | --- |
| `mag_pouches.install_pouch` `:157` `alife_release(pouch)`; `remove_pouch` `:116` `alife_create_item(sec, db.actor, {cond})` | own inventory both ways | safe — same class as `refund_ammo` |
| `speed_loaders.install_loader` `:254` / `remove_loader` `:190` | same | safe |
| `speed_loaders` `_G.alife_clone_weapon` wrap and `item_weapon.attach_scope/detach_scope` wraps | migrates its entry to the clone's id | safe; `alife_clone_weapon` itself is the vanilla path our scope sync already handles |
| `mags_patches.script:397` `alife_create_item(old_data.section, parent)` on a base-type mismatch after a clone | parent is the weapon's holder; in the actor it is exempt, in a box it is refused and the magazine is lost | upgrades happen in the actor's inventory; accepted |
| `mags_patches.script:523` bar-arena `alife_create(mag, …, AC_ID)` + `se_save_var(…, "unpatched")` | parent 0 exempt | arena is host-mediated; accepted |
| `magazines_loot.npc_on_death` `:97`, `death_manager.set_weapon_drop_condition` wrap `:113` | `xrr_patch_client:506` replaces `set_weapon_drop_condition` with a NOP at `on_game_start`, after the mod's file-scope wrap, so the peer never runs it | host mints corpse magazines; container snapshot carries them |
| `mags_arti_jamming_patch:28` `alife_create_item(sec, db.actor)` | parent 0 exempt | inert here anyway (§2) |
| `magazines.script` `:306/:388/:769/:806/:856/:881/:985` | unchanged from Redux; the box/corpse cases are the three routed verbs | covered by the existing patch |
| `trader_autoinject:196`, `actor_stash_patch:34/:71` | unchanged | as before |

### 3.1 Two more members of the per-item `m_data` class (issue #42)

| `m_data` key | Keyed by | Value | Written how |
| --- | --- | --- | --- |
| `pouches` | outfit id | `{ section, cond }` | direct table write in `install_pouch`; pruned on unregister |
| `speed_loaders` | weapon id | `{ section, cond, wpn_base }` | direct table write in `install_loader`; hand-carried across the clone id on scope changes and `alife_clone_weapon`; pruned on unregister |

Both alias into `m_data` in `save_state` and back in `load_state`, exactly like the five
rows in the issue. Symptom on a peer: the pouch or loader item was **released** at install
and lives only as this entry, so after a peer reload the outfit comes back without its pouch
(the loadout bonus disappears) and the weapon without its loader — the item is simply gone.
Neither has a setter to wrap; both are direct table writes, which is the case the polled
design handles and a setter-wrap design cannot. Declaring them is two manifest lines once
`xrr_item_mdata` lands; neither needs an apply hook (`update_loadout_slots` re-derives at
`actor_on_first_update`; `adjust_weight` for a loader is cosmetic until the next install).

### 3.2 A general gap this mod makes visible: script-side ammo-box count writes

`CScriptGameObject::AmmoSetCount` (`script_game_object3.cpp:1589`) assigns `m_boxCurr` and
nothing else; `CWeaponAmmo.cpp` has no xrRazom bridge. The only channels that carry a box
count are the reload bridge (`xrr_on_weapon_reload`, for the *current* box only), the drop
bridge (empty husk), and item snapshots. `xrr_player_inventory_tick` is recovery-only, so on a
peer a Lua `ammo_set_count` on its own box is never voiced: the host's PeerDb keeps the old
count, and the **rejoin restore hands the peer the old count back** — duplicated rounds.

Sites in this mod on the peer's own inventory: `fast_load_magazine:858`, `load_magazine:772`,
`chamber_single_round:390`; Dynamic Reload Speeds' `reduce_ammo`; any vanilla-side script
split. This is not Mags-specific — it is the `INV_F_CONDITION` bridge's missing sibling.
Fix shape (structural, own commit): `xrr_on_ammo_count_set(id, count)` from `AmmoSetCount`,
ownership-gated like `xrr_on_item_condition_set`, voicing `MUTATE(COUNT)` peer→host and
`ITEM_STATE(COUNT)` host→peers. Ten lines plus the bridge declaration.

### 3.3 Mod-specific, deferred: routed disassembly hands the attachment to the host

`xrr_net_server.xrr_host_on_container_disassemble` (`:478/:480`) runs
`item_parts.disassembly_weapon/outfit` for a peer's click on a box or corpse item. This mod
wraps both (`speed_loaders:325`, `mag_pouches:204`) to `remove_loader/remove_pouch` first,
which spawn the attachment onto **`db.actor` — the host**. So a peer disassembling a boxed
weapon that carries a speed loader gives the loader to the host. Needs a weapon with a loader
sitting in a container; same class as the Redux corpse-unload spill (`mags_redux.md` §5.1),
different pocket. Remedy when wanted: a two-line wrap in the Mags patch that redirects the
spawn to the item's parent when the parent is not the actor.

### 3.4 Neutral

`mag_bone_hider` (actor's active weapon only, `:176` gate), `mag_reload_speed`,
`scripted_mag_reload_speed_patch` (needs "Scripted Mags", absent), `big_mags_jam`
(wraps `arti_jamming` for the local weapon), `stamina` (worn outfit's power restore),
`dynamic_mag_stat_changer`, `mags_ui_details`, `ish_mag_bars`, `rax_*`, `yyy_mag_sorting`,
`mag_hud`, `magazines_keybinds`, `magazines_loadout_sounds`, `zzz_haru_storage_mags_monkey`
(storage-box filter) — all local UI or local-actor state. The two QAW patches guard on
`haru_quick_action_wheel_mcm` and wrap the same `delay_load_weapon` the earlier note
flagged; nothing in them reaches alife or another machine.

## 4. Classification

- **Container verbs** (crash + duplication): mod-specific, already covered by
  `xrr_patch_mags_redux.script`, which applies to this build unchanged. The patch's own
  `docs/gamma/mods/mags_redux.md` §6 gates are the test list; none has run.
- **Magazine contents, pouches, speed loaders**: one general gap, issue #42. The two new
  keys go on the `xrr_item_mdata` manifest; the Mags patch's mirror half collapses as the
  design already says.
- **Script ammo-box counts**: a general gap not previously recorded (§3.2). Structural fix,
  own commit.
- **Disassembly attachment to the host**: mod-specific, deferred (§3.3).

## 5. Recommendation

Test the existing patch against this build first — it is the one the tester actually runs.
Order of work after that: the §3.2 bridge (small, general, and Mags makes it bite on every
magazine load from loose ammo), then issue #42 with `pouches` and `speed_loaders` added,
then §3.3 if anyone hits it.

Additional gates for this build, on top of `mags_redux.md` §6:

| # | Test | Pass |
| --- | --- | --- |
| R1 | Peer installs a pouch on its outfit and a loader on a shotgun; host saves; party reloads | both still attached after rejoin (fails until #42 lands — records the symptom) |
| R2 | Peer fast-loads a magazine from a 30-round box; host saves; party reloads | the box comes back with the reduced count (fails until §3.2 lands) |
| R3 | Peer drags a loaded magazine onto a weapon inside a corpse | Redux G4b, re-run here because `fast_load_magazine` now holds object refs |
