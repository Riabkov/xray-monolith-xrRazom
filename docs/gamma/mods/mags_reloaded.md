# Mod investigation — GAMMA Mags Reloaded 1.05

Read from `GAMMA.Mags.Reloaded-1.05.zip`, as recommended on the GAMMA
Discord, installed under the GAMMA MO2 root's `mods\` for reading, **not enabled**
in the `G.A.M.M.A` profile. Companion mod investigated alongside it:
[dynamic_reload_speeds.md](dynamic_reload_speeds.md).

Predecessor: [mags_redux.md](mags_redux.md) (Anomaly Magazines Redux); its patch
`xrr_patch_mags_redux.script` covers this build.

## 1. What it is

A fork of Anomaly Magazines Redux with the same script names plus fifteen new files, 335 ltx
files (magazine definitions per caliber, trade presets, pouch and side-saddle items) and the
QAW / bone-hider addons folded in. Of the 19 scripts it shares with the Redux copy read for the
earlier investigation, 13 are byte-identical modulo line endings; the six that differ:

| Script | Real changed lines | What changed |
| --- | --- | --- |
| `magazines.script` | 101 | `mag_reload_speed.set_pending_mag/clear_pending_mag` hooks around reload; `ext_ammo_box` and `fast_load_magazine` hold **object refs** instead of ids (so container items resolve); "active ammo by mag" fill-mode option; mag blacklist per weapon |
| `magazine_binder.script` | 82 | loadout bonus providers (for pouches), `get_mags_for_weapon`, blacklist, `get_magazine_caliber` logs instead of erroring, `type_correction` made public |
| `mags_patches.script` | 103 | tooltip rewrite + jam-chance line, bone-hider calls in the four reload paths, different bar-arena magazine sets, `set_data` used directly in the clone-weapon hand-off |
| `magazines_loot.script` | 50 | the trader restock block is **removed** (trade ltx presets replace it) |
| `actor_stash_patch.script` | 5 | medical items allowed in the backpack stash; map spot `treasure_player` |
| `magazines_mcm.script` | 6 | two new options |

Gone: `ammo_check_mcm.script`, `ui_encyclopedia_autoinject.script`. New: `big_mags_jam`,
`dynamic_mag_stat_changer`, `mag_bone_hider`, `mag_pouches`, `mag_reload_speed`,
`magazines_loadout_sounds`, `mags_arti_jamming_patch`, `mags_bone_hider_qaw_patch`,
`mags_ui_details`, `qaw_mags_ammo_display_patch`, `scripted_mag_reload_speed_patch`,
`speed_loaders`, `stamina`, `zzz_haru_storage_mags_monkey`, and a stray
`_codex_backups/speed_loaders_before_….script`. The stray file is inert: `axr_main` sweeps
`$game_scripts$` with `FS_RootOnly` (repo-root `axr_main.script`, and GAMMA's
Tactical Compass override keeps the flag), so a subfolder script is never compiled.

**The tester's crash is this build.** The peer log in the Redux investigation names
`magazines.script:510`; the unguarded `return se_mag.id` in `eject_magazine` sits three lines
earlier in the Redux copy, and is **the logged line here**. The reporting tester runs Mags Reloaded or this exact revision.

## 2. `xrr_patch_mags_redux.script` against this build

Every symbol the patch captures, wraps or re-registers exists here with the same signature:

| Patch dependency | Note |
| --- | --- |
| `magazines.eject_magazine(weapon)` / `check_eject_magazine(weapon, bag, mode)` | present; the unguarded `return se_mag.id` is the crash |
| `custom_functor_autoinject.add_functor("mags_load", …)` | present, file identical; functor re-registration unchanged |
| `mags_patches.eject` / `.set_data` (file-scope aliases by value) | present |
| `magazines.func_unload_ammo` / `fast_unload_magazine` | present; same box-vs-corpse branch |
| `magazines.fast_load_magazine(magazine, box, load_one)` | present; now iterates **object refs**; `host_drag` already passes objects |
| `magazines.on_item_drag_dropped(item, weapon, from, to)` | present; same slot-pair dispatch; registered callback, re-asserted per `on_game_start` as before |
| `magazines.action_in_progress` / `set_mag_data` alias | present |
| `magazine_binder.set_data/get_data/is_magazine/get_magazine_caliber` | present; `set_data` still re-aliases `carried_mags` |
| `magazines_loot.set_data` | present |
| `ammo_check_mcm.set_data` | absent; the patch guards `if ammo_check_mcm` |

So the patch installs unchanged. Two things it does *not* cover in this build:

