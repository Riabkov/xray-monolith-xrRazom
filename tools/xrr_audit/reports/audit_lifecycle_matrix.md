# xrRazom lifecycle audit: which module is reset or ticked at which seam

Read-only audit of `src/xrGame/xrRazom/` on `develop-mt`, working tree clean, HEAD `bee90da32`. Nothing was built, edited or committed.

**Tooling.** The scripts are kept outside the repository, in a folder called "the scratchpad" below; the outputs kept are in `tools/xrr_audit/state/`:

- `scan.py` strips comments and strings, tracks braces, and produces three things:
  - the mutable statics at namespace scope (`static` and anonymous-namespace variables, excluding `const` and `constexpr`);
  - the function-local statics;
  - a crude caller→callee graph.

  Command: `py scan.py <repo>/src/xrGame/xrRazom <repo>/src/xrGame <repo>/src/xrEngine > scan.json`.
- `matrix.py` → `lifecycle_funcs.txt`: 305 lifecycle-named definitions, with their callers.
- `reach.py` → `static_seams.tsv` / `static_seams.txt`. For each static it lists which seam reaches a reset/clear/drop/forget function in the same file that names that static. The graph is cut at the dispatcher and the message handlers.

The reachability is a heuristic, and every finding below was confirmed by reading the code.

**Counts.**
- 399 namespace-scope mutable statics in 79 of the 118 `.cpp` files.
- 58 function-local statics (`locals.txt`).
- 197 statics have no reset that a seam reaches. Most of them are throttles, scope flags, config or sound handles, and are classified in 3b.

---

## 1. The ordered bodies

A † marks a call whose position is fixed by a comment in the code; the comment is quoted, cut to 15 words or fewer.

### 1.1 `XrrNetManager::update(lua_State*)` (`net/xrr_net_manager.cpp`)

0. `if (m_last_update_frame == Device.dwFrame) return;`. This is the per-frame dedup: every `CActor::UpdateCL` and every `CXrrPeerAvatar::UpdateCL` calls in.
1. `PROF_EVENT`, then `xrr_probe_frame()`.
2. `sync_lua_session_flags()`.
3. `if (!service_session_lifecycle(L)) return;`
4. `xrr_probe_zone_begin(XPZ_DISPATCH)`, `pull_inbound_messages()`, `m_rpc.dispatch_pending_join(L)`, `xrr_probe_zone_end`.
5. † `shroud_reconcile()`: "Above the game_live gate: the shroud's whole window is the load screen."
6. `maybe_host_auto_start(L)`.
7. `game_live = m_game_loaded && g_pGameLevel`.
8. `if (game_live)`:
   - `check_coop_boot_landing(L)`
   - `replay_deferred_client_ready(L)`
   - `replay_deferred_load_level(L)`
   - † `game_live` is recomputed: "A replayed LOAD_LEVEL leaves this world: nothing below may report it live."
9. `if (game_live)`:
   - `fire_pending_join_notices(L)`
   - `m_pending_restore.tick(xrr_player_sync_state())`
   - `send_peer_live_if_settled()`
   - probe begin, `m_rpc.dispatch_pending(L)`, probe end
   - `drain_mirror_queues()`
   - `xrr_vehicle_tick(this)`
   - `xrr_mounted_gun_replay_tick()`
   - `run_frame_polls(L)`
10. With no gate, each step guarding itself on `game_live`:
    - `refresh_peer_view_caches(game_live)`
    - `run_host_broadcasts(game_live)`
    - `flush_host_npc_edges(game_live)`
    - `run_peer_physics(game_live)`
    - `tick_peer_world_entry(L, game_live)`
    - `run_player_streams(game_live)`
11. With no gate:
    - `XrrPdaSync::update()`
    - probe begin, `XrrSquadSync::update()`, probe end
12. `update_connection_health()`.
13. `if (is_session_active())`: `m_mirrors.sample_stats()` when the stats window is due, then `xrr_stats_maybe_log(...)`.
14. `if (m_is_host && !m_had_peers && has_peers) xrr_net_unpause_for_multiplayer();`, then `m_had_peers = has_peers`.

There is also a header constraint (`xrr_net_manager.h`): "game_live is passed, never recomputed: a dispatch can flip m_game_loaded". Step 8 recomputes it once, deliberately.

**`service_session_lifecycle`**, in order:
1. `m_link.drain_accepts(m_is_host)`
2. `drain_pending_disconnects(L)`
3. `take_steam_join()`, which may call `join_host`
4. † `L && take_client_connected()`, then `sync_lua_session_flags` and `OnConnected(false)`: "L first: take_client_connected consumes the flag."
5. `if (m_pending_session_reset)`: `end_session()`, then return false
6. `take_session_lost()`: `end_session()`, `m_pending_error`, `OnSessionLost`, then return false
7. return true

**`pump_join_flow(L)`** (the loading pump, where `update()` does not run): `pull_inbound_messages()`, then `m_rpc.dispatch_pending_join(L)`. Its callers are `xrr_boot_hold` (`net/xrr_net_level_change.cpp`) and `poll_boot_message` (the same pull, plus `take_boot_cut` / `peek_boot_message`).

**`drain_mirror_queues`**, in order:
1. `drain_pending_mirror_spawns`
2. `drain_pending_mirror_setups`
3. `drain_spawned_script_anims`
4. † `drain_pending_weapon_changes`: "Before slot activations: a weapon change resolved here queues one."
5. `drain_pending_slot_activations`
6. `drain_pending_grenades`

### 1.2 `run_frame_polls(L)`: 33 module-tick calls

| # | Call | Call-site gate | Role it serves (from its own guard) |
|---|---|---|---|
| 1 | † `xrr_creation_rows_host_tick()`: "First: the reply and fact senders below must see this frame's creations announced." | `if (m_is_host)` | host |
| 2 | `xrr::squadrows::host_flush()` | `if (m_is_host)` | host |
| 3 | `xrr::squadrows::peer_tick()` | `else` (so solo too) | peer |
| 4 | `xrr_player_sync_poll_equipped(this)` | `!m_is_host \|\| peers` | both (`is_session_active`) |
| 5 | `xrr_player_quickslots_poll` | – | peer (`mgr->is_host()` returns) |
| 6 | `xrr_peer_progress_poll` | – | peer (`progress_reportable`) |
| 7 | `xrr_tick_gravi_waves` | – | data (`s_active_waves`) |
| 8 | `xrr_tick_container_suppression` | – | data |
| 9 | `xrr_tick_container_refresh` | – | data |
| 10 | `xrr_tick_intent_takes` | – | peer (after the empty test) |
| 11 | `xrr_tick_window_creates` | – | peer (after the empty test) |
| 12 | `xrr_tick_deferred_box_send` | – | data |
| 13 | `xrr_tick_deferred_trader_ready` | – | data |
| 14 | `xrr_tick_pending_news` | – | data |
| 15 | `xrr_disguise_host_tick` | – | host |
| 16 | `xrr_relation_sync_flush_tick` | – | data |
| 17 | `xrr_peer_progress_delta_tick` | – | host |
| 18 | `xrr_tick_pending_item_props` | – | data |
| 19 | `xrr_tick_possession` | – | data |
| 20 | `xrr_item_facts_host_tick` | `if (is_host())` | host |
| 21 | `xrr_item_facts_peer_tick` | `else` (so solo too) | peer |
| 22 | `xrr_tick_pending_explosions` | – | data |
| 23 | `xrr_world_objects_tick` | – | data |
| 24 | `xrr::worldseed::tick` | – | both. It always counts `s_postload_frames`, then calls `creationrows::peer_tick`, `flush_pending_blobs`, `drain_pending_mutations` and `flush_se_mutations` |
| 25 | `xrr_npc_lock_tick` | – | data |
| 26 | `xrr_trade_lock_tick` | – | both |
| 27 | `xrr_tick_trade_open` | – | data (sentinel) |
| 28 | `xrr_wounded_frame(L)` | – | both |
| 29 | `xrr_tag_update` | – | data |
| 30 | `xrr_map_focus_update(this)` | – | both (session plus join complete) |
| 31 | `xrr_peer_pstor_tick` | – | peer |
| 32 | `xrr_peer_mdata_tick` | – | peer |
| 33 | `xrr_world_mdata_tick` | – | host |

