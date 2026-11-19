# Engine divergence from upstream

Every engine change that runs without a co-op session, measured against upstream MT `871e24912`
(release 2026.10.11). The kinds — co-op hook, engine fix, engine feature, and the stricter format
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
- [Owed](#owed) — ungated edits that must be gated or restored (none open).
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
| E7 | Debug and tuning commands in release | `CCC_XrrGoto`, `CCC_XrrWoundedDebug`, `CCC_XrrNetSim`, `xrr_phase_assert` (`CCC_XrrUnsavedInteger`) (`console_commands.cpp`), the attachment tuner (`UIGameSP.cpp`, `attachable_item.cpp`, `dbg_adjust_attachable_item`); `49c6562cd`, `12ba633d7`, `ddea217ee` | The release console gains a teleport, a forced wounded state and a network simulator; the tuner hooks every key press and render, inert until an item is picked (upstream keeps it under `#ifdef DEBUG`). `xrr_*` settings persist in `user.ltx`, except `xrr_phase_assert` (an illegal session-phase edge asserts; never saved, so the compiled default decides every launch). User decision 2026-11-10: available everywhere, like any console cheat | accepted |
| E8 | Crash and window tooling | `xrDebug::do_exit` / `show_fatal_window` (`xrDebugNew.cpp`), `UnhandledFilter` / `save_mini_dump`, `-no_focus` (`xrParams.h`, `HW.cpp`, `dx10HW.cpp`, `Device_create.cpp`, `device.cpp`, `Device_Initialize.cpp`, the startup splash in `x_ray.cpp`); `54014043d`, `989aad481`, `315ec0877` | The fatal dialog has selectable text and a Copy button; `-full_dumps` and `-no_focus` are opt-in launch flags. User decision 2026-11-10 | accepted |
| E9 | Lua surface | `adopt_dx10sampler` (`dx10ResourceManager_Scripting.cpp`), `ApplyItemEffects` (`ActorCondition.h`); `a7af67769` | 17 shader sampler methods upstream left commented out, and a new actor-condition binding; nothing calls them unless a script does. User decision 2026-11-10 | accepted |
| E10 | auto_load miss cache | `CScriptEngine::no_file_exists` / `add_no_file` (`script_engine.cpp`); `b99d05f98` | Remembers every missing global name, not only the last: fewer registry probes, but the set grows without bound until the VM unloads. User decision 2026-11-10 | accepted |
| E11 | Branding and key actions | `CStringTable::Init` (`string_table.cpp`), `kXRR_TAG` / `kXRR_CHAT` (`xr_level_controller.h`) | The version line and load header carry the xrRazom version; two bindable actions sit before `kLASTACTION`, no-ops off-session | accepted |

## Co-op runtime that also runs in solo

One exe serves solo and co-op, so some co-op machinery runs in every game. None of it changes what a
solo player sees except R6, whose row lists three small solo differences and a ~130-line hunk in
`update_detection` that every upstream merge has to carry. R1–R4 were accepted 2026-11-10 as the cost of one exe. R3 cannot be session-gated: scripts load before any
session exists, and host and peer must run identical sources.

| Id | What runs | Function (file), commit | Cost | Status |
| --- | --- | --- | --- | --- |
| R1 | Steam and GNS start at every launch | `InitEngine`, `destroyEngine`, `Startup` (`xrEngine/x_ray.cpp`); `d26df4753`, `f41361e3d` | Steam API init with `+connect` parsing, GNS init with an async relay warm-up, both shut down at exit; `XrrNetManager` exists in solo, so the session predicates (`xrr_is_host_session()`, `xrr_is_peer_session()`) read false there | accepted |
| R2 | The per-frame tick | `xrr_tick` in `CActor::UpdateCL` (`Actor.cpp`), `xrr_menu_tick` in `CMainMenu::OnFrame`; `cefab0eca` | `XrrNetManager::update` every solo frame and every main-menu frame; each sub-tick returns early off-session. `xrr_apply_world_create` also runs on every load (resets the id-space generation) | accepted |
| R3 | Mod script rewrites | `CScriptStorage::reinit` / `do_file` (`script_storage.cpp`) → `xrr_rewrite_script_source`; `1819f105b` | Every script load applies the `configs\xrr_rewrites\*.ltx` exact-string rewrites (gamma_ai, nta, silent_kills, trader_autoinject, useful_idiots) and adds a `package.loaders` searcher. The rewritten text keeps solo semantics, but solo runs rewritten mod source with a Lua call per rewritten check | accepted |
| R4 | Per-event bookkeeping | `xrr_vehicle_is_kinematic` per `PhDataUpdate` step, car / car-weapon / damage maps (`Car.cpp`), `xrr_on_alife_entity_release`, `xrr_on_object_net_spawn`, missile / heli / artifact sets, `TransferInfo` → `send_info_portion` | A hash lookup or set insert per event; the actor's info portions build a writer addressed to zero peers | accepted |
| R5 | Name-translation map | `TranslateName` (`xrServer_Objects_ALife_Monsters.cpp`) → `xrr_note_name_translation`; `bca999231` | A lock and a map insert per translated name (capped at 8192); names translate at NPC load, often before a session starts, so the map must fill regardless | accepted |
| R6 | Per-player poltergeist detection, psy-hit target, monster enemy memory | `CPoltergeist::update_detection`, `apply_local_detection_effect` (`poltergeist.cpp`; `3029e05a5`); `CControllerPsyHit` (`controller_psy_hit.cpp`; `e0d83b836`), `CController::net_Relcase` (`17f7d3036`); `CMonsterEnemyMemory::update`, `find_best_enemy` (`monster_enemy_memory.cpp`; `e0d83b836`) | Solo takes vanilla's answer: the only candidate is the actor. Left over: the tint threshold is `factor > 0.001` for vanilla's `level > 0.01`, the same at `detection_success_level = 10` and different only for the black poltergeist (`0.0`) below level 0.01; `death_glide_start` draws the fire particles before hiding the HUD and starts the sound after the weapon block, in one frame; a dead actor no longer feeds sound memory. User decision 2026-11-11. `update_detection` is a ~130-line hunk in an upstream function, a merge cost | accepted |
| R7 | Config file record for the HELLO diff | `CInifile::record_loaded_file` (`xrCore/Xr_ini.cpp`), `CInifile::s_record_loaded_files` set around `pSettings` construction in `InitSettings` (`xrEngine/x_ray.cpp`) and `reload_system_ini` (`script_ini_file_script.cpp`); `9c5fdf4fe` | Once at boot, a CRC32 (CR bytes skipped) and a map entry per file `pSettings` opens; read only by `xrr_local_config_manifest` (`net/xrr_net_handshake.cpp`). `pSettings` exists before any session, so it records regardless; no other ini records. User decision 2026-11-11 | accepted |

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
| X7 | A detached child kept keyboard capture | `CUIWindow::DetachChild` (`ui/UIWindow.cpp`); `1b081e0fe` |
| X8 | Release `R_ASSERT(attached_objects().empty())` when a torch's parent dies first | `CTorch::net_Destroy` (`Torch.cpp`); `26d061aac` (medium confidence) |
| X9 | Null deref when a weapon owner has no kinematics | `CWeapon::UpdateXForm` (`Weapon.cpp`); `9a008ec94` |
| X10 | Crash on hybrid-GPU gamma when `GetContainingOutput` fails | `CGammaControl::Update` (`xr_effgamma.cpp`); `f4f1c5d87` |
| X11 | Null deref on a trade or reject event for a vanished object | `CAI_Trader::OnEvent` (`ai_trader.cpp`); `97f29d5c8` |
| X12 | `erase(end())` and null deref on a reject for an unknown item | `CInventoryBox::OnEvent` (`InventoryBox.cpp`); `ea1ce7f19` |
| X13 | Dangling car `Owner` after the driver is relcased | `CCar::net_Relcase` (`Car.cpp`); `e230ced38` (medium confidence) |
| X14 | Over-read of malformed event packets; destroy cascades overrunning the 16 KB pack (large-stash crash) | `NET_Event::import`, `NET_Queue::insert` (`NET_Queue.h`), `CLevel::ClientReceive` `M_EVENT_PACK` (`Level_network_messages.cpp`), `xrServer::Process_event_destroy` (`xrServer_process_event_destroy.cpp`); `17577c849` |
| X15 | Path strings freed while level-load readers held them (now leaked, a few bytes per level change) | `FS_Path::_set` (`LocatorAPI_defs.cpp`); `8c21404f6` |
| X16 | Null derefs: script file list `Size()`, `__game_time` with no level, uninitialised `CUIMap::hoveredMap` | `fs_registrator_script.cpp`, `xr_time.cpp`, `ui/UIMap.h`; `0c1fcdb4f`, `8385f8992`, `fee04c037` |
| X17 | Optick builds registered a scope per pool task (Optick UAF); empty in shipping builds | `PROF_WORKER_THREAD` (`profiler.h`); `b69d32dcd` |
| X18 | A negative `DamageStaggerTimeFactor` wrapped to a huge lock time | `CBaseMonster::HitEntity` → `CActor::lock_accel_from_monster_hit` (`base_monster_feel.cpp`); `0fbaa748c` |
| X19 | Mass set on an active body never reached ODE | `CPHElement::setMass` (`PHElement.cpp`); `4b1c6f38a` (medium confidence) |
| X20 | `start` accepted while a quit was queued | `start` command (`xr_ioc_cmd.cpp`); `bf3e15315` |
| X21 | `clear()` logged a Lua error per pending key despite `no_warning` | `CClientSpawnManager::remove` (`client_spawn_manager.cpp`); `5857c05f8` |
| X22 | hud_adjust zoom and scope suppression applied to every rebuilt weapon, not the one in hand (3DSS) | `CWeapon::HudAdjustTargetsThis` (`Weapon.cpp`); `4527af13b` |
| X23 | Windowed `rsAlwaysActive` load ended in a pause nothing released | `CRenderDevice::End` (`device.cpp`); `9bd968234` |
| X24 | Map locations updated twice a frame when the save dialog double-pushed its delegate | `CMapManager::Update` (`map_manager.cpp`); `5592e77ac` |
| X25 | Hit-redirect fields uninitialised; the bias setter reset them | `CEnemyManager` ctor, `set_visible_enemy_bias` (`enemy_manager.cpp`); `8f0b48544` |
| X26 | A click elsewhere left an edit box uncommitted | `CDialogHolder::IR_UIOnKeyboardPress` (`UIDialogHolder.cpp`); `dcacad3ac` (medium confidence) |
| X27 | A dead actor's sight turned a poltergeist into a crow | `CPoltergeist::UpdateCL` (`poltergeist.cpp`); `53c875c4c` (medium confidence) |
| X28 | An NPC-held flare or flashlight could attach to the player HUD | `CFlare::OnStateSwitch` (`flare.cpp`), `CFlashlight::OnStateSwitch`; `5e2d602e5` (low confidence) |
| X29 | A dead poltergeist, or one whose actor died, left its last value in the actor's visibility map | `CPoltergeist::update_detection` (`poltergeist.cpp`), `SetActorVisibility(ID(), 0)` on a failed `check_work_condition`; `3029e05a5` (medium confidence) |
| X30 | A luabind object built inside a coroutine (a Lua class on a wrapped C++ class, a Lua instance table) kept the coroutine's `lua_State*`; once the coroutine was collected, releasing the object, at the latest in the next world entry's `lua_close`, ran Lua API calls on freed memory | `luabind::open`, `detail::get_main_thread` (`luabind/src/open.cpp`), `weak_ref::impl::impl` (`luabind/src/weak_ref.cpp`), `lua_reference::set` (`luabind/detail/ref.hpp`): both keep the main thread; (medium confidence) |

## Owed

None open. An ungated edit found later goes here as an `L` row (edit, function and commit, solo or
host effect, fix) until it is gated, recorded in a section above, or restored.

## Open decisions

None: every row has a status and none has work left.