- **`mags_arti_jamming_patch.script`** takes `local set_mag_data = magazine_binder.set_data`
  at **file scope**, before any `on_game_start` runs, so its writes bypass the patch's
  `set_data` wraps and are never marked dirty. Inert today — `zzzz_arti_jamming_repairs`
  is not installed in this profile, and the file returns early without it — but it is the
  first concrete instance of the failure mode the setter-wrap design has and the poll in
  [item_sync.md](../../guides/item_sync.md#lua-item-data-se-data-and-m_data-riders) does not.
- `mags_patches.script` calls `set_data` (the file-scope alias) rather than
  `set_mag_data` for the clone-weapon hand-off; the alias is one the patch wraps, so no
  change.

## 3. New seams, walked the same way as the Redux investigation

Every `alife_create*` / `alife_release*` / `create_ammo` / `ammo_set_count` in the 34 scripts,
against the peer create gate (`xrr_gated_spawn_item2` in `alife_simulator_script.cpp`: `id_parent == 0`, the local
actor, is exempt) and the release gate (`xrr_entity_release.cpp` `host_owns`):

| Site | On a peer | Result |
| --- | --- | --- |
| `mag_pouches.install_pouch` `alife_release(pouch)`; `remove_pouch` `alife_create_item(sec, db.actor, {cond})` | own inventory both ways | works (own inventory); same class as `refund_ammo` |
| `speed_loaders.install_loader` / `remove_loader` | same | works (own inventory) |
| `speed_loaders` `_G.alife_clone_weapon` wrap and `item_weapon.attach_scope/detach_scope` wraps | migrates its entry to the clone's id | as before; `alife_clone_weapon` itself is the vanilla path our scope sync already handles |
| `mags_patches.script` `alife_create_item(old_data.section, parent)` on a base-type mismatch after a clone | parent is the weapon's holder; in the actor it is exempt, in a box it is refused and the magazine is lost | upgrades happen in the actor's inventory; accepted |
| `mags_patches.script` bar-arena `alife_create(mag, …, AC_ID)` + `se_save_var(…, "unpatched")` | parent 0 exempt | arena is host-mediated; accepted |
| `magazines_loot.npc_on_death`, `death_manager.set_weapon_drop_condition` wrap | `xrr_patch_client.apply()` replaces `set_weapon_drop_condition` with a NOP at `on_game_start`, after the mod's file-scope wrap, so the peer never runs it | host mints corpse magazines; container snapshot carries them |
| `mags_arti_jamming_patch` `alife_create_item(sec, db.actor)` | parent 0 exempt | inert here anyway (§2) |
| the remaining `magazines.script` create/release sites | unchanged from Redux; the box/corpse cases are the three routed verbs | covered by the existing patch |
| `trader_autoinject`, `actor_stash_patch` | unchanged | as before |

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
design handles and a setter-wrap design cannot. Both are declared built-ins of
`xrr_item_mdata.script` (`declare_builtins`, presence-gated); not run in-game †; neither needs an apply hook (`update_loadout_slots` re-derives at
`actor_on_first_update`; `adjust_weight` for a loader is cosmetic until the next install).

### 3.2 A general gap this mod makes visible: script-side ammo-box count writes

`CScriptGameObject::AmmoSetCount` (`script_game_object3.cpp`) refuses a peer's write to a
host-owned box (`xrr_script_ammo_write_refused`), sets `m_boxCurr`, and calls
`xrr_on_item_ammo_set`. That hook used to act on the host only, so a peer's Lua `ammo_set_count`
on its own box was never voiced: the host's PeerDb kept the old count, and the rejoin restore
handed the peer the old count back — duplicated rounds.

Sites in this mod on the peer's own inventory: `fast_load_magazine`, `load_magazine`,
`chamber_single_round`; Dynamic Reload Speeds' `reduce_ammo`; any vanilla-side script
split. This is not Mags-specific — it is the `INV_F_CONDITION` bridge's sibling.
**Both halves exist now** (`net/xrr_item_intent_send.cpp`). The host broadcasts the count of an item in
a container, an NPC's ruck or the world. A peer sends the count of its own box as an `ITEM_INTENT`
MUTATE, which updates PeerDb and the avatar's copy, zero included: a box that a script empties and
keeps stays empty on the host (`XrrItemSnapshot::apply_to`). `peer_script_rounds.lua` covers the live
copy. A peer rejoin after a Mags fast-load is not run in-game †.

### 3.3 Mod-specific, deferred: routed disassembly hands the attachment to the host

`xrr_net_server.xrr_host_on_container_disassemble` runs
`item_parts.disassembly_weapon/outfit` for a peer's click on a box or corpse item. This mod
wraps both (`speed_loaders`, `mag_pouches`) to `remove_loader/remove_pouch` first,
which spawn the attachment onto **`db.actor` — the host**. So a peer disassembling a boxed
weapon that carries a speed loader gives the loader to the host. Needs a weapon with a loader
sitting in a container; same class as the Redux corpse-unload spill ([mags_redux.md](mags_redux.md) §5.1),
different pocket. Remedy when wanted: a two-line wrap in the Mags patch that redirects the
spawn to the item's parent when the parent is not the actor.

### 3.4 Neutral

`mag_bone_hider` (actor's active weapon only), `mag_reload_speed`,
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
  [mags_redux.md](mags_redux.md) §6 gates are the test list; none has run.
- **Magazine contents, pouches, speed loaders**: carried by the per-item m_data carrier
  (`mags_storage` declared by the patch; `pouches` and `speed_loaders` built-ins).
- **Script ammo-box counts**: general, built: the host voices container, ruck and world items, a peer
  its own boxes (`xrr_on_item_ammo_set`, §3.2).
- **Disassembly attachment to the host**: mod-specific, deferred (§3.3).

## 5. Recommendation

Test the existing patch against this build first — it is the one the tester actually runs.
Then R2, the rejoin check of §3.2, and §3.3 if anyone hits it.

Additional gates for this build, on top of [mags_redux.md](mags_redux.md) §6:

| # | Test | Pass |
| --- | --- | --- |
| R1 | Peer installs a pouch on its outfit and a loader on a shotgun; host saves; party reloads | both still attached after rejoin † |
| R2 | Peer fast-loads a magazine from a 30-round box; host saves; party reloads | the box comes back with the reduced count † |
| R3 | Peer drags a loaded magazine onto a weapon inside a corpse | Redux G4b, re-run here because `fast_load_magazine` now holds object refs |
