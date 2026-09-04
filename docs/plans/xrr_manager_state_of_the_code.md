# `XrrNetManager` — state of the code

**Status:** Analysis, grounded against `step2-netmanager` @ `61c786492` (2026-09-02).
**Partly superseded** — see *Landed since* below before planning off any figure
or flaw here. Two flaws are closed and the headline measurements have moved
twice. Everything not listed there still stands as written.
**Scope:** the class as it stands after the Step 2 decoupling programme (commits
`0303fccd0` → `61c786492`). No code was changed for this document.
**Companion:** `xrr_manager_separation_plan.md` — the steps this analysis leads to.
**Method:** every out-of-line definition, every member and every comment on the
class read in full; three targeted audits (latch inventory + implicit state
machines; facade leaks + reset seams + dual owners; false comments + long
methods) whose findings were re-verified line by line before being used here.
Line refs are to the tree above and will drift.

---

## 0. The framing, corrected

The brief describes "four things welded together": transport + session, a
join/level-transition state machine written as boolean latches, a transmit facade
for ~119 game domains, and the `XrrNet()` Lua facade. The counts hold (§1). The
weighting does not, and the weighting is what decides the plan:

- **The transmit facade is the largest thing by volume and the least dangerous.**
  123 sender-shaped public methods, ~2,200 lines in `xrr_net_manager_send.cpp`,
  and not one of the live defects below lives in them. They are stateless, so
  moving them closes no defect — which is why every prior pass ranked them last
  and `xrr_step2_netmanager_decoupling.md` §4.4 rejected relocating them. That
  rejection rested on a no-build review gate and on looking for a *state-owning*
  destination module. Neither is the right test: every one of these senders has
  exactly one reader, and that reader already sits in a per-domain TU (§2, C).
  They do not block the lifecycle work and are not on its critical path, but
  they do have a home, and the plan files them there as an independent programme
  (`xrr_manager_separation_plan.md` §2b).
- **The Lua facade is 45 `.def` lines** (`net/xrr_net_script.cpp:1045-1091`), 15
  of them raw member-pointer binds. It is not a problem; it is a symptom of the
  class being where everything Lua-visible had to hang.
- **The defects cluster in the lifecycle sequencer** — `update()`,
  `end_session()`, `set_game_loaded()`, the level-change TU and the latch pool
  they share — plus one cached pointer. That is where the class's real identity
  is, and it is two things the prior passes never named as domains: **the peer's
  world-entry** and **the host's transition-in-flight**. Each is a role-scoped
  state machine, and each is today a flat bag of `bool`s reset from seven
  different places.
- **The transport boundary is real and is held by prose.** The GNS poll thread
  and the main thread share the object; a comment lists what the callback may not
  touch. That is the one cluster with a physical reason to be its own type.

So: the real problem is not that four domains share a class. It is that the
class's own domain — session and world-entry lifecycle — has no explicit state,
and the one physically separable part has no type boundary. The plan follows
from that.

---

## 1. The claims, measured

| Claim | Measured @ `61c786492` | Note |
| --- | --- | --- |
| class body ~1126 lines | **990** (`net/xrr_net_manager.h:33-1022`), 452 non-comment | the comment cap (`61c786492`) took ~140 lines out; the header file is 1035 |
| ~350 declarations | **~348**: 280 member-function lines + 68 distinct `m_` members | crude regex count; the shape holds |
| ~186 definitions in 8 TUs | **185 in 8 TUs**: `xrr_net_manager_send.cpp` 106, `xrr_net_manager.cpp` 45, `xrr_net_level_change.cpp` 11, `player/xrr_peer_proxy.cpp` 6, `net/xrr_net_send_level.cpp` 4, `sync/xrr_alife_send.cpp` 9, `sync/xrr_grenade_send.cpp` 2, `net/xrr_net_script.cpp` 2 | |
| ~396-line `update()` | **396** (`xrr_net_manager.cpp:722-1117`) | |
| ~198-line `end_session()` | **198** (`:1465-1662`) | |
| ~26 boolean latches | **20 member bools + 1 TU-static bool + 1 `u32` deadline + 4 flag-shaped atomics = 26** lifecycle latches; 27 `bool`/`atomic<bool>` members in total | inventory in §3.2 |
| ~119 unrelated domains | **123** sender-shaped public methods (`rpc_*`, `send_*`, `request_*`, `broadcast_*`, `notify_*`, `relay_*`, `route_*`) | 14 of them are routing primitives, not domain senders |
| Lua facade | 45 binds on `XrrNetType`; 73 `.cpp` files include the header (pulling the Steam SDK) | |

### Landed since

