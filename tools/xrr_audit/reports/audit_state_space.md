# Audit: the lifecycle state space of an xrRazom session

Read-only audit of `develop-mt` at `bee90da32`. Every claim cites file + function. Nothing was built or run; every "reachable" verdict is reasoned from code, not observed in a log (**†** = not run in-game).

Abbreviations used in the flag vectors (peer side):

| Key | Flag | Key | Flag |
|---|---|---|---|
| **R** | `XrrWorldEntry::m_pending_auto_rejoin` | **GL** | `XrrNetManager::m_game_loaded` |
| **B** | `m_boot_in_flight` | **LS** | `XrrNetManager::m_live_sent` |
| **L** | `m_coop_boot_latch` | **D** | `XrrNetManager::m_host_directed_level_change` |
| **A** | `m_await_bundle` | **PJ** | `XrrPendingJoin::has()` |
| **G** | `m_await_group` | **E** | `xrr::worldrows` `s_peer.expected` (rows expected) |
| **W** | `m_pending_world_sync` | **PW** | `s_peer_world` (`xrr_peer_world()`) |
| **C** | `m_join_complete` | **K** | `m_own_pstor_kept` |
| **J** | `m_join_bulk_received` | **S** | `m_shroud_on` |
| **lnk** | `XrrLink::is_peer_connected()` (a link handle exists) | | |

---

## 0. Summary

- **Peer progression.** The world-entry progression on a peer really is one ordered phase sequence. `B`, `W`, `R` and `D` are slices of it. `B` is almost derivable: **`B ≡ W ∧ ¬GL`** holds in every phase except two transients (§2). `C` and `J` are ordered arrivals inside the hold phase.
- **Facts that do not fit a phase.** Some flags are not phases at all. `L` deliberately survives `reset()`. `PW` must outlive the session and phase 1 of level teardown. `LS` is an arrival that has no fixed order relative to `C`/`J`. `S` is actuator state. `K`, `join_died`, `join_relocated` and the stashes are data. `A`/`G` turn out to be ordered (A clears before G), so they are two sub-phases plus a deadline, not a free bitset (§2.4).
- **Reachable combinations.** Of the 2^10 = 1024 combinations of the ten core peer progression flags (R B L A G W J C GL S), I count **15 distinct intended vectors** across the four boot shapes, **about 6 transient vectors** (one tick or one handler) and **3 unintended vectors** (U1, U2, U4; §2.4). That is about 24 vectors, ≈ 2.3 % of the space. Two further unintended states, U3 (host side) and U5 (LS), lie outside these ten bits. The vector also fails to tell phases apart: "booting" and "aborted, back at the menu waiting for `end_session`" share `0110010001`, and U1 and U4 share `0000000010`.
- **Unintended state.** Code-derived cases, none observed:
  1. **U1 (damaging, but the trigger is rare).** A refused `ChangeLevel` leaves the peer in a live world with `C = J = 0`, its level caches cleared and its pending restore dropped. When the refusal happens during a host transition, the host has cleared the peer's ready/live marks, and no new `CLIENT_READY` ever comes. `xrr_level_any_peer_in_flight` then blocks **every later host transition and save load** until that peer disconnects. The trigger is narrow: `xrr_change_level` (`xrr_net_client.script`) returns true unconditionally once `ChangeLevel` returns. So "refused" means the `ChangeLevel` call throws, or the global is missing. Outside the test stub I found no path that returns false.
  2. **U2 (damaging).** A boot that aborts in the await-cut step or the boot hold leaves `L = 1` across `end_session`. The failed load returns to the main menu with no game-live tick (`CLevel::net_start6` → `main_menu on`). The next solo new game that passes through `fake_start` is then taken for a lost co-op boot (`check_coop_boot_landing` → `OnCoopBootLost` → disconnect).
  3. **U3 (known, harmless today).** Host side: a `PEER_LIVE` processed while that peer's `CLIENT_READY` sits deferred gives **live ∧ ¬ready**. `docs/guides/session_lifecycle.md` § "Who starts a transition" already documents it as harmless, and it heals (§4.1). The point here is only that the state can be represented at all.
  4. **Candidate.** The pre-game branch of `handle_load_level` arms B/L/W/A/G and only then calls `try_start_game`. That function has three silent returns (no `xrr_menu`, no `INSTANCE`, no `StartGame`), and nothing rolls the flags back (§2.4).
- **Strict verdict (§6).** One phase enum per role is a faithful replacement for **R, B, W, D, the A→G and C→J orders and the host's `XrrHostTransition` booleans**. Every reader of those can be written as a phase comparison. It is **not** a replacement for `L`, `PW`, `S`, `LS`, `K`, the await deadline or the data stashes. Those stay as fields beside the enum.
- **Does an enum help?** The evidence says it would, narrowly. U1 is a direct product of `reset_for_level()` clearing three progression flags *before* `handle_load_level` knows which branch it takes. An enum transition would have had to name the target phase of the refusal path. U2 is **not** fixed by an enum, because `L` is outside it. That one needs its own fix.

---

## 1. Flag table

Lifetime classes:
- **process**: lives for the whole process;
- **session**: cleared by `end_session`;
- **world entry**: from one `LOAD_LEVEL` to the next;
- **level**: cleared by `reset_level_state` / `on_level_objects_removed`;
- **actor-spawn**: re-armed on each actor `net_Spawn`;
- **scope**: an RAII or dynamic extent.

### 1.1 `XrrWorldEntry` (`net/xrr_world_entry.h`, state in `net/xrr_rpc_join.cpp`, file static `s_world_entry`)

