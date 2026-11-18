# Early Lua review (code written 2026-04-19 – 06-30)

Status: a fix batch is in the working tree, uncommitted and not run in-game (see **Fix batch** at the end). Measured at `7f5da1bf5` (after PR 105).
Scope: `xrRazom/gamedata/scripts/**/*.script`. C++ was not reviewed.
Rows already in `lua_to_cpp_audit.md` are not repeated here. Nothing was run in-game. **V** = the claim was re-checked against the code after the review. Everything else was traced by a reviewer but not re-checked.

## How much survives

Lines are counted with `git blame -w -C -C`, leaving out blank and `--` comment lines.

- **All 116 scripts:** 20,414 code lines, of which 6,744 (33%) date from before July.
- **The 36 scripts created before July:** 6,513 of 11,651 lines (56%) are still original. The 58 later scripts hold only 231 early lines between them, most of them in `xrr_menu` (74).
- **April files are included.** Seven scripts date from April: `xrr_net_client`, `xrr_net_server`, `xrr_callbacks`, `xrr_core`, `xrr_patch_client`, `tasks_stash`, `tasks_pump_station_defense`.

| Script | Early / code lines |
|---|---|
| xrr_patch_quests | 782 / 1672 |
| xrr_net_client | 626 / 1093 |
| tasks_pump_station_defense | 420 / 420 (vanilla copy) |
| xrr_ui_peer_faction | 404 / 426 |
| xrr_patch_pda | 396 / 539 |
| xrr_patch_anomalies | 379 / 458 |
| xrr_patch_meet | 349 / 521 |
| xrr_patch_weather | 344 / 552 |
| xrr_patch_effects | 270 / 279 |
| xrr_patch_client | 224 / 715 |
| xrr_patch_common | 197 / 911 |
| xrr_patch_radio | 191 / 207 |
| xrr_patch_quest_drx | 186 / 223 |
| the other 23 | < 170 each |

## Bugs

| # | Where | Failure | |
|---|---|---|---|
| B1 | `xrr_quest_reward` `extract` | It splits `reward_item` only on `,` and understands only `sec:N`. Vanilla `parse_names` splits on any punctuation. GAMMA's New Storylines and Additional Storylines fixes ship rewards such as `mesh_nagr_18:mesh_nagr_15`. The peer is handed that whole string as one section, which reaches `xrr_spawn_section_into_actor`. Nothing on that path checks that the section exists (`extract_uses` strips only `__N`), so it hits `spawn_item`'s `R_ASSERT3 "Cannot find item with section"`, which is live in every build: **the peer crashes** when such a task completes. The 1.4 New Storylines hotfix does not touch this path. A second issue: it re-evaluates the condlist after `on_complete`, so the pick can differ and `%effects%` run twice. | V |
| B2 | `xrr_patch_pda` ranking wrapper, `host_avatar_row` | It reads `pda.coc_ranking_list` and `pda.actor_rank_place`, which are file locals in `pda.script`, so the reads always return nil. Avatars never enter the host's leaderboard, and every avatar branch in `set_*` is unreachable. `player_sync.md` § PDA ranking describes behaviour that never happens. | V |
| B3 | `xrr_patch_routes` `open_route_wrapper` | `no_msg` is not relayed, so a silent batch (for example `unlock_routes_south`, about 18 routes) shows one news item per route on every peer. It also resends on every call, even when nothing opened. The fix changes the payload, so it needs a protocol bump. | V |
| B4 | `xrr_patch_radio` | `item_radio.clear_stash` is not wrapped. When the host loots an RF stash, peers keep beeping at it. When a peer loots one, the host's `RF_stashes` keeps it, and every later bulk sends it again. | V |
| B5 | `xrr_patch_inventory` | Its gate is `XrrIsConnected() or XrrIsHost()`, and `XrrIsHost()` is true in solo. So the send-money button shows in single-player, and a Close-on-missing-partner check runs every frame. | V |
| B6 | `xrr_net_client` `resolve_live_target` | Step 2 (`GetLocalItemIDByHostID`) is now only an existence check, so the section-checked step 3 never runs. A host target id that collides with a peer-allocated task shadow anchors on the wrong object, and nothing is logged. Fix: drop step 2. | V (mechanism) |
| B7 | `xrr_patch_client` peer phantom spawner | It dropped vanilla's `fighting_with_actor_npcs` condition and `psy_antenna.global_state` condition. Result: flagged creatures that are not fighting spawn phantoms within 30 m every 5 s, and mutants without the flag never spawn them inside the antenna. A one-line port won't do, because mirrors never fill that table; the mirror's `get_enemy()` carries the host's current enemy instead. | traced |
| B8 | `xrr_patch_quest_story_dialogs` psi helmets | Vanilla's body is copied instead of wrapped. GAMMA Economy charges 20,000 for the bad helmet; ours charges 10,000, **in solo too**. The added "already owned" early return also skips the charge and the task. | traced |
| B9 | `xrr_patch_quest_story_dialogs` `yan_ecolog_semenov_task_target_1` | It returns `tsk.current_target` on a peer, but only this same functor writes that field. The peer never gets the task marker. | traced |
| B10 | `xrr_patch_effects` `add_pp_effector` hook | `_relayed_pp` / `_relayed_cam` are cleared only by `remove_*`, and nothing resets them at session end. A pp effector that vanilla re-adds every tick without removing it (Sabaoth `psi.ppe` 15000) therefore reaches peers only once. | traced |
| B11 | `xrr_patch_quest_drx` `_G.xrr_cf_task_owner` | It lives only in memory and is reset on every `on_game_start`. After a host save/load or a level change during a peer's change-factions task, `drx_sl_change_factions` changes the **host's** faction. | plausible |
| B12 | `xrr_patch_weather` `OnWeatherChanged` | A `WEATHER_SYNC` that arrives during the peer's own surge or psi storm is dropped, not deferred, so the peer can stay on the old cycle. The else-branch (empty name → peer's own `select_weather`) cannot be reached, so delete it. | plausible |
| B13 | `xrr_patch_common` `wrap_reward("arena_give_reward")` | The vanilla function charges the actor rather than paying them. The host-side re-call with `(nil, nil)` errors and leaves `_capture` stuck. This only matters if the old arena's victory phrase can still be reached. | plausible |
| B14 | `xrr_patch_encyclopedia` `apply_section` | A note apply runs unmuted, so the "notes" stat counts on every recipient. Articles are muted. | plausible |
| B15 | `xrr_chat` | Chat open during a level change leaves the C++ `ChatSessionState::input_open` set, so the overlay stays in open mode. | plausible |