Two programmes have run against this analysis: §2b sender re-filing (R1–R11 plus
`f2c6eb08c`) and §2c C1–C3, followed by a long-method split and a DRY pass. What
that changed, measured at `6b6cdd18b`:

| Figure | Here | Now |
| --- | --- | --- |
| class body | 990 | **639** (header file 665) |
| `m_` members | 68 | **43** |
| `update()` | 396 | **87** — fourteen named private steps |
| `end_session()` | 198 | **38** — five named private steps |
| definitions / TUs | 185 in 8 | **101 in 6** (2,618 body lines) |
| `XrrNetType` binds | 45 | **35** — MCM's nine left for `XrrMcm()` (C3) |

**F1 is FIXED.** `m_L` is gone; `lua_state()` resolves the live VM on every call
and the header says so. **F5 is FIXED.** `end_session` opens with a real
re-entry guard whose comment names the double-fire it prevents.

**F10 is partly closed** by `6b6cdd18b`: the two relays no longer re-implement
`ready_conns`, and `send_rpc_all` forwards to `send_rpc_all_except`. Two of its
items were examined and deliberately refused — merging the `send_to_host_*` pair
(2 lines saved, 66 call sites made worse) and factoring the shared `w.w_*`
prefix of `send_load_level` / `send_show_start` (couples two independent wire
formats). Don't re-open either without new evidence.