| Flag | Role | Lifetime | Writers (file · function · set/clear · condition) | Readers (file · function · decision) | Derivable? |
|---|---|---|---|---|---|
| `m_await_bundle` (A) | peer | world entry (boot) | **set:** `xrr_rpc_join.cpp` `arm_await_bundle` from `handle_load_level`, every non-host `LOAD_LEVEL`, before branching. **clear:** `handle_world_create`, on dispatch with B; `handle_load_level` refused-ChangeLevel branch; `xrr_net_level_change.cpp` `boot_abort` (every abort); `reset()` | `awaiting_bundle()` / `awaiting_world_create()`: `xrr_await_world_cut` (whether WORLD_CREATE already ran at the menu) and `xrr_boot_hold` (proceed vs wait); the log in `handle_world_create` | A sub-phase. It always clears before G: `xrr_level_send_world_create` writes `WORLD_CREATE` then the snapshot on one reliable stream, both are jf=1, and `dispatch_pending_join` keeps wire order. When a `LOAD_LEVEL` is deferred, both go into the same deferred queue (`dispatch_typed`). A=1 ∧ G=0 is unreachable |
| `m_await_group` (G) | peer | world entry (boot) | **set:** `arm_await_bundle`. **clear:** `xrr_net_rpc.cpp` `dispatch_typed`, when `PEER_PSTOR SNAPSHOT_END` is **held**; refused branch; `boot_abort`; `reset()` | `awaiting_bundle()` → `xrr_boot_hold` | The second sub-phase after A (see A) |
| `m_await_bundle_since` | peer | boot | `arm_await_bundle` (stamp); `settle_await` (0 once A and G are both clear); `reset()` | `await_bundle_expired` → `boot_abort_reason` (180 s ceiling, then error + `request_session_reset`) | ≡ "A ∨ G armed at time t". The stamp is data |
| `m_boot_in_flight` (B) | peer | world entry | **set:** `handle_load_level` fresh-rejoin branch; pre-game branch, only if no auto-rejoin is queued; ChangeLevel branch, only once `lua_change_level` returned true; `consume_pending_auto_rejoin`, when it returns true. **clear:** `xrr_net_manager.cpp` `set_game_loaded(true)` (any role, any call); `boot_abort_superseded`; `reset()` | `handle_world_create` (discard WORLD_CREATE with no build in flight); `dispatch_typed` (defer `LOAD_LEVEL`, and `WORLD_CREATE`/`WORLD_ROWS` behind a deferred one) | **≈ W ∧ ¬GL** (§2.2). The exceptions are the superseded-abort transient and `SESSION_RESET` mid-boot |
| `m_coop_boot_latch` (L) | peer | **crosses `end_session`** | **set:** fresh-rejoin branch; pre-game branch; `consume_pending_auto_rejoin`. **clear:** `consume_coop_boot_latch` in `check_coop_boot_landing`, at the first game-live tick on a peer; `reset()` **only if `m_pending_auto_rejoin`** | `check_coop_boot_landing` (fake_start with no link → `OnCoopBootLost`) | No. It is a deliberate cross-reset survivor |
| `m_pending_world_sync` (W) | peer | world entry | **set:** fresh-rejoin; pre-game (both sub-cases); ChangeLevel success. **clear:** `xrr_mirror_registry.cpp` `xrr_should_hold_load`, once `world_sync_ready()`; `reset_for_level()` (from `reset_level_state`: every `LOAD_LEVEL`, `SESSION_RESET`, host paths); `reset()` | `shroud_reconcile`; `tick_peer_world_entry` (×2); `run_player_streams`; `xrr_intercept_level_change` (drop changer contact); `xrr_should_hold_load`; `lua_net_join_settling` (Lua `JoinSettling`); the log in `handle_join_bulk_complete` | No. It is the root progression bit |
| `m_join_bulk_received` (J) | peer | world entry | **set:** `handle_join_bulk_complete`. **clear:** `reset_for_level`, `reset` | `world_sync_ready` (only) | ≡ "JOIN_BULK_COMPLETE dispatched this entry"; ordered after C on the wire |
| `m_join_complete` (C) | peer | world entry | **set:** `handle_join_pre_complete`. **clear:** `reset_for_level`, `reset` | `is_join_complete()` → `xrr_settings.cpp` (rename), `xrr_map_mark_sync.cpp` `xrr_map_mark_forward` and `xrr_map_focus_update` | ≡ "JOIN_PRE_COMPLETE replayed this entry"; implies GL (§2.2) |
| `m_pending_auto_rejoin` (R) | peer | world entry → menu | **set:** fresh-rejoin branch. **clear:** `consume_pending_auto_rejoin` (Lua `xrr_menu.script` `Update` → `StartGame`); `reset()` | `auto_rejoin_pending()`: pre-game branch (skip a second `StartGame`), the `on_local_actor_net_spawned` log; `reset()` (decides whether to drop L) | ≡ phase "rejoin queued" |
| `m_own_pstor_kept` (K) | peer | world entry | **false:** every `LOAD_LEVEL` (`handle_load_level`, before branching); `reset()`. **true:** ChangeLevel branch, **before** `lua_change_level`, so it also stays true when the change is refused | `sync/xrr_peer_mdata.cpp` (the apply keeps the host-held cache); `sync/xrr_peer_pstor.cpp` (keep own pstor) | ≡ "this entry's shape is ChangeLevel (issued or refused)". Shape payload |
| `m_shroud_on` (S) | peer | session (kept by `reset`, but released first) | **set:** `shroud_reconcile`, when W. **clear:** `shroud_release` (from `shroud_reconcile` when W is clear, from `xrr_should_hold_load`, from `reset_session_flags`) | `shroud_reconcile`, `shroud_release` (idempotence) | ≈ W with up to one tick of lag. Actuator state |
| `m_host_auto_attempted` | both (acts on host intent) | actor-spawn | **set:** `maybe_host_auto_start`. **clear:** `on_local_actor_net_spawned` (`rearm_host_auto`) | `maybe_host_auto_start` | No. Orthogonal |
| `m_awaiting_host` (`XrrNetManager`) | peer | session | **set:** `enter_session` (every peer join). **clear:** `on_host_answered`, from `handle_show_start` and the pre-game branch of `handle_load_level`, each only once its `xrr_menu.INSTANCE` call ran; `reset_session_flags` | `is_connecting` (with a peer link and no level) → Lua `IsConnecting`, `cancel_connect` | No. Orthogonal |
| `m_join_relocated` | peer | boot | **set:** `xrr_relocate_join_actor`. **clear:** `take_join_relocated` in `xrr_seed_join_health`; `reset` | `xrr_seed_join_health` | No. Data within one boot |
| `m_join_died` | peer | world entry | **set:** `xrr_seed_join_health`. **clear:** `tick_peer_world_entry` (after the kill), `reset` | `tick_peer_world_entry` | No. Data |
| `m_pending_faction`, `m_join_health`, `m_host_eco_tier`, `m_pending_world_modes` (-1 = none), `m_pending_clock_*` (0 = none) | peer | session | `handle_world_create`, `handle_show_start`, `xrr_await_world_cut` (clock); taken in `xrr_apply_world_create`; `reset` | `xrr_apply_world_create`, `xrr_seed_join_health`, Lua `PendingJoinFaction`/`HostEcoTier` | Data stashes with sentinel-encoded presence |
| `m_deferred_load_level` (queue) | peer | session (deliberately not per level) | `dispatch_typed` (`defer_load_level`); taken by `replay_deferred_load_level`, `boot_abort_superseded`; `reset` | `has_deferred_load_level()`: `dispatch_typed` (actor-state messages follow it in), `xrr_await_world_cut` (superseded check), `replay_deferred_load_level` | Data queue |
| `m_held_actor_state` (queue) | peer | session | `dispatch_typed` (`hold_actor_state`, while ¬(GL ∧ g_pGameLevel)); taken in `set_game_loaded(true)`; dropped by `handle_load_level`, `boot_abort_superseded`; `reset` | `set_game_loaded(true)` (replay) | Data queue |

### 1.2 `XrrNetManager` (`net/xrr_net_manager.h/.cpp`)

| Flag / predicate | Role | Lifetime | Writers | Readers | Derivable? |
|---|---|---|---|---|---|
| `m_is_host` | both | session | `enter_session` (set); `reset_session_flags` (clear) | `is_host()` everywhere; the step order of `end_session` | No |
| `m_game_loaded` (GL) | **both, different writers** | world | Lua `xrr_callbacks.script` `actor_on_first_update` → `set_game_loaded(true)`; Lua `xrr_core.script` `xrr_session_cleanup` → `false`; `handle_load_level` fresh-rejoin and ChangeLevel success (`false`); `on_host_level_change` (**raw write `false`**, host only); `xrr_level_on_host_save_load` (`set_game_loaded(true)`, host); `reset_session_flags` (`false`) | `update` (`game_live`); `handle_load_level` (branch); `dispatch_typed` (actor-state hold); `service_session_lifecycle` (`was_connecting`); `send_peer_goodwill`; `update_connection_health`; `xrr_mcm_sync.cpp`; `xrr_alife_teleport.cpp` (host transitioning); `xrr_player_sync.cpp` ×2 | No (engine/Lua event) |
| `m_live_sent` (LS) | peer | world entry, **not** reset by `end_session` | `send_peer_live_if_settled` (set); `set_game_loaded(true)` (clear) | `send_peer_live_if_settled`; `peer_live_sent()` → `xrr_level_music_sync.cpp` `xrr_handle_level_music`; `send_peer_goodwill` | No (it depends on the gear restore). Stale-true through every load window and after a session end; safe only because its readers also require GL or are dispatched only under `game_live` |
| `m_host_directed_level_change` (D) | peer | world entry | **set:** `handle_load_level` (top, and again in fresh-rejoin). **clear:** refused branch; `xrr_intercept_level_change` (consumed when change_level runs); `xrr_relocate_join_actor` (graph-vertex boot); `reset_session_flags` | `xrr_intercept_level_change` (host order vs a changer request to forward); `xrr_alife_teleport.cpp` | ≈ "LOAD_LEVEL accepted, engine has not consumed it". A sub-phase |
| `m_peer_chain_window` | peer | scope (Lua-bracketed) | Lua `xrr_patch_workshop.script` set/clear; `reset_session_flags` | `xrr_client_alife_create_blocked`, `xrr_item_intent_send.cpp` ×2, `xrr_container_intent.cpp` | Orthogonal (dynamic extent) |
| `m_pending_session_reset` | both | one tick | `request_session_reset` (SESSION_RESET handler, bundle expiry, no-cut abort); cleared in `service_session_lifecycle`, `reset_owned_subsystems` | `service_session_lifecycle`; `boot_abort_reason` (`session_reset_pending`) | Command latch |
| `m_had_peers` | host | session | `update` (end of tick), `reset_session_flags` | `update` (unpause edge) | ≡ the previous tick's `!peers().empty()` |
| `is_session_active()` | both | — | — | 169 sites / 55 files | `m_is_host ∨ lnk` |
| `has_active_peers()` | both | — | — | 49 / 29 | `lnk ∨ !peers().empty()` |
| `is_join_complete()` | both | — | — | 3 real callers | `¬session ∨ host ∨ C` |
| `world_sync_ready()` | peer | — | — | 1 real caller (`xrr_should_hold_load`) | `J ∧ ¬mirrors.has_pending_spawns()` |
| `host_broadcast_settling()` | host | — | — | `dispatch_typed`, `replay_deferred_client_ready`, `xrr_vehicle_sync.cpp` | `m_is_host ∧ tr.settling(now)` |
| `will_host()` / `host_session_intended()` | both | — | — | `xrr_level_on_alife_load`, `xrr_vehicle_sync.cpp`, Lua `WillHost`, `maybe_host_auto_start` | Derived from setting + link |
| `game_live` (local in `update`) | both | frame | computed twice per tick | gates the whole `update` body | `GL ∧ g_pGameLevel` |

