# xrRazom hook surface

Where xrRazom's Lua and configs touch vanilla and mod scripts, ordered by how a colliding mod would
fail. It is step 1 of the [mod triage](../../CONTRIBUTING.md#mod-compatibility): before
classifying a mod problem, check whether the mod replaces, wraps or rewrites something listed here.

The tables name the wraps where a collision is likely (a module GAMMA replaces, a chain, a global, a
loop) rather than all of the 400-odd sites; they are read from the tree, and when they disagree with
it, the tree wins. To list every wrap site:

```
grep -rnE '^\s*[A-Za-z_][A-Za-z_0-9.:]*\s*=\s*function|local\s+_?orig[A-Za-z_0-9]*\s*=\s*[A-Za-z_][A-Za-z_0-9.]*' xrRazom/gamedata/scripts
```

That grep misses the loop-installed wraps ([below](#loop-installed-wraps)), `UnregisterScriptCallback`
swaps and `debug.setupvalue` writes; search for those separately.

## Collision model

Four failure modes, most severe first:

1. **Full-file override collision.** Two layers ship the same `.script` filename and only the
   highest-priority one loads. The loser's code vanishes without an error. xrRazom deploys as the
   top-priority MO2 mod, so it wins every such fight ([install](../guides/hosting_guide.md#with-mod-organizer-2-and-gamma)), and it
   ships no vanilla-named script ([below](#whole-file-overrides)).
2. **Wrap target drift.** xrRazom wraps `module.fn` at runtime. A mod that replaces the module file
   with one where `fn` is renamed, re-signatured or means something else makes the wrap error at load
   (`nil` target) or wrap the wrong logic. A mod that *also* wraps `fn` chains with us, unless it
   overwrites without calling the original or the order matters.
3. **Rewrite text drift.** A load-time source rewrite (`configs/xrr_rewrites/`) whose `from` text a
   mod update changed loads the whole file untouched and logs `[xrRazom][rewrite] INSTALL FAILED`
   ([below](#load-time-source-rewrites)).
4. **Additive callbacks.** `RegisterScriptCallback` is multi-subscriber, so another mod on the same
   callback is normal. The risk is only semantic: a mod raising a callback where vanilla would not.

### Capture timing audit

Failure mode 2 has a load-order half. `axr_main.on_game_start` first loads every script (each file's
column-0 code runs), then calls every `on_game_start` in name order. A capture at file scope binds
before a later-sorting mod's file-scope replacement of the same function; the rule is to capture
inside `apply()` / `on_game_start`
([lua-script-env.md](../engine/lua-script-env.md#monkey-patching-and-capture-timing)).

File-scope captures in the tree:

| File | Targets | Why file scope |
| --- | --- | --- |
| `xrr_callbacks` | `axr_main.callback_set` / `callback_unset` | must precede every registrant |
| `mod_patches/xrr_patch_guitar_anim` | `guitar_anim.play_guitar`, `harmonica_anim.play_harmonica` | ahead of mods capturing them in their own `on_game_start` |
| `mod_patches/xrr_patch_autolooter`, `_gso` | `z_auto_looter.handle_delete`, `grok_stashes_on_corpses.npc_on_use` | the mod registers the function by name in its `on_game_start` |
| `mod_patches/xrr_patch_wpo` | `zzzz_arti_jamming_repairs.act_fieldstrip`, `arti_jamming.try_replace_part` | `tpa_patch_repairs` copies `act_fieldstrip` in an `on_game_start` that runs before ours |
| `mod_patches/xrr_patch_quest_drx` | five `dialogs.drx_sl_*`, `xr_effects.drx_sl_meet_random_honcho`, `drx_sl_decrease_sl_tasks_count` | `xrr_patch_client.apply()` NOPs `dialogs.drx_sl_give_sl_task` on the peer first; the reason covers that one function only |
| `xrr_patch_anomalies` | `bind_anomaly_zone.anomaly_zone_binder.net_spawn` | none stated |
| `xrr_patch_difficulty` | `game_difficulties.set_game_factor`, `set_eco_factor` | none stated |
| `xrr_patch_pda` | `pda.calculate_rankings` and six `pda.coc_rankings_*` | none stated |
| `modxml_xrr_mcm_authority`, `modxml_xrr_options` | the `axr_main.config` instance, `ui_options.*` | run at DXML gather, before `on_game_start` |

No GAMMA script reassigns any of these targets (checked for both `x.y = …` and `function x.y(…)` in
the resolved peer install), so none is exposed today. The repo-root `aaaa_script_fixes_mp.script`
redefines `pda.calculate_rankings` at file scope, but it loads first by name, so `xrr_patch_pda`
captures that copy. A file-scope capture with no stated reason moves into `apply()` the first time a
mod reassigns its target. The one real exposure a sweep found
was `task_manager.task_callback` in `xrr_patch_quests` against Fair Autocomplete Tasks
([mods/fair_autocomplete_tasks.md](mods/fair_autocomplete_tasks.md)); it now captures inside
`apply()`, behind an `_installed` guard.

- **Grep shapes a first sweep misses.** `^local X = mod.fn$` finds only some captures. Also search
  for `local X = mod and mod.fn`, captures inside a top-level `if` block, captures split across two
  lines, and captures inside `apply()`.
- **Guard the installs, not the whole `apply()`.** An `apply()` that also does per-load work
  (`xrr_patch_quests` runs `axr_task_manager.generate_cache()` on the peer every load) keeps that work
  above its `_installed` guard; only the captures and installs sit below it. Check an `apply()` for
  `RegisterScriptCallback`, `xrr_register_cleanup` and `_G.x = {}` resets before guarding it; they
  belong above the guard. The guard matters only under `-keep_lua`
  ([lua-script-env.md](../engine/lua-script-env.md#the-script-vm-and-its-lifetime)).
- **Refuted, do not re-flag.** `z_surge_crow_killer_fix.script` patches only `kill_crows_at_pos`,
  not `CSurgeManager.start`. Every `z_taskboard_overrides.script` installs its
  `mob_trade.GetTalkingNpc` wrap from `on_game_load`, after our `apply()`; our `GetTalkingNpc` and
  `get_speaker` wraps chain with it †.
- **Empty stubs.** Only Serious Workshop optimization's `ui_workshop.script` ships `--MONKEY PATCHED`
  empty bodies. Don't test for stubs by grepping that comment: read the winning body in the
  flattened peer install's `gamedata\scripts\` (`$XrrGammaPeerRoot`), which is the resolved MO2 merge.

## Session gating contract

Every patch decides twice: whether to install, and whether to act. Which predicate is legal depends
on which question it answers.

| Predicate | True at `on_game_start`? | Use for |
| --- | --- | --- |
| `XrrPeering` (`XrrOwnsWorld` is its negation) | yes on a peer, which connected at the main menu | install-time peer gates: a peer VM stays a peer VM until it unloads |
| `XrrIsConnected()` | yes on a peer | call-time "can a request reach the host" |
| `XrrHosting` | **no on the world entry the host loads into** | call time only |
| `XrrWillHost()` | yes (`XrrNet():WillHost()`: listening, or a host session intended) | install-time host gates |

`XrrHosting` reads the listen socket, which `XrrNetManager::maybe_host_auto_start` opens off the
engine tick once the level is ready, never before `on_game_start`. The script VM is rebuilt on every
world entry while the socket outlives a level change, so an install-time
`if not XrrHosting then return end` skips the first entry and installs on later ones. After a host
drop, `XrrPeering` stays true until the world unloads, while `XrrIsConnected()` is false at once †.

**Gate host behaviour at call time** where possible, inside the wrapper: it leaves the mod's callback
registration and dispatch order alone. `xrr_wrap_host` and `xrr_wrap_session` (`xrr_core.script`)
are that wrapper. **Install peer behaviour** under `if XrrPeering then` at `on_game_start`, with no
call-time test. Use `XrrWillHost()` for host installs that cannot be gated per call. The full
table of predicates is in the [modding guide](../guides/modding_guide.md#2-which-machine-am-i-on).

## Session level

- **Engine.** xrRazom is a fork of the Anomaly Modded Exes, and DLTX and DXML are present
  ([README-modded-exes.md](../../README-modded-exes.md), [DXML.md](../DXML.md)). No
  `get_modded_exes_version()` gate in the GAMMA profile asks for a newer base than the fork's.
- **Modded Exes companion layer.** The repo-root `gamedata/scripts/` ships five vanilla-named
  scripts (`axr_main`, `bind_monster`, `item_weapon`, `sim_squad_scripted`, `xr_weapon_jam`). They
  are upstream's, not xrRazom's; `xrr_patch_client` wraps the `sim_squad_scripted` and
  `bind_monster` classes they define. They always ship loose, so under MO2 a mod copy of one of them
  wins ([CONTRIBUTING.md](../../CONTRIBUTING.md#scripts-and-configs)). G.A.M.M.A. ZCP 1.4 Balanced
  Spawns ships its own `sim_squad_scripted.script`.
- **Config fingerprint.** HELLO carries a CRC over the merged `pSettings` plus the `xrr_rewrites`
  files (`xrr_local_config_fingerprint`, `net/xrr_net_handshake.cpp`); the host rejects a mismatch
  unless `xrr_skip_mod_check` is on ([glossary](../glossary.md)). Both machines therefore need the
  same GAMMA version, add-on selection and MO2 order. GAMMA's runtime-written ltx files
  (`ini_file_ex:save()` users) sit outside the `system.ltx` include tree, so two identical installs
  produce the same fingerprint.

## Whole-file overrides

xrRazom ships no script with a vanilla filename. What is left of this class:

- **Main menu.** The Host/Join UI is injected, not overridden: `modxml_xrr_main_menu` adds the
  Connect button to `ui_mm_main.xml` / `ui_mm_main_16.xml` through DXML, and
  `xrr_menu.install_methods` patches the `ui_main_menu.main_menu` class at `main_menu_on_init`,
  whichever `ui_main_menu.script` won (MCM's under GAMMA) ([ui.md](../engine/ui.md)).
- **`ea_prefetcher.script`** replaces FDDA's file of that name with an empty `on_game_start`, so
  FDDA's HUD warm-up never runs; it is inert without FDDA.
- **`modxml_*.script`** is load-bearing by name: `dxml_core.script` globs it. The four are the main
  menu, the map spots (`map_spots*.xml`), the options page and keybinds, and the MCM authority
  (an `axr_main.config` wrap, no XML).
- **Config shadows:** `configs/text/{eng,rus}/st_items_money.xml` replace the vanilla tables. The
  `mod_system_xrr_*.ltx` files and `plugins/mod_encyclopedia_interactivity_xrr_powered_exos.ltx` are
  DLTX, additive.

## Load-time source rewrites

`configs/xrr_rewrites/*.ltx` edits a script's source text as it loads (`core/xrr_script_rewrite.cpp`;
[lua-script-env.md](../engine/lua-script-env.md#rewriting-a-script-at-load),
[modding guide §4.5](../guides/modding_guide.md#45-when-the-mod-compares-against-a-literal-0-xrr_rewrites)).
Each `from` must occur exactly once or the file loads untouched. A mod update that touches a
rewritten line therefore turns the fix off; the `INSTALL FAILED` log line is the canary.

| File | Rewrites | What changes |
| --- | --- | --- |
| `xrr_gamma_ai.ltx` | `xr_danger`, `schemes_ai_gamma`, `visual_memory_manager` (290- Atmospherics' copy) | AI Rework's literal-actor tests become `XrrIsPlayerId`; vision memory is keyed per (NPC, shooter) when peers are present |
| `xrr_nta.ltx` | `tasks_brain_game`, `tasks_gambling_with_life`, `tasks_vengence_amplified` | the killer test credits any player |
| `xrr_silent_kills.ltx` | `stealth_kill_detection`, `gameplay_silent_kills` | the player tests accept a peer |
| `xrr_trader_autoinject.ltx` | `trader_autoinject` | the 20 m `db.actor` check becomes `XrrAnyPlayerWithin` |
| `xrr_useful_idiots.ltx` | `illish.patches.xr_danger`, `illish.patches.xr_combat_ignore` | the mod's `id() == 0` tests become `XrrIsPlayerId` |
| `xrr_zaton_sin_defence.ltx` | `tasks_zaton_sin_defence` (Blobs Zaton SIN Defence, from 0.9.5.1) | the defence's start (15 m) and fail (200 m) distances use the nearest alive player, not `db.actor` † |

Five unlocalizers (`configs/unlocalizers/unlocalizer_xrr_*.ltx`) turn file locals of `game_setup`,
`bind_item`, `zz_glowstick_mcm`, `placeable_radio`, `ui_pda_radio_tab` and `release_item_manager`
into module fields, so the same text-drift risk applies.

## Wraps where GAMMA replaces the module

A wrapped vanilla module that a GAMMA mod replaces wholesale is where failure mode 2 can bite; a
mod update that renames the function breaks the wrap. These are the modules both xrRazom wraps and
an enabled mod of the `G.A.M.M.A` profile replaces:

| Module | Replaced by (enabled mods) | Wrapped by |
| --- | --- | --- |
| `ui_inventory` | G.A.M.M.A. Accurate Defense Values, G.A.M.M.A. UI, 166-/167- New sorting tabs | `xrr_patch_currency`, `_inventory`, `mod_patches/_anomalous_stash` |
| `item_radio` | 154-, 254-, 416-, 417- (RF family; 417's copy wins) | `xrr_patch_radio` |
| `visual_memory_manager` | 45- Stealth Overhaul, G.A.M.M.A. Stealth Crash Fix, 290- Atmospherics | `mod_patches/xrr_patch_stealth` (upvalue swaps), `xrr_gamma_ai.ltx` |
| `ui_mutant_loot` | 196- DLTX Minimodpack, G.A.M.M.A. Economy, G_FLAT's Hunting Kit Rework | `xrr_patch_client`, `xrr_net_server`, `xrr_loot_gesture` |
| `treasure_manager` | 60-/62- Stash Overhaul, G.A.M.M.A. Rare Stashes Balance | `xrr_patch_client` |
| `death_manager` | 152- Configurable loot condition, 311- NPC Stop Looting, G.A.M.M.A. Economy | `xrr_patch_common`, `_client`, `mod_patches/_skills` |
| `itms_manager` | 184- Body Health System, G.A.M.M.A. Starter items, Wildkins's Ammo Parts | `xrr_patch_activatables`, `_client`, `mod_patches/_oleh_misc_sounds` |
| `tasks_guide` | 128- Guide Tasks Fix, 463- Tasks QoL Pack, Scrunkly's Collection | `xrr_patch_client`, `_companions` |
| `gameplay_disguise` | 123- Modular Tweaks, 135- Undercover Communications, G.A.M.M.A. Disguise | `xrr_patch_disguise` |
| `actor_status_sleep`, `ui_sleep_dialog` | 111- Immersive Sleep, G.A.M.M.A. Sleep Balance, G.A.M.M.A. UI | `xrr_patch_weather`, `mod_patches/_immersive_sleep` |
| `xr_conditions` | G.A.M.M.A. AI Rework, G.A.M.M.A. Vices are free | `xrr_patch_client`, `_common`, `_meet`, `_quests`, `_restrictor_logic`, `_task_guards` |
| `xr_effects` | G.A.M.M.A. Quests Rebalance | eleven scripts ([quest surface](#quest-dialog-and-task-surface)) |
| `xr_danger`, `xr_combat_ignore`, `xr_meet`, `xr_wounded`, `ph_minigun` (from 0.9.5.1) | G.A.M.M.A. AI Rework, 45- Stealth Overhaul, 123- Modular Tweaks, 108- Remove dropping weapons | `xrr_patch_common`, `_client`, `_meet` |
| `utils_ui`, `ui_item` | G.A.M.M.A. Guns Have No Condition, G.A.M.M.A. UI, 116- Dialogues Expanded | `xrr_patch_currency` |
| `ui_workshop` | Serious Workshop optimization, G.A.M.M.A. Artefacts Reinvention | `xrr_patch_workshop` (button re-bind, order-independent) |
| `axr_companions` | 15- Voiced Actor, G.A.M.M.A. UI | `xrr_patch_companions` |
| `psi_storm_manager`, `surge_manager` | G.A.M.M.A. Short Psi Storms, 19- Horror Overhaul, 11- Preblowout Murder | `xrr_patch_weather` |
| `ui_pda_encyclopedia_tab`, `game_statistics` | 131- Life granter Counter, 287- Massive Text Overhaul, G.A.M.M.A. Economy, 161- Improved ranks | `xrr_patch_encyclopedia`, `_common`, `xrr_net_server` |
| `bind_anomaly_field` | 190- Screen Space Shaders 23, G.A.M.M.A. ZCP 1.4 Balanced Spawns | `xrr_patch_anomalies`, `_client` |
| `game_setup`, `pda`, `sim_board`, `smart_terrain`, `sim_squad_scripted`, `ui_mm_faction_select` | G.A.M.M.A. ZCP 1.4 Balanced Spawns | `xrr_patch_client`, `_game_setup`, `_currency`, `_pda`, `_fasttravel` |
| `dialogs`, `dialogs_lostzone`, `dialogs_agr_u` | Darkasleif's Stop Selling Documents, G.A.M.M.A. Quests Rebalance, 155- UNISG Trader Fix, G.A.M.M.A. Artefacts Reinvention | `xrr_patch_quests`, `_quest_story_dialogs`, `_client`, `_common`, `_wounded`, `mod_patches/_quest_drx` |
| `task_functor`, `task_status_functor`, `tasks_defense`, `tasks_chimera_scan`, `tasks_pump_station_defense` | Anomaly 1.5.2 fixes, Scrunkly's Collection, 463- Tasks QoL Pack, G.A.M.M.A. Quests Rebalance | `xrr_patch_task_guards`, `_quests`, `_client` |
| `xrs_rnd_npc_loadout`, `actor_effects` | 437- Weighted NPC Random Loadouts and G.A.M.M.A. Economy; G.A.M.M.A. 3D PDA and 108- Remove dropping weapons | `xrr_patch_client`, `xrr_net_server` |
| `item_parts`, `item_backpack`, `dynamic_news_manager`, `bind_campfire`, `game_fast_travel`, `txr_routes`, `ui_debug_launcher`, `ui_sr_teleport` | one mod each: Fermuto's Part Disassembly Fix, G.A.M.M.A. Better Quick Release System, 116- Dialogues Expanded, G.A.M.M.A. Cooking Overhaul, 329- Fair Fast Travel, 287- MTO (both), 206- Areas transition without confirmation | `xrr_patch_client`, `_common`, `_activatables`, `_fasttravel`, `_routes` |

Modules xrRazom wraps that no GAMMA mod replaces carry no drift risk beyond a base-game update.

**Globals.** Wraps of `_G` names collide with any mod that reassigns the global after us:
`se_save_var` (`xrr_patch_se_store`, the runtime voice of se data;
[item_sync.md](../guides/item_sync.md#the-runtime-voice-of-se-data)), `alife_release` /
`alife_release_id` (replaced by `xrr_core` at file scope, the peer release gate), `alife_create` /
`alife_create_item` (`xrr_patch_client`), `ChangeLevel`, `character_community`,
`CCustomZone_BeforeActivateCallback` (`xrr_patch_common`), `get_speaker` (`xrr_patch_quests`),
`CInventory__eat` (`xrr_callbacks`), `CALifeUpdateManager__on_before_change_level`
(`mod_patches/xrr_patch_level_change_cars`), and the sleep globals `OnSleepBegin` /
`OnPeerSleepRequest`, which `mod_patches/xrr_patch_immersive_sleep` wraps over xrRazom's own.
`xrr_patch_client` captures `item_parts.evaluate_parts` in `apply()` precisely because Anti Savecum
and Loot Stabilizer replace it.

### Chains: one target, several xrRazom wraps

Where xrRazom wraps the same function twice, install order decides who sees whom. `apply()` order is
fixed in `xrr_callbacks.on_game_start` (common, activatables, logic_section, client, anomalies,
weather, task_guards, quests, quest_story_effects, restrictor_logic, quest_drx, companions,
useful_idiots, immersive_sleep, the two authorities); every other patch installs from its own
`on_game_start`.

| Target | Wraps, in install order |
| --- | --- |
| `xr_logic.pick_section_from_condlist` | `xrr_patch_quest_story_effects`, `xrr_patch_restrictor_logic` (news pick), `xrr_quest_reward` (swap for one call). The hottest function in the scripting layer; many mods wrap it too |
| `xr_logic.initialize_obj`, `try_switch_to_another_section` | `xrr_patch_client` (peer), `xrr_patch_restrictor_logic`, `xrr_patch_logic_heal` |
| `xr_conditions.actor_has_item` | `xrr_patch_quests`, then `xrr_patch_restrictor_logic` above it |
| `xr_effects.bar_arena_teleport(_2)`, `kill_actor` | `xrr_patch_common`, `xrr_patch_client`, `xrr_patch_restrictor_logic` |
| `xr_combat_ignore.is_enemy`, `action_process_enemy.enemy_callback` | `xrr_patch_common` (chained), then on the peer `xrr_patch_client` replaces both ([mirror-npcs.md](../engine/mirror-npcs.md#what-a-mirror-still-runs)) |
| `task_objects.CGeneralTask.give_reward` | `xrr_patch_quests`, then `xrr_quest_reward` |
| `ui_sleep_dialog.UISleep.OnButtonSleep` | `xrr_patch_weather`, then `mod_patches/xrr_patch_immersive_sleep` |
| `xr_sound.set_sound_play`, `game_statistics.increment_statistic`, `_G.CreateTimeEvent`, `level.add_pp_effector` | one permanent wrap plus swaps for the length of one call (`xrr_net_server` box open, `xrr_patch_encyclopedia` muted apply, `mod_patches/xrr_patch_wait` fade) |

One-per-role pairs (host wrap, peer stub) are not chains: `game_setup.try_spawn_world_item`,
`bind_anomaly_field.dyn_anomalies_update`, `ui_mutant_loot.start`.

### Quest, dialog and task surface

Quest sync rides these, and GAMMA's added questlines (DRX, New Storylines, New Tasks) run through
the same functions:

- `xrr_patch_quests`: `axr_task_manager.generate_available_tasks`, `task_manager.task_callback`,
  `news_manager.send_task` and the relocate trio, `dialogs.*` task functors,
  `xr_conditions.actor_has_item*`, `mob_trade.GetTalkingNpc`, `actor_menu.set_fade_msg`, the hosted
  `task_status_functor` set and the fetch setups.
- `xrr_patch_task_guards`: every function of `task_functor` (snapshot at install), and the
  `HOST_ONLY` table of 23 conditions, effects and status functors that return a constant on the peer.
- `xrr_patch_quest_story_effects`: 45 reward, goodwill and task `xr_effects` suppressed or captured on
  the peer (`SUPPRESS_ON_PEER`), 21 `lttz_*` crate effects.
- `xrr_patch_restrictor_logic`: the restrictor `xr_effects` (UI, tutorial, teleport, arena) and the
  proximity `xr_conditions`; mods add rows with `register_effect`
  ([modding guide §4.9](../guides/modding_guide.md#49-cutscenes-and-restrictor-effects-register_effect)).
- `xrr_dialog_delegate.run_on_host`: dialog actions a peer forwards to the host
  ([quest_task_sync.md](../guides/quest_task_sync.md#dialog-actions-the-host-runs)).
- `mod_patches/xrr_patch_quest_drx` (DRX `dialogs.drx_sl_*`, `xr_effects.drx_sl_*`),
  `xrr_patch_quest_story_dialogs`, `xrr_quest_reward`, `xrr_quest_serialize`. New task types with a
  non-vanilla task-table shape are the risk.

**Host-only task logic reads the host's actor.** Task functors and story scanners run on the host
alone, so a test on `db.actor:position()` or `db.actor:object(sec)` sees only the host. Use the shared
answers before writing a new one:
- Position: `nearest_player_dist_sqr(pos)`, `XrrAnyPlayerWithin(target, range)`, `alive_players()`,
  `nearest_player_obj(pos)` in `xrr_patch_common.script` ([mods/new_tasks_itheon.md](mods/new_tasks_itheon.md)).
- Inventory by item id: `player_holding(id)` / `player_holder_id(id)` in `xrr_patch_common.script`.
- Inventory by section, inside a mod's own function: a `db` view whose `actor:object(sec)` counts
  party holdings (`see_party_holdings` in `mod_patches/xrr_patch_new_storylines.script`, a `setfenv`
  on the mod's function; [mods/new_storylines.md](mods/new_storylines.md)). It moves into a shared
  module at the second mod that needs it.

### Loop-installed wraps

Wraps named in a data table and installed in a loop, invisible to the grep above:

| File | Targets |
| --- | --- |
| `xrr_patch_quest_story_effects` | `SUPPRESS_ON_PEER` (45 `xr_effects`), `CRATE_FAMILY` (21 `lttz_*`) |
| `xrr_patch_restrictor_logic` | `FX` (14 `xr_effects`) plus `register_effect` rows; `patch_functors`, `patch_sounds` |
| `xrr_patch_task_guards` | `HOST_ONLY` (23), all of `task_functor`, `tasks_defense.barrier_defense_*_complete` |
| `xrr_patch_companions` | every `axr_companions` setter (forwarded to the host, installed at the first update after every mod's `on_game_start`), `txr_paid_companions`, the companion dialogs in `SPECIAL_DIALOGS` |
| `xrr_patch_client` | 41 `NOP` / `RETURN_*` stubs, the `sim_squad_scripted` methods |
| `mod_patches/xrr_patch_peer_world_init` | the first-run world initialisers muted on the peer (one row per mod) |
| `mod_patches/xrr_patch_drx_da` | `PEER_NOP`: DAO's world-sweeping lifecycle |
| `mod_patches/xrr_patch_nta` | eight New Tasks status functors |

### Callback swaps and other hooks

A mod that registered a function by value cannot be wrapped by assignment; these patches unregister
it and register their own: `xrr_patch_common` (`game_relations.online_npc_on_death`),
`mod_patches/` `_killing_friends`, `_npe_tutorial`, `_skills`, `_nta`, `_mags_redux`, `_paw`,
`_rf_packages`, `_peer_world_init`, and `xrr_patch_warfare` (the commander map-spot menus). Patches
that read or write a mod's locals through `debug.getupvalue` / `setupvalue`: `_stealth`, `_nta`,
`_hf_gadgets`. The identity swap (`XrrPlayerIdentityCall`) runs vanilla code under another player's
`db.actor` ([actor-and-avatar.md](../engine/actor-and-avatar.md#the-identity-swap)). A mod update that
renames the registered function or the local turns these patches into no-ops.

## Callbacks

xrRazom subscribes to 64 callbacks (133 registrations; `actor_on_update` 20, `actor_on_first_update`
10). All are additive.

In a session, every `actor_on_first_update` handler runs inside its own `pcall` (`xrr_callbacks`
wraps `axr_main.callback_set`;
[lua-script-env.md](../engine/lua-script-env.md#callbacks-and-registries)), so one mod's error no
longer cancels the first update for every mod after it. The log line
`actor_on_first_update callback isolated:` names the next mod to triage. Solo, the handler runs bare
and keeps its traceback.

**Box-open listeners on the host.** For a peer's `CONTAINER_OPEN` the host fires
`physic_object_on_use_callback` with the peer's avatar as `who` (`xrr_net_server.script`), so mods
that generate container loot run on the host. Listeners are not contained by checking
`who:id() == AC_ID`: only `ui_inventory` does. The containment is `IsInvbox`, the open-sound mute,
the `xrr_host_box_open_for_peer()` flag, and per-mod shims ([mods/zcp.md](mods/zcp.md)).

**Callbacks xrRazom adds**, for events vanilla has no contract for. The full table, with arguments,
is in [lua_api.md](../guides/lua_api.md#script-callbacks); how a patch uses them is in the
[modding guide §4.6](../guides/modding_guide.md#46-when-a-peer-picks-something-up-or-drops-it-xrr_on_peer_item_take--_drop)
and [§4.7](../guides/modding_guide.md#47-another-players-body-avatar_on_).

- Host only: `xrr_on_peer_item_before_pickup` (`flags.ret_value = false` refuses),
  `xrr_on_peer_item_take` (before the transfer, item still host-owned), `xrr_on_peer_item_drop`
  (after it), `xrr_on_peer_new_character`, `xrr_on_time_advanced`.
- Every machine, for each other player's avatar: `avatar_on_footstep`, `avatar_on_jump`,
  `avatar_on_land`, `avatar_on_weapon_fired`, `avatar_on_attach_vehicle`, `avatar_on_detach_vehicle`.
- The revived machine: `xrr_on_actor_revived`.
- Any machine that stores another machine's Lua data for an item (se data and declared m_data):
  `xrr_on_item_data_applied`, once per item, after both halves †
  ([modding guide §5.7](../guides/modding_guide.md#57-per-item-state-it-rides-with-the-item)).

**Upstream NPC callbacks on mirrors** (mirrors skip the stalker brain;
[mirror-npcs.md](../engine/mirror-npcs.md#callbacks-past-the-binder-gate)):

- `npc_on_combat_action_switch`, `npc_on_best_cover_repick`, `npc_on_weapon_reload_start`: host only,
  never for a mirror or an avatar.
- `npc_on_weapon_reload_stop`: host, plus unpaired on the peer. Mirror apply enters `eReload` with a
  raw `SetState`, so the later switch out of it fires a stop with no start. No GAMMA mod subscribes.
- `on_before_play_script_sound`: the host's own NPC speech goes through `CSoundPlayer` and never
  raises it. On the peer it fires only for a relayed NPC sound the mirror cannot play itself, and for
  `PEER_ANIM` sounds on every machine, with `obj` the anchor entity or nil
  ([known_defects.md](../mt/upstream/known_defects.md) X3). A subscriber that mutes speech therefore
  acts on peers only. The weather-effect, thunderbolt, rain, ambient-bed and level-music hooks are
  not relayed: each machine vetoes its own plays.

## Sync domains and mirrors

Each `src/xrGame/xrRazom/sync/xrr_<domain>_*` replicates one vanilla subsystem (wire tables:
[xrr_sync_reference.md](../guides/xrr_sync_reference.md)). A mod that adds a new stateful mechanic
outside them does not replicate: a desync, not a crash. A mod that changes how a covered domain works,
for example an item interaction that bypasses the callbacks the sync rides, breaks it silently.

Peer-side mirrors are local copies of the host's creatures, driven by host state. AI mods on the
host are captured by the outcome sync; the danger is mod logic that runs on the peer's mirrors as a
second brain. What a mirror still runs (binder `net_spawn` and `xr_logic` setup, death and hit
callbacks, `NPCsLookAtActor`) is in
[mirror-npcs.md](../engine/mirror-npcs.md#what-a-mirror-still-runs); which predicate a site asks, in
[§ which predicate](../engine/mirror-npcs.md#which-predicate-a-site-asks); the avatar's side in
[actor-and-avatar.md](../engine/actor-and-avatar.md#how-vanilla-code-and-lua-see-the-avatar).

Engine files with xrRazom injection points include `xrRazom/bridge/xrr_bridge_<area>.h` headers; a GAMMA
engine-feature diff must keep those calls.

## Triaging a new mod

A first pass over a mod, before the [triage](../../CONTRIBUTING.md#mod-compatibility) proper. Look
at the winning copy of each file in the flattened peer install, not the mod's own folder.

| Mod shape | Default | Check |
| --- | --- | --- |
| Textures, sounds, texts, shaders, weather visuals | no co-op surface | a shader mod: needs an engine feature the fork lacks? A scripted sound activator outside `xr_sound.set_sound_play`? |
| Items (config + assets) | no co-op surface | scripted use effects: actor-local, or a world change the peer must route through `xrr_use_intent` ([modding guide §6](../guides/modding_guide.md#6-changing-the-world-from-a-peer-xrr_use_intent))? |
| Animations | check in-game | scripted animation controllers; whether avatars and mirrors play them |
| UI (inventory, HUD, PDA) | check the table above | ships a module xrRazom wraps? |
| Quests | quest surface | runs through the functions [above](#quest-dialog-and-task-surface)? Custom task-table shape? Effects that spawn, teleport or give items need host authority |
| Custom mechanics (economy, body health, sleep, travel) | persistence + authority | per-player state: does it persist on a peer ([PEER_PERSISTENCE.md](PEER_PERSISTENCE.md))? World state: host-authored? |
| AI, mutants, warfare | mirror brain | does any logic run per NPC on the peer, past the mirror cut? New monster classes need mirror support |
| `actor_on_update` sweeps, `alife():create` / `release` from Lua | peer world mutation | refused on the peer for host-owned entities ([SUPPORT_STATUS.md](SUPPORT_STATUS.md#cross-mod-findings) finding 1); the mod loses its effect, not the world's integrity |

The verdict goes into [SUPPORT_STATUS.md](SUPPORT_STATUS.md), and a mod that needed real work gets a
note under [mods/](mods/).