There are also two probe calls. Count: `sed -n 761,801p net/xrr_net_manager.cpp | grep -cE "^\s+(if .*\) )?(else\s+)?[a-zA-Z_:]+\("` gives 35, which is the 33 ticks plus the 2 probe calls.

The steps after the `game_live` block:

| Step | Calls | Comment that fixes the position |
|---|---|---|
| `refresh_peer_view_caches` | `refresh_sched_peer_views` and `xrr_crow_set_rebuild`, or `clear` and `xrr_crow_set_clear` | † "Outside the broadcast settle gate: NPC scheduling must track peers mid-transition." |
| `run_host_broadcasts` (host, live, peers, not settling) | `m_ai_broadcast.on_host_tick`, `m_phys_broadcast.on_host_tick`, `m_corpse_broadcast.on_host_tick`, `xrr_artifact_pos_host_tick`, `xrr_heli_host_tick`, `xrr_mounted_gun_host_tick`, `xrr_level_music_host_tick` | – |
| `flush_host_npc_edges` | † `flush_edges` before `flush_npc_shots` | "Edges before shells: a same-tick draw-and-fire must arrive in that order". The step itself sits outside the settle gate: "reliable discrete-event channel must not stall through a transition" |
| `run_peer_physics` | `m_phys_broadcast.on_peer_tick`, `m_corpse_broadcast.on_peer_tick`, `xrr_mounted_gun_peer_tick` | – |
| `tick_peer_world_entry` | `xrr_peer_mdata_fire_if_ready`, the joined-dead kill | – |
| `run_player_streams` | `xrr_player_sync_tick`, `flush_actor_shots`, `xrr_player_inventory_tick` (peer), `xrr_tick_pending_parts_resync` | – |

### 1.3 `end_session()`

0. Guard: `if (!is_session_active() && !m_link.has_parked_lost_conn()) return;`. Comment: "A repeat call would run the peer-only branches with m_is_host already false".
1. `m_link.drain_lost_connection(salvaged)`, then `xrr_peer_msg_handled_inline` for each entry ("before the teardown discards the inbound queues").
2. † `send_final_peer_reports(L)`. The header says: "the reports and the peer notify read m_is_host, which reset_session_flags() clears." Body:
   - `xrr_peer_pstor_flush`
   - `xrr_peer_mdata_send(…, true)`
   - `xrr_peer_reports_final_flush` (peer only, with a level and an actor)
   - `xrr_proxy_drop_host_actor_wire_id`
   - `xrr_dump_possession_telemetry`
3. † `notify_and_close_peer_links(L)` (same header constraint). Body:
   - `SESSION_RESET` broadcast (host)
   - `ClearRichPresence`
   - † `OnSessionEnd` (Lua): "Before the teardown, while alife and level objects are still valid." **In Lua this runs `xrr_session_cleanup`, and that calls `XrrNet():SetGameLoaded(false)`** (`xrr_core.script`, `xrr_net_client.script` `OnSessionEnd`). So the GL(false) seam runs nested here, with `m_is_host` still set.
   - `XrrMcmSync::reset()` (peer only)
   - `xrr_time_authority_reset()`
   - `m_link.close_session`
4. `reset_session_flags()`. Comment on its body: "Mirrors and avatars are left to on_level_objects_removed…". Body:
   - `xrr_clear_monster_ability_state`
   - `xrr_restore_always_active`
   - `m_pending_join.clear`
   - `m_is_host`, `m_game_loaded`, `m_had_peers`, `m_host_directed_level_change`, `m_peer_chain_window` set to false and `m_pending_actor_shots` to 0
   - † `shroud_release`: "update(), whose reconcile would lift the shroud, may never run again."
   - `xrr_world_entry_reset`
   - `m_pending_join_notices.clear`
   - `m_pending_restore.clear`
5. † `reset_session_modules()`: "Module resets that must run before the maps are cleared". 37 calls, listed in 1.4.
6. † `reset_owned_subsystems()`: "After the module resets: several of those read the maps cleared here." Body:
   - `m_players.reset`
   - `m_dummies.clear`
   - `m_link.clear_handoff`
   - `m_pending_session_reset = false`
   - `m_online_bulk.reset`
   - `m_rpc.flush`
7. `sync_lua_session_flags(true)`.
8. The tail: "Unordered per-module resets; ones with an ordering constraint live in the steps above." In order:
   - `xrr::nethealth::clear`
   - `xrr_peer_report_session_reset`
   - `xrr_item_sent_caps_clear`
   - `xrr_teleport_sync_reset`
   - `xrr_player_sync_reset`

### 1.4 `reset_session_modules()`: 37 calls, in order

1. `xrr_clear_synced_containers`
2. `xrr_clear_pending_npc_lock`
3. `xrr_item_facts_clear("session end")`
4. `xrr_item_mdata_hold_reset`
5. `xrr_world_objects_clear`
6. `xrr_artifact_sync_clear`
7. `xrr_npc_lock_clear`
8. `XrrNpcInfoSync::reset`
9. `xrr_trade_sync_clear`
10. `xrr_destroyed_clear`
11. `idspace::host_free_all_leases`
12. `xrr_drop_all_gear_reservations`
13. `xrr_possession_clear_pending`
14. `idspace::peer_clear_lease_pool`
15. `idspace::peer_drop_stashed_lease`
16. `idspace::peer_reset_world_ids_latch`
17. `worldseed::peer_drop_pending`
18. `xrr_world_seed_clear`
19. `worldrows::peer_reset`
20. `xrr_world_rows_clear`
21. `xrr_physics_sync_reset`
22. `xrr_corpse_sync_reset`
23. `xrr_heli_sync_reset`
24. `xrr_mounted_gun_sync_reset`
25. `xrr_vehicle_sync_reset`
26. `XrrPdaSync::on_session_end`
27. `XrrSquadSync::clear`
28. `xrr_nameplates_reset`
29. `xrr_tags_clear`
30. `xrr_chat_clear`
31. `xrr_player_roster_reset`
32. `xrr_map_focus_reset`
33. `xrr_peer_pstor_reset`
34. `xrr_world_mdata_reset`
35. `xrr_host_transition_reset`
36. `xrr_wounded_session_reset`
37. `xrr_wounded_render_destroy`