**The stats blind spot itself is closed** by P6 (the cleanup plan's §3 P6).
`XrrLink::send_to_host` delegates to `XrrRpcDispatcher` instead of re-building
the packet, so the whole peer→host lane — 59 message types — now records into
`s_rpc_out_stats` and logs failures by name. `send_up_or_fanout` and
`route_any_to_any` take that same lane, so the "two primitives disagree" item is
gone too. What remains uncounted, deliberately or not:
`XrrLink::send_raw` (the relays — a peer's packet, already framed and counted on
the way in) and `xrr_player_sync`'s one-shot `send_full`, which hand-rolls its
frame straight to `SendMessageToConnection`. The second is a genuine hole but a
small one, and measured rather than guessed: the host's per-tick PLAYER_STATE
broadcast goes through `send_rpc_all_unreliable` and always was counted, so only
the handful of full-sync pushes at proxy spawn/restore are missing — 5 against
6511 counted in one session.

**F4's cluster now has a boundary.** §4's "the peer world-entry machine" was
fourteen loose booleans somewhere inside a 396-line `update()`. After the split
it is five adjacent named steps — `maybe_host_auto_start`,
`check_coop_boot_landing`, `replay_deferred_load_level`,
`fire_pending_join_notices`, `tick_peer_world_entry` — touching six of those
fields and almost nothing else. The work is the same; the risk assessment that
deferred it was made against the harder shape.

Not re-measured: the latch inventory (§3.2), the reset-seam table (F6), and
every flaw not named above. Their line refs have drifted.

---

## 2. What the class is today

Three things, not four:

**A. The link** — GNS transport + poll thread + main-thread handoff + session
establishment. `poll_loop` (`xrr_net_manager.cpp:190`), `on_connection_changed`
(`:1718`), `drain_pending_accepts` (`:493`), `drain_pending_disconnects` (`:429`),
`pull_inbound_messages` (`:518`), `drain_lost_connection` (`:582`), `start_host*` /
`join_host*` / `connect` (`:1337-1464`, `:1664`), the poll group, the mutex + two
pending vectors + six atomics + `m_nickname_hello`. ~20 definitions, ~18 members,
all confined to `xrr_net_manager.cpp`. Owns `XrrServer`, `XrrClient`,
`XrrRpcDispatcher`.

**B. The lifecycle sequencer** — `update()`, `tick()`, `end_session()`,
`set_game_loaded()`, `reset_level_state()` / `on_level_objects_removed()`, the
whole of `xrr_net_level_change.cpp`, and the 26 latches + 6 pending queues that
encode where a session, a world entry and a transition currently are. This is the
class's identity. It runs both roles in one body: `update()` reads `m_is_host` 16
times across ~10 gates; `end_session()` interleaves host socket close with peer
disconnect, host lease frees with peer lease drops.

**C. Everything that had to hang somewhere** — 109 stateless domain senders, 14
routing primitives, 14 pass-throughs onto `XrrPlayerDummyRegistry`, 12 accessors
onto owned sub-objects, and the Lua binds. Stateless or already-encapsulated;
untidy, not dangerous. The senders are not homeless: mapping each of the 117
out-of-line sender-shaped definitions to the TU whose dispatch `case` parses its
message gives `xrr_rpc_world.cpp` 17, `sync/xrr_relation_sync.cpp` 18,
`xrr_rpc_pda.cpp` 15, `xrr_rpc_alife.cpp` 10, `xrr_rpc_player_sync.cpp` 8,
`xrr_rpc_join.cpp` 5, `xrr_rpc_npc_trade.cpp` 3, `sync/xrr_rename_sync.cpp` 3,
`xrr_rpc_npc_hit.cpp` 1, one each for achievement / route / encyclopedia, and
the ITEM_INTENT family (15 + give / gift / money) whose readers are op-routed
from `xrr_net_rpc.cpp:758` into `xrr_rpc_player_sync.cpp` and
`xrr_rpc_npc_trade.cpp`. Only the sleep pair and the quicksave / load / saved
trio are read inline in the main switch. The remaining ten routing primitives
and four private-state senders are the manager's own.

`update()` reaches ~62 of the class's members and calls `end_session()`; nothing
in B separates from anything else by state-touch analysis
(`xrr_step2_netmanager_decoupling.md` §4.1). That analysis was right and is the
wrong tool: B does not separate by *members*, it separates by *role*. Every
latch in §3.2 is host-only or peer-only; the two sets never both matter in one
process at one time.

---

## 3. Flaws, ranked

Severity: **LIVE** = a reachable sequence produces wrong behaviour or undefined
behaviour today; **LIVE-narrow** = reachable but needs an unusual sequence;
**UNTIDY** = costs reading, review and change time, no wrong behaviour found.

### F1 — FIXED. The cached Lua state is stale by construction.

*`m_L` no longer exists; `lua_state()` resolves the live VM per call. The
analysis below is kept for the reasoning, not as a live defect.*

`m_L` is written at exactly one site, `xrr_net_manager.cpp:736`:
`if (!m_L && L) m_L = L;` — set once, never refreshed, never cleared (not in
`end_session`, `:1465-1662`). It is first set from the **main menu**:
`MainMenu.cpp:532` → `xrr_menu_tick()` (`mirror/xrr_mirror_registry.cpp:418`) →
`tick()` (`xrr_net_manager.cpp:1156`) → `update(ai().script_engine().lua())`.

The engine then destroys and re-creates that `lua_State` on every new game or
load: `CALifeSimulator` construction runs `restart_all()`
(`alife_simulator.cpp:29-36`) → `ai().script_engine().init()` →
`CScriptStorage::reinit()` (`xrServerEntities/script_storage.cpp:391-399`):
`lua_close(m_virtual_machine)` then `luaL_newstate()`. So after the first world in
a process, `m_L` names a closed VM while the `L` parameter `update()` receives each
frame (`Actor.cpp:1132`) names the live one. Both are used inside one `update()`
call — `drain_pending_disconnects(L)` at `:739`, `xrr_lua_call_safe(m_L,
"OnSessionLost")` at `:800`.

Readers of the stale pointer: HELLO handling on the host
(`:536 xrr_on_hello_received(m_L, …)` — every peer join), `OnSessionLost` (`:800`),
`OnSessionEnd` (`:1513`), the pstor and m_data final flushes (`:1477`, `:1481`),
`resync_difficulty` and the two Lua-collector senders
(`xrr_net_manager_send.cpp:87-90`, `:850-876`, `:884-923`), and five external
`lua_state()` callers (`sync/xrr_container_sync.cpp:1866`, `xrr_npc_lock.cpp:380`,
`xrr_pda_sterrain.cpp:79`, `xrr_rename_sync.cpp:226`, `xrr_trade_sync.cpp:326`).

Why it has not crashed: `luaL_newstate` allocates the same-sized main block through
the CRT (no `USE_GSC_MEM_ALLOC` in the build) immediately after `lua_close` freed
the previous one, so the new state very probably lands at the same address. That
is allocator behaviour, not a guarantee; a heap layout change or a `-keep_lua`-less
debug allocator makes every `m_L` use a use-after-free. The header contradicts
itself about this: `:413` says "uses m_L cached from **last** update() call",
`:790` says "cached from **first** update() call". The code matches `:790`.

Fix cost: one line (`m_L = L` when `L` is non-null), or drop the cache and resolve
at use. See plan step 2.

### F2 — LIVE. A host transition aborted after injection leaves peer travel disabled for the session.

`handle_peer_level_request` (`xrr_net_level_change.cpp:779-838`) passes the
readiness barrier (`:799`), injects `M_CHANGE_LEVEL` (`:824-831`) and sets
`m_level_change_in_flight = true` (`:836`). The only clear outside `end_session`
is `xrr_net_manager.cpp:339`, and it is nested inside
`if (m_host_post_transition)` (`:327`), which only `on_host_level_change` sets
(`xrr_net_level_change.cpp:419`).

The engine processes the packet next frame: `alife_update_manager.cpp:186` calls
`xrr_intercept_level_change`, whose host path re-runs the barrier at
`xrr_net_level_change.cpp:105` and **returns true — aborting the transition
without calling `on_host_level_change`** — if a peer became `has_character` but
not ready in the window (`PEER_CHARACTER_SELECT`, `xrr_rpc_join.cpp:680`), or if
`on_host_level_change` early-returns on `peers().empty()` (`:316`) because the
last peer dropped. In both cases `m_host_post_transition` never arms, the clear at
`:339` is unreachable, and every later `PEER_LEVEL_REQUEST` is dropped at `:789`
("level change already in flight") until `end_session`. Second-order:
`m_transition_notice_sent` (set by seam B at `xrr_net_manager_send.cpp:2032`) is
only consumed at `:313`, so the next real transition's fade notice is suppressed.

Narrow window, but the latch encodes "an injected change is pending" and nothing
at the seam where that stops being true resets it. Plan step 4.

### F3 — LIVE-narrow. A save-load notify queue outlives the session and suppresses gear-id reservation on the next rejoin.

`m_pending_save_load_notify` (`xrr_net_manager.h:812`) is filled by
`on_host_save_load` (`xrr_net_level_change.cpp:587`) and drained only by
`flush_pending_save_load_notify` (`:716`), which runs from the alife-load seam
under `is_host()` (`mirror/xrr_mirror_registry.cpp:483-484`). `end_session` never
clears it. If the host session ends between the save-load command and the world
load (quit-to-menu mid-load, or a session loss), the entries survive into the next
host session; netids are Steam64 and stable, so when the same peer rejoins,
`save_load_notify_pending(netid)` (`:709`) is true and
`sync/xrr_possession.cpp:1194` skips reserving that peer's recorded gear ids —
the branch whose own comment says the ids "are about to be discarded". They are
not. The header's `:810-811` "cleared before every early return in
on_host_save_load" is also false: two returns (`:456`, `:460`) precede the clear
(`:468`). Plan step 4.

### F4 — UNTIDY. One join, five members, five lifetimes, no consumption discipline.

The peer's pending world-entry is described by `m_pending_join`,
`m_pending_faction`, `m_host_eco_tier`, `m_pending_restore`, `m_join_died`
(`xrr_net_manager.h:814-818`), set together in one handler
(`xrr_rpc_join.cpp:288-289`, `:360`, `:636`) and released at five different points:

| Member | Consumed / cleared at |
| --- | --- |
| `m_pending_join` | consumed by `xrr_override_actor_level` (`xrr_net_level_change.cpp:184`); also cleared at `set_game_loaded(false)` `:344`, `end_session` `:1558`, `xrr_rpc_join.cpp:564` |
| `m_pending_restore` | consumed at world create (`:240`); cleared `reset_level_state` `:251`, `end_session` `:1597` |
| `m_pending_faction` | read (not consumed) by `on_game_load` (`xrr_callbacks.script:33`), **after** the target was cleared; cleared only at `end_session` `:1559` |
| `m_join_died` | consumed by the kill seam (`xrr_net_manager.cpp:1052`); cleared `end_session` `:1563` |
| `m_host_eco_tier` | read by the faction dialog (`xrr_ui_peer_faction.script:17`); **never cleared** |

The staggered lifetimes are deliberate — the faction must outlive the target
because the engine's `ChangeLevel` path clears the target before the new level's
`on_game_load` runs — but nothing in the type says so; the header groups them as
one "pending join" and a reader has to trace four seams to learn which survive
what. The one real leak is cosmetic: the previous host's economy tier shows in the
next session's loadout dialog until its own `SHOW_START`, and
`xrr_menu.script:208` already works around it. A solo new game not inheriting the
faction is guarded in Lua (`XrrIsConnected()` at `xrr_callbacks.script:32`), not by
the C++ lifetime. Folding these into `XrrPendingJoin` with a single `clear()` would
be **wrong** for exactly the faction reason above; the correct shape is explicit
consume points, which is the peer world-entry object the plan defers (§4).

### F5 — FIXED. `end_session` claims idempotence and is not.

*It now opens with the re-entry guard, whose comment names the double-fire.
Kept for the reasoning.*

`xrr_net_manager.h:86` "Idempotent". A second call on a former host takes the
peer-only branch `if (!m_is_host) XrrMcmSync::reset()` (`:1519`) because the flip
at `:1564` already ran, wiping the host's authored MCM map that the comment at
`:1515-1518` says must survive; and `OnSessionEnd` fires again through the stale
`m_L` (`:1512`, F1). The second call is reachable from Lua: `EndSession` is bound
(`xrr_net_script.cpp:1063`) and called from `OnMessageQuitGame` **and**
`OnMessageQuitWin` (`xrr_menu.script:216`, `:221` — quit to menu then quit to
Windows is two calls), the connect-failed OK button (`:154`) and the faction
screen's quit (`xrr_ui_peer_faction.script:428`), on top of the two `update()`
sites. Benign today because the MCM map is re-pushed from Lua at every game start
and a Windows quit is exiting anyway. It becomes a real bug the moment either
assumption moves. The function also blocks the main thread for 200 ms (`:1533`).

### F6 — UNTIDY. Seven reset seams, no rule, twelve double resets, two orphans.

| Seam | Site | Reset calls |
| --- | --- | --- |
| `end_session` | `xrr_net_manager.cpp:1465` | 41 |
| `clear_level_sync_state` | `xrr_net_level_change.cpp:51` | 14 |
| `reset_level_state` | `:243` | wraps the above + 6 field resets |
| `on_level_objects_removed` | `:277` | 4 |
| `set_game_loaded(false)` | `xrr_net_manager.cpp:342-349` | 5 |
| `on_alife_load` | `xrr_net_level_change.cpp:669` | PeerDb |
| `XrrPlayerManager::reset` | `player/xrr_player_manager.cpp:171` | 2 fields |

Twelve modules are reset from both `end_session` and `clear_level_sync_state`.
Two are reset from neither and live only in `on_level_objects_removed` with
comments admitting the placement is a workaround (`:288-289`, `:291-294`). One
object is reset under two names with different scope: `m_phys_broadcast.reset()`
directly at `xrr_net_manager.cpp:346` versus `xrr_physics_sync_reset()` at
`:1617` and `xrr_net_level_change.cpp:63`, which also resets telekinesis
(`sync/xrr_physics_sync.cpp:1214-1220`). `xrr_world_items_clear` and
`xrr_world_items_reset_maps` (`sync/xrr_world_items.cpp:508-528`, `:542-562`) are
17 identical statements plus one label string — two bodies because two seams
could not agree on one. No comment anywhere says which seam a new piece of state
goes in. This is the ADR-001 Step 1 problem; that step is designed
(`xrr_step1_lifecycle_contract.md`) and deferred (`8c67fdeba`). §4 says why the
plan does not start there.

### F7 — UNTIDY, review hazard. Eight notions of "the peer is in the world".

`is_join_complete()` (`:1302`), `m_join_bulk_received`, `world_sync_ready()`
(`h:567`), `!m_pending_world_sync`, `m_game_loaded` / `game_live` (`:845`),
`XrrPlayerManager::is_ready`, `PeerPlayerData::has_character`, `!boot_in_flight`.
Two disagree **by design** on every join: `JOIN_PRE_COMPLETE`
(`xrr_rpc_join.cpp:1067`) precedes `JOIN_BULK_COMPLETE` (`:1082`), so
`is_join_complete()` is true while the actor is still behind the shroud; and on
every cross-level transition Lua raises `m_game_loaded` (`xrr_callbacks.script:50`)
while the hold is still armed, so `game_live` is true with `pending_world_sync`
true. Inside `if (game_live)` three gates re-test `!m_pending_world_sync`
individually (`:1039`, `:1046`, `:1063`); the deferred-LOAD_LEVEL replay (`:894`)
deliberately does not. **Any new gate added under `game_live` that forgets the
second test runs behind the load screen.** Also: `is_join_complete()` returns
`true` for "no session at all" (`:1304`), so a caller cannot tell "joined" from
"nothing to join".

### F8 — UNTIDY. Inbound deferral has two owners.

`XrrRpcDispatcher` holds its own deferral state — `m_deferred` (budget backlog),
`m_join_flow_pending`, `m_world_gated_pending` and the keep-and-resplice in
`dispatch_pending_join` (`xrr_net_rpc.cpp:888-946`). `dispatch_typed`
(`:707-752`) then reaches back into the manager's latches (`boot_in_flight`,
`fresh_rejoin_in_flight`, `host_broadcast_settling`) and parks messages in the
manager's own two queues (`defer_load_level`, `defer_client_ready`), which
`update()` replays (`:869-914`) with a third policy (newest-wins, SAVE_LOAD
preferred). Four queues, two owners, three replay rules for one concept: "this
message cannot be handled yet".

