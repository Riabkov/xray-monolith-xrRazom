# Step 2 decoupling — grounding data pack

Companion to `xrr_step2_netmanager_decoupling.md`. Raw extraction produced 2026-09-01
against `architecture-cleanup` @ f2aec5090 by the grounding pass's Wave 1 agents
(three over `xrr_net_manager_send.cpp`, two over `xrr_net_manager.cpp`, one over the
six small TUs + routing layer, one Lua/bridge, one external surface, one send-channel
forensics + header census), plus the Wave 2 measurements the design doc cites by
count. Committed so the design's load-bearing numbers are reproducible from the repo,
not from a chat session.

**Errata found after extraction** (the tables below are left as extracted; trust these
corrections where they conflict): `end_session` touches **50** direct members, not 49
(the miss is `m_L`); the Lua-bind census is **158 `.def(`** (17 member-pointer + 141
`&lua_*`) plus **12 module-level `def(`** — the "170 `.def(`" reading conflated the two
populations; cluster K8 holds **12** method definitions (the "14" counted two free-fn
sites).

All paths relative to `src/xrGame/xrRazom/`.

**Routing-primitive member union** (agreed independently by all six census agents):
`{ m_players, m_rpc, m_client, m_is_host, m_is_lan, m_lan_id }`.
Classification legend:
- `stateless` — transitive member set empty
- `routing-only` — transitive member set ⊆ the union above
- `stateful` — anything else

## §K Cluster assignment (Wave 2, corrected)

Partition of the 198 out-of-line definitions (112 send.cpp + 53 manager.cpp + 11
level_change + 9 alife_send + 6 peer_proxy + 4 send_level + 2 grenade_send + 1
net_script). Method ids: `S#` = §A.1 index, `M#` = §A.2 index; small-TU methods by name.

| Cluster | Defs | Members |
| --- | --- | --- |
| K1 routing primitives | 15 | SEND: S3–S11; MGR: M7, M38–M42 |
| K2 outbound domain senders | 96 | SEND: 84 (S13–S59, S62–S64, S67–S69, S73–S99, S101–S103, S105, S107, S111); ALIFE: 8 (all but `send_npc_weapon_change`); SNDLVL: 3 (`send_load_level`, `send_show_start`, `send_client_ready`); LVL: 1 (`send_peer_level_request`) |
| K3 peer-report | 8 | MGR: M27, M29–M33; SEND: S41, S42 |
| K4 transport + GNS handoff | 21 | MGR: M1–M6, M8, M9, M14–M17, M44–M48, M50–M53 |
| K5 join/boot/level latch pool | 23 | MGR: M11, M12, M19–M25, M43; LVL: 10 (all but `send_peer_level_request`); SNDLVL: `on_local_actor_net_spawned`; SEND: S100, S104 |
| K6 peer-proxy/dummy registry | 13 | MGR: M10, M13, M18, M35–M37; PROXY: all 6; SEND: S12 |
| K7 sub-object touchers | 5 | ALIFE: `send_npc_weapon_change`; GREN: both; SEND: S60, S61 |
| K8 send-TU domain scratch | 12 | SEND: S1, S2, S65, S66, S70–S72, S106, S108–S110, S112 |
| K9 connection health | 1 | MGR: M28 |
| K10 `m_player_sync` | 0 | (no owning methods) |
| K11 lifecycle root | 3 | MGR: M26, M34, M49 |
| K12 Lua registration | 1 | SCRIPT: `script_register` |

Per-TU check: MGR 6+6+21+10+6+1+3 = 53; SEND 9+2+2+1+2+12+84 = 112; ALIFE 8+1 = 9;
LVL 1+10 = 11; SNDLVL 3+1 = 4; GREN 2; PROXY 6; SCRIPT 1. Sum = 198.

## §G Interface-fit count ("16 of 112")

Senders in `xrr_net_manager_send.cpp` whose entire transitive call set is covered by
`XrrSendChannel`'s four virtuals (`send_rpc_to`, `send_rpc_all`,
`send_rpc_all_unreliable`, `get_my_snetid`) — i.e. relocatable through the interface
as-is. Derived from §A.1's "called manager methods" column:
rows **S22, S23, S24, S30, S31, S32, S34, S36, S38, S40, S58, S63, S64, S67, S68, S69**
= 16 of 112. Every other sender calls at least one of `send_to_host_reliable`/
`_unreliable`, `send_up_or_fanout`, `route_any_to_any`, `send_rpc_to_conn`,
`is_host`, or a dummy/identity lookup — none on the interface.

## §H The "48 of 96" measurement

Wave 2 seam-costing, fresh grep at f2aec5090: for each of K2's 96 senders, enumerate
qualified callers (`->name(` / `get()->name(`) across `src/xrGame`. **48 have exactly
one caller, and it is a `lua_*` adapter in `net/xrr_net_script.cpp`** — no C++ domain
module references them at all (quests/tasks, ranking, sleep, radio, weather, world
effector, HUD timer, doors, emission, mine plant, character select, screen msg,
teleport, and kin). Same sweep: 153 qualified call instances across 44 files for the
full 96; 59 of the 96 are referenced from `xrr_net_script.cpp`.

Regrowth counting (design doc premise 12): (a) declaration-regex
`rpc_|send_|relay_|broadcast_` over out-of-line `XrrNetManager::` definitions —
64 @ 5e2ba3628 → 121 @ f2aec5090; (b) full census diff — +119 definitions added, 77 of
them senders, −30 senders removed. Both regex-sensitive; state the pattern when
re-measuring.

## §0 Corrections to the grounding task's fact base (Wave 1)