No individual line carries a position comment.

### 1.5 `clear_level_sync_state()` (`net/xrr_net_level_change.cpp`): 17 calls

Header: "Leaves mirrors, dummy maps and broadcast state to the caller."

1. `xrr_clear_synced_containers`
2. `xrr_clear_pending_npc_lock`
3. `m_online_bulk.reset`
4. `xrr_trade_sync_clear`
5. `xrr_npc_lock_clear`
6. `xrr_destroyed_clear`
7. `xrr_artifact_sync_clear`
8. `xrr_item_facts_clear("level transition")`
9. `xrr_item_mdata_hold_reset`
10. `xrr_world_objects_clear`
11. `xrr_physics_sync_reset`
12. `xrr_corpse_sync_reset`
13. `xrr_heli_sync_reset`
14. `xrr_mounted_gun_sync_reset`
15. `xrr_vehicle_sync_reset`
16. `xrr_tags_on_level_change`
17. `xrr_map_focus_on_world_entry`

Note that "leaves … broadcast state" is wrong for physics and corpse: entries 11 and 12 reset `phys_broadcast()` and `corpse_broadcast()` (see 3a).

### 1.6 `reset_level_state()`: phase L1

1. † `m_mirrors.begin_level_teardown()`: "The peer-world flag holds until on_level_objects_removed()".
2. `m_dummies.drop_deferred_equipped()`.
3. `clear_level_sync_state()`.
4. `m_pending_restore.clear()`.
5. `xrr_world_entry().reset_for_level()`.
6. `xrr_host_transition().reset_for_level()`: "Also clears the notice latch".

Callers:
- `on_host_level_change` (host)
- `handle_load_level` (peer, `net/xrr_rpc_join.cpp`)
- `handle_session_reset` (peer, `net/xrr_rpc_world.cpp`)
- `xrr_level_on_host_save_load`, twice: once on the no-peers branch, once on the main path

### 1.7 `on_level_objects_removed()`: phase L2

It is reached from `CLevel::remove_objects`, through `xrr_on_level_objects_removed`.

1. `m_mirrors.clear()`. This calls `begin_level_teardown()` again, then clears flags, ability state, weapons (a second time), torches, goodwill and script anims.
2. `m_dummies.clear()`.
3. `xrr_peer_world_end()`, which clears `s_peer_world` and `s_task_shadows`.
4. † `sync_lua_session_flags(true)`: "Forced: a save load's proxies re-register at the old count".
5. † `XrrZoneStateSync::reset()`: "Here, not in clear_level_sync_state, so quit-to-menu and save-load clear it too."
6. `xrr_possession_drop_level_pending()`.
7. `xrr_cleanup_monster_ability_effects()`, which also calls `xrr_tele_cleanup_peer_effects`.

### 1.8 `set_game_loaded(bool)`

- Always: `was = m_game_loaded; m_game_loaded = loaded`.
- `true`:
  1. `sync_lua_session_flags(true)`.
  2. Log.
  3. `m_live_sent = false`.
  4. † `peer_apply_stashed_lease` (peer): "Second seam for the LOAD_LEVEL lease: net_start2 misses it…".
  5. `clear_boot_in_flight`.
  6. † The held actor-state replay (peer in session): "This call is the binder's first update, ahead of every actor_on_first_update reader".
  7. `xrr_host_transition().on_level_live()`. If that is true, `m_rpc.purge_type(PEER_LEVEL_REQUEST)`.
- `false`:
  1. `peer_clear_lease_pool` (only when `was && !m_is_host`).
  2. `m_pending_join.clear()`.
  3. `m_ai_broadcast.reset()`.
  4. `m_phys_broadcast.reset()`.
  5. `m_corpse_broadcast.reset()`.
  6. `xrr_player_sync_reset()`.

Callers of `true`:
- Lua `actor_on_first_update` (`xrr_callbacks.script`). This is **unconditional**: it runs before the `XrrSessionActive` test, so it fires in solo too.
- `xrr_level_on_host_save_load`.

Callers of `false`:
- Lua `xrr_session_cleanup`, from `OnSessionEnd` and `disconnect_with_error`.
- `handle_load_level`: the fresh-rejoin branch and the cross-level branch.

---

## 2. Module inventory and the matrix

### 2.1 Seams found in code

| Seam | Entry point |
|---|---|
| T | `update` and its steps; `pump_join_flow`; `poll_boot_message` |
| SB | `enter_session`, which runs only `XrrPdaSync::on_session_start`, `xrr_force_always_active` and `sync_lua_session_flags(true)`. `start_host*` adds `idspace::host_reserve_wire_sentinels` |
| SE | `end_session`, plus the Lua `xrr_session_cleanup` hooks it triggers: about 20 `xrr_register_cleanup` closures, including `SetClientCreateGate(false)` |
| L1 | `reset_level_state` |
| L2 | `on_level_objects_removed` |
| GL | `set_game_loaded(true/false)` |
| RO | `XrrWorldEntry::reset` (SE, through `xrr_world_entry_reset` from `reset_session_flags`) and `reset_for_level` (L1); `XrrHostTransition::reset` (SE, through `xrr_host_transition_reset`) and `reset_for_level` (L1) |
| HLC | `on_host_level_change`: L1 plus a direct `m_ai/m_phys/m_corpse_broadcast.reset()`, `xrr_player_sync_reset`, a raw `m_game_loaded = false`, and `tr.begin()` |
| HSL | `xrr_level_on_host_save_load`: L1, `XrrPdaSync::on_world_reload`, `xrr_world_seed_clear`, the direct broadcast resets, `xrr_player_sync_reset`, `clear_settle_deadline`, `set_game_loaded(true)`, `xrr_level_on_alife_load` |
| ALD | `xrr_on_alife_load` (`xrr_peer_world_begin`, which runs `squadrows::clear`; `xrr_proxy_drop_host_actor_wire_id`; `xrr_level_flush_save_load_notify`) and `xrr_on_alife_ids_restored` (`xrr_level_on_alife_load`, `xrr_forget_gear_reservations`, lease reserves) |
| ASV | `xrr_on_alife_save` (PeerDb save) |
| DISC | `drain_pending_disconnects`: `drop_conn`, `npc_lock_release_all`, `vehicle_on_peer_departed`, `proxy_release`, `m_ai_broadcast.prune_peer`, `XrrSquadSync::on_peer_disconnected`, `map_focus_on_peer_left`, `peer_db.mark_disconnected`, `clear_redirects`, `host_free_lease`, `reserve_gear_ids_at_disconnect`, `remove_peer`, `force_unlock_npc` |
| LL | `handle_load_level` (peer): L1, `drop_held_actor_state`, `peer_reset_world_ids_latch`, `worldrows::peer_reset`, `PdaSync::invalidate_stale_stash_anchors`, `SquadSync::invalidate_local_anchors`, and on two branches `set_game_loaded(false)` |
| SR | `handle_session_reset` (peer): L1 now, then `request_session_reset`, so SE runs next frame |
| ASP | `xrr_wounded_on_local_actor_spawn`, from `on_local_actor_net_spawned`. It resets the wounded module's actor-lifetime statics |
| SHUT | `xrr_net_global_shutdown`: sound releases, then `XrrNetManager::destroy` |