### F9 — UNTIDY, held by prose. The thread boundary is a comment.

`on_connection_changed` (`:1718-1723`): "Runs on the GNS poll thread — must not
touch main-thread state (m_players, m_poll_group, m_is_host, xr_strings)". The
type gives the callback the whole object. `poll_loop` (`:190-218`) reads
`m_nickname_hello` under a mutex whose comment (`h:979`) guards members declared
130 lines apart. The loss path writes four fields in a documented order
(`:1787-1794`, contract stated at `h:961`). Every one of these is a rule the
compiler could hold if the GNS-side state were its own object with its own
members; today it is a rule reviewers must remember.

### F10 — UNTIDY. Fourteen routing primitives, two aliases, two re-implementations, one missing lane.

`send_rpc_to_conn` / `send_rpc_to_conn_unreliable` are one-line forwards
(`xrr_net_manager_send.cpp:150-158`). `send_rpc_all(t,p)` is
`send_rpc_all_except(Invalid,t,p)` exactly (`:111` vs `xrr_net_manager.cpp:1291`;
`ready_conns` treats `Invalid` as no-exclusion, `:104`). ~~`send_to_host_reliable` /
`_unreliable` and both `relay_*` build packets and call `SteamNetworkingSockets()`
directly, bypassing `m_rpc`, so their call sites never reach `s_rpc_out_stats`
and their failure logs print raw hex. `send_up_or_fanout` and `route_any_to_any`
are the same routing with a different peer leg.~~ **Half fixed by P6** — see the
note under F10 above: `send_to_host_*` now delegate to the dispatcher, and both
primitives take that one lane. Still true of the `relay_*` pair, which forwards a
peer's already-framed, already-counted packet and must stay raw. The
`relay_*` pair loops `m_players.peers()` raw while every `send_rpc_all*` filters
on `is_ready` — two definitions of "all peers" in one class. There is no
unreliable broadcast-except, so `sync/xrr_artifact_sync.cpp:368-372` hand-rolls
one; `player/xrr_player_sync.cpp:751-770` hand-rolls `send_rpc_to` with a raw
Steam send.

