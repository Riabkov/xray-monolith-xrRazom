# GAMMA 0.9.5.1 — co-op triage of the dev2 update

What GAMMA 0.9.5.1 (the `dev2` branch of `Grokitach/Stalker_GAMMA`, patch notes in its
`Patchnotes.md`) changes for xrRazom, read against 0.9.5 (`main`), which xrRazom was built
against. Every script was resolved to the copy MO2 actually loads, by `dev2`'s
`modpack_data/modlist.txt` order. The triage itself was static reading; patches marked † were
not exercised in a 0.9.5.1 play session. The Patch column names what xrRazom does; each patch is
inert or unchanged in behaviour on 0.9.5.

## Engine

GAMMA ships Demonized's `MT-TEST_2026.11.27` exes, the release `develop-mt` already merged.
Its `modpack_patches/appdata/user.ltx` now sets `scheduler_batch_size 512`; the engine
default (`xrSheduler.cpp`, `SchedulerBatchSize`) is 256. Only new installs pick it up.

## Breaks an existing fix

| Addon · file · function | What changed | Co-op consequence | Patch |
|---|---|---|---|
| Jack Harris's Anti Lag · `TB_Coordinate_Based_Safe_Zones` · `addsafeicons` | Loops over the `active_cube_ids` list instead of scanning objects by section; the list is filled only by `add_tiny_cubes_to_world` or `load_state` | `xrr_patch_peer_world_init` NOPs `add_tiny_cubes_to_world` on the peer, and the peer never loads the host's m_data, so its list stays empty; `iconsplaced` then latches true. Peers get no safe-zone map icons during emissions and psi-storms. The row's comment ("finds the host's cubes by section") no longer holds | `mod_patches/xrr_patch_tb_safe_zones`: on the peer, `addsafeicons` is wrapped; it collects the host's `tb_tiny_cube` ids from the peer's a-life, sets them into the `active_cube_ids` upvalue, and skips the call (so `iconsplaced` stays false) until two scans in a row find the same non-zero count, since the rows arrive over several frames. The settled list is reused, without a rescan, while every id in it is still a cube. The NOP rows stay. Installs nothing where the upvalue is absent (0.9.5) † |
| G.A.M.M.A. AI Rework · `ph_minigun` (new override of vanilla) · `find_valid_target` | Targets are picked from `db.actor` plus `db.storage` entries passing `id ~= 0 and (IsStalker(obj) or IsMonster(obj))`, outside any identity swap | An avatar fails `IsStalker`, so a turret never targets a peer and never ejects its gunner for one. `xrr_patch_common` `patch_minigun_avatar_target` still installs (the `target:id() ~= AC_ID` branch of `fast_update` is unchanged) but is never reached | `patch_minigun_avatar_target` also replaces `action_mgun:update`'s `find_valid_target` upvalue with a call under the `IsStalker` class swap while peers exist, so the update's condlists keep the plain `IsStalker`. Vanilla 0.9.5's `ph_minigun` has no such upvalue, so nothing extra installs and nothing is logged † |

## New gaps

| Addon · file · function | What changed | Co-op consequence | Patch |
|---|---|---|---|
| Anti Lag · `zatura_autostack` · `autostack_playerinv` | Runs while `335- Auto-Stacking Items` is disabled (Anti Lag registers its own `GUI_on_show`), and also merges stacks in the open box, corpse or trader (`partner:iterate_inventory_box`), then `alife_release` of the donor | On a peer, the receiver's `set_remaining_uses` changes only the local copy (no peer-chain window) and the donor's release is refused. Once the peer takes the inflated item, its next use reports the inflated count to the host as its own item: uses are duplicated † | `mod_patches/xrr_patch_zatura_autostack`: on the peer, `autostack_playerinv` runs with `UIInventory.GetPartner` returning nil, so only the actor's inventory stacks, as 335 did † |
| Oleh's Tasks Crash Fixes · `tasks_measure` · `measure_task` | The ambush block (`spawn_squad_dynamic`, `_measurment_enemy` info) is commented out: "allegedly can spawn mutants inside safe zones" | `xrr_patch_quests` `measure_arm_peer_ambush` still spawns it when a peer reaches the target, so only peer-led measurements get mutants | `apply` probes the compiled `measure_task` once for the ambush's constant and arms the peer ambush only when present; logs `measure_task ambush present` / `absent` † |
| Blobs Zaton SIN Defence · `tasks_zaton_sin_defence` · status functor | Starts within 15 m and fails beyond 200 m of `db.actor` (in a wave and between waves) | The host judges only its own actor, so a peer cannot start or hold the defence. Its peer-side spawns are already refused | `xrr_rewrites/xrr_zaton_sin_defence.ltx`: the three tests read `XrrPlayers():NearestPlayerDistSqr` (`XrrAnyPlayerWithin` takes an object, these have a vector); each `from_N` matches once in the dev2 copy, and the module is absent on 0.9.5 † |
| G.A.M.M.A. Economy · `death_manager` · `try_spawn_ubgl_ammo` (new) | `create_release_item` now calls it; it does `alife_create_item(section, npc)` | `create_release_item` stays live on the peer; the create into a mirror corpse is refused, so only log noise | `xrr_patch_client` row `{ death_manager, "try_spawn_ubgl_ammo", NOP }`; on 0.9.5 it only adds an unused field † |
| 265- NPCs Die in Emissions for Real (re-enabled; now the live `surge_manager`) · `CSurgeManager.explode` / `turn_to_zombie` | The squad requirement is gone; `explode` without a squad always ends in a raw `alife():release(se_obj)` | None found. For an online object the Lua `release` (`CALifeSimulator__release`) sends the same `GE_DESTROY` as `xrr_release_entity`, and peers get `ENTITY_RELEASED` through `xrr_on_alife_entity_release`. Only the release mark is missing, so the host also sends one redundant `ITEM_REMOVE` per carried item. Routing through `alife_release` would change the mod: a squadless NPC would survive | None. The `alife_release` comment in `xrr_core` and the `lua_api.md` warning describe the wrong mechanism |