## Approach: solo play is changed ([CONTRIBUTING.md: baseline must be unchanged](../../CONTRIBUTING.md#engine-edits))

- `xrr_patch_quests` `_G.get_speaker = mob_trade.GetTalkingNpc` replaces vanilla for every solo caller: `inventory_upgrades`, `give_reward`, `tasks_fetch`. Wrap it, and answer with the peer's NPC only while the host is serving a peer's dialog.
- `xrr_patch_quests` `set_task_completed` / `_failed` / `_cancelled` replace vanilla without calling the original, so mod wraps are lost, in solo too. Inside `if XrrIsConnected()`, the `not XrrIsHost()` check is always true.
- `xrr_patch_quest_drx` `run_host_meet_gen` runs `disable_all_start_game_gates()` in solo, which removes the start-game dialog option after an `on_fail`.
- `xrr_callbacks` `xrr_first_update_guard` pcalls the whole first-update chain in solo, so errors lose their traceback. The later `fu_wrapper` already gates its pcall on `in_session`.
- The same pattern of pcall wrappers that swallow vanilla errors in solo appears in `xrr_patch_common` (danger evaluator, a per-NPC hot path), `xrr_patch_effects` `run_orig`, and `xrr_patch_encyclopedia` `unlock_and_verify`.
- `xrr_patch_anomalies` `patched_az_net_spawn` runs in solo, which in effect fixes a vanilla bug there. Either gate it or declare it a deliberate vanilla fix.
- `xrr_patch_mines` replaces `plant_bomb` and releases the item synchronously. Vanilla plants first, then releases on a 0 s time event, and the comment in our code says the opposite.
- `xrr_core` overrides:
  - `alife_create` (object form) drops `with_id`, which is latent because no caller uses it.
  - `alife_object` drops vanilla's loud bad-id log.
  - The missing `alife_release` unregister callback is already known.