Role and lifetime for the tables below, unless a row says otherwise:
- **1.3:** host-only, session-scoped (`reset` from `reset_session_modules`), with a `reset_for_level` from `reset_level_state`. `m_notice_sent` is also written on peers, and `on_level_live` runs on peers too, where it returns false at once.
- **1.4:** host-only (peers have an empty `XrrPlayerManager`), session-scoped through `XrrPlayerManager::reset`.
- **1.5:** the role is given per row. Process object; per-session state cleared by `close_session` / `clear_handoff`.
- **1.6:** both roles, main thread. The queues are session-scoped (`flush`); the watermark is process-scoped.
- **1.7:** peer-only except `s_client_create_gate` (also peer-gated).

The "Derivable?" column is filled where the answer is not "no".

### 1.3 `XrrHostTransition` (`net/xrr_host_transition.h`, `net/xrr_net_level_change.cpp`)

| Flag | Lifetime | Writers | Readers | Derivable? |
|---|---|---|---|---|
| `m_post_transition` | transition | `begin` (set, from `on_host_level_change`); `on_level_live` (clear); `reset` | `on_level_live` | phase "transitioning" |
| `m_in_flight` | transition | `begin` (set); `on_level_live`, `abort`, `reset` (clear) | `xrr_level_handle_peer_request` (drop a 2nd request) | ≡ `m_post_transition` in every reachable state. Both are set in `begin` and cleared together in `on_level_live`/`reset`; `abort` clears only `m_in_flight`, and it is only called when `begin` has not run (`m_post_transition` already false) |
| `m_resume_at` | settle window | `begin` (0), `on_level_live` (now + 750), `clear_settle_deadline` (host save load), `reset` | `settling` → `host_broadcast_settling`, `run_host_broadcasts` | phase "settling" + deadline |
| `m_notice_sent` | edge | `mark_notice_sent` (`xrr_join_notify_transition_pending`, **on peers too**); consumed in `on_host_level_change`, `xrr_level_change_refused`; `abort`, `reset_for_level`, `reset` | same | Edge latch. On peers it is written and never consumed except by `reset_for_level` |
| `m_peerdb_keep_live` | one alife load | `begin` (set); consumed in `xrr_level_on_alife_load`, `xrr_level_on_host_save_load`; `reset` | `xrr_level_on_alife_load` | ≡ "this alife load follows a `begin`" |
| `m_deferred_client_ready` | settle window | `dispatch_typed` (defer); `take_` in `replay_deferred_client_ready`; `drop_conn`; `reset_for_level` (**drops them on a transition**); `reset` | `replay_deferred_client_ready` | Data queue |
| `m_client_ready_redirects` | session | `note_redirect`, `clear_redirects` (`handle_client_ready` matching level, disconnect), `reset` | `handle_client_ready` (≤ 3) | Counter |
| `m_save_load_notify` | one save load | `queue_save_load_notify`, `clear_save_load_notify`, `take_` (`xrr_level_flush_save_load_notify` from `xrr_on_alife_load`) | flush | Data queue |
| `s_host_menu_block` (`xrr_net_manager.cpp`, missed in the brief) | host save load | `xrr_arm_host_menu_block` (`xrr_level_on_host_save_load`), `xrr_clear_host_menu_block` (`CGamePersistent::game_loaded`), 30 s self-expiry | `xrr_host_menu_blocked` | Phase "host loading a save" |

### 1.4 `XrrPlayerManager` per-peer state (`player/xrr_player_manager.*`)

| State | Writers | Readers | Notes |
|---|---|---|---|
| `m_peers` entry (`PeerInfo`) | `add_peer` (`xrr_net_handshake.cpp`, HELLO accepted); `remove_peer` (`drain_pending_disconnects`); `reset` | everything | presence = "HELLO accepted" |
| `PeerInfo::departing` | `mark_departing` (disconnect drain) | `ready_conns` | transient until `remove_peer` in the same function |
| `PeerInfo::ever_ready` | `mark_ever_ready` (`handle_client_ready`) | `was_ever_ready` (disconnect notice), `OnClientReady` first_ready | per connection |
| `m_ready_peers` (**ready**) | **set:** `sync_join_all` (`handle_client_ready`). **clear:** `clear_ready` from the `handle_client_ready` redirect, `on_host_level_change` (all peers), `xrr_level_on_host_save_load` (all), `remove_peer`, `reset` | `is_ready`: 15 sites (`ready_conns`, `update_connection_health`, `send_rpc_world_to_conn`, `relay_raw_reliable_except`, `handle_client_ready` dup, `xrr_join_resync_difficulty`, rename, alife send ×3, squad, player sync, ai broadcast, world) | `sync_join_all`'s own dup check repeats the `is_ready` check at the top of `handle_client_ready`, so its `return false` is dead |
| `m_world_peers` (**world-subscribed**) | **set:** `xrr_level_send_world_create` when `with_cut`. **clear:** `xrr_level_on_host_save_load`, `send_rpc_world_to_conn` / `relay_raw_reliable_except` on failure, `remove_peer`, `reset` | `is_world_reachable` (= ready ∨ subscribed) → `ready_conns(World)` | survives `clear_ready` by design |
| `m_live_peers` (**live**) | **set:** `mark_live` (`PEER_LIVE` case in `xrr_dispatch_join_msg`), **not conditioned on ready**. **clear:** `clear_ready` (always together with ready) | `is_live` → `xrr_level_any_peer_in_flight` (the transition and save-load barrier) | live ∧ ¬ready is reachable (U3) |
| `m_report_discard` | `begin_report_discard` (`xrr_level_on_host_save_load`); `end_report_discard` (`client_ready_passes_discard`, `handle_client_ready`, `remove_peer`); `reset` | `discards_reports` (`client_ready_passes_discard`, `keeps_wire_order`), `drop_report` (`xrr_peer_data_for_conn`) | from DETACH to CLIENT_READY for the loaded world |
| `PeerPlayerData::has_character`, `fresh_character` (`XrrPeerDb`, missed in the brief) | `handle_peer_character_select` (both true), `handle_client_ready` (true), sidecar load (`xrr_peer_db.cpp`); `fire_peer_new_character` clears fresh | barrier, `on_host_level_change` (skip LOAD_LEVEL), redirect condition, returning check, `HasPeerData` (Lua `OnPlayerConnected` routing), id-space, possession | **world-scoped, not session-scoped**: PeerDb lives with the world |

### 1.5 `XrrLink` (`net/xrr_link.h/.cpp`)

| State | Writers | Readers |
|---|---|---|
| link handle (`m_client`), i.e. `is_peer_connected()` | `connect_steam`/`connect_lan` (assign); poll-thread `on_connection_changed` (cleared on ClosedByPeer/ProblemDetected); `close_session` | `is_session_active`, `has_active_peers`, `is_connected_to_host` and many more (27 sites). **True while still connecting, before HELLO** |
| `is_listening()` | `open_listen_*`, `close_session` | `will_host`, `sync_lua_session_flags`, Lua `XrrIsHosted` |
| `m_pending_lost_conn` (parked) | set by the poll thread on a close; drained by `drain_lost_connection` | `has_parked_lost_conn` → `end_session` guard |
| `m_pending_session_lost`, `m_pending_client_connected`, `m_pending_hello_conn`, `m_pending_join_steam64` | atomics, poll thread → main thread | `take_*` in `service_session_lifecycle` |

### 1.6 `XrrRpcDispatcher` holds (`net/xrr_net_rpc.*`)