| # | Fact-base claim | Finding |
| --- | --- | --- |
| 1 | 197 defs across 8 TUs | **198** — manager.cpp has 53 (static member fn `s_on_connection_changed` :1916 counts) |
| 2 | ~85 data members | **89** by full-header reading: 4 public + 85 private (incl. `m_L`, `m_cb_join_requested`, `static s_instance`) |
| 3 | Chokepoint 36/25/13/9/6 | **60/64/31/18/12** + get_my_snetid 57, all_unreliable 9, route_any_to_any 9, all_except 8, relay_raw 6, incl_joining 5, relay_player_state 2, to_conn_unreliable 1 |
| 4 | 158 `.def(` | verified (17 + 141); plus 12 module-level `def(` = 170 bind expressions total |
| 5 | send-channel: 1 impl, 1 consumer | confirmed; consumer uses 2 of 4 virtuals, never per-tick; origin 5e2ba3628 (2026-05-14, "decompose XrrNetManager god object"), header 498(msg)→433→1,244 |
| 6 | 402 get() sites | **401**, 60 files, all in xrRazom/ |
| 7 | — | zero engine files outside xrRazom/ reach the class in code |
| 8 | — | is_host 285 + is_session_active 123 = 41% of external call instances |
| 9 | — | 85 functions/fields take `XrrNetManager*`/`&` (route c) |
| 10 | — | public-member external access: m_player_sync 14, guards 3+3, m_item_condition_sent 1 |
| 11 | — | bridge surface: exactly one direct member touch (`xrr_on_item_condition_set` → `m_item_condition_sent`) |

## §A Method census

### §A.1 net/xrr_net_manager_send.cpp — 112 defs

Columns: idx | method | lines | direct members | called manager methods | transitive members | class.
"R-union" = the routing member union; "R-sub" = a subset of it.