- **Root cause of most of the solo-work rows:** `XrrIsHost()` is true in solo, and the early code uses it as "co-op host". This covers `on_emission_end_sync`, the weather `apply_host` sends, `rebuild_watch_sets`, the per-functor quest gates, `pulse_update_wrapper` (two luabind crossings per frame), `process_manual_capture_mp`, and the news-sound hook. The fix is the `XrrSessionActive` / `XrrHosting` / `XrrPeerCount` globals, as H2 did. One mechanical sweep covers all of them.

## Approach: copies instead of wraps (they clobber mods)

- **`tasks_stash.script`, `tasks_pump_station_defense.script`:** every gate in them is now covered by general mechanisms (`HOST_ONLY`, the `check_task` cut, `wrap_task_functors`). In GAMMA they undo QoL Pack's stash reroll / roubles / taskboard argument, and Quests Rebalance's reward artefacts. Their nil-guards also change solo. **Deleted, after confirming the cover:**
  - `drx_sl_create_quest_stash` and the pump-station status functor are in `HOST_ONLY`.
  - On a peer, `xrr_patch_quests` `CGeneralTask:check_task` nils `status_functor` for every task not in `xrr_local_tasks`.
  - `wrap_task_functors` answers the target functors.

  This overturns the audit's "rejected: only host gates" row.
- `xrr_patch_meet` `eva_evaluate` / `act_execute` are full copies that run when peers are present. They bypass PBA's wrap, so phantom-star / invisibility artefacts stop working on the host. Call `_orig` and add only the per-player part.
- `xrr_achievement_sync` `apply_local_rewards` / `unlock_msg` hand-copy vanilla's listener and 24 strings. The reason given for the copy (re-entry) went stale once `AchievementApplyScope` existed. Inside that scope, call `game_achievements[name.."_rewards"]()` instead.
- `xrr_patch_anomalies` `pulse_update_wrapper` re-implements vanilla. Its drift is already known (code issues S4).
- `xrr_net_server` `OnPeerQuicksaveRequest` copies `level_input.action_quick_save` and drops `is_hud_free`.
- `xrr_patch_disguise` `compute_item_factor` copies vanilla's formula. This is acceptable, because vanilla does not expose that value.

## Approach: two sources of truth

- `xrr_patch_pda` `PDA_INFO` + `_pda_cache` duplicate the PDA `info` se_object key that item sync already carries, and do it lossily. The `se_save_var` in `on_pda_info` sits outside the remote-apply guard, so it can overwrite the full copy and be voiced back to the host. `use_view` writes an invented `info`. The whole path looks removable.
- `xrr_quest_serialize` writes pstor with `save_var` directly, bypassing `xrr_pstor_apply_host_value` (merge rules, local-key filter). Its prefix `"^"..task_id` is unescaped, so `x_task_1` also ships the vars of `x_task_10`.
- `xrr_patch_radio` `resolve_local` / `_applied` / the `prev` swap are leftovers of id translation and can never fire. `_pending` never shrinks.
- `xrr_core` `SetGameLoaded(false)` in cleanup repeats the C++ `reset_session_flags`.

## Stale or dead

- `XrrDisguiseExposePenalty` always returns 0, so `rep_hit` is dead. `player_sync.md` step 3 describes a penalty the code does not apply.
- `_pda_cache` on the host is write-only. `is_actor` is always false on the wire.
- `db.actors`, `_G.GlobalLastPosition` and `drx_sl_current_task` (for every `drx_sl_*` task) are write-only.
- `peer_task_section_count` / `xrr_peer_item_count` are aliases of `party_item_count`. `GetTalkingNpc` has a dead numeric-netid path.
- `xrr_patch_currency` rebrands plain " RU" in prose; `rebrand_amount` already exists for this. The solo "UAH" rebrand is presumably deliberate.
- `xrr_peer_hud` runs in solo, sets distance text on a hidden field, and has a stale MCM comment.
- Dead branches and debug prints that fire on every solo load: the `on_game_load` faction/money logs, `stop_respawns` in `xrr_patch_client`.

## Clean

Every `Xrr*():Method` called from these scripts has a `def("…")` binding. No u64 netid passes through a Lua number. `IsPlayerDummy` is always given the local id.