| State | Writers | Readers |
|---|---|---|
| `m_queue`, `m_join_flow_pending` | `enqueue`, `requeue_superseded_boot`, `flush`, `purge_type`, `dispatch_pending_join` | the pumps |
| `m_deferred` (budget backlog) | `dispatch_pending` | `dispatch_pending`, `peek_boot_message`, `take_boot_cut` |
| `s_drop_all_seq`, `s_drop_nonworld_seq` (watermark, process lifetime, never reset) | `xrr_msg_queue_drop_preceding` (`handle_load_level` fresh-rejoin = all, ChangeLevel = keep world); `requeue_superseded_boot` | `is_dropped_by_watermark` in every pump |
| boot cut | `take_boot_cut` (moves `WORLD_ROWS` up to the first boundary) | `poll_boot_message` |

### 1.7 `MirrorRegistry` and neighbours (`mirror/xrr_mirror_registry.*`)

| State | Writers | Readers | Lifetime |
|---|---|---|---|
| `s_peer_world` (PW) | `xrr_peer_world_begin` (`xrr_on_alife_load` when `xrr_is_peer_session()`); `xrr_peer_world_end` (`on_level_objects_removed`) | 35 sites, 18 files, mostly engine creature classes | **level-object lifetime**: deliberately outlives `end_session` and teardown phase 1 |
| pending spawn/setup/weapon/slot/grenade queues | `begin_level_teardown` (from `reset_level_state`), `clear` | `has_pending_spawns` → `world_sync_ready` | level |
| `s_client_create_gate` | Lua `xrr_patch_client.script` → `SetClientCreateGate(true)`, cleanup hook → false | `xrr_client_alife_create_blocked` (also requires `xrr_is_peer_session()`) | Lua-VM-ish; survives the VM, hence the session check |
| `xrr::worldrows` `s_peer.expected` (E), `.state` (missed in the brief) | `peer_arm_expected` (fresh-rejoin, pre-game); `peer_reset` (every `LOAD_LEVEL`, superseded, session end) | `xrr_await_world_cut` (`peer_rows_expected`, `peer_rows_missing`) | world entry. ≡ "shape builds from rows" |
| `xrr::idspace` peer world-ids latch, stashed lease (missed) | `handle_load_level`, `xrr_apply_world_create`, `set_game_loaded`, session end | id space | world entry |

`mirror/xrr_mirror_registry.h` holds no level-teardown bool. `begin_level_teardown` (from `reset_level_state`) and `clear` (from `on_level_objects_removed`) are operations on the queues. The only teardown "flag" is `s_peer_world`, set and cleared as above.

---

## 2. Peer world-entry state machine (as implemented)

### 2.1 Phases and events

| # | Phase | Entered by (file · function) |
|---|---|---|
| P0 | Menu, no session | process start / `end_session` |
| P1 | Connecting | `XrrNetManager::connect` / `join_host` (link handle assigned), HELLO sent by `XrrLink::poll_loop` |
| P2 | Faction screen (new nickname only) | `SHOW_START` → `handle_show_start` (sets PJ, eco tier) |
| P3 | LOAD_LEVEL accepted at the menu | `LOAD_LEVEL` (join-flow pump at the menu) → `handle_load_level` pre-game branch → `try_start_game` |
| P3r | Rejoin queued (still in the old world, then at the menu) | `handle_load_level` fresh-rejoin branch; `Console->Execute("disconnect")` |
| P3c | ChangeLevel issued (still in the old world) | `handle_load_level` ChangeLevel branch, `lua_change_level` returned true |
| P4 | Await cut (loading event) | `CLevel::xrr_net_start_await_cut` → `xrr_await_world_cut` |
| P5 | Server build / connect | `net_start1/2`; `xrr_relocate_join_actor` (PJ = 0, D = 0); `xrr_on_alife_load` (PW = 1) |
| P6 | Boot hold | `CLevel::xrr_net_start_hold` → `xrr_boot_hold` (waits for A = G = 0) |
| P7 | World step → actor spawn | `xrr_net_start_world` (`xrr_seed_join_health`, `xrr_apply_world_create`); actor `net_Spawn` → `on_local_actor_net_spawned` → `CLIENT_READY` |
| P8 | Hold, world live behind the load screen | Lua `actor_on_first_update` → `set_game_loaded(true)` (GL = 1, B = 0, LS = 0, held state replayed); next tick `check_coop_boot_landing` consumes L |
| P8a | Hold, pre-complete | `JOIN_PRE_COMPLETE` (held and replayed, or budget-exempt in `dispatch_pending`) → C = 1 |
| P8b | Hold, bulk landed | `JOIN_BULK_COMPLETE` (jf = 0, so only under `game_live`) → J = 1; release waits for the mirror queues to drain |
| P9 | Live | `CGamePersistent::game_loaded` → `xrr_should_hold_load` (W = 0, `shroud_release`) |
| — | PEER_LIVE | `send_peer_live_if_settled`, anywhere in P8–P9 once the restore settles (LS = 1). **Not ordered against P8a/P8b** |

### 2.2 Flag vectors per phase and per boot shape

Columns: R B L A G W J C GL S (core), plus D PJ E PW lnk K. "x" = 0 or 1 depending on message timing; "↑" = set in that phase.

**Shape 1: fresh join from the menu**

| Phase | R | B | L | A | G | W | J | C | GL | S | D | PJ | E | PW | lnk | K | Leaves on |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| P0 | 0 | 0 | 0* | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | Connect |
| P1 | 0 | 0 | 0* | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1 | 0 | `SHOW_START` (new) / `LOAD_LEVEL` (known) |
| P2 | 0 | 0 | 0* | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1 | 0 | 0 | 1 | 0 | character select → host replies `LOAD_LEVEL` |
| P3 | 0 | 1 | 1 | 1→x | 1→x | 1 | 0 | 0 | 0 | 0→1 | 1 | 1 | 1 | 0 | 1 | 0 | `StartGame`; WORLD_CREATE / SNAPSHOT_END may already land at the menu |
| P4 | 0 | 1 | 1 | x | x | 1 | 0 | 0 | 0 | 1 | 1 | 1 | 1 | 0 | 1 | 0 | WORLD_CREATE seen + rows ok |
| P5 | 0 | 1 | 1 | x | x | 1 | 0 | 0 | 0 | 1 | 0 | 0 | 1 | 1 | 1 | 0 | connect done |
| P6 | 0 | 1 | 1 | x→0 | x→0 | 1 | 0 | 0 | 0 | 1 | 0 | 0 | 1 | 1 | 1 | 0 | A = G = 0 |
| P7 | 0 | 1 | 1 | 0 | 0 | 1 | 0 | 0 | 0 | 1 | 0 | 0 | 1 | 1 | 1 | 0 | first update |
| P8 | 0 | 0 | 1→0 | 0 | 0 | 1 | 0 | x | 1 | 1 | 0 | 0 | 1 | 1 | 1 | 0 | JOIN_PRE_COMPLETE |
| P8a | 0 | 0 | 0 | 0 | 0 | 1 | 0 | 1 | 1 | 1 | 0 | 0 | 1 | 1 | 1 | 0 | JOIN_BULK_COMPLETE |
| P8b | 0 | 0 | 0 | 0 | 0 | 1 | 1 | 1 | 1 | 1 | 0 | 0 | 1 | 1 | 1 | 0 | mirrors drained + `game_loaded()` |
| P9 | 0 | 0 | 0 | 0 | 0 | 0 | 1 | 1 | 1 | 0 | 0 | 0 | 1 | 1 | 1 | 0 | — |

\* L can be a stale 1 here: U2.

S turns on in P3 **at the menu**: `shroud_reconcile` runs in `update`, which `xrr_menu_tick` drives. That mutes and locks input at the menu for the tick before `StartGame` takes over.

**Shape 2: host-directed cross-level transition (ChangeLevel)**, from P9

| Phase | R | B | L | A | G | W | J | C | GL | S | D | PJ | E | K | Note |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| P3c | 0 | 1 | 0 | 1 | 1 | 1 | 0 | 0 | 0 | 1 | 1 | **0** | 0 | 1 | `set_game_loaded(false)` clears PJ, so no relocation; the ChangeLevel carries the destination |
| change_level runs | 0 | 1 | 0 | 1 | 1 | 1 | 0 | 0 | 0 | 1 | 0 | 0 | 0 | 1 | `xrr_intercept_level_change` consumes D; `on_level_objects_removed` → PW = 0 |
| P4–P7 | 0 | 1 | 0 | x→0 | x→0 | 1 | 0 | 0 | 0 | 1 | 0 | 0 | 0 | 1 | `builds = false`, so the await-cut step proceeds without rows |
| P8–P9 | as shape 1, L = 0 throughout, K = 1 | | | | | | | | | | | | | | |