### 2.2 Matrix: module × seam

Cells name the function that runs. "·" means none. Statics are counted from `static_seams.tsv` (`cut -f1 | uniq -c`).

| Module (file) | Statics | T | SE | L1 | L2 | GL | Other |
|---|---|---|---|---|---|---|---|
| XrrAiBroadcast (`ai/xrr_ai_broadcast.cpp` plus the member) | 3 plus members | `on_host_tick`, `flush_edges`, `flush_npc_shots` | **only via the Lua → GL(false) chain** | · | · | `m_ai_broadcast.reset` (false) | HLC and HSL: `reset`; DISC: `prune_peer` |
| XrrPhysBroadcast and telekinesis (`sync/xrr_physics_sync.cpp`, `xrr_telekinesis_sync.cpp`) | 4+2 | `on_host_tick` (which calls `xrr_tele_host_tick`), `on_peer_tick` | `xrr_physics_sync_reset` (= `.reset()` plus `xrr_tele_reset`) | `xrr_physics_sync_reset` | `xrr_tele_cleanup_peer_effects` (inside `cleanup_monster_ability_effects`) | `.reset()` (false) | HLC and HSL: `.reset()` |
| XrrCorpseBroadcast (`sync/xrr_corpse_sync.cpp`) | 4 | `on_host_tick`, `on_peer_tick` | `xrr_corpse_sync_reset` | `xrr_corpse_sync_reset` | · | `.reset()` (false) | HLC and HSL: `.reset()` |
| XrrHostClock (`net/xrr_host_clock.cpp`, local static) | 1 | `observe` from phys, corpse and vehicle | via the phys **and** the corpse reset | via both | · | via both | · |
| id space (`core/xrr_id_space.cpp`) | 12 | `peer_apply_stashed_lease` (GL true) | `host_free_all_leases`, `peer_clear_lease_pool`, `peer_drop_stashed_lease`, `peer_reset_world_ids_latch` | · | · | `peer_clear_lease_pool` (false, peer) | LL: `peer_reset_world_ids_latch`; DISC: `host_free_lease`; ALD: reserves |
| MirrorRegistry (member) and mirror_apply | 3 plus members | `drain_mirror_queues` | `xrr_clear_monster_ability_state` (from `reset_session_flags`) | `begin_level_teardown` | `clear()` (which re-runs `begin_level_teardown` and `xrr_clear_monster_ability_state`) | · | · |
| peer-world flag and task shadows (`mirror/xrr_mirror_registry.cpp`) | 4 | · | · | · | `xrr_peer_world_end` | · | ALD: `xrr_peer_world_begin` |
| client create gate (same file) | 3 | · | Lua cleanup `SetClientCreateGate(false)` | · | · | · | · |
| crow set (same file) | 1 | `xrr_crow_set_rebuild` / `_clear` every frame | · | · | · | · | · |
| item intent send (`net/xrr_item_intent_send.cpp`) | 3 | `xrr_tick_pending_parts_resync` | `xrr_item_sent_caps_clear` (two of the three) | · | · | · | **`s_pending_parts_resync`: none (see 3b)** |
| nethealth (`net/xrr_net_health.cpp`) | 5 | `update_connection_health` (via `evaluate`) | `nethealth::clear` (tail) | · | · | · | · |
| XrrHostTransition (RO) | 1 | `replay_deferred_client_ready`, `settling` | `xrr_host_transition_reset` | `reset_for_level` | · | `on_level_live` (true) | HLC: `begin`/`abort`; DISC: `drop_conn`, `clear_redirects`; HSL: `clear_settle_deadline` |
| XrrWorldEntry (RO) | 1 | `shroud_reconcile`, `replay_deferred_load_level`, `tick_peer_world_entry` | `xrr_world_entry_reset` (in `reset_session_flags`) | `reset_for_level` | · | `clear_boot_in_flight`, `take_held_actor_state` (true) | LL: `drop_held_actor_state`, arms |
| manager file statics (menu block, dialog, always-active) | 6 | · | `xrr_restore_always_active` | · | · | · | `game_loaded`: `xrr_clear_host_menu_block`; deadline self-expiry |
| net_rpc (`net/xrr_net_rpc.cpp`) | 7 | dispatch | `m_rpc.flush` | · | · | `purge_type` (true) | LL: `xrr_msg_queue_drop_preceding`; stats never reset |
| monster ability (`net/xrr_rpc_monster_ability.cpp`) | 8 | `xrr_tick_gravi_waves` | · | · | `xrr_cleanup_monster_ability_effects` | · | SHUT: release sounds |
| news (`net/xrr_rpc_world.cpp`) | 6 | `xrr_tick_pending_news` | · | · | · | · | `xrr_news_origins_clear` at script register |
| time authority | 5 | · | `xrr_time_authority_reset` (in `notify_and_close_peer_links`) | · | · | · | · |
| peer proxy wire id | 1 | · | `xrr_proxy_drop_host_actor_wire_id` | · | · | · | ALD: the same |
| player roster | 1 | · | `xrr_player_roster_reset` | · | · | · | · |
| player sync (`s_player_sync`) | 2 | `poll_equipped`, `quickslots_poll`, `xrr_player_sync_tick`, `inventory_tick` | `xrr_player_sync_reset` (tail) **plus** GL(false) via Lua | · | · | `xrr_player_sync_reset` (false) | HLC and HSL: `xrr_player_sync_reset` |
| artifact | 8 | `xrr_artifact_pos_host_tick` | `xrr_artifact_sync_clear` | `xrr_artifact_sync_clear` | · | · | SHUT: release sound |
| chat | 6 | · | `xrr_chat_clear` | · | · | · | SHUT: sound |
| container intent | 3 | `tick_container_suppression`, `tick_intent_takes`, `tick_window_creates` | · (self-clears on the tick guard) | · | · | · | · |
| container sync | 6 | `tick_container_refresh`, `deferred_box_send`, `deferred_trader_ready`, `pending_item_props` | `xrr_clear_synced_containers` | the same | · | · | · |
| creation rows | 5 | `creation_rows_host_tick`, `creationrows::peer_tick` (from `worldseed::tick`) | `worldseed::peer_drop_pending` (which runs `creationrows::peer_drop_pending`); `xrr_world_seed_clear` (which runs `xrr_creation_rows_clear`) | · | · | · | HSL: `xrr_world_seed_clear` |
| destroyable | 3 | `tick_pending_explosions` | `xrr_destroyed_clear` | the same | · | · | · |
| disguise | 4 | `xrr_disguise_host_tick` | · | · | · | · | self-clear when the host has no peers |
| entity release | 5 | · | · | · | · | · | frame-keyed |
| heli | 6 | `xrr_heli_host_tick` | `xrr_heli_sync_reset` | the same | · | · | net_Destroy: `heli_forget` |
| item facts host and peer | 10+19 | `item_facts_host_tick` / `peer_tick` | `xrr_item_facts_clear` (host_clear + peer_clear + `intent_clear_all_inflight`) | the same | · | · | · |
| item se data | 2 | · | `xrr_item_mdata_hold_reset` | the same | · | · | · |
| level music | 1 | `xrr_level_music_host_tick` | · (process-wide by design) | · | · | · | · |
| map focus | 8 | `xrr_map_focus_update` | `xrr_map_focus_reset` | `xrr_map_focus_on_world_entry` | · | · | DISC: `on_peer_left` |
| MCM | 3 | · | `XrrMcmSync::reset` (peer only) | · | · | · | · |
| mounted gun | 5 | `replay_tick` (inline), `host_tick`, `peer_tick` | `xrr_mounted_gun_sync_reset` | the same | · | · | net_Destroy |
| news i18n | 11 | · | · | · | · | · | process cache |
| NPC info | 3 | · | `XrrNpcInfoSync::reset` | · | · | · | `forget` |
| NPC lock | 10 | `xrr_npc_lock_tick`, `xrr_trade_lock_tick` | `xrr_clear_pending_npc_lock`, `xrr_npc_lock_clear` | the same two | · | · | DISC: `release_all` |
| PDA role, stash, sterrain | 11 | `XrrPdaSync::update` (inline) | `XrrPdaSync::on_session_end` (`role_clear`, `stash_clear`, `sterrain_clear`) | · | · | · | SB: `on_session_start`; HSL: `on_world_reload`; LL: `invalidate_stale_stash_anchors` |
| peer mdata | 15 | `xrr_peer_mdata_tick`, `fire_if_ready` | `xrr_peer_mdata_send` (final), then `xrr_peer_pstor_reset`, which runs `xrr_peer_mdata_reset` | · | · | · | `on_level_change` (from the join msg) |
| peer pstor | 7 | `xrr_peer_pstor_tick` | `xrr_peer_pstor_flush`, `xrr_peer_pstor_reset` | · | · | · | · |
| peer report | 2 | `progress_poll`, `progress_delta_tick` | `xrr_peer_reports_final_flush`, `xrr_peer_report_session_reset` (tail) | · | · | · | · |
| possession | 19 | `xrr_tick_possession` | `xrr_possession_clear_pending`, `xrr_drop_all_gear_reservations`, `dump_possession_telemetry` | · | `xrr_possession_drop_level_pending` | · | ALD: `xrr_forget_gear_reservations`; DISC: `reserve_gear_ids_at_disconnect` |
| relation sync | 4 | `xrr_relation_sync_flush_tick` | · | · | · | · | idle-slot erase in the tick |
| squad rows | 7 | `host_flush`, `peer_tick` | `xrr_world_seed_clear`, which runs `squadrows::clear` | · | · | · | ALD: `xrr_peer_world_begin` (runs `squadrows::clear`); HSL: `xrr_world_seed_clear` |
| squad sync | 12 | `XrrSquadSync::update` (inline) | `XrrSquadSync::clear` | · | · | · | DISC: `on_peer_disconnected`; LL: `invalidate_local_anchors` |
| tags (`sync/xrr_tag_sync.cpp`, `ui/xrr_tag_render.cpp`) | 2+4 | `xrr_tag_update` | `xrr_tags_clear` | `xrr_tags_on_level_change` | · | · | · |
| teleport | 1 | · | `xrr_teleport_sync_reset` (tail) | · | · | · | · |
| trade | 6 | `xrr_tick_trade_open` | `xrr_trade_sync_clear` | the same | · | · | · |
| vehicle | 10 | `xrr_vehicle_tick` (inline) | `xrr_vehicle_sync_reset` | the same | · | · | DISC: `on_peer_departed`; ASV/ALD: saved seat |
| world mdata | 6 | `xrr_world_mdata_tick` | `xrr_world_mdata_reset` | · | · | · | · |
| world objects | 1 | `xrr_world_objects_tick` | `xrr_world_objects_clear` | the same | · | · | · |
| world rows | 7 | `poll_boot_message` → `worldrows::peer_handle` | `worldrows::peer_reset`, `xrr_world_rows_clear` | · | · | · | LL: `peer_reset` |
| world seed | 6 | `xrr::worldseed::tick` | `peer_drop_pending`, `xrr_world_seed_clear` | · | · | · | HSL: `xrr_world_seed_clear` |
| wounded, wounded view, wounded render | 22+11+1 | `xrr_wounded_frame` | `xrr_wounded_session_reset`, `xrr_wounded_render_destroy` | · | · | · | ASP: `xrr_wounded_on_local_actor_spawn`; DISC (via `release_player_dummy`): `on_peer_left`; SHUT: sound |
| zone state | 1 | · | · | · | `XrrZoneStateSync::reset` | · | `forget` |
| nameplates | 2 | · | `xrr_nameplates_reset` | · | · | · | · |
| Manager-owned: `m_players`, `m_dummies`, `m_online_bulk`, `m_rpc`, `m_pending_join`, `m_pending_restore` | – | `m_pending_restore.tick`; dispatch | `reset_owned_subsystems`; `m_pending_join.clear`; `m_pending_restore.clear` | `m_online_bulk.reset`, `m_pending_restore.clear`, `m_dummies.drop_deferred_equipped` | `m_dummies.clear` | `m_pending_join.clear` (false) | · |
| PeerDb | – | · | deliberately not reset | · | · | · | ALD: `peer_db().clear`/`load`; ASV: `save` |