| idx | method | lines | direct | calls | transitive | class |
|---|---|---|---|---|---|---|
| 1 | flush_actor_shots | 48-60 | m_pending_actor_shots | get_my_snetid, send_up_or_fanout | m_pending_actor_shots + R-union | stateful |
| 2 | resync_difficulty | 89-95 | m_is_host, m_players, m_L | is_session_active | m_is_host, m_players, m_L, m_client | stateful |
| 3 | ready_conns | 99-113 | m_players | — | m_players | routing-only |
| 4 | send_rpc_all | 115-120 | m_rpc | ready_conns | m_rpc, m_players | routing-only |
| 5 | send_rpc_all_incl_joining | 122-127 | m_rpc | ready_conns | m_rpc, m_players | routing-only |
| 6 | send_rpc_all_unreliable | 129-134 | m_rpc | ready_conns | m_rpc, m_players | routing-only |
| 7 | send_rpc_to | 136-153 | m_players, m_rpc | — | m_players, m_rpc | routing-only |
| 8 | send_rpc_to_conn | 155-158 | m_rpc | — | m_rpc | routing-only |
| 9 | send_rpc_to_conn_unreliable | 160-163 | m_rpc | — | m_rpc | routing-only |
| 10 | send_up_or_fanout | 168-174 | m_is_host | send_rpc_all, send_to_host_reliable | R-sub | routing-only |
| 11 | route_any_to_any | 180-187 | m_is_host, m_client, m_rpc | send_rpc_all_except | R-sub | routing-only |
| 12 | relay_npc_hit_to_peer | 191-206 | — | player_dummy_peer_netid, send_rpc_to | m_dummies, m_players, m_rpc | stateful (m_dummies) |
| 13 | send_peer_anim | 210-230 | m_is_host, m_client | get_my_snetid, ready_conns, send_up_or_fanout | R-union | routing-only |
| 14-18 | rpc_peer_anim / _item / _torso_item / _loop_item / _cancel | 232-262 | — | send_peer_anim | = #13 | routing-only |
| 19 | rpc_interact | 264-271 | — | send_up_or_fanout | R-sub | routing-only |
| 20 | rpc_use_intent | 275-284 | — | send_to_host_reliable | m_client | routing-only |
| 21 | rpc_door_state | 289-295 | — | send_up_or_fanout | R-sub | routing-only |
| 22 | rpc_radio_channel_state | 298-306 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 23 | rpc_get_task | 328-356 | — | get_my_snetid, send_rpc_all | R-sub | routing-only |
| 24 | rpc_task_enemy_spot | 361-373 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 25 | rpc_forced_task_state | 375-383 | — | get_my_snetid, send_up_or_fanout | R-union | routing-only |
| 26 | rpc_quest_list_request | 387-392 | — | send_to_host_reliable | m_client | routing-only |
| 27 | rpc_quest_list_response | 394-402 | — | send_rpc_to_conn | m_rpc | routing-only |
| 28 | rpc_quest_accept | 404-417 | — | send_to_host_reliable | m_client | routing-only |
| 29 | rpc_quest_skip | 419-424 | — | send_to_host_reliable | m_client | routing-only |
| 30 | rpc_quest_reward | 426-440 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 31 | rpc_stat_increment | 444-456 | — | send_rpc_all / send_rpc_to | m_players, m_rpc | routing-only |
| 32 | rpc_stat_increment_all | 458-467 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 33 | rpc_peer_progress_report | 472-478 | — | send_to_host_reliable | m_client | routing-only |
| 34 | rpc_peer_progress_restore | 480-486 | — | send_rpc_to | m_players, m_rpc | routing-only |
| 35 | rpc_peer_stats_report | 491-496 | — | send_to_host_reliable | m_client | routing-only |
| 36 | rpc_peer_stats_restore | 498-503 | — | send_rpc_to | m_players, m_rpc | routing-only |
| 37 | rpc_peer_condition_report | 508-513 | — | send_to_host_reliable | m_client | routing-only |
| 38 | rpc_peer_condition_restore | 515-520 | — | send_rpc_to | m_players, m_rpc | routing-only |
| 39 | rpc_peer_var_set | 524-530 | — | send_to_host_reliable | m_client | routing-only |
| 40 | rpc_peer_var_push | 532-538 | — | send_rpc_to | m_players, m_rpc | routing-only |
| 41 | local_peer_var_store | 540-547 | m_local_peer_vars | — | m_local_peer_vars | stateful |
| 42 | local_peer_var | 549-554 | m_local_peer_vars | — | m_local_peer_vars | stateful |
| 43 | rpc_peer_disguise_report | 561-570 | m_client | is_host, send_to_host_reliable | m_client, m_is_host | routing-only |
| 44 | rpc_peer_faction_change | 576-584 | m_client | is_host, send_to_host_reliable | m_client, m_is_host | routing-only |
| 45 | rpc_host_faction_set | 589-596 | — | is_host, send_rpc_to_conn | m_is_host, m_rpc | routing-only |
| 46 | rpc_request_name_change | 603-611 | m_client | is_host, send_to_host_reliable | m_client, m_is_host | routing-only |
| 47 | rpc_broadcast_name_change | 617-627 | — | is_host, send_rpc_all | m_is_host, m_players, m_rpc | routing-only |
| 48 | rpc_send_name_change_reject | 631-641 | — | is_host, send_rpc_to_conn | m_is_host, m_rpc | routing-only |
| 49 | rpc_peer_disguise_input | 646-655 | m_client | is_host, send_to_host_unreliable | m_client, m_is_host | routing-only |
| 50 | rpc_disguise_expose | 662-672 | — | is_host, send_rpc_to | m_is_host, m_players, m_rpc | routing-only |
| 51 | rpc_disguise_suspicion | 677-690 | m_players, m_rpc | is_host | m_is_host, m_players, m_rpc | routing-only |
| 52 | rpc_disguise_mirror | 696-708 | m_players, m_rpc | is_host | m_is_host, m_players, m_rpc | routing-only |
| 53 | rpc_disguise_mirror_to | 714-723 | — | is_host, send_rpc_to | m_is_host, m_players, m_rpc | routing-only |
| 54 | rpc_broadcast_my_disguise | 725-729 | — | is_host, get_my_snetid, rpc_disguise_mirror | R-union | routing-only |
| 55 | rpc_disguise_restore | 735-742 | — | is_host, send_rpc_to | m_is_host, m_players, m_rpc | routing-only |
| 56 | rpc_ranking_request | 744-749 | — | send_to_host_reliable | m_client | routing-only |
| 57 | rpc_ranking_response | 751-758 | — | send_rpc_to_conn | m_rpc | routing-only |
| 58 | rpc_pda_info | 760-766 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 59 | rpc_pda_stash_reveal | 772-779 | — | send_to_host_reliable | m_client | routing-only |
| 60 | rpc_mutant_loot_request | 787-796 | m_is_host, m_mirrors | is_session_active, send_to_host_reliable | m_is_host, m_client, m_mirrors | stateful |
| 61 | rpc_mutant_loot_close | 801-825 | m_is_host, m_mirrors | is_session_active, send_to_host_reliable | m_is_host, m_client, m_mirrors | stateful |
| 62 | rpc_mutant_looted_edge | 830-838 | m_is_host | is_session_active, send_rpc_all | R-sub | routing-only |
| 63 | rpc_rf_bind | 841-847 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 64 | rpc_emission_psy | 849-874 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 65 | rpc_anomaly_zones_sync | 876-908 | m_is_host, m_L, m_players | send_rpc_all | + m_rpc | stateful (m_L) |
| 66 | rpc_artifact_paths_sync | 910-954 | m_is_host, m_L, m_players | send_rpc_all | + m_rpc | stateful (m_L) |
| 67 | rpc_custom_sound | 956-965 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 68 | rpc_time_changed | 967-976 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 69 | rpc_weather_changed | 978-985 | — | send_rpc_all | m_players, m_rpc | routing-only |
| 70 | rpc_info_portion | 1074-1086 | m_applying_remote_info_portion | is_host, route_any_to_any | + R-sub | stateful (guard read) |
| 71 | rpc_info_portion_disabled | 1088-1100 | m_applying_remote_info_portion | is_host, route_any_to_any | + R-sub | stateful (guard read) |
| 72 | rpc_achievement_earned | 1114-1122 | m_applying_remote_achievement | route_any_to_any | + R-sub | stateful (guard read) |
| 73 | rpc_route_opened | 1124-1132 | — | route_any_to_any | R-sub | routing-only |
| 74 | rpc_encyclopedia_unlocked | 1134-1141 | — | route_any_to_any | R-sub | routing-only |
| 75 | rpc_pulse_anomaly | 1143-1153 | — | route_any_to_any | R-sub | routing-only |
| 76 | rpc_player_tag | 1155-1160 | — | route_any_to_any | R-sub | routing-only |
| 77 | rpc_player_chat | 1162-1167 | — | route_any_to_any | R-sub | routing-only |
| 78 | rpc_player_item_drop | 1169-1185 | — | send_up_or_fanout | R-sub | routing-only |
| 79 | rpc_player_item_pickup | 1187-1196 | — | send_up_or_fanout | R-sub | routing-only |
| 80 | request_entity_despawn | 1198-1204 | m_is_host, m_client, m_rpc | — | same | routing-only |
| 81-91 | rpc_inv_item_add / _remove / _mutate_condition / _count / _ammo / _gl / _addon_state / _slot_place / _remaining_uses / _upgrades / _se | 1229-1330 | — | send_to_host_reliable (+ file-static helpers xrr_inv_send_ready(this) :1211 / xrr_begin_inv_mutate(this,…) :1220 → is_session_active, is_host) | m_is_host, m_client | routing-only (helpers do domain serialization — field-mask header writes) |
| 92 | rpc_game_news | 1977-1993 | — | is_host, send_rpc_all | m_is_host, m_players, m_rpc | routing-only |
| 93 | rpc_hud_timer | 1995-2006 | — | is_host, send_rpc_all | same | routing-only |
| 94 | rpc_world_effector | 2008-2018 | — | is_host, send_rpc_all | same | routing-only |
| 95 | rpc_peer_mine_plant | 2022-2034 | — | is_host, send_to_host_reliable | m_is_host, m_client | routing-only |
| 96 | rpc_sleep_request | 2038-2044 | — | is_host, send_to_host_reliable | m_is_host, m_client | routing-only |
| 97 | rpc_sleep_begin | 2046-2052 | — | is_host, send_rpc_all | m_is_host, m_players, m_rpc | routing-only |
| 98 | rpc_time_advance_request | 2054-2061 | — | is_host, send_to_host_reliable | m_is_host, m_client | routing-only |
| 99 | rpc_peer_screen_msg | 2063-2070 | — | is_host, send_rpc_to | m_is_host, m_players, m_rpc | routing-only |
| 100 | check_peer_save_load_cooldown | 2076-2084 | m_peer_save_load_cooldown_ms | — | same | stateful |
| 101 | send_character_select | 2086-2102 | — | get_my_snetid, send_to_host_reliable | m_is_lan, m_lan_id, m_client | routing-only |
| 102 | send_peer_quicksave_request | 2104-2109 | — | get_my_snetid, send_to_host_reliable | same | routing-only |
| 103 | send_peer_load_last_save_request | 2111-2114 | — | send_to_host_reliable | m_client | routing-only |
| 104 | notify_transition_pending | 2119-2125 | m_transition_notice_sent | route_any_to_any | + R-sub | stateful |
| 105 | broadcast_game_saved | 2127-2133 | m_is_host | send_rpc_all | m_is_host, m_players, m_rpc | routing-only |
| 106 | send_peer_give_item | 2139-2246 | m_is_host, m_players | is_session_active, get_my_snetid, get_nickname, player_dummy_host_id, send_rpc_to, send_to_host_reliable | R-union + m_nickname, m_dummies | stateful |
| 107 | send_gift_section_to_peer | 2251-2274 | m_is_host | is_session_active, get_my_snetid, send_rpc_to | R-union | routing-only |
| 108 | send_money_transfer | 2281-2335 | m_is_host, m_players | is_session_active, get_my_snetid, get_nickname, send_rpc_to_conn, send_to_host_reliable | R-union + m_nickname | stateful |
| 109 | apply_teleport_filtered | 2357-2392 | m_last_tp_ms, m_last_tp_dest | — | same | stateful |
| 110 | send_teleport_all | 2394-2409 | m_is_host, m_players | apply_teleport_filtered, send_rpc_all | + m_last_tp_*, m_rpc | stateful |
| 111 | send_teleport_request | 2411-2421 | m_is_host | send_to_host_reliable | m_is_host, m_client | routing-only |
| 112 | handle_teleport_request | 2423-2442 | m_is_host | apply_teleport_filtered, send_rpc_all | + m_last_tp_*, m_players, m_rpc | stateful (receive-side handler in the send TU) |