**Shape 3: same-level reload / save-load DETACH (fresh rejoin)**, from P9

| Phase | R | B | L | A | G | W | J | C | GL | S | D | PJ | E | Note |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| P3r (old world) | 1 | 1 | 1 | 1 | 1 | 1 | 0 | 0 | 0 | 1 | 1 | 1 | 1 | watermark = all; PJ re-set after `set_game_loaded(false)` cleared it |
| disconnect landed (menu) | 1 | 1 | 1 | 1 | 1 | 1 | 0 | 0 | 0 | 1 | 1 | 1 | 1 | PW = 0; the link survives, no `end_session` |
| menu `ConsumePendingAutoRejoin` | 0 | 1 | 1 | 1 | 1 | 1 | 0 | 0 | 0 | 1 | 1 | 1 | 1 | re-arms B and L, then `StartGame` → P4 of shape 1 |
| DETACH only | | | | | | | | | | | | | | WORLD_CREATE arrives only after the host's `xrr_on_alife_load` flush; the peer sits in P4/P6 up to 180 s |

**Shape 4: the host's save load.** On the peer this is shape 3 with `XRR_LOAD_SAVE_LOAD_DETACH`. A peer with no sidecar entry gets `SESSION_RESET`. A peer still on the faction screen gets nothing (`xrr_level_on_host_save_load`).

**Redirect** (a `CLIENT_READY` from the wrong level). The peer is in P7/P8 with B = 1 until the first update, so the redirect `LOAD_LEVEL` is **deferred** (`dispatch_typed`). `replay_deferred_load_level` replays it at the first `game_live` tick, which enters shape 2 (or shape 3 when the levels match).

**Why `B ≡ W ∧ ¬GL` (almost).**
- Every arm of B is paired with W = 1 and GL = 0 (`handle_load_level` branches; `consume_pending_auto_rejoin` runs with W still 1 from P3r).
- B's only ordinary clear is `set_game_loaded(true)`, which is exactly GL := 1.
- W's clears (`reset_for_level`, `reset`) also clear or precede B's.

The exceptions are both transients:
- `boot_abort_superseded` gives B = 0, W = 1, GL = 0 until the requeued `LOAD_LEVEL` re-arms B at the next menu pump.
- `handle_session_reset` mid-boot gives W = 0 (via `reset_for_level`) with B = 1 until `end_session`.

### 2.3 Mermaid (peer)

```mermaid
stateDiagram-v2
    [*] --> MenuIdle
    MenuIdle --> Connecting: connect or join_host
    Connecting --> FactionScreen: SHOW_START
    Connecting --> BootAccepted: LOAD_LEVEL pre-game for a known nick
    FactionScreen --> BootAccepted: LOAD_LEVEL after character select
    BootAccepted --> AwaitCut: StartGame then await-cut event
    RejoinQueued --> AwaitCut: menu ConsumePendingAutoRejoin then StartGame
    ChangeLevelIssued --> AwaitCut: vanilla change_level and autosave reload
    AwaitCut --> BootHold: rows ok or no rows expected
    AwaitCut --> MenuIdle: boot_abort, latch L left set
    AwaitCut --> BootAccepted: boot_abort_superseded requeues LOAD_LEVEL
    BootHold --> WorldStep: WORLD_CREATE then SNAPSHOT_END held
    BootHold --> MenuIdle: boot_abort, latch L left set
    WorldStep --> HoldLive: actor first update, set_game_loaded true
    HoldLive --> HoldPreComplete: JOIN_PRE_COMPLETE sets C
    HoldPreComplete --> HoldBulk: JOIN_BULK_COMPLETE sets J
    HoldBulk --> Live: mirrors drained, hold released
    HoldLive --> HoldLive: PEER_LIVE sent in any hold sub-phase
    Live --> RejoinQueued: LOAD_LEVEL same level or DETACH
    Live --> ChangeLevelIssued: LOAD_LEVEL cross level, ChangeLevel issued
    Live --> LiveDegraded: LOAD_LEVEL cross level, ChangeLevel refused, U1
    HoldLive --> ChangeLevelIssued: replayed deferred LOAD_LEVEL for a redirect
    Live --> MenuIdle: end_session, SESSION_RESET or link lost
    LiveDegraded --> MenuIdle: disconnect
```

### 2.4 Reachable combinations

Core vector (R B L A G W J C GL S), 1024 combinations.

A then G is an order, not two free bits (see the A row in §1.1), so A=1 ∧ G=0 never occurs. The list below is generated from the §2.2 tables and de-duplicated across shapes.

**Intended (15 distinct vectors):**

| # | Vector (R B L A G W J C GL S) | Phase(s) |
|---|---|---|
| 1 | `0000000000` | P0–P2; after `end_session` |
| 2 | `0111110001` | shape 1 P3–P6 waiting for both; shape 3 after `ConsumePendingAutoRejoin` |
| 3 | `0110110001` | WORLD_CREATE in, SNAPSHOT_END not yet (L set) |
| 4 | `0110010001` | both in: P6 end, P7 (L set). Also the vector of an aborted boot at the menu waiting for `end_session` |
| 5 | `0010010011` | P8 before `check_coop_boot_landing` |
| 6 | `0000010011` | P8 (any shape) |
| 7 | `0000010111` | P8a |
| 8 | `0000011111` | P8b |
| 9 | `0000001110` | P9 Live |
| 10 | `0101110001` | shape 2 P3c → P6 waiting for both |
| 11 | `0100110001` | shape 2, WORLD_CREATE in |
| 12 | `0100010001` | shape 2, both in / P7 |
| 13 | `1111110001` | shape 3 P3r, old world and menu |
| 14 | `1110110001` | shape 3, WORLD_CREATE dispatched by the join pump before `ConsumePendingAutoRejoin` |
| 15 | `1110010001` | shape 3, both in before `StartGame` |

**Transients (about 6 vectors, one tick or one handler):**
- `0111110000`, `0101110000`, `1111110000`: W armed, S not yet reconciled (one tick of `shroud_reconcile` lag).
- `0010010001`: `boot_abort_superseded` (B = 0, W = 1) until the requeued `LOAD_LEVEL` re-arms it.
- `011x000001`-like: `SESSION_RESET` pumped mid-boot clears W (`reset_for_level`) with B = L = S = 1 until `end_session`.
- `0000000001`: S = 1 for one tick after W was cleared outside `xrr_should_hold_load` (e.g. `SESSION_RESET` in the hold).

**Unintended.** U1, U2 and U4 are three distinct 10-bit vectors, with U4's menu form `0000000010` identical to U1's. U5 concerns LS, outside the ten bits. U3 is host-side (§4.1).

| Id | Vector / state | How (file · function) | Consequence |
|---|---|---|---|
| **U1** | `0000000010`, K = 1: live world, W = J = C = 0 | `handle_load_level`: `reset_level_state` → `reset_for_level` clears W/J/C, `clear_level_sync_state` clears the per-level module caches, `m_pending_restore.clear()`, and `begin_level_teardown` drops the mirror pending queues, all before branching. Then the refused-ChangeLevel branch restores only D, PJ, A, G and the m_data sweep | `is_join_complete()` stays false for the rest of that world (rename and map marks off). If the `LOAD_LEVEL` was a host transition, `on_host_level_change` has already called `clear_ready` (ready + live) on the peer. The peer never re-sends `CLIENT_READY` (no new net spawn), so `xrr_level_any_peer_in_flight` (has_character ∧ ¬live) refuses every host transition, save load and peer request until it disconnects. `tests/refused_change_level.lua` sends a direct `SendLoadLevel`, which does not clear ready, so it does not exercise this †. **Trigger:** `xrr_change_level` (`xrr_net_client.script`) returns true unconditionally after `ChangeLevel`. `lua_change_level` sees false only when the global is missing or the pcall fails (a throw inside `ChangeLevel`). That is rare, but it is exactly the case the rollback exists for |
| **U2** | `0010000000` at the menu after `end_session` | any `boot_abort` from `xrr_await_world_cut` / `xrr_boot_hold` (bundle timeout, no cut, SESSION_RESET, link lost). `CLevel::net_start6` failure → `main_menu on` with no game-live tick. `XrrWorldEntry::reset` keeps L unless R | The next game whose first live tick is on `fake_start` (the `reset()` comment says a solo new game is) runs `check_coop_boot_landing` with no link → `OnCoopBootLost` → `disconnect_with_error`, so the solo game is kicked once †. For a would-be host this happens before `maybe_host_auto_start` (which skips fake_start) |
| **U4** | GL = 1 at the menu (`0000000010`), and through the next boot (`0111110011`, which breaks B ≡ W ∧ ¬GL) | Acknowledged by the comments in `dispatch_typed` ("a late first update can leave m_game_loaded raised at the menu") and `update`. Lua `xrr_core.script` resets only the Lua `_G.GameLoaded` per VM, not C++ GL. `set_game_loaded(true)` also clears B | Hazards: (a) a `LOAD_LEVEL` dispatched at the menu would take the **ChangeLevel** branch (`was_in_game` reads GL, and `g_pGameLevel` is null); (b) during the next boot `GL ∧ g_pGameLevel` is true, so actor-state messages dispatch before `db.actor` exists. Shape 3 survives only because `consume_pending_auto_rejoin` re-arms B. Not reachable-proven: it depends on an engine/Lua timing race I could not settle from code |
| **U5** | LS = 1 with GL = 0 (load windows), and LS = 1 after `end_session` | `set_game_loaded(false)` and `reset_session_flags` do not clear `m_live_sent` | Harmless today: `send_peer_goodwill` adds GL, and `xrr_handle_level_music` runs only under `game_live` dispatch. A latent trap for any new reader of `peer_live_sent()` |