---

## 3. Defects and hazards

### 3a. State reset from two seams under different names, or twice in one path

1. **XrrPhysBroadcast has two reset names.** One is `xrr_physics_sync_reset`, which runs `.reset()` and also `xrr_tele_reset`. The other is the direct `m_phys_broadcast.reset()`. The direct form, used by `set_game_loaded(false)`, `on_host_level_change` and `xrr_level_on_host_save_load`, skips the telekinesis reset (`s_host_grabs`). The same split exists for corpse: `xrr_corpse_sync_reset` and `corpse_broadcast().reset()` are identical calls under two names. Certain.
2. **Reset twice in one path.**
   - **Host transition** (`on_host_level_change`): `reset_level_state` → `clear_level_sync_state` → `xrr_physics_sync_reset` and `xrr_corpse_sync_reset`, then `m_phys_broadcast.reset()` and `m_corpse_broadcast.reset()` again a few lines later.
   - **Host save load** (`xrr_level_on_host_save_load`): `reset_level_state` then `phys_broadcast().reset()` and `corpse_broadcast().reset()` again. On the no-peers branch the function runs `reset_level_state` once and returns. Certain.
3. **XrrHostClock is reset by two owners.** `XrrPhysBroadcast::reset` and `XrrCorpseBroadcast::reset` both call `xrr_host_clock().reset()`, so every phys+corpse reset pair resets it twice. The vehicle module reads the clock (`xrr_vehicle_sync.cpp` `observe`, `host_now`), but `xrr_vehicle_sync_reset` does not reset it. Certain.
4. **`end_session` resets several modules twice, through the Lua chain.** Step 3 fires `OnSessionEnd` → `xrr_session_cleanup` → `set_game_loaded(false)`. That runs `m_pending_join.clear`, the three broadcast resets, `xrr_player_sync_reset` and `peer_clear_lease_pool`. The same session end then runs:
   - `m_pending_join.clear` again, in `reset_session_flags`;
   - `xrr_physics_sync_reset`, `xrr_corpse_sync_reset` and `peer_clear_lease_pool` again, in `reset_session_modules`;
   - `xrr_player_sync_reset` again, in the tail.

   So `xrr_player_sync_reset` runs twice and the phys/corpse reset runs twice in one `end_session`. Certain, provided L and the Lua global exist.