### F11 — UNTIDY. The facade leaks, and the leaks flow back.

`mirrors()` — 95 sites in 24 files, mostly mutation; it is a public sub-object,
not a facade. `get_player_manager()` — 55 sites in 22 files; `peers()` is
**host-only** (populated only at `xrr_net_handshake.cpp:537`), which
`XrrPlayerDummyRegistry`'s header documents as a known trap
(`player/xrr_player_dummy_registry.h:25-27`) and `sync/xrr_teleport_sync.cpp:79`
walks into (`peers().empty()` on a peer is always true). `get_client()` is used at
`player/xrr_player_sync.cpp:518` to hand-roll `is_session_active()`.
`xrr_physics_sync_reset` / `xrr_corpse_sync_reset` fetch the singleton to reset an
object the singleton owns (`sync/xrr_physics_sync.cpp:1218`,
`xrr_corpse_sync.cpp:402`), while `update()` hands `this` back into those same
owned objects (`:1004-1006`). `OnlineBulkAccumulator` holds `XrrNetManager&`
(`sync/xrr_online_bulk.h:42`, `h:903`) for two calls (`get_my_snetid`,
`send_rpc_to`) that could be parameters, and its receive-side field is written
from outside the class (`xrr_rpc_alife.cpp:174`).

### F12 — UNTIDY. Multi-job bodies with half-set state on early exits.