**Early-return audit:**
- **`handle_load_level`.** Its only early return is `!mgr || is_host`. The three branches are exhaustive. Everything before them (teardown, drop held, worldrows/idspace reset, A/G arm, K = 0, stash/squad anchor invalidation, `xrr_release_level_shadows`) runs on **every** branch, including the refused one. That is U1.
- **Pre-game branch → `try_start_game` (candidate).** B, L, W and E (plus A/G from above) are armed *before* `try_start_game`. That function returns silently when `xrr_menu` is not a table, when `INSTANCE` is nil, or when `StartGame` is not a function, and a `StartGame` error is swallowed by `xrr_lua_pcall`. No rollback follows, unlike the refused-ChangeLevel branch. The peer would then sit at the menu with W = 1, so `shroud_reconcile` (run via `xrr_menu_tick`) keeps master volume at 0 and input disabled. The 180 s expiry is polled only inside the loading events (`boot_abort_reason` from `xrr_await_world_cut` / `xrr_boot_hold`), so it never fires there. Only a session end clears it. I do not know whether `INSTANCE` can be nil while a menu is pumping the join flow †.
- **`handle_client_ready`.** Its returns:
  - `!mgr`;
  - duplicate `is_ready`;
  - redirect: ready/live cleared and the redirect counted. The world subscription and the report discard are kept, which is intended;
  - `sync_join_all == false`: dead, since it repeats the first check.
  
  The non-redirect fall-through "handling as-is" (≥ 3 redirects or no character) marks a peer **ready on a level the host is not on**. That opens the barrier for it once `PEER_LIVE` lands. It is logged, apparently accepted.
- **Await-bundle expiry.** `boot_abort_reason` sets the pending error and `request_session_reset`. `boot_abort` clears A/G only. B, W, D and E wait for `end_session`; L survives it (U2).
- **Session end mid-boot.** `SESSION_RESET` is pumped in the boot hold (`handle_session_reset`: `reset_level_state` + `request_session_reset`), then abort, then U2. In the await-cut step it is left queued and aborts with "SESSION_RESET queued", then U2.
- **Disconnect mid-boot.** `boot_abort_reason` reads "host connection lost", then U2. After the hold has passed, `end_session` runs at the first `update` in the new world. `check_coop_boot_landing` then sees a real level and does nothing; the Lua `OnSessionLost` does the kick.

---

## 3. "The peer is in the world" predicates

Counts: `grep -rEo --include=*.cpp --include=*.h '<pattern>' src/xrGame | wc -l` (sites include the declaration and definition). Lua: `grep -rnoE --include=*.script`.

| Predicate | Precise definition | Sites |
|---|---|---|
| `g_pGameLevel` | a `CLevel` object exists. True **inside a boot** too | 452 / 118 files |
| `is_session_active()` | `m_is_host ∨ link handle`. True while still connecting | 169 / 55 |
| `has_active_peers()` | `link ∨ peers non-empty` | 49 / 29 |
| `xrr_peer_world()` | peer session was active at `xrr_on_alife_load`, until `on_level_objects_removed` | 35 / 18 |
| `is_connected_to_host()` / `is_peer_connected()` | link handle | 27 / 10 |
| `game_live` (in `update`) | `GL ∧ g_pGameLevel` | 2 computations, gating ~30 steps |
| `is_ready(netid)` (host) | `CLIENT_READY` handled this level | 15 real |
| `is_game_loaded()` / `m_game_loaded` | first update ran (or host save load); set by Lua | 10 + 17 |
| `has_character` (PeerDb) | a character exists for the nickname | 17 / 7 |
| `boot_in_flight()` | §1.1 | 11 / 5 |
| `pending_world_sync()` | load-screen hold armed | 9 / 6 |
| `is_join_complete()` | `¬session ∨ host ∨ C` | 3 real callers |
| `is_live(netid)` (host) | `PEER_LIVE` seen since the last `clear_ready` | 1 real (barrier) |
| `world_sync_ready()` | `J ∧ mirror spawn queue empty` | 1 real |
| `join_bulk_received()` | J | 1 real |
| `peer_live_sent()` / `m_live_sent` | `PEER_LIVE` sent this entry; stale through loads | 2 readers |
| Lua `JoinSettling()` | `W ∨ pending_restore.has_pending()` | 2 script sites + test harness |
| Lua `_G.GameLoaded` | Lua mirror of first update, per VM | ≤ 12 (the regex also matched `SetGameLoaded` hits) |
| Lua `XrrSessionActive` / `XrrIsConnected` | mirrors of `is_session_active` / link | (136 lines with any of these across scripts) |

**Different predicates for the same intent:**

1. **"The joining peer may now talk to the host as a full player."**
   - Rename: peer `xrr_settings.cpp` uses `is_join_complete()`; host `xrr_rename_sync.cpp` (NAME_REQUEST) uses `is_ready(netid)`.
   - Map marks: `xrr_map_mark_forward` uses `is_join_complete`.
   - Goodwill: `send_peer_goodwill` uses `GL ∧ g_pGameLevel ∧ m_live_sent`.
   - Music: `xrr_handle_level_music` uses `peer_live_sent() ∧ g_pGameLevel`.
   - Scripted kill: Lua `xr_effects.kill_actor` in `xrr_patch_client.script` uses `JoinSettling()`.
   - These are four different instants: C, LS, ¬W ∧ restore-done, and the host's ready.
2. **"The actor exists, actor-scoped state may apply."**
   - `dispatch_typed` hold: `is_game_loaded() ∧ g_pGameLevel`.
   - `send_final_peer_reports`: `g_pGameLevel ∧ bReady ∧ Actor()`.
   - `maybe_host_auto_start`: `g_pGameLevel ∧ bReady ∧ Actor() ∧ ¬fake_start`.
   - Lua `on_game_load`: `db.actor`.
3. **"Not behind the load screen."**
   - `tick_peer_world_entry`, `run_player_streams`: `game_live ∧ ¬W`.
   - `update_connection_health`: `GL ∧ g_pGameLevel` only. It runs during the hold.
   - `send_peer_live_if_settled`: no W test at all, on purpose (`session_lifecycle.md`).
4. **"Who is connected"**: `peers()` on the host vs `is_peer_connected()` on a peer, joined in `has_active_peers`. `run_player_streams` spells it out inline: `m_is_host ? !peers().empty() : is_peer_connected()`.

**Sites combining three or more:**
- `send_peer_goodwill`: `¬m_is_host ∧ is_session_active ∧ GL ∧ g_pGameLevel ∧ m_live_sent` (5).
- `tick_peer_world_entry` join-dead: `join_died ∧ ¬host ∧ game_live(GL ∧ g_pGameLevel) ∧ ¬W ∧ last_alive` (6).
- `run_player_streams`: `GL ∧ g_pGameLevel ∧ ¬W ∧ (host ? peers : link)` (4).
- `xrr_client_alife_create_blocked`: `s_client_create_gate ∧ session ∧ ¬host ∧ ¬peer_chain_window` (4).
- `handle_load_level` branch choice: `GL`, `g_pGameLevel`, level name, `load_kind`, `auto_rejoin_pending` (5).
- `xrr_intercept_level_change`: `¬host ∧ session ∧ ¬D ∧ W` (4).
- `xrr_map_mark_forward`: `¬host ∧ session ∧ is_join_complete` (3, and `is_join_complete` repeats both).