5. **Peer `SESSION_RESET` runs the same modules over two frames.** `handle_session_reset` runs `reset_level_state` (all 17 of `clear_level_sync_state`) at once. `request_session_reset` then makes `end_session` run next frame, and `reset_session_modules` repeats 14 of those 17. The overlap is containers, pending NPC lock, item facts, mdata hold, world objects, artifact, NPC lock, trade, destroyed, physics, corpse, heli, mounted gun and vehicle. `m_online_bulk` is reset in both too. Certain.
6. **14 modules are reset from both L1 and SE under the same name** (the list in point 5). That is the documented overlap in `docs/guides/code_architecture.md`, Known gaps, and it is true.
7. **Modules with a different name at L1 and at SE:**
   - tags: `xrr_tags_on_level_change` vs `xrr_tags_clear`;
   - map focus: `xrr_map_focus_on_world_entry` vs `xrr_map_focus_reset`;
   - the role objects: `reset_for_level` vs `reset`;
   - possession: `xrr_possession_drop_level_pending` (L2) vs `xrr_possession_clear_pending` (SE). These overlap in `s_pending_settles`, `s_pending_materialize` and `s_gear_inflight`.
8. **`MirrorRegistry::clear` (L2) re-runs `begin_level_teardown`**, which already ran at L1. Inside `clear()`, `m_weapons.clear()` runs twice: once in `begin_level_teardown`, once directly. `xrr_clear_monster_ability_state` runs from both `MirrorRegistry::clear` (L2) and `reset_session_flags` (SE). This is harmless because both are idempotent. Certain.
9. **Squad rows are cleared from three places:** `xrr_world_seed_clear` (SE and HSL), `xrr_peer_world_begin` (ALD), and the `host_forget` / `peer_forget` items. Certain.
10. **`peer_reset_world_ids_latch` is called from three places:** `reset_session_modules`, `handle_load_level` and `xrr_apply_world_create`. Likewise `worldrows::peer_reset` (SE, LL and `boot_abort_superseded`) and `worldseed::peer_drop_pending` (SE, `boot_abort_superseded`, and `peer_begin`). Certain.
11. **`m_pending_join` is cleared by `set_game_loaded(false)` and then refilled by position.** In `handle_load_level`, fresh-rejoin branch, `set_game_loaded(false)` clears it and the very next line, `mgr->pending_join().set(...)`, refills it with the values set 50 lines earlier. Nothing comments on this ordering. Certain.

### 3b. Statics with no reset at the seam their lifetime calls for

**Certain: no reset exists, and the state is session- or world-keyed.**

1. **`s_pending_parts_resync`** (`net/xrr_item_intent_send.cpp`). No seam clears it. Its own `!is_session_active()` clear inside `xrr_tick_pending_parts_resync` is **unreachable**, because the only caller, `run_player_streams`, gates on `game_live && (m_is_host || m_link.is_peer_connected())`, which means the session is active. Entries queued within about 100 ms of `end_session` therefore survive into the next session and fire on its first tick, carrying item ids from the old world. The impact is suspected (a small window); the missing reset is certain.
2. **`m_ai_broadcast` has no direct SE reset.** `reset_session_modules`, `reset_owned_subsystems` and the tail never touch it. It is reset at session end only through Lua (`OnSessionEnd` → `SetGameLoaded(false)`). It is skipped when `lua_state()` is null, or when the script's `OnSessionEnd` fails before `xrr_session_cleanup`. The same holds for the direct phys and corpse resets and for `m_pending_join` (but SE resets those by other names). Certain as code; impact suspected.
3. **`g_peer_disguise_suspicion`** (`sync/xrr_disguise_sync.cpp`, a host-sent u8 read by Lua through `xrr_net_script.cpp`). No seam resets it, so a peer keeps the last value into solo and into the next session. Certain.
4. **TTL maps keyed by item id that are erased only on lookup and never at SE, L1 or L2:**
   - `s_verb_moved_own` (`sync/xrr_possession.cpp`, 3-frame TTL);
   - `s_trade_suppressed_items` (`sync/xrr_trade_sync.cpp`, 2 s);
   - `s_suppressed_items` (`sync/xrr_send_to_peer.cpp`, 2 s).

   A stale entry expires on its next lookup. Entries never looked up again stay for the life of the process. This is a slow leak, not a correctness defect. Certain.
5. **The counters below are never reset at any seam:**
   - `s_rpc_stats` and `s_rpc_out_stats` (`net/xrr_net_rpc.cpp`);
   - the function-local `dispatch_pending` maps `last_ps`, `ai_total` and `ai_seen`, keyed by conn, and `tally[256]`;
   - `s_last_recover_ms` and `s_suppressed` (keyed by `HSteamNetConnection`), local statics in `xrr_handle_inv_item_op`;
   - `s_wait_since` (keyed by u16 id) in `xrr_peer_online_waits`;
   - `s_last` in `xrr_debug_log_npc_attitude`.

   Of these, `s_last_recover_ms` and `s_suppressed` in `xrr_handle_inv_item_op` gate behaviour, and the rest are logging. Conn handles can be reused by GNS across sessions. Certain that no reset exists; impact suspected.
6. **`s_contended` and the possession counters** (`s_contended_total`, `s_gear_*`, `s_promote_*`). `xrr_dump_possession_telemetry` clears only `s_contended` (`xrr_possession.cpp`). The counters accumulate across sessions in the process, so a session-end dump reports cumulative totals. Certain, from the code: the only `s_contended.clear()` is in the dump.
7. **The item facts peer link and state counters** (`s_link_*`, `s_state_*`) are reset only by their own once-a-second log functions, not at any seam. `s_stats` in creation rows works the same way. These are logging only.

**Suspected: lifetime unclear, and likely deliberate.**

- **`s_disguise_mem`** is cleared only by the host tick when there are no peers. That runs only when `game_live`, so after SE the entries stay until a live frame. Proxy ids die at L2.
- **`s_rel_sync_slots`** holds proxy ids and is drained by an idle test in the tick. It has no SE or L2 clear.
- **`s_window_creates`, `s_pending_take_batches`, `s_suppressed_items` (container intent), `s_pending_news` and `s_se_dirty`** self-clear inside their ticks when their guard fails. Those ticks run only on live frames, not at the menu.
- **`s_sent_serial`** (level music) is "Process-wide like the engine's serial, so a level change needs no reset". That is stated as deliberate.
- **Vehicle `s_saved_seat`** is deliberately process-scoped (save/load carries it).
- **Wounded:** `s_weapons_blocked`, `s_pipeline_hp`, `s_hit_credit` and `s_entry_check_pending` are actor-lifetime and are reset at ASP, not at SE. This is by design per their comments.
- **Process-scoped and correct:** config, settings, transport, news i18n caches, sound handles (released at SHUT) and the script-rewrite table.