| Method | Lines | Jobs | Both roles | Half-set exit |
| --- | --- | --- | --- | --- |
| `update()` `:722` | 396 | ~22 | 16 `m_is_host` reads | the `:774` / `:802` returns skip dispatch and every drain after the accept/disconnect queues were already swapped out |
| `end_session()` `:1465` | 198 | ~14, ~70 statements | yes | no returns; a throw anywhere leaves ~35 resets unrun |
| `set_game_loaded(bool)` `:271` | 80 | 6 | 3 | a setter that runs an id-space migration (`:304-315`) and arms the host settle (`:327-340`); `if (loaded)` and `if (!loaded)` are two procedures sharing a name |
| `handle_load_level` `xrr_rpc_join.cpp:217` | 358 | ~12 | peer-only | three terminal branches each arm a different subset of 7 latches; two branches exist only to roll back arms made 200 lines earlier (`:492`, `:563-567`) |
| `handle_client_ready` `:853` | 204 | ~10 | host-only | redirect return at `:924` after the frontier note; the `:972` return after the lease grant is dead code (`:877` already gates on the same `m_ready_peers`) |
| `on_host_save_load` `xrr_net_level_change.cpp:455` | 208 | ~11 | host-only | `:496` / `:528` return after `disarm_peerdb_keep_live_on_next_load()` (`:465`) destroyed a latch armed by an in-flight transition, with no load happening |
| `send_load_level` `xrr_net_send_level.cpp:37` | 151 | 7 | — | a "send" that re-keys `*pd` (`:86`), mints a lease (`:103`) and sends a second message (`:168-174`); a failure mid-body leaves PeerDb keyed to ids the peer never received |
| `spawn_peer_proxy` `xrr_peer_proxy.cpp:461` | 199 | ~16 | host-only | `:490` returns after `FreeID(want)` (`:483`) with the reservation gone |
| `emit_join_sync_to` `:199` | 256 | 6 | host-only | fires `rpc_disguise_mirror_to` from inside the bulk-encode walk (`:278`, `:414`) |
| `send_peer_give_item` `xrr_net_manager_send.cpp:2047` | 100 | 7 | 3 `m_is_host` splits | `send_money_transfer` (`:2181`) duplicates its own host/peer tail (`:2211-2233`) |