---

## 4. Host side

### 4.1 Per-peer state as the host sees it

| Phase | m_peers | has_character | world-sub | ready | live | discard | Entered by |
|---|---|---|---|---|---|---|---|
| H0 transport accepted | – | – | – | – | – | – | `XrrLink::drain_accepts` |
| H1 HELLO accepted | ✓ | sidecar value | – | – | – | – | `xrr_on_hello_received` → `add_peer`, `peer_db().ensure`, MCM snapshot, Lua `OnPlayerConnected` |
| H1a new, SHOW_START out | ✓ | 0 | – | – | – | – | `xrr_net_server.script` `OnPlayerConnected` (only if the host is in a non-fake_start level with `db.actor`, otherwise **nothing is sent and nothing retries** †) |
| H2 world sent | ✓ | 1 | 1 if cut | – | – | – | `PEER_CHARACTER_SELECT` → `handle_peer_character_select` → `xrr_level_send_load_level(with_cut)`; known nick: Lua `SendLoadLevel` |
| H2d CLIENT_READY deferred | ✓ | 1 | x | – | x | – | `dispatch_typed` (settle or m_data prime) |
| H2r redirected | ✓ | 1 | x | 0 | 0 | x | `handle_client_ready` level mismatch, < 3 |
| H3 ready | ✓ | 1 | x | 1 | x | 0 | `sync_join_all` (Phase A, `JOIN_PRE_COMPLETE`, Phase B), avatar, `JOIN_BULK_COMPLETE` |
| H4 live | ✓ | 1 | x | 1 | 1 | 0 | `PEER_LIVE` → `mark_live` |
| H5 departing | ✓ (departing) | | | | | | `drain_pending_disconnects` (then `remove_peer` in the same call) |

**Transitions out of H3/H4:**
- A host transition clears ready and live (world subscription kept) → back to H2 for peers with a character. Peers with no character are skipped.
- A host save load clears ready, live and world, and begins the discard → H2 (DETACH). `WORLD_CREATE` follows at `xrr_on_alife_load`.

**Reachable oddities:**
- **U3: live ∧ ¬ready.** `PEER_LIVE` is never deferred, `CLIENT_READY` can be. The ready/live check is not in `mark_live`.
- **ready on the wrong level**: the `handle_client_ready` fall-through.
- A transition taken in U3 drops the deferred `CLIENT_READY` (`reset_for_level`) †. It heals because the peer gets a `LOAD_LEVEL`.

```mermaid
stateDiagram-v2
    [*] --> Accepted: drain_accepts
    Accepted --> Registered: HELLO accepted (add_peer)
    Accepted --> [*]: HELLO rejected
    Registered --> FactionScreen: SHOW_START (new nick, host in level)
    Registered --> WorldSent: LOAD_LEVEL + cut + WORLD_CREATE (known nick)
    FactionScreen --> WorldSent: PEER_CHARACTER_SELECT
    WorldSent --> ReadyDeferred: CLIENT_READY during settle / mdata prime
    ReadyDeferred --> Ready: replay_deferred_client_ready
    WorldSent --> WorldSent: CLIENT_READY on wrong level, redirect up to 3 times
    WorldSent --> Ready: CLIENT_READY (sync_join_all)
    ReadyDeferred --> LiveNotReady: PEER_LIVE first, U3
    LiveNotReady --> Live: deferred CLIENT_READY replayed
    Ready --> Live: PEER_LIVE
    Live --> WorldSent: host transition or save load DETACH
    Ready --> WorldSent: host transition or save load
    Live --> [*]: disconnect (remove_peer)
    Ready --> [*]: disconnect
    WorldSent --> [*]: disconnect
```

### 4.2 The host's own level-transition state

| Phase | m_in_flight | m_post_transition | m_resume_at | m_notice_sent | m_peerdb_keep_live | m_game_loaded | Entered by |
|---|---|---|---|---|---|---|---|
| T0 live | 0 | 0 | 0 or past | 0 | 0 | 1 | — |
| T0n notice out | 0 | 0 | – | 1 | 0 | 1 | `xrr_join_notify_transition_pending` (Lua accept / peer request) |
| T0r refused | 0 | 0 | – | 0 (cancel sent) | 0 | 1 | `xrr_level_change_refused` → `abort()` |
| T1 transitioning | 1 | 1 | 0 | 0 | 1 | **0 (raw write)** | `on_host_level_change` → `begin()` (with peers only) |
| T1' peerless | 0 | 0 | – | 0 | 0 | **1** (no write) | `on_host_level_change` no peers → `abort()` |
| T2 settling | 0 | 0 | now+750 | 0 | consumed at alife load | 1 | `set_game_loaded(true)` → `on_level_live`; `PEER_LEVEL_REQUEST` purged |
| S1 save loading | – | – | 0 (`clear_settle_deadline`) | – | consumed | 1 (`set_game_loaded(true)` directly) | `xrr_level_on_host_save_load`; menu block armed; notify queue filled, flushed at `xrr_on_alife_load` |

`m_in_flight` and `m_post_transition` are equal in every reachable state.

```mermaid
stateDiagram-v2
    [*] --> Live
    Live --> NoticeSent: TRANSITION_PENDING sent on accept or peer request
    NoticeSent --> Live: barrier refusal, cancel then abort
    Live --> Live: barrier refusal, abort
    NoticeSent --> Transitioning: on_host_level_change with peers, begin
    Live --> Transitioning: on_host_level_change with peers, begin and notice
    Live --> PeerlessChange: on_host_level_change with no peers, game_loaded stays 1
    PeerlessChange --> Live: new level first update
    Transitioning --> Settling: set_game_loaded true, on_level_live
    Settling --> Live: 750 ms elapse
    Live --> SaveLoading: xrr_level_on_host_save_load
    Settling --> SaveLoading: save load inside the window, deadline cleared
    SaveLoading --> Live: alife load flushes WORLD_CREATEs, first update
```

---

## 5. Independent facts vs phases of one progression

**Phases of one progression** (absorbable into an enum):
- **Peer:** R, B, W, D (sub-phase "accepted, engine not yet consumed"), E (a property of the shape), C and J (ordered arrivals, C before J on the wire, both after GL), the bulk of GL on a peer, and `m_await_bundle_since` (part of the boot phase, as a deadline).
- **Host:** `m_in_flight` ≡ `m_post_transition`, `m_resume_at` (settling + deadline), `m_peerdb_keep_live` (≡ "the alife load after `begin`"), `s_host_menu_block`.
- **Host per peer:** connected → registered → world-sent → ready → live is one progression per peer.

**Genuinely independent** (an enum could not absorb them):

| Flag | Why |
|---|---|
| L `m_coop_boot_latch` | survives `reset()` by design; its whole job is to outlive the session |
| PW `s_peer_world` | tied to `CObject` lifetime; must outlive `end_session` and teardown phase 1 |
| `m_await_bundle_since` | the real-time deadline over A and G. A and G themselves are ordered sub-phases (A before G), so they *are* absorbable: `Booting.AwaitCreate` → `Booting.AwaitSnapshot` |
| LS `m_live_sent` | gated on the gear restore, unordered against C/J; also read after the phase moved on |
| S `m_shroud_on` | applied actuator state (volume, input, god RT); needed for idempotent release |
| K, `join_died`, `join_relocated`, faction/health/clock/modes/eco | per-entry data |
| deferred `LOAD_LEVEL`, held actor state, deferred `CLIENT_READY`, save-load notify, redirect counts | data queues (their *gates* become phase comparisons) |
| `m_host_auto_attempted`, `m_awaiting_host`, `m_peer_chain_window`, `m_pending_session_reset`, `s_client_create_gate` | per-spawn, connect-wait, dynamic-extent, command and VM-scoped latches |
| report discard, world subscription | per-peer facts whose lifetimes deliberately cross the ready resets |
| `has_character` | world-scoped PeerDb identity, not session progression |
| GL on the host | written by three paths (Lua, raw write, save load) with different meanings |

---

## 6. Strict verdict

**Would one explicit phase enum per role faithfully replace the progression flags, with every reader expressible as a phase comparison?**

**Yes, for the progression flags.** A peer enum would look like:

