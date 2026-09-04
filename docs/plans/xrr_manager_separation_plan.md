# `XrrNetManager` — separation plan

**Status:** Proposed, grounded against `step2-netmanager` @ `61c786492` (2026-09-02).
**Parent:** `xrr_manager_state_of_the_code.md` (findings F1–F15; this doc cites them
by number). ADR-001 (`xrr_architecture_direction.md`) and
`xrr_step2_netmanager_decoupling.md` remain the record for what has already been
decided; nothing here re-proposes their landed or rejected items.
**Rules honoured:** align with the engine; no interface with one implementation;
no DI container; no `INetManager`; comment blocks ≤ 4 lines; the sender filing
rule (`347c35fc8`) stands.

---

## 1. What "separation" means here

The state-of-the-code analysis (§0, §4) concludes that the class has two real
domains of its own — **the link** (transport, poll thread, session establishment)
and **the lifecycle sequencer** (world-entry and transition, one machine per
role) — plus a large stateless surface that has already been ruled a filing
matter. Separation therefore means:

1. give the host's transition-in-flight state an owner and one reset (F2, F3, F6);
2. give the link its own type so the thread boundary is held by members, not a
   comment (F9, and the home for F1's pointer and F5's re-entrancy);
3. fix the two defects that are one line each (F1, F5) before anything moves;
4. leave the routing primitives and the Lua binds where they are;
5. and, as a programme independent of all of the above, re-file the ~86
   stateless domain senders beside the TUs that read their messages (§2b) —
   the bulk of the class by volume, with no defect in it and no dependency on
   the lifecycle work.

Five lifecycle steps plus one independent programme. Each step is one commit,
one seam, reviewable in a sitting, with a mechanical check that needs no game
and an in-game gate the user runs. The riskiest (step 5) is last; the one with
the largest behaviour change (step 4) is next to last. Steps 1–3 can land in
one afternoon. **Per repo rule, nothing is committed before the in-game gate
passes.**

There is **no executable test seam in the tree** (ADR-001 Step 3 was proven
feasible but never landed), so "mechanical check" below means: build, byte
identity under a stated transform, and greps whose expected output is written
down. Every step names both.

---

## 2. The steps

### Step 1 — Correct the comments the audit proved false

**Scope.** The thirteen rows of F13 plus the `xrr_net_rpc.h:321` enqueue-thread
claim. Each false sentence is replaced by the true one or deleted; no comment
grows past four lines; nothing else changes. The dead
`m_broadcast_resume_at = 0` at `xrr_net_level_change.cpp:652` is a code line and
stays for step 4. This step is comment-only.

