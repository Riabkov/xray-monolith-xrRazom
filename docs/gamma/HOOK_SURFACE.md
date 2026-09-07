# xrRazom vanilla hook surface (for GAMMA compat investigation)

Inventory of every point where xrRazom touches vanilla Anomaly, ordered by how badly a GAMMA
mod colliding with it would hurt. Generated 2026-07-02 from the repo; regenerate the monkey-patch
list with:

```
grep -oE '^[ \t]*[a-z_0-9]+\.[A-Za-z_0-9:.]+[ \t]*=[ \t]*function|local[ \t]+_?orig[a-zA-Z_0-9]*[ \t]*=[ \t]*[a-z_0-9]+\.[A-Za-z_0-9.]+' xrRazom/gamedata/scripts/xrr_patch_*.script
```

## Collision model (read first)

Three distinct failure modes, in decreasing severity:

1. **Full-file script override collision.** Two gamedata sources ship the same `.script` filename;
   only one wins (deployment/VFS order decides). The loser's behaviour vanishes silently.
2. **Monkey-patch target drift.** xrRazom patches `module.func` at runtime. If a GAMMA mod
   *replaces the module file* with one where the function is renamed, resignatured, or semantically
   different, our patch either errors at load (`nil` target) or silently wraps the wrong logic.
   If a GAMMA mod *also monkey-patches* the same function, chaining is usually fine — unless it
   overwrites without calling the original, or ordering matters (who wraps whom).
