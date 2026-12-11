# GAMMA mods with per-player saved state

Every GAMMA mod that saves state through `m_data` (`save_state` / `load_state`) or the actor pstor
(`save_var(db.actor, …)`): which of its keys are a player's, and whether a peer keeps them across a
rejoin. 141 mods of the 577-mod set use either channel. Each row is judged on the copy that wins the
MO2 merge (the flattened peer install, `$XrrGammaPeerRoot`) and the enabled state in the `G.A.M.M.A`
profile; a row whose own script is shadowed takes the winner's state and says so.

## How a peer keeps its state

The model is [actor pstor and m_data](../guides/session_lifecycle.md#actor-pstor-and-m_data); the
recipe for a mod patch is [modding guide §5](../guides/modding_guide.md#5-saving-mod-data).

- **Actor pstor:** a peer's own keys persist with no work, in the host's PeerDb
  (`sync/xrr_peer_pstor.cpp`). Only an allowlist of host keys (task ids, `_target_id`, a few story
  families; `is_essential`, `sync/xrr_pstor_essentials.cpp`) reaches a peer, and a host table under a
  task-id key merges field by field. No literal per-player key name in the resolved GAMMA scripts
matches the allowlist; keys built at runtime and the archived task ltx were not checked.
- **m_data:** a top-level, per-player, plain-data key persists once it is in the peer manifest
  (`xrr_peer_mdata.script`, or `xrr_peer_mdata.register(key[, subkeys])` from the mod's patch), up to
  32 KB per key. The restore lands at world create, before every mod's `load_state` and
  `actor_on_first_update`. A key that `save_state` rebuilds as a new table (copy class) is fresh on the
  host only at boundaries, so a peer crash loses what changed since the last one.
- **Per-item tables** ride the item (`xrr_item_mdata.declare`,
  [§5.7](../guides/modding_guide.md#57-per-item-state-it-rides-with-the-item)).
- **World tables** the host owns travel on the world manifest (`xrr_world_mdata.script`).
- **Sleep and thirst** (`sleep`, `drink`) ride `PEER_CONDITION`, not the manifest.
- **Never in the manifest:** id-bearing keys (`lastHelmetId`), keys another channel restores
  (`disguise_state`, the encyclopedia), world or spawn ledgers (`tb_*`, `slht_reward_table`), and
  `bolts` / `bolt_slot`. Why for each: [session_lifecycle.md](../guides/session_lifecycle.md#actor-pstor-and-m_data).
- **MCM / `axr_options.ltx`** is per machine; the host's settings push is an overlay, never a write.

## Summary

| State | Mods | Meaning |
| --- | --- | --- |
| persists | 33 | a peer keeps the key across a rejoin |
| host-owned | 21 | the state lives on the host by design; the peer's copy does not matter |
| off in co-op | 1 | the feature is switched off in a session |
| not needed | 1 | the key is rebuilt from live state at every load |
| open | 11 | a per-player key still resets on a peer rejoin |
| not live | 16 | the mod is disabled in the profile, or its writer is dead |
| world | 29 | world state, host-authoritative (table below) |
| none | 29 | false positive of the sweep (table below) |
| **Total** | 141 | 83 per-player and mixed mods, 29 world, 29 with nothing to save |

## Open

| Mod | Key | Fix under the current model |
| --- | --- | --- |
| 410- 3DSS for GAMMA | `z_3dss_reticle_profiles`, `z_3dss_hide_bones` (keyed by scope or weapon section) | manifest rows |
| 410- 3DSS for GAMMA | `z_3dss_gamma_camo_system` | `register` with sub-keys `unlocked_sections`, `unlocked_ids`, `unlocked_named_ids`, `starting_faction`; its weapon-id `selections` as an item rider |
| 413- Milspec PDA | `milpda` | `register("milpda", {"faction_data", "tracked_bodies"})`, plus a wrap of `item_milpda.save_state` that creates `data.milpda` first: the mod writes into a detached local while it is nil. Leave out `found_npc_pda`, which `load_state` never reads |
| 448- New Player Experience | `npe` | `register("npe")`; copy class. Needs an in-game check that the first-update read sees the restored state |
| 452- Interaction Dot Marks | `dotmarks` | `register("dotmarks")`; copy class |
| 234- Dynamic Anomalies Overhaul | `drx_da_opened_articles` | `register(...)`. It was rejected when the restore still landed after the first update; re-verify in-game |
| 479- Voiced Actor Refined | `varefined_random_long_cd` | `register` or leave it: a rejoin only lets a random shout come early |
| G.A.M.M.A. 3D PDA and Headlamp Animations | `detector_was_active` | `register`; cosmetic |
| G.A.M.M.A. NPC Loot Claim Remade | `looted` | `register("looted")` if wanted; leave `claimed`, a world fact |
| 447- FDDA Redone | `lastHelmetId` | accepted limit (id-bearing); a helmet-side item rider if it ever matters |
| 197- New Storylines | `slht_reward_table` (world) | not a manifest key. The Hidden Threat reward postconds (`dialogs_hidden_threat.postcond_dialog_kuznetsov_d4_1` and the Task3 / Task5 ones) run on a peer against its own, empty table; route them through `xrr_dialog_delegate.run_on_host` †. `slht_queue_time_event` holds function references: not carried |

Not a persistence gap, but found by the same check: **338- Soulslike Gamemode** is enabled in the
profile. It is inert unless a new game picks its mode (`IsSoulslikeMode`), and nothing in xrRazom
stops a co-op world from starting in it; its `soulslike` state (death stashes, scenario logic) is
world-like, so no persistence key fixes it ([SUPPORT_STATUS.md](SUPPORT_STATUS.md)).

## Per-player and mixed rows

| Mod | Keys | State | How |
| --- | --- | --- | --- |
| 109- MCM Mod Configuration Menu | per-save MCM values of opted-in modules | persists | `ui_mcm.set` also writes the machine's own `axr_options.ltx`, so the value stays the machine's |
| 110- SortingPlus | `rax_favorite_itms`, `rax_junk_itms` | persists | manifest |
| 111- Immersive Sleep | `sleep` | persists | shadowed by G.A.M.M.A. Sleep Balance; `PEER_CONDITION`. The party sleep veto uses Peer Vars (`xrr_patch_immersive_sleep`) |
| 123- Modular Tweaks | `disguise_*`; `dialog_override` | host-owned | shadowed by G.A.M.M.A. Disguise; the host owns the disguise (`DISGUISE_RESTORE`, suspicion on the host, `xrr_patch_disguise`). `dialog_override` is per-NPC world state |
| 128- Guide Tasks Fix | `jobs_guide` | host-owned | shadowed by Scrunkly's; the guide job is the host's |
| 131- Life granter Counter | `game_statistics.actor_articles` / `actor_notes` | host-owned | shadowed by 287 MTO; the encyclopedia is party-shared through the host and restored in the join bulk (`xrr_patch_encyclopedia`) |
| 135- Undercover Communications | `disguise_*` incl. `previous_relation`, `can_communicate` | host-owned | as 123; `can_communicate` recomputes from equipment |
| 137- Auto-Zoomed Out Scope Draw | `zoomed_out_scope_draw_saved_magnifications` | not live | disabled |
| 15- Voiced Actor | `psy_table`; `axr_companions` tables; pstor `companion_N` | host-owned | both scripts shadowed. Psy: manifest. Companions: a shared host roster (`xrr_patch_companions`). `companion_N` is a legacy migration, read once and cleared |
| 154- RF Receiver Tasks | `tb_*`; `RF_stashes`, `RF_targets`, `RF_freq` | host-owned | shadowed by G.A.M.M.A. Economy and 417. The host spawns packages (`xrr_patch_rf_packages`); `RF_stashes` / `RF_targets` are host-broadcast (`xrr_patch_radio`); `RF_freq` is in the manifest |
| 159- Extra level transitions | `lc_extra_transitions_saved_spots` | not needed | rebuilt from `lc_pool` at every first update |
| 160- Military not attacked by duty at Rostok | `gameplay_peace_zone` | persists | manifest; the host tracks crime per peer (`xrr_patch_rostok_peace_zone`) |
| 163- Identification UI | `idtable`, `nametable` | not live | the winning Crook's Identification UI Fix has no `save_state` |
| 184- Body Health System | `head_tbl`; pstor `health.*`, `timedhp.*`; `bolts`, `bolt_slot` | persists | shadowed by 479 and Wildkins's. Limb pstor keys land in PeerDb; `head_tbl` is in the manifest; bolts are real items restored with the gear |
| 197- New Storylines | `slht_reward_table`, `slht_queue_time_event` | open | [above](#open) |
| 204- Limited Fast Travel | `ftl_next_travel` | not live | disabled |
| 207- Anomaly Magazines | `mags_storage`, `carried_mags` | not live | disabled |
| 208- Ironman Roguelite | corpse, stashes, placeables | not live | disabled |
| 214- New Item Highlight | `rax_new_itms` | not live | disabled |
| 226- Display Campfires on Map | `visited_campfires` | persists | manifest |
| 254- Better RF Receiver sound | as 154 | host-owned | as 154 |
| 265- NPCs Die in Emissions for Real | pstor drug timers, `surge_immuned` (read only) | not live | disabled; the keys are off the allowlist, so a peer reads its own |
| 329- Fair Fast Travel 2.7+ | `fast_travel_system` | persists | `xrr_patch_fasttravel` registers the sub-keys `cooldowns`, `locations_found`, `survival_paused`, `stored_satiety`; the zone table stays the host's. Copy class (`tools/xrr_test/tests/gamma_patch_fixes.lua`) |
| 330- Personal Adjustable Waypoint | `pawsys`, `pawdata` | off in co-op | `xrr_patch_paw` ([PAW is off in co-op](../guides/coop_ui.md#paw-is-off-in-co-op)); solo keeps its pins |
| 332- QoL Patch to RF Receiver Hidden Packages | `tb_*`, `cb_note_given`; MCM `RF_package_patch` | host-owned | TB shadowed by G.A.M.M.A. Economy (host-spawned); `cb_note_given` is saved but nothing reads it; the MCM part is per machine |
| 338- Soulslike Gamemode | `soulslike` | open | [above](#open): inert outside its new-game mode; world-like, not a persistence fix |
| 383- Headgear Animations | `lastHelmetId` | not live | disabled |
| 396- Glowsticks Reanimated | `glowsticks` (lamp id) | host-owned | shadowed by G.A.M.M.A. Starting Loadouts. The host mints every lamp and owns its burn-down (`xrr_patch_glowstick`); never route it through a Peer Var, which re-arms the peer binder's release |
| 403- New Tasks - iTheon | 16 × `<name>_task_data` | host-owned | task state; status functors run on the host, and `xrr_patch_nta` gates every trigger on `XrrHosting` ([mods/new_tasks_itheon.md](mods/new_tasks_itheon.md)). The stash and intercept copies are 463's |
| 409- Mark Switch | `mark_switch_current_marks` | persists | shadowed by 410; item rider (`declare_builtins`) |
| 410- 3DSS for GAMMA | item `mark_switch_current_marks`, `magnifier_switch_bone_states`, `scripted_canted_irons`; `snk_saved_hud_fov`, `snk_saved_gl_fov`; three `z_3dss_*` keys | open | item riders and manifest for the first five; the `z_3dss_*` keys [above](#open) |
| 413- Milspec PDA | `milpda` | open | [above](#open) |
| 416- Devices of Anomaly Redone | `RF_*`, `stalker_pda_frequencies` | persists | shadowed by 417 |
| 417- New Extensible RF Sources | `RF_freq`; `RF_stashes`, `RF_targets`; `stalker_pda_frequencies` | persists | `RF_freq` in the manifest (copy class); the stash tables are host-broadcast; `stalker_pda_frequencies` is a random per-NPC roll on each machine, cosmetic |
| 446- Quick Action Wheel | `haru_qaw` | persists | shadowed by QAW Balance; `xrr_patch_haru_quick_action_wheel` registers it ([mods/quick_action_wheel.md](mods/quick_action_wheel.md)) |
| 447- FDDA Redone | `device_condition`; `lastHelmetId` | open | `device_condition` rides the item snapshot's condition (`xrr_item_saved_condition`); `lastHelmetId` [above](#open) |
| 448- New Player Experience | `npe` | open | [above](#open) |
| 450- Useful Idiots | `USEFUL_IDIOTS` | host-owned | companions are the host's; `xrr_patch_useful_idiots` forwards every order ([mods/useful_idiots.md](mods/useful_idiots.md)) |
| 452- Interaction Dot Marks | `dotmarks` | open | [above](#open) |
| 463- Tasks QoL Pack | task-id pstor; `task_chimera_scan`, `nta_*_task_data`, `tasks_fetch_ids`, `jobs_guide` | host-owned | allowlisted task-id keys merge field by field; the m_data tables are task state a peer never runs |
| 465- Laser Settings | `saved_lasers_id` | persists | item rider |
| 47- Powered Exos | `exo_devices` | persists | shadowed by Armors repair like WPO; item rider |
| 479- Voiced Actor Refined | BHS pstor, `head_tbl`; `varefined_random_long_cd` | open | the body-health half persists; the shout cooldown [above](#open) |
| 49- Skill System | `skills_levels` | persists | shadowed by Skill System Balance; manifest |
| 492- Fair Autocomplete Tasks Enhanced | `fa_*` | not live | disabled; with it on, `xrr_patch_fair_autocomplete` makes the host the only judge |
| 72- Adjustable Scope View | `snk_saved_hud_fov`, `snk_saved_gl_fov` | persists | shadowed by 410; manifest |
| 76- BAS patch 28-12-21 | `saved_lasers_id` | persists | shadowed by 465 |
| 76- Boomsticks and Sharpsticks | `snk_bas_nvg_flag`; `saved_lasers` | persists | shadowed; manifest and 465's rider (`saved_lasers` is only a fallback read) |
| 94- Tacticool scopes | as 76 | not live | disabled |
| 95- Doom-like weapon inspection | `inspected_weapons` | persists | manifest |
| Anomaly Magazines Redux | `mags_storage`, `carried_mags` | not live | disabled; with it on, `xrr_patch_mags_redux` declares `mags_storage` and `xrr_vested` riders ([mods/mags_redux.md](mods/mags_redux.md)) |
| DX9 Compatibility Patch | `device_condition` | not live | disabled |
| G.A.M.M.A. 3D PDA and Headlamp Animations | `detector_was_active` | open | [above](#open) |
| G.A.M.M.A. Armors repair like WPO | `exo_devices` | persists | item rider |
| G.A.M.M.A. Arti Recipes Overhaul | `known_recipe` | persists | every recipe book is an encyclopedia note, shared through the host ([mods/powered_exos.md](mods/powered_exos.md)) |
| G.A.M.M.A. Binoculars Rework | `snk_bas_nvg_flag` | persists | shadowed by Keybinds fixes; manifest |
| G.A.M.M.A. Disguise does not remove patches | `disguise_*` | host-owned | as 123 |
| G.A.M.M.A. Dynamic Tasks Balance | task-id pstor (`tasks_assault`) | host-owned | shadowed by 463; task-id keys are the host's |
| G.A.M.M.A. Keybinds fixes | `snk_bas_nvg_flag` | persists | manifest |
| G.A.M.M.A. Medications Balance | BHS pstor, `head_tbl` | persists | shadowed by 479 |
| G.A.M.M.A. NPC Loot Claim Remade | `claimed`, `looted` | open | [above](#open) |
| G.A.M.M.A. Psy rework | `psy_table` | persists | manifest ([mods/psy_rework.md](mods/psy_rework.md)) |
| G.A.M.M.A. Quick Action Wheel Balance | `haru_qaw` | persists | registered |
| G.A.M.M.A. Sin and Mutants are Allies | `grok_sin_allied_to_mutants` | host-owned | read by `on_enemy_eval`, which runs with the AI on the host |
| G.A.M.M.A. Skill System Balance | `skills_levels` | persists | manifest |
| G.A.M.M.A. Sleep Balance | `sleep`, `drink` | persists | `PEER_CONDITION` |
| G_FLAT's Remember Belt Items | `beltMemory` | persists | `xrr_patch_remember_outfit_belt` registers it |
| Oleh's Tasks Crash Fixes | task-id pstor (`tasks_measure`) | host-owned | task-id key; the peer's HUD is `peer_measure_update` |
| Pre-0.9.3.1 Saves Fix | `<name>_task_data` | not live | disabled |
| Scrunkly's Collection of Mods | `jobs_guide` | host-owned | the guide job is the host's |
| ilrathCXV's Meat Spoiling Timer in Tooltips | `expiration_table` | persists | item rider |
| 216- Duty Expansion (mixed) | `gameplay_duty_outpost_storage_data` | not live | disabled; the key is in the manifest |
| 231- More Aggressive NPC Looting (mixed) | pstor Semenov tissue counter | not live | disabled |
| 234- Dynamic Anomalies Overhaul (mixed) | `drx_da_opened_articles` | open | [above](#open); the world keys stay host-side (`xrr_patch_drx_da`) |
| 245- Hideout Furniture (mixed) | `known_recipe` | persists | shadowed by Arti Recipes Overhaul; the world half is host-side, `workshop_stashes` on the world manifest |
| 349- Hideout Furniture Expansion (mixed) | `expiration_table` | persists | item rider |
| 52- Perk-Based Artefacts (mixed) | `perk_based_artefacts_cooldowns`; `_effects`, `_status_effects`, `_virtual_artefacts`, `_lucifer_condition` | persists | only `_cooldowns` travels; the others are out by decision (`_effects` holds bytecode, `_status_effects` embeds object names, `_virtual_artefacts` without its effects table would never expire) |
| 60- / 62- Stash Overhaul (mixed) | pstor `toolkit_reward_count`, `toolkit_reward_last` | host-owned | read by `treasure_manager.set_random_stash`, which rolls on the host: a PDA stash a peer reads is relayed unrolled (`xrr_patch_pda`); the peer's count is write-only |
| Anomaly 1.5.2 fixes (mixed) | pstor task targets; `tasks_rioc` | host-owned | allowlisted task keys; task state |
| G.A.M.M.A. Artefacts Reinvention (mixed) | as 52 | persists | the winning `perk_based_artefacts.script` |
| G.A.M.M.A. Economy (mixed) | `tb_*`, `cb_note_given` | not live | this variant is disabled; the live "(don't disable…)" copy is host-spawned and deliberately unpersisted |
| G.A.M.M.A. UI (mixed) | `axr_companions` tables; `sleep`, `drink` | host-owned | shared host roster; sleep and thirst via `PEER_CONDITION` |

## World rows

Host-authoritative; a peer losing them is correct. None is per-player.

| Mod | Why no action |
| --- | --- |
| 152- Configurable loot condition | corpse loot tracking; shadowed by G.A.M.M.A. Economy, spawners muted on the peer |
| 190- Screen Space Shaders 23 | `dyn_anomalies`, run by the host (`xrr_patch_anomalies`) |
| 217- DNPCAV, 220- Companions Inventory Unlock, 222- Warfare, 257- ZCP, 307- French Rework, 381- Mugging Squads, 55- Mutants Bleeding, G.A.M.M.A. Bounty Squad Kill, G.A.M.M.A. Bounty Squads Rework, G.A.M.M.A. Hip quest rewrite, Warfare Patch, ZCP 1.5d | disabled in the profile |
| 225- Placeable Campfires | shadowed by Cooking Overhaul; the host spawns a peer's campfire (`xrr_patch_campfire_placeable`) |
| 248- Night Mutants | spawns gated off the peer (`xrr_patch_night_mutants`) |
| 470- Gadgets for Hideout Furniture | host entities through use intents (`xrr_patch_hf_gadgets`) |
| 480- Squad Filler, 56- Phantoms at low psy health, xcvb's Guards Spawner | script creates, refused on the peer |
| G.A.M.M.A. AI Rework | host AI (`xrr_patch_ai_rework`) |
| G.A.M.M.A. Agroprom Underground Transition Randomizer | host-only, behind replicated info portions |
| G.A.M.M.A. Cooking Overhaul | `campfire_states` on the host; the flame is relayed (`xrr_patch_activatables`) |
| G.A.M.M.A. Quests Rebalance | task state on the host; the `tasks_dominance` key is allowlisted |
| G.A.M.M.A. Radiation Dynamic Areas | first-run spawn muted on the peer (`xrr_patch_peer_world_init`) |
| G.A.M.M.A. Rare Stashes Balance | `create_random_stash` is a peer no-op |
| G.A.M.M.A. Vehicles in Darkscape | first-update spawner unregistered on the peer (`xrr_patch_peer_world_init`) |
| G.A.M.M.A. Vices are free, G.A.M.M.A. ZCP 1.4 Balanced Spawns | host-side. Not traced: `bind_awr.access` reads `m_data.workshop` (a dead mechanic grants full vice access) on the machine that uses the vice, and that key is not on the world manifest |

## Rows with nothing to save

False positives of the sweep: dead code, vanilla bundles, rebuildable caches, duplicates.

| Mod | Why |
| --- | --- |
| 108- Remove dropping weapons from damage, 11- Preblowout Murder, 420- Tactical Compass | vanilla-identical persistence (`actor_effects`, `xr_meet`, `surge_manager`, `bind_stalker`); 420's `init_markers` is rebuilt at every first update |
| 119- HD Glowsticks, 86- G36Pack, 87- G36Pack patch | `trader_autoinject.load_state` only clears a legacy key; the glowstick table is the host's (row 396) |
| 125- New Safe Zones | two display flags; GAMMA 0.9.5.1's Anti Lag copy also saves `active_cube_ids`, which a peer rebuilds from the host's cubes instead (`xrr_patch_tb_safe_zones`) |
| 189- Beef's NVG, No BNVG FDDA Redone Patch, Shaders cumulative pack for GAMMA | `device_condition`, shadowed by 447 and covered by the item snapshot's condition. The `USE_MARSHAL` guard is live code: vanilla `_g.script` sets it whenever `marshal` loads |
| 190- Screen Space Shaders 15.0 | a per-section reload-time cache |
| 207- Mags Redux (Disable G.A.M.M.A. Unjam Reload) | byte-identical to 207- Anomaly Magazines |
| 245- Hideout Furniture 1.2.0, 329- Fair Fast Travel, G.A.M.M.A. Economy (don't disable…) | variant duplicates of a row above |
| 287- G.A.M.M.A. Massive Text Overhaul Project | the encyclopedia tables, shared through the host (row 131) |
| 294- Autolooter | only reads SortingPlus's `rax_favorite_itms`, which the manifest carries |
| 311- NPC Stop Looting Dead Bodies | `items_by_npc`, world state; shadowed by G.A.M.M.A. Economy |
| 399- Tosox Mini Mods Repo | patches vanilla task pstor entries, adds none |
| 412- Busyhands Detection and Blame | its `save_state` writes nothing |
| G.A.M.M.A. Agroprom Underground Remake, Grulag's In-game G.A.M.M.A. Manual | persistence commented out |
| G.A.M.M.A. Crook's Identification UI Fix | only scrubs another mod's stale keys |
| G.A.M.M.A. Free Zoom v3, G.A.M.M.A. Wepl Hit Effects Rework, G.A.M.M.A. Killing Friends Reduces Goodwill | reads or writes a table nothing fills |
| G.A.M.M.A. Starter items are not broken, Wildkins's Ammo Parts on Hover | `bolts` / `bolt_slot`: bolts are restored as items, the keys stay off the manifest |
| G.A.M.M.A. Starting Loadouts | the glowstick lamp table, the host's (row 396) |

## Findings beyond one mod

1. **Task-id pstor is settled.** Quest scripts key actor pstor by task id. A host table under such a
   key merges field by field (`xrr_pstor_apply_host_value`, `sync/xrr_peer_pstor.cpp`) and the peer's
   own fields persist in PeerDb; a scalar under a task-id key is the host's.
2. **Companions are a shared host roster** (`xrr_patch_companions`), so neither `axr_companions` nor
   Useful Idiots' state needs persisting on a peer.
3. **One registration covers a family.** `RF_freq` covers every `item_radio` copy (417's wins). The
   `TB_RF_Receiver_Packages` family is deliberately not persisted: its `tb_*` keys are a spawn ledger,
   and `tb_relations` is a baseline that fabricates a goodwill delta if restored.
4. **A peer's tissue kills likely never count for Semenov's task** † (side finding, quest credit, not
   persistence). G.A.M.M.A. NPC Loot Claim Remade counts `yan_ecolog_semenov_task_1_tissue_count`
   only when the killer is `db.actor`. The keys are off the allowlist, so a peer reads 0 for
   `tissue_need`, and on the host the killer is the peer's avatar.