The following had no findings: `xrr_ui_peer_faction` (strings complete in eng/rus/ukr), `xrr_patch_activatables` (PR 105 left nothing orphaned), `xrr_patch_teleport`, `xrr_patch_task_guards` (only the solo gate cost), `xrr_patch_companions`, `xrr_patch_workshop`.

## Withdrawn

- *"Heli launcher kill bonus never credited, because avatars have no `db.storage`"*: wrong. On the host, `xrr_callbacks` `heli_sync_proxy_targets` writes `db.storage[cid].object` for every avatar every 1.5 s.

## Suggested order

1. **B1** (peer crash in GAMMA storylines).
2. Confirm the `check_task` cut, then delete `tasks_stash` / `tasks_pump_station_defense`.
3. **B8** and the `get_speaker` / `set_task_*` replacements (solo changes).
4. The `XrrIsHost()`→globals sweep (fixes B5 and most solo-work rows at once).
5. **B2–B4, B6** (small, verified).
6. The meet/achievement copies → wraps.
7. The PDA_INFO removal (needs a design note: it removes a message).

## Fix batch (uncommitted, nothing run in-game)

**Fixed:** B1, B2, B3 (protocol 148), B4, B5, B6, B7 (the peer spawner reads the mirror's current enemy and the peer's own antenna state; verified in-game), B8, B9 (the override is deleted; the vanilla functor runs on the host), B10, B12, B14, B15.
- The meet evaluator, achievement rewards and psi helmets are now wraps or vanilla calls instead of copies.
- `get_speaker` / `GetTalkingNpc` / `set_task_*` are wraps.
- Both `tasks_*` overrides are deleted. The `check_task` peer cut was confirmed first.
- The `XrrIsHost()` → session-globals sweep is done across every file in this review.
- The dead and write-only items listed under "Stale or dead" are removed.

**Follow-up round:**
- **`PDA_INFO` removed.** Item sync's `info` key is the only source now. `SendPdaInfo` is removed outright, listed in `lua_api.md` "Changes since 1.4".
- **`DISGUISE_EXPOSE` `rep_hit` dropped.** It rides on protocol 148.
- **`actor_has_item*` are wraps.** They add the party count only when the original fails.
- **B11 fixed:** the owner is stored by netid and sent with `SendFactionSetTo`. A peer that is offline at completion still loses the change; that is logged. `SendFactionSet(conn)` is removed outright.
- **`xrr_quest_serialize` stays on `save_var`.** Routing it through the applier changes nothing for scalars, and vanilla's per-task tables never travel. The real fix moves that section onto `pstor_write_value`, which is open. Local-task keys are now skipped.
- **PR review round:**
  - `completion_need_by_sec` rebuilds the lazy watch sets.
  - The `xrr_core` `alife_object` / `alife_create` copies are deleted, so vanilla `_g` and its GAMMA overrides ("Log spam remover", "No logs") apply. The `alife()` guard's caller, `OnLoadLevel`, no longer exists.
  - The hidden HUD `distance` field stays: `slot_width` measures it.
- **Avatar wake radius for anomalies.** An avatar gets the player's verdict from `patch_anomaly_before_activate_proxy_bypass`, and `CCustomZone::shedule_Scale` ticks a zone near a peer at the camera rate ([world_sync_objects.md](../guides/world_sync_objects.md#anomaly-zones)). Not run in-game.
- **Remaining:** `_G.xrr_quest_accept_conn` should become a netid (5 consumers).
**Corrected:**
- **B13.** Vanilla `arena_give_reward` *pays* the actor. The actual defect was `_capture` left stuck when the call errors, and that is fixed.
- **`xrr_core` `SetGameLoaded(false)`.** It is *not* redundant: it closes the dispatch gate early on reset and on boot-lost.

**Kept on purpose:**
- **Double cleanup on reset:** the inline run cleans Lua state for the rest of the dispatch batch.
- **`xrr_patch_meet` `act_execute`:** still a copy, narrowed to "gtfo or commander-threat with a peer nearest". Vanilla's body hard-codes the player.

**Behaviour now vanilla in solo:**
- The anomaly net_spawn artefact re-path.
- The nil-guards the deleted `tasks_*` files carried.
- The Semenov functor's missing-squad crash. GAMMA's "Anomaly 1.5.2 fixes" ships the fix.

**Not done:**
- The quicksave copy.
- The vanilla-crash cases above stay vanilla, by decision.