Free functions embedded in the TU (not member defs): xrr_send_local_weapon_state_edge
:67, xrr_on_actor_item_drop :1334, ~14 bridge free fns at :1336-1917, static helpers
xrr_inv_send_ready :1211, xrr_begin_inv_mutate :1220, write_task_pstor_var :315,
xrr_own_item_to_voice :1592 (TU-static, 10 users).

### §A.2 net/xrr_net_manager.cpp — 53 defs

| idx | method | lines | direct | calls | class |
|---|---|---|---|---|---|
| 1 | init_gns | 101-141 | — (statics only) | — | stateless |
| 2 | instance | 143-147 | — (s_instance) | — | stateless |
| 3 | destroy | 149-153 | — (s_instance) | — | stateless |
| 4 | ctor | 155-182 | m_lan_id, m_nickname, m_nickname_hello, m_show_marks, m_cb_join_requested, m_gns_poll_running, m_gns_poll_thread | launches poll_loop thread | stateful |
| 5 | dtor | 184-189 | m_gns_poll_running, m_gns_poll_thread | — | stateful |
| 6 | poll_loop | 191-217 | m_gns_poll_running, m_pending_hello_conn, m_pending_disc_mutex, m_nickname_hello, m_pending_client_connected | get_my_snetid | stateful — GNS poll THREAD body |
| 7 | get_my_snetid | 221-233 | m_is_lan, m_lan_id | — | routing-only |
| 8 | get_nickname | 235-238 | m_nickname | — | stateful |
| 9 | set_nickname | 240-250 | m_nickname, m_nickname_hello, m_pending_disc_mutex | — | stateful |
| 10 | has_peer_data_lua | 252-256 | m_peer_db | — | stateful |
| 11 | host_broadcast_settling | 266-270 | m_is_host, m_broadcast_resume_at | — | stateful |
| 12 | set_game_loaded | 272-360 | m_game_loaded, m_is_host, m_rpc, m_pending_restore, m_fresh_rejoin_in_flight, m_boot_in_flight, m_host_post_transition, m_broadcast_resume_at, m_level_change_in_flight, m_ai_broadcast, m_phys_broadcast, m_corpse_broadcast | clear_pending_join | stateful |
| 13 | set_draw_player_marks | 412-438 | m_show_marks, m_dummies | — | stateful |
| 14 | drain_pending_disconnects | 442-502 | m_pending_disc_mutex, m_pending_disconnects, m_deferred_client_ready, m_players, m_peer_db, m_ai_broadcast | release_peer_proxy, clear_client_ready_redirects | stateful — spans K4/K5/K6/K7 |
| 15 | drain_pending_accepts | 506-529 | m_pending_disc_mutex, m_pending_accepts, m_is_host, m_poll_group | — | stateful |
| 16 | pull_inbound_messages | 531-589 | m_poll_group, m_rpc, m_client, m_L | — | stateful |
| 17 | drain_lost_connection | 597-624 | m_pending_lost_conn | — | stateful |
| 18 | refresh_sched_peer_views | 628-655 | m_sched_peer_views | player_dummy_host_ids | stateful |
| 19 | queue_join_notice | 657-664 | m_pending_join_notices | — | stateful |
| 20 | any_peer_in_flight | 666-677 | m_players, m_peer_db | — | stateful |
| 21-23 | client_ready_redirects / note_… / clear_… | 679-694 | m_client_ready_redirects | — | stateful |
| 24 | shroud_reconcile | 705-724 | m_is_host, m_pending_world_sync, m_shroud_on | shroud_release | stateful |
| 25 | shroud_release | 726-737 | m_shroud_on | — | stateful |
| 26 | update | 739-1184 | 32 direct members (see design doc §4.1) | drain_pending_accepts/disconnects, join_host, end_session ×2, start_host_auto, refresh_sched_peer_views, poll_peer_progress, update_connection_health, is_session_active, flush_actor_shots; ~40 xrr_* tick free fns under nine guards | stateful — per-tick lifecycle root |
| 27 | poll_peer_progress | 1190-1230 | m_is_host, m_client, m_last_actor_ptr, m_peer_progress_inited, m_peer_progress_ctr, m_last_sent_rank, m_last_sent_rep | rpc_peer_progress_report | stateful |
| 28 | update_connection_health | 1236-1274 | m_net_health_next_ms, m_game_loaded, m_is_host, m_players, m_client | — | stateful |
| 29 | seed_peer_progress_baseline | 1276-1282 | m_last_sent_rank, m_last_sent_rep, m_last_actor_ptr, m_peer_progress_inited | — | stateful |
| 30 | set_local_stats_blob | 1290-1307 | m_is_host, m_client, m_local_stats_blob, m_last_actor_ptr_stats, m_peer_stats_inited, m_last_sent_stats_blob | rpc_peer_stats_report | stateful |
| 31 | seed_peer_stats_baseline | 1309-1314 | m_last_sent_stats_blob, m_last_actor_ptr_stats, m_peer_stats_inited | — | stateful |
| 32 | set_local_condition_blob | 1321-1338 | m_is_host, m_client, m_local_condition_blob, m_last_actor_ptr_condition, m_peer_condition_inited, m_last_sent_condition_blob | rpc_peer_condition_report | stateful |
| 33 | seed_peer_condition_baseline | 1340-1345 | m_last_sent_condition_blob, m_last_actor_ptr_condition, m_peer_condition_inited | — | stateful |
| 34 | tick | 1347-1351 | — | update | inherits update's set |
| 35 | register_player_dummy | 1355-1377 | m_dummies, m_mirrors, m_show_marks | — | stateful |
| 36 | release_player_dummy | 1379-1395 | m_dummies, m_mirrors | — | stateful |
| 37 | any_peer_proxy_beyond | 1397-1416 | m_dummies | — | stateful |
| 38 | send_to_host_unreliable | 1418-1431 | m_client | — | routing-only; raw SteamNetworkingSockets(), bypasses m_rpc |
| 39 | send_to_host_reliable | 1433-1450 | m_client | — | routing-only; raw SteamNetworkingSockets() |
| 40 | relay_player_state_to_all_except | 1452-1463 | m_players | — | routing-only; raw |
| 41 | relay_raw_reliable_except | 1465-1480 | m_players | — | routing-only; raw |
| 42 | send_rpc_all_except | 1482-1491 | m_rpc | ready_conns | routing-only |
| 43 | is_join_complete | 1493-1498 | m_is_host, m_join_complete | is_session_active | stateful |
| 44 | start_host | 1529-1557 | m_is_host, m_poll_group, m_server | get_my_snetid | stateful |
| 45 | join_host | 1559-1578 | m_is_host, m_client | — | connection establishment |
| 46 | start_host_lan | 1580-1602 | m_is_host, m_is_lan, m_poll_group, m_server | — | stateful |
| 47 | join_host_lan | 1604-1622 | m_client, m_is_host, m_is_lan | — | connection establishment |
| 48 | start_host_auto | 1624-1657 | m_is_host | start_host / start_host_lan | stateful |
| 49 | end_session | 1659-1883 | **50 direct members** (49 + m_L; the session/level/report/peer-var/thread-handoff resets) | drain_lost_connection, shroud_release, clear_pending_join, clear_pending_faction, clear_player_dummy_maps, clear_pending_restore, drop_host_actor_wire_id, disarm_peerdb_keep_live_on_next_load; ~37 xrr_* clear/reset free fns + XrrPdaSync::on_session_end, XrrSquadSync::clear, XrrMcmSync::reset, XrrRpcDispatcher::broadcast_reliable | stateful — session teardown root |
| 50 | connect | 1885-1912 | m_client, m_pending_show_connecting | join_host_lan | stateful |
| 51 | s_on_connection_changed | 1916-1919 | — (s_instance) | on_connection_changed | GNS-thread trampoline |
| 52 | on_join_requested | 1924-1937 | m_pending_join_steam64 | — | stateful |
| 53 | on_connection_changed | 1939-2018 | m_pending_disc_mutex, m_pending_accepts, m_pending_disconnects, m_pending_hello_conn, m_client, m_pending_close_reason, m_pending_lost_conn, m_pending_session_lost | — | stateful — runs on GNS THREAD |