`set_game_loaded`'s gate is **driven from Lua** (`xrr_callbacks.script:50`,
`xrr_core.script:45`, `xrr_net_client.script:454`); the host's own transition
bypasses the setter with a raw `m_game_loaded = false` (`xrr_net_level_change.cpp:410`)
and a comment explaining that it does. The peer transition is a
C++ → Lua → C++ round trip: `handle_load_level` calls `OnLoadLevel`, which calls
`SetGameLoaded(false)`, `ChangeLevel(...)` and sets `_G.XrrChangeLevelIssued`
(`xrr_net_client.script:454-464`), which `handle_load_level` reads back
(`xrr_rpc_join.cpp:549-551`) to decide which latches stay armed. The only Lua-only
work in that callback is the shadow-dedup sweep (`:416-433`).

### F13 — UNTIDY. Comments the code contradicts.

Provably false (verified against the referenced bodies):

| Comment | Claim | Reality |
| --- | --- | --- |
| `h:836`, `cpp:1592-1593` | `m_coop_boot_latch` "survives end_session on purpose" / "deliberately NOT reset here" | reset conditionally at `:1573`, 19 lines above the denial |
| `h:479-483`, `xrr_net_level_change.cpp:303` | `on_host_level_change` "collects stale proxy host IDs for post-transition release" | no such code; the body says the opposite at `:394-396` |
| `h:86` | `end_session` "Idempotent" | F5 |
| `h:811` | notify queue "cleared before every early return" | two returns precede it |
| `h:839-841` | `m_deferred_load_level` "cleared ONLY in end_session" | swapped empty on every replay (`:897`); the intended contrast (not in `reset_level_state`) is true |
| `h:364-368` | `on_local_actor_net_spawned` "no-op otherwise" / "if peer + no pending join" | unconditionally re-arms `m_host_auto_attempted` (`xrr_net_send_level.cpp:256`); sends CLIENT_READY **with** a pending join when stranded (`:260-274`) |
| `h:530`, `:486-489` | refusal "reported back via PEER_SCREEN_MSG" | only 1 of 3 refusals reports (`xrr_net_level_change.cpp:799-806` vs `:789`, `:811`) |
| `h:486-489`, `xrr_net_level_change.cpp:450-452` | `on_host_save_load` "sends LOAD_LEVEL (with inventory)" | sends `pd=nullptr` (`:576`); inventory rides a second, deferred message (`:741`) |
| `h:413` vs `h:790` | `m_L` cached from "last" vs "first" update | code matches "first" (F1) |
| `xrr_net_level_change.cpp:652` | "drop any stale post-transition settle deadline" | the next line's `set_game_loaded(true)` re-arms it whenever `m_host_post_transition` is still set |
| `cpp:1580-1582` | `shroud_release` must run "BEFORE dropping the flag it derives from" | `shroud_release` (`:709-720`) reads only `m_shroud_on`; the call is required, the order is not |
| `h:29-31` | player-manager pointer "valid for the entire lifetime … never store it past session end" | `m_players` is a by-value member; nothing makes the pointer stale |
| `player/xrr_peer_proxy.cpp:62-66` | mint failure "would be 0 … do NOT cache it" | failure is `u16(-1)` (`core/xrr_id_space.cpp:502`), which the `== 0` test passes and caches; unreachable today only because `xrr_server()` is `Level().Server` (`:267-270`) and `:54` already checks that |
| `net/xrr_net_rpc.h:321` | "enqueue() is called from the GNS poll thread" | the only callers are `pull_inbound_messages` (`xrr_net_manager.cpp:539`, `:568`), which runs from `update()` on the main thread; `poll_loop` (`:190-218`) only runs callbacks and sends HELLO. The dispatcher's `m_mutex` guards a single-thread queue |