`Idle, Connecting, FactionScreen, BootAccepted{shape}, RejoinQueued, ChangeLevelIssued, Booting, WorldBuilt, Hold, HoldPreComplete, HoldBulk, Live, LiveDegraded?`

with `shape ∈ {fresh, changelevel, rejoin}` as payload carrying K and E. Every current reader maps to it:

| Reader | Today | As a phase test |
|---|---|---|
| `dispatch_typed` actor-state hold | `¬(GL ∧ g_pGameLevel)` | `phase < Hold` |
| `dispatch_typed` defer, `handle_world_create` | B | `BootAccepted ≤ phase ≤ WorldBuilt` |
| `handle_load_level` branch | GL, R | `phase ∈ {Hold..Live}` / `== RejoinQueued` |
| shroud, `xrr_intercept_level_change`, `xrr_should_hold_load` | W | `BootAccepted ≤ phase ≤ HoldBulk` |
| `tick_peer_world_entry`, `run_player_streams` | `game_live ∧ ¬W` | `phase == Live` |
| `is_join_complete` | C | `phase ≥ HoldPreComplete` |
| `world_sync_ready` | J ∧ mirrors | `phase == HoldBulk ∧ mirrors drained` |
| `xrr_intercept_level_change` / `xrr_relocate_join_actor` | D | `BootAccepted ∧ ¬engine-consumed` (needs one sub-phase) |

On the host, `in_flight` / `settling` / `keep_live` become `Transitioning` / `Settling`. Per peer, `is_ready` / `is_live` / `is_world_reachable` become `phase ≥ Ready` / `== Live` / `≥ WorldSent ∧ subscribed`. The subscription stays a bit, because it crosses the ready reset.

**What does not fit, and must stay beside the enum:**
- L and PW (lifetimes the enum does not have);
- the await deadline (`m_await_bundle_since`). A/G fit as the ordered sub-phases `AwaitCreate` → `AwaitSnapshot`;
- LS (an orthogonal bit across `Hold..Live`);
- S (actuator state);
- every data stash and queue;
- `has_character`, the world subscription and the report discard (per-peer facts that cross resets);
- GL itself, unless the enum also owns the host's three writers. A peer enum cannot absorb a flag the host writes raw in `on_host_level_change`.

`game_live`'s `g_pGameLevel` half is engine state and stays a separate test.

**Does it prove to help?** Narrowly, yes:
- **U1** exists because `reset_for_level` clears W/J/C (and `reset_level_state` clears the level caches) before `handle_load_level` knows its branch, and the refused branch restores only some of it. With an explicit phase, the refused path would have to write a target phase. `Live` with C and J reset is then visibly wrong, or the transition is visibly not taken.
- U1's trigger is rare (a throw inside `ChangeLevel`), so this evidence is about review hazard more than observed failures.
- **U4** (GL stale at the menu) is a symptom of keying "in a world" on a Lua-written bool plus `g_pGameLevel`. A phase driven by `on_level_objects_removed` / the menu would not read "live" at the menu.
- The near-identity `B ≡ W ∧ ¬GL` shows the bools encode one progression three times.

**What an enum would not fix:**
- **U2** (stale L): L is outside any session phase. It needs its own fix, e.g. dropping L in `boot_abort` / `xrr_world_entry().reset()` unless the session survives.
- **U3** (live ∧ ¬ready): a host per-peer enum would make it unrepresentable only if `mark_live` were made a transition from `Ready`. That is a behaviour decision, not a refactor.

---

## What I did not check

- Nothing was run. Every U-case is reasoned from code †, including whether a solo new game's first game-live tick really lands on `fake_start` (I relied on the comment in `XrrWorldEntry::reset`).
- The exact engine/Lua timing behind the "late actor_on_first_update" that U4 rests on.
- `XrrClient::is_connected` internals; I took "true once a handle exists" from `tools/xrr_test/COMMANDS.md`.
- Whether anything re-sends `SHOW_START`/`LOAD_LEVEL` to a peer whose HELLO was accepted while the host had no `db.actor` (H1 with nothing sent), and whether a host session can exist at the menu.
- The individual readers of `xrr_peer_world()` (35 sites), `is_session_active()` (169) and `g_pGameLevel` (452), beyond counts.
- `XrrPendingRestore` internals beyond `has_pending`/`tick`, `xrr::idspace` latches, and `XrrPlayerSyncState::last_alive`.
- The Lua menu flow (`xrr_menu.script` `StartGame`, faction dialog) beyond the two consumers, including whether `xrr_menu.INSTANCE` can be nil when `try_start_game` runs.
- Whether `ChangeLevel` can throw in practice (U1's only trigger).
- `m_in_flight` ≡ `m_post_transition` is shown for the paths I read. I did not prove that no `abort()` runs between `begin` and `on_level_live`.

## Where docs disagree with code

1. **`player/xrr_player_manager.h`** comment on `mark_live`: "Live = past the load screen with the gear restore settled." In the code, `send_peer_live_if_settled` sends `PEER_LIVE` under the hold. `docs/guides/session_lifecycle.md` (§ "Who starts a transition") correctly says it does not wait for the hold.
2. **`docs/known-debt.md`** "fourteen independent bool members": the count is right, "independent" is not. B ≈ W ∧ ¬GL; C implies GL; J implies C. The entry also omits the sentinel-encoded stashes (`m_pending_world_modes = -1`, `m_pending_clock_ms = 0`, `m_await_bundle_since`), the cross-object partners (D, GL, LS, E, PW) and `XrrHostTransition`'s duplicated `m_in_flight` / `m_post_transition`.
3. **`docs/guides/code_architecture.md`** "Lifecycle untidiness", the predicate list: incomplete. It misses `peer_live_sent` / `m_live_sent`, `xrr_peer_world`, `game_live`, Lua `JoinSettling` and `_G.GameLoaded`.
4. **`code_architecture.md`**: "a new `game_live` step must also test `pending_world_sync()`". This is overstated. `dispatch_pending`, `drain_mirror_queues`, the restore tick and `send_peer_live_if_settled` must run behind the load screen, since the release depends on them.
5. **`code_architecture.md`** "Its own state": omits `m_pending_session_reset` and `m_had_peers`.
6. **`docs/guides/session_lifecycle.md`** "A refused ChangeLevel rolls back": lists what is cleared, and is accurate as far as it goes. It omits what is **not** restored: `reset_for_level` has already cleared `join_complete` / `join_bulk_received`, the level caches and the pending restore. On a host transition the peer is also left un-ready and un-live with no `CLIENT_READY` coming (U1). Its "a refused ChangeLevel never arms [the hold]" is correct.
7. **`session_lifecycle.md`** on `check_coop_boot_landing` / `XrrWorldEntry::reset`: covers only the queued-rejoin case of the latch. An aborted boot also leaves it set (U2).
8. **`XrrWorldEntry` header**: "pending_world_sync is reset per LOAD_LEVEL" is true, but it is also reset by `SESSION_RESET` (`handle_session_reset` → `reset_level_state`), which the header does not say. The `reset()` comment lists `m_shroud_on` as "kept"; it is, but `reset_session_flags` calls `shroud_release` immediately before, so it is always false afterwards.
9. **`XrrHostTransition` header**: "Peers set the latch too and never consume it." This matches the code, but a peer's `reset_for_level` clears it, so on a peer the latch lives until the next `LOAD_LEVEL`, not forever.
10. **`code_architecture.md` § "update()"**: "`game_live` … is computed once, never recomputed." `XrrNetManager::update` recomputes it after `replay_deferred_load_level`, and its own comment says why: "A replayed LOAD_LEVEL leaves this world". The header's "game_live is passed, never recomputed" holds only for the steps after that block.
11. **`code_architecture.md` § "Outside the manager"**: "Every lifecycle latch here is host-only or peer-only." Counter-examples in the code:
    - `XrrWorldEntry::m_host_auto_attempted` is a host-intent latch inside the peer object, re-armed on any actor spawn.
    - `XrrHostTransition::m_notice_sent` is set on peers (`xrr_join_notify_transition_pending` from the `TRANSITION_PENDING` handler).
    - `XrrHostTransition::on_level_live` / `reset_for_level` run on peers too.
    - `m_game_loaded` has both host-only and peer-only writers.
12. **`docs/guides/session_lifecycle.md` § "A refused ChangeLevel rolls back"** implies a real refusal path. `xrr_change_level` (`xrr_net_client.script`) always returns true once `ChangeLevel` returns, so only a throw or a missing global reaches the rollback.