### §A.3 The six small TUs — 33 defs

**net/xrr_net_level_change.cpp (11):** disarm_peerdb_keep_live_on_next_load 47-50
(stateless; file-static), clear_level_sync_state 57-73 (m_npc_inv_queue,
m_online_bulk + 12 xrr_* clears), reset_level_state 274-314 (m_mirrors,
m_pending_world_sync, m_join_bulk_received, m_join_complete, m_deferred_client_ready,
m_transition_notice_sent), on_level_objects_removed 328-350 (m_mirrors, m_dummies),
on_host_level_change 357-507 (11 members), on_host_save_load 540-775 (8 members +
set_game_loaded closure), on_alife_load 785-818 (m_peer_db, m_players),
save_load_notify_pending 826-831, flush_pending_save_load_notify 833-867,
send_peer_level_request 873-891 (routing-only), handle_peer_level_request 896-957.

**sync/xrr_alife_send.cpp (9):** rpc_alife_entity_online 48-83, rpc_entity_released
85-91, rpc_entity_offline 93-107 (loops m_players raw + m_rpc.send_reliable —
deliberately UNGATED per its comment), rpc_npc_died 109-114, rpc_peer_npc_killed
116-123 (m_rpc.send_reliable direct), send_npc_script_anim 138-148,
send_npc_script_anim_clear 150-157, send_npc_prop_attach 183-196 — all routing-only
except noted; send_npc_weapon_change 125-134 (m_ai_broadcast).