Compensating comments — a comment doing what the code should: statement-order
guards at `cpp:762-763`, `:940-941`, `:1021-1022`, `:1580-1582`,
`xrr_net_level_change.cpp:238`, `cpp:309`; four bare bools each needing a
paragraph to say what `true` means (`h:610-611`, `:617-618`, `:632`, `:845-848`);
`send_load_level`'s `pd` parameter with three overlapping meanings (`h:350-351`);
`xrr_rpc_join.cpp:298-304` explaining why `rd.p < rd.end` and not `rd.good()`.

### F14 — UNTIDY, review hazard. Order requirements held by adjacency.

None asserted; all comment-plus-position:

| Requirement | Enforced by | If violated |
| --- | --- | --- |
| `peer_capture_frontier` → `peer_apply_stashed_lease` → `peer_apply_stashed_seed` | text order, twice (`cpp:304-315`, `xrr_net_level_change.cpp:213-237`) | lease pool starves / bands overlap |
| `set_game_loaded(false)` **before** `set_pending_join` in the fresh-rejoin branch | `xrr_rpc_join.cpp:427-428`, uncommented | `set_game_loaded(false)` clears the join target (`:344`); reversed, the peer boots into `fake_start` — the case `m_coop_boot_latch` exists to *report* |
| `reset_level_state()` before re-arming `m_pending_world_sync` | `xrr_rpc_join.cpp:296` → `:454/482/551` | hold disarmed, peer walks into an empty world |
| notice latch consumed before the `peers().empty()` return | `xrr_net_level_change.cpp:313-316` | latch leaks into the next transition |
| lease grant before `sync_join_all` | `xrr_rpc_join.cpp:945-971` | drain mints run pool-less |
| `on_alife_load` before `flush_pending_save_load_notify` | `mirror/xrr_mirror_registry.cpp:476-484` | bundle minted against the wrong generator (the CTD `h:491-494` records) |
| `m_pending_close_reason` written before `m_pending_session_lost` | `:1787-1794`, contract at `h:961` | close reason lost |
| `flush_edges` before `flush_npc_shots` | `:1023-1024` | peer fires from the old weapon |

### F15 — UNTIDY. Two owners of identity / connection facts, by design and documented.

`XrrPlayerDummyRegistry` keeps four containers for what is one number since the
shared id space (`player/xrr_player_dummy_registry.h:48-51` says so); `MirrorRegistry`
holds a third copy (`register_player_dummy`, `:1166-1170`), and teardown order
between the two carries a warning (`xrr_rpc_alife.cpp:99-102`). "Who is
connected" is `XrrPlayerManager::peers()` on the host and `XrrClient::is_connected()`
on the peer, papered over by `has_active_peers()` (`h:42`). No divergence is
reachable today; every one is held by convention.

---

## 4. What actually blocks separation

1. **Role-mixed lifecycle state.** The 26 latches are all host-only or peer-only,
   yet they sit in one namespace, are reset from seven seams, and three of them
   have a reset missing (F2, F3, F4). Splitting the *senders* would leave every
   one of these exactly where it is. Splitting the *state by role* — one object
   for the peer's world-entry, one for the host's transition-in-flight — removes
   the seams those objects need (each gets one `reset()`), fixes F2/F3/F4 as a
   by-product of giving each state an owner, and makes `update()`'s 16
   `m_is_host` gates collapse toward two.
2. **The link has no type.** F9's rules, F1's pointer, F5's re-entrancy all live
   in the one TU where the thread boundary is. A concrete `XrrLink` (no
   interface, one implementation, no DI) that owns the poll thread, the handoff
   queues and the sockets, and yields main-thread events (`peer connected(conn)`,
   `peer lost(conn)`, `session lost(reason)`, `message(conn, bytes)`) makes the
   manager's remaining fields main-thread-only by construction.
   `xrr_step2_netmanager_decoupling.md` §3.5 rejected a *nested-struct rename* of
   this cluster as buying nothing enforceable; a separate type with its own
   members is the enforceable version of the same idea and was not evaluated.
3. **Step 1's table is aimed at F6 but F6 shrinks first.** After (1), the
   session-scoped module resets in `end_session` are still ~35 calls; the
   *manager-field* resets — the part Step 1's design (`D5`) had to hand-write
   around — become two `reset()` calls. Doing Step 1 first would table the very
   fields that (1) deletes. The plan therefore orders the state objects before
   any revival of Step 1, and says so.
4. **Nothing else here blocks it.** The senders (K2) are a filing matter with a
   known destination per sender (§2, C) and go as their own programme; the
   routing primitives (F10) are a touched-anyway dedup; the facade leaks (F11)
   are a consequence of the singleton the ADR explicitly keeps. None needs to
   move for (1) and (2) to land, and (1) and (2) need none of them.
