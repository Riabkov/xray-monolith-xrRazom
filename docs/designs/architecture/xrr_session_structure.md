# Session structure: roles, phases and lifetimes

**Status: in progress; [§6.2](#62-tracks) says which tracks have landed.** This is the structural companion to
[xrr_network_architecture.md](xrr_network_architecture.md). That design says what a message, a
peer-side write and a snapshot *mean* (envelope, authority, convergence). This one says how the code
that carries them is cut: who establishes "which machine am I and what state is the session in",
where a module's state lives and when it dies, and what a function may assume about its caller. It
answers a different complaint: the co-op layer is stable, but it is over-guarded and flag-heavy, and
that makes it hard to read, review and extend.

Every figure below was measured on the tree at `bee90da32` (`develop-mt`); the command or script
behind each one is given, the audit reports are in
[tools/xrr_audit/](../../../tools/xrr_audit/README.md), and paths are relative to
`src/xrGame/xrRazom/` unless stated otherwise.
**†** marks a claim derived from reading code and not seen in-game.

## Contents

- [1. What is wrong, measured](#1-what-is-wrong-measured)
- [2. What the network architecture design covers](#2-what-the-network-architecture-design-covers)
- [3. Candidate patterns](#3-candidate-patterns)
- [4. The proposed structure](#4-the-proposed-structure)
- [5. Four specimens](#5-four-specimens)
- [6. Migration](#6-migration)
- [7. Standing decisions](#7-standing-decisions)
- [8. Rejected](#8-rejected)
- [9. Decisions still open](#9-decisions-still-open)

**In short:** the guards are load-bearing because no entry point says what it has established, so
they cannot simply be deleted. The proposal makes the role a type that only an entry point can
obtain (an engine hook, the tick, the dispatcher, a Lua bind), turns the lifecycle latches into one
phase per role, and has module state declare when it dies. The network design's envelope becomes
the dispatcher's half of that; its other tracks follow, corrected.

## 1. What is wrong, measured

### 1.1 The figures

| What | Figure | How it was counted |
|---|---|---|
| Size | 233 files, 63,240 lines of C++; 116 scripts, 25,038 lines of Lua | `wc -l` over `*/*.cpp */*.h`; over `*.script mod_patches/*.script` |
| Functions that fetch the singleton themselves | 449 `XrrNetManager::get()` sites in 77 files, in about 421 functions | `grep -rn 'XrrNetManager::get()'`; enclosing functions by brace matching |
| Functions that are handed it instead | 274 `XrrNetManager*` parameters in `.cpp` files | signature grep |
| Null tests on the manager | 365 | `grep -rnoP '!\s*mgr\b(?!\s*->)'` |
| Calls on the manager from outside it | 1,506 in 82 files, of which **650 (43 %) ask a role or session question** | member-access parse; `is_host` 425, `is_session_active` 161, `has_active_peers` 40 |
| "Does a level exist" tests | 269 `g_pGameLevel` in 69 files | `grep -rnow g_pGameLevel` |
| Bridge surface | 276 functions; 507 engine call sites in 154 engine files | declarations parsed from `core/xrr_engine_bridge.h`; calls with comments stripped |
| Bridge hooks by where they are guarded | of 153 hooks with engine callers: 100 only in the implementation, 12 on both sides, 4 only in the engine, 37 unguarded bookkeeping | call line and three lines above it against the first eight body lines; 70 read by hand |
| Role idioms open-coded | 63 peer forms and 44 host forms inside xrRazom; four spellings of "this is a peer" on the bridge | idiom grep |
| Inbound handlers | 171 dispatched types; **70 open with a role check**; 26 resolve the sender from the connection, 27 act on a netid from the payload; about 31 relay by hand; 13 open an apply scope in one of 7 shapes; at least 8 answer-to-sender encodings | handler map and body scan to call depth 3 |
| Routing | 15 primitives, 277 call sites, plus 28 direct `XrrRpcDispatcher::send_*` / `broadcast_*` sites in 17 files | call-site regex, definitions excluded |
| Module state | **399 mutable file-scope statics in 79 of 118 `.cpp` files**, 58 function-local statics | comment-stripping scanner with brace tracking |
| Lifecycle seams | at least 17 (session end, two level-teardown phases, `set_game_loaded(false)`, host level change, host save load, peer `LOAD_LEVEL`, peer `SESSION_RESET`, a-life load, disconnect, …) | read from `net/xrr_net_manager.cpp`, `net/xrr_net_level_change.cpp`, `net/xrr_rpc_join.cpp` |
| Reset functions | about 62, in 9 naming forms, run as 93 steps across the seams; 37 calls in `reset_session_modules`, 17 in `clear_level_sync_state`, **14 modules in both** | ordered bodies read in full |
| Frame ticks | 33 module ticks in `run_frame_polls`: by where they can have work, 12 host-only, 12 peer-only, 9 both; **about 69 co-op calls per frame in a solo game**, each returning on its own guard † | ordered body of `XrrNetManager::update`, every writer of every drained queue traced; solo reached it while Lua `actor_on_first_update` raised the live flag with no session test. Since then the polls run only under a host or peer role, so a solo game runs none of them |
| Peer world-entry latches | 10 progression bools give 1,024 combinations; **15 are intended**, about 6 are one-tick transients, 3 are unintended † | every writer and reader traced per boot shape |
| "The peer is in the world" predicates | about 18 distinct ones | §1.2 R3 |
| Lua role tests | 396 lines in 88 of 116 scripts name one of nine session predicates; about 11 scripts decide the role when they install, the rest on every call | `grep -rnE 'XrrIsHost\(|XrrIsClient\(|XrrIsConnected\(|XrrIsHosted\(|XrrWillHost\(|XrrSessionActive|XrrHosting|XrrPeerCount|XrrPeerWorldOrphaned'` |
| Lua scope flags | 15 `_G` flags and about 20 module-local ones used as "inside X" markers | grep and reading |
| Co-op hunks in engine files | 889, of which 139 are longer than 8 lines and 9 are large blocks inside upstream functions | `git diff -U0` against the upstream merge base |

### 1.2 Five causes

**R1. No function can trust its caller.** A sync function is a free function that the engine, the
frame tick, the dispatcher and Lua can each reach, so each one starts from nothing: fetch the
singleton, test it for null, test the role, test the session, test the level. The same test then
repeats down the call chain. `xrr_on_actor_item_drop` (`net/xrr_item_intent_send.cpp`) tests
manager, session and role, and every `send_inv_item_*` it calls tests the same three again through
`xrr_inv_send_ready`. The tick shows it from the other side: `XrrNetManager::update` routes nothing
by role, so all 33 module ticks run on every machine, including a solo game, and each returns on its
own guard. No guard is wrong where it stands; the caller simply never says what it has already
established.

**R2. The role is a boolean asked at runtime, under a vocabulary that disagrees with itself.**
- `xrr_is_host()` (`mirror/xrr_mirror_registry.cpp`) is `!mgr || mgr->is_host()`: true before the
  manager exists, false in a solo game once it does. Lua's `XrrIsHost()` (`xrr_core.script`) is true
  in a solo game.
- "This is a peer" is `xrr_is_peer_session()`, `xrr_zone_state_is_remote()` (the same body),
  `xrr_is_mirror_heli(id)` (the same test, ignoring its id), and the open-coded
  `xrr_session_active() && !xrr_is_host()` in engine files.
- "Another player's body" has three definitions with three lifetimes: dummy-registry membership
  (`xrr_is_player_dummy`, false once the session ends), `a != g_actor` (`xrr_is_remote_actor`), and
  the avatar class id (true until the object dies).
- In Lua, `XrrIsHosted()` and `XrrHosting` mean the same thing, "in a session" is spelled three
  ways, and `is_peer()` / `in_session()` exist as file-local copies in two spellings each.
- Host code and peer code share files and functions. `sync/xrr_npc_lock.cpp` keeps host state
  (`s_locks`, `s_host_npc_flags`) and peer state (`s_pending_lock_npc_id`, `s_peer_npc_flags`) side
  by side with the role in the variable name, and functions such as `xrr_trade_acquire_lock` are two
  functions joined by `if (mgr->is_host())`.

**R3. The lifecycle phase is implicit.** A peer's entry into a world is ten booleans spread over
`XrrWorldEntry` and `XrrNetManager`, armed and cleared by hand on each path of `handle_load_level`
(`net/xrr_rpc_join.cpp`).
- They are one progression written three times: `m_boot_in_flight` equals
  `m_pending_world_sync && !m_game_loaded` in every state that lasts longer than a tick; on the host
  `XrrHostTransition::m_in_flight` equals `m_post_transition` in every reachable state.
- About 18 predicates answer "is the peer in the world", and one intent is asked four ways: a
  rename tests `is_join_complete()` on the peer and `is_ready(netid)` on the host, goodwill tests
  `m_game_loaded && g_pGameLevel && m_live_sent`, level music tests `peer_live_sent()`, the scripted
  `kill_actor` tests `JoinSettling()`. Those are four different moments of one join.
- `m_game_loaded` had three writers with three meanings: Lua's first-update callback, a raw write
  in `on_host_level_change`, and a `false` that `end_session` reaches through a Lua callback in the
  middle of its own teardown. It now has one meaning, the local actor's binder has run its first
  update in this world, with a clear in `XrrNetManager::end_objects` and no write at a host save load
  (track I step 2 in [xrr_network_architecture.md](xrr_network_architecture.md)) †; the early clears
  and the session-end clear remain.

**R4. State does not say how long it lives.** 399 statics are reset by hand-kept lists at 17 seams,
and the lists have drifted:
- 14 modules are in both the level list and the session list, because level state must also die
  with the session and only the second listing says so; physics and corpse state is reset twice in
  one host transition under two names, one of which also resets telekinesis and one of which does
  not.
- `s_pending_parts_resync` (`net/xrr_item_intent_send.cpp`) is reset at no seam, and its own clear
  is unreachable from its only caller †. `m_ai_broadcast` is reset at session end only through the
  Lua detour above. `g_peer_disguise_suspicion` is never reset.
- Only four of about 62 reset functions say in their name which lifetime they end.
- About twenty queues wait for "the thing to exist" with their own clocks
  ([known-debt.md](../../known-debt.md#deferred-queues-with-their-own-clocks)).

**R5. A message's handling is written by hand in its handler.** Direction, sender, relay, echo
guard, answer and staleness are each decided per handler (the figures are in §1.1). For
`QUEST_ACCEPT`, `QUEST_LIST_REQUEST`, the stash deploy and the ranking request the only direction
check is a line of Lua (`xrr_patch_quests.script`, `xrr_net_server.script`, `xrr_patch_pda.script`).
This is flaw F1 of the network architecture design, and that design's envelope is its fix; it is
listed here because the same handlers are where R1 and R2 are densest.

### 1.3 The current structure in diagrams

**Dependencies.** Every folder reaches the singleton directly, and `net/` and `sync/` include each
other freely. There are no header include cycles, and no header includes `net/xrr_net_manager.h`.

```mermaid
flowchart LR
    ENG["Engine files<br/>154 files, 507 calls"]
    BR["core/xrr_engine_bridge.h<br/>276 free functions"]
    LUA["Lua<br/>116 scripts"]
    BIND["net/xrr_net_script.cpp<br/>7 accessors"]
    MGR(["XrrNetManager::get()<br/>449 sites, nullable"])
    NET["net/<br/>49 files"]
    SYNC["sync/<br/>129 files"]
    PLAYER["player/<br/>22 files"]
    MIRROR["mirror/<br/>11 files"]
    AI["ai/<br/>3 files"]

    ENG --> BR
    LUA --> BIND --> MGR
    BR -->|"45 functions defined in<br/>mirror/xrr_mirror_registry.cpp"| MIRROR
    BR --> SYNC
    BR --> NET
    NET -->|"539 calls"| MGR
    SYNC -->|"768 calls"| MGR
    PLAYER -->|"101 calls"| MGR
    MIRROR -->|"69 calls"| MGR
    AI -->|"15 calls"| MGR
    NET <-->|"200 and 112 includes"| SYNC
```

**One engine hook, as it runs today.** A peer drops an item. Three questions are asked three times
before a byte is written.

```mermaid
sequenceDiagram
    participant E as Engine (inventory drop)
    participant H as xrr_on_actor_item_drop
    participant S as send_inv_item_remove
    participant G as xrr_inv_send_ready
    participant M as XrrNetManager
    participant L as XrrLink

    E->>H: item
    H->>M: get()
    Note over H: manager null? session active? host?
    H->>S: mgr, item id
    S->>G: mgr
    Note over G: manager null? session active? host?
    G-->>S: ready
    S->>M: send_to_host_reliable
    M->>L: send_to_host
    Note over L: connected?
```

**One frame in a solo game.** †

```mermaid
flowchart TD
    A["CLevel::OnFrame"] --> B["xrr_tick: manager exists"]
    B --> C["update(L, true): no session test<br/>(the solo ESC menu: xrr_menu_tick, update(L, false))"]
    C --> D["service_session: service_session_lifecycle,<br/>pull_inbound_messages, dispatch_pending_join"]
    D --> D2["tick_world: maybe_host_auto_start"]
    D2 --> E{"level frame && m_game_loaded && xrr_world_ready()"}
    E -->|"true in solo"| F["3 replay steps, restore tick, PEER_LIVE test,<br/>dispatch_pending, 6 mirror drains, vehicle, mounted gun"]
    F --> G["run_frame_polls: 30 module ticks,<br/>each returns on its own guard"]
    G --> H["6 role steps, PDA, squad, connection health"]
    H --> I["about 69 calls, no co-op work"]
```

**Reset seams.** Each box on the right is a hand-kept list.

```mermaid
flowchart LR
    SE["end_session"]
    L1["reset_level_state"]
    L2["on_level_objects_removed"]
    GLF["set_game_loaded(false)<br/>6 resets"]
    HLC["on_host_level_change"]
    HSL["xrr_level_on_host_save_load"]
    LL["peer: handle_load_level"]
    SR["peer: handle_session_reset"]

    RSM["reset_session_modules<br/>37 calls"]
    CLS["clear_level_sync_state<br/>17 calls"]
    TAIL["reset_session_flags, reset_owned_subsystems,<br/>unordered tail of 5"]
    DIRECT["direct broadcaster resets,<br/>raw m_game_loaded = false"]
    L2L["7 calls"]

    SE --> RSM
    SE --> TAIL
    SE -->|"Lua OnSessionEnd,<br/>mid-teardown"| GLF
    L1 --> CLS
    L2 --> L2L
    HLC --> L1
    HLC --> DIRECT
    HSL --> L1
    HSL --> DIRECT
    LL --> L1
    LL --> GLF
    SR --> L1
    SR -->|"next frame"| SE
    CLS -. "14 modules appear in both" .- RSM
    DIRECT -. "physics and corpse reset twice" .- CLS
```

**A peer's entry into a world, as the latches implement it.** † The states are not named in the
code; each is a vector of the ten booleans. Two edges lead to states nothing intended.

```mermaid
stateDiagram-v2
    [*] --> MenuIdle
    MenuIdle --> Connecting: connect, join_host
    Connecting --> FactionScreen: SHOW_START
    Connecting --> BootAccepted: LOAD_LEVEL for a known nickname
    FactionScreen --> BootAccepted: LOAD_LEVEL after PEER_CHARACTER_SELECT
    BootAccepted --> AwaitCut: StartGame
    RejoinQueued --> AwaitCut: menu consumes the auto-rejoin
    ChangeLevelIssued --> AwaitCut: engine change_level
    AwaitCut --> BootHold: rows assembled, or none expected
    AwaitCut --> MenuIdle: boot abort, boot latch left set
    AwaitCut --> BootAccepted: superseded by a newer LOAD_LEVEL
    BootHold --> WorldStep: WORLD_CREATE and SNAPSHOT_END held
    BootHold --> MenuIdle: boot abort, boot latch left set
    WorldStep --> HoldLive: first update, set_game_loaded true
    HoldLive --> HoldPreComplete: JOIN_PRE_COMPLETE
    HoldPreComplete --> HoldBulk: JOIN_BULK_COMPLETE
    HoldBulk --> Live: mirror queues drained
    Live --> RejoinQueued: LOAD_LEVEL, same level or save load
    Live --> ChangeLevelIssued: LOAD_LEVEL, cross level
    Live --> LiveUnjoined: LOAD_LEVEL, ChangeLevel refused
    HoldLive --> ChangeLevelIssued: replayed deferred LOAD_LEVEL
    Live --> MenuIdle: session end
    LiveUnjoined --> MenuIdle: disconnect
```

**The inbound path.** A message can be dropped, held or reordered at seven places before a handler
sees it, and three owners replay held messages by three rules.

```mermaid
flowchart TD
    PULL["pull_inbound_messages<br/>main thread"] -->|"HELLO, HELLO_MODS_DIFF"| INL["handled inline, never queued"]
    PULL --> Q[("m_queue")]
    Q --> DPJ["dispatch_pending_join<br/>join-flow rows, before the world is live"]
    DPJ -->|"other rows"| Q
    Q -->|"boot: WORLD_ROWS"| CUT["take_boot_cut<br/>straight to worldrows::peer_handle"]
    Q --> DP["dispatch_pending<br/>world live, 4 ms budget"]
    DEF[("m_deferred")] --> DP
    DP -->|"over budget"| DEF
    DP -->|"watermark"| DROP["dropped"]
    DP -->|"newest PLAYER_STATE, JOIN_PRE_COMPLETE<br/>ahead of the older backlog"| D1
    DPJ --> D1["dispatch_one"]
    DP --> D1
    D1 --> PG{"dispatch_typed pre-gates"}
    PG -->|"peer, no actor yet"| HAS[("held actor state<br/>XrrWorldEntry")]
    PG -->|"peer, boot in flight"| DLL[("deferred LOAD_LEVEL<br/>XrrWorldEntry")]
    PG -->|"host, settling"| DCR[("deferred CLIENT_READY<br/>XrrHostTransition")]
    PG --> SW["ITEM_INTENT op switch, six domain switches,<br/>residual switch"]
    SW --> HND["handler:<br/>role, sender, relay, scope, answer, staleness"]
    HAS -->|"set_game_loaded true"| D1
    DLL -->|"world live"| D1
    DCR -->|"settled"| D1
    SW -->|"NPC_EDGE_BATCH inner types"| HND
```

### 1.4 Defects the audit derived

None of these was seen in play; each follows from the code as read and needs a scripted
reproduction before it is fixed. They are listed because most are produced by the causes above.

| # | Suspected defect † | Where | Cause |
|---|---|---|---|
| 1 | `PLAYER_DIED` is relayed unreliably, so with three players one lost packet leaves a dead player standing | `handle_player_died`, `net/xrr_rpc_player_sync.cpp` | R5 (Stage 0 of the semantics design, still owed) |
| 2 | `PEER_NPC_KILLED` credits the host's actor when the killer's avatar is missing | `host_npc_killed`, `net/xrr_rpc_alife.cpp` | R5 (Stage 0, still owed) |
| 3 | A refused `ChangeLevel` leaves the peer in a live world with its join flags, level caches and pending restore already cleared. If the `LOAD_LEVEL` came from a host transition, the host has cleared the peer's ready and live marks and no `CLIENT_READY` follows, so every later host transition and save load is refused until that peer disconnects. The trigger is narrow: `xrr_change_level` returns true unless `ChangeLevel` throws. `tests/refused_change_level.lua` sends a direct `SendLoadLevel` and does not reach it | `handle_load_level`; `xrr_level_any_peer_in_flight` | R3: the teardown runs before the branch is chosen |
| 4 | A boot that aborts in the await-cut step or the boot hold leaves `m_coop_boot_latch` set through `end_session`; the next game whose first live tick is on `fake_start` is taken for a lost co-op boot and disconnected once | `boot_abort`, `XrrWorldEntry::reset`, `check_coop_boot_landing` | R3 |
| 5 | The pre-game branch arms five latches before `try_start_game`, which has three silent returns and no rollback; the peer would sit at the menu muted with input locked. Whether the returns are reachable was not settled | `handle_load_level` | R3 |
| 6 | `m_game_loaded` can stay raised at the menu after a late first update (the code's own comments say so); a `LOAD_LEVEL` handled there takes the `ChangeLevel` branch. Closed in the code, not run: `XrrNetManager::end_objects` drops the flag at the end of every teardown, ahead of the menu | `dispatch_typed`, `XrrNetManager::update`, `XrrNetManager::end_objects` | R3 |
| 7 | `s_pending_parts_resync` entries queued just before a session ends fire on the next session's first tick with ids from the old world | `xrr_tick_pending_parts_resync` | R4 |
| 8 | `m_ai_broadcast` keeps its state across a session end when the Lua `OnSessionEnd` chain does not run | `end_session`, `xrr_session_cleanup` | R4 |
| 9 | `g_peer_disguise_suspicion` keeps its last value into a solo game and the next session | `sync/xrr_disguise_sync.cpp` | R4 |
| 10 | `_G.xrr_completing_task_id` stays set when the vanilla task callback throws on the unprotected path; `_capturing` in the peer's arena-teleport patch stays a table after a throw and collects every later `alife_create`. Both halves are fixed: the no-reward branch of `task_callback` runs under `pcall` and clears the flag, and `_capturing` is cleared on both paths; `task_callback_throw` and `arena_capture_throw` (`base_pass`) force the throw | `task_callback`, `xrr_patch_quests.script`; `xrr_patch_client.script` | Lua scope flags written by hand |
| 11 | `PEER_CHARACTER_SELECT` acted on a netid from the payload. It and every other up handler that acts on a payload sender now check it with `xrr_sent_by` † | `handle_peer_character_select` | R5 |
| 12 | Three monster functions replaced vanilla's `Actor()` targeting with `xrr_pick_player_target` and are not in the divergence table's row R6; solo equivalence was not proven | `CPolterFlame::update_schedule`, `CPolterTele::update_schedule`, the bloodsucker vampire `check_start_conditions` | engine boundary |

Doc corrections found on the way are in [§2.3](#23-corrections-owed-to-other-docs).

## 2. What the network architecture design covers

### 2.1 Coverage of the structural complaint

[xrr_network_architecture.md](xrr_network_architecture.md) targets correctness gaps. Read against
the figures of §1.1:

| Complaint | That design | Where it says so |
|---|---|---|
| 449 `get()` sites, 365 null tests | not addressed | not mentioned |
| Role and session preambles | the handler subset only (the `dir` gate, E1); ticks, hooks and seams keep theirs | §2 E1 |
| 269 `g_pGameLevel` tests | not addressed | — |
| 10 world-entry latches, the dispatcher holds | explicitly unchanged | §4.3 "Stays as the dispatcher's own holds" |
| About 18 in-world predicates | not addressed | — |
| 399 statics, 17 seams, the tick and reset lists | not addressed | — |
| Lua role tests and `_G` scope flags | not addressed; A6 leaves the two Lua-only apply flags | §3.2 A6 "Does not close" |
| About twenty hand-clocked queues | partly: the queues that wait for a record in transit | §4.2 C3, §4.3 |
| Per-handler direction, sender, relay, scope | addressed (E1, E2, A6) | §2, §3.2 |

That design first proposed three pieces of always-on state: a periodic digest (F.2), a
pending-request table (E) and a per-peer frame epoch (H.1). All three are withdrawn there: drift is
fixed at its two proven causes, the host's change to the world answers an intent, and the epoch is
an echo in two messages.

### 2.2 Corrections owed to that design

Each was checked against the tree; ✓ marks the ones read twice, by an audit and again by hand.
All eleven are now folded into that design; the line after each arrow says what it became.

1. **C3's "one park owned by the row" misclassifies the queues it folds.** ✓ Seven of the fourteen
   rows in §4.3's first table wait for the online *object*, not for a record in transit:
   `xrr_queue_client_flags` returns unless the record already exists
   (`sync/xrr_item_facts_peer.cpp`), the role-spot park tests `Level().Objects.net_Find`
   (`sync/xrr_pda_role.cpp`), and so does the zone-state park. The pin and the bone attach have no
   field on the record. Only the stash park waits for the record.
   → C3 and §4.3 there sort the queues into eight that wait for a record or an id claim (two of
   them row parks) and eight that wait for the object.
2. **The per-peer frame epoch (E5 amended) breaks the one-packet fan-out.** ✓
   `XrrRpcDispatcher::broadcast_reliable` builds one packet for every recipient, and a `RAW_*`
   relay forwards bytes unchanged; a host-stamped per-peer epoch makes both per-recipient, and
   under `PACKED` it recompresses per recipient.
   → The frame field is rejected there; the epoch is an echo on the two peer-to-host rows that
   need it.
3. **H.1's "watermark deleted, boot cut unchanged" does not hold.** ✓
   `XrrRpcDispatcher::requeue_superseded_boot` writes `s_drop_all_seq`, and `peek_boot_message` and
   `take_boot_cut` filter on `is_dropped_by_watermark`.
   → Track H keeps the watermark and the report discard: the epoch is an echo.
4. **A6 has no goodwill re-share to delete.** ✓ The fan-out is `share_with_peers`, run from the
   write hook `xrr_on_community_goodwill_written` for every shared write on the host's actor,
   host-originated ones included; peers receive `RELATION_SYNC`, not a relay. A `HANDLER` row
   deletes no handler code by definition.
   → The fan-out is described as the write hook, and A6 says its template closes no gap.
5. **§3.1 and A2 disagree on `ITEM_INTENT`.** §3.1 lists add / remove / mutate as upward facts;
   A2 makes every `ITEM_INTENT` an answered, pessimistic intent, which overturns the standing
   decision in [item_sync.md](../../guides/item_sync.md) that those three are a peer's report on its
   own inventory. "Round trips are judged fine in play" cannot have been judged for operations that
   are optimistic today.
   → Settled. Add / remove / mutate stay upward facts. Take, give and drop are intents, routed:
   the peer moves nothing, and the host's fact is the answer and reaches the sender. A put and a
   sell stay local-first with a put-back on refusal: the `REMOVE` behind them is deleted, and
   every refusal arm answers with `xrr_restate_item_to_sender`.
6. **A4's premise fails for `_G.alife_create`.** The peer replacement forwards the sleeping-bag
   deploy and returns a stub id that `item_tent` dereferences, and the arena teleport re-wraps it;
   it does more than restate the engine gate.
   → Folded into A4.
7. **A5's inventory is incomplete.** An acting-player Lua global already exists
   (`_G.xrr_quest_accept_conn`, read in six files), and ten mod-patch sites call
   `XrrPlayerIdentityCall` per verb. `call_with_player_identity` swaps `db.actor` for the whole
   call, so callbacks fired inside the three entries do not "run unswapped".
   → Folded into A5.
8. **One `xrr_snapshot_emit(peer)` cannot be "what the join calls"** without moving domains across
   the Phase A / Phase B boundary of `XrrPlayerManager::sync_join_all`, and the actor snapshot rides
   `WORLD_CREATE`.
   → There is no emitter list: C1 there keeps the join's four points, and the whole join bundle
   is already re-sent at every level transition.
9. **Track order.** The observed gap that puts D first (a mirror stalling after a load) maps to no
   D gate; the nearest guide entry is the weapon-arm timeout, which C3 keeps. F's first commit
   (tasks) is blocked on open question 3. H.1 deletes the pending table's `LOAD_LEVEL` clear, which
   E builds, and the graph has no E–H edge.
   → The order is decided there, by step rather than by whole track. E no longer leans on H: it
   builds no pending table.
10. **Stale references and counts.** §4.3 and §8 cite stages 11, 12, 14 and 16, which §6 no longer
    has. The routing primitives are 15, not "about fourteen", and `send_rpc_to_unreliable` does not
    exist (`send_rpc_to_conn_unreliable` does). The direct dispatcher sends are 28 in 17 files.
    `sent_by` checks 5 messages. The echo guards come in 7 shapes, not 3 idioms. The
    semantics design's "about 120 rows and 100 patch files" is 68 replacements plus 8 callback
    unregistrations in `xrr_patch_client.apply()` and 86 patch files. §4.3 omits queues that
    [known-debt.md](../../known-debt.md) lists (the heli `s_pending`, `s_pending_blobs`, the TTL
    maps, `s_gear_inflight`) and files `m_pending_shots` and `m_deferred_equipped` under the wrong
    owner.
    → Recounted and renamed there.
11. **Stage 0 has not landed** (defects 1 and 2 of §1.4).
    → It landed with T0, except its three-instance run.

### 2.3 Corrections owed to other docs

- [code_architecture.md](../../guides/code_architecture.md): `xrr_player_sync_send_full` no longer
  bypasses the RPC stats; "`game_live` is never recomputed" (it is, once, after
  `replay_deferred_load_level`); "every lifecycle latch is host-only or peer-only"
  (`m_host_auto_attempted`, `m_notice_sent` and `m_game_loaded` are not); "a new `game_live` step
  must also test `pending_world_sync()`" is overstated, since the dispatch, the mirror drains, the
  restore tick and `PEER_LIVE` must run behind the load screen; the inbound stage list omits the
  `CLIENT_READY` report-discard gate; the comment on `clear_level_sync_state` says it leaves
  broadcast state to the caller, and it resets physics and corpse.
- [world_sync_objects.md](../../guides/world_sync_objects.md) and
  [item_sync.md](../../guides/item_sync.md): a pickup's `ITEM_MOVE` does wait for a pending creation
  row on the peer (`apply_item_move` returns `InFlight`).
- [known-debt.md](../../known-debt.md): the fourteen world-entry bools are not independent.
- [session_lifecycle.md](../../guides/session_lifecycle.md): the refused-`ChangeLevel` rollback
  lists what is cleared and omits what is not restored; the boot-latch text omits the aborted boot.
- [networking.md](../../engine/networking.md): handlers do nest (`NPC_EDGE_BATCH`, the three
  replays), and this frame's `PLAYER_STATE` and `JOIN_PRE_COMPLETE` run ahead of the older backlog.
- `player/xrr_player_manager.h`: "live" is not "past the load screen"; `PEER_LIVE` is sent under the
  hold. Two comments say `is_host()` is true in solo (`xrr_broadcast_monster_ability_effect`,
  `xrr_send_monster_control_edge`); it is false.

## 3. Candidate patterns

### 3.1 Why deleting guards is not the fix

A call-graph analysis over all of xrRazom asked, for every guard, whether each caller had already
established the fact being tested.

| | `sync/` | `net/`, `player/`, `mirror/`, `ai/`, `core/` |
|---|---|---|
| Functions | 1,348 | 1,427 |
| Functions with a guard | 409 | 247 |
| Guard conditions | 568 (128 distinct first-condition spellings) | 366 |
| Reached only from engine hooks | 112 | 63 |
| Reached only from the dispatcher | 103 | 73 |
| Reached only from the tick | 38 | 39 |
| Reached only from Lua binds | 26 | 31 |
| Reached from several | 127 | 36 |
| Two roles joined by a branch | 38 | about 69 |

In `sync/`, 733 preamble checks were classified: **about 38 % are provably redundant today** (a
caller tested the same fact, or `is_host()` already implies `is_session_active()`). The other 62 %
are load-bearing for one reason: the entry point establishes nothing.
- All 91 engine-called `sync/` functions have no caller-proven fact; 128 of their 132 engine call
  sites are ungated.
- `dispatch_typed` filters no message by direction, so a handler's role test is the only one.
- `run_frame_polls` routes nothing by role and runs in solo.
- A Lua bind forwards without a test: 161 of 176 binds in `net/xrr_net_script.cpp` carry none.

Where the entry does establish a fact, the interior tests are already dead: every null test under
the dispatcher (71 in `sync/`, 57 elsewhere) and under the tick, and `g_pGameLevel` under
`run_frame_polls` and in the handlers of messages that are only dispatched in a live world. 284
call edges re-test what the caller tested, up to five levels deep on one test
(`xrr_handle_item_remove` → `refresh_if_container` → `xrr_classify_holder` → `xrr_live_object` →
`xrr_server_entity_lost`, each testing `g_pGameLevel`).

So the over-guarding is a property of the entry points, not of the functions that carry the guards.
A pattern is worth adopting only if it makes each kind of entry establish the facts once.

### 3.2 The candidates

**A. Boundary guards by convention.** Keep the singleton pointer, the statics, the latches and the
lists. Add two predicates for "hosting" and "peering", state the rule "an entry point tests, an
interior function does not", delete the guards the analysis proved redundant, and assert the latch
invariants.

**B. Role contexts, explicit phases, declared lifetimes.** The role becomes a type that only an
entry point can obtain and that interior functions take as a parameter. The lifecycle becomes one
phase value per role with one writer. Module state says at its declaration when it dies. Module
state stays in the module.

**C. Role-owned session objects.** A host session object and a peer session object own all the
state of their role, modules become their members, and a reset is a destruction. This is the
textbook ownership tree.

| | A. Convention | B. Contexts, phases, lifetimes | C. Session objects |
|---|---|---|---|
| Interior guards (R1) | deleted where proven, by review | cannot be written: the parameter type is the proof | cannot be written |
| Entry tests | one predicate call per entry | one accessor call per entry | one accessor call per entry |
| Two-role functions (R2) | stay | split; the signature forces it | split |
| Role vocabulary (R2) | one, by convention | one, plus the type | one, plus the type |
| Latches (R3) | stay, with asserted invariants | six become one phase per role | same as B |
| Statics and reset lists (R4) | stay | stay in the module, lifetime declared | move into two role objects; lists disappear |
| What stops regrowth | review | the compiler, for roles; one writer, for phases | the compiler |
| Hot paths | unchanged | one accessor call per entry, reading what the guard reads today (a flag, and the link state for a peer); no virtual call | unchanged |
| Standing decisions amended | none | "`update()` and `end_session()` are a cross-cut" (§7) | that one, "modules hold their own state", and the manager's pointer-stability contract |
| Risk particular to this tree | none | reset behaviour of moved state | every module rewritten at once; Lua holds raw pointers into the manager; a central header whose layout changes on every module edit, which is the documented stale-object hazard |
| Migration unit | one function | one module | the whole layer |

Sub-choices inside B, each with its alternatives:

| Question | Chosen | Alternatives |
|---|---|---|
| What the role type is | a context struct: no behaviour, only references to what that role owns | a facade with forwarding methods (the standing decision "never re-export member by member" refuses it); an abstract interface (refused: one implementation, virtual calls) |
| How a phase is held | an enum with one transition function that logs and checks the edge | state classes with virtual `on_event` (refused, as above); keep the bools and assert invariants (the fallback: fixes nothing, documents the encoding) |
| How direction is enforced | the dispatch switches cut by direction, with a typed context each | a `dir` gate in the dispatcher with handlers unchanged (the network design's B.1; handlers keep fetching the manager); a handler table generated from the message table (refused: a registration map) |
| How a lifetime is declared | a wrapper type at the declaration, for state a plain clear resets (§4.9) | one state table in the manner of the message table (the fallback); scope objects (candidate C) |
| When Lua decides the role | at install for the peer, in one shared wrapper for the host | on every call, with one vocabulary (the minimum) |

### 3.3 Recommendation

**B.** A is the cheapest and leaves three of the five causes in place; its one rule is the kind the
tree already has and has not kept (the passed-in-manager convention holds in `sync/` only where a
parameter makes it visible: of 138 functions that take the manager, 12 test it for null and all 12
tests are dead). C is B with the state moved, and the move is the part this tree punishes. The four
specimens of §5 decide between A and B: A shortens two of them and leaves the other two untouched.

## 4. The proposed structure

Rules are numbered S1–S9. Each says what enforces it and what it leaves alone.

### 4.1 S1: one vocabulary for "which machine"

A process is in exactly one of three situations, and the peer's world has one more fact with a
longer life.

| Situation | Meaning | C++ inside xrRazom | Bridge, for engine files | Lua |
|---|---|---|---|---|
| Solo | no session | both accessors null | `!xrr_session_active()` | `not XrrSessionActive` |
| Hosting | this process hosts a session, with or without peers | `xrr_host()` | `xrr_is_host_session()` | `XrrHosting` |
| Peering | this process is a peer in a session | `xrr_peer()` | `xrr_is_peer_session()` | `XrrPeering` (folds in the next row) |
| Peer world | the level's creatures are the host's; true from the a-life load of a peer boot until the level's objects are gone, so it outlives the session | — | `xrr_peer_world()`, `xrr_peer_world_live(e)` | `XrrPeering` |

The bridge keeps the names engine files already use, so the engine diff is the 21 sites of the
three predicates that go.

One exception to "exactly one": a peer whose host dropped is no longer in a session, and its world
keeps ticking until its own disconnect lands. In those frames the C++ side is solo with the
peer-world flag still set, and Lua reads `XrrPeering` and `not XrrSessionActive` together:
`XrrPeering` is `XrrNetManager::is_peering`, `(is_session_active() && !is_host()) ||
xrr_peer_world()`, which `sync_lua_session_flags` writes with `XrrOwnsWorld` as its negation.
`XrrIsConnected()` and `XrrWillHost()` stay functions: the first is the link (false the moment it
drops), the second an install-time intent with no global counterpart.

What goes, and what kind of change each removal is:

| Today | Becomes | Kind |
|---|---|---|
| `xrr_zone_state_is_remote()`, `xrr_is_mirror_heli(id)`, `xrr_inv_send_ready(mgr)`, the open-coded `xrr_session_active() && !xrr_is_host()` | `xrr_is_peer_session()` / `xrr_peer()` | identical bodies: neutral |
| `mgr && is_host() && is_session_active()` (27 conditions in `sync/`, 11 functions elsewhere), the three `host_session()` copies | `xrr_host()` | the session term is implied: neutral |
| `xrr_is_host()` | `xrr_is_host_session()` | differs only while no manager exists. Its six engine sites each guard a send whose hook tests the manager itself, so the difference is unobservable; inside xrRazom each of its seven sites is checked on its own. A new name, so no caller changes meaning silently |
| `!mgr \|\| mgr->is_host()` as an early return (34 functions in `sync/`, 10 elsewhere) | per site | **not neutral**: it lets the function run in solo as well as on a peer. Each site is read to decide whether solo work was meant |
| Later, and optional: the 13 helicopter sites, which un-gate at session end while a creature un-gates when its object dies | `xrr_peer_world()` | **not neutral**: the object-lifetime flag stays true through the orphan window. Its own commit, with the helicopter gates run in-game |
| Lua `XrrIsHosted()` | `XrrHosting` | identical |
| Lua `XrrIsHost()` (true in solo: "this machine runs the world") | `XrrOwnsWorld` | rename; the old name misleads |
| Lua `XrrIsClient()`, the file-local `is_peer()` / `on_peer()` copies | `XrrPeering` (in a session and not the host, or the peer world) | one of the two spellings changes in the orphan window; unified on the wider one |
| Lua `XrrIsHosted() or XrrIsConnected()` (25 sites), `in_session()` copies | `XrrSessionActive` | identical outside the orphan window |
| Lua `XrrIsConnected()`, `XrrWillHost()` | stay functions | `XrrIsConnected()` is the link, not the role; `XrrWillHost()` is an install-time intent |

The Lua predicates are part of the shipped mod API ([lua_api.md](../../guides/lua_api.md)), so each
removed name stays for one release as a deprecated alias.

The three definitions of "another player's body" stay three, because they have three lifetimes; the
bridge comment on each says which to use when.

Enforced by: the accessors are the only functions that read the role; the bridge header carries one
predicate per row of the first table.

### 4.2 S2: the role is a type, and an entry point establishes it once

```cpp
// core/xrr_roles.h: includes nothing of the manager
struct XrrHost;                 // proof that this process hosts a session
struct XrrPeer;                 // proof that this process is a peer in a session
XrrHost* xrr_host();            // null unless hosting
XrrPeer* xrr_peer();            // null unless peering
```

`XrrHost` and `XrrPeer` are context structs: references to the objects that role uses
(`XrrNetManager` for routing; the player table, the host transition and the broadcasters on one
side; the world entry, the mirror registry and the pending restore on the other) and nothing else.
They have no methods to forward and no state of their own. The manager holds one of each for the
life of the process; the accessor is what depends on the role. Nothing is constructed or destroyed
at a session edge, so every pointer that is valid today stays valid.

The manager can still be absent: before Lua first reaches it (the settings hooks fire during the
`user.ltx` replay, and the constructor needs that replay to have run) and after
`xrr_net_global_shutdown`. That null moves into the accessors and is tested nowhere else.

There are four kinds of entry, and each establishes the role in one line:

| Entry | Who establishes the role | Shape |
|---|---|---|
| Engine hook | the bridge function | `if (XrrPeer* p = xrr_peer()) peer_item_dropped(*p, item);` |
| Frame tick | `XrrNetManager::update` (§4.8) | calls the host list with `XrrHost&` or the peer list with `XrrPeer&` |
| Inbound message | the dispatcher (§4.5) | hands the handler an `XrrUp&` or an `XrrDown&` |
| Lua bind | the bind | as an engine hook |

Every other function takes `XrrHost&` or `XrrPeer&` and neither fetches the manager nor tests a
role, a session or a null. A function that takes one cannot be reached without the entry test, so
its guard cannot be missing and cannot be duplicated. Role-less process code (settings, the PeerDb
sidecar at save, the menu tick) keeps `XrrNetManager::get()` and its null test; it is the only code
that does.

World liveness needs no second type. The live part of each tick list (§4.8) and the handlers of
messages that are not join-flow run only in a live world, so their interiors need no test; a join-flow handler, and a hook
that can fire without a level (a-life save and load, the level start), keeps its own `g_pGameLevel`
test, which is then the only one on its path. The few readers of `is_game_loaded()` keep theirs:
that flag can change inside a dispatch batch.

**What a context proves, and for how long.** A context proves the role at the moment the entry
tested it, and the rule above is sound only if the role cannot change while a context is held. It
cannot †:
- `m_is_host` is written in two places, `enter_session` and `reset_session_flags`.
- `end_session` runs from the top of `update()` (`service_session_lifecycle`, before any role
  work) and from main-menu UI handlers through the `EndSession` bind (`xrr_menu.script`,
  `xrr_ui_peer_faction.script`). Everything else asks with `request_session_reset()`, which waits
  for the next `update()`.
- A session starts from `update()` ahead of any role work (the Steam join in `service_session`,
  `maybe_host_auto_start` at the top of `tick_world`) or from the menu's connect binds; no context
  is held there.

So no hook, tick, handler or in-game bind ends a session under a caller that holds a context. The
invariant is to be checked on `end_session`: the tick lists and `dispatch_one` count their depth,
and `end_session` logs an error when the count is not zero. The check is not built yet †. Two things the invariant
does not cover, and neither is new: a peer's link can drop on the poll thread at any moment, as it
can today one line after a guard, and the send primitives already return on a dead link; and the
role objects live as long as the process, so a context never dangles. The dispatcher asks the
accessors for every message, so the rest of a batch is dropped, with one log line, if neither
answers.

Enforced by: the compiler, for who may call what; `end_session`'s depth check, for the invariant.
Leaves alone: what each function does once it has its context.

### 4.3 S3: one function, one role

A function runs on the host, on a peer, or on any machine; it never branches on the role inside.
About 107 functions do today. Each becomes two, and the entry point picks one:

```cpp
bool xrr_trade_acquire_lock(u16 npc_id)
{
    if (XrrHost* h = xrr_host()) return host_acquire_trade_lock(*h, npc_id);
    if (XrrPeer* p = xrr_peer()) return peer_acquire_trade_lock(*p, npc_id);
    return false;
}
```

A module whose two halves are large gets two files, as `sync/xrr_item_facts_host.cpp` and
`sync/xrr_item_facts_peer.cpp` already are, with the shared wire vocabulary in a third; a small
module keeps one file with a host section and a peer section. The split is by who owns the state,
which is the existing filing rule, applied inside the module.

The role-polymorphic sends (`send_up_or_fanout`, `route_any_to_any`) exist because callers do not
know their role. Callers that have a context call the plain send of their role; the two stay for
code that genuinely runs on any machine.

### 4.4 S4: one phase per role

**The peer's world entry.** `XrrWorldEntry` gains one value and one writer:

```cpp
enum class XrrEntryPhase : u8
{ Idle,
  Booting,                      // from an accepted LOAD_LEVEL to the new world's first update
  Superseded, Resetting,        // a boot that is ending
  Hold, HoldJoined, HoldBulk,   // behind the load screen
  Live, LiveUnjoined };
enum class XrrBootShape : u8 { Fresh, ChangeLevel, Rejoin };

void XrrWorldEntry::enter(XrrEntryPhase next, pcstr why);   // the only writer
```

`enter` checks every transition against the table of legal edges and reports it through one logger
shared by the three machines (`xrr_phase_log`, `net/xrr_phase.h`): a legal edge is one
`[xrRazom][phase]` line, an illegal one is the error line `![xrRazom][phase] illegal edge`, which
`test.ps1` fails a run on. The console variable `xrr_phase_assert`, on by default, then turns the
error into an `R_ASSERT`, so a bad edge stops at the spot with a stack trace while the table is new;
turned off, the edge is only logged and taken. The variable is never saved to `user.ltx`, so the
compiled default decides every launch and a release sets it in one line.

The phases are what the latches can tell apart, no more. Nothing separates "accepted",
"`ChangeLevel` issued" and "world built" from `Booting`: the first two are the boot's shape, the
third is the two await arrivals, which are fields. A connected peer at the menu or at the faction
screen is `Idle`: no reader asks for either, and a phase with no reader is new state. Three phases
exist because the latches reach them and a neutral move has to carry them: `Superseded` (a boot
overtaken by a newer `LOAD_LEVEL`, waiting at the menu for it to be requeued), `Resetting` (a
`SESSION_RESET` handled mid-boot, until `end_session` runs) and `LiveUnjoined` (in a world with the
join marks cleared: the frame of a `LOAD_LEVEL`'s teardown, a `SESSION_RESET` from a world, and
defect 3, where it lasts).

The predicates are named sets of phases, not ordered comparisons, so a phase can be added without
moving any of them:

| Before | Under S4 |
|---|---|
| `m_boot_in_flight` | `booting()`: `Booting`, `Resetting` |
| `m_pending_world_sync` | `behind_load_screen()`: `Booting`, `Superseded`, `Hold`, `HoldJoined`, `HoldBulk` |
| `m_join_complete` | `joined()`: `HoldJoined`, `HoldBulk`, `Live` |
| `m_join_bulk_received` | `bulk_landed()`: `HoldBulk`, `Live` |
| `game_live && !m_pending_world_sync` on a peer | `live && !behind_load_screen()`, not a set of "playing" phases. The one known live peer world in `Idle`, a join made from inside a solo world, cannot arise: such a join is a trial that becomes the session only at the menu (`start_join_trial`, `net/xrr_net_manager.cpp`) |
| the same test on the host | deleted: the host's entry never leaves `Idle` |
| `m_own_pstor_kept` | `keeps_own_world()`: the boot shape is `ChangeLevel` |

**The entry criterion for this change was a table, written before any code:** every flag vector the
latches can reach (the intended ones, the transients and the unintended ones of §1.4), the one
phase it maps to, and the value of every reader's expression before and after. A row where a
reader's answer changes is either a phase that is still missing or a fix, and a fix is not part of
the move.

What stays a field beside the phase, because it is not a phase:
- the queued auto-rejoin: it survives a `SESSION_RESET` and a late first update of the dying world,
  where the menu's consume and `reset` still read it;
- `m_host_directed_level_change`: it spans the queued rejoin, the boot up to the actor's
  relocation, a superseded boot and the inside of the `ChangeLevel` call;
- the coop boot latch (it outlives the session on purpose), the two await arrivals and their
  deadline, `m_live_sent` (ordered against nothing), the shroud's applied state, the data stashes
  and the held queues;
- the rows-expected flag, which belongs to the world cut and is reset at the cut's own seams;
- `m_game_loaded`: it has a Lua writer, a raw host write and a nested clear, and changing what it
  means is not a move.

**The host's view of one peer.** `PeerInfo` gains `XrrPeerStage { Joining, Ready, Live }`,
replacing the `m_ready_peers` and `m_live_peers` sets: ready is `Ready` or `Live`, live is `Live`. A
fourth stage, `LiveUnready` (a `PEER_LIVE` handled while that peer's `CLIENT_READY` was held), was
removed by track H step 2 of [xrr_network_architecture.md](xrr_network_architecture.md#6-migration):
such a `PEER_LIVE` is now held behind its `CLIENT_READY`, and one from any other `Joining` peer is
dropped (run by `peer_live_held_with_ready.lua` and `redirect_keeps_barrier.lua`, host + one peer, not by eye †). A redirect leaves the peer `Joining`, where its `CLIENT_READY` found it. The world
subscription and the report discard become fields of `PeerInfo` beside the stage, because each
deliberately crosses the ready reset.

**The host's own transition.** `XrrHostTransition` holds `{ Steady, Transitioning }` in place of
`m_in_flight` and `m_post_transition`; a third phase, `SaveLoading`, now covers a host save load past
its gate until the loaded world is live ([session_lifecycle.md](../../guides/session_lifecycle.md#the-hosts-save-load)) †. The settle deadline is not a phase: it stays a field with a
time compare, so the window can be dropped later without touching the machine.

The guide sets a bar for this change: an explicit state "only if it proves to help"
([code_architecture.md](../../guides/code_architecture.md#known-gaps)). The evidence meets it
narrowly:
- the booleans encode one progression three times (§1.2 R3);
- the flag vector cannot tell "booting" from "aborted, back at the menu";
- defect 3 exists because the teardown runs before the branch is known, and a transition function
  has to name the phase a refusal ends in. As a neutral move the phase machine carries that state
  under its own name (`LiveUnjoined`), which is what makes the defect visible. The state is left in place: its only
  trigger is a Lua error inside `ChangeLevel`, which nothing is known to raise;
- one logged transition line replaces reading ten flags out of a log.

It does not fix defect 4 (the boot latch is outside any phase). The host's live-without-ready
state is gone: `PEER_LIVE` requires `Ready` (§ open item 7).

Enforced by: `enter` is the only writer; the edge table is data.

### 4.5 S5: the dispatcher establishes direction and sender

This is track B of the network architecture design, reshaped to ride on S2.

- **One column on the row**, `dir` (`UP`, `DOWN`, `ANY`), as that design's E1 defines it, hashed
  into the table fingerprint. A row with a sub-action byte whose sub-actions travel different ways
  is `ANY`, and its sub-switch is cut by direction like the domain switches.
- **The switches are cut by direction.** Each domain keeps its switch, split in two:
  `xrr_dispatch_world_up(type, XrrUp&)` holds the cases the host handles and
  `xrr_dispatch_world_down(type, XrrDown&)` the cases a peer handles; an `ANY` row has a case in
  each. After the pre-gates `dispatch_typed` runs one chain or the other. A type with no case in
  the running role's chain is logged and dropped, so a wrong-direction message has nowhere to land
  and the handlers' role tests have nothing to do.
- **The context carries the sender.** On the host, `XrrUp` holds the `XrrHost`, the sender's netid
  and connection resolved once (a connection with no player record is dropped before the
  handler), the reader, the raw packet and the Lua state. The netid is held by value: `PeerInfo`
  lives in a vector that a join reallocates. `XrrDown` holds the `XrrPeer` and the rest. The 25
  `netid_by_conn` resolutions in handler code, the 14 nickname and peer-data lookups by connection
  and the four `sent_by` checks read the context instead. On a peer, a netid in a relayed payload
  is the origin, written by the host, and stays as it is.
- **Two of these rules change behaviour and land as their own commits after the move.** A peer's
  link flag falls on the poll thread, a frame before `end_session` and for the length of a boot
  hold, and today's host → peer guards ("a manager, not hosting") still handle what is queued
  then; asking `xrr_peer()` drops it. A leaving peer's queued messages are handled today by every
  handler that does not resolve the sender; dropping an unknown connection loses them, a money
  transfer the sender already deducted included, which is accepted. The message a player reads
  when the host ends the session does not ride on either: the host names its close with a
  string-table token, and the peer's session-lost path keeps it.

What this deliberately does not include: the `relay` and `rel` columns, the frame epoch, `RESULT`.
Only `INTERACT`'s relay is unconditional, byte-identical and order-neutral today; the others are
conditional on the handler's validation, rewritten, or arrive at both reliabilities, so a relay in
the dispatcher needs the `rel` column first. Until then every relay stays in its handler.

Four paths do not pass through this entry and are stated, not hidden: `HELLO` and
`HELLO_MODS_DIFF` are handled inline before a peer record exists; the boot cut feeds `WORLD_ROWS`
straight to `xrr::worldrows::peer_handle`; `NPC_EDGE_BATCH` dispatches its four inner types
itself; the three replays re-enter `dispatch_one` and get a fresh context.

For `QUEST_ACCEPT`, `QUEST_LIST_REQUEST`, the stash deploy and the ranking request, the C++ case
placement lands first and the Lua role lines go after it.

Enforced by: which switch a case is in; the context has one writer. Handler signatures become
uniform, `void handle_x(XrrUp&)` or `void handle_x(XrrDown&)`, in place of today's seven or more
argument orders.

### 4.6 S6: Lua decides the role once

Inside one Lua VM a peer's role never changes: `XrrPeering` holds from the peer's a-life load until
the level's objects are gone, past a lost host. The host role switches on and off (the socket opens
after `on_game_start` on the first world entry, and `EndSession` closes it while the world plays on
solo), and the peer count changes freely. So:

- **Peer-only behaviour is installed, not tested.** A patch that applies only on a peer is
  installed under one `if XrrPeering then` at `on_game_start`, as `xrr_patch_client.apply()` and
  `xrr_patch_peer_world_init.script` are, and its body carries no role test; there is no
  `xrr_wrap_peer`. Of the 71 no-op and constant replacements in `xrr_patch_client.apply()`, 66 are
  rows of a data table; five stay statements at their place, because an unregister reads the live
  function first or a later script captures or wraps the slot. No world takes the peer role
  without a VM built for it: a join, the Steam overlay's included, becomes a session only at the menu, after any level is
  gone (the join trial, `start_join_trial`, `net/xrr_net_manager.cpp`).
- **Host and session behaviour go through two wrappers.** `xrr_wrap_host(owner, key, fn)` and
  `xrr_wrap_session` (`xrr_core.script`) replace `owner[key]` with a function that runs
  `fn(orig, ...)` while `XrrHosting` (or `XrrSessionActive`) holds and the original otherwise,
  read per call, and return the original. `xrr_patch_quests.script`'s status-functor wrapper and
  six NTA host overrides install through `xrr_wrap_host`. A post-overlay (the original first, then
  a host-only overlay) stays hand-written.
- **Scopes stay hand-written.** A scope flag is set, the call runs under `pcall`, and the flag is
  restored on both paths, at the site. No helper is shared: the sites differ in what they hold (a
  boolean, a task id, a connection, three flags at once on the condlist path), in whether they
  swallow or rethrow, and one of them is re-entered, so a helper fits two of them. Every site
  restores its flag when the call throws. Readers read the plain global, the two flags C++ reads
  included.
- **Handlers lose their role tests** where S5 places their C++ case: the handler of an UP or DOWN
  message is reached only under its role, so its Lua body tests no role; the handler of an
  ANY-direction message keeps its test.

Enforced by: review, as Lua offers nothing stronger. What is reached: one vocabulary of plain
globals, no call of a deprecated alias in our own scripts, and the role decided at
install wherever the VM fixes it (the peer-only installs, the host or peer half picked at
`on_game_start`). Most role tests remain call-time tests, renamed: hosting switches on and off
inside one VM, the peer count changes freely, and many tests are UI or callback branches with two
live arms. No move can turn those into install sites.

### 4.7 S7: the engine boundary keeps one vocabulary

The boundary itself holds: no mirror is detected with `Local()` / `Remote()`, the hooks self-gate,
and every bridge include is tagged. Three things are owed:

- **The predicates of §4.1**, and no others, for role and session. The object predicates
  (`xrr_is_npc_mirror`, `xrr_is_remote_authored` and its `_or_corpse` forms, `xrr_is_player_dummy`)
  are one nested family and stay.
- **The bridge header declares what the engine calls.** Before T8, 32 of its 272 functions had no
  engine caller; those used only inside xrRazom move to their module's header, and the bridge keeps
  only the ones an engine file defines and the halves kept beside an engine-called partner. Of the
  45 bridge functions defined in `mirror/xrr_mirror_registry.cpp`, 35 (the session predicates, the
  tick, the save and load seams, the create gate, the avatar predicates, the targeting helpers, the
  crow set and the peer-view readers) move to the modules that own them, which is the split
  [known-debt.md](../../known-debt.md#oversized-functions-and-files) asked for; the peer-world
  group and the mirror predicates stay.
- **Large co-op blocks inside upstream functions go behind a bridge function**, as
  [CONTRIBUTING.md](../../../CONTRIBUTING.md#engine-edits) requires; the design's measurement
  counted 139 hunks over 8 lines. Seven blocks are lifted to one-line calls: `CHelicopter::UpdateCL`,
  the actor half of `CMissile::Throw` †, `CWeapon::SwitchState` †,
  `CControlAnimationBase::SetTurnAnimation`, the re-snap in `CBaseMonster::UpdateCL`, the avatar
  block of `CMonsterEnemyMemory::update` and the peer block of `XRay::Engine::CalculateBonesThread`.
  The large blocks that stay are a known merge cost: `CPoltergeist::update_detection` and the
  `CControllerPsyHit` functions (accepted solo runtime R6, interleaved with upstream lines),
  `CActor::g_SetAnimation` (feature E1), `CAI_Stalker::UpdateCL` (re-indented upstream lines),
  `CControlRotationJump::activate` (the block is writes to the control's private members) and
  `CActor::RunTalkDialog` (already bridge calls).

### 4.8 S8: the tick is routed by role

`XrrNetManager::update` makes 85 calls a frame, counting each sub-call. Tracing who can put work in
front of each one, per situation, gives:

| Where a call can have work | Calls | Which |
|---|---|---|
| In a solo game or at the menu, with no session | 3 | `maybe_host_auto_start` (the only place hosting starts), the Steam join taken in `service_session_lifecycle` (joined at the menu, refused in a solo game), `check_coop_boot_landing` |
| On the host only | 27 | accepts and disconnects, the deferred `CLIENT_READY` replay, join notices, 12 of the 33 module ticks, the peer-view rebuild, the seven broadcasters, the NPC edge flush, the unpause edge |
| On a peer only | 30 | the session-lost and reset teardowns, the shroud, the deferred `LOAD_LEVEL` replay, the restore tick, `PEER_LIVE`, four mirror drains, 12 module ticks, peer physics, the world-entry tick, the inventory tick, the PDA update |
| On both | 24 | the pull and the two dispatches, two mirror drains, the vehicle and mounted-gun ticks, 9 module ticks, the squad update, the player streams, connection health, the stats |
| Bookkeeping only | 1 | the frame dedup |

No queue the tick drains has a solo writer †: every writer is behind a session test or reachable
only from a message handler, and no message exists without a session. So `update` becomes a common
prologue and two lists:

```cpp
void XrrNetManager::update(lua_State* L)
{
    if (!first_call_this_frame()) return;
    xrr_probe_frame();
    sync_lua_session_flags();
    if (!service_session_lifecycle(L)) return;      // accepts, disconnects, Steam join, session loss
    pull_inbound_messages();
    m_rpc.dispatch_pending_join(L);
    maybe_host_auto_start(L);
    const bool live = m_game_loaded && g_pGameLevel;
    if (live) check_coop_boot_landing(L);

    if (XrrHost* h = xrr_host())      tick_host(*h, L, live);
    else if (XrrPeer* p = xrr_peer()) tick_peer(*p, L, live);
}
```

`tick_host` and `tick_peer` are the former sequence filtered to one role, in the former order, so
every ordering constraint (the creation rows first, edges before shells, the lock timeout before
the trade watchdog, weapon changes before slot activations, and the rest) holds by construction.
They stay hand-written lists of named calls: the order is load-bearing and a list is where an order
is read. A tick that works on both roles is split under S3 or takes the manager.

Each list has a part that runs with no live level and a part that needs one:
- **`live` is each list's own.** A list takes it by value and recomputes it once, right after its
  replay (the deferred `CLIENT_READY` on the host, the deferred `LOAD_LEVEL` on a peer), because a
  replayed `LOAD_LEVEL` leaves the world. Every later step in that frame reads that value.
- **Not live as well:** on a peer the hold shroud (first in `tick_peer`: its whole window is the
  load screen), the PDA update, the squad update, connection health and the stats; on the host the
  peer-view rebuild or clear, the squad update, connection health, the stats and the unpause edge.
- **The mirror drains run whole in both lists.** Four of the six queues are fed only on a peer,
  but their tests are emptiness and the level, not the role, and the weapon-change drain must
  precede the slot activations on either machine. The grenade drain is the one with a role in it,
  so it has a host form and a peer form over one body.

What the routing must not lose:
- **A host with no peers still ticks.** Nine host calls do work a later joiner depends on: the
  item-facts tick drains host creations, the lock ticks time out the host's own NPC and trade locks,
  the tag and map-focus ticks keep the host's own marks and their diff baseline, and the
  parts-resync and actor-shot flushes keep a backlog from bursting on the first join. The host list
  runs whenever the process hosts; "has peers" stays a test inside the few steps that need it.
- **Five queues were emptied only by a tick that happened to run in the wrong role.** The
  container suppression map, the take batches, the window creates, the pending news and the
  relation-sync slots had no reset at any seam; a peer's leftover take batch was cleared by that
  tick running in a later solo or host level. T0 gives them a session-end reset, so the leftover
  cannot reach the next peer session once the tick stops running in solo. The gravi waves need
  none: `on_level_objects_removed` clears them.
- **The peer-view cache and the crow set were cleared by a branch that ran every frame in every
  role.** Engine files read the crow set with no role test, so `reset_owned_subsystems` clears
  both at session end.
- **A peer's link can drop between the role read and a later step.** The rest of `tick_peer` then
  runs on a dead link for that one frame: sends return, and `end_session` runs at the top of the
  next frame. A drop before the role read runs no list, and a message queued in that frame is
  flushed by `end_session` without the "dropped: no session" line.

A solo game then runs the prologue, 15 calls a frame counted as the 69 were, and a module tick
that asks for a role takes its context and cannot be called on the wrong machine. A tick with no
role test inside (a drain of a queue only one role fills) keeps its signature and sits in that
role's list.

Enforced by: the two lists are the only callers of a module tick, except two with a second
caller that keep their own test: `xrr_creation_rows_host_tick` (the host's cut for a joiner) and
`xrr_player_inventory_tick` (a Lua bind and a handler). Nothing else reached from a list asks an
accessor or fetches the manager.

### 4.9 S9: state declares its lifetime

Classified by what each one holds and where it is reset today, the 399 file statics are:

| Lifetime | Ends at | Statics |
|---|---|---|
| Process: config, caches, handles, throttles, counters | never | 124 |
| Frame scratch and self-expiring maps | by themselves | 59 |
| Scope flags ("applying remote", depth counts) | the call that set them | 25 |
| The local actor's spawn | the next actor `net_Spawn` | 20 |
| Rows keyed by one peer, inside a container | that peer's disconnect | 8 |
| **Session** | `end_session` | 42 |
| **World entry** | a peer's `LOAD_LEVEL`, a host's save load | 47 |
| **Level** | level teardown, phase 1 | 53 |
| **Level objects**: holds or follows live objects | level teardown, phase 2, after every object is destroyed | 18 |

The last four rows, 160 statics, are what the reset lists exist for. 23 of them are reset at the
wrong seam or at none: eleven have no session-end reset, five that follow live objects are cleared
before the objects die or not at phase 2, three host squad statics miss the host's save load, and
four are reset at seams their lifetime does not include or miss the peer's world end.

**As built, the 23 were decided as follows.** Fixed earlier, by T0: `g_peer_disguise_suspicion`, and the
missing session-end reset of `s_pending_parts_resync`, `s_window_creates`, `s_pending_take_batches` and
`s_rel_sync_slots`, now session state. Resolved by T5: the world entry's extra level reset. Not
mismatches on reading (ten): stamps and values read only under a flag (`s_xrr_always_active_prev`,
`s_request_medkit`, `s_request_deadline_ms`, `s_pool_world_gen`), map focus's last-sent mark (now level
state), the two multi-lifetime role objects, the lease stash that is the next world's on purpose
(`s_peer_lease_stash`), the self-maintained `s_guns`, and the peer's telekinesis effects stopped a few
frames early on purpose. Left by decision: the host's squad state at a save load
(`HostSquadSessionState`) is a pair with the peer's registry, which survives its `LOAD_LEVEL`, and the
rejoin catch-up in `XrrSquadSync::emit_join_bulk` reconciles the two; clearing the host half alone would
leave the peer holding squads the host no longer tombstones †. `s_disguise_mem` is cleared by
`xrr_disguise_host_tick` whenever no peer is active, so a next session clears it before a proxy id is
read. Fixed †, each in its own commit: the head-bone caches of `ui/xrr_nameplates.cpp` and
`ui/xrr_tag_render.cpp` are objects state, and the avatar-drop queue (`s_pending_avatar_drops`) is
also dropped at phase 2. Reading for the move found five more. One is fixed †: a hosting host's level
change with no peer ran no `end_level`, and its save load with no peer skipped the stream resets. The
rest are left:
the stream resets are none of the four lifetimes (below); the host's MCM queues survive its session end,
which re-sends harmless duplicates. The create gate's static, reset only by Lua, is gone †: the
network design's C.1 deleted it, and the gate asks `xrr_peer()`.

The seams ran 93 reset operations between them; the move's plan recounted 98 on its tree. 53 were
pure clears. The other 45 did more: 34 had a side effect (a send, a Lua call, an engine object stopped
or freed, a map spot removed, a console variable restored), 19 read state that another reset clears, so
their order matters, and 17 kept a survivor on purpose.

**The rule has three parts.**

1. **A lifetime ends at its own seam and at every wider one, and one function ends each.**
   `end_level()`, `end_objects()`, `end_world()` and `end_session()` replace the eight overlapping
   paths of §1.3. Level state dies when the level tears down or when the session ends, whichever
   comes first, because the level goes on in solo after a host's session; that is what the 14
   double listings say by hand today. So `end_session` runs `end_world`, which runs `end_level`.
   A world ends at the host's save load, at a peer's `LOAD_LEVEL` and with the session; a host's
   world outlives its level change. `end_objects` is separate and is not part of a session end:
   the peer-world flag, the mirrors and the avatars stay until their objects are destroyed, or
   un-gated vanilla code runs on a live mirror. No seam repeats a list. `end_world` serves both roles
   with no role test, because the squad-row and PDA clears were split into a host half and a peer
   half, each empty on the other role. As built, three things stay outside the four functions:
   `set_game_loaded(false)` with its own resets, the "stream" resets (the three broadcasters and
   player sync, which a host's level change and save load also run directly, so the physics and
   corpse broadcasters are still reset twice there under two names), and the two anchor prunes only
   a `LOAD_LEVEL` needs, which stay in `handle_load_level` after its `end_world`.
2. **Pure state is declared with its lifetime and has no reset function.** A module groups its
   state by role and lifetime into plain structs with default member initialisers, and declares
   each with the wrapper of its lifetime:

   ```cpp
   struct PeerNpcLockLevelState { PeerPendingNpcLock pending; xr_map<u16, u8> npc_flags; };
   static XrrPerLevel<PeerNpcLockLevelState> s_peer_level;   // read as s_peer_level->pending
   ```

   The wrapper links itself into its lifetime's list when it is constructed, and ending a lifetime
   assigns a default-constructed value to every entry. A field added to the struct cannot be
   missed, a module cannot be left out of a list, and the pure-clear functions go. The registered
   entries reset at the end of their seam function, after its last step, so a static is declared
   only if nothing between its old reset point and that end reads or writes it, including what the
   steps re-enter; one whose old reset point had a reader or writer after it stayed a step. As
   built: 59 wrappers (25 level, 8 world, 4 objects, 22 session) in 42 files, after the head-bone
   fix moved one struct from session to objects and added one; 26 of the plan's 30
   pure-clear functions are gone, two stay as steps under `end_` names
   (`xrr_possession_end_session`, `xrr_world_rows_end_session`) and two stay as they were
   (`xrr_clear_monster_ability_state`, `xrr_peer_world_end`). The design counted 86 statics
   declarable outright and 12 with no reset; the plan counted 119 declarable and 7 with no reset
   (T0 gave five a reset), before its review kept nine more in steps. The declared statics were not
   recounted on the tree.
3. **A reset that does more than clear stays an explicit, ordered step** of the function that ends
   its lifetime, named `xrr_<module>_end_<lifetime>`, with the comment that fixes its position. The
   45 operations above stay, as do the final reports and the peer notify that must run while the
   role is still set. 62 statics sit behind such a step (the plan's table: 30, before its review
   added nine); their module keeps the step and declares the fields that are plain data. As built,
   `reset_session_modules` holds 15 such steps (37 calls before) and `clear_level_sync_state` 9 (17
   before).

What the wrapper is not used for, stated where the state is declared:
- **survivors**: the coop boot latch, `m_live_sent` (reset at the start of a lifetime, not its
  end), the vehicle's saved seat (from a save to the next load), the dispatcher's watermark,
  PeerDb (it belongs to the loaded save, not the session), and the fields of `XrrWorldEntry`,
  `XrrHostTransition`, `MirrorRegistry` and the dummy registry, which hold two or three lifetimes
  in one object;
- **state the beacon release writes**: `XrrSquadSync::end_session` releases a never-online beacon
  synchronously, and the release hook's forget calls write `s_row_owned` and the PDA stash's peer
  half inside `end_session`, so both stay in their steps;
- **the "stream" resets**: `set_game_loaded(false)`'s own resets and the three broadcasters and
  player sync are none of the four lifetimes and stay where they are;
- **state under a lock**: the squad rows' dirty set (`s_lock`; the a-life thread writes it), the
  link's hand-off fields, the dispatcher's queues, the news caches. Their clears take the lock and
  stay explicit;
- **anything whose default value frees an engine resource**: the seven file-static sounds, which
  `xrr_net_global_shutdown` releases before the sound device goes, and the UI resources held by
  raw pointer.

Constraints the mechanism has to respect:
- **Threads.** Several statics are written from the a-life thread with no lock (the creation-row
  and item-fact queues, the task shadows, the lease pool, the vehicle table); they are safe today
  because the main thread touches them only inside its own frame step. Ending a lifetime runs on
  the main thread at the points today's resets run, so the same rule holds. Read for the move:
  phase 2, the a-life load and the host's save load run on the main thread with the a-life tick
  stopped. A host level change sent by a silent level changer from `shedule_Update` would run on
  the game thread †, so the move left every reset of the host level change where it ran.
- **Order.** Ending a lifetime resets entries in no stated order, which is why only pure clears
  qualify.
- **Linkage.** The wrapper's list head is a constant-initialised pointer, so construction order
  between translation units does not matter. xrRazom is a static library with no whole-archive
  link, so a wrapper lives in the module's own `.cpp`, beside the functions that keep that file
  linked. Each lifetime's end logs `lifetime end: <lifetime> (<n> entries)`: the count is fixed per
  build, and a different count on host and peer of one build is a dropped translation unit.

| Mechanism | What it buys | What it costs |
|---|---|---|
| **Declared lifetime** (built) | a missing reset cannot be written for pure state; 48 functions and their list entries go | the first self-registering statics in a tree where the engine and xrRazom both register by explicit list (console commands, script exports); state access changes spelling |
| One state table in the manner of `net/xrr_msg_table.h`: a row per module and lifetime, expanded by the four seam functions, with `s_peer = {}` in the module's reset | house style; one file shows every piece of co-op state and when it dies; a missed field is impossible | a missing row is still possible, which is how six queues got no reset; nothing but review catches it |
| Role-owned session objects (candidate C) | reset by destruction | §3.2 |

Enforced by: the wrapper, for pure state; the four seam functions are the only callers of an
`end_<lifetime>` step.

### 4.10 The structure in diagrams

**Types and who may hold them.**

```mermaid
classDiagram
    direction LR
    class XrrNetManager {
        <<composition root, process lifetime>>
        link, dispatcher, peer db
        update() routes the tick by role
        end_level() end_world() end_objects() end_session()
    }
    class Accessors {
        <<core/xrr_roles.h>>
        xrr_host() null unless hosting
        xrr_peer() null unless peering
    }
    class XrrHost {
        <<context struct: proof of role>>
        net
        players
        transition
        broadcasters
    }
    class XrrPeer {
        <<context struct: proof of role>>
        net
        entry
        mirrors
        restore
    }
    class XrrWorldEntry {
        phase XrrEntryPhase
        shape XrrBootShape
        enter(next, why) the only writer
        arrivals, boot latch, stashes
    }
    class PeerInfo {
        <<host, one per peer>>
        stage XrrPeerStage
        world subscribed
        report discard
    }
    class XrrHostTransition {
        phase Steady, Transitioning
        settle deadline
    }
    class XrrUp {
        <<host receives>>
        host
        from PeerInfo
        reader, raw, lua
    }
    class XrrDown {
        <<peer receives>>
        peer
        reader, raw, lua
    }
    class Module {
        <<one domain>>
        host functions take XrrHost
        peer functions take XrrPeer
        state declared with its lifetime
    }

    Accessors ..> XrrHost : hands out
    Accessors ..> XrrPeer : hands out
    XrrNetManager *-- XrrHost
    XrrNetManager *-- XrrPeer
    XrrHost --> PeerInfo
    XrrHost --> XrrHostTransition
    XrrPeer --> XrrWorldEntry
    XrrUp --> XrrHost
    XrrDown --> XrrPeer
    Module ..> XrrHost
    Module ..> XrrPeer
```

**The same engine hook as in §1.3.**

```mermaid
sequenceDiagram
    participant E as Engine (inventory drop)
    participant H as xrr_on_actor_item_drop
    participant S as send_inv_item_remove(XrrPeer)
    participant L as XrrLink

    E->>H: item
    Note over H: xrr_peer(), the one test
    H->>S: peer, item id
    S->>L: send up
```

**An inbound message.**

```mermaid
sequenceDiagram
    participant D as Dispatcher
    participant U as Host handler (XrrUp)
    participant W as Peer handler (XrrDown)
    participant O as Other peers

    Note over D: pre-gates and holds, as today
    alt this process hosts
        Note over D: sender resolved from the connection, unknown connection dropped
        D->>U: host, from, reader
        U-->>D: returns
        D->>O: RAW relay, if the row declares one
    else this process is a peer
        D->>W: peer, reader
    end
    Note over D: no case in this role's switch: logged and dropped
```

**The peer's world entry, as one phase.** The box is the `behind_load_screen()` set of §4.4. A
`LOAD_LEVEL` handled in a world first tears the join marks down (`LiveUnjoined`) and then takes its
branch; a refused `ChangeLevel` stays there, which is defect 3, left unfixed as too unlikely to be worth
its code. Every phase reaches `Idle` at the session's end.

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Booting: LOAD_LEVEL at the menu
    Live --> LiveUnjoined: LOAD_LEVEL or SESSION_RESET, the teardown
    LiveUnjoined --> Booting: same level or save load (rejoin), cross level (ChangeLevel)
    LiveUnjoined --> Live: JOIN_PRE_COMPLETE

    state "behind the load screen" as Screen {
        Booting --> Hold: first update
        Hold --> HoldJoined: JOIN_PRE_COMPLETE
        HoldJoined --> HoldBulk: JOIN_BULK_COMPLETE
        Booting --> Superseded: a newer LOAD_LEVEL
        Superseded --> Booting: requeued LOAD_LEVEL
    }
    HoldBulk --> Live: mirror queues drained
    Hold --> LiveUnjoined: LOAD_LEVEL or SESSION_RESET, the teardown
    Booting --> Resetting: SESSION_RESET
    Resetting --> LiveUnjoined: first update
    Resetting --> Idle: end_session
    Live --> Idle: session end
```

**The host's view of one peer, and its own transition.**

```mermaid
stateDiagram-v2
    state "One peer, as the host sees it" as P {
        [*] --> Joining: HELLO accepted
        Joining --> Ready: CLIENT_READY
        Ready --> Live: PEER_LIVE
        Joining --> Joining: PEER_LIVE held behind a held CLIENT_READY, or dropped
        Ready --> Joining: host transition, save load
        Live --> Joining: host transition, save load
    }
    state "The host's level transition" as T {
        [*] --> Steady
        Steady --> Transitioning: on_host_level_change with peers
        Transitioning --> Steady: new level live
    }
```

**Lifetimes and the seams that end them.**

```mermaid
flowchart LR
    SE["session end"] --> ES["end_session"]
    ES --> EW["end_world"]
    HSL["host save load"] --> EW
    LL["peer LOAD_LEVEL"] --> EW
    EW --> EL["end_level"]
    HLC["host level change"] --> EL
    SR["peer SESSION_RESET"] --> EL
    OBJ["CLevel::remove_objects finished"] --> EO["end_objects"]

    ES --> S1["final reports, peer notify, link close,<br/>role cleared, then end_world,<br/>session steps, then Session state"]
    EW --> S2["squad-row and rows steps,<br/>then World state"]
    EL --> S3["explicit steps with engine objects,<br/>then Level state"]
    EO --> S4["mirrors, dummies, the peer-world flag,<br/>then Objects state"]
```

## 5. Four specimens

Each is real code, rewritten on paper under A and under B. A candidate that does not make a
specimen simpler loses on it.

**1. A peer drops an item** (`net/xrr_item_intent_send.cpp`: 22 guarded functions, 15 of them
engine hooks). Today the hook tests manager, session and role, and each of eleven `send_inv_item_*`
helpers tests the same three through `xrr_inv_send_ready`.

```cpp
void xrr_on_actor_item_drop(CInventoryItem* item)
{
    XrrPeer* peer = xrr_peer();
    if (!peer) return;
    ...
    send_inv_item_remove(*peer, id, XRR_INV_RM_CONSUMED);
}

static void send_inv_item_remove(XrrPeer& peer, u32 id, u8 reason)   // no guard, none possible
```

Under A the hook is one predicate call and the helpers lose their test by convention; nothing in
`send_inv_item_remove(XrrNetManager*, …)` says it may only run on a peer. Under B the eight hooks in
this file written as "host work, return, then peer work" also split. The file's 19 null tests, 24
role tests and 20 session tests become one accessor test in each of its 18 hooks and binds.

**2. The NPC lock** (`sync/xrr_npc_lock.cpp`: 14 guarded functions carrying 13 null tests, 14 role
tests and 9 session tests; 6 functions branch on the role; 10 statics of both roles; one reset
function naming all ten). Under A the 14 preambles shorten and everything else stays. Under B each
of the nine engine hooks tests once, the handlers and the tick arrive with a context, no interior
function has a guard and none branches on the role; the statics become a host struct and a peer
struct, each declared with its lifetime, and `xrr_npc_lock_clear` is deleted.

**3. `handle_load_level`** (`net/xrr_rpc_join.cpp`: three boot shapes and a rollback, about two
dozen latch writes by hand). Under A nothing changes. Under B:

```cpp
static void handle_load_level(XrrDown& rx)
{
    const LoadLevelWire w = read_load_level(rx.rd);
    const XrrBootShape shape = pick_boot_shape(rx.peer.entry, w);
    tear_down_for_boot(rx.peer, w);              // unchanged in the move
    if (shape == XrrBootShape::ChangeLevel && !lua_change_level(rx.lua, w))
    {
        rx.peer.entry.enter(XrrEntryPhase::LiveUnjoined, "ChangeLevel refused");
        return;
    }
    rx.peer.entry.begin_boot(shape, w);          // one transition in place of the branch's writes
}
```

The role guard goes with S5, the three branches' latch writes go with S4, and the state the
refusal leaves behind has a name.

**4. `ITEM_INTENT` give** (`handle_peer_give_item`, `net/xrr_net_rpc.cpp`: one 80-line function
for both directions; the sender is a netid from the payload, and the function never sees the
connection). Under A nothing changes. Under B it is `host_handle_give(XrrUp&)`, which reads the
giver from `rx.from`, and a six-line `peer_handle_give(XrrDown&)`; the trusted payload netid is
gone on the host without a wire change.

A simplifies specimens 1 and 2 in part and leaves 3 and 4 as they are.

## 6. Migration

### 6.1 Rules

The rules are the standing ones
([code_architecture.md](../../guides/code_architecture.md#decisions-that-stand)): every commit is a
hard cut-over that deletes what it replaces; a move changes no behaviour, no wire and no Lua
surface; a fix is its own commit. Three more follow from what this refactor deletes.

- **An accessor's body is today's predicate.** `xrr_host()` returns non-null exactly when
  `mgr && mgr->is_host()` is true today, and `xrr_peer()` exactly when
  `mgr && mgr->is_session_active() && !mgr->is_host()` is, including the frames between a link
  dropping on the poll thread and `end_session` running. Simplifying either is a later commit with
  its own gate.
- **A preamble is rewritten only when its shape maps exactly.** `!mgr || !mgr->is_host()` is
  `!xrr_host()`. `!mgr || !session || is_host` is `!xrr_peer()`. `!mgr || mgr->is_host()` is
  neither (§4.1) and is decided site by site.
- **The gate covers what the deleted guards protected.** Every structural commit is run through:
  a solo game (new game, save, load, level change) with no session ever started; the main menu
  before and after a session; a host with no peer; a host and a peer playing the touched feature;
  a second world entry (a host level change with the peer, and a peer rejoin); a session end
  followed by play in the same process. `test.ps1` carries the scripted part
  ([tools/xrr_test/README.md](../../../tools/xrr_test/README.md)); `check-cpp.ps1` runs after every
  C++ edit. A commit that moves state needs the second world entry in particular, because a slip in
  reset code stays silent until re-entry.

The call-graph analysis that produced §3.1 lists, for every guard, the caller that proves it. A
guard is deleted only with its proof, and the callers the proof names are read on the tree of the
day first. The per-function proofs (`guards/proofs.txt`), the per-static lifetime table
(`state/life_statics.tsv`) and the tick table (`reports/audit_tick_roles.md`) are in
[tools/xrr_audit/](../../../tools/xrr_audit/README.md), with the reports every figure in this doc
comes from. The scripts that produced them are kept outside the repository.

### 6.2 Tracks

| Track | Content | Kind | Needs | Size | Status |
|---|---|---|---|---|---|
| **T0. Defects** | Stage 0 of the semantics design (defects 1 and 2); a scripted reproduction, then a fix, for each of defects 3 to 10; a session-end reset for the six queues of §4.8; the doc corrections of §2.3 | fixes | — | about a dozen small commits | in progress † |
| **T1. Vocabulary** | `core/xrr_roles.h` and the two accessors; exact-shape preambles rewritten; the bridge predicates with identical bodies merged; the Lua globals and the deprecated aliases | move | — | about 700 preambles, mechanical | in progress †: the accessors and the bridge predicates are in; the preamble rewrite is done per module inside T2; the Lua half is done (T7) |
| **T2. Entry points** | one module per commit: its hooks and binds test once, its interior functions take a context, its stacked guards go with their proofs, its two-role functions split | move | T1 | 656 guarded functions, about 107 splits, about 60 modules | modules done †, handler halves left to T3. Every file outside `net/xrr_rpc_*.cpp` and the dispatcher was converted or examined; what remains tests "manager and not hosting" or only a null manager, which no accessor expresses without changing a solo game or a peer whose host dropped. The manager parameter that 36 exported functions no longer read is gone. Converted: `sync/xrr_npc_lock.cpp`, `net/xrr_item_intent_send.cpp`, `sync/xrr_container_intent.cpp`, the `sync/xrr_pda_*` family, `sync/xrr_vehicle_sync.cpp`, `sync/xrr_relation_sync.cpp`, `sync/xrr_wounded.cpp`, `sync/xrr_alife_send.cpp`, `sync/xrr_possession.cpp`, `sync/xrr_peer_report.cpp`, `sync/xrr_disguise_sync.cpp`, `sync/xrr_squad_sync.cpp`, `sync/xrr_trade_sync.cpp`, `player/xrr_player_sync.cpp`, `sync/xrr_world_objects.cpp`, `sync/xrr_peer_pstor.cpp`, `sync/xrr_map_mark_sync.cpp`, `sync/xrr_artifact_sync.cpp`, `sync/xrr_mutant_loot_sync.cpp`, `sync/xrr_container_sync.cpp`, `sync/xrr_grenade_send.cpp`, `sync/xrr_npc_use.cpp`, `sync/xrr_chat.cpp`, `sync/xrr_achievement_sync.cpp`, `sync/xrr_npc_info_sync.cpp`, `sync/xrr_zone_state_sync.cpp`, `sync/xrr_destroyable_sync.cpp`, `sync/xrr_alife_teleport.cpp`, `sync/xrr_rename_sync.cpp`, and 26 smaller ones: in `sync/`, `xrr_heli_sync`, `xrr_world_mdata`, `xrr_tag_sync`, `xrr_telekinesis_sync`, `xrr_mcm_sync`, `xrr_world_seed`, `xrr_corpse_sync`, `xrr_physics_sync`, `xrr_item_facts_host`, `xrr_news_i18n`, `xrr_encyclopedia_sync`, `xrr_route_sync`, `xrr_mounted_gun_sync`, `xrr_teleport_sync`, `xrr_sound_send`, `xrr_item_join`, `xrr_item_se_data`; `ai/xrr_ai_broadcast`, `core/xrr_id_space`, `player/xrr_player_manager`, `player/xrr_peer_proxy`, `net/xrr_time_authority`, `net/xrr_net_level_change`, `mirror/xrr_mirror_spawn`, `mirror/xrr_mirror_apply`, `mirror/xrr_mirror_registry`, `ui/xrr_chat_render`, `ui/xrr_tag_render`. Examined and left as they are (no exact role shape): `sync/xrr_peer_mdata`, `xrr_item_facts_peer`, `xrr_world_rows`, `xrr_level_music_sync`, `core/xrr_settings`, `player/xrr_player_roster`, `player/xrr_peer_avatar`, `ui/xrr_nameplates` |
| **T3. Typed dispatch** | the `dir` column; the switches cut by direction; `XrrUp` / `XrrDown` (track B of the network design, without its relay) | move, except that a message arriving against its direction is now dropped, where 84 handlers have no role test today; then two fixes, the peer side asking `xrr_peer()` and the unknown-connection drop | T1 | 171 dispatched types (33 up, 97 down, 43 either way), switches in 7 files; fingerprint change | in progress †: the column is in and hashed; the dispatcher builds `XrrUp` / `XrrDown` and runs one chain; every switch is cut (the six domains, the `ITEM_INTENT` ops, the residual pair), the pre-gates sit under the role, and a message with no case on its role is logged once and dropped. Both fixes are in: the peer side asks `xrr_peer()` and `XrrDown` holds the `XrrPeer`; a connection with no player record is dropped, so `XrrUp::sender` is never 0. The senders beside the handlers ask the role once. Owed: the three-instance run, and the by-eye checks of the disconnect paths |
| **T4. Tick routing** | the prologue and the two lists (§4.8) | move, except what §4.8 lists: no list runs without a session, and a peer's link-drop frame runs its list on a dead link or not at all; one fix first, the peer-view cache and the crow set cleared at session end | T2 for the ticks' signatures; T0 for the six queues | the manager's `update`, nine two-role ticks split, nineteen one-role ticks given their context | code complete †: `update` is the prologue plus `tick_host` / `tick_peer`; the two-role ticks are a host entry and a peer entry; the one-role ticks take their context; the manager's steps test no role, and nothing reached from a list asks an accessor or fetches the manager. The scripted suite passed on the routing commit, after the guard removal and on the final commits; it throws no grenade and runs no helicopter, mounted gun or quickslot change, so those paths are unrun. Not built: the `end_session` depth check of §4.2. Owed: the by-eye checks (a solo game, a host without a peer, the disconnect paths) |
| **T5. Phases** | the peer's entry phase; the host's per-peer stage; the host transition phase | move, then the fixes it exposes | T0's reproductions | `XrrWorldEntry`, `XrrPlayerManager`, `XrrHostTransition`, `handle_load_level` | code complete †: the shared edge logger and `xrr_phase_assert`; the host transition phase; the host's per-peer stage on the player record (after `CLIENT_READY` was made to refuse another player's netid); the peer's entry phase and boot shape, with the four progression flags, `reset_for_level` and the host's dead test of the peer flag gone. The scripted suite passed on the host-side phases and again on the whole move, with the assert off and with it on: every world entry it runs walked a legal chain and no illegal edge was logged. It never reaches `Superseded`, `Resetting`, a queued rejoin consumed after a late first update, a boot abort, a peer live before ready or a redirect, so those edges and the assert's own path are unrun. Defect 3 is left unfixed (its trigger, a Lua error inside `ChangeLevel`, is not known to occur), as defect 4 is; defect 5 was dropped as unreachable. Owed: the by-eye checks |
| **T6. Lifetimes** | §4.9 | move, except the 23 mismatches, each decided | T2, so state is already split by role | 160 statics | code complete †: `core/xrr_lifetime.{h,cpp}` and the four seam functions, `end_session` running `end_world` running `end_level`; 59 wrappers in 42 files replace the pure clears, one module per commit, and the steps left are named for the lifetime they end. The scripted suite passed on two gates, the first after the nesting and the second on all batches (58 wrappers then), with every `lifetime end:` count equal on both roles; two new tests walk a second session in one process (`session_reentry`) and a host transition with no peer (`host_solo_transition`). The second gate's one new failure was an item race: an item given away before its creation fact drained never reached the peer. An engine thread race decides the order, no co-op code runs in its window, and the access rewrites were read as pure renames; that the conversion shifted the race's odds is not excluded. The defect is fixed in its own commit, with a test that forces the order ([code_issues_to_revalidate.md](../../plans/code_issues_to_revalidate.md)). No run walked the `Superseded` boot's teardown or the unfinished-cut rows line. The mismatches are decided (§4.9): the host's level change and save load with no peer, the head-bone caches and the avatar-drop queue are fixed in their own commits, and a third gate ran on them: the test of a host transition with no peer checks the first in the log; the other two have no test †. Owed: the by-eye checks |
| **T7. Lua** | the vocabulary and aliases; the role wrappers; the `xrr_patch_client` table; the scope helper; handler role tests removed | move | T1; T3 for the handlers | 88 scripts with role tests | code complete †: C++ writes `XrrPeering` and `XrrOwnsWorld` in `sync_lua_session_flags` beside the other three globals, and `xrr_core.script` seeds both from the `XrrNet():IsPeering()` bind, the same function; `XrrIsHosted()`, `XrrIsHost()` and `XrrIsClient()` are aliases that return the new name's value and warn once per VM; `xrr_wrap_host` / `xrr_wrap_session` carry the host and session wraps; 21 handler role tests are deleted, each with its direction proof; the core, world-patch, quest-patch and mod-patch families are renamed, with the rows that change in the frames after a lost link or a reset in one fix commit per family; the peer-only replacements are installed under `XrrPeering` at `on_game_start` in place of their call-time tests; the `xrr_patch_client` table; the Lua latch `XrrPeerWorldOrphaned` is gone; the scope flags stay hand-written (§4.6). Two scripted gates ran with no regression: the first on the vocabulary and the aliases (the truth-table test `lua_role_vocabulary` and `base_pass`), the second on the whole track (that test, the slot test of the `xrr_patch_client` table, `pda_ranking` and `base_pass`), with no deprecation line and no new Lua error in any log. The GAMMA suite ran on this exe: every xrRazom script, the 51 mod patches included, loads on both roles with no deprecation line and no Lua error from them, and its first world passes on both roles apart from five tests that also fail on the exe before the track; most mod patches' peer-only installs have no test of their own †. No test reaches the frames after a lost link or a session reset, the menus, or a solo world that accepted a Steam overlay join. Owed: the by-eye checks |
| **T8. Engine boundary** | the bridge header trimmed to what the engine calls; `mirror/xrr_mirror_registry.cpp` split; large in-function hunks behind bridge functions | move | T1 | 34 declarations, 45 definitions, 9 large hunks | code complete †: 35 bridge definitions left `mirror/xrr_mirror_registry.cpp` for the modules that own them (two new units, `player/xrr_player_targeting.cpp` and `net/xrr_sched_views.cpp`; `xrr_friendly_fire` became a file static of `net/xrr_rpc_npc_hit.cpp`); the bridge declares what engine files call, and the declarations used only inside xrRazom moved to module headers, six of them new; seven co-op blocks inside upstream functions became one-line calls (§4.7), three of them through a `friend` free function. No behaviour, wire, Lua surface or log text changed, and no predicate was renamed. Two scripted gates ran on base Anomaly, each on a full rebuild: the first on the definition moves and the header trim, the second on the whole track. The base suite's totals did not drop in either (host 41 of 45 and peer 43 before the track and in the first gate, 42 and 43 in the second), and no new error kind appeared. Two results of the first gate were below the run before the track, and neither is traced to it: `creature_mirror_fixes` aborted on a squad-release timeout that six suite runs before the track also show, and the peer crashed at the main menu during `corpse_join` in `CInifile::GetCacheStats`, an engine path with no xrRazom frame whose stack is also in a log of an earlier exe; `corpse_join` passed in the second gate, alone and in the suite. The host's `lifetime end:` counts are equal in all three runs; the peer's are one world entry short in the second gate, because its rejoin after `peer_leaves` landed after the host's next save load had started, where in the other runs it landed before and was sent round once more. Two new tests ran and passed on both roles in the second gate: `heli_mirror` (a host helicopter is created, followed and killed on the peer, which walks the lifted `CHelicopter::UpdateCL` block) and `script_health_refused` (a peer's script health write on a mirror). Monster mirrors and the bone thread run in every host-with-peer test, so their lifted blocks are walked there but asserted by none; no test throws a grenade or changes a weapon's state, so the lifted halves of `CMissile::Throw` and `CWeapon::SwitchState` have not run †. The GAMMA suite was not run on this exe. The helicopter gates stay on `xrr_is_peer_session()` (§9 item 6). Owed: the by-eye checks (a helicopter on a peer, a grenade throw by each role, a reload in view of the other player, a mutant turning on a peer, an NPC near the peer and far from the host animating) |

```mermaid
flowchart LR
    T0["T0 defects"]
    T1["T1 vocabulary"]
    T2["T2 entry points"]
    T3["T3 typed dispatch"]
    T4["T4 tick routing"]
    T5["T5 phases"]
    T6["T6 lifetimes"]
    T7["T7 Lua"]
    T8["T8 engine boundary"]
    NA["network design:<br/>C authority, D rows, E requests,<br/>F snapshots, G delivery, H identity"]

    T0 --> T5
    T0 --> T4
    T1 --> T2
    T1 --> T3
    T1 --> T7
    T1 --> T8
    T2 --> T4
    T2 --> T6
    T3 --> T7
    T3 --> NA
    T5 --> NA
```

T3's gate is the one the network design gives its B.1: a full session and a three-instance run
with the "no case for this role" line silent, and the per-type RPC-out stats unchanged from a
baseline run.

### 6.3 Where the network design's tracks go

- **A** is T0. **B** is T3.
- **C.1** (arming the create gate by the peer session) is built †, in its own commit as a
  behaviour change: the gate asks `xrr_peer()`, since no phase named `Connecting` exists, and
  `SetClientCreateGate` is a deprecated no-op. It closes the window before
  `xrr_patch_client.apply()` runs.
- **C.2 to C.5, D, E, F, G and H** stay in that design. None of them is needed to make the layer
  readable, and each is a behaviour or wire change. The corrections of §2.2 are folded into it:
  D.2 and D.3 work on the queues as re-sorted into "waits for the record" and "waits for the
  object"; E's intents are decided (take, give and drop routed, a put and a sell local-first
  with a put-back on refusal, the host's change to the world as the answer, no refusal message
  added beyond a refused save, load or level request). The heavier forms are withdrawn
  there: no periodic digest, no pending table, and the epoch is echoed by the two peer-to-host
  rows that need it.

### 6.4 What the tree looks like after T1 to T8

| | Today | After |
|---|---|---|
| Guard conditions inside xrRazom | 934 in 656 functions, in 128 spellings in `sync/` alone | one accessor test in each engine hook and Lua bind (about 230), plus the liveness tests of §4.2 |
| Null tests on the manager | 365 | in the two accessors and the role-less process code |
| Functions that branch on the role | about 107 | none |
| Handlers that test the role or resolve the sender | 70 and 26 | none |
| Peer world-entry booleans | 10 progression flags, 18 predicates | one phase, four named comparisons, five fields beside it |
| Co-op calls per solo frame | about 69 | about 12 |
| Lua role tests | 396 lines in 88 scripts | one vocabulary of plain globals; peer-only behaviour installed at `on_game_start`, host and session wraps through `xrr_core.script`, UP and DOWN handlers untested; most tests stay call-time tests, renamed, because hosting switches on and off inside one VM |

## 7. Standing decisions

**Kept as written:** no layered architecture; no interface with one implementation; the bridge
stays flat; the singleton stays; a module holds its own state; owned objects are handed out whole;
the routing refusals; migrations are hard cut-overs; a move is behaviour-neutral; slot numbers are
not kept stable.

**Kept, with a different cut:** "the dispatch switches stay". They do, as switches, split by
direction (§4.5). No registration map is added.

**Amended:**

| Decision | Change | Why |
|---|---|---|
| "`update()` and `end_session()` are a cross-cut"; their steps are named | `update()` routes its named steps by role (§4.8). `end_session()` keeps its ordered steps for everything with a side effect or an ordering constraint; pure clears leave the lists (§4.9) | 85 calls run in solo for 3 that have work; the reset lists have 23 mismatches and three leaks |
| The writer signature `xrr_<domain>_<verb>(XrrNetManager* mgr, …)` | a writer takes the role context it runs in | the manager pointer says nothing about which machine may call it |
| "State splits by role": `XrrHostTransition` and `XrrWorldEntry` behind file-static accessors | the two role objects are reached through the role contexts; `xrr_world_entry()` and `xrr_host_transition()` go | 112 call sites reach them from any role today |
| The explicit world-entry state, "to be made only if it proves to help" | made (§4.4) | the bar is met narrowly, as §4.4 says |
| The Lua predicate names | one release of deprecated aliases | `XrrIsHost()` is true in solo |

**Known gaps this closes** ([code_architecture.md](../../guides/code_architecture.md#known-gaps),
[known-debt.md](../../known-debt.md)): the reset seams with no stated rule; several predicates
meaning "the peer is in the world"; the world-entry phases as independent booleans; the null checks
on the manager and the hand-kept module lists; the bridge entry points living in
`mirror/xrr_mirror_registry.cpp`; `mirrors()` and `xrr_player_sync_state()` as mutable handles
reachable from any role.

**Left open:** "not handleable yet" having three owners with three replay rules (the dispatcher,
`XrrWorldEntry`, `XrrHostTransition`). T5 keys each hold on the phase and names the holds; unifying
them is a behaviour change to the join and belongs with the network design's world identity. The
oversized functions other than `handle_load_level`. The mixed namespace, log-throttle and Lua-call
conventions.

## 8. Rejected

- **Candidate C**, and **candidate A as the whole answer** (§3). A stays the fallback if the budget
  for B is refused: T0, T1 and the proven guard deletions alone remove the null tests and about a
  third of the preamble checks, and leave causes R2 to R4.
- **Creating the manager at boot so `get()` is never null.** It is null in two windows that a fixed
  creation point does not close: the settings hooks during the `user.ltx` replay, which the
  constructor needs to have run, and anything that fires after `xrr_net_global_shutdown`. The null
  moves into the accessors instead.
- **Liveness as a type** (`XrrHostWorld`, `XrrPeerWorld`). Four more types for a fact the tick and
  the dispatcher already establish.
- **Role objects built at session start and destroyed at its end.** The manager's contract is that
  pointers into it stay valid, and Lua holds some.
- **Renaming the bridge predicates wholesale.** Every renamed predicate is a hunk in an engine file
  and a conflict at the next upstream merge.
- **Folders by role** (`host/`, `peer/`). A domain's two halves share one wire format and are
  reviewed together; the split is by file inside the module.
- **Self-registered ticks.** The tick order carries about twenty constraints; a list is where they
  are read.
- **Changing what `m_game_loaded` means inside a move.** It has a Lua writer, a raw host write and
  a nested clear.
- **A `dir` gate with the handlers unchanged** (the network design's B.1 as written). It drops the
  wrong-direction message and leaves every handler fetching the manager and resolving the sender.

## 9. Decisions still open

1. **The cut before open source.** All of T0 to T8, or the smaller cut T0, T1, T3 and T5 with T2
   applied to the two dozen files that hold the most guards. The smaller cut fixes the vocabulary,
   the handlers and the latches and leaves the bulk of the hooks as they are.
2. **Order against the network design.** This doc puts structure first and that design's tracks C
   to H after it. The alternative is to interleave D.1 (the row flags tail), which is small and
   depends on nothing.
3. **The Lua renames:** decided: `XrrIsHost()` → `XrrOwnsWorld` and its siblings are renamed, and
   the old names stay for one release as deprecated aliases, because they are a shipped mod API.
   Keeping the names and correcting only the docs was the alternative.
4. **The lifetime mechanism** (§4.9): decided and built: the declared lifetime, which makes a
   missing reset impossible for plain state. The state table in the house style was the alternative; review
   would have had to keep it complete.
5. **An illegal phase edge:** decided: logged, and an `R_ASSERT` under a console variable that
   is on by default; with the variable off the edge is logged and taken (§4.4).
6. **The helicopter gates** (§4.1): unify with the creatures' object lifetime, or leave.
7. **`PEER_LIVE` before `CLIENT_READY`** (the host's live-without-ready state): decided, require
   `Ready`; built as track H step 2 of [xrr_network_architecture.md](xrr_network_architecture.md#6-migration),
   run by `peer_live_held_with_ready.lua` and `redirect_keeps_barrier.lua` (host + one peer), not
   by eye †.
8. **Where the suspected defects of §1.4 are tracked** until T0 fixes them:
   [code_issues_to_revalidate.md](../../plans/code_issues_to_revalidate.md) is the existing home.