**player/xrr_peer_proxy.cpp (6):** host_actor_wire_id 48-74, drop_host_actor_wire_id
76-85 (m_host_actor_wire_id), emit_join_sync_to 199-469 (m_online_bulk, m_players +
join Phase A bulk emitter), spawn_peer_proxy 477-709 (m_peer_db + registries),
release_peer_proxy 711-755 (m_peer_db + registries; calls rpc_entity_released
unqualified at :747), snapshot_all_proxy_relations 762-774 (m_peer_db).

**net/xrr_net_send_level.cpp (4):** send_load_level 37-187, send_show_start 189-205,
send_client_ready 207-245 (all routing-only), on_local_actor_net_spawned 247-291
(m_host_auto_attempted, m_client, m_game_loaded, m_pending_auto_rejoin).

**sync/xrr_grenade_send.cpp (2):** send_grenade_throw 21-36, send_player_grenade_throw
38-63 (both reach phys_broadcast()).

**net/xrr_net_script.cpp (1):** script_register 1025-~1220 (stateless registration).

## §B Routing layer

### §B.1 Primitives

| primitive | def | direct | transitive | notes |
|---|---|---|---|---|
| send_rpc_all | send.cpp:115 | m_rpc | +m_players | via ready_conns; was XrrSendChannel override |
| send_rpc_all_incl_joining | send.cpp:122 | m_rpc | +m_players | ready_conns(Invalid, true) |
| send_rpc_all_unreliable | send.cpp:129 | m_rpc | +m_players | was override (h:490) |
| send_rpc_to | send.cpp:136 | m_players, m_rpc | same | was override; manual netid→conn scan |
| send_rpc_to_conn | send.cpp:155 | m_rpc | same | thin forward |
| send_rpc_to_conn_unreliable | send.cpp:160 | m_rpc | same | thin forward |
| send_up_or_fanout | send.cpp:168 | m_is_host | +m_players, m_rpc, m_client | branches host/peer |
| route_any_to_any | send.cpp:180 (h:858) | m_is_host, m_client, m_rpc | +m_players | public, zero external callers |
| send_to_host_unreliable | mgr.cpp:1418 | m_client | same | raw SteamNetworkingSockets(), bypasses m_rpc |
| send_to_host_reliable | mgr.cpp:1433 | m_client | same | raw SteamNetworkingSockets() |
| relay_player_state_to_all_except | mgr.cpp:1452 | m_players | same | raw |
| relay_raw_reliable_except | mgr.cpp:1465 | m_players | same | raw |
| send_rpc_all_except | mgr.cpp:1482 | m_rpc | +m_players | via ready_conns(exclude) |
| get_my_snetid | mgr.cpp:221 | m_is_lan, m_lan_id | same | was override (h:55) |
| (helper) ready_conns | send.cpp:99, private h:933 | m_players | same | returns a static scratch buffer — main-thread-only |

### §B.2 Caller counts (complete; internal = inside an XrrNetManager:: method body)