### 3c. Ticks that run every frame with nothing to do

**Split of `run_frame_polls`.** It makes 33 tick calls: 6 host-only, 8 peer-only and 19 role-neutral or data-gated.

- **Host-only (6):** 1, 2, 15, 17, 20, 33.
- **Peer-only (8):** 3, 5, 6, 10, 11, 21, 31, 32.
- **Both (19):** the rest.

Per frame, the number executed is 31 on a host with peers, 30 on a host without peers, 30 on a peer, and 30 in solo.

**Solo runs `run_frame_polls`.** `actor_on_first_update` calls `SetGameLoaded(true)` with no session check (`xrr_callbacks.script`), so `game_live` is true. Nothing ever sets `m_game_loaded` to false in solo: its only false-setters are session paths. So every solo frame runs all 30. Each one returns on its own guard:

| Tick | Guard that returns in solo |
|---|---|
| `xrr_player_sync_poll_equipped` | `if (!mgr \|\| !mgr->is_session_active()) return;` |
| `xrr_player_quickslots_poll` | `if (!mgr->is_session_active() \|\| !mgr->is_game_loaded()) return;` |
| `xrr_peer_pstor_tick` | `if (!mgr \|\| mgr->is_host() \|\| !s_armed \|\| !L) return;` |
| `xrr_peer_mdata_tick` | `… \|\| !s_armed \|\| !L \|\| s_keys.empty()) return;` |
| `xrr_map_focus_update` | `if (!g_pGameLevel \|\| !mgr->is_session_active() \|\| !mgr->is_join_complete())` |
| `xrr_trade_lock_tick` | `if (s_trade_ui_open \|\| !holds_trade_lock()) { s_trade_watchdog_deadline = 0; return; }` (`holds_trade_lock` itself calls `XrrNetManager::get()`) |
| `xrr_disguise_host_tick`, `xrr_peer_progress_delta_tick`, `xrr_world_mdata_tick` | `!mgr->is_host()` |

Some ticks write state on every solo frame rather than returning:
- `xrr_wounded_frame` sets `s_hud = {}`, then on `!mgr->is_session_active()` calls `end_hold()` and zeroes four statics.
- `xrr::worldseed::tick` increments `s_postload_frames` and calls four sub-functions, each of which returns on its empty test.
- `xrr_creation_rows_host_tick` (host) calls `log_stats_once_a_second()` before its own empty test.

**Host with no peers:**
- `xrr::squadrows::host_flush` takes a `std::lock_guard<std::mutex>` on `s_lock` every frame, after `host_session()` (`is_host && is_session_active`, no peer test).
- `xrr_creation_rows_host_tick` clears on `!mgr->has_active_peers()`.
- `xrr_disguise_host_tick` runs `if (!mgr->has_active_peers()) { if (!s_disguise_mem.empty()) … return; }`.

**Host running peer-only ticks:** 5, 6, 31 and 32 return on `mgr->is_host()`. 10 and 11 return on an empty queue first.

**Peer running host-only ticks:** 15, 17 and 33 return on `!mgr->is_host()`.

**Outside `run_frame_polls`:**
- `XrrPdaSync::update` returns on `if (!mgr || mgr->is_host() || !mgr->is_session_active()) return;`, so it runs every frame on a host and in solo for nothing.
- `XrrSquadSync::update` returns on `!mgr->is_session_active()`.
- `xrr_vehicle_tick` returns on `!mgr->is_session_active()`.
- `xrr_mounted_gun_replay_tick` has no guard: it loops over `s_replayed` (empty in solo).

### 3d. Ticks called inline in `update()` rather than from a step

- `m_pending_restore.tick(...)`, `send_peer_live_if_settled()`, `m_rpc.dispatch_pending(L)`, `xrr_vehicle_tick(this)` and `xrr_mounted_gun_replay_tick()`, all inside the `game_live` block.
- `XrrPdaSync::update()` and `XrrSquadSync::update()`, after the steps and **not gated on `game_live`**, so they also run during load-screen frames that reach `update()`.
- `m_mirrors.sample_stats()` and `xrr_stats_maybe_log`.
- `pull_inbound_messages` and `dispatch_pending_join`.
- `xrr_net_unpause_for_multiplayer`.

The guide (`code_architecture.md`, `update()`) lists the vehicle, mounted-gun, PDA and squad calls as inline. That matches the code. It omits `m_pending_restore.tick`, `send_peer_live_if_settled` and the stats sampling.

### 3e. Ordering constraints held only by position or comment

None of these is asserted. Each is quoted in section 1 and marked †:
- the `end_session` step order (header comment);
- `shroud_reconcile` above the gate;
- the `game_live` recompute after `replay_deferred_load_level`;
- `L` before `take_client_connected`;
- creation rows first in `run_frame_polls`;
- weapon changes before slot activations;
- edges before shells;
- `OnSessionEnd` before teardown;
- `reset_session_modules` before `reset_owned_subsystems`;
- the forced flag sync in L2;
- the held-state replay in `set_game_loaded(true)`.

`drain_pending_disconnects` carries three more:
- "Before the release: the avatar's exit broadcasts the vacancy";
- "After the avatar destroy and the lease free, before remove_peer drops the nick";
- "After remove_peer, so the unlock notice skips the leaver".

There are also constraints with **no comment at all**:
1. **GL(false) nested inside SE.** It runs through Lua, between `notify_and_close_peer_links` and `reset_session_flags`, while `m_is_host` is still set. As a result the `!m_is_host` lease-pool branch inside `set_game_loaded(false)` runs only on a peer.
2. **`pending_join().set` after `set_game_loaded(false)`** in `handle_load_level` (3a point 11).
3. **The host's raw `m_game_loaded = false` in `on_host_level_change`** happens after `reset_level_state` and bypasses `set_game_loaded(false)`. It is commented as "Written raw: the host never calls set_game_loaded(false)", but it duplicates three of that function's lines by hand.
4. **The comment on `clear_level_sync_state`** says "Leaves … broadcast state to the caller", yet it resets phys and corpse. The comment is stale.

---

## 4. Reset and clear naming

**Counts.**
- 70 distinct reset- or clear-named function definitions (`reset_names.txt`, from `matrix.py`).
- 58 distinct identifiers ending in `(reset|clear)…(` across `.cpp` and `.h`. Command: `grep -rhoE "\b[A-Za-z_][A-Za-z0-9_]*(reset|clear)[A-Za-z0-9_]*\s*\(" --include=*.cpp --include=*.h . | sed 's/\s*($//' | sort -u | wc -l`.

**About 62 distinct module-reset functions run at the seams** (SE, L1, L2, GL, HLC, HSL and LL together). The verbs in use:

| Form | Examples |
|---|---|
| `*_reset` (about 17) | `xrr_physics_sync_reset`, `xrr_heli_sync_reset`, `xrr_peer_pstor_reset`, `xrr_player_sync_reset`, `xrr_time_authority_reset` |
| `*_clear` (about 14) | `xrr_trade_sync_clear`, `xrr_chat_clear`, `xrr_world_rows_clear`, `xrr_item_facts_clear(reason)` |
| `xrr_clear_*` prefix (3) | `xrr_clear_synced_containers`, `xrr_clear_pending_npc_lock`, `xrr_clear_monster_ability_state` |
| `*_session_reset` (2) | `xrr_peer_report_session_reset`, `xrr_wounded_session_reset` |
| `Class::reset()` / `::clear()` | `XrrNpcInfoSync::reset`, `XrrMcmSync::reset`, `XrrZoneStateSync::reset`, `XrrSquadSync::clear`, `xrr::squadrows::clear`, `xrr::nethealth::clear` |
| `on_*` event names | `XrrPdaSync::on_session_end`, `on_world_reload`, `on_session_start`; `xrr_tags_on_level_change`; `xrr_map_focus_on_world_entry`; `xrr_peer_world_end` |
| `drop` / `forget` / `free` / `cleanup` / `destroy` / `flush` | `peer_drop_pending`, `peer_drop_stashed_lease`, `xrr_possession_drop_level_pending`, `xrr_drop_all_gear_reservations`, `xrr_forget_gear_reservations`, `host_free_all_leases`, `xrr_cleanup_monster_ability_effects`, `xrr_wounded_render_destroy`, `m_rpc.flush` |
| `peer_reset(why)` | `xrr::worldrows::peer_reset` |
| `reset_for_level()` | the role objects |

**What the names tell you about lifetime.** Only the role objects (`reset` vs `reset_for_level`) and the two `*_session_reset` functions put the lifetime in the name. Otherwise the same verb means different scopes:
- `xrr_physics_sync_reset` and `xrr_trade_sync_clear` run at both L1 and SE;
- `xrr_peer_pstor_reset` and `xrr_chat_clear` run at SE only;
- `XrrZoneStateSync::reset` runs at L2 only.

Level-only variants exist under three unrelated names: `*_on_level_change`, `*_on_world_entry` and `*_drop_level_pending`. The reason argument is used by just three functions (`xrr_item_facts_clear`, `worldrows::peer_reset`, `peer_clear_lease_pool`).

---

## 5. Per-frame cost of `update()`

**`update()` runs in solo.**
- `CActor::UpdateCL` (`src/xrGame/Actor.cpp`) calls `xrr_tick(ai().script_engine().lua())` as its first line, unconditionally.
- `xrr_tick` (`mirror/xrr_mirror_registry.cpp`) calls `mgr->update(L)` whenever `XrrNetManager::get()` is non-null.
- The manager exists in solo, because `xrr_core.script` calls `XrrNet()` at load (`printf(... tostring(XrrNet()))`), which creates it through `XrrNetManager::instance()` (`net/xrr_net_script.cpp` `M()`).
- `CXrrPeerAvatar::UpdateCL` also calls `xrr_tick`; the frame dedup drops the repeats.
- At the menu, `CMainMenu::OnFrame` → `xrr_menu_tick` → `tick()` → `update(L)` runs when the menu is active and there is no ready level.

**No session guard comes first.** `service_session_lifecycle` returns true in solo, and nothing in `update()` tests `is_session_active()` until the stats block at step 13. With `game_live` true in solo (see 3c), the whole body runs.

**Calls per frame.** These counts are named calls from `update()` and its steps. They exclude the 4–6 probe and PROF calls and trivial accessors such as `is_host` and `peers()`.

| Role | `update()` level 1 | `service_session_lifecycle` | `drain_mirror_queues` | `run_frame_polls` | Other steps | Total |
|---|---|---|---|---|---|---|
| (iii) Solo, game live | 27 | 5 | 6 | 30 | `refresh_peer_view_caches` else-branch: 1 (`xrr_crow_set_clear`) | **about 69** |
| (ii) Peer, live, world synced | 27 | 5 | 6 | 30 | `run_peer_physics` 3, `run_player_streams` 4 (`player_sync_tick`, `flush_actor_shots`, `inventory_tick`, `parts_resync`), `tick_peer_world_entry` 1, crow clear 1 | **about 78** |
| (i) Host with peers, not settling | 27 | 5 | 6 | 31 | `refresh_peer_view_caches` 2, `run_host_broadcasts` 7, `flush_host_npc_edges` 2, `run_player_streams` 3 | **about 83** |

Level 1 counts 27 named calls: `xrr_probe_frame`, `sync_lua_session_flags`, `service_session_lifecycle`, `pull_inbound_messages`, `dispatch_pending_join`, `shroud_reconcile`, `maybe_host_auto_start`, the 3 replay and landing steps, `fire_pending_join_notices`, `m_pending_restore.tick`, `send_peer_live_if_settled`, `dispatch_pending`, `drain_mirror_queues`, `xrr_vehicle_tick`, `xrr_mounted_gun_replay_tick`, `run_frame_polls`, the 6 game_live steps, `XrrPdaSync::update`, `XrrSquadSync::update` and `update_connection_health`.

`service_session_lifecycle` makes 5 calls: `drain_accepts`, `take_disconnects` (inside `drain_pending_disconnects`), `take_steam_join`, `take_client_connected` and `take_session_lost`. `pull_inbound_messages` adds `receive_host` and `receive_peer` on top.

All of the above counts callers, not work. Every module tick in solo and most in the other roles return on their first test. The real per-frame cost is dominated by `dispatch_pending` and the broadcasters. No timings were measured.

---

## What I did not check

- **No runtime evidence.** No in-game run, no log, no profiler. The call counts and "returns every frame" findings are static readings.
- **The heuristic static scan.** It may miss statics declared in unusual ways (macros, multi-declarator lines). It counts members of state classes (`MirrorRegistry`, `XrrPlayerManager`, the broadcasters, `XrrRpcDispatcher`, `XrrLink`, `XrrPeerDb`) only at class level; I did not audit each member's reset.
- **The call graph** resolves callees by last identifier, with a receiver map for member calls. Lambdas, function pointers, Lua→C++ binds and `xrr_lua_call_safe` targets are not followed, except the `OnSessionEnd` → `SetGameLoaded` chain, which I traced by hand.
- **Not traced in full:**
  - the dispatcher handlers (`net/xrr_rpc_*.cpp`) as reset seams. Only `handle_load_level` and `handle_session_reset` were read; `handle_client_ready` and `sync_join_all` were not;
  - the Lua `xrr_register_cleanup` hooks, beyond listing them and confirming `SetClientCreateGate(false)`;
  - the bodies of `XrrPlayerManager::reset`, `OnlineBulkAccumulator::reset`, `XrrRpcDispatcher::flush`, `MirrorRegistry` member coverage, `XrrPdaSync::on_session_end` / `on_world_reload`, `XrrSquadSync::clear` / `update`, the peer-side branch of the `XrrSquadSync::update` guard, and `idspace::host_free_all_leases`. Seam membership for these comes from their call sites, not from reading what they clear.
- **Which role enqueues into each "data-gated" queue** (rows 7–27 of the poll table) was not traced, so "both" means only that the guard does not test the role.
- **Thread-safety** of the statics touched off the main thread (`squadrows` `s_lock`, news i18n locks, transport `g_pump`) was out of scope.
- **Upstream engine code** outside the bridge calls (`Actor.cpp`, `MainMenu.cpp`, `Level_network.cpp`) was not read.