**Why first.** Zero risk, and every later step's review reads these comments.
Three of them (`h:86` "Idempotent", `h:836` "survives end_session", `h:413` "last
update") describe behaviour steps 2–4 change; correcting them first means those
diffs show the *code* moving toward the comment, not the comment being rewritten
to match new code.

**Mechanical check.** Strip all comments from every touched file and its parent
revision (the technique `61c786492` records); the stripped files are
byte-identical. MSBuild DX11-AVX exit 0.

**In-game gate.** None; comment-only.

**Behaviour change.** None.

### Step 2 — Stop caching a Lua state that the engine destroys (F1)

**Scope.** `xrr_net_manager.cpp:736`: `if (!m_L && L) m_L = L;` becomes
`if (L) m_L = L;`. Nothing else. The five external `lua_state()` callers and the
seven internal `m_L` readers are unchanged and become correct: every one runs
after at least one `update()` on the live VM, because `xrr_menu_tick` /
`xrr_tick` fire every frame on both the menu and the actor.

Not chosen: dropping the cache and resolving `ai().script_engine().lua()` at each
use. It is the cleaner shape but touches twelve sites in six files for the same
result; do it if step 5 moves those sites anyway.

**Why second.** One line; removes undefined behaviour from every host join and
every session teardown after the first world in a process; unblocks step 3
(whose second-call path also reads `m_L`).

**Mechanical check.** `grep -n 'm_L =' src/xrGame/xrRazom` → exactly one line,
unconditional on `L`. Build clean.

**In-game gate.** Host: launch → host from the menu → load save A → peer joins →
host quits to menu → loads save B → same peer joins again. The second join's
HELLO and both `OnSessionEnd` callbacks are the reads that were stale; the host
log shows `[xrRazom] Peer ... connected` and two `OnSessionEnd` runs with no
`Lua error in` line. Peer: join → host quits (peer sees `OnSessionLost` through
`m_L`) → rejoin the re-hosted game in the same process → host quits again. Two
`OnSessionLost` lines, no Lua error, no crash.

**Behaviour change.** Yes in principle (undefined → defined); observably none
when the allocator was reusing the address. The gate above is the test.

### Step 3 — Make `end_session` re-entrant (F5)

**Scope.** One guard at the top of `end_session()` (`xrr_net_manager.cpp:1466`):

```cpp
// A second call with nothing open would take the peer-only branches with a
// flipped m_is_host (MCM wipe) and fire OnSessionEnd twice. Lost-conn salvage
// still runs: the callback already invalidated the connection.
if (!is_session_active() && m_pending_lost_conn == k_HSteamNetConnection_Invalid)
    return;
```

No new latch: "a session exists" is already derivable from `m_is_host`,
`m_client.is_connected()` and the lost-connection handle the poll thread parks.
The four Lua `EndSession` call sites and the two `update()` sites are untouched.

Also in this step, because it is the same function and the same review: drop
the never-cleared `m_host_eco_tier` leak by resetting it to 1 beside
`clear_pending_faction()` (`:1559`) — the one F4 member with no release at all.

**Why third.** Small, and it turns the header's now-corrected "idempotent" claim
into a property before step 4 adds a `reset()` call into this function.

**Mechanical check.** The diff is the guard block plus one reset line; nothing
else in the function moves (diff `--stat` shows one file, ≤ 8 lines). Build clean.

**In-game gate.** (a) Host with one peer: quit to menu, then Quit to Windows —
this is two `EndSession` calls; the first log shows `SESSION_RESET sent to 1
peers`, the second shows nothing from `end_session` (previously: `mcm overlay:
cleared`). (b) Peer: enter a bad IP, wait for the timeout, press OK — one
`end_session` line, `ui_xrr_invalid_address` / connection-lost dialog as before.
(c) Host: quit to menu, host again, peer joins — the host's MCM authority map is
pushed and the peer receives it (`mcm overlay` lines on the peer). (d) Peer that
was in a session earlier in the process starts a solo new game: the faction
dialog is not shown and the loadout tier is 1.

**Behaviour change.** Yes: the second call is now a no-op; the eco tier no longer
leaks. Gates (a) and (d) cover both.

### Step 4 — The host's transition-in-flight becomes one object (F2, F3, F6-partial)

**Scope.** A value type in `net/xrr_net_level_change.cpp` (declared in a small
`net/xrr_host_transition.h`, no manager include), owned by `XrrNetManager` as one
member, replacing eight things that today describe one host-side event:

| Today | Becomes |
| --- | --- |
| `m_host_post_transition`, `m_broadcast_resume_at`, `m_level_change_in_flight`, `m_transition_notice_sent` (`h:796-856`) | four fields of `XrrHostTransition` |
| `m_deferred_client_ready` (`h:859`), `m_client_ready_redirects` (`h:869`), `m_pending_save_load_notify` (`h:812`) | three containers of the same object |
| `s_peerdb_keep_live_on_next_load` (`xrr_net_level_change.cpp:39`) | a field; `disarm_peerdb_keep_live_on_next_load()` becomes a call on it |

Its surface is the six moments the code already has, named:

- `on_request_injected()` — `handle_peer_level_request` `:836`
- `begin(level)` — `on_host_level_change` `:419-424` (post-transition arm,
  in-flight, resume_at=0, keep-live)
- `on_level_live(now)` — `set_game_loaded(true)` `:327-340` (arm the settle
  deadline, purge stale `PEER_LEVEL_REQUEST`, clear in-flight)
- `abort()` — **new call site**: `xrr_intercept_level_change`'s host path when it
  returns `true` after an injected request (`:105-111`), and
  `on_host_level_change`'s `peers().empty()` return (`:316`). Clears in-flight and
  the notice latch. This is the F2 fix.
- `settling(now)` — `host_broadcast_settling()` `:265`
- `reset()` — called from `end_session` where the eight hand resets stand today
  (`:1588-1591`, `:1595`, `:1627`) **and clears the save-load notify queue**. This
  is the F3 fix. `reset_level_state` keeps calling the two level-scoped clears it
  calls today (`:263`, `:269`) through the object.

`update()`'s deferred-CLIENT_READY replay (`:869-888`) and
`drain_pending_disconnects`'s per-conn purge (`:447-450`) become one method each
on the object. The dead reset at `xrr_net_level_change.cpp:652` is deleted (F13).
Public accessors on the manager that Lua or other TUs use
(`host_broadcast_settling`, `defer_client_ready`, `client_ready_redirects`,
`note_client_ready_redirect`, `clear_client_ready_redirects`,
`save_load_notify_pending`, `disarm_peerdb_keep_live_on_next_load`,
`set_host_directed_level_change` is peer-side and stays) keep their names and
forward, so no caller outside the two net TUs changes.

**What this is not.** Not a state enum: the four bools do encode phases
(idle / injected / broadcast / live-settling), but naming them is a second commit
after the object exists and the gate has passed once. Not the peer side: the peer
world-entry machine is deferred (§3).

**Why fourth.** It carries two behaviour changes (F2, F3) and touches the host's
transition path, which is the second-most delicate code in the class. Steps 1–3
must be in so the review reads true comments and a re-entrant `end_session`.

**Mechanical check.** `grep -rn 'm_host_post_transition\|m_broadcast_resume_at\|m_level_change_in_flight\|m_transition_notice_sent\|m_deferred_client_ready\|m_client_ready_redirects\|m_pending_save_load_notify\|s_peerdb_keep_live' src/xrGame` → only inside the object's own TU/header. The class's access partition diffed member by member against the parent: pure deletions plus one added member. Every deleted assignment maps one-to-one onto a method body line (the review table lists the eight). Build clean. Header include count unchanged (no new engine header in `xrr_net_manager.h`).

**In-game gate.** Host + one peer, in this order:
1. Host walks into a level changer → both transition, peer's fade notice shows,
   peer arrives placed forward of the changer.
2. Peer walks into a changer → host receives the request, both transition.
3. **F2 gate:** a second peer connects and sits on the faction screen; the first
   peer walks into a changer → host log shows `transition blocked — waiting for
   '<nick>'`; the second peer finishes joining; the first peer walks into the
   changer again → **the transition happens** (today: `PEER_LEVEL_REQUEST: level
   change already in flight — dropped` forever).
4. Host loads a save with the peer connected → peer detaches and rejoins with the
   save's inventory.
5. **F3 gate:** host starts a save load with the peer connected and quits to menu
   before the load finishes; re-hosts; the same peer rejoins → host log shows the
   peer's recorded gear ids being reserved (today: `gear ids: peer ... left alone`).
6. Quit to menu, re-host, peer rejoins, one more transition.

**Behaviour change.** Yes: an aborted injected transition re-enables peer travel
(gate 3); a stale save-load notify no longer survives a session (gate 5); the
dead settle reset is gone (no observable change). Everything else must be a move.

### Step 5 — The link becomes its own type (F9, F10-partial, F11-partial)

**Scope.** A concrete class `XrrLink` (`net/xrr_link.h/.cpp`) owning what today
is `xrr_net_manager.cpp:100-218`, `:429-609`, `:1337-1430`, `:1664-1797` and
`h:882-1011`:

- `XrrServer`, `XrrClient`, the poll group, `m_lan_id`, `m_nickname_hello`;
- the poll thread and `poll_loop`, `s_on_connection_changed` /
  `on_connection_changed`, `on_join_requested` + its `STEAM_CALLBACK_MANUAL`;
- the six atomics, the mutex and the two pending vectors;
- `drain_pending_accepts`, `pull_inbound_messages`, `drain_lost_connection`;
- the transport halves of `start_host*` / `join_host*` / `connect` (open listen
  socket / connect / poll group), and the socket half of `end_session`
  (`:1526-1550`).

The manager keeps: `m_is_host`, `m_is_lan`, the session-side halves of
start/join (`XrrPdaSync::on_session_start`, always-active, rich presence,
`m_is_host` flip), `drain_pending_disconnects`' *reaction* (everything after the
netid resolve at `:442`), and `update()`. `update()`'s first 60 lines become:

```cpp
XrrLinkEvents ev;
m_link.poll_main_thread(ev);            // swaps the handoff queues, nothing else
for (auto c : ev.accepted)   accept_peer(c);
for (auto c : ev.lost)       on_peer_lost(c, L);
if (ev.steam_join)           join_from_overlay(ev.steam_join);
if (ev.client_connected)     fire OnConnected
if (ev.session_lost)         { end_session(); ... return; }
m_link.pull_inbound(m_rpc, on_hello);    // main-thread pull, as today
```

`enqueue` stays main-thread (the analysis found it always was); the dispatcher's
mutex can go in a follow-up, not here. `XrrRpcDispatcher` stays on the manager —
it is dispatch, not transport.

The eight raw `SteamNetworkingSockets()->SendMessageToConnection` sites (F10)
are **not** rewritten in this step; the two `send_to_host_*` bodies move into
`XrrLink` verbatim as `send_to_host(reliable, type, payload)` so the manager no
longer names the socket API at all. Folding them through `m_rpc` (and fixing the
stats blind spot) is a separate two-line commit after this one.

**Why last.** It is the largest move (~20 definitions, ~18 members) in the most
delicate TU, and threading mistakes surface only under real connect/disconnect
timing. It depends on step 2 (the Lua pointer must not travel into the link) and
benefits from step 4 (fewer manager fields for the link's events to touch). It is
independent of the sender question entirely.

**What it buys, stated so it can be checked.** After this step the GNS thread can
reach exactly the members of `XrrLink`; `XrrNetManager` has no `std::thread`,
`std::atomic` or `std::mutex` member; `on_connection_changed`'s "must not touch"
comment (`:1720-1723`) is deleted because the type says it. `xrr_net_manager.h`
stops including `<atomic>`, `<mutex>`, `<thread>` and `<steam/isteamfriends.h>`.

**Mechanical check.** `grep -n 'std::thread\|std::atomic\|std::mutex\|SteamNetworkingSockets()\|STEAM_CALLBACK' src/xrGame/xrRazom/net/xrr_net_manager.h src/xrGame/xrRazom/net/xrr_net_manager.cpp` → nothing. Every moved body diffed against its parent under "prefix changed / `m_link.` inserted" — byte-identical otherwise; the review lists any line that is not, with its reason (expected: the `update()` rewrite above and the start/join splits, nothing else). Build clean; `xrr_net_manager.h` include list shrinks by four.

**In-game gate.** The full connectivity matrix, host + one peer, both transports
where available:
1. LAN host, LAN join by IP; peer leaves via menu (host sees the disconnect,
   proxy released); rejoin.
2. Steam host, overlay "Join Game" (the `m_pending_join_steam64` path);
   `Connecting...` dialog appears; join completes.
3. Host quits with the peer in-game → peer gets `SESSION_RESET`, returns to
   menu with the connection-lost message.
4. Kill the host process → peer sees the GNS close, `OnSessionLost` with the
   close reason at the menu.
5. Peer connects to a dead address → timeout → `PendingError` surfaces via the
   menu watchdog.
6. Peer with a mismatched mod set → `HELLO_MODS_DIFF` salvage: the host's reject
   reason appears on the peer (this is the `drain_lost_connection` path).
7. A level transition and a second join after all of the above.

**Behaviour change.** None intended. Anything the gate shows is a bug in the
move.

---

## 2b. Independent programme — re-file the domain senders beside their readers

**Not part of ADR-001 Step 2 and not one of steps 1–5.** Its own branch, its own
gates, landable before, between or after them; nothing above depends on it and
it depends on nothing above. It is written here because it is the largest
visible cleanup of the class and because the reason it was rejected before no
longer holds.

### Why the earlier rejection does not stand

`xrr_step2_netmanager_decoupling.md` §4.4 killed sender relocation on five
grounds. Re-examined against the tree:

| Ground | Then | Now |
| --- | --- | --- |
| "public-API-only" false for five senders (`m_rpc`, `m_client`, `m_ai_broadcast` touched directly) | true | still true, but every one has a public route with the same behaviour (table below); the objection was really "a rewrite fails the static no-build review gate" — a gate this programme does not adopt, because it builds and runs a gate per commit |
| destination headers do not exist | true | seven headers are created for TUs that already exist; **no new TU** |
| `xrr_<name>` collides with engine-bridge names | true | the domain-first naming rule landed in `347c35fc8`; none of the names below collide |
| boundary drawn by caller location, not domain | true of that draft | the criterion here is **the TU that parses the message** — every sender has exactly one, and it is a domain TU |
| "48 of 96 have only a Lua adapter as caller and no C++ destination module exists" | the pass looked for a *state-owning* `sync/` module | the reader is the destination; all 48 have one |

The measured fact that decided it: of 117 out-of-line sender-shaped definitions,
**every one that writes a message is read in a per-domain TU** — `xrr_rpc_world.cpp`
(17 writers), `xrr_rpc_pda.cpp` (15), `sync/xrr_relation_sync.cpp` (18),
`xrr_rpc_alife.cpp` (10), `xrr_rpc_player_sync.cpp` (8 incl. the anim family),
`xrr_rpc_join.cpp` / `sync/xrr_join_sync.cpp` (5), `xrr_rpc_npc_trade.cpp` (3),
`sync/xrr_rename_sync.cpp` (3), `xrr_rpc_npc_hit.cpp` (1), and one each for
achievement, route and encyclopedia. Writer beside reader is the shape the
`netproto-reviewer` agent already checks; today it has to check it across two
files.

### What moves, per commit

One domain per commit, in this order (smallest and most self-contained first):

| # | Commit | Senders | Destination (header created if marked *) |
| --- | --- | --- | --- |
| R1 | achievement / route / encyclopedia | 3 | `sync/xrr_achievement_sync`, `xrr_route_sync`, `xrr_encyclopedia_sync` |
| R2 | rename | 3 | `sync/xrr_rename_sync` |
| R3 | NPC hit relay + grenades | 1 + 2 | `net/xrr_rpc_npc_hit`\*, `sync/xrr_grenade_send`\* |
| R4 | mutant loot | 3 | `net/xrr_rpc_npc_trade`\* |
| R5 | alife (nine already defined in `sync/xrr_alife_send.cpp`, members in name only) + artifact paths | 10 | `sync/xrr_alife_send`\* |
| R6 | player: anim family, tag, chat, money transfer | 9 | `net/xrr_rpc_player_sync`\* |
| R7 | join: info portion (+ its diag and two bridge wrappers), character select, transition notice, difficulty resync | 5 | `net/xrr_rpc_join`\* or `sync/xrr_join_sync` |
| R8 | pda: tasks, quests, stats, ranking, pda info, stash reveal, rf bind | 15 | `net/xrr_rpc_pda`\* |
| R9 | world: interact, use intent, door, radio, emission, anomaly zones, sound, time, weather, pulse, despawn, news, hud timer, effector, mine, time advance, screen msg | 17 | `net/xrr_rpc_world`\* |
| R10 | relation / disguise / faction / peer-var | 18 | `sync/xrr_relation_sync` |
| R11 | the routing primitives (`:95-185`) move to `xrr_net_manager.cpp`; `xrr_net_manager_send.cpp` is renamed `xrr_item_intent_send.cpp` | 0 | rename only |

≈ 86 senders leave the class. What remains in the renamed TU is the ITEM_INTENT
domain (`:1177-1884` plus give / gift / money transfer, ~900 lines, sharing two
file statics and two helper gates) — a complete domain that is already in one
file, so the file gets the domain's name instead of the manager's. Four small
senders stay on the manager because their readers are inline in the main switch
or they read a manager-private field: `flush_actor_shots` (`m_pending_actor_shots`),
`check_peer_save_load_cooldown` (`m_peer_save_load_cooldown_ms`), the sleep pair
and the quicksave / load-last / game-saved trio. They can follow when their
readers get a TU.

### Shape of a moved sender

`void XrrNetManager::rpc_door_state(u16 obj_id, pcstr section)` becomes
`void xrr_world_send_door_state(XrrNetManager* mgr, u16 obj_id, pcstr section)`,
declared in the reader's header, defined beside the handler that parses it.
Body transform: drop the prefix, add `mgr`, `is_host()` → `mgr->is_host()`,
`send_rpc_all(...)` → `mgr->send_rpc_all(...)`. Lua: 126 of the 141 facade
binds are already free `lua_*` adapters whose body changes from
`M()->rpc_x(...)` to `xrr_domain_x(M(), ...)`; the one raw member-pointer bind
that is a sender (`ResyncDifficulty`) gains an adapter. Lua-visible names,
arities and semantics do not change.

Five senders touch private state and take a stated public route instead of a
prefix-drop; each is called out in its commit message:

| Sender | Private touch | Public route, behaviour-equivalent |
| --- | --- | --- |
| `rpc_entity_offline` (`sync/xrr_alife_send.cpp:93`) | `m_rpc.send_reliable` to every peer, ungated | **Shipped (`46681f7ed`): the original per-peer loop kept, with `mgr->send_rpc_to_conn(p.conn, …)`** — the same `m_rpc.send_reliable` one call deeper, byte-identical under the transform. The route proposed here (`send_rpc_all_incl_joining`) would also have been equivalent: `include_joining=true` bypasses the `is_ready` filter entirely. The commit message's reason for avoiding it ("would add the is_ready filter") is wrong; the loop was kept for identity, not necessity |
| `rpc_peer_npc_killed` (`:116`) | `m_rpc.send_reliable(m_client.connection())` | `mgr->send_to_host_reliable(...)` — equivalent **since P6** (`4ac0e8e2e`, cleanup plan): `XrrLink::send_to_host` now delegates to the dispatcher, so this lane records rpc out-stats too. Before P6 it did not, which is why the sender stayed a member until then |
| `rpc_disguise_suspicion` (`xrr_net_manager_send.cpp:650`) | `m_rpc.send_unreliable` to one netid | **Shipped:** `get_player_manager()->peers()` scan + `mgr->send_rpc_to_conn_unreliable(...)` (`sync/xrr_disguise_sync.cpp`). No new lane was added |
| `send_npc_weapon_change` (`sync/xrr_alife_send.cpp:125`) | `m_ai_broadcast.queue_edge` | `mgr->ai_broadcast().queue_edge(...)` — accessor exists |
| `rpc_request_name_change` (`xrr_net_manager_send.cpp:577`) | `m_link.is_peer_connected()` (this table used to say `m_client.is_connected()`) | ~~`mgr->is_session_active()`~~ **Shipped (`4fcafcf58`): `mgr->is_connected_to_host()`**, which is a literal forward of the same predicate. `is_session_active()` is not equivalent — it is also true on the host |

### Mechanical check, per commit

1. `grep -rn 'XrrNetManager::<each moved name>' src/xrGame` → nothing; the
   header diff is pure deletion of those declarations.
2. Each moved body, under the transform above, is byte-identical to its parent;
   the five special routes are the only lines that are not, and the commit
   message lists them.
3. `netproto-reviewer` run on the domain: writer, reader, table row and Lua
   handler agree.
4. The `.def` table diff shows adapter bodies only — no name, arity or class
   change.
5. `grep -n '^[A-Za-z].*XrrNetManager::' src/xrGame/xrRazom/net/xrr_net_manager_send.cpp`
   shrinks by the commit's count; after R11 the file no longer exists under
   that name and `xrr_net_manager.cpp` holds the ten routing primitives.
6. MSBuild DX11-AVX exit 0, no warning in an xrRazom file.

### In-game gate, per commit

Host + one peer, each message of the domain fired once from the side that sends
it, and seen on the other side. Concretely: R1 unlock an achievement, discover a
route, unlock an article. R2 rename mid-session, and a rejected rename. R3 an
NPC hits the peer's avatar; a peer throws a grenade; an NPC throws one. R4 loot
a mutant corpse from the peer, close it with loot left. R5 an NPC goes offline
and online, an NPC dies, a scripted animation with a prop. R6 a peer animation,
a ping tag, a chat line, a money transfer both ways. R7 an info portion given on
each side, a fresh peer's character select, a level changer's fade notice. R8
take a task, get a quest reward from an NPC, a kill that increments a stat, open
the ranking. R9 a door, a radio channel change, an emission, a time skip, a
weather change, a sleep from the peer, a HUD timer, a mine planted by the peer.
R10 disguise on and seen through, a true-faction change, a peer var round trip
across a rejoin. R11 a full join, transition and rejoin (nothing moved but the
file). With `g_xrr_rpc_stats` on, the 5 s stats line names each message on the
receiving side.

### Behaviour change

None intended in R1–R11. The one exception this section used to claim — a failure
log line gained by `rpc_peer_npc_killed` — never happened: that sender stayed on
the class through R1–R11 and left only with P6 (cleanup plan, `4ac0e8e2e`), once
the two lanes were the same code. Anything the gate shows is a bug in the move.

### Not in this programme

The four senders that stay; the routing-primitive dedup (F10) beyond the file
move; the `OnlineBulkAccumulator` back-reference.

*Landed since:* making the ITEM_INTENT members free functions, deferred here as
"a later filing decision", is `f2c6eb08c` — twelve became statics and three
public, because the question this programme asks of a sender ("does it need to be
a member?") had simply not been asked of them.

---

## 2c. Second independent programme — the class stops re-exporting what it owns

**Not part of steps 1–5 and not §2b.** §2b asked one question — *is this sender
filed beside its reader?* — and answered it for ~100 functions. It never asked the
other one: *does the class need to expose this at all?* What is left in
`xrr_net_manager.h` after R11 and `f2c6eb08c` is 664 lines (from 955), 42 member
fields and ten alternating `public:`/`private:` blocks. The interleaving is the
symptom: each concern arrived with its own access block because none of them share
one.

### The finding

Three groups, measured against the header as it stands:

| Group | Count | What it is |
| --- | --- | --- |
| Forwards to `m_dummies` | 16 | `is_player_dummy`, `player_dummy_host_id`, `player_dummy_armor`, `player_dummy_netid_to_client`, … |
| Forwards to `m_pending_join` / `m_pending_restore` | 14 | `pending_join_x` / `_y` / `_z` / `_gvid` / `_lvid` / `_health`, `has_pending_join`, … |
| `XrrNet()` binds that are not session / connection / config | 19 of 44 | 9 MCM authority+overlay, `SendAchievementEarned` / `SendRouteOpened` / `SendEncyclopediaUnlocked`, 2 local stats/condition blobs, 2 teleport, `BlockInfoPortion`, 2 `IsApplyingRemote*` |

The first two are one-line forwards to objects that are *already their own types*
(`XrrPlayerDummyRegistry`, `XrrPendingJoin`, `XrrPendingRestore`), re-exported
member by member. `pending_join_x()`, `pending_join_y()` and `pending_join_z()` as
three separate class methods is the clearest single tell. The manager already
demonstrates the alternative on seven subsystems — `mirrors()`, `peer_db()`,
`get_player_manager()`, `ai_broadcast()`, `phys_broadcast()`, `corpse_broadcast()`,
`online_bulk()` each hand out the object once. Those are the composition root doing
its job and are **not** in scope; they are the shape the other thirty converge on.

The third is a different defect with the same cause. `XrrNet()` is documented
(CLAUDE.md) as "Session / connection / config"; it is in fact the default bucket —
anything without an obvious facade landed there. Renaming buckets will not hold;
only splitting by domain will.

### What moves, per commit

| # | Commit | Scope |
| --- | --- | --- |
| C1 | the dummy registry stops being re-exported | 16 forwards deleted; callers take `mgr->dummies()` — **done, `31c0c8f15`** |
| C2 | pending join / restore stop being re-exported | 14 forwards deleted; callers take `mgr->pending_join()` / `pending_restore()` — **done, `b8b184195`** |
| C3 | MCM leaves `XrrNet()` | 9 binds to a new `XrrMcm()` facade over the existing `sync/xrr_mcm_sync.h` — **done, `2104d2f41`** |
| C4 | the remaining ten off-contract binds find owners | achievement / route / encyclopedia, stats+condition blobs, teleport, info-portion block, the two apply-guards |

C1 and C2 are independent of each other and of C3/C4. C3 is the smallest facade
extraction and proves the pattern before C4 argues about the harder ten.

*C1–C3 landed as described, with three corrections worth carrying into C4.*
**The counts were right but the sets were not always.** C1's sixteen were not the
sixteen names this section lists: `register_player_dummy` / `release_player_dummy`
turned out to do real cross-subsystem work (mirror registry, map marker, wounded
set) and stayed, while the two proxy-spawn-weapon forwards the grep catches went
instead. Confirm membership by reading bodies, not by counting.
**Two of C2's fourteen were not pure forwards.** `set_pending_join` defaulted
`health = 1.f` where `XrrPendingJoin::set` has no default, so one SHOW_START call
site had to pass it explicitly — an arity mismatch that the compiler caught, but
which would have been silent had the struct also defaulted it. C2's other find:
`pending_restore()` already existed, with three forwards layered on top of it.
**C3 broke this section's own check.** Dropping the now-redundant `Mcm` prefix
from the nine Lua names means "Lua-visible name and arity unchanged" no longer
held, so it was replaced by a stronger one for a rename: extract the registered
set and the called set separately and prove them identical. C4 should expect to
do the same if it renames anything.

### Mechanical check, per commit

Different from §2b's, and the difference matters: **the byte-identity check does
not apply.** Nothing relocates — call sites change instead, in files that are not
otherwise touched. So:

1. `grep -rn '<each deleted method>' src/` → nothing.
2. The header diff is pure deletion plus, for C1/C2, one accessor added.
3. Every changed call site is `mgr->X(a)` → `mgr->obj().X(a)`; the compiler is the
   arity check, and a review reads the argument lists (the §2b lesson: a
   type-compatible transposition survives the build).
4. For C3/C4: the `.def` table diff shows a facade move, with Lua-visible name and
   arity unchanged. `grep` the new name across `xrRazom/gamedata/scripts/`.
5. MSBuild DX11-AVX exit 0, no warning in an xrRazom file.

### In-game gate, per commit

C1: a peer joins, its proxy spawns, a mirror NPC shoots it, the peer leaves —
the dummy registry is read on every one. C2: a join with a saved character, a
level transition, a rejoin. C3: change an MCM setting on the host and see the peer
take the overlay; then a fresh join, which pushes the whole authority map. C4: one
of each — an achievement, a route, a teleport, a stats blob round trip.

### Behaviour change

None in any of C1–C4. Every one is a visibility or routing-of-declarations change;
no wire format, no gate, no ordering.

### Not in this programme

The peer world-entry machine — it is §3's entry, with its own reasons for waiting
and its shape already described there; C1–C4 do not touch it and do not depend on
it. Nor the seven legitimate subsystem accessors, nor the singleton, nor
`update()`.

---

## 3. Explicitly not doing, and why

- **A sender class or a grown send interface.** Rejected with evidence in
  `xrr_step2_netmanager_decoupling.md` §4.3; that verdict stands. Sender
  *relocation*, which the same doc's §4.4 also rejected, is re-opened as the
  independent programme in §2b — its rejection rested on a review gate and a
  destination criterion this plan does not share.
- **The peer world-entry machine** (`m_pending_auto_rejoin`, `m_boot_in_flight`,
  `m_coop_boot_latch`, `m_fresh_rejoin_in_flight`, `m_pending_world_sync` +
  `m_shroud_on`, `m_join_bulk_received`, `m_join_complete`,
  `m_host_directed_level_change`, `m_deferred_load_level`, the F4 five). It is the
  mirror of step 4 and the right next step — but `handle_load_level`'s three boot
  shapes (`xrr_rpc_join.cpp:427-574`) are the riskiest code in the subsystem, the
  Lua round trip through `OnLoadLevel` / `XrrChangeLevelIssued` (F12) is part of
  it, and there is no test seam. Do it after step 4 has proven the state-object
  pattern in the field, or when a live peer-boot bug forces it. Its shape is
  known: explicit phases (idle / rejoin queued / booting / holding / live) with
  consume points for faction, eco tier and died (F4), and `OnLoadLevel` reduced to
  the shadow sweep with the `ChangeLevel` issue moved to C++.
  *Its manager-side half now has a drawn boundary it did not have when this was
  written.* Splitting `update()` (`1c00f6a97`) put five adjacent named steps —
  `maybe_host_auto_start`, `check_coop_boot_landing`, `replay_deferred_load_level`,
  `fire_pending_join_notices`, `tick_peer_world_entry` — around six of these
  fields, touching almost nothing else; `reset_session_flags` and
  `reset_level_state` hold the rest. That does not touch the reason for waiting,
  which is `handle_load_level` and the Lua round trip, not the flags. But the
  manager-side extraction is now a smaller, visible piece of it than "fourteen
  booleans in a 396-line body" suggested.
- **Reviving ADR-001 Step 1 (the lifecycle table).** Still the only mechanism
  that closes F6 for the ~35 module resets. Deliberately after step 4 and the
  peer machine: both delete manager-field resets that Step 1's design (`D4`,
  `D5`) had to hand-write around, so its job shrinks and its migration map must
  be re-extracted anyway (`xrr_step2_netmanager_decoupling.md` §8).
- **Deduplicating the routing primitives** (F10) — *mostly settled by `6b6cdd18b`,
  and two items closed as refusals rather than as work.* Done: the two `relay_*`
  now call `ready_conns(exclude, include_joining=true)` instead of re-implementing
  it, which is behaviour-preserving precisely *because* it keeps them off the
  `is_ready` filter — so the argument this row wanted first was never needed, and
  giving them that filter remains an open behaviour question, not a dedup.
  `send_rpc_all` forwards to `send_rpc_all_except`.
  **Refused, with reasons, so a later mechanical pass does not re-open them:**
  collapsing `send_rpc_all` *into* `send_rpc_all_except(Invalid)` as this row
  proposed — it has 66 callers to the other's 9, so the common case would spell
  out `k_HSteamNetConnection_Invalid` 66 times to save three lines; and inlining
  the `send_to_host_*` pair into one bool parameter — two lines saved against 66
  call sites made worse. The stats blind spot is untouched and still a
  diagnostics gap.
- **Fixing `XrrPlayerManager::peers()` being host-only** (F11). Real trap,
  documented in two headers; the fix (a `has_active_peers()` rewrite of the
  `sync/xrr_teleport_sync.cpp:79` guard, and a rename or a comment on `peers()`)
  is a one-line rider on the next teleport or player-manager commit.
- **Removing the singleton, an `INetManager`, DI, interfaces for the owned
  sub-objects.** ADR-001 "Explicitly not doing"; nothing here changes that
  verdict. `XrrLink` is a concrete class with one instance, not an interface.
- **Splitting `update()` into per-role tick functions.** It falls out of steps 4
  and 5 (the host settle gate and the link drain leave it) and of the peer
  machine; doing it standalone would be a reorder with no owner for the state it
  reorders.
- **The `OnlineBulkAccumulator` back-reference, the `set_game_loaded` id-space
  migration, `send_load_level`'s PeerDb mutation** (F11, F12). Untidy, no defect;
  each is a rider on the next commit that touches that file for its own reason.

---

## 4. Order, stated once

| Step | Risk | Behaviour change | Depends on | Sitting |
| --- | --- | --- | --- | --- |
| 1 comments | none | none | — | 1 |
| 2 Lua state | low | UB → defined | — | 1 |
| 3 `end_session` guard + eco tier | low | second call no-op; tier reset | 2 | 1 |
| 4 host transition object | medium | F2, F3 fixed | 1–3 | 1, review with the eight-line table |
| 5 `XrrLink` | high (threading, move size) | none intended | 2, ideally 4 | 1 long |
| §2b R1–R11 sender re-filing | low per commit, large in total | none | none | 11 short sittings, any time — **done** |
| §2c C1–C4 stop re-exporting | low; the risk is call-site edits, not moves | none | §2b (textual, in the header) | 4 short sittings — **C1–C3 done, C4 open** |

Steps 1–3 land on this branch. Step 4, step 5 and the §2b programme each get
their own branch, adversarially reviewed against the mechanical checks above
before the user builds and runs the gate. §2b is outside ADR-001 Step 2's scope
and outside this plan's step sequence; it conflicted textually with step 5 only
in the routing-primitive block, which R11 moved to `xrr_net_manager.cpp`.

§2c follows §2b because both edit the same header, not because it depends on the
result. Its risk profile is the inverse of §2b's: nothing relocates, so the
byte-identity check that carried R1–R11 buys nothing, and the verification weight
shifts onto the compiler and a call-site review.