| primitive | internal | external | total |
|---|---|---|---|
| send_to_host_reliable | 38 | 22 | 60 |
| send_rpc_all | 32 | 32 | 64 |
| send_rpc_to | 15 | 16 (incl. 2 via XrrSendChannel& in xrr_online_bulk.cpp:87,102) | 31 |
| send_up_or_fanout | 7 | 11 | 18 |
| send_rpc_to_conn | 5 | 7 | 12 |
| send_rpc_to_conn_unreliable | 0 | 1 (xrr_ai_broadcast.cpp:1240) | 1 |
| send_rpc_all_unreliable | 0 | 9 (player_sync 1, artifact 3, corpse 2, heli 1, physics 2) | 9 |
| send_rpc_all_incl_joining | 0 | 5 (mcm 2, world_mdata 1, world_seed 2) | 5 |
| relay_player_state_to_all_except | 0 | 2 (xrr_rpc_player_sync.cpp:90,496) | 2 |
| relay_raw_reliable_except | 0 | 6 (rpc_player_sync 2, rpc_world 2, wounded 2) | 6 |
| send_rpc_all_except | 1 | 7 (rpc_npc_trade 2, physics 1, world_items 4) | 8 |
| route_any_to_any | 9 | 0 | 9 |
| get_my_snetid | ~11 | ~46 | 57 |

External send_to_host_reliable callers: xrr_id_space.cpp:772, xrr_rpc_npc_hit.cpp:399,441,
xrr_player_sync.cpp:476,842,1206,1263, xrr_container_sync.cpp:1797,
xrr_corpse_sync.cpp:428,447, xrr_destroyable_sync.cpp:52, xrr_heli_sync.cpp:223,
xrr_npc_lock.cpp:260,274, xrr_pda_sync.cpp:225,247, xrr_peer_pstor.cpp:330,678,
xrr_physics_sync.cpp:1200, xrr_trade_sync.cpp:872,884,896.
External send_rpc_all callers: xrr_ai_broadcast.cpp:574,608, xrr_rpc_monster_ability.cpp:78,
xrr_alife_send.cpp:507, xrr_destroyable_sync.cpp:72,99, xrr_heli_sync.cpp:122,136,238,249,
xrr_npc_lock.cpp:149,272,350, xrr_pda_sync.cpp:139,151,163,175,198,212,
xrr_physics_sync.cpp:1198, xrr_relation_sync.cpp:490,547, xrr_telekinesis_sync.cpp:56,68,
xrr_world_items.cpp:740,812,851,869, xrr_world_objects.cpp:129,154,
xrr_zone_state_sync.cpp:148, xrr_squad_sync.cpp:338.
route_any_to_any internal callers: rpc_info_portion, rpc_info_portion_disabled,
rpc_achievement_earned, rpc_route_opened, rpc_encyclopedia_unlocked, rpc_pulse_anomaly,
rpc_player_tag, rpc_player_chat, notify_transition_pending.

## §C Data-member census (authoritative: 89 = 4 public + 85 private)

Public: m_applying_remote_info_portion (bool, :252), m_applying_remote_achievement
(bool, :259), m_player_sync (XrrPlayerSyncState, :1081), m_item_condition_sent
(unordered_map<u16,float>, :1087).

Private (line | name | type):
940 m_L lua_State* | 941 m_is_host bool | 946 m_host_directed_level_change bool |
954 m_transition_notice_sent bool | 965 m_level_change_in_flight bool |
966 m_peer_save_load_cooldown_ms u32 | 972 m_pending_save_load_notify xr_vector<PendingSaveLoadNotify> |
974 m_pending_join XrrPendingJoin | 975 m_join_died bool | 976 m_pending_restore XrrPendingRestore |
977 m_pending_faction xr_string | 978 m_host_eco_tier u8 | 980 m_is_lan bool |
981 m_game_loaded bool | 984 m_last_update_frame u32 | 985 m_pending_auto_rejoin bool |
986 m_pending_show_connecting bool | 989 m_pending_world_sync bool | 991 m_shroud_on bool |
993 m_fresh_rejoin_in_flight bool | 995 m_boot_in_flight bool | 997 m_coop_boot_latch bool |
1002 m_deferred_load_level xr_vector<XrrRawMessage> | 1003 m_join_bulk_received bool |
1011 m_host_auto_attempted bool | 1019 m_host_post_transition bool | 1020 m_broadcast_resume_at u32 |
1023 m_deferred_client_ready xr_vector<XrrRawMessage> | 1031 m_pending_join_notices xr_vector<PendingJoinNotice> |
1033 m_client_ready_redirects unordered_map<u64,u8> | 1037 m_join_complete bool |
1043 m_host_actor_wire_id u16 | 1047 m_show_marks bool | 1048 m_news_broadcast bool |
1049 m_last_tp_dest Fvector | 1050 m_last_tp_ms u32 | 1051 m_lan_id u64 | 1052 m_nickname xr_string |
1057 m_nickname_hello char[64] | 1058 m_players XrrPlayerManager | 1059 m_peer_db XrrPeerDb |
1060 m_server XrrServer | 1061 m_client XrrClient | 1062 m_rpc XrrRpcDispatcher |
1063 m_ai_broadcast XrrAiBroadcast | 1064 m_phys_broadcast XrrPhysBroadcast |
1065 m_corpse_broadcast XrrCorpseBroadcast | 1066 m_poll_group HSteamNetPollGroup |
1068 m_pending_actor_shots u32 | 1072 m_online_bulk OnlineBulkAccumulator{*this} |
1076 m_mirrors MirrorRegistry | 1118 m_last_sent_rank s32 | 1119 m_last_sent_rep s32 |
1125 m_net_health_next_ms u32 | 1126 m_peer_progress_ctr u32 | 1127 m_peer_progress_inited bool |
1128 m_last_actor_ptr const void* | 1132 m_local_stats_blob xr_string |
1133 m_last_sent_stats_blob xr_string | 1134 m_peer_stats_inited bool |
1135 m_last_actor_ptr_stats const void* | 1138 m_local_condition_blob xr_string |
1139 m_last_sent_condition_blob xr_string | 1140 m_peer_condition_inited bool |
1141 m_last_actor_ptr_condition const void* | 1147 m_local_peer_vars std::map<xr_string,xr_string> |
1149 m_sched_peer_views xr_vector<PeerView> | 1150 m_dummies XrrPlayerDummyRegistry |
1151 m_npc_inv_queue XrrNpcInventoryQueue | 1167 m_pending_client_connected atomic<bool> |
1168 m_pending_session_lost atomic<bool> | 1169 m_pending_close_reason char[128] |
1174 m_pending_lost_conn atomic<u32> | 1179 m_pending_session_reset atomic<bool> |
1185 m_pending_join_steam64 atomic<u64> | 1190 m_pending_disc_mutex std::mutex |
1191 m_pending_disconnects xr_vector<u32> | 1192 m_pending_accepts xr_vector<u32> |
1193 m_had_peers bool | 1197 m_pending_error xr_string | 1201 m_gns_poll_thread std::thread |
1202 m_gns_poll_running atomic<bool> | 1203 m_pending_hello_conn atomic<u32> |
1219 m_cb_join_requested CCallbackManual (STEAM_CALLBACK_MANUAL) | 1232 s_instance static.

