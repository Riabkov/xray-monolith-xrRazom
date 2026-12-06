# Engine divergence from upstream

Every engine change that runs without a co-op session, measured against upstream MT `707ca7680`
(release 2026.11.27). The kinds — co-op hook, engine fix, engine feature, and the stricter format
rule — are defined in [CONTRIBUTING.md, Engine edits](../../CONTRIBUTING.md#engine-edits). Gated co-op hooks are not listed;
everything ungated is, so this page is both the record of what solo play does differently and the
checklist for an upstream merge.

A new ungated change adds its row in the same commit. **Status:** `accepted` (decided, stays),
`proposed` (classified, awaiting a decision), `owed` (must be gated, moved or restored).

Inventory: 334 changed engine files outside `src/xrGame/xrRazom/` and `src/3rd party/`, read hunk by
hunk against the base; about 430 hunks are gated co-op hooks and about 450 have no behavioural effect
(added methods only co-op calls, includes, logging). Classification confidence is noted where it is
not high.

## Contents

- [Formats](#formats) — save, spawn and wire layout changes.
- [Features](#features) — intended changes a solo player can notice.
- [Co-op runtime that also runs in solo](#co-op-runtime-that-also-runs-in-solo) — infrastructure cost
  with no visible effect.
- [Fixes](#fixes) — defects corrected for everyone.
- [Owed](#owed) — ungated edits that must be gated or restored (L8).
- [Open decisions](#open-decisions)

## Formats

| Id | Change | Function (file), commit | Effect | Status |
| --- | --- | --- | --- | --- |
| S1 | Modular scope index in the weapon spawn state | `CSE_ALifeItemWeapon::STATE_Write` / `STATE_Read` (`xrServer_Objects_ALife_Items.cpp`); `af1ec8f78` | `STATE_Write` appends `u8 m_cur_scope` after the grenade byte; `STATE_Read` takes it whenever bytes remain, at any version. `SPAWN_VERSION` stays upstream's 128. Each saved object's spawn packet is its own length-prefixed record (`CALifeObjectRegistry::save` / `load`, all.spawn chunk 0 in `CServerEntityWrapper`), and upstream's `Spawn_Read` ends at `STATE_Read` without checking the packet was consumed, so an upstream reader never reaches the byte. Absent from older saves and from `utils_stpk.set_weapon_data` packets (pre-change saves load with one roll). The client spawn (`M_SPAWN_UPDATE`) puts UPDATE after STATE in one packet: safe because `STATE_Write` is that packet's only writer. The version-free read assumes nothing appends its own bytes after the base weapon STATE: a subclass or a mod's Lua weapon class that did would have its first byte read as the scope in a save from before this byte, and every later field read one off. Nothing ships one today. Saves written 2026-09-26…11-11 are stamped 129: if upstream ever spends 129 on a weapon-STATE field read at `> 128`, its reader takes our byte for that field in those saves; check on that merge. User decision 2026-11-10 | accepted |
| S2 | Map marks in the save | `CMapMarkManager::save` / `load` (`map_marks.cpp`), `CALifeStorageManager::save` / `load` (`alife_storage_manager.cpp`); `3957c0eef` | Writes `m_data.map_marks` (marks, `next_id`, selection, followed object) only when a mark exists or an object is followed; the binary layout is unchanged. A solo load resets the followed object | accepted |
| S3 | PeerDb sidecar on a solo save | `CALifeStorageManager::save` → `xrr_on_alife_save`; `cefab0eca` | A world with co-op history (PeerDb holds characters) writes `<save>.xrr_peers` beside a solo save, otherwise deletes a stale one; `xrr_reserve_gear_ids_after_load` reserves peer gear ids on load. Gated on history, not on a live session, so a later co-op session finds the peers' characters. User decision 2026-11-10 | accepted |

## Features

| Id | Change | Function (file), commit | Solo effect | Status |
| --- | --- | --- | --- | --- |
| E1 | Relaxed stance and binocular torso slot | `CActor::g_SetAnimation` (`ActorAnimation.cpp`); `9bb4c2e4c`, `f0539eac1`, `fa63c5331` | The third-person body uses the relaxed `norm_*_1` overlays and the relaxed-safemode torso; the binocular torso slot is fixed at 13. A strapped active weapon also poses as unarmed, but only stalkers, mirrors and avatars set `strapped_mode`. User decision 2026-07-09 | accepted |
| E2 | Modular scope survives an offline switch | `CWeapon::net_Spawn`, `sync_cur_scope_to_server`, `set_cur_scope` (`Weapon.cpp`), `CWeaponMagazined::Attach` / `DetachScope`; `af1ec8f78` | A modular optic keeps its index instead of re-rolling when the item goes offline and back; save/load already kept it through `CWeapon::save` / `load`. Format in S1 | accepted |
| E3 | Outfit-change gesture | `CCustomOutfit::OnMoveToSlot` / `OnMoveToRuck` → `xrr_on_outfit_worn_changed` (`CustomOutfit.cpp`), `Spin1Callback` / `ShoulderCallback` (`ActorAnimation.cpp`), `CHudItem::renderable_Render` (`HudItem.cpp`), `CActor::OnChangeVisual`; `247dd6de9`, `36d70cc5e` | Moving an outfit between slot and ruck plays the dressing clip as a torso overlay; while it plays, spine and shoulder pitch are zeroed and the held item's world model is hidden (third-person and shadow). User decision 2026-11-10, same reasoning as E1 | accepted |
| E4 | Seated driver poses | `SActorVehicleAnims::Create`, `play_seated_idle`, `steer_Vehicle` (`ActorAnimation.cpp`, `actor_anim_defs.h`), `CCar::ParseDefinitions` (`Car.cpp`, `Car.h`); `9c8be60ac` | The driver plays `steering_legs_idle` / `steering_torso_*` instead of `steering_idle_<type>_*`. `driver_animation_type` is no longer read, which drops upstream's per-car hook. The lookups are asserting `ID_Cycle`, as upstream's `steering_idle_<type>_ls` / `_rs` are, and base Anomaly's `meshes_actors.db0` carries both sets, so a visual is no likelier to lack these clips than upstream's. User decision 2026-11-10, no fallback 2026-11-11 | accepted |
| E5 | Car exit, chase camera, passenger seats | `CActor::detach_Vehicle`, `attach_Vehicle`, `renderable_Render` (`Actor.cpp`), `GEG_PLAYER_ATTACH_HOLDER` (`Actor_Events.cpp`), `CCar::ParseSeats` (`Car.cpp`); `d306febb5`, `6c1fba545`, `e230ced38` | Exit is box-tested and placed at a door spot, refused if none fits; the chase camera draws the seated body. Every car gets `seat_right,seat_back` passenger places by default; a passenger is seated only when a script attaches the actor to a car someone else drives (low confidence). User decision 2026-11-10 | accepted |
| E6 | PDA map marks, sticky pointers, follow-spot | `CMapMarkManager` (`map_marks.cpp`), `sticky_pointers` (`map_sticky_pointers.cpp`), `CPointMapLocation` (`map_location.cpp`), `CUIMapWnd::SpotSelected` / `ActivatePropertiesBox` / `AddRightClickMapProperties` (`UIMapWnd.cpp`), `CLevel::OnFrame`, `HUDManager.cpp`; `3957c0eef`, `79652b072`, `234d1345f`, `950310068`, `21b616865` | Players can place marks with their own menu; left-clicking a followable non-task spot makes it the arrow target in place of the task arrow; `map_marks.*`, `sticky_pointers.list` and `on_level_map` reach Lua. Two extra per-frame updates. Save in S2. User decision 2026-11-10 | accepted |
| E7 | Debug and tuning commands in release | `CCC_XrrGoto`, `CCC_XrrWoundedDebug`, `CCC_XrrNetSim`, `xrr_phase_assert` (`CCC_XrrUnsavedInteger`) (`xrRazom/core/xrr_console_commands.cpp`, registered from `CCC_RegisterCommands` in `console_commands.cpp`), the attachment tuner (`UIGameSP.cpp`, `attachable_item.cpp`, `dbg_adjust_attachable_item`); `49c6562cd`, `12ba633d7`, `ddea217ee` | The release console gains a teleport, a forced wounded state and a network simulator; the tuner hooks every key press and render, inert until an item is picked (upstream keeps it under `#ifdef DEBUG`). `xrr_*` settings persist in `user.ltx`, except `xrr_phase_assert` (an illegal session-phase edge asserts; never saved, so the compiled default decides every launch). User decision 2026-11-10: available everywhere, like any console cheat | accepted |
| E8 | Crash and window tooling | `xrDebug::do_exit` / `show_fatal_window` (`xrDebugNew.cpp`), `UnhandledFilter` / `save_mini_dump`, `-no_focus` (`xrParams.h`, `HW.cpp`, `dx10HW.cpp`, `Device_create.cpp`, `device.cpp`, `Device_Initialize.cpp`, the startup splash in `x_ray.cpp`); `54014043d`, `989aad481`, `315ec0877` | The fatal dialog has selectable text and a Copy button; `-full_dumps` and `-no_focus` are opt-in launch flags. User decision 2026-11-10 | accepted |
| E9 | Lua surface | `adopt_dx10sampler` (`dx10ResourceManager_Scripting.cpp`), `ApplyItemEffects` (`ActorCondition.h`); `a7af67769` | 17 shader sampler methods upstream left commented out, and a new actor-condition binding; nothing calls them unless a script does. User decision 2026-11-10 | accepted |
| E10 | auto_load miss cache | `CScriptEngine::no_file_exists` / `add_no_file` (`script_engine.cpp`); `b99d05f98` | Remembers every missing global name, not only the last: fewer registry probes, but the set grows without bound until the VM unloads. User decision 2026-11-10 | accepted |
| E11 | Branding and key actions | `CStringTable::Init` (`string_table.cpp`), `kXRR_TAG` / `kXRR_CHAT` (`xr_level_controller.h`) | The version line and load header carry the xrRazom version; two bindable actions sit before `kLASTACTION`, no-ops off-session | accepted |
| E12 | Hold prompt | `CHoldProgress` (`HoldProgress.cpp`), owned and drawn by `CHUDManager::RenderUI` (`HUDManager.cpp`); `level.show_hold_progress(text, progress)` (`level_script.cpp`) | A prompt line over a ring around the crosshair, filled to `progress` (0–1); `text` goes through the string table, so `$$ACTION_…$$` names the bound key. Colours, size and text height come from `system.ltx` `[hud_hold_progress]`, each key with a compiled default (xrRazom ships them in `mod_system_xrr_hold_progress.ltx`). It shows only on frames a script calls it, so nothing changes unless a script does. The co-op rescue prompt is drawn with it. User decision 2026-11-21 | accepted |
| E13 | A `direct_ip` message box opens with its host field focused | `CUIMessageBox::InitMessageBox` (`ui/UIMessageBox.cpp`) | Typing goes straight into the field, as vanilla already does for the `ra_login` box's login field; with X39 the field's keys no longer fire binds. Only the MP connect dialog uses the type in vanilla; xrRazom's connect dialog and send-money box use it too. User decision 2026-12-06 | accepted |

## Co-op runtime that also runs in solo

One exe serves solo and co-op, so some co-op machinery runs in every game. None of it changes what a
solo player sees except R6, whose row lists three small solo differences and the 97 added lines in
`update_detection` that every upstream merge has to carry. R1–R4 were accepted 2026-11-10 as the cost of one exe. R3 cannot be session-gated: scripts load before any
session exists, and host and peer must run identical sources.

| Id | What runs | Function (file), commit | Cost | Status |
| --- | --- | --- | --- | --- |
| R1 | Steam and GNS start at every launch | `InitEngine`, `destroyEngine`, `Startup` (`xrEngine/x_ray.cpp`); `d26df4753`, `f41361e3d` | Steam API init with `+connect` parsing, GNS init with an async relay warm-up, both shut down at exit; `XrrNetManager` exists in solo, so the session predicates (`xrr_is_host_session()`, `xrr_is_peer_session()`) read false there | accepted |
| R2 | The per-frame tick | `xrr_tick` in `CLevel::OnFrame` (`Level.cpp`), `xrr_menu_tick` in `CMainMenu::OnFrame`; `cefab0eca` | `XrrNetManager::update` once per frame wherever a frame runs: from the level every solo frame, paused ones included, and from the menu every frame it is active with no level framed (the main menu, the solo ESC menu). Session service runs each time; the world tick finds no role off-session, and only the level's call can make it live. `xrr_apply_join_world` also runs on every load (resets the id-space generation) | accepted |
| R3 | Mod script rewrites | `CScriptStorage::reinit` / `do_file` (`script_storage.cpp`) → `xrr_rewrite_script_source`; `1819f105b` | Every script load applies the `configs\xrr_rewrites\*.ltx` exact-string rewrites (gamma_ai, nta, silent_kills, trader_autoinject, useful_idiots) and adds a `package.loaders` searcher. The rewritten text keeps solo semantics, but solo runs rewritten mod source with a Lua call per rewritten check | accepted |
| R4 | Per-event bookkeeping, and two self-gated hooks that do a little work in solo †: `xrr_missile_relay_actor_throw` (`CMissile::Throw`) computes the throw velocity before the send drops it, and `xrr_on_weapon_state_switch` (`CWeapon::SwitchState`) runs a switch and a cast per weapon state switch | `xrr_vehicle_is_kinematic` per `PhDataUpdate` step, car / car-weapon / damage maps (`Car.cpp`), `xrr_on_alife_entity_release`, `xrr_on_object_net_spawn`, missile / heli / artifact sets, `TransferInfo` → `send_info_portion`, `CLevelSoundManager::PublishPlaying` (`level_sounds.cpp`) | A hash lookup or set insert per event; the actor's info portions build a writer addressed to zero peers; a lock and a string copy per music track start and end | accepted |
| R5 | Name-translation map | `TranslateName` (`xrServer_Objects_ALife_Monsters.cpp`) → `xrr_note_name_translation`; `bca999231` | A lock and a map insert per translated name (capped at 8192); names translate at NPC load, often before a session starts, so the map must fill regardless | accepted |
| R6 | Per-player poltergeist detection, psy-hit target, monster enemy memory | `CPoltergeist::update_detection`, `apply_local_detection_effect` (`poltergeist.cpp`; `3029e05a5`); `CControllerPsyHit` (`controller_psy_hit.cpp`; `e0d83b836`), `CController::net_Relcase` (`17f7d3036`); `CMonsterEnemyMemory::update`, `find_best_enemy` (`monster_enemy_memory.cpp`; `e0d83b836`) | Solo takes vanilla's answer: the only candidate is the actor. Left over: the tint threshold is `factor > 0.001` for vanilla's `level > 0.01`, the same at `detection_success_level = 10` and different only for the black poltergeist (`0.0`) below level 0.01; `death_glide_start` draws the fire particles before hiding the HUD and starts the sound after the weapon block, in one frame; a dead actor no longer feeds sound memory. User decision 2026-11-11. `update_detection` carries 97 added lines in eleven hunks inside an upstream function, a merge cost | accepted |
| R7 | Config file record for the HELLO diff | `CInifile::record_loaded_file` (`xrCore/Xr_ini.cpp`), `CInifile::s_record_loaded_files` set around `pSettings` construction in `InitSettings` (`xrEngine/x_ray.cpp`) and `reload_system_ini` (`script_ini_file_script.cpp`); `9c5fdf4fe` | Once at boot, a CRC32 (CR bytes skipped) and a map entry per file `pSettings` opens; read only by `xrr_local_config_manifest` (`net/xrr_net_handshake.cpp`). `pSettings` exists before any session, so it records regardless; no other ini records. User decision 2026-11-11 | accepted |
| R8 | The world-live hooks around the real-time scheduler pass | `xrr_on_world_pass_begin` / `xrr_on_world_pass_end` in `CGamePersistent::OnFrame` (`GamePersistent.cpp`) and, under `mt_schedulerRT 1`, `XRay::Engine::GameThread` (`EngineThreading.cpp`); `13cf77016` | Two calls per frame around the scheduler pass, ungated: every unpaused level frame, solo included, a pointer and an enum test each. Once per world, behind the local actor's `net_Spawn`: the forced Lua session-flag write and two log lines. Not session-gated, since solo needs the state too (`XrrNet():IsGameLoaded()`, the auto-host's `HELLO` gate) | proposed |

## Fixes

Correct with no co-op at all; each is portable to upstream as-is.

| Id | Defect fixed | Function (file), commit |
| --- | --- | --- |
| X1 | Off-thread visual create/delete race in the model pool | `CModelPool` (`Layers/xrRender/ModelPool.cpp`, `.h`); `2455735d6` |
| X2 | x64 stack overwrite: LZO wrote an 8-byte length into a `u32` | `rtc9_compress` / `rtc9_decompress` (`xrCore/rt_compressor9.cpp`); `a241ff0a8` |
| X3 | CRC32 differed across CPUs (the SSE4.2 path computes CRC-32C), so the HELLO fingerprint could not compare; costs a slower CRC and one shader-cache rebuild | `crc32` (`xrCore/crc32.cpp`); `80fccc934` (accepted earlier) |
| X4 | Use-after-free of four cached best-item pointers after a drop | `CAI_Stalker::OnItemDrop` (`ai_stalker_fire.cpp`); `46937320f` |
| X5 | Dangling dialog in the main-menu render list | `CUIDialogWnd::~CUIDialogWnd` (`UIDialogWnd.cpp`), `CDialogHolder::CleanInternals` (`UIDialogHolder.cpp`); `bae7a52a3` |
| X6 | Tutorial sequencer forwarded input to a receiver cached at start | `CUISequencer` `ForwardTarget` (`UIGameTutorial.cpp`), `~CLevel` (`Level.cpp`), `start_tutorial` (`level_script.cpp`); `059b4ab01` |
| X8 | Release `R_ASSERT(attached_objects().empty())` when a torch's parent dies first | `CTorch::net_Destroy` (`Torch.cpp`); `26d061aac` (medium confidence) |
| X9 | Null deref when a weapon owner has no kinematics | `CWeapon::UpdateXForm` (`Weapon.cpp`); `9a008ec94` |
| X10 | Crash on hybrid-GPU gamma when `GetContainingOutput` fails | `CGammaControl::Update` (`xr_effgamma.cpp`); `f4f1c5d87` |
| X12 | `erase(end())` and null deref on a reject for an unknown item | `CInventoryBox::OnEvent` (`InventoryBox.cpp`); `ea1ce7f19` |
| X13 | Dangling car `Owner` after the driver is relcased | `CCar::net_Relcase` (`Car.cpp`); `e230ced38` (medium confidence) |
| X14 | Over-read of malformed event packets; destroy cascades overrunning the 16 KB pack (large-stash crash) | `NET_Event::import`, `NET_Queue::insert` (`NET_Queue.h`), `CLevel::ClientReceive` `M_EVENT_PACK` (`Level_network_messages.cpp`), `xrServer::Process_event_destroy` (`xrServer_process_event_destroy.cpp`); `17577c849` |
| X15 | Path strings freed while level-load readers held them (now leaked, a few bytes per level change) | `FS_Path::_set` (`LocatorAPI_defs.cpp`); `8c21404f6` |
| X16 | Null derefs: `__game_time` with no level, uninitialised `CUIMap::hoveredMap` | `xr_time.cpp`, `ui/UIMap.h`; `8385f8992`, `fee04c037` |
| X17 | Upstream removed `PROF_WORKER_THREAD` but still calls it from six files; it is defined as `xrProfiler::RegisterWorker()` in Optick builds and empty otherwise | `profiler.h`; merge of 2026.11.27 |
| X18 | A negative `DamageStaggerTimeFactor` wrapped to a huge lock time | `CBaseMonster::HitEntity` → `CActor::lock_accel_from_monster_hit` (`base_monster_feel.cpp`); `0fbaa748c` |
| X19 | Mass set on an active body never reached ODE | `CPHElement::setMass` (`PHElement.cpp`); `4b1c6f38a` (medium confidence) |
| X20 | `start` accepted while a quit was queued | `start` command (`xr_ioc_cmd.cpp`); `bf3e15315` |
| X21 | `clear()` logged a Lua error per pending key despite `no_warning` | `CClientSpawnManager::remove` (`client_spawn_manager.cpp`); `5857c05f8` |
| X22 | hud_adjust zoom and scope suppression applied to every rebuilt weapon, not the one in hand (3DSS) | `CWeapon::HudAdjustTargetsThis` (`Weapon.cpp`); `4527af13b` |
| X24 | Map locations updated twice a frame when the save dialog double-pushed its delegate | `CMapManager::Update` (`map_manager.cpp`); `5592e77ac` |
| X26 | A click elsewhere left an edit box uncommitted | `CDialogHolder::IR_UIOnKeyboardPress` (`UIDialogHolder.cpp`); `dcacad3ac` (medium confidence) |
| X27 | A dead actor's sight turned a poltergeist into a crow | `CPoltergeist::UpdateCL` (`poltergeist.cpp`); `53c875c4c` (medium confidence) |
| X28 | An NPC-held flare or flashlight could attach to the player HUD | `CFlare::OnStateSwitch` (`flare.cpp`), `CFlashlight::OnStateSwitch`; `5e2d602e5` (low confidence) |
| X29 | A dead poltergeist, or one whose actor died, left its last value in the actor's visibility map | `CPoltergeist::update_detection` (`poltergeist.cpp`), `SetActorVisibility(ID(), 0)` on a failed `check_work_condition`; `3029e05a5` (medium confidence) |
| X30 | A destroyed object cleared the `map_NETID` slot of another object holding its id; no effect on vanilla's own paths | `CObjectList::net_Unregister` (`xr_object_list.cpp`); `6e0503891` |
| X31 | Null deref when a manually dropped item has no holder | `CInventory::UpdateDropItem` (`Inventory.cpp`); `36c399cc7` |
| X32 | Any `CActor`'s destroy disarmed crash saving; now only the local actor's. Same in solo, which has one actor | `CActor::net_Destroy` (`Actor_Network.cpp`); `d9534c20f` |
| X33 | A monster asked only the `Actor()` singleton whether it sees the monster; now any `CActor` enemy. Same in solo, which has one actor | `CMonsterEnemyManager::enemy_see_me_now` (`monster_enemy_manager.cpp`); `4d057dd94` |
| X34 | A knife attached to any holder, or holstered by any, reset the player's sight globals and DOF; now only a zoomed weapon's zoom-out does, as `CWeaponMagazined` already required | `CWeapon::OnZoomOut` (`Weapon.cpp`); `3f478698a` |
| X35 | An underbarrel grenade was lost on an offline switch, and a non-default grenade type came back as the default one after any load. A weapon offline in grenade mode came back with the launcher's count as primary rounds, at an unchecked ammo-type index; now the launcher keeps them and the primary comes back empty (its rounds have no record). A weapon saved in grenade mode loaded its primary in the ammo type at the grenade's index, unchecked; `load` now takes type 0, the primary's own not being saved. `load`'s error message passed a `u32` to `%zu`. No format change: the record byte was already in `STATE_Write` | `CWeaponMagazinedWGrenade::net_Export` (writes `a_elapsed_grenades` on the weapon's CSE in normal mode), `net_Spawn` (rebuilds `m_magazine2`; grenade-mode spawn with no blob), `load` (`WeaponMagazinedWGrenade.cpp`); `CWeapon::net_Spawn` ammo-type bounds check (`Weapon.cpp`); `209af3f53`, `b43556dd8` |
| X36 | A non-modular weapon with several `scopes_sect` entries came back from an offline switch with the first scope's name, zoom and texture, and detached as that scope; an out-of-range saved index was read unchecked. The CSE index now wins over the blob's for every weapon (a CSE 0 keeps the blob's). Extends E2 to every weapon; format in S1 | `CWeapon::net_Spawn` (`Weapon.cpp`); `8f1678650` |
| X37 | A capture accepted any bone that had a callback param, and every stalker's `bip01_head` carried the look-at callback (`BoneCallback`, param the stalker), so grabbing a stalker corpse's head cast that param to a `CPhysicsElement`; and a model without the bone indexed bone instances with `BI_NONE`. A capture now takes a bone only with a physics callback and a param. The look-at callback is set only for a living stalker (a corpse's head belongs to the ragdoll `in_NetSpawn` has just activated) and only when the model has the bone †. Same in solo | `can_capture` (`xrPhysics/PHCaptureInit.cpp`), `CAI_Stalker::net_Spawn` (`ai_stalker.cpp`) |
| X38 | Sharing a squad mate's memory of a destroying enemy wrote through a null visible-object entry (upstream PR 783) | `CMemoryManager::make_object_visible_somewhen(enemy, source)` (`memory_manager.cpp`) |
| X39 | Keys typed into a focused edit box also fired binds: the `level_input` functors (`on_before_key_*`), the actor key callbacks (`on_key_*`), the inventory sort hotkeys, Pause, the console key (also a typed character, ё on a Russian layout) and the quick save/load scripts all ran before the UI, and `CUICustomEdit` shadowed `DIK_GRAVE` with a no-op callback. While a dialog's focused `CUICustomEdit` has the keyboard, a keyboard press, hold, and the release of a press so diverted now go to the UI only; the screenshot key still works. The main menu's console key types into a focused field instead of opening the console, and `DIK_GRAVE` reaches `line_edit_control`'s character translation. Mods that catch hotkeys inside their own text dialogs through `on_key_press` lose them while a field is focused † | `CLevel::IR_OnKeyboardPress` / `Release` / `Hold` / `IR_OnActivate` (`Level_input.cpp`), `CDialogHolder::IsTextInputFocused` (`UIDialogHolder.cpp`), `CUICustomEdit::HasInputFocus` / `Register_callbacks` (`ui/UICustomEdit.h`, `.cpp`), `CMainMenu::IR_OnKeyboardPress` (`MainMenu.cpp`) |

## Owed

An ungated edit found later goes here as an `L` row (edit, function and commit, solo or
host effect, fix) until it is gated, recorded in a section above, or restored.

| Id | Edit | Function (file), commit | Effect | Fix |
| --- | --- | --- | --- | --- |
| L8 | Bloodsucker grab animation registered as required | `CAI_Bloodsucker::Load` (`bloodsucker.cpp`), `eAnimCapturePrepare` / `vampire_`; `17f7d3036` | `CControlAnimationBase::UpdateAnimCount` fails its `R_ASSERT2` on a visual without `vampire_0`, solo included; every base-game set has the clip, so only a mod visual can hit it † | register it as `target_may_not_exist` |

## Open decisions

L8: make the animation optional, or accept the row.