## Harmless, no action

- **`[schemes_ai_gamma]` in `xrr_rewrites/xrr_gamma_ai.ltx` misses on 0.9.5.1** and logs one
  INSTALL FAILED per load. Nothing is lost: `npc_on_hit_callback` no longer tests the
  attacker, `verification_npc` has no reader, and `scheme_camper` / `scheme_cover` are
  `return false` stubs. Keep the row while 0.9.5 is supported. Until then
  `xrr_patch_ai_rework.wrap_selector` wraps the stubs (three parameters, so the
  `nparams == 0` stub test misses them) at the cost of a swap and a `pcall` per condlist call.
- **AI Rework, other files:** the `[xr_danger]` rewrite still matches and means the same.
  `xr_combat_camper`, `tactical_behavior`, `kill_wounded_aim`, `wounded_getup`,
  `animpoint_into_anchor`, `xr_companion` and `xr_eat_medkit` add no player-only test that
  matters for peers; the tactical code uses `npc:best_enemy()`.
- **Anti Lag replacements:** `drx_da_main` (all `PEER_NOP` names still exist), `night_mutants`
  (bare-name calls still reach our wraps), `gameplay_silent_kills_option_cache` (sorts before
  `xrr_patch_silent_kills`), `model_dropper_registry_walk` (peer releases refused, as with the
  old scan), `nta_utils_sim_stalkers`, `new_tasks_addon_tasks_utils`, `emission_guard_patch`,
  `tasks_assault`, and the actor-local scripts.
- **Disable Bounty Squads** overrides `sim_squad_bounty`; our four `xrr_patch_client` rows still
  apply and are needed if the addon is switched off.
- **`axr_main.callback_set`** gained callback-ordering arguments; the `xrr_callbacks` wrap
  already passes them through.
- **`treasure_manager`** (Rare Stashes Balance): the scan became `iterate_objects`; our NOPs hold.
- **`death_manager`** `keep_item` / `try_spawn_ammo` / `set_weapon_drop_condition`: changed,
  still covered by the peer rows.
- **Better Knife Skinning** creates through the global `alife_create_item`, which we route.
- **Spawn Overlays, HUBs Tweaks:** config only.
- **Dynamic Despawner (re-enabled):** structurally fine; as gameplay, NPCs near a peer can be
  despawned by the host.
- **Craft From Stashes 1.0.4** (now shipped by GAMMA with patches) creates and releases items
  the way the vanilla workshop does; worth a re-test, no known gap.
- **Cooking Overhaul `bind_campfire.net_spawn`:** a campfire the host put out can come online lit
  on the peer (the flag is host m_data). Minor visual divergence.
- **External mods already in the list:** no version or md5 bump.

## External mods

0.9.5.1 adds seven external mods at the top of the list (priority 500 down to 494). Five were
read from their downloaded archives; none is in GAMMA's repo.