3. **Additive callback registration.** `RegisterScriptCallback` is multi-subscriber; other mods
   registering the same callbacks is normal and safe. Risk is only semantic (a mod firing a
   callback in a non-vanilla context we didn't anticipate).

## Session gating contract (read second)

Every patch decides twice: whether to install, and whether to act. Which predicate is legal
depends on which of the two you are answering.

| Predicate | True at `on_game_start`? | Use for |
| --- | --- | --- |
| `XrrIsConnected()` / `XrrIsClient()` | yes on a peer — it connected at the main menu | install-time *and* call-time peer gates |
| `XrrIsHosted()` | **no on the world entry you load into** | call time only |
| `XrrWillHost()` | yes | install-time host gates |

`XrrIsHosted()` reads the listen socket, which `maybe_host_auto_start` opens off
`CActor::UpdateCL` — measured 25.6 s after `on_game_start` on a GAMMA load, and never before it.
The failure is intermittent rather than absent: the script VM is rebuilt on every world entry
while the socket outlives a level change, so an install-time `if not XrrIsHosted() then return end`
skips entry 1 and installs on entries 2, 3, 4… Behaviour then depends on whether the player has
changed level since loading.

**Prefer gating at call time**, inside the wrapper — the house convention (`xrr_patch_zcp.script`,
~30 sites in `xrr_patch_common.script`); it leaves the mod's callback registration and dispatch
order alone and is immune to the above. `XrrWillHost()` (`XrrNet():WillHost()`, intent + state,
sharing its test with `maybe_host_auto_start`) is for installs that cannot be gated per call.

## Tier 0 — engine and session-level (breaks the session, not a feature)

- **Modded exes.** xrRazom IS a xray-monolith fork; GAMMA ships its *own* modded exes with
  engine additions many GAMMA mods depend on. Any GAMMA mod requiring an engine feature absent
  from our fork breaks regardless of sync. First investigation task: diff GAMMA's modded-exes
  feature set against ours (see `README-modded-exes.md` at repo root for our baseline).
- **Config fingerprint.** HELLO carries CRC32 over the entire merged `pSettings`
  (`xrr_local_config_fingerprint()`, `src/xrGame/xrRazom/net/xrr_net_handshake.cpp`). Host
  hard-rejects a peer with a different fingerprint. Consequence: both installs must have a
  *byte-identical merged config set* — same GAMMA version, same addon selection, same MO2 load
  order. This is a safety net (config-divergent installs can't even join), not a compat risk —
  but any MCM/runtime-*generated* ltx that differs per machine would make joining impossible.
  Verify GAMMA produces no machine-local config that lands in `pSettings`.
- **DXML.** GAMMA uses DXML (runtime XML injection) heavily. We have `DXML.md` at repo root —
  check whether our engine build carries the DXML hooks GAMMA's version expects.

## Tier 1 — full-file vanilla script overrides (silent-loser collisions)

Files in `xrRazom/gamedata/scripts/` that replace vanilla scripts wholesale:

| File | Why we override | Collision likelihood in GAMMA |
| --- | --- | --- |
| `ui_main_menu.script` | Host/Join UI + `PendingError()` polling in `Update` | **High** — menu rework mods are common |
| `tasks_stash.script` | Stash-task functor sync | Medium — task mods may ship it |
| `tasks_pump_station_defense.script` | Defense-mission sync | Low |

For each: determine whether any GAMMA mod ships the same file, which copy wins under the actual
deployment model (xrRazom deploys loose into `gamedata/`; GAMMA runs through MO2's VFS — resolve
the priority question empirically, don't assume), and whether our override must be rebased onto
GAMMA's version.

## Tier 2 — monkey-patched vanilla functions in GAMMA-rework hotspots

These vanilla modules are **known to be replaced or heavily rewritten by GAMMA itself**
(repair/crafting/parts economy is GAMMA's core identity). Our patches here are the most likely
to hit target drift:

- `xrr_patch_workshop.script` → `item_cooking.UICook.OnCook`, `item_repair.UIRepair.OnRepair`,
  `ui_workshop.UIWorkshopCraft.Craft`, `ui_workshop.UIWorkshopRepair.Repair`
  (it does **not** wrap `item_parts.set_parts_con`: that write is observed through the
  `se_save_var` wrap below, which every `set_parts_con` call goes through)
- `xrr_patch_se_store.script` → **`_G.se_save_var`** — both roles, the runtime voice for the
  Lua per-object store; C++ classifies each write into the channel owning the entity class
  (`docs/plans/xrr_parts_ownership.md`). Wraps the global, so a mod that *replaces*
  `se_save_var` after us silently removes the voice.
- `xrr_patch_client.script` → `item_parts.evaluate_parts` (peer-side ownership gate: evaluate only
  actor-parented items; host-owned tables arrive over the wire — mods that *replace*
  `evaluate_parts`, e.g. Anti Savecum / Loot Stabilizer, are why the original is captured in
  `apply()` rather than at file scope), `item_parts.func_disassembly`,
  `trade_manager.update`, `itms_manager.new_game_equippment`
- `xrr_patch_currency.script` → `inventory_upgrades.prereq_functor_a` / `question_repair_item`,
  `utils_ui.UICellItem.Check_TradeMode`, `ui_inventory.UIInventory`, `ui_companion_inv`,
  `ui_mm_faction_select.UINewGame.UpdateMoney`, `pda.get_stat`
- `xrr_patch_common.script` → `death_manager.decide_items_to_keep` (GAMMA loot economy),
  `xr_combat_ignore.is_enemy` / `ignore_enemy_by_overrides` (GAMMA combat/AI addons),
  `xr_sound.set_sound_play` (ordering fix — sound-activator mods touch this),
  heli `is_enemy`/`on_hit`, `sr_timer.set_scheme`, `dialogs.relocate_money_to_actor`
- `xrr_patch_quest_story_effects.script` → **`xr_logic.pick_section_from_condlist`** — the
  hottest function in the scripting layer; many mods wrap it. Chain-order sensitive.

## Tier 3 — monkey-patched quest/dialog/task surface

Quest sync rides these; GAMMA's added questlines (DRX-based, Arrival, etc.) run *through* the
same functions, so drift here breaks quest sync for modded quests specifically:

- `xrr_patch_quests.script` → `axr_task_manager.generate_available_tasks`,
  `task_manager.task_callback`, `news_manager.send_task`, ~12 `dialogs.*` task functors,
  `xr_conditions.actor_has_item*`, `task_giver_alive`, `mob_trade.GetTalkingNpc`,
  `actor_menu.set_fade_msg`
- `xrr_patch_quest_drx.script` → `dialogs.drx_sl_give_*`, `xr_effects.drx_sl_*` (GAMMA uses DRX
  heavily — verify GAMMA's DRX version matches what we patched)
- `xrr_patch_quest_spawns.script` → `mlr_utils.spawn_item`, `xr_effects.spawn_*` story spawns
- `xrr_patch_quest_story_dialogs.script`, `xrr_patch_task_guards.script` (`xr_effects.setup_bounty_task`)
- `xrr_quest_reward.script`, `xrr_quest_serialize.script` — serialise task state; new GAMMA task
  types with non-vanilla task-table shapes are the risk.

## Tier 4 — monkey-patched world/interaction surface

- `xrr_patch_activatables.script` → `bind_campfire.*`, `itms_manager.use_guitar/use_harmonica`,
  `ph_door.try_to_open/close_door`
- `xrr_patch_anomalies.script` → `bind_anomaly_zone.anomaly_zone_binder.net_spawn` (dynamic-anomaly
  mods in GAMMA touch this binder)
- `xrr_patch_mines.script` → `txr_mines.mine_killer`; `xrr_patch_routes.script` → `txr_routes.list_map`
- `xrr_patch_effects.script` → `level.add/remove_cam_effector`, `add/remove_pp_effector`,
  `set_pp_effector_factor`, ~10 `xr_effects.*` (cam/postprocess/sound replication)
- `xrr_patch_weather.script` → `bind_stalker_ext.anabiotic_callback*`, `ui_sleep_dialog.dream_callback*`
- `xrr_patch_pda.script` / `xrr_patch_encyclopedia.script` → `pda.calculate_rankings` + rankings
  functors, `ui_pda_npc_tab`, `actor_menu.set_notification`, `enc.set_article`
- `xrr_patch_companions.script` → `dialogs_axr_companion.become_actor_companion` /
  `remove_companions_from_squad` (GAMMA companion overhauls exist)
- `xrr_patch_disguise.script` → `gameplay_disguise.hud_update`
- `xrr_patch_meet.script`, `xrr_patch_warfare.script`, `xrr_patch_client.script` AI-adjacent bits
  (`utils_obj.try_go_*`, `task_functor.spy_task_target_functor`, `xr_effects.bar_arena_teleport`,
  `game_relations.reset_all_relations`, binder `update`/`save_state` wrappers)

## Tier 5 — additive script callbacks (safe; listed for completeness)

`RegisterScriptCallback` subscriptions across xrr scripts: `actor_on_update` (×8),
`actor_on_first_update` (×4), `actor_on_item_use/drop/take_from_box`, `actor_on_interaction`,
`actor_on_before_hit`, `actor_on_info_callback`, `actor_on_sleep`, `actor_on_stash_remove`,
`actor_on_weapon_zoom_in`, `actor_on_net_destroy`, `actor_on_achievement_earned`,
`npc_on_death_callback`, `on_game_load`, `on_level_changing`, `on_option_change`,
`on_before_save_input`, `on_before_load_input`, `on_console_execute`, `on_localization_change`,
`GUI_on_show`, `save_state`/`load_state`.

xrRazom also *emits* callbacks of its own (`AddScriptCallback` in `xrr_net_server.script`),
for events vanilla has no contract for. The one mod patches most often need:

- `xrr_on_peer_item_take(avatar_id, item_id)` — host only, a peer's ground pickup, fired
  **before** the possession transfer on the live free-standing item. For host bookkeeping a
  mod keys on the item (loot-spot tables, trackers, quest latches); a handler may bake the
  item synchronously (`set_condition` / `set_remaining_uses` / `ammo_set_count`) and the
  change reaches the taker ahead of its take. Never replay `actor_on_item_take` from it:
  the taker's own machine already ran everything actor-local. Design and the handler
  survey: `docs/plans/xrr_peer_item_take_seam.md`.

## Tier 6 — C++ sync-domain assumptions (what "custom mechanics" can violate)

Each `src/xrGame/xrRazom/sync/xrr_<domain>_sync.*` replicates one vanilla subsystem: container,
trade, pda, physics, artifact, telekinesis, heli, relation, route, encyclopedia, achievement,
world objects. Plus `ai/xrr_ai_broadcast.*` (per-tick NPC state) and mirror/ + player/. A GAMMA
mod that adds a *new* stateful mechanic outside these domains simply won't replicate (peer
desync, not crash). A mod that changes *how* a covered domain works (e.g. new item interaction
path that bypasses the callbacks we ride) breaks the sync silently.

**Mirror-brain containment (AI mods):** peer-side mirrors are local `CAI_Stalker` clones driven
by host state; host is authoritative. AI mods on the host are captured by the outcome sync. The
danger is peer-side: any GAMMA AI/scheme mod whose Lua logic activates on mirror NPCs runs a
second brain. Investigate how mirrors suppress vanilla scheme activation (mirror/ + `xrr_is_mirror_npc`
guards) and whether GAMMA AI mods hook NPC binders/schemes at points those guards don't cover.
Same for `xrr_is_player_dummy` and host-side proxy stalkers (e.g. mods that loot corpses, give
items to companions, or iterate all stalkers).

**Engine files with xrRazom injection points** (a GAMMA engine-feature diff must preserve these):
`Level_start.cpp`, `Level_Bullet_Manager.cpp`, `Actor.cpp`, `Actor_Network.cpp`,
`CustomMonster.cpp`, `entity_alive.cpp`, `alife_update_manager.cpp`, `alife_storage_manager.cpp`,
`CGameObject::net_Spawn`, `CEntityAlive::Die`, `CSoundPlayer::play()` — all via
`xrr_engine_bridge.h` free functions.