Header-inline methods: 93 — ~80% thin forwarders onto sub-objects (m_dummies 17,
m_pending_join 11, m_pending_restore 7, accessor pairs for the broadcasters and
registries) plus scalar get/set pairs. Non-trivial inlines: is_host() :44,
is_session_active() :45 (m_is_host || m_client.is_connected()), has_active_peers()
:46, world_sync_ready() :690, host_avatar_host_id() :561,
consume_pending_auto_rejoin() :722.

## §D External surface

- `XrrNetManager::get()`: 401 sites, 60 files, all in xrRazom/. Top: mirror_registry 27,
  relation_sync 24, world_items 21, net_manager_send (free fns) 18, container_sync 17,
  rpc_player_sync 17, possession 13, npc_lock 13, rpc_npc_trade 13, trade_sync 12,
  pda_sync 12, rpc_monster_ability 11, rpc_join 11.
- `XrrNetManager::instance()`: 2 call sites — xrr_net_script.cpp:43 (the `M()` helper,
  ~105 downstream calls / 78 methods) and xrr_steam.cpp:29.
- Method usage from the get() population (993 instances, 162 distinct methods):
  is_host 285, is_session_active 123, mirrors 80, get_player_manager 38,
  has_active_peers 31, send_rpc_all 28, get_my_snetid 24, peer_db 23,
  phys_broadcast 21, player_dummy_host_id 21, send_to_host_reliable 16,
  is_player_dummy_local 15, send_rpc_to 11, long tail ≤8 each.
- Access routes: (a) inline get()->…: 9 sites. (b) cached local: 392 sites.
  (c) parameter/field `XrrNetManager*`/`&`: 85 distinct signatures/fields.
- Engine files outside xrRazom/: zero code reach (2 comment mentions).
- Public member external access: m_player_sync 14 (11 route-c in player/xrr_player_sync.cpp),
  m_applying_remote_info_portion 3, m_applying_remote_achievement 3,
  m_item_condition_sent 1.

## §E Lua + engine-bridge surfaces

- net/xrr_net_script.cpp: 158 `.def(` (17 `&XrrNetManager::` + 141 `&lua_*`) + 12
  module-level `def(` (7 `lua_*` — 5 facade accessors + 2 gated wrappers — and 5 direct
  free-function binds). Adapters touching manager data directly: exactly 2
  (lua_IsApplyingRemoteInfo, lua_IsApplyingRemoteAchievement — both public bools).
- The 17 member-pointer binds: IsHost, GetNickName, Connect, SetGameLoaded,
  SetNewsBroadcast, ResyncDifficulty, Update(tick), EndSession,
  ConsumePendingAutoRejoin, ConsumeShowConnecting, SetPendingError, PendingError,
  ClearPendingError, PendingJoinFaction, HostEcoTier, SetLocalStatsBlob,
  SetLocalConditionBlob.
- Engine bridge (~190 fns, audited in 4 groups, all resolved): roughly half reach the
  manager; ALL via public methods/accessors; the single direct member touch anywhere is
  xrr_on_item_condition_set → m_item_condition_sent (public). Dominant shape:
  get() null-check + is_host()/is_session_active() gate + one domain call.

## §F XrrSendChannel forensics

- Introduced by 5e2ba3628 (2026-05-14) — "refactor(xrRazom): decompose XrrNetManager
  god object into 6 focused classes"; commit message records the header at 498 lines
  before, 433 after; 1,244 at f2aec5090. File byte-identical since introduction
  (13 lines, 4 pure virtuals).
- One implementer (XrrNetManager, h:36), one consumer (OnlineBulkAccumulator,
  permanent ref member bound at h:1072 `m_online_bulk{ *this }`). Consumer calls
  get_my_snetid (:39,:91) and send_rpc_to (:87,:102) only.
- Cadence: begin/add_entity/flush only from emit_join_sync_to (one-shot per peer
  join); reset() from end_session :1876 and level teardown level_change.cpp:62;
  set_inbound_source_netid from the ALIFE_ONLINE_BULK receive handler. No per-tick path.
- Pre-commit xrr_online_bulk.h forward-declared `class XrrNetManager;` — no include
  cycle existed or returns. 71 files include xrr_net_manager.h; all 71 are .cpp.