| Mod (archive) | What it does | Co-op verdict |
|---|---|---|
| Prone Fix - Dorns (`Dorns_Prone_Fix.0.1.18`) | `dorn_prone_fix_main`: on `actor_on_update`, when the camera sits at prone height, `db.actor:play_cycle("dorn_prone")` every frame, hides thigh and upper-arm bones, toggles `blend_move_anims`; `actor_on_before_hit` multiplies damage taken while prone. Ships `meshes\actors\stalker_smart_cover_animation.omf` with `dorn_prone` added | **Conflicts with the xrMPE add-on.** That OMF is the same file xAGNA ships as "xrRazom xrMPE Animations", which `Set-XrrModlist` places right below the co-op mod, above Prone Fix. With the add-on on, `dorn_prone` is missing and going prone is a FATAL: `CScriptGameObject::play_cycle` calls `ID_Cycle`, whose `motion_ID.valid()` assert fires before its own "has not cycle" log, and Prone Fix's `pcall` cannot catch it. The add-on's OMF is vanilla's poses with 21 reworked `lead_1_*` clips and 2 new names. Prone Fix's is not an add-only patch: it carries RemadeAnimations' 544 names plus `dorn_prone`, but every clip is re-exported (frame counts 1–3 % shorter) and about 260 of RemadeAnimations' reworked poses are back to vanilla's, so on stock GAMMA it already hides most of RemadeAnimations' smart-cover work, and the add-on winning over it changes little beyond `lead_1`. Fixed by the add-on's GAMMA overlay: `meshes\actors\modded_stalker_animations\xrr_dorn_prone.omf` carries `dorn_prone` alone, extracted from Prone Fix's OMF, and the engine loads that folder into every `stalker_animation` visual next to whichever smart-cover bank wins; going prone no longer crashes. With the add-on off, Prone Fix's OMF drops xAGNA's `loophole_animpoint_sit_mechanic_visual` and `loophole_animpoint_stay_lean_on_bar_visual`. Avatars never show prone either way: the actor's `play_cycle` is not replicated (`xrr_send_npc_script_anim` is stalker-only), so other players see a crouch |
| Pathfinder Clash Routing and A-life Pathing Manager (`Pathfinder_CRAP_v1.0`, `clash_manager_mcm`) | Every 2 s on `actor_on_update`, picks two hostile squads (or a mutant pack near a stalker squad) on the current level, sets `always_online`, `scripted_target` and the target smart, then restores them when one side dies or leaves. State is in the actor's pstor | Host: works as solo; companion squads are excluded through `axr_companions.companion_squads`, which the host fills for every player's companions. Peer: the sweep also runs over the peer's squad rows and writes their target fields; the rows are pinned and smarts are passive, so no effect is expected, but `assign_target_smart_terrain` on a peer row is unread †. Fix shape if it misbehaves: a peer mute of `check_clash_conditions` / `actor_first_update` |
| UI Fixes (`UI_Fixes_v0.65`, `ui_fixes`, `bed_bugs`) | `ui_fixes`: closes stale cooking, workshop and ammo-wheel GUIs on Esc or dialog open, sets the numpad's owner, Enter / Space loot-all in `UIMutantLoot`. `bed_bugs`: a "sleep here" prompt in sleep zones that calls `ui_sleep_dialog.sleep()`, and blanks the zone's `db.storage` scheme while the actor is inside | No conflict found. Its `UIMutantLoot.Loot` wrap is installed at `on_game_load`, outside `xrr_loot_gesture`'s, and its extra `Close` raises `GUI_on_hide`, which sends the terminal edge. The workshop peer chain is synchronous (`xrr_patch_workshop.run_peer_chain`), so an Esc close cannot cut a request. Sleep goes through the wrapped `UISleep` |
| Smart Melee Targeting (`Smart_Melee_Targetingv1`, `melee_hits_fix`) | On `actor_on_weapon_before_fire` with a knife, ray-casts a cone and turns the actor toward the nearest living stalker or monster | Actor-local. Avatars fail `IsStalker`, so the knife never snaps toward another player; peer mirrors pass, so it works against NPCs on a peer |
| Better Upgrade Tooltips (`better_upgrade_tooltips_verdatim_v1.1.1`) | Replaces `inventory_upgrades.property_functor_a/b/c` and `utils_ui.parse_list`, wraps `utils_ui.UIInfoUpgr.Update` / `InitControls`, `ui_workshop.UIWorkshopUpgrade.On_CC_Mouse1`, `ui_itm_details.UIItemSheet.Reset`; two `mod_*` ltx files | UI only. Its wraps are taken at file load, so `xrr_patch_currency`'s `UIInfoUpgr.Update` wrap sits outside and composes; nothing of ours touches the property functors. Its `mod_system_` ltx enters the config fingerprint, so host and peers need it alike |

Not downloaded, so not read: Drop Disassemble On Press, Weapon Armor Trading Fix.

## Not covered

- Rewrites whose live file comes from an external archive: `xrr_nta.ltx`
  `[tasks_vengence_amplified]` (misses GAMMA's own `Pre-0.9.3.1 Saves Fix` copy on both
  branches) and `xrr_silent_kills.ltx`.
- "Fix stashes spawned onto recycled object IDs": no script in GAMMA's repo carries it.
- Changed scripts not read in full: `game_setup`, `sim_squad_scripted`, `tasks_fetch`,
  `xr_effects`, `dialogs`, `ui_options`, `ui_mm_faction_select`, `axr_companions` (its wrapped
  `transfer_item`, `is_overweight`, `OnItemAfterMove` changed: companion weight rework),
  `grok_artefact_despawner`, `idiots_surge_covers`, `safespawn`.
- What calls `xr_eat_medkit.npc_update`; on a peer its `alife_release_id` would be a peer world
  write.
- The turret configs GAMMA changed for Cordon, Great Swamps, Rostok Zastava and Limansk Hospital.
