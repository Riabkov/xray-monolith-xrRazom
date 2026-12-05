# xrRazom network and sync architecture

**Status: proposed; track A, part of track B, steps 1 (except the trade money), 2 and 3 of
[§6](#6-migration), step 5 (the sends by role, the `reach` column and the level-or-world mark) and
track G's pollers, the task verdict's reach, the stash's world-lifetime parked adds, the role
spots' world-lifetime tracking and the map-spot delta's reach of step 6,
track D steps 1 (the row flags) and 3 (the record writes), and track H steps 1 (stale requests
after a host save load), 2 (the live mark) and 4 (a relayed avatar's lag) are built.** This is the target model for the
network and sync layer: the rules every message, every sync domain and every peer-side write
follow, what enforces each rule, and the order in which the tree gets there. It joins the three
flaws [xrr_declared_message_semantics.md](xrr_declared_message_semantics.md) names (F1 the
envelope, F2 peer-side mutation, F3 convergence) into one model, gives F2 and F3 the depth that
doc gives F1, and places the other open designs as stages of it. Every claim about today's code
was read in the tree; † marks a claim about today's behaviour that was read but not seen in-game.

**What is built.** The session-structure refactor
([xrr_session_structure.md](xrr_session_structure.md)) landed two pieces of this model: the Stage 0
fixes (track A), and the direction and sender half of the envelope (track B) as the `dir` column
and the `XrrUp` / `XrrDown` contexts (`net/xrr_dispatch_ctx.h`). It also gave module state a
declared lifetime (`core/xrr_lifetime.h`), which several rules below now lean on. Step 1 of the
migration order (track E's behaviour fixes, except the trade money), step 2 (track G's four
streams) and step 3 (track D step 2: no row park drops on a clock) are built and not run in-game †;
so is the first commit of step 5 (track B: the sends overloaded on the role in `net/xrr_send.h`, and
a `reach` column holding each type's fan-out reach as it was, [§2](#2-the-envelope-f1)). Each still
owes its gate ([§6](#6-migration)). Of step 5, the reach unification of the fourteen split types is
built and its gate run for chat, `INTERACT`, `PEER_ANIM`, `PLAYER_TAG` and `PLAYER_EQUIPPED` in the
join window (the other nine types' join window not run †, [§2](#2-the-envelope-f1)). The level-or-world mark, a `scope` column,
the payload-claimed sender checks (E2) and the quicksave identity entry of A5 are built and each run
with host + one peer by its scripted test ([§6](#6-migration), B); A5's use-intent and `__dlg:`
entries were not built ([§8](#8-open-questions)). Track G's pollers of step 6 (the baseline moves
only on a sent report) are built and not run in-game †, with a residue left ([§8](#8-open-questions)).
Track G's `ARTIFACT_POS` chunking is built and run by its scripted test. Of track F, `FORCED_TASK`'s
`WORLD` reach is built and its transition case run by its scripted test, and the stash's parked adds
and the role spots' tracking end with the peer's world, each save-load case run by its scripted test
(C2), and `MAP_SPOT_DELTA`'s `WORLD` reach is built and not run in-game †. Track D step 1, the
client-only flags in every row and in the cut, is built and its join case run by its scripted test
(C1); its step 3, the record writes, is built and not run in-game †, with each row keeping its
`client_data`. Track H step 1, the one discard check in the dispatcher, is built and run by its
scripted test, and so is its step 2, the live mark: a peer is live only behind its `CLIENT_READY`,
which closes the in-flight barrier's hole (E5); neither is run by eye †. Its step 4, the upstream lag field on `PLAYER_STATE` that
the host's relay fills, is built and not run in-game †. Everything else is unbuilt. [§6.1](#61-the-gaps-behind-each-track) lists, per track, which of the gaps this design
was written against still exist in the code. The decisions this design once left open are
settled and marked **decided** or **withdrawn** where their rule is stated;
[§8](#8-open-questions) lists what is left: the unread items, the in-game
checks and the claims a decision rests on.

**Two facts about a peer's world that the rules depend on.** A peer rebuilds its world from the
host's rows on a join, on a same-level reload and on a host save load: `handle_load_level`
(`net/xrr_rpc_join.cpp`) takes its fresh-rejoin branch, which disconnects the peer's game and boots
a new one, so nothing of the old world survives, map spots included. A cross-level party
transition is the exception: the host sends no cut (`on_host_level_change`,
`net/xrr_net_level_change.cpp`, passes `with_cut` only for the same level), and the peer runs its
own level change and keeps its non-creature world. So state that is stale after a load can only be
state a peer carried across a cross-level transition, or drift inside one live world.

Binding throughout, from [code_architecture.md](../../guides/code_architecture.md#decisions-that-stand):
no layered architecture, no interface with one implementation, no registration map, the dispatch
switches stay, every migration step is a hard cut-over commit that deletes what it replaces.

## 1. The model

The topology does not change. One host, a star, the host's a-life is the world, and each peer runs
its own a-life holding copies at the host's ids
([world_sync_overview.md](../../guides/world_sync_overview.md#the-model)). What changes is that three
contracts become explicit, one per flaw, each with one enforcer:

| Contract | Rule in one sentence | Enforced by |
|---|---|---|
| **Envelope** (F1) | What a message *is* — direction, who it reaches, who sent it, which lifetime of an id it names — is declared once per row or fixed by the role type that sends it; handlers and call sites never re-decide it. A peer counts as live for a world only behind its `CLIENT_READY` for that world. | columns in `net/xrr_msg_table.h` (`dir`, `reach` and the level-or-world mark `scope` are built), sends overloaded on the role types, the `XrrUp` / `XrrDown` context the dispatcher builds (built), the peer's stage in `XrrPlayerManager`; the table fingerprint in `HELLO` |
| **Authority** (F2) | Every piece of state has one owner class. A peer writes only what it owns; a write to host-owned state is refused by the engine at the mutation *kind*, except where a refusal would also refuse the host's own apply (goodwill, the relation matrix, an NPC's infos other than `npcx_`), where the write lands on the peer's copy ([§7](#7-rejected-alternatives)); a peer changes host-owned state only through an intent the host runs as the acting player, and the host's change to the world is the answer. | one classifier per kind behind `bridge/xrr_bridge_<area>.h` gates; the sender carried by `XrrUp`; the per-kind markers the echo guards and the `npcx_` gate read; the route seams that keep a peer from applying a take, a gift or a drop before the host's fact |
| **Convergence** (F3) | A peer's copy of host-owned state is the host's own serialization, written to the peer's *record* and replaced on a snapshot; the client object is a view built from the record; a proven cause of drift is fixed where it arises, or bounded by the next snapshot. | one serializer per kind; snapshot receivers that reconcile to the host's set; a fact for a record still in transit waits with that record's row, and a fact for an object not yet online is applied at its spawn |

The three lock together, which is why they are one design:

- Authority defines the host-owned class. That class is exactly what a snapshot replaces (F3) and
  what a lifetime-tagged fact names (F1).
- The envelope resolves the sender once into the dispatch context (F1); the acting player is read
  from it (F2).
- An intent (F2) is answered by the host's change to the world, which reaches the peer as facts
  the envelope already declares (F1). The answers that exist stay, and no refusal message is
  added beyond a refused save, load or level request.
- The peer's stage (F1) is what keeps the host in a world until every peer's ready and live
  reports for it are in, so none can arrive from a world the host has left (F3).
- A rebuild (F3) is the join's snapshot domains, carried by rows the envelope already declares
  (F1).

The recurring move in every rule below: what a handler or call site used to decide for itself
becomes a column the dispatcher reads, a field in the frame, or a record the engine already owns.

## 2. The envelope (F1)

The envelope is designed in [xrr_declared_message_semantics.md](xrr_declared_message_semantics.md)
§4. Its rules, named so the sections below can cite them, with the two this doc amends marked:
**E1** the `dir` / `relay` / `rel` columns enforced by the dispatcher — `dir` built; `rel` and
`relay` **withdrawn** for a `reach` column and sends overloaded on the role, below, both built
with the reach unification and the level-or-world mark; **E2** the sender resolved once from the connection and carried by the
dispatch context (§3 A6) — built, with the check of a payload-claimed sender, below; **E3** the
`RESULT` row, a per-request token and one pending table on the peer — **withdrawn**: an intent is
answered by the host's change to the world, and no refusal message is added beyond a refused save,
load or level request (§3 A2); **E4** delivery classes
(reliable edges from hooks, stamped unreliable state with one stale check, pollers that move their
baseline only on a successful send); **E5** the section crc on bare-id facts and the world epoch
echoed in two messages — both **re-cut**, below and in [§6](#6-migration) track H; **E6** the
relay frame — **withdrawn** for one lag field on the relayed `PLAYER_STATE`, built
([§7](#7-rejected-alternatives), [§6](#6-migration) track H step 4).

**E1: what is built.** The `dir` column is in the table and hashed into the fingerprint (33 rows
`UP`, 98 `DOWN`, 43 `ANY`). Direction is enforced by where a case sits, not by a pre-gate: each
domain's switch is cut into an up half and a down half, `dispatch_typed` (`net/xrr_net_rpc.cpp`)
runs one chain by role, and a type with no case on the running role is logged once and dropped.

**E1: why there is no `relay` column.** A `RAW_*` relay runs in the dispatcher after the
handler returns, forwards the bytes unchanged and is unconditional. Of the hand-written relays
(about fourteen call sites of `xrr_relay` / `xrr_relay_unreliable`, `net/xrr_send.h`, in
`net/xrr_rpc_player_sync.cpp`, `net/xrr_rpc_world.cpp`, `sync/xrr_vehicle_sync.cpp`,
`sync/xrr_wounded.cpp` and `sync/xrr_mounted_gun_sync.cpp`) only `INTERACT`'s passes all three
tests:

- **Conditional:** `PLAYER_DIED` relays only when `apply_player_died` succeeds; `PLAYER_TAG` and
  `PLAYER_CHAT` only when the wire applies.
- **Order-sensitive:** `ACTOR_SHOTS` and `WPN_STATE_EDGE` relay before the apply, so the apply's
  own hit and death sends reach peers after the shots.
- **Rewritten:** the grenade throw relays a modified copy, to the thrower too.
- **Both reliabilities:** `VEHICLE_STATE` relays an edge reliably and state unreliably;
  `PLAYER_STATE` and `MOUNTED_GUN_STATE` relay unreliably. The dispatcher cannot pick the class
  without `rel` or a receive-side reliable flag in `XrrRawMessage`.

A column that one row can honour is worse than none, so every relay stays in its handler. The
reach mismatch a declared relay would have fixed is closed by the `reach` column below.

**E1: sends are overloaded on the role, and the row declares reach — decided; the sends and the
column are built, not run in-game †.** Measured on the tree before it: fifteen routing primitives on
`XrrNetManager` and 309 send sites, 30 of them in 19 files calling `XrrRpcDispatcher::send_reliable` /
`send_unreliable` / `broadcast_reliable` directly (the join-bulk chunkers, `sync_join_all`, the rows
cut), and six places that hand-roll a plain loop over the peers. Two findings decide the form:

- **Reliability is already uniform.** Three of the 174 types are sent both reliably and
  unreliably (`PLAYER_STATE`, `VEHICLE_STATE`, `ARTIFACT_REVEAL`), each a deliberate stream and
  edge. A `rel` column would declare what does not go wrong, so it is withdrawn
  ([§7](#7-rejected-alternatives)).
- **Reach is where the sites disagree, and it belongs to the type.** Thirteen player types go
  to Ready peers when the host sends its own copy and to Connected peers when it relays another
  peer's: `PLAYER_STATE`, `PLAYER_EQUIPPED`, `PLAYER_DIED`, `PEER_ANIM`, `ACTOR_SHOTS`,
  `WPN_STATE_EDGE`, `PLAYER_TAG`, `PLAYER_CHAT`, `PLAYER_GRENADE_THROW`, `INTERACT`,
  `WOUNDED_STATE`, `VEHICLE_STATE`, `MOUNTED_GUN_STATE`. A fourteenth, `DETECTOR_BEEP`, has a
  split reach of its own: its up handler (`xrr_handle_detector_beep_up`,
  `sync/xrr_artifact_sync.cpp`) loops every peer with a direct unreliable send. Only `ITEM_STATE` picks its reach per object (`item_state_reach`,
  `sync/xrr_item_facts_host.cpp`).

The form, as built (`net/xrr_send.h`,
[code_architecture.md](../../guides/code_architecture.md#the-sends)):

- **The role type picks the direction.** The sends are free functions overloaded on `XrrPeer`
  and `XrrHost` (`core/xrr_roles.h`). About two thirds of the send sites already held one
  (about 205 went through `host.net` or `peer.net`); the rest sent through a manager pointer or a
  bare manager reference, the older writer convention, and each of those writers now takes the
  role as a parameter, a connection, or neither and sends through the role-agnostic helper. The
  forms: `xrr_send(peer, type, payload)` goes up to the host, `xrr_send(host, type, payload)`
  fans out to the row's reach, `xrr_send_except(host, exclude, …)` skips one connection, and
  `xrr_send_to(host, netid, type, payload)` goes to one peer. The peer send and the host fan-out
  have an `_unreliable` twin. There is no base class and no virtual call: the compiler picks by
  the argument's type, and the role structs stay proofs. Where the proposal differs from what
  was built:
  - `xrr_send_to_conn` / `xrr_send_to_conn_unreliable` take a connection and no role, because the
    join bulk, the rows cut and the replies to one request hold only a connection.
  - `xrr_send_any(type, payload, originator)`, which asks the accessors, takes the originator: the
    host's fan-out skips it, which `route_any_to_any` did.
  - The relays forward the raw packet uncounted through `xrr_relay` / `xrr_relay_unreliable`, to
    the reach of the row its type byte names (below).
  - Every reliable send returns `bool`; the unreliable sends and the relays return nothing.
  - Two direct dispatcher calls stay: `HELLO` (`xrr_send_hello`, sent on the network poll thread
    before a role exists) and `SESSION_RESET` (`notify_and_close_peer_links`, which reaches
    departing peers).
- **A `reach` column** in the table (`READY`, `WORLD`, `CONNECTED`, and `NONE` for a type the host
  never fans out; a fan-out of a `NONE` row logs once and sends nothing) says who a host fan-out of
  the type goes to. It is hashed into the table fingerprint beside `dir`. There is no
  `PER_OBJECT` value: `ITEM_STATE`'s row is `WORLD`, and its one site, `send_item_fact`
  (`sync/xrr_item_facts_host.cpp`), narrows per object with `xrr_send_reach`. As built the
  column held each type's host fan-out reach as it was, so no recipient set changed †.
  **Unification: built.** Run with host + one peer (the scripted suite) and host + two peers
  (`tools/xrr_test/tests/reach_unification_3p.lua`). In the join window a joining peer gets chat
  from the host and from another peer (`CONNECTED`), `INTERACT` from both once world-subscribed
  and none before (`WORLD`), `PEER_ANIM` from neither (`READY`), every `PLAYER_TAG` sent in its
  window (two relayed from the other peer, one from the host) and the gear changes both sent
  (`PLAYER_EQUIPPED`: four sent, at least four received; the host's seed at avatar spawn can add
  one), both `CONNECTED`. In steady state the relays
  reach the other peer with no echo for chat, `INTERACT`, `PEER_ANIM`, shots, wounded edges,
  weapon edges and gear. Not run †: the join-window behaviour of relayed `PLAYER_STATE`,
  `PLAYER_DIED`, `ACTOR_SHOTS`, `WPN_STATE_EDGE`, `PLAYER_GRENADE_THROW`, `WOUNDED_STATE`,
  `VEHICLE_STATE`, `MOUNTED_GUN_STATE` and `DETECTOR_BEEP`.
  One measured consequence of `INTERACT`'s `WORLD` reach: the host's campfire toggles during a
  world load go to a world-subscribed joining peer, which queues them until its first live
  frame. The relays take no reach; they read the row of the
  packet's type, so the host's own copy and a relayed copy of a type reach the same peers. The
  fourteen split types took one value each ([§8](#8-open-questions) item 2);
  `DETECTOR_BEEP`'s loop over the peers became a relay excluding the sending connection. The old
  relay comment, "a relayed packet is what a mid-join peer still needs", described an exemption
  that was never designed: the ready filter was added to the host's own fan-out and the relays
  kept reaching every peer. Of the fourteen it held for chat and tags, which nothing seeds, and for
  gear changes, which a joiner parks per netid until the avatar spawns
  (`defer_player_equipped`); those rows now declare `CONNECTED`. The column governs fan-outs and relays only: a send to one peer and a per-peer
  loop that picks its recipients itself † keep their choice in the call.
- **Each host → peer type is level-scoped or world-scoped — built and run.**
  `tools/xrr_test/tests/scope_survives_transition.lua` (host + one peer, a cross-level
  `LOAD_LEVEL`): `CONTAINER_READY` was dropped, `FORCED_TASK`, `MAP_SPOT_DELTA`, `SQUAD_REGISTRY`,
  `ACHIEVEMENT_EARNED` and `ITEM_SPAWN` were kept and applied on the new level, and every dropped
  type was a `LEVEL` row. `QUEST_REWARD` kept, and its item arriving once after the peer goes live,
  is covered by the same test, not yet run †. Not run †: a real task ending on the peer from a surviving verdict, the
  achievement's reward path, the `FORCED_TASK` host-reload hazard and the `STASH_REMOVE` backpack
  return below, and the other `WORLD` rows across a transition. Every row
  carries a `scope` column, `LEVEL` or `WORLD` (`net/xrr_msg_table.h`), generated into a constexpr
  table (`xrr_make_scope_table`, `net/xrr_net_rpc.cpp`) and hashed into the table fingerprint. Only
  the peer reads it: in `is_dropped_by_watermark`, a cross-level `LOAD_LEVEL` drops every message
  queued ahead of it except the `WORLD` rows, which apply at the peer's first live frame. It affects
  nothing the host sends after its `LOAD_LEVEL`, nor the fresh-rejoin branch, which drops everything
  queued. `UP` rows and `jf=1` rows (a `jf=1` copy queued ahead of `LOAD_LEVEL` has already run when
  the watermark moves) are `LEVEL`. Eighteen rows are `WORLD`: the item facts, the world objects
  and fixtures, `STATIC_RELEASED`, `DESTROYABLE_DESTROY`, `EXPLOSIVE_EXPLODE`, `LOGIC_SECTION`,
  `VEHICLE_DAMAGE`, `ANOMALY_ZONES_SYNC`, `FORCED_TASK`, `MAP_SPOT_DELTA`, `SQUAD_REGISTRY`,
  `ACHIEVEMENT_EARNED` and `QUEST_REWARD`. Why the rows that need a reason carry their mark:
  - `CONTAINER_READY` is `LEVEL`: it answers one peer's open of a container on the level it is
    leaving, and applied late it would mark that container synced and run the trader and treasure
    hooks on an id of the old level (`xrr_receive_container_ready`).
  - `FORCED_TASK`: no bulk closes a task for being absent (`OnJoinTask`), so a dropped verdict is
    lost; `OnForcedTaskState` returns on a task it does not hold, and `JOIN_TASK_BULK` carries only
    tasks in progress. The survivor and the bulk have no fixed order: the bulk runs as it arrives,
    the survivor at the first live frame. Hazard †: a peer's own verdict reaches the host's
    `OnForcedTaskState`, which re-sends it before the host's task manager consumes it; a host that
    changes level in between reloads with the task in progress (`forced_status` is not saved), so
    another peer's surviving copy ends a task the host's bulk still lists. The host's own verdicts
    are sent from `task_callback` after the task has ended, and do not hit it.
  - `MAP_SPOT_DELTA`: the join bulks are add-only, so a dropped remove leaves a stale spot; every
    apply is guarded by `HasMapLocation` or the tracked sets, and a role add whose NPC is not here
    parks. New with this mark: a surviving `STASH_REMOVE` for a stash this peer packed up, which
    the drop used to discard, now returns the backpack (`s_pending_removal` lives for the session)
    into the actor at the first live frame. That can be before the host has handled the peer's
    `CLIENT_READY`, so the backpack meets the known gap "an `ADD` recorded before `CLIENT_READY` is
    recorded without a promote" †. The row's `WORLD` reach widens that to a remove sent during the
    peer's load.
  - `SQUAD_REGISTRY`: `diff_and_broadcast` advances a ready peer's tick past a fan-out, so a dropped
    delta is never in `emit_join_bulk`'s catch-up; the upsert, move and remove are idempotent.
  - `ACHIEVEMENT_EARNED`: `JOIN_ACHIEVEMENTS` re-seeds only the unlocked bit, so a dropped copy
    loses the reward path: the faction unlocks three rewards write to `axr_main.config`, the
    `actor_on_achievement_earned` listeners, the news line. `already_unlocked` guards the late
    apply. A survivor is parked with `JOIN_ACHIEVEMENTS`, as below, so its reward runs before the
    bulk sets the bit and Iron Curtain's money is not overwritten by the restore †.
  - `QUEST_REWARD`, `STAT_INCREMENT` and `MONEY_TRANSFER`: the peer parks each until this world's
    progress restore. The host sends the restore (`restore_peer_session_state`, `player/xrr_peer_proxy.cpp`)
    when it handles the `CLIENT_READY` the peer sends at its actor spawn, and it SETs money, rank,
    reputation and statistics, so a credit applied ahead of it would be overwritten. While the
    per-world latch `XrrWorldEntry::progress_restored` is unset, `peer_parks_credit`
    (`net/xrr_net_rpc.cpp`) parks the raw message, and behind any already parked; one behind a held
    `LOAD_LEVEL` is held with it instead, as the actor-state hold does. The `PEER_STATS` restore, the
    second of the restore's absolute sets, sets the latch, and
    `XrrNetManager::replay_parked_credits` dispatches the parked ones right after that frame's
    `dispatch_pending`. `handle_load_level` clears the latch and keeps the list, since a redirect can
    deliver a second `LOAD_LEVEL` before the restore, and puts the latch back when the ChangeLevel is
    refused; a save load drops the list with the queued backlog, and a session end drops it
    (`XrrWorldEntry::reset`) †. A replayed reward's items and
    effects arrive once; the relayed effects of `REWARD_CAPTURE`
    (`xrr_patch_quest_story_effects.script`) and `xrr_give_psi_helmet` act on `db.actor` and none
    reads the level. The item's `ADD` follows the restore, so it finds the avatar spawned; an avatar
    not yet online leaves the row to `host_materialize_avatar_inventory`'s lease branch †. A
    `@give_letter` reads the unlocked notes after `JOIN_ENCYCLOPEDIA`, which is sent before the
    restore †. None of the rows carries an object id.
  - `INTERACT` reaches `WORLD` and is scoped `LEVEL`: a replayed press is not idempotent, and
    `JOIN_INTERACTABLES` re-seeds campfires.
  - `LEVEL`, because a late apply is unsafe: `HOST_FACTION_SET` (a late apply changes the peer's true faction
    before `DISGUISE_RESTORE` arms its reporter, and the new Lua VM's first poll then seeds
    `last_sent_true` with the new faction instead of reporting it, so the host's `pd->faction`
    stays old, `xrr_patch_disguise.script`); `ITEM_INTENT`, whose only host → peer copy is `GIVE`
    (the transfer form names a host id whose item sits in the recipient's avatar, and a transfer
    into an avatar clears `flCanSave` (`sync/xrr_possession.cpp`), so the host's own level change
    discards it; a late apply would claim that id on the new
    level through `xrr_claim_host_id`); `ENTITY_RELEASED` (a mirror's record is spawned with
    `flCanSave` cleared, `mirror/xrr_mirror_spawn.cpp`, so the
    peer's ChangeLevel loses them anyway, and a late teardown would act on whatever registers at
    the id on the new level).
  - `GAME_NEWS` and `PLAYER_CHAT` are `LEVEL` too: each is a line about the level left.

  The mark closes the drop window only and changes no reach. `SQUAD_REGISTRY` reaches `READY`,
  so a copy the host sends from a peer's `clear_ready` to its
  `CLIENT_READY` still skips that peer, and its catch-up repairs that window. `QUEST_REWARD`,
  `STAT_INCREMENT` and `ACHIEVEMENT_EARNED` reach `WORLD`; they and `MONEY_TRANSFER` are parked
  until the restore ([§8](#8-open-questions) item 2) †.
- **Reliability stays in the function name** (`xrr_send` / `xrr_send_unreliable`, `xrr_relay` /
  `xrr_relay_unreliable`), so the standing "don't merge a pair into one with a bool"
  ([code_architecture.md](../../guides/code_architecture.md#decisions-that-stand)) holds.
- **The tidy that landed with it.** `send_up_or_fanout` and `route_any_to_any` are one function,
  `xrr_send_any`. `relay_player_state_to_all_except`, which also relays vehicles and mounted guns,
  is `xrr_relay_unreliable`; the wrapper `relay_reliable_to_others` is gone. The direct
  dispatcher sends go through the sends, except the two above. Of the six hand-rolled loops,
  `ENTITY_OFFLINE`'s is folded into `xrr_send`; `DETECTOR_BEEP`, `DISGUISE_MIRROR`,
  `ALIFE_ENTITY_ONLINE`, the `JOIN_DIFFICULTY` resync and `SESSION_RESET` stay loops, because
  their recipients match no fan-out: they reach departing peers, or exclude by netid. One defect surfaced and is not fixed:
  `xrr_handle_artifact_reveal_up` (`sync/xrr_artifact_sync.cpp`) relays a peer's 500 ms
  unreliable keepalive as a reliable broadcast †; the host cannot tell the keepalive from an edge
  without a payload change.

E4's stream moves do not depend on this.

**E2: what is built, and what is left.** On the host, `dispatch_typed` resolves the connection's
netid once and hands it to the handler as `XrrUp::sender`; a connection with no player record is
dropped before any handler runs. The per-handler resolutions are gone.

**E2: the payload-claimed sender — built and run.** A netid the *payload* names as its
sender is a claim; the connection is the truth. Every up handler that acts on one refuses the
message unless it equals `up.sender`, with one `xrr_sent_by` line (`player/xrr_player_manager.cpp`)
after the read and before the first apply or relay, so a forged raw relay is neither applied nor
forwarded. There is no central check: the claim sits at offset 0 in most types and behind a
sub-op byte in the rest. The one read ahead of the handlers, the `PLAYER_STATE` coalescer in
`XrrRpcDispatcher::dispatch_pending`, keeps the newest sample per payload netid; on the host a sample
whose netid is not its connection's player stays out of it and is dispatched to be refused, so a
forgery with a newer seq cannot drop that player's real sample. Not run †: the forgery has to
land in the same frame as the real sample. Checked, by type:

- `net/xrr_rpc_player_sync.cpp`: `handle_player_state` (`PLAYER_STATE`), `handle_player_equipped`
  (`PLAYER_EQUIPPED`), `handle_player_grenade_throw` (`PLAYER_GRENADE_THROW`), `handle_player_died`
  (`PLAYER_DIED`), `handle_peer_anim` (`PEER_ANIM`, read in the up handler since `apply_peer_anim`
  is shared with the down side), `handle_actor_shots` (`ACTOR_SHOTS`), `handle_weapon_state_edge`
  (`WPN_STATE_EDGE`), `handle_player_tag` (`PLAYER_TAG`, the owner peeked ahead of the shared
  `xrr_tag_apply_wire`; owner 0, the host's tag, is refused from a peer).
- `net/xrr_rpc_alife.cpp` `host_npc_killed` (`PEER_NPC_KILLED`); `net/xrr_rpc_join.cpp`
  `handle_peer_character_select` (`PEER_CHARACTER_SELECT`); `sync/xrr_artifact_sync.cpp`
  `xrr_handle_detector_beep_up` (`DETECTOR_BEEP`); `sync/xrr_corpse_sync.cpp`
  `xrr_handle_corpse_drag` (`CORPSE_DRAG`); `sync/xrr_destroyable_sync.cpp`
  `xrr_handle_peer_destroyable_hit` (`PEER_DESTROYABLE_HIT`); `sync/xrr_heli_sync.cpp`
  `xrr_handle_peer_heli_hit` (`PEER_HELI_HIT`); `sync/xrr_wounded.cpp` `xrr_wounded_handle_msg`
  (`WOUNDED_STATE` enter and exit, beside the rescue request and result it already checked).
- Checked before: `CLIENT_READY`, `PEER_NPC_HIT`, `PEER_NPC_USE`; `VEHICLE_SEAT` compares its
  occupant itself, and `ID_LEASE_REFILL` logs a mismatch and uses `up.sender`.

`host_give_item` (`net/xrr_net_rpc.cpp`) does not check: it reads the giver from `up.sender` and the
giver's nick from `peer_nickname`, since the item leaves that avatar and the forward is rebuilt.
Fields that name another player are left alone: hit, push, money, gift and script-event targets,
the rescuer and rescue target, a seat occupant of 0. A peer does not check the host's copies.
Four types carry a sender claim that selects nothing and stay unchecked: `PEER_ACTOR_HIT`
(`xrr_handle_peer_actor_hit_up` forwards the attacker to the target, whose apply ignores it),
`MONEY_TRANSFER` (the claimed netid and nick are forwarded to the target and shown there †; a
refund goes to `up.conn`), `FORCED_TASK` (printed by Lua †) and `PLAYER_CHAT` (the netid is
discarded and the nick shown †). The displayed nicks of money, chat and a forwarded gift are claims a netid check does
not cover; the gift's is now the host's.
The refusal logs `![xrRazom] <type> refused: names <claimed>, sent by <real> (logged once per
connection)`, once per connection and type name, so a forged stream does not log at its send rate.
An unmodified client always writes its own netid, so this is hardening. It stops a connected peer
naming another player; a netid forged at `HELLO` is not covered.

Gate: `tools/xrr_test/tests/forged_sender.lua` (`.\test.ps1 -Test … -Peer`, also the last world of `base_pass`, since the once-per-connection
log would hide a later test's refusal):
the peer sends each checked type naming the host with `xrr_test_forge_sender`; the host logs one
refusal per type, none of the "no avatar" / "no proxy" / "unknown peer" lines an apply naming the
host would leave, and no refusal of the peer's own traffic. Run with host + one peer: each of the
sixteen forged types was refused once and not applied, and the `base_pass` tests before it and a
three-player run logged no refusal of a legitimate message. Not run †: that no forged copy is
relayed, which needs a second peer forging, and forgery with three players.

**E5: a peer is live only behind its `CLIENT_READY` — decided; the echoed epoch is withdrawn
for it.** The two staleness gaps the echo was adopted for are peer → host: a `PEER_LIVE` in flight
when a `LOAD_LEVEL` goes out re-marks the peer live, and a `CLIENT_READY` from the discarded world
passes the level-name compare after a same-level save load. Neither can start while the in-flight
barrier holds: `xrr_level_any_peer_in_flight` (`net/xrr_net_level_change.cpp`) refuses a host
transition, a host save load and a peer's level request until every peer with a character is
live, and `CLIENT_READY` and `PEER_LIVE` are reliable and ordered on one connection, so both are
consumed before any `LOAD_LEVEL` is sent. A peer has its character before its first world load
(`handle_peer_character_select` sets it ahead of the `LOAD_LEVEL`).

The barrier had one hole, and it was the stage, not the wire. It is closed (track H step 2, built,
run by its scripted tests); the rule stays. `XrrPlayerManager::mark_live` moved a `Joining` peer to
`LiveUnready`, which `is_live` counted as live. A `PEER_LIVE` reaches a `Joining` peer in two ways:

- **Behind a redirect.** Before this step `handle_client_ready` answered a wrong-level
  `CLIENT_READY` with `clear_ready` and a re-sent `LOAD_LEVEL`; the `PEER_LIVE` the peer sent for
  the wrong-level world followed and opened the barrier the redirect had just armed. The redirected
  boot's `CLIENT_READY` and `PEER_LIVE` were then still to come, so a host save load or transition
  could cross them, which is how both gaps above became reachable.
- **Past a held `CLIENT_READY`.** `host_holds_client_ready` parks the `CLIENT_READY` while the
  item m_data prime is pending, and before this step `dispatch_typed` held nothing else, so the
  peer's `PEER_LIVE` was handled first and the barrier opened before the peer's avatar, lease and
  gear existed on the host.

An echoed number does not close the second, since both messages belong to the current world, and
closes the first only if it counts per peer and per `LOAD_LEVEL`: a redirect re-sends `LOAD_LEVEL`
inside one host world, so a number bumped at each level change and save load passes the stale
`PEER_LIVE`. The tree has no host world number either; `s_world_gen` (`core/xrr_id_space.cpp`) is
the peer's own counter. So the rule is on the stage: `LiveUnready` goes, a `PEER_LIVE` for a
peer whose `CLIENT_READY` is held is held behind it, and a `PEER_LIVE` for any other `Joining`
peer is dropped. No wire change (track H step 2, built, run by its scripted tests).

What stays as it is: the dispatcher watermark (`xrr_msg_queue_drop_preceding`, read through
`is_dropped_by_watermark`), the host's per-peer report discard (`begin_report_discard`,
`host_client_ready_passes_discard`), the `CLIENT_READY` level-name compare, which is a repair
(up to three redirects with a re-sent `LOAD_LEVEL`) and not a staleness check, and the boot-flow
edits of the queue (`requeue_superseded_boot`, `purge_type(PEER_LEVEL_REQUEST)`).

What this leaves uncovered is host → peer: the watermark orders by arrival, so an unreliable
packet sent before a `LOAD_LEVEL` and delivered after it passes. An earlier amendment of this doc
closed that too with a `u16` epoch on every message and a `WORLD` / `LEVEL` / `NONE` column; it
is rejected ([§7](#7-rejected-alternatives)).

**E5: the section crc — withdrawn, not planned.** A crc on the seven bare-id facts does not close
the gap it was adopted for, two of the seven need nothing, and the case that is left has never
been logged; track H step 3 records it and the log lines that would reopen it.

[xrr_packed_reliable.md](xrr_packed_reliable.md) stays buildable under the four constraints of
semantics §5.1: nothing here reads `data[0]` before `enqueue`.

## 3. Authority (F2)

### 3.1 The three owner classes

Today's tree already has three classes, but only for the kinds somebody noticed. The flaw is that
membership is implicit, so an unknown kind lands in no class and diverges silently.

| Class | What is in it | Classifier today |
|---|---|---|
| **Host-owned** | Every entity that is not the peer's actor or its inventory; creatures' infos; the community matrix and personal (NPC ↔ player) goodwill; the essential pstor keys the host sends, less local task keys, a peer's own task fields and its own fetch roll; tasks; host-authored map spots; world fixtures' se data; the world clock | `host_owns` (`sync/xrr_entity_release.cpp`: a parent other than 0 and −1, a rows-owned or seed-owned parentless object, a host creature, squad or avatar), wrapped by `xrr_is_host_owned_entity(id)`; `xrr_is_host_creature_se`; for pstor, the host's send filter (`is_essential && !is_local_task_key`, `actor_pstor`), a replication filter rather than an ownership test, so no gate asks it (decided, [script authority gates §1](xrr_script_authority_gates.md#1-essential-pstor-keys)); `xrr_time_advance_blocked`. The matrix, personal goodwill and an NPC's infos other than `npcx_` have no peer-write gate (A1) |
| **Player-owned** | The peer's actor and the items in it (leased ids); its own goodwill ("own" scope); its stats, condition and progress blobs; per-player pstor keys (`sync/xrr_peer_pstor.h`); se data of its own items; `ui_` and the `kLocalInfoPortions` names (`net/xrr_info_filter.cpp`) | `xrr_is_own_actor_or_item`; for goodwill, a target that is the local actor (`xrr_on_community_goodwill_written`), where `XrrOwnGoodwillScope` only routes the write own or shared; `xrr::infofilter::is_local`; the PeerDb key set |
| **Shared by forwarding** | Community goodwill a peer's play changes ("shared" scope); actor info portions that are world facts; news | `xrr_on_community_goodwill_written` (`sync/xrr_relation_sync.cpp`) sends `PEER_GOODWILL` shared; `send_info_portion` (`net/xrr_rpc_join.cpp`) sends `JOIN_INFO_PORTIONS` through `xrr_send_any`. The peer sends up; the host applies to its own copy and fans out, so the host's copy is the one that counts. The two kinds fan out differently. Shared goodwill rides the write hook on the host's actor (`host_on_actor_goodwill` → `share_with_peers`, to every peer including the sender, as `RELATION_SYNC`); the hook serves the host's own writes too, so `xrr_handle_peer_goodwill` holds no relay. An info is re-sent per name after `InfoPortionApplyScope` closes in `handle_info_portion_payload`, filtered by `is_local`, to every peer but the originator; that one is a relay a row could declare, `HANDLER` because the host filters |

A player-owned write is made locally and replicated **up** as a fact (`PLAYER_STATE`, `ITEM_INTENT`
add / remove / mutate, `PEER_GOODWILL` own, `PEER_PROGRESS`, the pstor and mdata ticks). A
host-owned write on a peer is refused for the kinds A1's table names a gate for; for goodwill, the
relation matrix and an NPC's infos other than `npcx_` it lands on the peer's copy and nothing
reports it, by decision ([§7](#7-rejected-alternatives)). The classes stay; the first rule makes
membership explicit for every kind.

### 3.2 Rules

**A1 — Every mutation kind has one classifier and one gate, and a refused kind names what its
legitimate peer caller becomes.** A gate asks the kind's classifier and logs one budgeted line
naming the kind, as `xrr_client_alife_create_blocked` (`sync/xrr_entity_release.cpp`) already
does. The gate sits where the engine sees the write. Two placements, and they decide whether a
host apply can meet the gate:

- **A script entry point** — a luabind thunk or a Lua wrapper. A host apply never passes one: a
  handler calls the engine directly (`Die()`, `register_object`, `SetCommunityGoodwill`), so a
  script gate needs no apply exemption, and must have none — the callbacks a handler's apply fires
  (a death callback's loot spawn, a `+info` cascade in `xr_logic`, a task callback) are the peer's
  own scripts writing, and the gate refuses them exactly as it does today.
- **An engine setter** — `CInventoryOwner::TransferInfo`, for `npcx_` names only. The host's apply
  does pass it, so it asks its kind's apply marker (A6). The setter gates once planned inside
  `RELATION_REGISTRY` are withdrawn ([§7](#7-rejected-alternatives)).

| Kind | Class | Gate | Peer callers today → becomes |
|---|---|---|---|
| alife create / register | host-owned unless parented to the peer's actor | exists, script: the `xrr_gated_*` thunks (`alife_simulator_script.cpp`). The parented `spawn_item` overloads and `create_ammo` pass `id_parent == 0`; `register` exempts only an object whose parent is 0; `create(spawn_id)`, the unparented `spawn_item` and both `create_on_level` overloads refuse every call. Armed by the peer session | mods minting world objects → `WORLD_USE_INTENT` verbs; the peer's own items keep passing |
| release / destroy | host-owned | exists, script (`xrr_peer_release_blocked_se`) | `release_item_manager` is muted; a mod's own release → none known, logged |
| script health, ammo | host-owned | exists, script | streamed from the owner |
| `alife():kill_entity` | a host creature (`xrr_is_host_creature_se`) | built, not run in-game †, script: `xrr_gated_kill_entity` and the two overload thunks it serves (`kill_entity0`, `kill_entity1`, `alife_simulator_script.cpp`) ask `xrr_peer_kill_entity_refused` (`sync/xrr_entity_release.cpp`). A cheap extra: no caller exists in the repo, its tests, base Anomaly or the local GAMMA mods, so it closes no live gap. The live script-kill writers are refused on a peer too (decided, K1; built, not run in-game †): `CScriptGameObject::Kill` for a host creature or another player's avatar, asking `xrr_peer_script_kill_refused`, and the `cse_alife_monster_abstract:kill()` thunk for a host creature record, asking `xrr_peer_kill_entity_refused`. Nothing is forwarded. Shape: [script authority gates §3](xrr_script_authority_gates.md#3-a-peers-script-kill-of-a-host-creature-or-avatar) | `kill_entity`: none. Script kills: `dialogs_lostzone.kill_darkscape_stalkers` †, which the host runs as well, and a peer player's debug kill (`ui_debug_launcher`) → refused, logged |
| the switch flags from script | what the host pins: a host creature, a host squad (`xrr_is_host_squad_se`) or an avatar (`xrr_is_player_dummy`), one predicate (`host_pins`). Not `host_owns`: a box, fixture or item the peer holds goes online and offline by the peer's own actor's distance ([the model](../../guides/world_sync_overview.md#the-model)), and its flags are the peer's to write | built, not run in-game †, script: thunks for `alife():set_switch_online` / `set_switch_offline` (`alife_simulator_script.cpp`) and the setters `cse_alife_object:can_switch_online(bool)` / `can_switch_offline(bool)` (`xrServerEntities/xrServer_Objects_ALife_script.cpp`) ask `xrr_peer_switch_write_refused`; the setter is reached only by a method call on a class with no Lua override of the name, so on stalkers, monsters and squads (`se_stalker`, `se_monster`, `sim_squad_scripted` override both getters) no script call reaches it, and the class-table form `cse_alife_object.can_switch_offline(se, value)` raises "pure virtual function called" on every class (no static default); it serves the avatar, crows and traders, and no vanilla script calls it. xrRazom's own pins call the C++ members. Ungated, a known gap: the se virtuals `switch_online()` / `switch_offline()` (`luabind_virtual_dynamic_alife`), because the engine's own switch passes them into a Lua se class and back to its base and a script call cannot be told from that chain. `set_interactive` pins nothing and stays ungated | vanilla `bind_container` (boxes: pass), `utils_obj.switch_online` / `switch_offline` (the first is muted on a peer, for every id), `xr_effects.force_always_online` (a squad: refused), `safe_release_manager` (behind the release refusal), about fifteen GAMMA mods (seventeen mod folders in the local install, older versions among them; Hideout Furniture's workshop boxes pass, the rest, such as Cordon Poppy Field, Soulslike and Z.H.O.P.A., were not read one by one); `tasks_guide.npc_switcher` and `xr_effects.switch_offline` / `update_visual` use the ungated virtuals. xrRazom's `execute_destroy_callback` (`xrr_patch_client.script`) only ever holds ids the release gate let through |
| community goodwill (a player ↔ a faction) | toward the local actor: player-owned in the own scope, shared by forwarding otherwise; any other target: host-owned | none; the setter gate is withdrawn ([§7](#7-rejected-alternatives)). `xrr_on_community_goodwill_written` (`relation_registry.cpp`, after the write) is the share hook: it reports the stored, clamped value for `SetCommunityGoodwill` and the requested delta for `ChangeCommunityGoodwill`. A peer's write toward its own actor is forwarded (`peer_on_actor_goodwill`) and overwritten by the next `RELATION_SYNC`; one toward any other target stays on the peer's copy | a peer's condlist effects: forwarded, or muted (`xrr_in_condlist_effects`, `SUPPRESS_ON_PEER`). `xr_effects.set_gulag_relation_actor` writes toward NPCs; no base-Anomaly config calls it |
| community relation matrix (a faction ↔ a faction) | host-owned | none; the setter gate is withdrawn ([§7](#7-rejected-alternatives)). The host's hook `xrr_on_community_relation_set` runs in `RELATION_REGISTRY::SetCommunityRelation` before the write, on the host only, and sends a delta when the value changes. The full matrix goes to a peer at every avatar spawn, so at every `CLIENT_READY` (`xrr_send_community_relations_snapshot`). A peer's write stays on the peer until that snapshot or the host's own change of the cell | `game_relations.online_npc_on_death` stays registered on a peer (`patch_game_relations_avatar_killer`, `xrr_patch_common.script`, re-registers a wrapper) and runs for a mirror's death; with `alife/general/dynamic_relations` on it runs `change_faction_relations` → `set_factions_community_num` → `relation_registry.set_community_relation`, with the peer's own war, alliance and cease-fire news and its own `reset_goodwill` †. The host's delta is applied in C++ and replays none of that. `reset_all_relations` is muted (`constant_slots()`, `xrr_patch_client.script`) |
| personal goodwill (NPC ↔ player) | host-owned | none; the setter gate is withdrawn ([§7](#7-rejected-alternatives)). `RELATION_REGISTRY::SetGoodwill` and `ForceSetGoodwill` carry no hook. Host → peer is `RELATION_SYNC` (`host_send_relation_sync`, non-zero entries only: at the avatar spawn, after a peer's hit, after a community-goodwill apply onto the avatar) and the one-entry send at an NPC's online or community change (`xrr_send_npc_goodwill_on_online`, zero included). A host script write sends nothing until one of those | non-delegated dialog actions (`dialogs.set_enemy`, `dialogs.become_friend`, `dialogs_agr_u`, `dialogs_devushka`) and the condlist effect `lttz_set_squad_enemy_to_actor` (`dialogs_lostzone.script`): they land on the mirror only and the host never learns † |
| info portions on an NPC | host-owned | `npcx_` names: setter, `xrr_npc_info_write_blocked` (`sync/xrr_npc_info_sync.cpp`), which logs nothing, and `XrrNpcInfoSync` replicates them. Other names: no gate and not replicated; the widening is withdrawn ([§7](#7-rejected-alternatives)), and a corpse's body-search flags are derived on each machine (below) | `npcx_`: refused, nothing forwarded; `NPC_INFO_PORTION` stays `DOWN`. Other names: stay local, `UIInventory:LMode_TransferInfo`'s clear of a searched corpse's flag among them |
| info portions on the actor | `is_local` names: player-owned; the rest: shared by forwarding | exists. Open: the derived scene togglers ([quest_task_sync.md](../../guides/quest_task_sync.md#known-gaps)) are registered in `is_local` by name (below) | unchanged |
| essential pstor keys | host-sent: "essential" (`sync/xrr_pstor_essentials.cpp`) is a replication filter; local task keys, a peer's own task fields and its own fetch roll are the peer's | no refusing gate (decided, P2; not built). `pstor_apply_actor_var` calls the Lua `save_var` and `deserialize_quest_vars` is a host apply written in Lua, so a gate asking C++ would put a DLL → Lua → DLL round trip on every applied key. Instead the host's apply writes the table raw and carries deletes, and `XRR_PSTOR_SNAPSHOT_END` reconciles the keys the host no longer has. Shape: [script authority gates §1](xrr_script_authority_gates.md#1-essential-pstor-keys) | quest scripts → the host-owned task flow (`TASK_UPDATE`, A2). `xrr_drx_task_received` (`xrr_patch_quest_drx.script`) stays: it re-derives the host's value, and the up-diff never sends it |
| `se_save_var` on a host-owned id | host-owned (the peer's own items are player-owned and ride the item channel) | no refusing gate (decided, S3; not built). There is no `SE_DATA` message: items ride `INV_F_SE_DATA`, fixtures `WORLD_FIXTURE` `XRR_SEED_SE_MUTATE`, and every C++ apply calls the wrapper through `xrr_read_item_se_data`, exempted by `s_applying`. Instead every host apply of an item's se data replaces it, as a fixture's already does, and a peer's write to a fixture or host item logs one budgeted line. Shape: [script authority gates §2](xrr_script_authority_gates.md#2-script-data-on-a-host-owned-object) | mods marking fixtures (looted, used) → `WORLD_USE_INTENT` verbs, found by the line |
| squads, smart terrains | host-owned | the `xrr_peer_world()` returns in `CSE_ALifeOnlineOfflineGroup` exist; the Lua half stays a denylist row (A4) | — |
| actor money | player-owned, moved by `MONEY_TRANSFER` | exists | — |
| the clock, level change | host-owned | exists | — |

Enforced by: the gate functions, each a bridge entry point. A new kind without a gate is found by
the budgeted log line of the nearest existing one, or not at all — the compiler cannot enforce
completeness, and the doc says so.

Closes: a peer script's switch-flag write to what the host pins diverging silently (semantics §1
F2); a peer's script kill of a host creature or avatar (built, not run in-game †); `kill_entity`
is gated too, with no caller to close.
Stays accepted: se data is not refused (decided, S3, not built): "a peer's write to a fixture's se
data stays local until the host's next mutation"
([world_sync_objects.md](../../guides/world_sync_objects.md#known-gaps)), with every host apply
replacing and the peer's write logged
([script authority gates §2](xrr_script_authority_gates.md#2-script-data-on-a-host-owned-object)).
A peer's goodwill, relation-matrix and non-`npcx_` NPC-info writes land on its copy
([§7](#7-rejected-alternatives)), among them "peer-side Lua can still write its own community
matrix" ([player_sync.md](../../guides/player_sync.md#known-gaps)).
Does not close: a mod's redundant world *simulation* on the peer (A4 is for that).

**The local-info rule: decided, by name.** An actor info is local when its name is registered
(`xrr::infofilter::is_local`, `net/xrr_info_filter.cpp`): in `kLocalInfoPortions`, or from the
patch that knows the scene (`XrrPda():BlockInfoPortion`, which exists and has no caller). A name
that must stay local is found through the oscillation warning in the log. A rule by suffix is
withdrawn ([§7](#7-rejected-alternatives)): base Anomaly declares eighteen `_played` names and
builds twelve more at run time (`jup_b221_*`) †, and not all are voice-line latches:
`esc_space_restrictor_wait_trader.ltx` switches a restrictor on `esc_trader_hello_first_played`.
The four `esc_trader_*_played` names that are not local today (`hello_first`, `hello_return`,
`bye_garbage`, `bye_first_search`) are decided one by one after an in-game look
([§8](#8-open-questions)). One check goes with any widening of `is_local`: `block_is_shared`
(`xrr_patch_restrictor_logic.script`) reads the same classifier and treats a restrictor whose
effects are all local infos as local. †

**NPC infos: `npcx_` replicated and gated, the rest local — the widening is withdrawn**
([§7](#7-rejected-alternatives)). `XrrNpcInfoSync` replicates the `npcx_` names, and
`xrr_npc_info_write_blocked` refuses a peer's write of one to a host creature, with nothing
forwarded: a forward would dismiss the host's companions, since vanilla
`motivator_binder:net_spawn` (`xr_motivator.script`) clears `npcx_is_companion` and
`npcx_beh_cannot_dismiss` on every stalker whose `companion` se var is not set, and it runs on a
peer for every mirror that spawns. `XrrNpcInfoSync::send_snapshot` skips dead NPCs, because a dead
companion is no longer the host's companion. The one other family base Anomaly uses is the
body-search flags: `UIInventory:LMode_TransferInfo` reads the `[logic] known_info` of the NPC
section's `custom_data`, which three corpses declare (`labx16_ghost`, `dar_corpse_kalugin`,
`dar_corpse_ecolog_guard`, five flags); the repo's layers add no family, and no script of a local GAMMA
mod is known to add one †, GAMMA's `.ltx` and all.spawn not searched. A peer derives those flags itself: the dead
branch of `motivator_binder:net_spawn` runs `setup_known_info` from the spawn ini while the
binder's `loaded` is false, which it stays on a mirror, since creature rows strip `client_data`
(`xrr_write_creature_rows`) †. Accepted: a corpse searched on one machine grants its flag again
on another, a fresh peer's copy of a corpse the host searched included, which is harmless because
the actor info it grants is shared by forwarding, so every player already holds it. Four paths
write an NPC's infos past the gate and stay unreplicated: a document an NPC picks up
(`CInfoDocument::OnH_A_Chield`), `alife():give_info` and `alife():disable_info` with an NPC id,
and `CUIActorMenu::InitDeadBodySearchMode` (`ui/UIActorMenuDeadBodySearch.cpp`), which transfers
a corpse's whole registry and clears it, unreachable while `ui_inventory` cancels the engine's
actor menu †.

**A2 — A peer's change to host-owned state is an intent, and the host's change to the world is its
answer; an intent applies nothing before it, or applies first with a refusal that is unreachable
or cheap.** Two kinds of `UP` row:

- **Intents**, answered by the world change: the `ITEM_INTENT` ops that cross an ownership boundary
  (take, give, put, sell, drop), `WORLD_USE_INTENT`
  (`xrr_use_intent.request` → `handle_use_intent`, `net/xrr_rpc_world.cpp` → Lua `dispatch`),
  `QUEST_ACCEPT` including the `__dlg:` pseudo-ids of `xrr_dialog_delegate.run_on_host`,
  `MONEY_TRANSFER`, the save, load and level requests, map-mark add, teleport, time advance. The
  use-intent `resolve` poll (every 0.5 s, 12 s timeout, `xrr_use_intent.script`) stays: its
  `resolve` is a pure read of replicated state, which is the peer watching for the world change.
- **Upward facts**, unanswered: `PLAYER_STATE`, `PEER_NPC_HIT`, `PEER_GOODWILL`, `PEER_PROGRESS`,
  the blobs and ticks. They report player-owned or forwarded state; a result per hit would be
  bandwidth for nothing. `PEER_NPC_KILLED` is a report too, sent after the mirror died, not an
  intent: the peer's death callback (`sync/xrr_alife_send.cpp`) sends it when a mirror dies on the
  peer by a path other than the peer's own hits, which mirrors do not take: a crow the peer shot,
  and any local death that is not a script kill, since a peer's script kill of a host creature is
  refused (A1, built, not run in-game †). It stays (decided). `host_npc_killed`
  (`net/xrr_rpc_alife.cpp`) refuses an offline, dead or invulnerable victim with no log line, and
  credits the avatar of the netid in the payload, which E2 checks against the connection.

An intent takes one of two shapes. Most are **pessimistic**: the peer applies the change when the
host's fact lands, as a client-server game does — a take, a gift, a drop, the save, load and
level requests, map-mark add, teleport, time advance. The others **apply first**, and each has a
refusal that is unreachable or cheap: a put and a sell (below), the quest accept, the anomalous
stash and campfire placement, `PEER_STASH_DEPLOY`, the lamp refuel, scavenge, the companion order
cycle †. One intent was neither rare nor cheap and got a real fix in track E:
`wpo:replace_part` on a slot another player changed spent the part and showed success. It applies
nothing before its `resolve`, but `replace_landed` (`mod_patches/xrr_patch_wpo.script`) resolved on
the slot changing to any value, so another player's swap read as the peer's own. Built †: it
resolves true only when the slot holds the requested condition and false on any other value; two
misreads are left ([peer_world_actions.md](../../guides/peer_world_actions.md#known-gaps)). The
answers that exist stay, by name: `MONEY_TRANSFER`'s `REFUND` (the sender debits before sending,
and the host refunds when the target is gone), `NPC_LOCK_RESULT` (it is the grant, since the lock
fan-out excludes the sender), the vehicle seat answer, and `xrr_restate_item_to_sender`. The quest accept stays optimistic, so the quest_task_sync gap "the peer still gives
a task locally on its own accept" stays open; an optional cheap repair is recorded: when
`OnQuestAccept` errors on the host, the host sends the requester the existing `FORCED_TASK` with
the cancelled state. Two points, both settled:

- **Which item ops it covers.** §3.1 files `ITEM_INTENT` add / remove / mutate as upward facts —
  a peer's report on its own inventory, which is the standing decision in
  [item_sync.md](../../guides/item_sync.md) — and they stay facts. The ops that move an item
  across an ownership boundary are intents, and they are not alike today
  ([§6.2](#62-how-real-the-refusals-are)). A take and a gift already predict nothing: the peer
  waits for the host's move, with the in-flight mark (`sync/xrr_possession.cpp`) as its pending
  entry. A put, a sell and a drop move the peer's copy first; a `REMOVE` follows a drop's intent,
  and followed a put's and a sell's until track E. **Decided: a drop is routed as a gift is; a put and a sell stay local-first, with a put-back on
  refusal.**

  **The drop. Built and run by script on base Anomaly** (`drop_routed.lua`,
  `drop_refused_by_host.lua`, `drop_on_death.lua`, `drop_answer_across_transition.lua`, host + one
  peer; `drop_routed_3p.lua`, host + two peers); what they leave unrun is marked † below and in
  [item_sync.md](../../guides/item_sync.md#drops). The peer sends the intent and moves nothing. The host
  answers the sender on every arm of its handler, at once and to the sender alone: a granted drop
  with an `ITEM_MOVE` to the ground, a refusal with the restate (`xrr_restate_item_to_sender`),
  which says "still yours" or retires the copy. The other peers get the ground `ITEM_SPAWN` as
  before, and the sender stays excluded from it (`xrr_suppress_world_item`, pushed only after a
  granted drop and only for an item that rides the world channel): that spawn carries the host's
  se blob, whose `m_data` half would clear the item's entries on the sender's copy. The peer's
  `REMOVE` now follows the host's move, as it does after a gift (the
  `xrr_verb_is_moving_own_item` arm of `xrr_on_actor_item_drop`): the avatar no longer holds the
  item and the `REMOVE` destroys nothing, but it erases the PeerDb row of a promoted item. With
  that goes the untracked ground copy a dropper kept when the host could not honour the drop. This
  is vanilla's own model
  ([alife-objects-ids.md](../../engine/alife-objects-ids.md#ownership-and-events)): a client
  sends `GE_OWNERSHIP_REJECT` or `GE_TRADE_SELL` and moves nothing,
  `xrServer::Process_event_reject` decides and broadcasts to everyone, the sender included, and
  `CActor::OnEvent` drops only on that broadcast; a refusal is silence. A peer's drop is
  local-first today only because its in-process server grants the reject at once. In xrRazom
  the gift is the precedent for a move out of the peer's own inventory: `xrr_move_item`
  (`sync/xrr_possession.cpp`) allows one the host stated. A drop gains one round trip, as a
  take has. For the drop this replaced the local-first behaviour
  [item_sync.md](../../guides/item_sync.md) described, which was not among that guide's standing
  decisions.

  **A put and a sell.** They stay local-first: the peer moves its copy at once, as today, and
  `fact_exclude_conn` keeps the sender out of the host's fact. The proven loss is closed by a
  smaller change, built †. The `REMOVE(TRANSFERRED)` the peer sent behind a put or a sell
  destroyed the item on the host arms that refused. Where `host_transfer_item`
  (`sync/xrr_possession.cpp`) moves the item out of the avatar it did nothing, since the transfer
  clears the PeerDb row itself; on the `xrr_promote_leased_id` arms and the arms that restate an
  entity held elsewhere it was the only thing erasing the sender's row, and those arms now erase it
  themselves (`xrr_forget_sender_item_row`, also through `xrr_put_back_item_to_sender`,
  `sync/xrr_item_facts_host.cpp`). `xrr_on_actor_item_drop` (`net/xrr_item_intent_send.cpp`)
  no longer sends it for a put or a sell, except when the marked item's server entity is on the
  ground: the container mark is also set by a peer's own take, and a script may drop the item
  right after it (the wallet). And every refusal arm of `xrr_apply_container_put`
  (`sync/xrr_container_intent.cpp`) and `xrr_host_process_sell` (`sync/xrr_trade_sync.cpp`) that
  names an id answers the sender with `xrr_put_back_item_to_sender`: an `ITEM_SPAWN` into the
  sender's own actor while the avatar still holds the item, else the existing restate
  `xrr_restate_item_to_sender` plus the row erase;
  a promotion the host refuses now retires the sender's copy (`RETIRE`) where it used to stay as a
  phantom. `xrr_host_process_buy` restates on its refusal arms too, which only clears the buyer's
  in-flight mark. This is the optimistic shape with a
  rollback that §7 rejects in general, accepted for these two ([§7](#7-rejected-alternatives)):
  the rollback is two existing facts, the owner's `ITEM_SPAWN` and the restate the other item
  seams share, the refusal is a rare
  race, and routing would make mods' `actor_on_item_put_in_box` callback, fired at the click by
  `callbacks_gameobject`, record a move that has not happened †. The standing item_sync decision
  "`REMOVE` decides from the parent, not the reason byte" is why the loss is closed by not sending
  the `REMOVE`, not by teaching the handler to spare the item. `move_item_from_to`
  (`ui/UIActorMenuDeadBodySearch.cpp`) is not a live seam: every opening of the engine's own
  actor menu is cancelled by `ui_inventory`'s `init_mode`, and the loot panel redraws from the
  inventories, not from the click. The put-back is a spawn, not an `ITEM_MOVE`, because of one
  race: when the peer's copy of the container or NPC is released before the put-back lands, the
  host's release reaches the peer first and takes the put item down with the container's
  children, and a move finds no local copy (`apply_item_move`, `sync/xrr_item_facts_peer.cpp`;
  seen in a scripted run). `spawn_item_into_parent` spawns a copy that is not there, which the
  scripted race runs, and moves one that is †. The spawn carries the intent's own snapshot, since the host's capture of a
  peer's item lacks its `m_data`.

  How each part is built (read in the code, none of it run †):
  - **The drop's seam** is one hook in `xrServer::Process_event` (`xrServer_process_event.cpp`),
    where the `GE_OWNERSHIP_REJECT` case is split from `GE_TRADE_SELL` and `GE_LAUNCH_ROCKET`,
    ahead of `Process_event_reject`: `xrr_route_actor_item_drop`
    (`sync/xrr_container_intent.cpp`). The reject inside a destroy (`Process_event_destroy`), a
    transfer (`Perform_transfer`), a put, a sell and a rocket never reach it. It routes a reject
    whose parent is the local actor and whose item's client parent is the actor, and lets
    through: a host-stated move being applied (`xrr_verb_applying()`), a release in flight, an
    untracked section, an emptied eatable or ammo box, an artefact whose activation started
    (`CArtefact::ActivationStarted`: `SArtefactActivation::Start` sends its reject before it sets
    `m_in_process`), and the reject `CActor::OnEvent` sends when a take fails `CanTakeItem`
    (that item never got its client parent). Every other reject sender is routed as a drop,
    `CFlare::OnAnimationEnd` and `CActor::Die`'s active slot included. A repeat while the id is
    in flight is swallowed. The hook does not send inside that call: it marks the id queued, and
    `xrr_tick_intent_drops` (`net/xrr_item_intent_send.cpp`, from
    `XrrNetManager::run_peer_frame_polls`) sends the `DROP` at the next poll, or drops the request
    when the actor no longer holds the item there. Vanilla scripts delete an inventory item with
    `drop_item` followed by `alife_release` (`item_money.actor_on_item_take` for a picked-up
    wallet), and the peer's in-process server handles the reject inside the `drop_item` call
    (`CLevel::Send` → `xrServer::OnMessageSync`), so a hook that sent at once would have the host
    ground an item the script deletes on its next line. `xrr_destroy_client_object`
    (`sync/xrr_entity_release.cpp`) marks the release before its bare reject, so that reject
    passes. `CScriptGameObject::DropItemAndTeleport` loses its target position, as it already
    does on every other machine; an item dropped through `CInventory::UpdateDropItem` keeps the
    `DenyTrade` it set until the host's answer lands. Run by script: the routed drop, one `DROP`
    for repeated drops, the wallet dropped before sending, and the emptied ammo box, eaten
    last-use item, script release and thrown grenade as before (`drop_routed.lua`); the death
    drop (`drop_on_death.lua`). Not run †: a flare, an artefact's activation, a send failure at
    the drain.
  - **The in-flight mark of a drop** (`sync/xrr_possession.cpp`) has no time-out: one per-level
    map holds a start time, a drop flag and a queued flag per id; a drop never lapses, and it ends at
    the host's answer (any `ITEM_MOVE` or `ITEM_REMOVE` for the id), at the drain dropping the
    request, at a failed send, or with the level. A take, a ground take and a disassemble keep
    their 5 s. While the mark stands, the inventory window refuses moving the item
    (`on_item_before_move`), `CInventory::Eat` refuses using it (`xrr_actor_item_use_refused`,
    every use path including `db.actor:eat`), and, once the `DROP` is sent, the release gate
    (`xrr_peer_release_blocked_se`) refuses a script release or `destroy_object` of it. A queued
    drop is released freely, which is what the wallet needs. Equip is not refused. Run by
    script (`drop_routed.lua`): busy past 5 s under lag, the use refused through the UI path and a
    bare script eat, the engine's slot move still working. Not run †: the window drag refusal,
    which is not scriptable.
  - **The host's answer to a drop** is direct: `xrr_handle_player_item_drop`
    (`net/xrr_rpc_player_sync.cpp`) answers every arm. A granted drop (the avatar held it, or the
    promoted first-heard-of item) sends `xrr_answer_drop_to_sender`
    (`sync/xrr_item_facts_host.cpp`), an `ITEM_MOVE` to the ground at the host's pose. A failed
    transfer, an entity held elsewhere, an id the dropper neither leases nor reported, and a
    refused promotion send the restate: "still yours" (`XRR_ITEM_DEST_SELF`), the true holder,
    or a `RETIRE`. The dropper's copy is moved by `apply_item_move` → `xrr_move_item`, which lets
    the verb's own reject through, so `actor_on_item_drop` fires once, on landing. The answer
    closes the all.spawn explosive, which gets no ground `ITEM_SPAWN` at all
    (`xrr_on_world_item_reject` skips what does not ride the world channel); the other peers'
    copies of it stay under the dropper's avatar, as before. Run by script: the granted drop on
    both sides at the same id, a refused drop (the host released the item first) retiring the
    copy, a bolt first heard of at the drop promoted to one copy on each side (`drop_routed.lua`),
    the "neither leased nor reported" retire (`drop_refused_by_host.lua`, which fails on the
    build before the change), and another peer seeing the drop at the same id with two peers
    dropping at once (`drop_routed_3p.lua`). Not run †: the all.spawn explosive, the
    unanswerable arms.
  - **A drop answered after a level change.** `ITEM_MOVE` is a `WORLD` row, so an answer
    queued behind a cross-level `LOAD_LEVEL` applies on the new level. The host's decision
    stands: `apply_item_move` (`sync/xrr_item_facts_peer.cpp`) reads the move's game vertex, and a
    ground move of the peer's own item onto another level releases the peer's copy, as a
    `RETIRE` would, instead of grounding it at the old level's coordinates. The move's pose is
    read from the server entity (`item_placement`), not the registry alone, so an unsaved item
    carries its level too. Run by script (`drop_answer_across_transition.lua`, Zaton → Jupiter):
    the peer's copy retired, the item kept on the old level's ground; the PeerDb row this leaves
    for a while is in [§8](#8-open-questions). Not run †: a drop still queued at the level change.
  - **A trade's money moves at the click and is settled per item.** `UIInventory:TMode_Sell`
    and `TMode_Buy` (`ui_inventory.script`) loop the item transfers and then move one lump of
    money on both sides, whatever the host decides, and nothing in xrRazom wraps them. That is
    why a refused buy costs the peer its money today, and why a second click inside the
    in-flight window charges twice. The money keeps moving at the click, as vanilla's does, so
    the buy window's balance check stays right. The peer remembers, per traded item, its id,
    price and expected new parent. It keeps the money when the item ends at that parent, and
    refunds a buy (or re-charges a sell) when the host restates the item, when the item moves
    elsewhere, or at level end. No time-out decides money: the in-flight mark lapses only when
    something looks it up, and `xrr_handle_item_move` clears it before the move is applied, so
    an answer later than 5 s would otherwise move the item and pay nothing †. A second click on
    Buy for an id still in flight charges nothing. Money stays the peer's own report
    (`PEER_PROGRESS`), so the wire does not change. Not designed: where the per-item price comes
    from (the UI prices a stacked cell and floors the sum), and the seam, given that the Sell
    and Buy buttons capture the function when the window is built, four GAMMA mods ship a whole
    `ui_inventory.script`, and repo-root `callbacks_gameobject.script` already wraps both
    functions †. Left as they are: the `actor_on_item_sell`, `actor_on_item_buy` and
    `actor_on_item_put_in_box` script callbacks fire at the click.
  - **An item the host has not heard of.** An `ADD` is sent from `CActor::OnItemTake` on the
    same reliable lane, so it reaches the host before a drop or a put of that item. The host
    has no entity only for a bolt minted in play, an `ADD` before `CLIENT_READY`, and an `ADD`
    whose avatar is not online yet. For those it promotes at the peer's id as today
    (`xrr_promote_leased_id`) and sends its creation fact to everyone, the sender included; the
    sender's copy links by id as above. A drop that arrives before the promoted entity has its
    client object is held on the host until it does, where today it is restated and lost; a put
    the host cannot honour falls to the put-back above. A `PUT` that reports an item minted
    inside a container stays a report, not a move.
- **The form of the answer: decided.** The world change is the answer, for every intent. The
  host's fact is the grant, as [item_sync.md](../../guides/item_sync.md) already has it for takes,
  and for an intent that applies nothing first it goes to every peer, the sender included. There is no `RESULT` row, no token and no
  pending table; E3 is withdrawn ([§7](#7-rejected-alternatives)). A refusal is never
  silent on the host: **every branch that refuses a peer's intent logs one line** naming the
  intent, the requester and the reason, under a log budget like the other diagnostic lines.
  Several branches returned with nothing, among them the early returns of
  `xrr_host_process_sell` and `xrr_host_process_buy` (`sync/xrr_trade_sync.cpp`) and of
  `xrr_handle_player_item_drop` (`net/xrr_rpc_player_sync.cpp`); built †, each now logs or
  answers through the restate, which logs. Towards the requesting peer no
  refusal message is added beyond one: **a refused save, load or level request sends a message
  to the requester**, because nothing in the world tells the requester it was refused. Two
  carriers exist: the `xrr:save_refused` script event (`xrr_net_server.script` →
  `xrr_net_client.script`) and `xrr_world_send_peer_screen_msg` (`net/xrr_rpc_world.cpp`), which
  the level request uses for its loading-peer refusal (`xrr_level_handle_peer_request`). Built †:
  `check_peer_save_load_allowed` (`net/xrr_net_rpc.cpp`) answers the setting and the cooldown
  with `PEER_SCREEN_MSG` kinds 3 and 4 (`XRR_SCREEN_SAVE_REFUSED`, `XRR_SCREEN_LOAD_REFUSED`,
  `net/xrr_rpc_world.h`); a dead host's save refusal in `OnPeerQuicksaveRequest` sends
  `xrr:save_refused`; and a load request while another peer is loading is refused, with kind 4,
  in `handle_peer_load_last_save_request` before the cooldown and the host's menu block are
  spent, since the engine gate behind it (`xrr_host_save_load_refused`) cannot name the requester.
  Two level-request refusals send the requester no message on purpose: "already in flight",
  whose requester is carried by that transition's `LOAD_LEVEL`, and a bad vertex, which an
  unmodified client cannot send. The answers that exist stay, as named
  above. Every other intent either applies nothing before the host's fact, or applies first
  with a refusal that is unreachable or cheap; `wpo:replace_part` was the one exception, a
  `resolve` that read another player's swap as its own, fixed in track E †.

Enforced by: the route seams (`xrr_route_transfer_item` for a take, the reject hook in
`xrServer::Process_event` for a drop) and the in-flight mark for the item ops; the put-back
(`xrr_put_back_item_to_sender`) on every refusal arm of a put and a sell, and the restate
(`xrr_restate_item_to_sender`) on those of a buy; for the rest, the shape each intent is filed
under above.

Closes, built †: the save and load denials that leave the requester with no message
([session_lifecycle.md](../../guides/session_lifecycle.md#known-gaps)), except the residue in
[§8](#8-open-questions).
Stays silent for the requesting peer, by decision, and is logged on the host: a refused
use-intent pickup, a gift whose target left, the take of an item with no client object yet
([peer_world_actions.md](../../guides/peer_world_actions.md#known-gaps),
[item_sync.md](../../guides/item_sync.md#known-gaps)). Nothing changed on the requester, and the
in-flight mark frees the item after 5 s.
Closed by not sending the `REMOVE` behind a put or a sell and putting the item back on a
refusal, built †: the item destroyed after a refused put or sell; the put into a container
released a moment earlier is no longer destroyed on the host, but its peer loses sight of it
(above). Closed by routing the drop, built and run (`drop_routed.lua`,
`drop_refused_by_host.lua`): the untracked copy a dropper kept, and the
"transfer failed" arm of `xrr_handle_player_item_drop`, which a held item with no live client
object on the host reaches and which now answers "still yours" †.
Closed by a change of behaviour that this rule frames but an answer alone does not make: the fade
left on the other players by a refused level request, and the host's notice latch it leaves set
(built †); the trader money kept after the host refused the trade (unbuilt); the part a refused
`wpo:replace_part` spends (built †).
Does not close, by decision: the task a peer gives itself on its own accept, which stays
optimistic (the cheap repair above is optional).
Unreachable or rare: a refused
map-mark add ([coop_ui.md](../../guides/coop_ui.md#known-gaps)) needs two players adding the last
free mark together; a refused companion take
([npc_mirror_sync.md](../../guides/npc_mirror_sync.md#known-gaps)) needs the peer's view of the
companion's items to be stale, since that view filters the take first.
Does not close: Quick Release's own poll until it moves onto `xrr_use_intent.request`; the
local-kill window for a crow the peer shot
([world_sync_creatures.md](../../guides/world_sync_creatures.md#known-gaps)), where the peer's own
death path still runs before the result. The script `kill()` is closed by a refusal, not a request
(decided, K1; built, not run in-game †): the one base-Anomaly caller a peer runs on a mirror is a
world script the host runs as well. Shape:
[script authority gates §3](xrr_script_authority_gates.md#3-a-peers-script-kill-of-a-host-creature-or-avatar).

**A3 — Arming is session state, not a patch side effect.** Built, not run in-game †. The create
gate is armed by the peer session itself: `xrr_client_alife_create_blocked`
(`sync/xrr_entity_release.cpp`) asks `xrr_peer()` and the chain window, nothing else. The static
that `xrr_patch_client.apply()` armed and its cleanup hook disarmed is deleted, with both Lua lines.
The bare role is correct because no world is built under a peer session unless a `LOAD_LEVEL`
asked for it. `xrr_peer()` is non-null from the moment the link's client connection handle
exists, connecting included (`XrrNetManager::is_session_active`, `XrrLink::is_peer_connected`).
The only callers of `XrrLink::connect_steam` / `connect_lan` are `join_host` and `join_host_lan`,
which call neither while `g_pGameLevel` is set: they open a join trial on a second client that no role predicate reads (`start_join_trial`, `net/xrr_net_manager.cpp`),
as the Steam overlay join does ahead of its `join_host`. A world started from the menu while
a join is connecting or waiting at the faction screen is ended out of the session at its first
loading event, before any server exists: `xrr_await_world_cut` (`net/xrr_net_level_change.cpp`)
runs `end_session` when the peer's entry phase is not `booting()`, which every `LOAD_LEVEL` boot
sets first †. So the gate is up for the whole boot of every peer world:
`CALifeSimulator::CALifeSimulator` (`alife_simulator.cpp`) runs the `start_game_callback` functor,
which runs every script's `on_game_start`, and then `load(...)`.

What was read for the move: the `on_game_start` bodies ordered before `xrr_callbacks`, which the
gate now covers, in base Anomaly, the repo layers and the local GAMMA mods; none of them creates. Also
covered now: the first world of every session in a process, where the cleanup hook (run by
`xrr_session_cleanup` from `OnSessionEnd` and the disconnect path) had left the gate down until
`apply()`, and a `SESSION_RESET` teardown while the link is still up.

`XrrNet():SetClientCreateGate` shipped as mod API in v1.3, so it stays bound for one release as a
no-op that logs one `[xrRazom] deprecated:` line per process (`lua_net_set_client_create_gate`,
`net/xrr_net_script.cpp`), and goes in the release after.

Enforced by: the role accessor; nothing arms or disarms.

Closes, built †: the window between the peer session going live and `apply()` (run from
`on_game_start`) in which a create landed. It recurred on the first world of every session in a
process, because the cleanup hook disarmed at each session end; it is closed by deleting the
static. Also one of the `XrrNet()` strays
([code_architecture.md](../../guides/code_architecture.md#known-gaps)).
Stays ungated, unchanged: the old peer world after the link drops or the session ends, until it is
torn down, since `xrr_peer()` is then null.

**A4 — The Lua denylist is for what the engine cannot see, and each row says which.**
`xrr_patch_client.script` installs 66 rows from a table (`constant_slots()`), about 47 more
replacements as statements in `apply()`, and 8 callback unregistrations; 86 `xrr_patch_*.script`
files exist, 51 of them in `mod_patches/`. Two kinds of row stay:

1. a *mute* of a Lua-only world simulation the engine never sees (`sim_board`, `smart_terrain`,
   warfare, `dynamic_news_manager`, `death_manager`, `treasure_manager`): an engine gate would fire
   thousands of refusals a second instead;
2. a *wrapper* that must run differently on a peer (`xr_combat_ignore.is_enemy`,
   `trade_manager.*`, `xr_effects.kill_actor`).

A row that only re-states an engine gate is deleted in the commit that lands the gate, and the
row's comment names its kind. A3 landed no gate, only its arming, and made no row redundant by
itself: the rows and the old arming were installed by the same `apply()`. Read for it:
- `xr_box.ph_item_box.spawn_items` and `xr_effects.spawn_corpse` restate the gate: their only
  effect is world-position creates (`xr_box.create_items`, through `itms_manager`'s raw
  `alife():create` / `create_ammo`; the parentless `alife_create` in `spawn_corpse`). Both stay for
  now. Without the `spawn_items` mute, every box broken on a peer would log the gate's refusal lines
  for each item it rolls. `spawn_corpse` could go at no cost (the shim returns nil silently and
  vanilla tests the result before `kill()`), and goes with the next pass over the rows.
- `_G.alife_create` is stricter than the gate, not a restatement: it returns nil before the
  engine for the unparented branch, refuses the object form `alife_create(sec, obj, true)` even for
  the actor (it only forwards when its fifth argument is set), and skips vanilla's `alife_record`.
  Its sleeping-bag branch also forwards `PEER_STASH_DEPLOY` and returns a stub id that `item_tent`
  dereferences, and the arena teleport re-wraps it.
- `utils_obj.create_squad` is a nil guard: vanilla writes `scripted_target` on the squad that the
  muted `sim_board:create_squad` no longer returns.

So a row is read before it is deleted; few are pure restatements.

Enforced by: review, not the compiler. This is the one rule in the model with no executable
enforcer, and the shrinking row count is its only measure.

Closes: "peer-side world logic is muted by enumeration"
([code_architecture.md](../../guides/code_architecture.md#known-gaps)) as a *growth* problem: an
unknown mod now fails at a gate with a log line naming the kind, which is the triage input
[CONTRIBUTING.md asks for](../../../CONTRIBUTING.md#mod-compatibility), instead of a divergence found a session later.
Does not close: a mod whose world write is Lua-only state (kind 1) still needs its row.

**A5 — The host acts as the acting player, for the effects a request causes.** The acting player
is the sender of the intent being handled. It is never the *recipient* of something the request
delivers: a money transfer's credit (`credit_local_actor_money`, `net/xrr_rpc_player_sync.cpp`,
run on the host only when the host is the target) means "this machine's player", and so does
`xrr_wounded.cpp`'s control-entity test; both keep `CurrentControlEntity` / `CurrentEntity`.

Two halves, one per language, both set from the sender E2 resolved and neither asking the other
([the DLL → Lua → DLL round trip is forbidden](../../guides/code_architecture.md#the-lua-side)):

- **C++.** A handler already holds the sender as `XrrUp::sender` and resolves the avatar where it
  needs one (`dummies().avatar_id(up.sender)`), so xrRazom's own code needs no ambient "acting
  player": the context is passed, which is the rule the session structure set. An ambient
  `CObject* xrr_acting_player()` on the bridge is justified only for an *engine-side* site that
  runs under a handler, cannot take a parameter and reads `Actor()` for a peer's deed. No such
  site is identified today (`PEER_NPC_KILLED` resolves the avatar itself, and Stage 0 removed its
  `CurrentControlEntity` fallback), so the function is added with the first site that needs it,
  not before. The recipient rule above is a rule about sites, not a second scope.
- **Lua.** (As built, only the quicksave entry swaps; the use-intent and `__dlg:` entries were
  dropped, with the evidence in [§6](#6-migration), step 2 of B.) Three Lua entries run under `XrrPlayerIdentityCall` (`call_with_player_identity`,
  `xrr_patch_common.script`: swaps `db.actor`, `AC_ID`, `level.actor_moving_state` and `IsStalker`)
  of the sender's avatar, applied once at each entry, not per handler: `OnWorldUseIntent` →
  `dispatch` (today verb handlers call `requester_avatar` by hand, five sites in four scripts), the
  `_G.xrr_story_quest_handlers` entry for `__dlg:` ids (today `module[fn](db.actor, npc)` in
  `xrr_dialog_delegate.script` runs as the host's actor), `OnPeerQuicksaveRequest` (today the
  host's `on_before_save_input` chain reads the host's `db.actor`). Three things in the tree
  shape how this lands:
  - **An acting-player global already exists.** `_G.xrr_quest_accept_conn` is set and cleared in
    `OnQuestAccept` (`xrr_patch_quests.script`) around story handlers and read in five scripts.
    The entries replace it; they do not sit beside it.
  - **Fifteen call sites in nine scripts already open the identity per verb**, most of them in
    mod patches. An entry-level swap nests over them innermost-wins and they stay correct, but
    each becomes redundant and is removed with its entry.
  - **The swap covers the whole synchronous call.** A callback fired inside an entry sees the
    sender's identity; only deferred time events do not. So a callback that reports to *this
    machine's* player (`OnMoneyReceived`, `OnMoneyRefunded`, the news and task callbacks) is
    unswapped only when it fires outside the three entries, which is where they fire today.

**Two uses of one identity primitive, named.** `XrrPlayerIdentityCall` already serves
[the Lua enemy filter](../../engine/npcs-against-players.md#the-lua-enemy-filter), where an NPC's perception of an
avatar runs vanilla's body under that avatar's identity. That is the *perceived player* ("whom is
this NPC judging"); A5 is the *acting player* ("who did this"). The acting identity comes from the
dispatch context; the perceived one from the NPC-side hook; a site asks the one that matches its
question. They nest innermost-wins and never need the other.

Enforced by: the dispatcher builds the context and the three Lua entries open the Lua identity, so a
handler cannot forget. A site that reads `db.actor` outside those entries gets the host's actor, as
today: the review hazard moves from "every handler" to "three entries".

Closes: the dialog delegate crediting the host; "the host's save gate tests the host's actor"
([session_lifecycle.md](../../guides/session_lifecycle.md#known-gaps)); the per-verb
`requester_avatar` calls. The DRX change-faction fee
([quest_task_sync.md](../../guides/quest_task_sync.md#known-gaps)) needs one more step than the
entry: `drx_sl_money_task_payment` is suppressed on the peer and never redirected
(`xrr_patch_quest_story_effects.script`), so the vanilla body charges the host's `db.actor` in the
task's `on_complete`; the charge has to run under the owner's identity as `take_cf_owner` already
arranges for the faction change itself.
Does not close: a peer-planted mine crediting the host — the mine's hit is re-issued by a host-side
hit callback long after any handler returned, so it needs the mine to carry its planter (an
object-level owner, the initiator latch's shape), not a scope; the literal-id and "any player"
sites (`fighting_with_actor_npcs`, Useful Idiots' host keys), which are perceived-player work and
belong to the parity designs.

**A6 — One dispatch context carries the sender; a marker per kind marks a host apply.** Two
different questions, kept apart on purpose:

- **"Who sent the message I am inside?"** — built. `dispatch_typed` builds an `XrrUp` on the host
  (the `XrrHost`, the sender's netid resolved from the connection, the connection, the reader, the
  raw packet, the Lua state) or an `XrrDown` on a peer, and passes it to the handler by reference.
  It is a parameter, not ambient state, so nothing is saved or restored: a handler that dispatches
  another message inline (`NPC_EDGE_BATCH`) and the three replays re-enter the dispatcher and get
  a context of their own. The per-handler resolutions are gone, and a sender the payload claims
  is checked against it (E2).
- **"Is this write the host's apply, not a local one?"** is asked only by the `npcx_` setter gate
  of A1 and by the echo guards. It is *not* ambient: a death callback fired from inside a handler
  is the peer's own script writing and meets the script gates. So it stays per kind, six markers,
  each set by xrRazom's apply of its kind around its own writes: `InfoPortionApplyScope`
  (`net/xrr_rpc_join.cpp`, a bool), `AchievementApplyScope` (a bool), `GoodwillApplyScope`
  (`sync/xrr_relation_sync.cpp`, a depth count), the item se data's `s_applying` (set by
  `ApplyingGuard`, which saves and restores), the NPC infos' `s_applying` (a bool), and
  `tl_in_remote_apply` (`sync/xrr_pda_sync.cpp`, `thread_local`, read by `on_lua_spot_added`,
  `on_lua_spot_removed` and `on_lua_spot_hint_changed`). `InfoPortionApplyScope` wraps the Lua
  `give_info_portion`, so the `xr_logic` cascade that runs inside it is tagged as the host's apply
  and is not forwarded. One template for the six, `XrrApplyScope<Kind>`, is withdrawn
  ([§7](#7-rejected-alternatives)).

**The host's fan-out of a forwarded write stays outside the apply scope.** Class 3 works today
because the host's re-share runs *outside* the apply flag, and the two kinds do it differently:

- **Infos.** `handle_info_portion_payload` re-sends per name after its `InfoPortionApplyScope`
  block, filtered by `is_local`, to every peer but the originator. This is a relay written in the
  handler, and it stays there (E1).
- **Goodwill.** There is no relay. `xrr_handle_peer_goodwill` writes the shared value onto the
  host's actor, and the write hook does the rest (`xrr_on_community_goodwill_written` →
  `host_on_actor_goodwill` → `share_with_peers` → `RELATION_SYNC`), for a host-originated write
  exactly as for a forwarded one. The hook stays the fan-out; there is nothing to declare and
  nothing to delete.

What stays: `XrrOwnGoodwillScope` (whether a write toward the local actor is re-shared own or
shared; held by `RELATION_REGISTRY::Action` and from Lua) and the news suppress / share pair
(which news crosses), both re-entrant from Lua and different questions. The markers are read on
the main thread: the dispatcher runs only there ([networking.md](../../engine/networking.md)), and
`tl_in_remote_apply`'s three readers are map-manager calls on that thread.

Enforced by: the dispatcher is the only writer of the context; each marker is set only by its
kind's apply.

Closes: the per-handler sender resolutions (done).
Does not close: the Lua-only globals `_G.xrr_applying_remote_task` and
`_G.xrr_applying_logic_section`, which gate Lua-side applies that never pass a C++ handler.

## 4. Convergence (F3)

### 4.1 The vanilla split, and what the tree does instead

The engine keeps every object's durable state on its server entity (the CSE), builds the online
object from it at the online switch (`net_Spawn` from the spawn packet), overlays only what the
online object owns while it is online, and repairs a client by rebuilding it from scratch (a load
is a full snapshot). The peer already holds a record for every non-creature (the registry copy)
and for every creature the host has online, and a row is already the engine's own serialization
([world_sync_overview.md](../../guides/world_sync_overview.md#rules-every-path-follows), "a row is a
save row").

What the tree does instead, in the places F3's gaps come from: a fact is applied to the *client
object*, and parked when there is none — about 30 queues in four idioms, each with its own clock
and its own loss on expiry ([xrr_deferred_queue_deadlines.md](../ids/xrr_deferred_queue_deadlines.md));
a creation row waits as raw bytes (`ParkedEntry`, `sync/xrr_creation_rows.cpp`), which holds only the
item state of the objects inside it (C3); and every resend diffs against the host's own last-sent cache,
so a peer-side divergence is never seen. The four rules below are the vanilla split applied to the
peer. The first two are already the model; the third replaces the scattered parks, and the fourth
fixes the proven causes of the caches' blind spot where they arise.

Two things changed under these rules since they were written. Each queue now has a declared
lifetime (`XrrPerLevel`, `XrrPerWorld`, `XrrPerObjects`, `XrrPerSession`), so its reset at a level,
world or session end is no longer a rule a park has to supply. And the stall-frame fix gave most
deadlines a frame count beside the wall clock, so one long frame no longer expires them; the
queues it missed are named in [§4.3](#43-awaits-and-retries-the-inventory).

### 4.2 Rules

**C1 — One writer per kind, join and live.** Where the join snapshot and the live edge of a kind
serialize the same thing, they call one function.

| Kind | Today | Under C1 |
|---|---|---|
| Non-creature rows | Every row entry (`write_row_entry`, `sync/xrr_world_rows.cpp`; read by `xrr_host_row_read`) ends in one `u8` of client-only flags (`xrr_creation_row_flags`: `XRR_ROW_FIXED`, `XRR_ROW_ATTACHED`, `XRR_ROW_MODES`; the last's values are the row's record fields, copied into the peer's queue when the row is read). The cut's rows are the engine's save rows (`CALifeObjectRegistry::get_object` reads them), so `build_cut` appends their nonzero flags as a third section after the se blobs, and `xrr_peer_build_rows` queues those of the ids it kept. `xrr_queue_row_flags` replaces (`xrr_queue_client_flags` is set-and-clear). The peer's flag queue (`client_flags`, `sync/xrr_item_facts_peer.cpp`) keeps its level lifetime (below). A live mirror's binder does not tick on a peer (`CCustomMonster::shedule_Update`), so its own `sr_light` cannot re-make an attach, and `AI_TORCH` in every stalker entry only switches the light (`apply_npc_torch`, `mirror/xrr_mirror_torch.cpp`): the child rows' flags are what restate it | built |
| Creatures | one entry builder for the join bulk and the online edge (`xrr_write_creature_online_entry`, `sync/xrr_online_bulk.cpp`): the creature's rows, then the live-state tail (`PendingMirrorSpawn::write_tail`). A child's row carries its flags in the join bulk (`write_creature_children` with refresh); at the online edge the byte is 0, since the writer runs on the a-life thread before the children have client objects. The root's and squad rows carry 0 | built |
| Players | the `PLAYER_STATE` join seed and the heartbeat share the full mask | unchanged |
| Snapshot domains (tasks, stash spots, role and sterrain spots, map marks, companion infos, relations, encyclopedia, info portions, essential pstor) | each has a join writer, sent at one of four points, and separate delta writers. Phase A of `sync_join_all`: tasks, world m_data, role and sterrain spots, then `JOIN_PRE_COMPLETE`. Phase B: stash spots, map marks, achievements, routes, encyclopedia, among the level-state emitters. The actor snapshot sent with `WORLD_CREATE` (`xrr_send_actor_snapshot`, `net/xrr_net_send_level.cpp`): info portions, companion infos, essential pstor. The avatar's spawn (`restore_peer_session_state`): relations | the join's four points stay: they are ordering constraints (Phase A rides join-flow rows ahead of the peer's gate, the actor snapshot lands before the peer's first update and ends with the boot-hold terminator, relations need a live avatar, and `sync_join_all` refuses a peer that is already ready). Deltas stay deltas, with the rule that a delta's apply function is the snapshot entry's apply function, so a rebuild cannot land differently from the live stream |

Enforced by: one function per row in the table above; the netproto-reviewer pair check.

Closes, for a join and run by script (track D step 1): a `fix()` pin not in the cut
([world_sync_objects.md](../../guides/world_sync_objects.md#known-gaps)); an attach made before a
join missing on the joiner's mirror until the host's next attach edge
([world_sync_creatures.md](../../guides/world_sync_creatures.md#known-gaps)). Left: a same-level
reload and a save load carry the pin only if the host has re-pinned before the cut is built
(vanilla does not save it) †, and an attach made before a later online edge of the mirror still
waits for the host's next attach edge †.
The flag queue keeps its level lifetime. A pin is not lost across a cross-level transition for
want of it †: no machine keeps a pin past an object's offline (vanilla has no field for it), the
mods that pin re-pin at every `net_spawn` on both machines (Hideout Furniture's binders, the
weapon showcase), and the host's re-pin at its own online goes out as a live `ITEM_STATE` edge
that reaches a transitioning peer. A world lifetime would not help either: `end_world` ends the
Level and the World lifetime at the same `LOAD_LEVEL`. One case is left unproven: the peer's copy
cycling offline and online while the host's object stays online gets no new edge, and only the
mod's own re-pin on the peer covers it †.

**C2 — A snapshot reconciles its scope to the host's set.** A snapshot's scope is the host-owned
subset of its domain on the peer (A1's class, which is what keeps the peer's own entries out).
The receiver makes its scope equal to the snapshot: entries absent from it go, entries missing
arrive, entries already equal are not touched. The rule applies wherever the join's snapshots are sent:
a join, a host save load, a same-level reload and each level transition. The whole join bundle is
re-sent at every transition: `XrrPlayerManager::sync_join_all` refuses only a peer whose stage is
ready, and `on_host_level_change` clears ready for every peer. Tasks are an exception to the
reconcile: no task is closed for being absent (below).
Not touching equal entries is what makes the apply idempotent: a map spot or a task that already
matches is never removed and re-added, so nothing blinks. The join keeps its news as today (the
task and achievement lines a joiner gets). Already a full-set apply today, though by clear-and-rebuild: map marks
(`CMapMarkManager::apply_snapshot`), companion infos (`XrrNpcInfoSync` `kClearAll`), the RF bulk
(`on_rf_bind`); already a reconcile: the community matrix (writes changed cells only), the mdata
join push (every manifest key, absent ones included).

A receiver that only adds is wrong only where the peer can hold an entry the host's set lacks.
A peer that rebuilt its world holds nothing, so an add-only apply is then a full-set apply; the
case that needs a reconcile is a peer that kept its world across a cross-level transition. The
bundle already reaches that peer at every transition, so an add-only receiver whose entries can
outlive a level change reconciles there. Domain by domain:

- **Tasks: to change, at the cause — decided.** `OnJoinTask` (`xrr_net_client.script`) adds a missing task
  and overwrites stage and giver of an existing one; no task is closed for being absent. A peer
  that joins, or reloads with the host, starts with an empty task list, because its Lua state
  does not survive. So the only stale task is one a peer carried through its own save across a
  level transition while the host ended it (or one the peer gave itself on its own accept,
  which stays optimistic under A2). Two windows can lose that verdict. A `READY` row
  (`xrr_send_any` and `xrr_send`, `net/xrr_rpc_pda.cpp`) skips a transitioning peer, which is not
  Ready from `clear_ready` until its `CLIENT_READY`. And on the peer the `LOAD_LEVEL` drop discards
  every queued message whose row is scoped `LEVEL`. The fix delivers the verdict; it does not
  reconstruct it. Both windows are closed for the verdict: `FORCED_TASK` and
  `QUEST_REWARD` are scoped `WORLD`, so a verdict or reward queued ahead of the peer's cross-level
  `LOAD_LEVEL` survives it †, and `FORCED_TASK`'s row reaches `WORLD`. Run with host + one peer
  (`tools/xrr_test/tests/forced_task_during_load.lua`, Zaton → Jupiter, the peer's `CLIENT_READY`
  held on the host by `xrr_test_hold_client_ready`): the host ended a task both held, the verdict
  went out while the hold stood, and the peer applied it after its `set_game_loaded(true)` and
  dropped the task. `QUEST_REWARD` reaches `WORLD` too, and the peer parks it until its world's
  progress restore, which would otherwise overwrite its money, rank and reputation
  ([§2](#2-the-envelope-f1), [§8](#8-open-questions) item 2) †. World reach also
  covers a first joiner and a same-level reloader from the cut on (`subscribe_world` in
  `xrr_level_send_world_create`), not run for the verdict †; a reward item created before that peer's `CLIENT_READY` takes
  the known gap "an `ADD` recorded before `CLIENT_READY` is recorded without a promote" †.
  The dispatcher holds such a message through the load and dispatches it at the
  actor's first update, after the peer's task manager has loaded from its save †. There is no
  verdict record on the host and no terminal step in the bulk. A transitioning peer is
  world-reachable (`XrrPlayerManager::is_world_reachable`: `clear_ready` moves only the stage),
  and the cost is the one every world fact has: a failed send to such a peer closes its
  connection (`xrr_send_world_to_conn`), not run †. Residue: a verdict received but
  not yet consumed when the peer's autosave is written comes back as a task in progress,
  because `forced_status` is not saved †. `xrr_local_tasks` are out of scope.
- **Companion infos: to change.** `XrrNpcInfoSync::handle` (`sync/xrr_npc_info_sync.cpp`) clears
  the peer's map on `kClearAll` and never strips the flag from a mirror that is online, so
  `HasInfo` stays set on it. The clear applies the removal to online mirrors.
- **Stash spots: the remove is delivered, not reconciled.** The gap this rule was
  written for, a mark surviving the host's load of an older save, cannot occur: a save load
  rebuilds the peer's world and its map with it. A stash spot does survive the peer's own level
  change (`tools/xrr_test/tests/stash_spot_survives_transition.lua`, host + one peer, Zaton →
  Jupiter): the stash bulk after its `CLIENT_READY` placed nothing, every spot being on the map
  already, and a remove the host sent while the peer's `CLIENT_READY` was held skipped the peer at
  `READY` reach and left the spot. No receiver reconcile is needed: `MAP_SPOT_DELTA`'s row reaches
  `WORLD`, so that remove reaches the peer, waits in its inbound queue until it is live, and finds the spot through the
  session-lifetime `s_tracked` (`apply_remove`, `sync/xrr_pda_stash.cpp`), built and not run †. Every
  other sub-action is idempotent against the bulk that follows it: a stash add is guarded by
  `HasMapLocation` or parks against the new world, a role add parks until its mirror lands and the
  bulk's copy keeps the park, a smart-terrain add is guarded by `HasMapLocation`, a hint for a spot
  not yet here is dropped and the bulk carries the current one. A role add parked at the first live
  frame keeps that stamp through the bulk's copy (`park_role`, `sync/xrr_pda_role.cpp`), so a mirror
  landing past both `PENDING_ROLE_TTL_MS` and `PENDING_ROLE_TTL_FRAMES` after that frame
  (`drain_pending`), the bulk having come first, loses the mark; a park given up before the bulk is parked again by it †. The park's residue is closed: the
  peer's parked adds (`sync/xrr_pda_stash.cpp`) end with its world, so one parked before a host save
  load no longer lands on the same-id object of the loaded world (run by its scripted test). After a
  cross-level `LOAD_LEVEL` the host's `emit_stash_join_bulk` re-sends the set, so such an add parks
  again, and a `WORLD`-scoped `MAP_SPOT_DELTA` that survives the drop is dispatched after `end_world`,
  so it parks against the new world †. In the
  refused-ChangeLevel branch of `handle_load_level` (`net/xrr_rpc_join.cpp`) `end_world` has run while
  the peer stays in its world and gets no bulk, so an add parked there is lost. The refused peer is
  already stranded off the host's level and never ready again
  ([session_lifecycle.md](../../guides/session_lifecycle.md#load_level-and-its-three-branches), refused ChangeLevel), so
  no playable world loses it †.
- **Role and sterrain spots: no change on the map side.** `apply_add_local`
  (`sync/xrr_pda_role.cpp`, `sync/xrr_pda_sterrain.cpp`) is add-only, but these spot types are
  never saved with the map (base Anomaly's `map_spots.xml` gives none of them `store=`), so a stale
  one cannot outlive its world. The tracking side had a lifetime defect: `apply_add_local` returns
  early on a tracked pair, and the peer's `tracked` set outlived the world, so a mark the host sent
  again after a world rebuild was skipped. The set and the parked `pending` now end with the world
  (`sync/xrr_pda_role.cpp`); a host save load followed by a `MAP_SPOT_DELTA` role add for a mark the peer had
  tracked is run by its scripted test (`role_marks_after_save_load.lua`). Not run †: the join bulk's
  route for such a mark, a cross-level transition with a recurring id, and the standing role NPCs
  (traders, barmen), whose mirrors may place their own spot from the logic's `level_spot`. In the
  refused-ChangeLevel branch of `handle_load_level` `end_world` has run while the peer keeps its
  world and its spots, so a later role remove for a mark tracked before finds nothing tracked and
  leaves the spot. The refused peer is already stranded off the host's level and never ready again
  ([session_lifecycle.md](../../guides/session_lifecycle.md#load_level-and-its-three-branches), refused ChangeLevel), so
  no playable world loses it †.
- **Info portions and encyclopedia** stay monotone: a give cascade and an unlock converge by
  nature, and `INFO_PORTION_DISABLE` is the removal path. A stale info the host no longer holds
  lasts until the peer's next rebuild (C4).

Enforced by: the receiver's shape — a snapshot handler computes the set difference and applies it,
under its kind's apply marker (A6).

Closes: a task the peer still holds after the host closed it, for a peer that kept its world
([quest_task_sync.md](../../guides/quest_task_sync.md#known-gaps)); the companion snapshot's
clear-all not stripping flags on a mirror that stays online
([npc_mirror_sync.md](../../guides/npc_mirror_sync.md#known-gaps)).
No longer a gap: a stash mark surviving the host's load of an older save
([coop_ui.md](../../guides/coop_ui.md#known-gaps) still lists it).
Does not close: anything the host never sends (the entity-world channel gaps: debris, split copies,
a phantom item in a box).

**C3 — A fact writes the record; the client object is a view built from the record at online; a
fact for a record still in transit waits with that record's row, and a fact for an object not yet
online waits as that object's desired state.** The row is the record in
transit, and the engine decides when it can be registered. A creation row waits for four engine
reasons (`apply_entry` / `peer_tick`, `sync/xrr_creation_rows.cpp`): the world is not ready (no
a-life, no level, or a precache frame: `world_ready`); a non-item root waits out the post-load
settle (`peer_settled`); an id claim waits; a parent's own entry is still parked. A parent that is online is not a wait: it
selects the one-packet `spawn_online` path, which claims every row before it spawns any. None of
these is stream order, and none can be skipped.

The claim has two outcomes besides success, and only one waits. `xrr_claim_host_id`
(`sync/xrr_mirror_map.cpp`) returns **Wait** for an occupant whose release is in flight (the
adopt finds the id not yet free), for an online spawn whose old client object still holds a slot
(`xrr_client_slots_clear`), and with no server. It returns **Refused** for an id taken in the
generator with neither a server entity nor a lease, logged †: a release frees an id only together
with its entity (`xrServer::entity_Destroy`), so nothing in flight would free it, and a wait would
never end ([alife-objects-ids.md](../../engine/alife-objects-ids.md#ids)). So a Wait is an
occupant on its way out, and a park on it needs no clock; the one wait with no proven end is an old
client object that never leaves its slot ([§8](#8-open-questions)).

Only the creation-row park and the squad-row park (`s_parked`, `sync/xrr_squad_rows.cpp`) hold rows.
The squad park waits for the claim alone. A creature's root row is never parked: a root whose claim
waits is discarded in `apply_creature_rows` (`mirror/xrr_mirror_spawn.cpp`) and the creature takes
the create path, whose `PendingMirrorSpawn` retries the claim (`MirrorClaim::Retry`). A creature's
child row whose claim waits rides the creation-row park †: `MirrorRegistry::register_child_rows`
(from `apply_creature_rows` and `refresh_from_rows`) hands it, with the rows under it, to
`xrr::creationrows::peer_handle` as an entry of its own (each row keeping its flags byte), logged `parked as a
creation row`. It then lands into the creature whether that is offline or online by then, and the
park's held `ITEM_STATE`, release handling and ends apply to it; it does not count in
`MirrorRegistry::has_pending_spawns`. The other claim sites wait too, outside the row park: the
world object parks in `parked_spawns` (`sync/xrr_world_objects.cpp`, level lifetime, no deadline)
†, the peer grenade's first phase retries within `GRENADE_WAIT_MS` and `GRENADE_WAIT_FRAMES` (2 s
and 60 frames, both) or the section's `destroy_time` in real time, whichever is first, before it
gives up the visual (`MirrorRegistry::drain_grenades`) †: the host says nothing when a detonated
missile is released, so the fuse is the bound, and the copy is dropped when another object takes
the id meanwhile; and the
gift parks in `pending_parented` under the peer's own actor with that queue's 3600 frames
(`xrr_spawn_gift_into_actor`, `sync/xrr_send_to_peer.cpp`). So:

- **A fact for a record in transit waits with the row.** The two row parks have no deadline †: the
  host sends a row once, and an entry ends only for a named reason. A creation entry ends when it
  lands, when its root is refused here, when it is unreadable or its parent is neither held nor
  parked, when the host releases its root (`creationrows::peer_forget` drops every entry with that
  root), or when `worldseed::peer_drop_pending` abandons the world (a rows cut's `BEGIN`, a
  superseded boot, session end); it survives a cross-level transition. A squad entry ends when it
  lands or links no member, when it is refused, when a newer row for the id replaces it, when a
  retry finds no level, when the host releases the id (`squadrows::peer_forget`), or when the peer
  world begins or the session ends. A child of a creation entry is claimed before anything registers, on both the offline and the
  online path, so a child's wait holds the whole entry; a child the host releases while it is parked,
  or one refused here, is skipped and the rest lands. Every park traces a long wait without ending
  it (`XrrParkWaitLog::due`, `sync/xrr_entity_release.cpp`): one `still waiting after N s on
  <cause>` line once its oldest entry has waited 10 s, then once a minute †. What is held with the
  creation entry: an `ITEM_STATE` for any id in it (`peer_hold_item_state`), the `ATTACHED` flag
  and the pin with it, unless the item's own object is here and stays (`keeps_own_object`: the
  root is held as its row's section and the id as its own, neither being released), in which case
  the id's earlier held states replay and the new one applies at once. A held state is replaced
  only by a later one for the same id that carries all of its fields, and never when it carries
  `SE_DATA`, whose keys merge into the record. `apply_entry` ends as `Landed`, `Ended` or `Wait` †. On a landing into an online parent,
  `spawn_entry_online` first bakes each held state's record fields into the row's entity
  (`bake_held_states`), because `xrServer::Process_spawn` builds the client object's packet from the
  entity and a record write after it never reaches the object. On `Landed` (online, offline or
  already held), `peer_tick` then replays the states through `xrr_handle_item_state` in arrival
  order, except for skipped ids, which lands `SE_DATA`, the pin and `ATTACHED`, and offline writes
  the record the next online builds from. On `Ended` it discards them with one line, as the host's
  release of the root and `peer_drop_pending` do. An
  `ITEM_MOVE` and a fixture's `SE_MUTATE` keep their own queues and re-arm while the row is parked
  (`peer_parked`). A fact whose record is not registered and has no parked row keeps the log line it
  has: that is a channel gap (the host never announced it), not a timing one.
- **The other waits on a record are not row parks, and stay out of the entry.** A parented item
  whose holder has no record yet (`pending_parented`, 3600 frames): its holders are mostly creatures
  and avatars, whose rows never sit in the park. The stash's parked adds (`parked_adds`,
  `sync/xrr_pda_stash.cpp`, World lifetime): the add is sent before its creation row, and its anchor can be an item
  inside a creature's entry †, so "no parked row, drop" would lose adds that wait correctly. A ground
  `ITEM_SPAWN` whose claim waits is not a row either: it parks in `pending_ground`
  (`sync/xrr_item_facts_peer.cpp`, level lifetime) with no deadline, retried each tick, and a later
  fact for the id ends or retargets it.
- **A fact for an object that is not online yet is a different wait, and not the row's.** Most
  of the queues the first draft of this rule folded into the row park do not wait for a record.
  Their record exists; they wait for the *client object*: the row flags (`client_flags`: a pin and
  a prop attach are client-only state with no field on the record), the placement fixups, an item
  move whose item or destination has no object yet, the item props, a destroyable's explosion, a
  zone's state, a role spot (which tests `Level().Objects.net_Find`). By then the row has landed,
  so its entry cannot hold them. They share one shape of their own: desired state keyed by id,
  applied at the object's spawn, dropped when the record goes or its section changes, and living
  as long as the copy does rather than until a deadline. Where the fact has a field on the
  record, the next bullet removes the wait altogether.
- **Every fact writes the record, and the object if it is online.** `ITEM_STATE`, `SE_DATA`,
  `ZONE_STATE`, `LOGIC_SECTION`, the row flags: each names the record field it writes, and the
  online path reads it, so a fact applied while the copy is offline is exactly as applied as one
  that found the object. Today the record half is partial — for a row-born copy, an `ITEM_STATE`
  arriving live between `Process_spawn` and the client object's creation reaches the record only
  ([world_sync_objects.md](../../guides/world_sync_objects.md#known-gaps)); GL grenades and remaining
  uses, the test case, now have their homes (step D.3). A state held with a parked row is not in that gap: it
  is baked into the entity before an online spawn (above) †. `xrr_apply_item_state` merges into a
  queued props entry for a copy born from an `ITEM_SPAWN`; only a copy born from a row (the cut, a
  creation row) gets no props entry. A fact kind with no record
  field is step D.3's finding to fix in the serializer; the pin and the prop attach are the two
  known kinds with none, and they stay desired state applied at spawn.
- **The mirror's desired-state maps stay.** `m_script_anims` (the clip applied at the mirror's
  spawn; a one-shot is erased after one spawn), `m_actor_goodwill` (applied at setup) and
  `m_npc_torches` (the last applied state, re-checked on every entry) are caches bounded by the
  mirror's release and death. None has a deadline and none loses anything, so moving the clip and
  the goodwill onto the online entry would be a protocol bump that closes no gap; the first draft
  of this rule proposed it and it is dropped. **`m_weapons` stays** too: the weapon and its state
  reach the mirror as one-shot reliable edges in `NPC_EDGE_BATCH` (`ALIFE_NPC_WEAPON_CHANGE`,
  `NPC_STATE_EDGE`'s `NSE_WEAPON_STATE`), and the latch exists because the weapon *item* may still be spawning or GE_DESTROY-pending — an object
  dependency the engine's own slot-activation order has too. It is the mirror's park on its own
  item, and it keeps its release edge.
- **A fact addressed to an avatar that is not there drops**, as an unreliable packet would:
  `WPN_STATE_EDGE`, `ACTOR_SHOTS`, `PEER_ANIM` before the avatar spawns. The join seed's
  `PLAYER_STATE` carries the weapon state the first of these would have set.

What stays, and why: the host's retry queues for its own emit (`pending_creations`, the deferred
box and trader replies) have an owner that re-emits; the materialize retry re-queues from PeerDb
(the deadlines doc's row); the grenade's phase-2 relay entry is a host-side rendezvous between two
messages, bounded as that doc says; the dispatcher's own holds (`m_deferred`, the deferred
`LOAD_LEVEL` and `CLIENT_READY`) are a known gap of their own
([code_architecture.md](../../guides/code_architecture.md#known-gaps)) and are untouched here.

Enforced by: a fact handler has three paths — the record, the row's entry, or the desired state
its object takes at spawn — plus the fact's own wait where its holder is not a row (the parented
and ground spawn parks, the stash's adds, the mutations).

Closes, built in track D step 2 and not run in-game †: item state before its row lands and the
`ATTACHED` prop lost with it, now held with the entry and baked into the spawn of a row landing in
an online parent; a ground `ITEM_SPAWN` whose claim must wait,
now parked; a creation row or a squad row dropped on a clock with nothing to re-send it; a creation
entry's child dropped for a claim wait; a child the host released while its entry was parked still
registering; a squad row erased from the park by the local release of the occupant it was waiting on
(`xrr_on_alife_entity_release` now calls `squadrows::peer_forget_links`).
Still open: "state for a row-born item whose client object is still spawning", narrowed to a live
`ITEM_STATE` between `Process_spawn` and the object's creation
([world_sync_objects.md](../../guides/world_sync_objects.md#known-gaps)); the new
gaps the parks leave, in [§8](#8-open-questions).
Already closed: the role icon lost across a stall frame (its entry now needs 30 s and 600 frames
to expire).
Does not close: the dispatcher holds; a fact whose record the host never announced; the wanted
weapon's wait on its item.

**C4 — A proven cause of drift is fixed where it arises, or bounded by the next snapshot; there is
no detector — decided.**
Every host → peer resend diffs against the host's own last-sent cache (the world m_data tick's
cache, the NPC bulk's per-peer sent state, the artefact `art_sent`, the vehicle `last_sent_*`), so
a peer-side divergence is never seen by the host. The two proven causes of drift:

- **The pstor baseline.** `handle_restore` (`sync/xrr_peer_pstor.cpp`) adds only the keys it
  applied to the baseline, on purpose: an unapplied key there would diff as a delete and erase
  the host's copy. A key that arrives before the actor exists is held by the actor-state hold and
  restored at the actor's first update; `handle_restore` skips a malformed entry and logs it, and
  the peer's pstor report waits for the join (track F, step 2; built, not run in-game †).
- **The community matrix.** A peer's own write, live under dynamic relations (A1), and a pegged
  value re-rolled at random on each machine, for which the host sends no delta when its own value
  did not change. No gate is built ([§7](#7-rejected-alternatives)); the snapshot below bounds it.

The snapshot receivers reconcile as C2 lists them per domain, wherever the join's snapshots are
sent: a join, a host save load, a same-level reload and each level transition; the task list adds
and overwrites and closes nothing for being absent, and infos and the encyclopedia stay monotone. The matrix drift is bounded
by the same re-send: the full matrix goes out at every `CLIENT_READY` and overwrites every
differing cell †, so that drift ends at the next transition. Stays
open, by decision: a drift nobody has named yet lasts until the peer's next rebuild
([§7](#7-rejected-alternatives)).

**The condition this rests on: a row is dropped only for a named reason, never on a clock**
(track D, step 2; built, not run in-game †). A session that never loads a save never rebuilds a
peer's non-creature world, so a row dropped for nothing stays wrong for the rest of the session.
The named reasons are the host's release of the row's id and a claim refused here (plus a row
that is unreadable, whose parent is not held, that belongs to a world being abandoned, or, for a
squad, that a newer row replaces, that links no member, or whose retry finds no level). Both row
parks, the creation rows' and the squad rows', now hold that, and a creature's child row whose
claim waits joins the creation-row park (`MirrorRegistry::register_child_rows`) †. A creature's
root row whose claim waits still falls back to the create path with no inventory. `drain_pending_mutations`
(`sync/xrr_world_seed.cpp`) restarts its 3000 frames while the fixture's row is parked, so it waits
as long as the row does; past a landed or dropped row its count still runs.

Two clocks are left on a claim wait, neither on a row. The grenade's first phase gives up its
visual after 2 s and 60 frames or the section's fuse, whichever is first
(`MirrorRegistry::drain_grenades`): the damage is the host's either way, and the host sends nothing
when a detonated missile is released, so past the fuse its id may be re-minted. The mirror claim retry's 5 s (`MIRROR_CLAIM_RETRY_MS`,
`MirrorRegistry::drain_pending_mirror_spawns`) drops a `PendingMirrorSpawn`, and it
stays because that queue holds the join load screen (`MirrorRegistry::has_pending_spawns`, read
by `XrrNetManager::world_sync_ready`), which has no timeout of its own. The id that nothing frees
no longer reaches it: the claim refuses that one at once. Frame counts that drop facts, not rows,
also stay: `pending_parented` (3600), `pending_moves` (120 or 3600, re-armed while the row is
parked) and the mutations past their row (§4.3).

Closes: "a pstor key that arrives before the actor exists is missing from the peer's baseline"
(the actor-state hold restores it at the first update, run by `save_load_cut`); a key that is
malformed stays unapplied, logged †
([session_lifecycle.md](../../guides/session_lifecycle.md#known-gaps)).
Bounded, not closed: the peer-side community-matrix drift, which lasts until the peer's next
`CLIENT_READY` †.

### 4.3 Awaits and retries: the inventory

Every queue, park, deferral and retry in `src/xrGame/xrRazom/` that waits for something, and
what the model does with it. The last column gives today's bound, then what the model does (for
the first table, built in step D.2: the bound before it, then the bound now); "not
read" means the entry was found by name and its expiry not traced. Transport-side queues in `net/xrr_link.cpp` (accepts, disconnects,
the parked lost connection) are the socket thread's handoff, not state, and are not listed.

Queue names are today's: most are fields of a per-lifetime struct in the named file, and a
level-lifetime queue is also cleared at every `LOAD_LEVEL`.

**Waits for a record in transit, or on an id claim (C3, step D.2).** Two are row parks; the
creation-row park also holds the item state for its ids. The rest keep their own queues. Built, not
run in-game †.

| Queue | Where | Waits for | Bound before → now |
|---|---|---|---|
| `s_parked` (creation rows) | `xrr::creationrows::peer_tick`, `sync/xrr_creation_rows.cpp` | the four engine reasons of C3 | dropped once 10 s and 120 frames had both passed, the root with its children, and nothing re-sent it → no deadline: ends when it lands, its root is refused, it is unreadable or its parent is neither held nor parked, the host releases its root (`peer_forget`), or `worldseed::peer_drop_pending` runs; survives a cross-level transition; holds `ITEM_STATE` for its ids; also takes a creature's child row whose claim waits (`MirrorRegistry::register_child_rows`), which was dropped; a long wait is traced once a minute (`XrrParkWaitLog`) |
| `s_parked` (squad rows) | `xrr::squadrows::peer_tick`, `sync/xrr_squad_rows.cpp` | the id claim only | `PARK_ESCAPE_MS` 5 s, wall clock only; a local release of the occupant also erased it → no deadline: ends when it lands or links no member, is refused, a newer row replaces it, a retry finds no level, the host releases the id (`peer_forget`), or the peer world begins or the session ends; a local release keeps it (`peer_forget_links`); a long wait is traced once a minute |
| `m_pending_spawns` (mirror claim retry) | `MirrorRegistry::drain_pending_mirror_spawns`, `mirror/xrr_mirror_spawn.cpp` | an occupant's release in flight (`MirrorClaim::Retry`); not a row: creature rows are never parked | `MIRROR_CLAIM_RETRY_MS` 5 s, wall clock only → unchanged, as the escape of the join load hold; the id nothing frees is now refused by the claim and drops at once |
| `parked_spawns` (`WORLD_OBJECT_SPAWN`) | `retry_parked_spawns`, `sync/xrr_world_objects.cpp` | an id claim that waits | did not exist: the spawn was refused → no deadline, level lifetime; ends on success (or a same-section entity at the id, linked), a refusal, `WORLD_OBJECT_REMOVE`, `STATIC_RELEASED` (`xrr_world_objects_peer_forget`) or a newer spawn for the id; a long wait is traced once a minute |
| `pending_ground` (ground `ITEM_SPAWN`) | `xrr_place_ground_item`, `xrr_item_facts_peer_tick`, `sync/xrr_item_facts_peer.cpp` | an id claim that waits | did not exist: the spawn was refused → no deadline, level lifetime; a later fact for the id ends, retargets or merges into it; a long wait is traced once a minute |
| `pending_parented` | `sync/xrr_item_facts_peer.cpp` | the holder (a live client object, or an offline record, which gets a CSE spawn) and a claimable id | 3600 frames → unchanged: its holders are mostly creatures and avatars, whose rows never sit in the park |
| `s_pending_mutations` | `drain_pending_mutations`, `sync/xrr_world_seed.cpp` | the record, with a matching section | 3000 frames, the count restarting while the creation row is parked; no declared lifetime, survives a cross-level `LOAD_LEVEL` → unchanged: it already waits as long as a parked row; a fixture whose row was dropped for another reason still runs out † |
| `parked_adds` (stash spots) | `sync/xrr_pda_stash.cpp` | the anchor's record (`anchor_held`) | none; ends with the peer's world → unchanged: the add is sent before its creation row, so a "no parked row, drop" rule would lose adds that wait correctly |

**Waits for the online client object: desired state applied at spawn (C3).** The record exists,
so the row's entry cannot hold these. They keep their queues; what changes is the bound.

| Queue | Where | Waits for | Bound today → under the model |
|---|---|---|---|
| `client_flags` | `xrr_queue_client_flags`, `sync/xrr_item_facts_peer.cpp` | the copy's client object and its physics shell; nothing is queued unless the record exists | 600 online frames with no object, unless the client spawn is still queued; level lifetime → lives as long as the copy (C1) |
| `pending_fixups` | `sync/xrr_item_facts_peer.cpp` | a client object with a shell, for placement | 60 frames → a record field read at online, if D.3 finds one |
| `pending_moves` | `apply_item_move`, `sync/xrr_item_facts_peer.cpp` | the item's record, then the item's or the destination's client object | 120 frames (3600 for the host actor as destination), extended while the creation row is parked or a client spawn is queued → the record half attaches to the row; the object half stays |
| `pending_props` | `xrr_tick_pending_item_props`, `sync/xrr_container_sync.cpp` | a live client object | 2 s, or 120 s for a holder awaiting online → written to the record where a field exists (D.3) |
| `pending_explosions` | `sync/xrr_destroyable_sync.cpp` | the destroyable's client object; queued only when the record is online or spawned at runtime | 600 frames → unchanged; for an offline copy the fact writes the record's destroyed state |
| `pending_fixups` (world objects) | `sync/xrr_world_objects.cpp` | a client object with a shell | 60 frames, dropped silently → unchanged |
| `pending` (zone state) | `XrrZoneStateSync::apply_pending`, `sync/xrr_zone_state_sync.cpp` | the zone's client object | none; cleared by the spawn, a static release or the objects lifetime → unchanged: it is this shape already |
| `pending` (role spots) | `drain_pending`, `sync/xrr_pda_role.cpp` | the mirror's record and its client object | 30 s and 600 frames, both; nothing re-sends after expiry; ends with the peer's world, and the next join bulk re-sends → bounded by the mirror's release instead |

**The mirror's caches and its wait on its own item (C3): unchanged, except one clock.**

| Queue | Where | Waits for | Bound today → under the model |
|---|---|---|---|
| `m_script_anims`, `m_actor_goodwill`, `m_npc_torches` | `MirrorRegistry` | the mirror's spawn or setup; these are caches | the mirror's release and death; nothing is lost → unchanged |
| `m_weapons` / `m_pending_weapon_changes` | `MirrorRegistry`, `mirror/xrr_mirror_weapon.cpp` | the weapon item reaching the inventory, or its pending GE_DESTROY | none; `cancel_pending_arm` on release → unchanged |
| `m_pending_slot_activations` | `MirrorRegistry::drain_pending_slot_activations`, `mirror/xrr_mirror_weapon.cpp` | the same item, present and drawn | `ACTIVATE_TIMEOUT_MS` 6 s, wall clock only, so one stall frame can expire every queued arm at once — a candidate cause of the unexplained "mirror weapon arm timeout" burst †; `rearm` recovers when the item lands → bounded by the item's release edge instead of the clock |
| `m_pending_setups` | `MirrorRegistry` | the mirror's client object | none; despawn edges and teardown → it is the online step itself |

**A peer waiting for the host's answer (A2, step E).** Each waits with its own timeout; under A2
the answer is the host's change to the world, and there is no pending-request table.

| Wait | Where | Today | Under A2 |
|---|---|---|---|
| the use-intent `resolve` poll | `xrr_use_intent.request`, `xrr_use_intent.script` | 0.5 s poll, 12 s timeout | stays: `resolve` is a pure read of replicated state, the peer watching for the world change |
| the possession in-flight mark | `XRR_INTENT_INFLIGHT_TTL_MS`, `sync/xrr_possession.cpp` | 5 s TTL | stays for a take, a ground take and a disassemble; a routed drop's mark has no time-out and refuses a use, a window move, a second drop and, once sent, a script release (`drop_routed.lua`; the window move not scriptable †) |
| the NPC lock pending claim | `sync/xrr_npc_lock.cpp` | not read | unchanged |
| `pending_parts_resync` | `net/xrr_item_intent_send.cpp` | `ready_at_ms` | not read → step E classifies |

**Stays, with its owner (host emit retries, deferred host decisions).** The sender owns the retry
and re-emits.

| Queue | Where | Waits for | Clock |
|---|---|---|---|
| `pending_creations` | `xrr_item_facts_host_tick`, `sync/xrr_item_facts_host.cpp` | the host's own entity | 120 frames → unchanged |
| `pending_rejects` | `sync/xrr_item_facts_host.cpp` | one frame | 1 frame → unchanged |
| `deferred_box_sends`, `deferred_trader_ready` | `sync/xrr_container_sync.cpp` | the host's restock | 1000 ms / 3000 ms → unchanged |
| `s_pending_materialize` | `xrr_tick_possession`, `sync/xrr_possession.cpp` | the avatar's materialise | no deadline; ends when the avatar is released or the level is torn down, and the next `CLIENT_READY` re-queues ([xrr_deferred_queue_deadlines.md](../ids/xrr_deferred_queue_deadlines.md)) → unchanged |
| `m_pending_grenades` phase 2 | `MirrorRegistry::drain_pending_grenades`; the host's pre-filled relay entry in `net/xrr_rpc_player_sync.cpp` | the thrower's activation | waits while the record keeps its section and its spawn is queued, otherwise 2 s and 60 frames; the peer then releases the copy and the throw's visual is lost → unchanged |
| `s_pending_settles`, `s_pending_avatar_drops` | `sync/xrr_possession.cpp` | the next frame's possession step | frame-stamped → unchanged |
| `window_creates` | `sync/xrr_container_intent.cpp` | the chain-window create's client object | 120 frames → unchanged (the peer's own leased create) |
| `pending_take_batches` | `sync/xrr_container_intent.cpp` | the next poll | per frame → not a wait, a batch |
| the MCM upsert and remove batches | `sync/xrr_mcm_sync.cpp` | the next flush | batch → unchanged |
| `m_pending_shots` (the NPC broadcaster) / `m_pending_actor_shots` (`XrrNetManager`) | `ai/xrr_ai_broadcast.cpp`, `net/xrr_net_manager.cpp` | the tick's flush | per tick → accumulators, unchanged |
| the held news (`pending`, `HostNewsSessionState`), `m_pending_join_notices`, `pending_refresh` | `net/xrr_rpc_world.cpp`, `XrrNetManager`, `sync/xrr_container_sync.cpp` | the game being live, or a UI refresh | not read → UI, unchanged |
| `m_pending_restore` (`XrrNetManager`), `m_deferred_equipped` (`XrrPlayerDummyRegistry`) | `net/xrr_net_manager.cpp`, `player/xrr_player_dummy_registry.cpp` | the join's gear restore | join flow → unchanged |
| `pending_trade_npc` | `sync/xrr_trade_sync.cpp` | not read | not read → unchanged |
| `s_pending_blobs`, `s_gear_inflight`, the helicopter's pending death and explosion mask | `sync/xrr_world_seed.cpp`, `sync/xrr_possession.cpp`, `sync/xrr_heli_sync.cpp` | not read | not read → unchanged |

**Stays as the dispatcher's own holds (a known gap, untouched here).**

| Hold | Where | Under the model |
|---|---|---|
| `m_deferred` (the budgeted backlog) | `XrrRpcDispatcher::dispatch_pending` | unchanged; the watermark it is filtered by stays |
| the deferred `LOAD_LEVEL`, the actor-state hold | `XrrWorldEntry` | unchanged |
| the deferred `CLIENT_READY` | `XrrHostTransition` | unchanged |
| `requeue_superseded_boot`, `purge_type(PEER_LEVEL_REQUEST)` | `XrrNetManager` | unchanged: boot-flow edits, not waits |

Count: of about 30 state queues, 8 wait for a record or an id claim (two of them row parks with no
deadline, one holding item state), 8 wait for the client object and keep a queue of their own,
the mirror keeps its caches and its item wait, 4 are a peer waiting for the host's answer (A2),
and the rest keep an owner that re-emits or are the dispatcher's. Two deadlines are still wall
clock only, so one stall frame can expire them: the mirror claim retry, kept as the load hold's
escape (C4), and the weapon-arm queue, a local fix that belongs with the deadlines doc.

## 5. How the existing designs fit

| Design | Place in the model | Conflict |
|---|---|---|
| [xrr_session_structure.md](xrr_session_structure.md) | built. Its track T0 is track A here and its T3 is the built half of track B; its phases and declared lifetimes are what A3, C3 and E5 lean on | its §2.2 lists the corrections it owed this doc; they are folded in here. It built direction as two switches, not as a pre-gate, and left the `relay` column out (§2) |
| [xrr_declared_message_semantics.md](xrr_declared_message_semantics.md) | E1–E6 and Stage 0 | its §4.1's `rel` and `relay` columns are withdrawn for a `reach` column and sends overloaded on the role (§2). Its §4.5 (the echoed epoch, the section crc) and §4.6 (the relay frame) are re-cut as track H ([§6](#6-migration)); its §4.3 (`RESULT`, a per-request token, the pending table) is withdrawn here (A2). Its §6 ("direction only") is replaced by §3–§4, and its F3 line "one per-id park, invalidated on release" by C3's row-owned park |
| [xrr_packed_reliable.md](xrr_packed_reliable.md) | an envelope wrapper under E1 (`dir=ANY`); on hold until a GAMMA join is measured | none; §2 states why every addition here keeps it buildable |
| [xrr_gns_lane_separation.md](xrr_gns_lane_separation.md) | a `lane` column under E1, if its trigger fires | it breaks "one ordered stream" ([world_sync_overview.md](../../guides/world_sync_overview.md#rules-every-path-follows)), which C3 leans on. Its own §4 names the ordering audit as the cost; E1's classification pass is that audit's first half |
| [xrr_script_fingerprint.md](xrr_script_fingerprint.md) | the handshake, beside the table fingerprint | none |
| [xrr_deferred_queue_deadlines.md](../ids/xrr_deferred_queue_deadlines.md) | C3 answers its "classify the three parks": two are row parks and lose their deadlines; the mirror claim retry is not a row and keeps its 5 s as the load hold's escape. Its materialize and grenade rows stay as written | none |
| NPC-player parity (built: [NPCs against players](../../engine/npcs-against-players.md#npcs-against-players)) | the *perceived player* use of the identity primitive (A5) | the two uses share `XrrPlayerIdentityCall`; A5 names them so a site picks the right one |
| [xrr_host_authoritative_ph_logic.md](../world/xrr_host_authoritative_ph_logic.md) | A1 applied to physics-object logic: a Lua-only simulation of host-owned state on the peer (A4 kind 1) replaced by a host fact. Psy phantoms were the same case and are built: the peer reads the host monster's current enemy ([world_sync_creatures.md](../../guides/world_sync_creatures.md#records-not-rows)) | none |

## 6. Migration

Every commit is a hard cut-over that deletes what it replaces, with an in-game gate: host + 1 peer,
"3p" where relay or attribution is in play — a 3p gate is a scripted run of three instances on one
machine (`test.ps1`, `tools/xrr_test/`), not a tester session. The work is nine **tracks**. A
track is one idea landed in order; inside it, "per kind" or "per domain" means one gated commit
each, in the stated order. Tracks depend only where the graph says, so after the envelope lands,
four of them can run side by side. Most steps have a player-visible gate; the rest are the
refactors that make those steps one-line changes, and each is listed under the step that needs it.

**The order, by step — decided.** Tracks do not land whole; the order is:

1. The behaviour fixes, track E's first commits: the trade money refund; the put and sell
   put-back; a refused level request cancels the fade for the other players and clears the
   notice latch; F5 and F9 ask the rule the peer already holds; the host's refusal log lines; the
   three refusal messages; `wpo:replace_part`. Built, not run in-game †, except the trade money,
   which waits for its design (A2).
2. Track G's streams that need no send result. Built, not run in-game †.
3. Track D step 2: rows stop being dropped on a deadline, the condition C4 rests on. Built, not
   run in-game †.
4. Track C.
5. Track B's send step: sends by role, the `reach` column, the level-or-world mark. The sends
   and the column are built, not run in-game †. The reach of the fourteen split types is built and
   run with host + one and host + two peers; nine types' join window is not run †
   ([§2](#2-the-envelope-f1)). The mark, the payload-claimed sender checks and the quicksave
   identity entry are built and run by their scripted tests (B); the use-intent and `__dlg:`
   identity entries are not built ([§8](#8-open-questions)).
6. Track G's pollers, which need the sends' `bool` return, and track F. The pollers are built, not
   run in-game †, with a residue left ([§8](#8-open-questions)). Of F, the task verdict's reach is
   built and its transition case run by its scripted test, and the stash's parked adds and the role
   spots' tracking end with the world, each save-load case run by its scripted test; the map-spot
   delta's `WORLD` reach is built, not run †. Track D step 1, the row flags, is built
   beside them and its join gate run by its scripted test.
7. The routed drop. Built, protocol 158, and run by script on base Anomaly: `drop_routed.lua`,
   `drop_refused_by_host.lua`, `drop_on_death.lua`, `drop_answer_across_transition.lua` (host +
   one peer), `drop_routed_3p.lua` (host + two peers), with `item_possession.lua`,
   `gift_right_after_create.lua`, `host_ends.lua`, `host_solo_transition.lua`,
   `item_sync_gaps.lua` and the `base_pass` suite still passing. Not run †: GAMMA and anything by
   eye. Left open: a reload, an unload, an attach and a detach of an item whose drop is in
   flight, and the PeerDb row a sent drop leaves on the next level ([§8](#8-open-questions)).
8. Track H, in its own order: the stale-request gate, the live mark, then the avatar's lag
   field, which bumps the protocol. All three are built and none is run by eye †; the gate and
   the live mark are run by scripted tests with host + one peer, and the lag value is not
   observable. Its step 3 is not planned.
9. Track I: the pump leaves `CActor::UpdateCL`. Planned from a read of the tree at protocol 159.
   Four steps: the move, the re-cut of `m_game_loaded`, session service apart from the world
   tick, then the live state owned by C++ around the scheduler pass. All four are run by
   script with host + one peer and the three-player tests; the third took the fallback shape (two
   named halves, one per-frame call from the level or the menu) and closes the solo-ESC-menu join
   gap. None is run by eye or on GAMMA †.

Step 1 holds the defects a refusal turns into a loss (a refused put or sell destroys the item, a
refused buy takes the money, a refused level request locks the other players for 15 s), but they
are not the only proven losses: [§6.1](#61-the-gaps-behind-each-track)'s live column had D
dropping rows on a deadline and G losing NPC weapon state with one packet, which is why G's
streams and D's park come next. Steps 1, 2 and 3 owe their in-game gates, listed under tracks E,
G and D. G's pollers need the `bool` return of B's sends, which is built, and F's task fix
reads the level-or-world mark, which is built too, so F can start. The routed drop is the
riskiest change in the design and fixes a rare case, so it comes late. B's other leftovers go
with the track that needs them.

The first draft ranked the tracks by what had
been seen in play and put D first on "a mirror's position and animation stalling after a load".
That symptom has no trace in the code, the guides or the commit history, and what is seen in play
is different: a mirror keeps a script animation the host's NPC has left (an NPC that stood up from
a campfire and walked off slides in its sitting pose on the peer until it corrects itself). Its
cause is not established; the script-animation clear is a reliable edge the host sends only while
its own queue is non-empty (`CStalkerAnimationManager::clear_script_animations`), so an edge the
host never sends is the first suspect †, and that is track G's subject, not D's. That edge is now
sent: the pop that empties the host's queue (`script_play_callback`) sends the clear too †. Whether
it ends the slide is the in-game check of [§8](#8-open-questions).

"Seen in play" is also a weak ranking for this layer: a refusal nobody was told about and an edge
that never arrived are things that silently did not happen, and they take an attentive player to
notice. So the tracks are ranked by the gaps proven in the code, in
[§6.1](#61-the-gaps-behind-each-track), and by cost. Sessions with three or more players are
regular, so the relay and attribution steps and the "3p" gates are not rare-case work.

A and the first half of B are built, so every remaining track can start; D never depended on
either. E, G and D are built in part (steps 1, 2 and 3). The sends' `bool` return is built, and
G's pollers are built on it †; F's task step needed the level-or-world mark, which is built, and the
world reach of its two types (C2), built for `FORCED_TASK` and, with the credit parking, for `QUEST_REWARD` †.
The stash step needed the world reach of `MAP_SPOT_DELTA`, which is built.

```mermaid
flowchart LR
    A[A  Stage 0 fixes, built]
    B[B  Envelope and sender, built in part]
    C[C  Authority]
    D[D  Rows and records, built in part]
    E[E  Requests, built in part]
    F[F  Snapshot domains]
    G[G  Delivery, built in part]
    H[H  World identity]
    A --> B
    B --> C
    B --> E
    B --> G
    B --> H
    B -.->|level-or-world mark| F
```

**A — Stage 0 fixes. Built.** Semantics §3: the `PLAYER_DIED` relay is reliable
(`handle_player_died`) and a kill whose killer has no avatar credits nobody (`host_npc_killed`).
Owed: the 3p half of the gate, a peer death seen by a second peer, has not been run.

**B — Envelope and sender. Built in part.**
1. Built: the `dir` column, hashed, and the switches cut by direction, so a message arriving
   against its direction has no case and is dropped. Owed: the 3p run with the "no case for
   this role" line silent. Built, not run in-game †: the sends overloaded on the role with the
   tidy of the primitives, and the `reach` column holding each type's fan-out reach as it was
   (E1). Owed: the RPC-out stats per type unchanged from a baseline run. Built:
   `PLAYER_STATE`'s, `PLAYER_DIED`'s, `PEER_ANIM`'s, `ACTOR_SHOTS`'s, `WPN_STATE_EDGE`'s,
   `PLAYER_GRENADE_THROW`'s, `WOUNDED_STATE`'s, `VEHICLE_STATE`'s, `MOUNTED_GUN_STATE`'s and
   `DETECTOR_BEEP`'s relays reading their row's `READY`, and `PLAYER_CHAT`'s, `PLAYER_TAG`'s and
   `PLAYER_EQUIPPED`'s rows and relays all `CONNECTED`, and `INTERACT`'s both `WORLD`. The 3p
   gate, a joining peer getting the host's own copy and a relayed copy under the same rule, is run
   for `PLAYER_CHAT`, `INTERACT`, `PEER_ANIM`, `PLAYER_TAG` and `PLAYER_EQUIPPED`
   (`tools/xrr_test/tests/reach_unification_3p.lua`); the other nine types' join window is not run †. Built and run: the level-or-world mark, the
   `scope` column. Gate: on a peer crossing a level, a `WORLD`-scoped message the host sent before
   the peer's `LOAD_LEVEL` and still queued when it ran is applied on the new level, and a
   `LEVEL`-scoped one queued the same way is named in the peer's `dropped … messages that preceded
   LOAD_LEVEL` line; messages the host sends after its `LOAD_LEVEL` are not affected. Run with host
   + one peer, Zaton → Jupiter: `tools/xrr_test/tests/scope_survives_transition.lua`. The peer holds
   its non-join-flow dispatch (`xrr_test_hold_dispatch`) so the host's sends are queued when
   `LOAD_LEVEL` arrives. `CONTAINER_READY` was dropped; `FORCED_TASK`, `MAP_SPOT_DELTA`,
   `SQUAD_REGISTRY`, `ACHIEVEMENT_EARNED` and `ITEM_SPAWN` were kept, and on Jupiter the verdict
   applied after the hold's release, the stash mark was removed and the new squad was in the
   peer's registry; every dropped type was a `LEVEL` row, and no no-case or malformed line
   appeared. `QUEST_REWARD` is in the same test (kept, applied after the peer's
   `set_game_loaded(true)` on Jupiter, its reward item arriving once), not yet run †. Not run †: a real task ending on the peer from a surviving verdict (the test's verdict
   names a task nobody holds), the achievement's reward path, the `FORCED_TASK` host-reload hazard,
   the surviving `STASH_REMOVE` backpack return, and the other `WORLD` rows across a transition.
2. Built: the dispatcher's context (`XrrUp` / `XrrDown`), which replaced the per-handler sender
   resolutions. Built and run: the payload-claimed sender (E2), checked with `xrr_sent_by` in
   fifteen more handlers (sixteen call sites, `WOUNDED_STATE` holding two) and read from
   `up.sender` in `host_give_item`. Run with host + one peer: `forged_sender.lua`, the last test
   of `base_pass`, refused each of the sixteen forged types once and applied none; the suite's
   tests before it and a three-player run logged no refusal of a legitimate message. Not run †:
   that no forged copy is relayed (needs a second peer forging), forgery with three players, the
   `PLAYER_STATE` coalescer guard. Left, each its own commit:
   - the Lua identity entries (A5). Built and run: the quicksave entry, the requester's identity
     around the `on_before_save_input` callback alone in `OnPeerQuicksaveRequest`.
     `peer_save_gate_identity.lua` (host + one peer): the host's save gate saw the requesting peer's
     avatar as `db.actor` and `AC_ID`, and the host's actor again afterwards. Not run †: the
     no-avatar fallback, a real campfire-mode refusal. Not built, on what
     the code showed: the use-intent entry, because a swap around every verb in `dispatch` changes
     nothing for most verbs and breaks `gso:corpse_stash` (GAMMA's `treasure_manager` keeps the
     rare-stash counter in the host actor's pstor), so the verbs that need the requester keep
     opening the identity themselves ([peer_world_actions.md](../../guides/peer_world_actions.md#decisions-that-stand));
     the `__dlg:` entry, because its one `db.actor` row, the ISG psi helmet, credits the host on
     purpose ([quest_task_sync.md](../../guides/quest_task_sync.md)). `_G.xrr_quest_accept_conn`
     stays: its readers need the connection, not an identity.
   - `xrr_acting_player()` only with the first engine-side site that needs it (A5).

`PACKED` enters wherever the GAMMA join measurement says, after B.

**C — Authority.** Needs B's built half only. Five steps, of which 3 and 4 are withdrawn.
1. The create gate asks the peer session; `SetClientCreateGate` a deprecated no-op (A3). Built,
   not run in-game †; no `xrr_patch_client` row became redundant (A4). A peer-console
   `alife():create` before any patch runs cannot be executed: no Lua runs on a peer before
   `apply()` except inside the a-life constructor. Gate: `create_gate_peer_role`, where a peer that
   called `SetClientCreateGate(false)` still has its parentless `create` and `create_on_level`
   refused while a create into its own actor lands, and the host's parentless create still works;
   a join and a rejoin still boot.
2. The script gates, one kind per commit: the switch flags of what the host pins + `kill_entity`
   (built, not run in-game †; no `xrr_patch_client` row became a pure restatement: the
   `utils_obj.switch_online` mute also covers peer-held and missing ids); the script-kill gate (K1,
   built, not run in-game †, `script_kill_refused`); and, decided and not built, the pstor apply
   written raw with the reconcile at `SNAPSHOT_END` (P2) and the se-data replace with its log line
   (S3), which replace the `save_var` wrapper and the `se_save_var` refusal, so nothing needs routing
   first ([script authority gates](xrr_script_authority_gates.md)). Each commit deletes
   the `xrr_patch_client` rows it makes redundant, read first (A4). Gate per refusing kind (switch flags, kills): the peer-console write is refused with its log line; the host's
   same write lands on the host, and reaches the peer where the kind has a channel (a creature's
   switch write reaches it as the creature's offline edge; a non-creature's switch flags and
   `kill_entity` have none); a death callback's loot spawn on a peer is still refused. For the
   switch kind, a peer-held box's flags still take the peer's write (`switch_kill_refused`).
3. Withdrawn: the apply-scope template. No marker is opened nested, so it would change no
   behaviour, and nothing is left to ask a new one ([§7](#7-rejected-alternatives)).
4. Withdrawn: the setter gates for the relation matrix, goodwill and NPC infos. The host's own
   apply passes the same setters, no engine path writes them for a mirror, and a peer derives the
   body-search flags itself ([§7](#7-rejected-alternatives)).
5. The local names registered in `is_local`, each by name after its in-game look (A1, §8).
   Gate: a registered name no longer crosses; no base-level restrictor changes its
   `block_is_shared` class.

**D — Rows and records. Step 1 built and its gate run by script; steps 2 and 3 built, not run in-game †.**
No dependency. Three steps; creatures already come online from their rows.
1. The flags byte into every row entry, and a flags section into the cut (C1); the flag queue keeps
   its lifetime. Gate: a `fix()` pin holds after a join; a prop attached before the join is attached
   on the joiner's mirror, read off the mirror's item, since the symptom has never been seen by eye.
   Run with host + one peer by `row_flags_join.lua`, with a prop (`pri_a15_documents`) in place of a
   torch: vanilla `sr_light` releases a stalker's torch by day. The torch itself, and a same-level
   reload or a save load for the pin, are not run †. Wire: bump (rows).
2. The row parks, built (C3, C4). As built:
   - the claim refuses an id taken with no server entity and no lease, logged, so a Wait is an
     occupant on its way out (`xrr_claim_host_id`);
   - the creation-row park and the squad-row park have no deadline and end only for the reasons C3
     names; a creation entry claims every child before anything registers, on the offline path too,
     and skips a child the host released or the claim refused; `creationrows::peer_forget` drops
     every entry with the released root and skips a released child, with its held states;
   - an `ITEM_STATE` for an id in a parked creation entry is held there (`peer_hold_item_state`);
     its record fields are baked into the entity before a spawn into an online parent
     (`bake_held_states`), the states are replayed when the entry lands (`Apply::Landed`) and
     discarded when it ends without landing (`Apply::Ended`);
   - a local release no longer erases the squad row parked at that id (`peer_forget_links`);
   - a ground `ITEM_SPAWN` whose claim waits parks in `pending_ground`, which a later fact for the
     id ends, retargets or merges into;
   - a creature's child row whose claim waits is parked as a creation-row entry with the rows under
     it (`MirrorRegistry::register_child_rows`), and lands into the creature offline or online;
   - a `WORLD_OBJECT_SPAWN` whose claim waits parks in `parked_spawns` (`retry_parked_spawns`);
   - the grenade's first phase retries a waiting claim for 2 s and 60 frames or the fuse, drops
     the copy when another object takes the id meanwhile, and ends on an `ITEM_REMOVE` for the id
     (`MirrorRegistry::drain_grenades`, `drop_waiting_grenade`);
   - every park traces a long wait once a minute, never dropping for it (`XrrParkWaitLog`);
   - an `ITEM_STATE` for an id in a parked entry whose own object is here and stays applies at once
     (`keeps_own_object`); a held state is replaced only by a later one carrying all its fields,
     and one with `SE_DATA` never;
   - the host withholds `ITEM_STATE` for a free-standing item the rows do not carry until it has
     been sent to peers as a ground `ITEM_SPAWN` (`announced_ground`, `unannounced_ground_item`,
     `sync/xrr_item_facts_host.cpp`): that spawn announces it, with its se data.

   Unchanged on purpose: the mirror claim retry's 5 s (C4), `drain_pending_mutations` (it already
   waits while the row is parked), `pending_parented` and the stash's parked adds (C3). Test-only
   console hooks, registered only under `-xrr_test` / `-xrr_suite`: `xrr_test_claim_hold`
   (claims of one id or section wait), `xrr_test_reserve_id` and `xrr_test_free_id`. Gate:
   "state before its row lands" reproduced before, gone after (a creation row held by
   `xrr_test_claim_hold`, an `ITEM_STATE` for it, then the hold released); a state held while the
   row is parked is on the client object after the row lands into an online parent (the
   condition read on the peer's object equals the host's); a creation row, a squad
   row and a ground `ITEM_SPAWN` held across a forced stall frame each land; an id recycled while
   its old tenant's GE_DESTROY is pending still lands its facts; a squad row parked
   behind a local squatter lands once the squatter is released; an id reserved with
   `xrr_test_reserve_id` is refused at once with its log line, and a mirror on it drops without the
   5 s wait; a creature's child row held by `xrr_test_claim_hold` lands in the creature after the
   hold is released, both with the creature offline and online; a world object and a peer grenade
   held the same way spawn once released (the grenade within 2 s or its fuse); a world object, a
   ground spawn and a creation row held past 10 s each log one `still waiting after N s on …` line;
   an `ITEM_STATE` on a ground item the host announced and then took offline reaches the peer; an `ITEM_STATE` on a runtime
   ground item before its online reaches no peer and its se data arrives with the `ITEM_SPAWN`. The
   object waits are not part of this step.
3. Each fact kind writes its record, one kind per commit (C3). The inventory is read †:
   condition, ammo, addon state and upgrades already have a record field and are written when
   the copy is offline; GL rounds have a field (`CSE_ALifeItemWeapon::a_elapsed_grenades`) that
   `xrr_apply_item_refresh` does not write; remaining uses have none, and vanilla's home for
   them is Lua (`bind_item.item_uses`). A row keeps the entity's `client_data`, the carrier of
   the copy's starting state ([§7](#7-rejected-alternatives)); each fact that can change while the
   copy is offline gets a home of its own, so an older blob cannot undo it. GL rounds, with the
   engine edit and the online refill [xrr_item_rows.md](../ids/xrr_item_rows.md) names; then
   remaining uses and a plain item's condition written to the peer's `bind_item` tables. No
   `client_data` is written from the peer: it is empty for almost every offline copy and its
   format is the whole `save()` chain plus a mod-defined binder tail. Gate per kind:
   a fact applied to an offline copy is identical after the copy's online.
   Built, not run in-game †: GL rounds reach the record
   (`bake_into_cse`, `xrr_apply_item_refresh` and the link bake write `a_elapsed_grenades`); the
   engine half is its own commit. Remaining uses, and a plain item's condition, go into the
   `bind_item` / `item_device` tables for a copy with no client object (`xrr_item_saved_set`,
   one call per fact; uses as a single-key store, condition only over an existing entry), and the
   uses rider states a live item's uses too; a launcher count is a statement, 0 included, for a
   snapshot with a launcher. A non-modular weapon's scope index is in the record (attach and
   detach write it), and an engine fix makes `CWeapon::net_Spawn` read it for every weapon. Fire mode and launcher mode ride rows as the client-only
   flag `XRR_ROW_MODES`, set by the host only for a live weapon off its defaults, with the values in
   the row's record fields (baked from the live object at row write, copied into the peer's queue at
   row read, applied after online); a mode delta on a host-live weapon is not carried. A launcher weapon's record has two layouts, picked by its
   grenade-mode flag; every co-op read and write goes through one decode and one encode
   (`xrr_read_weapon_record`, `xrr_write_weapon_record_normal_layout`; a live weapon's row instead
   takes the engine's own export, `export_live_weapon_into_record`), which writes the normal-mode layout and
   clears the flag; a newer ammo fact on an offline launcher weapon drops that copy's blob.
   Test-only console hook, registered only under `-xrr_test` / `-xrr_suite`: `xrr_test_state <id>
   [field ...] [set_ammo=N] [set_gl=N] [set_gl_type=N] [set_addons=N]` on the host
   (`xrr_test_state_cmd`, `sync/xrr_item_facts_host.cpp`) writes the named values through
   `xrr_apply_item_refresh` (the record's encode, and the live object if there is one), then sends
   the item's `ITEM_STATE` through `xrr_broadcast_item_state`; fields `condition`, `count`, `ammo`,
   `ammo_type`, `addons`, `uses`, `upgrades`, `gl`, none named = all of them. The primary's rounds of a weapon
   offline in grenade mode have no record home.

**E — Requests. Step 1 built, except the trade money; not run in-game †.** Needs B's built half.
The item ops are settled (A2): a take, a gift and a drop
are routed, and the host's fact is their answer; a put and a sell stay local-first, the `REMOVE`
behind them is sent only for an item on the ground, and every refusal arm of a put and a sell puts
the item back with `xrr_put_back_item_to_sender`, a buy's with `xrr_restate_item_to_sender`. A2 says how the drop's seam, a trade's money and an item the host
has not heard of are built; the trade money's per-item price and its seam are not designed, so
that commit is written once they are. The other intents apply nothing before the host's fact, or
apply first with a refusal that is unreachable or cheap; a refused save, load or level request
sends a message to the requester on a carrier that exists, and no other refusal message is added
(A2). There is no pending table, and use-intent's `resolve` poll stays. Commits, in this order,
which is step 1 of the order above: the trade money kept or refunded per item (not built); the
put and sell put-back with the `REMOVE` withheld; a refused level request cancels the fade for the
other players and clears the host's notice latch (`mark_notice_sent`, from
`xrr_join_notify_transition_pending`, which stayed set, so the host's next transition skipped its
own announcement). The fade comes from the peer's own Lua accept, which sends
`TRANSITION_PENDING` before `PEER_LEVEL_REQUEST`, so the host cannot test before it notifies;
the fix is the cancel in `handle_peer_level_request` (`net/xrr_rpc_join.cpp`), and the latch is
consumed on the accepted path too, where the relay re-latched it after the inline transition had
consumed the notice. Then F5 and F9 ask the rule the peer already holds (`xrr_callbacks.script`);
the refusal log lines; the refusal messages (A2); `wpo:replace_part` on a slot another player
changed, which spent the part and showed success (A2). All built except the trade money. The
routed drop is step 7 of the order. It needs nothing from H.
Wire: no payload change is expected for the item ops. Gate per request: refused on purpose, the
host's log has one line for the refusal, and for a save, load or level request the message
shows; a dropped item lands on the ground only with the host's fact; a wallet a peer picks up
leaves no ground item on the host; a thrown grenade, an emptied ammo box and a destroyed item
still leave the inventory as before; a put into a container released a moment earlier comes back
to the inventory, also when the peer's copy of the container went first and took the item with it;
a refused sell takes back its money, a refused buy refunds it, and a second
click on Buy inside the round trip charges once; after a refused level request the other
players' fade lifts and the host's next transition announces itself; a refused
`wpo:replace_part` keeps the part; 3p: two peers' concurrent requests of one type each resolve to
their own requester.

**F — Snapshot domains.** Two steps. Tasks need B's send step, whose level-or-world mark is built.
1. Per domain, one commit (C1, C2). The companion infos: the clear strips the flag from online
   mirrors; no dependency. Tasks: `FORCED_TASK` and `QUEST_REWARD` are scoped `WORLD`, so a verdict
   or reward queued ahead of the peer's `LOAD_LEVEL` survives the drop †; `FORCED_TASK`'s row
   reaches `WORLD` (built), so a verdict sent during the peer's load reaches it and is applied after
   it. `QUEST_REWARD` reaches `WORLD` and is parked on the peer until its world's progress restore ([§8](#8-open-questions) item 2) †. Role and sterrain spots are out: no stale one survives a world rebuild (C2). A stash spot
   survives the peer's own level change (run), so `MAP_SPOT_DELTA`'s row reaches `WORLD` (built):
   a remove sent during the peer's load reaches it instead of a reconcile at the transition. Two lifetimes are corrected here, each its own commit and each only once its defect is
   reproduced: the role spots' `tracked` set and the stash's parked adds end with the world, not
   the session. Both halves are built and each has its save-load case run by its scripted test.
2. The pstor baseline (C4), designed in
   [xrr_pstor_restore_baseline.md](xrr_pstor_restore_baseline.md): no later apply is needed, since
   the actor-state hold already replays the restore at the actor's first update (run by
   `save_load_cut`), and what still leaves a key unapplied is a data fault a retry repeats. Built,
   not run in-game †: `handle_restore` skips a malformed entry and logs each key it did not apply;
   the peer's pstor report waits for the join (`reports_open`), so no report runs before the task
   bulk, where it would delete the peer's own task keys on the host and send host task fields as
   its own.
   Gate: `tools/xrr_test/tests/pstor_first_report.lua` (written, not run †), which also checks that
   a key that arrived before the actor existed is present after the first update.

   Gate per domain of step 1: a join and the
   same state reached by deltas produce identical peer state (one scripted test); a companion
   dismissed while its mirror stays online loses its flag on the peer; after a cross-level
   transition a task the host closed meanwhile is closed on the peer with the host's verdict
   (run by `tools/xrr_test/tests/forced_task_during_load.lua`), and its reward arrives (not
   built); role marks are present on the peer after a host save load (run through a `MAP_SPOT_DELTA` role add by
   `role_marks_after_save_load.lua`; through the join bulk †); a stash spot the host removed during
   the peer's cross-level load is gone on the peer (`stash_spot_survives_transition.lua`, not run at
   `WORLD` reach †).

**G — Delivery. The four streams and the pollers built, not run in-game †; the chunking built and run.** Its
streams need B's built half only; its pollers need B's send step. One
stream per commit (E4, semantics stage 2). The stream moves need no column; the sends' `bool`
return does touch every send site, so it lands with B's send step, and the pollers' commit
follows it. Streams,
each with the gap it closes: NPC weapon state and invulnerability to reliable edges; the monster
control begin edges from the hooks that already raise the end edges; helicopter death on
`HELI_LIFECYCLE` only; the stale check on artefact positions, mounted guns and the two disguise
streams; the pollers' baseline moving only on a sent report; `ARTIFACT_POS` chunked. The first
four are step 2, built and not run in-game †; the pollers are step 6, built and not run in-game †;
the chunking is built and run with host + one peer by its scripted test. As built:
- **NPC weapon state and invulnerability** are a new inner row of `NPC_EDGE_BATCH`,
  `NPC_STATE_EDGE`, with the sub-action `NSE_WEAPON_STATE` or `NSE_INVULNERABLE`
  (`ai/xrr_ai_flags.h`). The weapon state is raised from `CWeapon::SwitchState` for a live host
  stalker's held weapon, and only for a switch into `eReload` or out of it: shots ride `NPC_SHOTS`
  and a swap `ALIFE_NPC_WEAPON_CHANGE`, so no other state has a consumer on the mirror.
  Invulnerability is raised from the `CCustomMonster::invulnerable` setter on a change only. `FLAG_RELOAD` is no longer set
  for an NPC, and the mirror's reload is driven by the edge alone. A mirror that spawns later takes
  invulnerability from its online entry; there is no weapon-state seed, so a mirror that comes
  online mid-reload shows none of it.
- **Monster control begins** are raised inside the coms (`CControlJump::start_jump`, the host
  branches of `CControlRotationJump`, `CControlThreaten` and `CControllerPsyHit::activate`), not from
  `CControl_Manager::activate`, because a com can end inside its own `activate()`; the payload is
  unchanged. A mirror that comes online during a control action plays none of it, and the
  mirror-side preempt in `CControl_Manager::capture` now runs more often.
- **Helicopter death**: `HELI_LIFECYCLE` carries DEATH and EXPLODE, the dead bit left `HELI_STATE`,
  and a joiner is seeded with the death of every heli already dead (`xrr_heli_send_join`,
  `sync/xrr_heli_sync.cpp`).
- **The stale check** is one helper, `XrrStampGate` (`net/xrr_host_clock.h`), on `ARTIFACT_POS`
  (per artefact), `MOUNTED_GUN_STATE` (per gun and driver on the host, per gun on a peer, where the
  host restamps what it relays), `PEER_DISGUISE_INPUT` and `DISGUISE_SUSPICION`. It is a strict
  compare with no re-seed; each gate is reset where its author or that author's clock can change †.
- **The pollers.** The world m_data cache (`push_if_changed`) and the fixture mutations
  (`sync/xrr_world_seed.cpp`) already committed only on a sent report. The unreliable streams (the
  NPC bulk, `ARTIFACT_POS`, `VEHICLE_STATE`'s samples) get no result and heal by heartbeat or keepalive. The
  reliable pollers move their baseline only when the send went: `PEER_PROGRESS`,
  `PEER_PROGRESS_DELTA`, `PEER_STATS`, `PEER_CONDITION`, `PEER_PSTOR` (pstor and m_data),
  `PLAYER_EQUIPPED`, `PLAYER_INVENTORY`, `PLAYER_QUICKSLOTS`, the `PLAYER_STATE` join seed,
  `PLAYER_DIED`, `PEER_LIVE`, `RELATION_SYNC`, `MAP_MARK` focus, `ALIFE_ENTITY_ONLINE` squad rows,
  `VEHICLE_DAMAGE` and `LEVEL_MUSIC` †. What is left is in
  [code_architecture.md](../../guides/code_architecture.md#known-gaps) and [§8](#8-open-questions).
- **`ARTIFACT_POS` chunked**: `xrr_artifact_pos_host_tick` sends a tick's entries as packets of up to
  `XRR_BULK_CHUNK_BYTES` (68 entries), all under the tick's one stamp, with no cap on the count; the
  receiver already took each entry alone. Run with 300 path artefacts (`artifact_pos_chunks.lua`).

Wire: a bump for the NPC edges, one for the helicopter, and one shared by the four stale-check
streams; the control begins and the chunking changed no payload. Gate per stream: the gap it closes, reproduced
before and after; RPC-out per type and reliability otherwise unchanged.

**H — World identity.** Needs B's built half only. Re-cut against the tree at protocol 158: the
sender check, the routed drop and the item facts closed or moved most of what the first cut cited
([§6.1](#61-the-gaps-behind-each-track)). Four steps, independent of each other; the first two
change no wire, and the third is recorded but not planned. Steps 1 and 2 are run by scripted tests
with host + one peer, none by eye; step 4's lag value is not observable †. Already
in the tree, outside these steps †: the host no longer serves a joiner from a world it is replacing.
A `HELLO` is held while a host transition or a host save load is in flight (the
`SaveLoading` phase of `XrrHostTransition`) or no level is live, and answered once the world is
(`hello_wait_reason`, `xrr_release_held_hellos`, `net/xrr_net_handshake.cpp`). Open for this track:
the level-mismatch redirect frees and re-mints the peer's lease (§8).
1. **Stale requests after a host save load.** In `dispatch_typed` (`net/xrr_net_rpc.cpp`), behind
   the `CLIENT_READY` branch, drop every message from a peer whose reports are being discarded
   (`begin_report_discard`). `CLIENT_READY` is the only type that passes. The join-flow bit is not
   the criterion: `JOIN_INFO_PORTIONS`, `INFO_PORTION_DISABLE` and `ALIFE_TELEPORT` carry it and
   are applied to the loaded world today. Also applied today: `host_npc_killed` kills whatever is
   at the id, `handle_quest_accept` gives a task, and `DESPAWN_REQUEST`, `PEER_STASH_DEPLOY`,
   `PEER_MINE_PLANT`, `INTERACT`, `SLEEP_REQUEST` and `TIME_ADVANCE_REQUEST` run against the
   loaded world; `PLAYER_DIED`, `PLAYER_EQUIPPED` and `PLAYER_QUICKSLOTS` write the loaded PeerDb
   record. A handler that needs the sender's avatar already returns, since none exists until the
   `CLIENT_READY` (`xrr_handle_peer_npc_hit`; the destroyable and helicopter hits and the
   `PLAYER_STATE` capture not read). The gate replaces the four checks that exist
   (`dispatch_item_intent_up`, `handle_player_inventory`, `handle_money_transfer`, the
   `drop_report` in `xrr_peer_data_for`); `host_client_ready_passes_discard`, which ends the
   discard, and `keeps_wire_order`, which keeps a discarding peer's join-flow messages behind its
   `CLIENT_READY`, stay. No wire change. Gate: a quest accept a peer sends just before the host
   loads a save gives no task in the loaded world; a report the peer sends behind its
   `CLIENT_READY` for the loaded world is still applied.
   **Built, run by its scripted test with host + one peer, not by eye †**: the check in `dispatch_typed` counts each drop through
   `XrrPlayerManager::drop_report`, which leaves the peer's streams (`is_stream_sample`:
   `PLAYER_STATE` among them) out of the count logged when the discard ends, since the next sample
   supersedes a dropped one; a peer that got `SESSION_RESET` is discarded from that send on; the four checks are gone, and `xrr_peer_data_for` lost
   its `out_netid`, which only the discard set. Every host inbound path reaches the check: the
   transport pull (`XrrNetManager::pull_inbound_messages`) handles only `HELLO` inline and queues
   the rest; `XrrRpcDispatcher::dispatch_pending` (its `PLAYER_STATE` and `JOIN_PRE_COMPLETE`
   passes included), `dispatch_pending_join` and `XrrNetManager::replay_deferred_client_ready`
   all go through `dispatch_one`; relays run inside handlers. Test:
   `stale_requests_after_save_load.lua` (a quest accept, a despawn and two `PLAYER_EQUIPPED`
   sent inside the peer's `DETACH`; a quest accept behind the `CLIENT_READY`).
   A host level change gets no such gate: the a-life is the same, the ids stay valid, and the
   peer's departure reports are wanted. The host purges only `PEER_LEVEL_REQUEST` at level-live
   (`XrrNetManager::on_world_pass_end`), so a request queued across its own level change is
   drained on the new level, ahead of the sender's `CLIENT_READY`, while that peer is `Joining`
   and has no avatar. Three cases, read in the tree, none run †, and none fixed: each needs a
   request sent in the last moments before a host level change.
   - **A `DROP` intent** (`xrr_handle_player_item_drop`, `net/xrr_rpc_player_sync.cpp`). Gear the
     old avatar held has no entity after the reload and its id is re-reserved, so
     `host_promote_leased_id` refuses and `xrr_restate_item_to_sender` answers `ITEM_MOVE` to
     the sender: the drop is undone. A leased id never promoted is spawned at the dropper's
     old-level position and the peer's copy is retired, which is where the drop happened; so is
     a free, unleased id the dropper has a PeerDb row for, which the promotion adopts. The
     item is lost (`ITEM_REMOVE` `RETIRE`) only when another entity or lease holds the id, the
     id generator is at its floor, or the id has neither a PeerDb row nor a lease (not
     established whether that can exist).
   - **An info portion.** No caller reaches `handle_info_portion_payload` with no host actor.
     The window that exists is the frame or frames after `change_level`'s autosave, where the
     old actor still pumps `dispatch_pending_join`: a portion given or disabled then is applied
     after the save was written, lost on the host at the reload, and already rebroadcast to the
     other peers (`host_rebroadcast_info_portions`). The host then lacks a portion every peer
     has; a disable is undone for the party by the next `LOAD_LEVEL` snapshot.
   - **A sleep or time-advance request.** `handle_peer_sleep_request` and
     `handle_time_advance_request` check nothing about the requester. The host sleeps on
     arrival, `SLEEP_BEGIN` at `READY` reach finds no ready peer, and the peers get the clock
     jump through the join `TIME_SYNC` with no fade and no needs drain. A quicksave request
     saves at the host's arrival point with the gate judging the host's actor
     (`xrr_use_intent.requester_avatar` is nil); no wrong result established. A load request
     is always refused (`xrr_level_any_peer_in_flight`).
2. **The live mark** (E5). `LiveUnready` goes. A `PEER_LIVE` whose `CLIENT_READY` is held
   (`host_holds_client_ready`) is held behind it and replayed with it; a `PEER_LIVE` for any other
   `Joining` peer is dropped. No wire change. To settle first: every return of
   `handle_client_ready` that leaves the peer `Joining` without a `LOAD_LEVEL` to follow (a failed
   `sync_join_all`), since `PEER_LIVE` is sent once per world entry and a dropped one would hold
   the barrier until the peer leaves; and the `fake_start` pass of
   `host_client_ready_passes_discard`, which redirects behind an outstanding `DETACH`. Gate: a
   redirected peer does not open the barrier until its redirected world is live; a `PEER_LIVE`
   sent while the m_data prime holds the `CLIENT_READY` does not open it; a join, a transition
   and a save load still release it; the `CLIENT_READY` redirect still works. If a path is found
   that this leaves open, the echoed number comes back counted per peer and per `LOAD_LEVEL`.
   **Built, run by its scripted tests with host + one peer, not by eye †**: `XrrPeerStage` is `{ Joining, Ready, Live }` and
   `XrrPlayerManager::mark_live` moves only `Ready` → `Live`. In `dispatch_typed` a `PEER_LIVE`
   whose sender has a `CLIENT_READY` in `XrrHostTransition`'s deferred list
   (`holds_client_ready_from`) goes into that list behind it, so every existing drop of the list
   (`reset_for_level`, `reset`, `drop_conn`, the replay's stale-connection check) treats both alike,
   and `XrrNetManager::replay_deferred_client_ready` replays them in arrival order. The hold runs
   ahead of the report-discard drop: a discarding peer's `fake_start` `CLIENT_READY` at the redirect
   cap passes `host_client_ready_passes_discard` without ending the discard and can be parked, and
   its `PEER_LIVE` must follow the replayed `CLIENT_READY` that ends the discard rather than be
   counted as a report of the discarded timeline. A replayed `CLIENT_READY` that is deferred again
   lands in the fresh list, and its `PEER_LIVE`, replayed next, is held again behind it; one that
   redirects leaves the peer `Joining`, and its `PEER_LIVE` is dropped. A `PEER_LIVE` from any other
   peer that is not ready is dropped in `handle_peer_live`, before `mark_live`, the level music and
   `fire_peer_new_character`. The two items to settle first: `handle_client_ready` has no return
   that leaves a peer `Joining` without a `LOAD_LEVEL` behind it except the `xrr_sent_by` refusal of
   a forged `CLIENT_READY` (`sync_join_all` fails only for a peer already ready); the `fake_start`
   pass is the ordering above. The redirect's `clear_ready` is gone: a `CLIENT_READY` that is not a
   duplicate now always finds its peer `Joining`. `fire_peer_new_character` also requires the avatar
   online, because a `PEER_LIVE` replayed in the frame of its `CLIENT_READY` finds it spawned but not
   yet online; the starter items then wait for the next world entry, as they did when the
   `PEER_LIVE` beat the avatar. Accepted limit: a redirected peer whose own `ChangeLevel` raises a
   Lua error (`handle_load_level`'s rollback; an engine-side refusal is not detected) sends no new `CLIENT_READY` or `PEER_LIVE`, so the barrier stays
   closed until it leaves, where its old `PEER_LIVE` used to open it. Tests:
   `peer_live_held_with_ready.lua` and `redirect_keeps_barrier.lua`, both run with host + one
   peer; the redirect test drops the `PEER_LIVE` on the hold's replay path only, and was not run
   against the tree before the change.
3. **Item facts at a diverged id.** Not built, and not planned: nothing in the logs shows it.
   Each way a peer comes to hold an item at an id the host's world owns writes a `!` line, and
   across the kept logs (485 files, 173 with a peer session) the differing-section retire
   (`is <section> on the host — the sender's copy retired`) never appears, nor does
   `not promoted; the peer keeps`, a non-zero `starved mints` or `belong to a PREVIOUS world`.
   `NOT materialised; the peer keeps it` appears in four sessions: three are a `device_pda`
   against a `device_pda`, which a section check passes, and one is a bolt against a reserved id
   with no entity, for which the host sends no facts. Those lines are the watch: a
   differing-section one reopens this step. The recurring PDA collision is a separate defect,
   not read yet (`host_materialize_avatar_inventory`). A parked move latching onto a recycled id
   leaves no line, so the logs say nothing about it.
   The first cut's section crc on seven bare-id
   facts is withdrawn ([§7](#7-rejected-alternatives)); the three cases it leaves, should the
   step reopen:
   - A peer's drop at an id the host holds as another section. `xrr_restate_item_to_sender`
     (`sync/xrr_item_facts_host.cpp`) already compares sections and answers with `ITEM_REMOVE`
     `RETIRE`, which releases the dropper's item. The defect is the divergence (the "peer keeps
     it" arms of `host_materialize_avatar_inventory` and `host_promote_leased_id`), and the answer
     is a different reply or a re-key, not a crc: a crc that made the peer drop the `RETIRE`
     would leave the drop's in-flight mark set.
   - The host's `ITEM_MOVE`, `ITEM_REMOVE` or `ITEM_STATE` for its own entity landing on the
     peer's item at the same id. A section on those three, not on `RETIRE`, would refuse it.
   - A parked move. `PendingMove` takes its section from the peer's own entity at arrival, and an
     empty one latches onto the id's first tenant (`sync/xrr_item_facts_peer.cpp`); a section from
     the wire would fix both.
   `NPC_DIED` and `ENTITY_OFFLINE` need nothing: they apply only to a host creature
   (`xrr_host_creature_at`) on one ordered stream. `ENTITY_RELEASED` not established
   (`teardown_registered` not read). `CORPSE_DRAG` is fixed apart from this step: its wire
   `element` reaches `can_capture` (`src/xrPhysics/PHCaptureInit.cpp`) unchecked, where the bone
   lookup has only a debug bounds check, so `xrr_handle_corpse_drag` checks it against the
   corpse's bone count, and `can_capture` now takes a bone only with a physics callback and a
   param. The check is `xrr_bone_in_range` (`player/xrr_player_manager.cpp`), shared with
   `PEER_NPC_HIT` and `PHYS_IMPULSE` and logged once per connection and message type (built; the `CORPSE_DRAG`
   refusal is run by `corpse_drag_bone.lua`, host + one peer; the other two handlers and `can_capture`'s callback test are not run †). Wire: a bump for the section, if the step reopens.
4. **A relayed avatar's lag.** Built, not run in-game †. `apply_player_state`
   (`net/xrr_rpc_player_sync.cpp`) sized the avatar's physics prediction from `gns_lag_ms` of the
   connection the packet arrived on, which for a third player is the host link alone.
   `PLAYER_STATE` now ends with a `u16` upstream lag in milliseconds: the owner writes 0
   (`write_player_state`), the host's relay restates it in place as the owner's one-way lag plus
   the sample's wait in the host's queue (`relay_player_state`, `xrr_msg_queue_wait_ms`), capped
   at the 200 ms `gns_lag_ms` puts on one hop, and the receiver adds it to `gns_lag_ms`. The cap
   matters because `CLevel::SetNumCrSteps` keeps the largest step count asked before the next
   correction pass, which steps every body it unfreezes that many times (the world stays
   frozen). The host reads the owner's upstream field and ignores it: the owner's link is the
   sample's only hop there. Nothing else reads the lag: vehicle playback interpolates, and the mounted gun reads
   only its own queue age. Wire: bump. Gate: needs a three-player lag readout, which does not
   exist, so no test was written.

**I — The pump's seat.** Independent of every other track; no wire change. Everything below is
read in the tree, none of it run †. It is W9 of
[81_host_optimization_ladder.md](../../perf/81_host_optimization_ladder.md), whose candidate seam
(`CGamePersistent`'s frame hook) is superseded by the one here.

Today `XrrNetManager::update` runs from `xrr_tick` at the top of `CActor::UpdateCL` and
`CXrrPeerAvatar::UpdateCL`, so the tick sits partway through `CObjectList::Update` and stops
whenever that does. Three things follow from the seat, not from any decision:

- **A paused host has no pump.** `CMainMenu::Activate` keeps the level in `seqFrame` for a session
  but pauses the timer while the host has no peers (`mm_activate2`; `CGamePersistent::CanBePaused`
  is true until `has_active_peers()`), and `CObjectList::Update` skips a paused frame. The menu pump
  excludes a ready level. So a listening host with no peers behind the ESC menu, the pause key, a
  tutorial or the level-changer dialog never reaches `XrrLink::drain_accepts`, and the first
  joiner's connection stays queued. The first-peer unpause (`xrr_net_unpause_for_multiplayer`, from
  `tick_host`) sits in the same `update()` and cannot run in the one case it exists for.
- **A teardown pumps.** `CLevel::remove_objects` bumps `Device.dwFrame` on each of its passes and
  runs `Objects.Update`, which defeats the frame guard: while the actor or an avatar is still alive,
  `update()` can run on every pass, dispatching into a world and a VM that are being torn down
  (read from the loop; no log was checked for it).
- **"The world is ready" is implied.** An actor updating means a ready level, a spawned actor and a
  VM. `live` (`m_game_loaded && g_pGameLevel`) states none of them, and `m_game_loaded` is stale-true
  in three windows the seat hides: a same-level quickload, a host save load (the host with peers
  writes it true on purpose in `xrr_level_on_host_save_load`, a host without peers writes nothing),
  and a peer's late `actor_on_first_update` that re-raises it behind a join-flow `LOAD_LEVEL`.

What does not depend on the seat, checked: the avatar's correction-prediction (the apply sets
`m_bNeed_CrPr` behind this frame's test in `CLevel::OnFrame` in both seats, so the pass runs next
frame in both); the local actor's outbound sample (`player_sync_tick` reads behind the real-time
scheduler and ahead of the actor's `UpdateCL` in both); every "next frame" assumption on a spawn
(`CLIENT_READY`'s online, the `xrr_tick_possession` materialise wait, `gift_right_after_create.lua`),
which hold for any seat behind `ClientReceive` and `ProcessGameEvents`; the held actor-state replay
in `set_game_loaded`, which Lua's first update drives from the real-time scheduler queue in
`CGamePersistent::OnFrame`, ahead of `CLevel::OnFrame` (with `mt_schedulerRT 0`, the default; at 1
the binder runs on `GameThread` behind the pump in either seat);
the map manager, whose `Update` `CLevel::OnFrame` only queues for `seqParallel`; the Lua state,
which is rebuilt inside a loading event or the `Game:QuickLoad` event and never mid-frame; and
`net_isDisconnected()`, which a direct-connect world never raises. No divide by a frozen delta was
found, and every deadline in `run_host_frame_polls` freezes with `dwTimeGlobal` and resumes.
`Device.TimerAsync()` is the paused timer too.

1. **The move.** Built; run by script, not by eye †. One `xrr_tick` call in `CLevel::OnFrame` (`Level.cpp`), right before
   `inherited::OnFrame()`: behind the `net_isDisconnected()` return, `ProcessGameEvents`, the
   spawn-event block and the `m_bNeed_CrPr` test. `Level.cpp` includes
   `bridge/xrr_bridge_session.h` only. The calls in `CActor::UpdateCL` and
   `CXrrPeerAvatar::UpdateCL` go; the frame guard, `xrr_menu_tick` with its condition unchanged,
   and the boot pumps stay. In the same commit, because the move is what exposes each:
   - **The pump runs on a paused frame.** That is the fix for the first joiner, so the call is not
     gated on `Device.Paused()`.
   - **The first-peer unpause loses its menu test.** `xrr_net_unpause_for_multiplayer` releases
     any pause while a level exists: with a peer `CanBePaused` refuses every new pause, so a
     pause left standing is the inconsistency. It releases the sound with the timer: the pause key
     and the dialogs pause both, and with the timer running the key's next press only pauses the
     sound again (`CRenderDevice::Pause` tests `Paused()`, which is the timer's). The menu's own
     pause in a session is timer-only; the emitter count guards the extra release there. Without this a host paused by the pause key or a
     dialog accepts the joiner and runs the whole join on a frozen clock while the joiner's
     `await_bundle_expired` counts.
   - **`maybe_host_auto_start` does not start under a pause.** `enter_session` forces
     always-active, behind which `OnAppActivate` returns early, so a pause taken before the session
     (focus lost during the load) would have no release but an ESC open and close.
   - **`live` asks the engine.** One predicate, `xrr_world_ready()`: `g_pGameLevel`, its `bReady`,
     and `g_actor` not being destroyed. `g_actor` is read directly; `Actor()` reaches through
     `Level().game`. `Device.dwPrecacheFrame` is not a term: the pump runs through the precache
     frames today, and gating on it would hold the join about 60 frames. `g_loading_events` is not a
     term either: nothing in `seqFrame` runs while it is non-empty. `live` becomes
     `m_game_loaded && xrr_world_ready()` in `update`, `tick_host`, `tick_peer` and
     `connection_health_due`, and `hello_wait_reason` asks the same pair.
     `maybe_host_auto_start` spells the same three terms out by hand and asks the predicate
     instead; the `is_game_loaded()` test in `xrr_player_quickslots_poll` runs under `live` already
     and goes, while `xrr_player_inventory_tick`'s stays, because `xrr_player_inventory_send_now`
     also reaches it from a Lua bind and from `handle_request_inventory`; `read_teleport` means "the host
     is not leaving its level" and keeps the flag. Without it a no-actor
     frame runs the live branch: `send_peer_live_if_settled` reports an absent actor as a dead one
     and sends `PEER_LIVE`, `peer_holds_actor_state` stops holding, and code that takes
     `Level().CurrentEntity()` for the player can find the first stalker spawned.
   - **A null Lua state returns at the call**, as `XrrNetManager::tick` already does.
   - Comments that name the old seat: `XrrNetManager::update`, `will_host` (`xrr_net_manager.h`),
     `xrr_probe_frame` (its paused-frame note), `actor_on_first_update` (`xrr_callbacks.script`),
     the header of `gift_right_after_create.lua`.

   What changes with no decision to make: objects ahead of the actor in the crow list (cars, zones,
   crowed NPCs) update behind the pump instead of ahead of it, so every mirror uses a sample in the
   frame it arrived and the host samples every NPC at one pose; the 500 ms raw-`XFORM` gate in
   `mirror/xrr_mirror_apply.cpp` still works and its stated reason no longer occurs. The teardown
   pumps stop.
2. **`m_game_loaded` keeps one meaning.** Built; run by script. Step 4 replaces its writers. What survives is the fact no
   engine flag gives: the local
   actor's binder has run its first update in this world. The peer's `dispatch_pending`, the
   actor-state hold, `XrrMcmSync`'s notify, `send_peer_goodwill` and the Lua ChangeLevel guard need
   exactly that. It is set from Lua's first update, which keeps the two effects tied to that moment
   (the held replay, the world-entry phase). One clear is added, in `XrrNetManager::end_objects`,
   which every teardown reaches (`xrr_on_level_objects_removed` at the end of
   `CLevel::remove_objects`, from `net_Stop` and from `Game:QuickLoad`); it closes the three stale
   windows at the source and removes the
   `set_game_loaded(true)` in `xrr_level_on_host_save_load`. The Lua latch `_G.GameLoaded` goes
   with it: it is per VM, so under `-keep_lua` the flag is never raised again after a clear, which
   is the only reason the save load writes true. The C++ flag is the latch; Lua reads it
   (`XrrNet():IsGameLoaded()`, a plain getter). Step 4 brings `_G.GameLoaded` back as a mirror only
   C++ writes, for mods that poll it.

   As built in this step (step 4 replaces the Lua writers named here): the clear is the bare flag. `set_game_loaded(false)`'s resets would wipe the pending
   join a peer's `LOAD_LEVEL` set ahead of its teardown, and the rest are done already by the early
   clears or `reset_for_save_load`. The peer's lease pool stays with the clears that already free it
   (`handle_load_level`'s two `set_game_loaded(false)` calls, the session end); a late first update in
   a world the new-game branch leaves applies the stashed lease there, unchanged by this step †. `set_game_loaded(true)`
   returns when the flag is already up, behind the write and ahead of the log line: the chain guard
   and the registered callback both run `actor_on_first_update` in one first update, and the Lua body
   returns at once when the flag is up, so `xrr_patch_currency.apply_late`, `activate_hud` and the
   name timer run once per world. The binder fires that first update once per actor `net_Spawn`
   (`bCheckStart` in vanilla `bind_stalker.script`), never on a dead actor. What the save load's
   write did on a host was inert: `on_level_live` found the phase still `Steady`, and the rest is
   peer-only. Now the loaded world's first update ends `SaveLoading` and releases a held `HELLO`;
   between `end_objects` and that first update the host is not live, so a peer's `CLIENT_READY`
   waits in the queue, which it did not before.

   The session-end clears stay (`xrr_session_cleanup`'s `SetGameLoaded(false)` and
   `reset_session_flags`'s write): a world that goes on solo after its session then reads false
   although its first update ran. Nothing reads it there, since no role list runs and the auto-host
   attempt latch re-arms only at the next actor `net_Spawn`, and the Lua call is what closes the
   dispatch gate in the middle of a peer's `SESSION_RESET` batch.

   The three early clears stay, because each stops the live branch in the frames before the
   teardown: the two `set_game_loaded(false)` calls in `handle_load_level` (`tick_peer` recomputes
   `live` behind `replay_deferred_load_level` for them) and the raw write in
   `on_host_level_change`. The false-branch resets of `set_game_loaded` stay where they are too:
   `handle_load_level` sets the pending join ahead of its `end_world`, so a
   `m_pending_join.clear()` in `end_level` would wipe it for the new-game and ChangeLevel
   branches. Readers that mean "this peer reached a world" (`was_connecting`,
   `handle_load_level`'s `was_in_game`, the entry-phase choices) keep reading the flag.

3. **Session service leaves the world tick.** `update()` fuses two things with different
   lifetimes. Session service (`service_session_lifecycle`, `pull_inbound_messages`,
   `dispatch_pending_join`, `maybe_host_auto_start`) is needed whenever a session can exist, with
   or without a level. The world tick (`tick_host`, `tick_peer`) means something only in a ready
   level. Fused, each seat calls its own slice by hand: the boot hold calls `pump_join_flow`, the
   menu calls `update` knowing `live` is false, the level calls all of it. The cut: the world tick
   alone stays in `CLevel::OnFrame`, and session service runs once per frame from a seat that
   exists with and without a level, which removes `xrr_menu_tick` and its condition in
   `CMainMenu::OnFrame`. The loading-screen pumps stay: nothing in `seqFrame` runs while a loading
   event is queued. To read before building: which per-frame seat exists in the menu and in a
   level and runs on a paused frame; and whether join-flow dispatch may run ahead of
   `ClientReceive` and `ProcessGameEvents` (a dispatched `LOAD_LEVEL` defers its disconnect, the
   handlers behind `CLIENT_READY` create objects). If it may not, session service is called
   first thing by the world tick's seat in a level and by the menu otherwise, and the step only
   names the two halves.

   Built in the fallback shape; run by script, not by eye †. The reads:
   - **The seat.** `CMainMenu` registers in `seqFrame` in its constructor (from
     `CGamePersistent::OnAppStart`) and leaves only in its destructor, active or not, at
     `REG_PRIORITY_LOW - 1000`; `CRegistrator::Process` runs descending priority, so it runs on
     every frame, paused ones and the solo ESC menu's included, but behind the level
     (`REG_PRIORITY_NORMAL`). `IGame_Persistent` registers at `REG_PRIORITY_HIGH + 1` for the
     process's life, ahead of the level; `CGamePersistent::OnFrame`'s `!g_pGameLevel` and `bReady`
     returns come before its scheduler call, so a seat valid with no level sits ahead of the
     binder's first update as well as `ClientReceive`. No always-present seat sits where the pump
     does today.
   - **The code contradicts "the world tick means something only in a ready level", and that
     decides the shape.** With `live` false, `tick_peer` still runs `shroud_reconcile`,
     `XrrPdaSync::update`, `XrrSquadSync::peer_update`, the connection-health clear and the stats,
     and `tick_host` the peer-view clear, `XrrSquadSync::host_update`, the health clear, the stats
     and the `m_had_peers` edge. A peer at the menu during a join runs them; one seat for session
     service alone would still leave the menu calling the role lists.
   - **Ahead of `ClientReceive`: not established, not taken.** Only `handle_load_level` and the
     `WORLD_CREATE` handler were read, not the other eleven join-flow types on both roles.
     `handle_load_level` branches on `is_game_loaded()`, which the seat would read ahead of the
     binder's first update; `peer_defers_boot_msg` holds a `LOAD_LEVEL` through a boot, so the
     window where that matters was not pinned. `CLIENT_READY` is not join-flow (`jf=0`): the object
     creation behind it stays in `tick_host`'s live branch at any seat. **Behind the world tick
     (the menu as the one seat): not taken.** The join-flow pass at the end of a frame still
     precedes the next frame's `dispatch_pending` with the watermark moved, but every pull would
     trail by up to a frame and the in-frame order would reverse.

   As built: `update(L, level_frame)` is the frame guard and `xrr_probe_frame`, then
   `service_session` (`sync_lua_session_flags`, `service_session_lifecycle`, the pull, the
   join-flow dispatch; false skips the rest), then `tick_world` (`maybe_host_auto_start` on a level
   frame only, `live = level_frame && m_game_loaded && xrr_world_ready()`,
   `check_coop_boot_landing` when live, the role list). `xrr_tick` passes true; `xrr_menu_tick` and
   the Lua `Update` export (`tick()`) pass false, and `tick()` returns while a level is ready, where
   a call ahead of `CLevel::OnFrame` would spend the frame's update with no live tick. `CMainMenu::OnFrame` drops the level-ready test
   and keeps `IsActive()`: behind the level in `seqFrame`, its call is the guard's no-op in any
   frame `CLevel::OnFrame` ran, so the hand-kept condition goes and the solo ESC menu, whose level
   `Activate` takes out of `seqFrame`, is pumped. `maybe_host_auto_start` moves to the world side
   so no session is entered into an unframed level; the pause test already kept it from firing there. `IsActive()` stays so
   a cold-start `+connect` is not served during the startup intro, before `main_menu on`.

   | Mode | First seat in the frame | Runs |
   | --- | --- | --- |
   | Main menu, no level | `CMainMenu::OnFrame` | session service, role list not live |
   | Level ready, session or solo | `CLevel::OnFrame` | session service, world tick; the menu's call (if active) is the guard's no-op |
   | In-session ESC menu (level stays in `seqFrame`), paused or not | `CLevel::OnFrame` | as above |
   | Solo ESC menu (level out of `seqFrame`) | `CMainMenu::OnFrame` | session service (the Steam join is read and refused), world tick not live, no role, no auto-start |
   | Paused frame without the menu (pause key, dialog) | `CLevel::OnFrame` | as in a level |
   | Loading event queued | none | `on_idle` runs no `seqFrame`; the boot pumps stay |
   | `CLevel::remove_objects` passes | none | `Objects.Update` only, no `CLevel::OnFrame` |
   | Solo thumbnail frame (level added for one frame) | the menu if the add landed inside `Process` (appended behind it), else the level | one `update`; with no session no role either way |

   The level is never registered twice: `CMainMenu::Activate` re-added it on close whenever the
   recomputed test held, so a session ending behind an in-session ESC menu ran `CLevel::OnFrame`
   twice a frame. It now re-adds only what it removed (`flLevelFrameRemoved`); `session_reentry`
   and `join_behind_esc_menu` run through it, no test asserts the single registration †.

   Before and after at the menu: the same calls. The menu ran `update` with `live` false (no
   ready level, so `xrr_world_ready` was false) and still does; `maybe_host_auto_start` returned
   there on `xrr_world_ready` and is now not called. New: the solo ESC menu runs session service
   each frame, where nothing ran.

   Not in this track: moving the pump ahead of the `m_bNeed_CrPr` test, where vanilla's
   `M_CL_UPDATE` import sits. It would give an avatar its correction a frame sooner, and it changes
   avatar motion that was tuned against the delay.

   As built, what relied on the teardown pump: the unregister of a peer a host save load sends
   `SESSION_RESET`. The host left it to the peer's link close, which the poll thread queues for
   `drain_pending_disconnects`; with the pump in `CActor::UpdateCL` a `CLevel::remove_objects` pass
   usually drained it in the world being left, and with the pump in `CLevel::OnFrame` it drains at
   the loaded world's first frame. Its lease was then re-reserved against the loaded world
   (`lease id … already taken AT ALIFE LOAD`), and its avatar, PeerDb mark, NPC locks, seat, squad
   rows, map focus, gear reservations and Lua `OnPlayerDisconnected` ran against the wrong world.
   Now the host unregisters it where it sends the reset (`XrrNetManager::unregister_peer`, the
   drain's own teardown, from `xrr_level_on_host_save_load` and the no-record fallback of
   `xrr_level_flush_save_load_notify`); the link stays open for the reset, and the peer's close
   drains as `(unregistered)` (`save_load_resets_peer.lua`, run). In the `base_pass` run below no
   lease line reads `already taken AT ALIFE LOAD`, and every registered close drained within 24 ms.

   A peer whose link drops by itself during a host save load is unregistered at the a-life seam:
   `xrr_level_flush_save_load_notify` runs `drain_pending_disconnects` before it serves anything, so
   the unregister drops its queued notify (`forget_save_load_notify`) and it is served no cut and no
   `WORLD_CREATE` (`peer_drops_during_host_load.lua`). `send_away_without_data` already unregistered
   at that seam. The drain runs at every host a-life load, level changes included. Known gap: a close
   the poll thread reports after that seam waits for the next frame's drain. At a save load such a
   peer is still served, and its lease is freed at that drain; at a level change its transition lease
   is re-reserved after the host's load and freed there. Neither is new to this seat. Also not new, on both seats: the host takes no connection
   while it loads (no `seqFrame` runs, so `XrrLink::drain_accepts` does not either), so a joiner's
   connect can hit the transport's default 10 s connect timeout and retry †.
4. **C++ owns "the world is live".** Built (decided: the state is derived from the engine, Lua
   never tells the engine its state; raising it from `CActor::shedule_Update` was rejected). Before
   it, Lua raised the flag from `actor_on_first_update` (`XrrNet():SetGameLoaded(true)`, run twice
   per world, from a chain guard on `bind_stalker_ext` and as a listener) and lowered it from
   `xrr_session_cleanup`. The binding is deleted outright: it was internal, not mod API.
   - **The state.** `XrrNetManager::m_world_live`, `XrrWorldLive` `Down → Armed → Opened → Live`.
     `is_game_loaded()` is `Live`; `actor_state_open()` is `Opened` or `Live`.
   - **The seam.** The binder's first update runs in the first scheduler pass that holds the actor:
     `CActor::net_Spawn` registers it real-time, and `UpdateRT` runs every real-time item whose
     `shedule_Needed` (`!getDestroy()`) holds. `xrr_on_world_pass_begin` / `xrr_on_world_pass_end`
     (`bridge/xrr_bridge_session.h`) wrap that pass where it runs: in `CGamePersistent::OnFrame`
     around `Sheduler.Update()` (`mt_scheduler 0`) or `UpdateInit` + `UpdateRT` (the default), and
     in `XRay::Engine::GameThread` around `Sheduler.Update()` under `mt_schedulerRT 1`, where the
     main-thread block runs no real-time pass. The hooks run on the pass's own thread, as the Lua
     raise did; nothing else runs between them, so the pump never sees a half-entered world. Not
     session-gated (solo needs the state); idle they cost a pointer and an enum test. Ungated,
     so `upstream-divergence.md` lists them (R8).
   - **Arm:** every local actor `net_Spawn` (`XrrNetManager::on_local_actor_net_spawned`).
   - **Open** (`on_world_pass_begin`, armed and `xrr_world_ready()`): the forced Lua flag sync, the
     peer's stashed lease, the entry phase `Booting → Hold / LiveUnjoined`, then the held
     actor-state replay. The phase edge stays ahead of the replay, as before: the replayed
     `JOIN_PRE_COMPLETE` enters `HoldJoined`, and `Booting → HoldJoined` is not a legal edge.
     `JOIN_PRE_COMPLETE` stays in the group: its handler only moves the phase and arms the 2 s
     shadow sweep. `peer_holds_actor_state` holds until the world opens, not until it is live, so a
     group message landing after the replay dispatches once and is never re-held.
   - **Live** (`on_world_pass_end`, opened): `Live`, the two `set_game_loaded(true)` log lines
     (their text kept for the tests and `log_health`), `m_live_sent = false` and the
     `PEER_LEVEL_REQUEST` purge. `CLevel::OnFrame` then runs the live tick in the same frame.
   - **Leave** (`leave_live_world`): the only writer of `Down`; with it, the peer's lease pool when
     the world had opened, the three broadcasters, player sync and a forced Lua
     flag push (`GameLoaded` drops), once per world (a call that
     finds `Down` returns). The engine-level caller is `end_objects`, at every teardown. The early
     callers are where a teardown is accepted but still queued: `handle_load_level`'s rejoin and
     ChangeLevel branches, `on_host_level_change` (its raw write and hand-copied resets go) and
     `handle_session_reset` behind its phase choice and ahead of Lua `OnSessionReset` (so the rest of
     its batch finds no live world, which the Lua call used to do); and `reset_session_flags`. The
     pending join belongs to the next boot, not the world: `reset_session_flags` and the ChangeLevel
     branch clear it themselves, and `end_objects` keeps the one a peer's `LOAD_LEVEL` set. A lost
     co-op boot does not leave early: its session already ended, so nothing dispatches, and
     `OnCoopBootLost`'s disconnect reaches `end_objects`; `check_coop_boot_landing` clears only the
     join target the boot never reached †. Disarming at every leave closes the late first update in a world being
     left: a pass there no longer goes live.
   - **A leave while armed.** It disarms, where the Lua raise used to follow anyway. No caller
     reaches that window on the default seat: between the actor's `net_Spawn` and the pass only
     loading events run (the boot hold, the one load-time pump, ends before `net_Spawn`), and the
     first ready, unpaused frame runs the pass in `CGamePersistent::OnFrame` ahead of `CLevel::OnFrame`
     and the menu. A paused first frame (a script pause; a session forces always-active) or
     `mt_schedulerRT 1` (the pass behind the frame's pump) opens it: a peer's session loss,
     `SESSION_RESET` or `LOAD_LEVEL` there leaves the world through a `disconnect` or the new boot,
     and a host's session ends only with its world or from the main menu, outside it. A world
     that goes on with no role reads not live, as one whose session ended while live already did †.
   - **Lua keeps** `IsGameLoaded()` (read-only; the `ChangeLevel` guard). `actor_on_first_update` in
     `xrr_callbacks.script` is a plain listener (module-level, so the test runner can unregister
     it). Deleted: `SetGameLoaded`, the `IsGameLoaded` early return, and the chain guard's latch
     and raise. Its `pcall` stays (`guard_first_update_chain`, in a session or about to host, as
     before): a throwing userdata registrant or a mod's override of
     `bind_stalker_ext.actor_on_first_update` would otherwise skip the rest of the binder's first
     update (`fill_primary_objects`, `activate_slot`); function registrants are wrapped at
     registration. A flag on `bind_stalker_ext` makes the wrap once per module table, so a
     `-keep_lua` rerun of `on_game_start` does not wrap it twice. `OnConnected`'s `GameLoaded` branch
     stays: a solo world started while a join connects would reach it, so it is not proven dead.
   - **`_G.GameLoaded` stays for mods** (the GAMMA add-on Froschonig Server Client Tools polls
     `rawget(_G, "GameLoaded") == true` every frame). Only C++ writes it, in
     `sync_lua_session_flags` beside `XrrSessionActive`: `actor_state_open()`, so it is true from
     Opened, before the first-update listeners, as the old Lua raise was, and false again at every
     `leave_live_world`, which forces the push. A rebuilt VM reads `nil` until the forced push at
     Opened. Solo behaves as before: the push is not session-gated.
   - **Behaviour changes.** A dead-on-load actor goes live (the vanilla binder skips the first
     update of a dead actor); the peer reports it with `PEER_LIVE … gear restore skipped (actor
     dead)`, and the join-into-death seed (`xrr_seed_join_health`) still spawns it alive. The gate
     no longer depends on the first-update chain finishing, nor on a mod overriding
     `bind_stalker.script` †. First-update Lua sees `IsGameLoaded()` false: on a peer the
     `ChangeLevel` guard now suppresses a vanilla `ChangeLevel` made from a first-update listener
     †, and `XrrMcmSync`'s notify and the inventory tick wait for the pass to end. The
     `JOIN_PRE_COMPLETE received` log prints `live=0` inside the replay.

Gate, by script unless marked: a join, a level transition, a same-level and a cross-level save
load, a refused transition (`smoke`, `level_transition`, `save_load_cut`, `hello_during_load`,
`refused_change_level`, the `base_pass` suite), a join behind the host's ESC menu
(`join_behind_esc_menu`, `join_behind_esc_menu_3p`) and behind a script pause (`join_behind_pause`),
a solo load with no session (`solo_load_no_session`), a peer's replayed deferred `LOAD_LEVEL`
(`deferred_load_level_replay`) and the late first update (`late_first_update_deltas`). Steps 1–3:
`base_pass` passed 65 of 66 (`_build\_test\20261201-221206-suite-base_pass`; the one failure is
`lua_cpp_batch2`, known flaky, which passed alone), and `reach_unification_3p`,
`companion_flag_split_3p`, `pstor_hold_two_peers_3p`, `drop_routed_3p` and `money_relay_3p` passed.
Step 4: `base_pass` passed 65 of 66 (`_build\_test\20261202-004403-suite-base_pass`; again
`lua_cpp_batch2`, which passed alone, `20261202-010813`); against the steps 1–3 run, each of the 24
peer worlds logs the replay, then the first update, then one `set_game_loaded(true)  was=false`, each
of the 21 host worlds one raise, no lease line `already taken AT ALIFE LOAD`, and every registered
close drained within 11 ms. The singles passed: `smoke`, `solo_load_no_session`, `new_game_ends_session`,
`late_first_update_deltas` (also with `-xrr_no_xrr_first_update`), `pstor_first_report`,
`host_solo_transition`, `session_reentry`, `join_behind_esc_menu`, `join_behind_pause`,
`deferred_load_level_replay`, `save_load_resets_peer`, `save_load_cut`, `peer_drops_during_host_load`,
`refused_change_level` (`_build\_test\20261202-0009*` to `-002314-*`), and the six three-player tests
(`join_behind_esc_menu_3p` and the five above, `20261202-0036*` to `-004237-*`). `mt_schedulerRT 1` is
not run †.
`-keep_lua` does not run: `keep_lua_first_update` dies in `xrr_patch_meet`'s re-wrap
([lua-script-env.md](../../engine/lua-script-env.md)). Not by eye, not on GAMMA †.

Docs that state the seat and change with step 1: `engine/networking.md` (the dispatch pumps),
`engine/threads-timing.md` (two paragraphs), `engine/ui.md` (the main menu),
`engine/upstream-divergence.md` (row R2), `guides/code_architecture.md` (`update()`),
`guides/npc_mirror_sync.md` ("Why only then"), `guides/session_lifecycle.md` (the load-screen
decision, and the "Steam join waits behind a pause" gap, which closes), `mt/decisions.md`,
`mt/upstream/00_plan.md` (the merge check), `xrr_engine_bridge_cleanup.md` (three rows),
`xrr_session_structure.md` (the solo-frame diagram), `xrr_equip_sampling.md`,
`plans/code_issues_to_revalidate.md` (the S3 auto-host row, whose † this read settles) and W9.

What was cut from the first draft of this table, and why: the apply-scope template apart from the setter
gates that needed it (both withdrawn, §7), the create-gate arming as a stage (one commit of C), and C1 and C2 as separate
passes over the same domains (one commit per domain does both). Cut since: the `RAW_*` relays in
the dispatcher (§2), the clip and goodwill on the online entry with the three mirror maps deleted
(C3), the role reconcile, and the stash reconcile at a save load (C2).

### 6.1 The gaps behind each track

Each gap this design cites was checked against the code. "Live" means the mechanism is in the
tree with a named function; "unseen" means it is in the tree and was never observed (†); "narrow"
means live in a smaller case than the guide entry says. A guide entry is not evidence here: two of
the entries this design first cited had been closed a week before it was written.

| Track | Live | Unseen | Closed, obsolete or narrow |
|---|---|---|---|
| **B** leftovers | — | the join seed's `PLAYER_STATE` is dispatched ahead of earlier reliable messages and is dropped if no avatar is registered yet (`XrrRpcDispatcher::dispatch_pending`) | a goodwill re-share to declare: there is none. Built and run (`forged_sender.lua`): the fifteen handlers and the give that acted on a payload-claimed sender, now checked (hardening, E2) |
| **C** | a peer's `se_save_var` on a fixture stays local (`xrr_mark_se_object_dirty`); a peer script's `se:switch_online()` / `switch_offline()` on a host record switches it locally (the virtual binds stay ungated); an essential pstor key written on a peer stays local; a key the host deletes is never deleted on a peer, for pstor and for an item's se data (P2 and S3, decided, not built); a delegated dialog credits the host; the faction-change fee is charged to the host. Accepted, no gate (§7): a peer's write to the relation matrix, live under `dynamic_relations` (`game_relations.online_npc_on_death`) and bounded by the snapshot at every `CLIENT_READY`; a peer's personal-goodwill write, which the host never learns; NPC infos other than `npcx_` written locally | — | built in step 1, not run in-game †: the create gate's window on the first world of every session in a process, now closed. Built in step 2, not run in-game †: a peer script's switch-flag write to a host creature, squad or avatar (`set_switch_*`, `se:can_switch_*`), now refused; `kill_entity` on a host creature, now refused, which had no caller; a mirror or avatar killed by a peer's script (`game_object:kill`), which died locally before the host's verdict, and a peer's `cse_alife_monster_abstract:kill` on its record of an offline host creature, which was silent and never reported, both now refused (K1). Built and run (`peer_save_gate_identity.lua`): the host's save gate, which tested the host's actor, now tests the requester's avatar (A5's quicksave entry) |
| **D** | a pin after a same-level reload or a save load, in the cut only if the host re-pinned before it was built †; an attach made before a mirror's later online edge, whose child rows carry 0 † | a container arrival skipped while its creation row is queued, then a move for an id the peers never got (`xrr_on_container_item_arrived`) | built in step 3, not run in-game †: item state before its row lands (the host withheld it only until the row was sent; the peer now holds it with the entry, baked into the spawn on an online landing); a ground `ITEM_SPAWN` whose claim must wait, now parked; the creation-row and squad-row parks dropping a row on a deadline; the mirror claim retry keeps its 5 s as the load hold's escape. State for a spawning item: live for row-born copies only, narrowed to a live state between `Process_spawn` and the object's creation, its GL grenades and remaining uses given homes in D.3 (built, not run †); the role icon lost on a stall frame: closed. Built in step 1 and run with host + one peer by its scripted test (`row_flags_join.lua`): no flags in the cut or in creature rows, for a join (a host pin; a stalker's prop attached before it, the torch itself not run †) |
| **E** | the refusals an unmodified client reaches, in [§6.2](#62-how-real-the-refusals-are): a refused trader buy keeps the peer's money, several use-intent verbs, a gift whose target left, a quest accept that errors on the host; a put whose container the peer's copy already released is lost to that peer (§8). Six refusal encodings. A task given locally before the host accepts | — | built in step 1, not run in-game †: the fade and the notice latch a refused level request left; a load request while another peer is loading, now refused with a message before the cooldown; the silent save and load refusals; a container put or a companion give refused after the peer moved its copy, now put back; `wpo:replace_part` spending the part on a slot another player changed, with two misreads left. Defensive only, not reachable from an unmodified client: a mine plant or a stash deploy that fails to create, a refused time advance, map-mark add (the peer runs the same checks first). The section check on avatar `ADD` / `REMOVE`: closed, except with no PeerDb row |
| **F** | the companion clear-all leaves the flag on an online mirror; four `esc_trader_*_played` names still cross, each decided after an in-game look | — | a stash mark after an older save: cannot occur; role and sterrain marks never removed: never saved with the map; a task completion missed while away: only for a peer that kept its world. Built and run by its scripted test: a role mark the peer had tracked skipped after a host save load, now applied (the join-bulk route not run †). Built, not run †: a stash remove sent during a peer's level change, which skipped the peer at `READY` reach and left its surviving spot, now reaches it (`MAP_SPOT_DELTA` at `WORLD`). Built, not run †: the pstor baseline gap, whose early-key case the actor-state hold already closes, now has `handle_restore` skip and log a malformed entry and the peer's first pstor report held until the join completes (`reports_open`) |
| **G** | the poller residue: the reliable pollers that still move their baseline or consume their queue on a failed send (`SQUAD_REGISTRY`, the MCM flush, the NPC edge baselines, the parts resync and item-condition gate, the reliable `VEHICLE_STATE` edge, the Lua-side pollers) and two unreliable change-only streams with no keepalive (`DISGUISE_SUSPICION`, the settled `CORPSE_POSE`) ([code_architecture.md](../../guides/code_architecture.md#known-gaps)) | — | built in step 2, not run in-game †: NPC weapon state and invulnerability lost with one dropped packet; a short control action losing its begin edge; helicopter death on two unordered paths; four unreliable streams with no stale check. Aim: it rides the heartbeat. Built in step 6, not run in-game †: the reliable pollers that moved their baseline on a failed send. Built and run with host + one peer by its scripted test: `ARTIFACT_POS` unchunked, starving the artefacts past the 255th |
| **H** | a drop at a host-held id of another section retires the dropper's item (`xrr_restate_item_to_sender`); a parked move takes its section from the peer's own entity (`PendingMove`) | a host fact for its own entity lands on a peer's item at a diverged id | built in step 4, not run in-game †: a relayed avatar under-predicting for a third player by the owner's one-way lag (`apply_player_state`), now given the owner → host leg in `PLAYER_STATE`'s upstream lag field (`relay_player_state`); built in step 2 and run by its scripted tests: a `PEER_LIVE` behind a redirected or a held `CLIENT_READY` opened the in-flight barrier (`XrrPlayerManager::mark_live`), now held behind a held `CLIENT_READY` or dropped (`dispatch_typed`, `handle_peer_live`); closed with it, since both were reachable only behind that hole: a `PEER_LIVE` in flight re-marking a peer live, and a `CLIENT_READY` from the discarded world passing after a same-level save load; built in step 1 and run by its scripted test: a request a peer sent before a host save load, applied to the loaded world for every type but the item intents, `PLAYER_INVENTORY`, `MONEY_TRANSFER` and the `xrr_peer_data_for` reports, now dropped in `dispatch_typed`; built, not run †: `CORPSE_DRAG`'s bone index, which reached the physics capture unchecked, now refused at or past the corpse's bone count (`xrr_handle_corpse_drag`); a drop from a discarded timeline reaching the promote arm: closed (`dispatch_typed`); a fact crossing a remove and a respawn in transit: cannot occur on one ordered stream; a relayed origin the host did not check: closed by `xrr_sent_by`, the chat nick accepted (§2); a relayed vehicle's lag: no consumer, playback interpolates (`xrr_bracket_playback`); a peer without a character sending a `CLIENT_READY` across a host world change: cannot occur (`handle_peer_character_select`); a `DROP` re-creating a destroyed item: closed, with two early returns left |

### 6.2 How real the refusals are

Every refusal branch on the host was read for three things: whether the peer tests the same
condition before it sends, what in ordinary play reaches the branch, and what the player is left
with. Nothing here was run †. The table describes the tree before step 1; where step 1 changed
the outcome, the row says what is built. Two facts decide most of it:

- **The host dispatches a peer's requests only while it is live** (`XrrNetManager::tick_host`
  runs `dispatch_pending` when the game is loaded and a level exists; only join-flow rows are
  pumped every frame). A request that arrives during a host load waits; it is not refused.
- **A take predicts nothing; a put, a sell and a drop do** (today; A2 routes the drop and
  gives a put and a sell a put-back on refusal). `xrr_route_transfer_item` and
  `xrr_route_ground_pickup` (`sync/xrr_container_intent.cpp`) consume the local move, so a refused
  take leaves the item where it was and the in-flight mark swallows a re-click for 5 s. A put, a
  sell and a drop move the peer's copy first, and `xrr_on_actor_item_drop`
  (`net/xrr_item_intent_send.cpp`) sent a `REMOVE` behind the intent; if the host did not
  re-home the item, that `REMOVE` destroyed the avatar's copy. It still does for a drop; for a
  put and a sell it is now sent only for an item on the ground (A2).

**Refusals an unmodified client reaches.**

| Refusal | When | What the player is left with |
|---|---|---|
| A level request while another peer is still loading (`xrr_level_handle_peer_request`) | a wide window after every transition and every join: until the slowest peer is live. Likely with three or more players | the requester gets a message. The host and every other peer stay faded with input locked until the 15 s backstop, because this branch sends no cancel (`xrr_join_notify_transition_cancel` has one caller, elsewhere), and the host's notice latch stays set, so the host's next transition skips its own announcement †. Built: `handle_peer_level_request` consumes the latch on a refusal and, when a notice was out and no transition is in flight, sends the cancel and runs `OnTransitionCancel` on the host. A request while a host transition or a host save load is in flight is dropped with no answer (`!XrrHostTransition::settled`) † |
| A load request while another peer is not live (`xrr_host_save_load_refused`) | the same window | the requester sees nothing, the cooldown is spent, and the host's main menu is blocked for 30 s. Built: refused in `handle_peer_load_last_save_request` with `XRR_SCREEN_LOAD_REFUSED`, before the cooldown and the menu block are spent |
| A save or load request with peer saves turned off (`check_peer_save_load_allowed`) | whenever the host disables it | silent. The peer holds the rule but only greys a menu button with it; F5 and F9 do not ask. Built: F5 and F9 ask the rule (`xrr_callbacks.script`) and send nothing while it is off; a typed `save` and the death screen's load still skip that check and reach the host, which now answers them with kind 3 or 4 |
| A save or load inside the cooldown (`check_peer_save_load_cooldown`) | 3 s, one stamp shared by every peer and both actions | silent. Built: answered with kind 3 or 4 |
| A save vetoed by the game mode: campfire, agony or timer (`OnPeerQuicksaveRequest`) | common in those modes; the veto is judged on the host's actor (A5) | answered with `xrr:save_refused`; the host also gets the veto's own message |
| A container put or a companion give refused after the peer moved its copy (`xrr_apply_container_put` on a missing container, `xrr_host_process_sell` on a missing NPC) | a race with the corpse's or box's release, or the companion's death | the paired `REMOVE` destroys the host's copy: the item is lost, and the peer's window still shows it. Built: no `REMOVE` follows, and the refusal puts the item back (`xrr_put_back_item_to_sender`); a peer whose own copy of the container or NPC is already released has nothing to put it back on (§8) |
| A trader buy refused (`xrr_host_process_buy`) | rare: the per-NPC lock serialises trades, so it needs the lock's 5 min timeout, a divergence, or one of the function's `!obj` and `!owner` returns, which need neither † | the peer's money is debited locally whatever the host decides, with no refund path |
| Use-intent verbs (`xrr_use_intent.script`, the mod patches' handlers): `wpo:replace_part` on a slot another player changed; a pickup of a burnt-out lamp or of a hideout piece whose linked box the host stocked; several smaller races | a race for the first, common for the pickups | the first spends the part and shows a success tip, because `replace_landed` resolved on any change of the slot; built: it keeps the part unless the slot holds the requested condition, with two misreads left ([peer_world_actions.md](../../guides/peer_world_actions.md#known-gaps)). The others close a dialog and say nothing. The host never answers a use intent, and the 12 s timeout only logs |
| A gift whose target left while the menu was open (`xrr_host_item_intent_give`, `host_give_item`) | a race | the giver keeps the item and is told nothing |
| A quest accept that errors on the host (`OnQuestAccept`) | rare | the peer keeps a task that can never complete or fail |
| An a-life teleport during a host transition (`read_teleport`, `sync/xrr_alife_teleport.cpp`) | a race: this row is join-flow, so it is dispatched mid-load | the peer's script carries on as if the object moved |
| A vehicle seat lost to another player; a rescue completed by two players | races, one round trip wide | answered, but the peer is seated and then ejected, or denied after the hold with no message |

**Defensive only.** These branches exist and an unmodified client in a consistent session does
not reach them: a time advance out of range or with an unknown reason (the peer applies the same
check); "already sleeping" (the other player's `SLEEP_BEGIN` covers the request); a map-mark add
or change (the peer runs the same checks on its mirrored board; only two players adding the 256th
mark together); a mine plant or a stash deploy whose create fails; the "transfer to the ground
failed" branch of a drop, which `avatar_held_item` makes unreachable by guaranteeing every
precondition the transfer tests; a level request with a bad vertex; duplicate join messages.
One more: `PEER_NPC_KILLED` is refused for an offline, invulnerable or already dead target, with
no log line. A mirror dies locally only as a crow the peer shot, never by a hit; the peer is then
left with a corpse the host still has alive (A2). A peer-side script `kill()` of a host creature or
avatar, and `cse_alife_monster_abstract:kill` on a host creature record, are refused before they
apply (K1, built, not run in-game †); in base Anomaly the one peer-reachable caller is
`dialogs_lostzone.kill_darkscape_stalkers` †, which the host runs as well.

Carried from the per-verb read and not re-opened: the use-intent rows other than
`wpo:replace_part`, and the 30 s menu block. The trader buy's local debit is confirmed (A2).

**What this says about the form of the answer (A2).** The refusals that matter are few and of
three kinds. Some leave the requester with no sign at all and nothing in the world to read it
from: the load and save refusals. Some are silent but leave nothing wrong on the requester: the
gift and a take, which apply nothing before the host's fact. Several use-intent verbs apply
first (the anomalous stash and campfire placement, `PEER_STASH_DEPLOY`, the lamp refuel,
scavenge, the companion order cycle †), and their refusals are races that cost little;
`wpo:replace_part`, which applies nothing before its `resolve` but whose `resolve` misread another
player's swap, was the one that is neither rare nor cheap. Three need a change of behaviour,
not an answer: the refused level request must cancel the fade for everyone else and clear the
notice latch, a refused put or sell must not be followed by a destroy, which withholding the
`REMOVE` and the put-back close, and a refused trade must give the money back (A2). The first two
are built †. None of them
needs a token
to be matched to its request: each is already keyed by what the peer asked about (an item id, an
object, its one save or level request). What a token and a pending table add is telling a lost
request from a slow one. So the decision (A2): the host's change to the world is the answer to
every intent, the answers that exist stay, and no refusal message is added beyond a refused
save, load or level request.

## 7. Rejected alternatives

- **Non-creatures on the creature regime** (no registry copy on the peer: the host spawns a box or
  item into the peer when it comes online near a player and releases it when it goes offline, as
  it does for creatures and as vanilla MP does for everything). The peer is already that thin for
  creatures and for every host-owned kind in A1, every player is on the host's level, and the
  host's switch bubble covers whatever is near a peer
  ([session_lifecycle.md](../../guides/session_lifecycle.md#moving-the-party),
  [npc_mirror_sync.md](../../guides/npc_mirror_sync.md#the-sim-bubble-and-the-scope-tier)), so the
  alternative is coherent. It would remove the entity world from F2 and F3 at the root: nothing
  held offline for a mod's `kill_entity` or `se_save_var` to write to, nothing to drift, no
  parentless-item hole in `host_owns`. Rejected because the registry copy
  ([world_sync_overview.md](../../guides/world_sync_overview.md#the-model)) is what lets the
  engine's single-player object code (`net_Spawn` from a CSE the peer's own a-life holds, binders,
  physics shells, restrictor logic, the peer's own save) run over the copies unchanged, which is
  the align-with-vanilla rule; the vanilla-MP client path those objects would take instead is
  dormant behind `Local()` / `Remote()`, which [is forbidden](../../guides/code_architecture.md#the-engine-boundary); and the rows model is built and
  verified, with no known gap a thinner peer would close. The model keeps the two regimes and
  gates the copies instead.
- **One generic park type for facts that arrive before their object**, keyed by dependency with
  modes and an invalidation protocol: this doc's first answer to the ~30 queues. It is the same
  queues under one name. A row is already the record in transit, so the only park a fact needs is
  the row's own entry.
- **"Register the record at dispatch, park nothing."** This doc's second answer. A row waits for
  four engine reasons (C3), none of which stream order removes; the claim wait on an old tenant's
  release alone makes it impossible.
- **A `u16` epoch on every message**, with a `WORLD` / `LEVEL` / `NONE` column. It makes the
  fan-out per recipient: `XrrRpcDispatcher::broadcast_reliable` builds one packet for every
  recipient and the relays forward the sender's bytes unchanged, and under `PACKED` it would mean
  a recompression per connection. The boot cut (`peek_boot_message`, `take_boot_cut`,
  `requeue_superseded_boot`, which filter on `is_dropped_by_watermark`) would have to be rewritten
  onto it, and it costs two bytes on every message. What it would add over the live mark (E5) is
  dropping an unreliable packet sent before a `LOAD_LEVEL` and delivered after it.
- **A `RESULT` row with a per-request token and a pending table** (the semantics doc's §4.3).
  Every refusal a real client reaches is already keyed by what the peer asked about (an item id,
  an object, its one save or level request), so a token would only tell a lost request from a
  slow one, on a reliable lane; the table is always-on state; and the world change already
  reaches the requester (A2).
- **A periodic digest with a resync.** The two concrete drift cases each have a local cause, and
  the matrix drift already ends at the next transition, since the full matrix is re-sent at every
  `CLIENT_READY` †; the whole join bundle is re-sent at every level change already (C2); the
  digest is always-on state for divergences nobody has named; and a peer rebuilds its world at
  every save load, same-level reload and rejoin (C4).
- **An ambient "host apply" flag read by every gate.** This doc's first A6. A handler's apply fires
  the peer's own callbacks (death loot, info cascades, task callbacks), and an ambient flag would
  let them past every script gate; today's narrow per-domain scopes are narrow for that reason.
- **One RAII apply-scope template, `XrrApplyScope<Kind>`, for the six markers** (track C step 3).
  No marker is opened nested, so a depth-count template changes no behaviour, and with the setter
  gates withdrawn nothing asks a marker that does not exist already. The six stay as built (A6).
- **A `rel` column and three sends that read it.** Reliability is already uniform: three of 174
  types are sent both ways, each a deliberate stream and edge. The column would declare what does
  not go wrong and reverse a standing routing decision for it (E1).
- **An abstract role with a virtual `send`.** After the session refactor nearly every function
  holds `XrrHost` or `XrrPeer`, so overloads pick the direction at compile time. A shared virtual
  signature fits only the role-agnostic sites, and the host's forms (one peer, an exclusion) do
  not fit it (E1).
- **A verdict record on the host, verdicts in the task bulk, or closing an absent task as
  failed.** The first is a second record of what the host already sent, the second grows with
  every task ever ended, and the third shows a completed task as failed. The verdict is lost in
  two delivery windows, so it is delivered (C2).
- **The flag queue on the World lifetime, or a pin stored on the record.** The World lifetime
  ends at the same `LOAD_LEVEL` as the Level one, and no engine field carries a pin; the mods
  re-pin at every online on both machines (C1).
- **A global epoch.** `LOAD_LEVEL` is per peer, and a peer can be redirected or held alone; a
  global counter would drop a held peer's valid messages.
- **An allowlist of Lua paths instead of engine gates by kind.** GAMMA runs about 577 mods; a list
  of what may run cannot be enumerated, and a list of what may not is the denylist F2 is leaving.
- **Gating inside `CALifeSimulator` / `RELATION_REGISTRY` methods instead of the luabind thunks**,
  the three relation and goodwill setter gates of track C step 4 included (pre-write refusals in
  `SetCommunityGoodwill` / `ChangeCommunityGoodwill`, `SetCommunityRelation`, and `SetGoodwill` /
  `ForceSetGoodwill`). `CALifeSimulator`'s own callers (the switch manager) are the peer's copy
  doing its job. A `RELATION_REGISTRY` gate would catch no engine write: the one engine writer,
  `RELATION_REGISTRY::Action`, runs from `CEntityAlive::Hit` and `Die`, and a mirror skips both
  (`CAI_Stalker::Hit` and `CBaseMonster::Hit` return under `xrr_peer_world()`; `Die` skips `Action`
  for `xrr_is_remote_authored_or_corpse`). What does reach the setters on a peer is the host's
  apply, with no marker (`xrr_handle_community_relations`, the personal loop of
  `xrr_handle_relation_sync`, `MirrorRegistry::apply_actor_goodwill`), and the peer's own script
  writes through nine luabind entries, whose live callers are the dynamic-relations matrix change
  with its news and goodwill reset, and the dialog goodwill actions (A1). A setter refusal would
  refuse the host's own snapshot, deltas and per-mirror goodwill, and take the dialog's visible
  effect from the peer. A refusal at the script entry fares no better for the matrix: with the
  write refused, `change_faction_relations` sees no change, so the peer gets no news and no
  `reset_goodwill`, and the host's delta, applied in C++, replays neither. The matrix is bounded by
  the snapshot at every `CLIENT_READY` instead (C4).
- **A host-side per-peer "applied set"** to know what each peer holds. It cannot see a divergence
  the peer's own code caused, which is the class A1 is closing.
- **Optimistic intents, each with a rollback, as the general shape.** A second code path per
  request type. Rejected for the drop, which vanilla's client does not apply before the server's
  broadcast (A2), and for `MINE_PLANT`, which has no reason to apply first. Accepted for a put and
  a sell: the rollback is two existing facts (the owner's `ITEM_SPAWN`, and the restate the other
  item seams share), the refusal is a
  rare race, and routing them would make mods' `actor_on_item_put_in_box` callback, fired at the
  click, record a move that has not happened (A2). The quest accept, `PEER_STASH_DEPLOY` and the
  apply-first use-intent verbs keep applying first with no rollback, because their refusal is
  unreachable or cheap (A2). A take and a gift already wait for the host.
- **A routed put and sell.** One round trip per item, a grant that looks like a restate, and the
  put-in-box callback above recording a move the host may refuse; the put-back closes the proven
  loss with less (A2).
- **A suffix rule for local infos** (every `_played` name local). Its evidence was wrong: base
  Anomaly declares eighteen `_played` names and builds twelve more at run time (`jup_b221_*`) †,
  and `esc_trader_hello_first_played` also switches a restrictor
  (`esc_space_restrictor_wait_trader.ltx`). Local names are registered by name (A1).
- **A peer's write to an NPC's flag forwarded to the host.** Vanilla `motivator_binder:net_spawn`
  clears the companion flags on every mirror spawn whose `companion` se var is not set, so a
  forward would dismiss the host's companions (A1).
- **Every NPC info replicated and every peer write to one refused** (track C step 4). Its premise
  was reversed: a peer's corpse derives its body-search flags itself at `net_spawn` (A1), so
  nothing is missing to replicate. Dropping `is_npcx` from `XrrNpcInfoSync::send_snapshot` would
  also send the host actor's whole info set, since its filter (a creature that is also a trader)
  accepts `CSE_ALifeCreatureActor`, the avatars' class too; narrowing it to `xrr_creature_is_mirrored`
  changes to which objects `NPC_INFO_PORTION` carries, a protocol bump by the handshake's rule
  (`net/xrr_net_handshake.cpp`). And the gate cannot widen alone: outside its own apply it would
  also refuse `setup_known_info`'s `give_info_portion` on the mirror, stripping the very flags the
  peer derives.
- **Reach set at the relay call sites only.** Passing a reach at each `xrr_relay` call site gives
  the relays the same behaviour with no column. Considered; the column is kept so that the host's
  own fan-out and the relay of a type read one value, and the relays take no reach (E1).
- **A `relay` column that one row can honour.** Only `INTERACT`'s relay is unconditional,
  byte-identical and order-neutral; a column the dispatcher enforces for one type and twenty
  handlers ignore is worse than none (§2).
- **An ambient acting player for xrRazom's own code.** The handler holds the sender; an ambient
  static is for an engine-side site that cannot take a parameter, and none is identified (A5).
- **One park for every fact that arrives early.** Eight queues wait for the client object, and the
  row's entry cannot hold them; of the waits on a record, only item state folds into the entry,
  because the others' holders are not rows or their facts are sent ahead of the row (C3).
- **No deadline on the mirror claim retry.** Its queue holds the join load screen with no timeout
  of its own, so the 5 s is that hold's only escape from an occupant that never leaves (C4).
- **Clear-and-rebuild as the snapshot apply.** Correct at join, visible mid-session: a rebuild
  would blink every spot and task. A reconcile touches only what differs.
- **The acting player as a Lua global the C++ context sets** (or the reverse). A DLL → Lua → DLL
  round trip ([code_architecture.md, The Lua side](../../guides/code_architecture.md#the-lua-side)).
- **One identity scope for both the acting and the perceived player.** They answer different
  questions at the same site.
- **A registration map or a handler interface for the envelope; a runtime flag for any migration.**
  Both refused in [code_architecture.md](../../guides/code_architecture.md#decisions-that-stand).
- **GNS lanes now.** No new head-of-line stall has been seen, and C3 makes the one ordered stream
  more load-bearing, not less.
- **A per-id generation counter.** Deferred in semantics §4.5; no known gap needs one.
- **The echoed world number** (E5's first form). The in-flight barrier already keeps a stale
  `CLIENT_READY` or `PEER_LIVE` from arriving, and its one hole, `LiveUnready`, is closed (track H
  step 2, run by its scripted tests, not by eye †). A number bumped
  per host world passes the stale `PEER_LIVE` of a redirect, and no number separates a `PEER_LIVE`
  from its own held `CLIENT_READY`.
- **A section crc on all seven bare-id facts** (E5). On `ITEM_REMOVE` `RETIRE` it defeats the
  message; `NPC_DIED` and `ENTITY_OFFLINE` are already limited to host creatures; and the drop
  collision it was adopted for is a section compare the host already makes.
- **The relay frame** (E6: origin netid and a `u16` age on every relay). The origin is checked on
  the host (`xrr_sent_by`). The three relay edits it was to replace write an id
  (`handle_player_grenade_throw`), a host-clock stamp (`relay_state`) and an ordering stamp
  (`xrr_handle_mounted_gun_state`), none of which an age carries. All fifteen relayed types are
  also sent by the host as its own messages, so the frame would reach every one of those sends or
  need a marker. Its one consumer is the avatar's prediction lag (track H step 4).
- **Item rows without `client_data`** (track D step 3's first plan). The blob is the item's
  starting state on a peer (`refresh_for_row` re-saves it from the live object; `net_Spawn` loads
  it), including what the record cannot hold: a grenade-mode weapon's primary rounds, the modes at
  first online, the resting pose, zoom, and whatever a mod's binder `load` needs (Western Goods'
  lighter runs its `load` only under a blob, else its fuel comes back full). Only items live on the
  host carry one, roughly 10 to 85 bytes each, about 1% of the world data. Removing it would have the
  host rewrite and restore a live grenade-mode weapon's record for every row, need a second mode
  flag and a restate message for primary rounds the host cannot know while the weapon is offline,
  lose the pose, zoom and physics sleep state, and replace the engine's own carrier with hand-rolled
  ones for no visible gain. Instead each fact that can change while a copy is offline has its own
  home (D.3), and a newer ammo fact for an offline launcher weapon drops that copy's blob.

## 8. Open questions

Every decision this design had open is settled, and each is marked **decided** or **withdrawn**
where its rule is stated: the sends, the `reach` column and the level-or-world mark (E1, both
built), the
live mark in place of the echoed epoch (E5), the world change as the answer, with the existing answers kept and no new
refusal message beyond a refused save, load or level request (A2), the routed drop and the
put-back for a put and a sell (A2), the trade money moved at the click and settled per item (A2),
the local infos registered by name (A1), the NPC-info widening, the goodwill and matrix setter
gates and the apply-scope template withdrawn (A1, A6, §7), no drift detector, resting on the row parks of track D step 2 (C4), the reconcile at every
transition and the task verdict delivered to a loading peer (C2), the flag queue's lifetime (C1),
the record fields (track D), with each item row keeping its `client_data` (§7), and the order of
the steps (§6). What is left:

1. **NPC infos (A1): the widening is withdrawn**, with three things unverified †: GAMMA's `.ltx`
   and all.spawn were not searched for another NPC-info family or a document that carries a flag;
   which GAMMA mod folders are enabled was not checked; and that a corpse mirror's binder never
   loads (`loaded` stays false), so `setup_known_info` runs, was read, not run.
2. **The reach of the fourteen types and the level-or-world mark (E1) — decided.** One reach value
   per type, for the host's send and the relay alike:
   - `READY`: `PLAYER_STATE`, `PLAYER_DIED`, `ACTOR_SHOTS`, `WPN_STATE_EDGE`,
     `PLAYER_GRENADE_THROW` (the relay keeps reaching the thrower), `WOUNDED_STATE`, `PEER_ANIM`,
     `DETECTOR_BEEP`, `VEHICLE_STATE`, `MOUNTED_GUN_STATE`. Before Ready there is no avatar to
     apply them to, and the join bulk and the per-type seeds cover the state.
   - `CONNECTED`: `PLAYER_CHAT`, `PLAYER_TAG`, `PLAYER_EQUIPPED`. Nothing seeds chat or tags, so
     a loading peer applies them at its first live frame. Only the host's gear is seeded
     (`host_seed_equipped`); a gear change from anyone is parked per netid until the avatar
     spawns (`defer_player_equipped`), so it is not lost.
   - `WORLD`: `INTERACT`, as `LOGIC_SECTION`. Campfires are seeded at `CLIENT_READY`, buttons are
     not, so a press after the rows cut is replayed at the joiner's first live frame. Low
     confidence: `READY` would be the pick if a late `try_switch` on a peer turned out to run
     condlist effects that are not idempotent.

   `ITEM_STATE` keeps its per-object narrowing at its one site. Every row carries its mark, the
   `scope` column ([§2](#2-the-envelope-f1)). Left open by it, not built:
   - **Credits across the restore — built, not run †.** `restore_peer_session_state` SETs money,
     rank, reputation and statistics from PeerDb at every `CLIENT_READY`, so a credit landing
     between a peer's `LOAD_LEVEL` and that restore would be overwritten. The model: **the peer is
     the only writer of its own money, rank, reputation and statistics; a host credit is a message
     the peer applies after its restore.** The record only mirrors the peer's reports
     (`PEER_PROGRESS` alone for money; `PLAYER_INVENTORY` carries none), and `CLIENT_READY`'s
     rank and reputation seed only a new character's record; the host banks nothing. `MONEY_TRANSFER` (both kinds), `QUEST_REWARD`, `STAT_INCREMENT` and
     `ACHIEVEMENT_EARNED`, with `JOIN_ACHIEVEMENTS` in its wire place, are parked until the latch
     the `PEER_STATS` restore sets ([§2](#2-the-envelope-f1)) and replayed once. A transfer's
     sender pays only on a send that went, and a relay that cannot deliver refunds it. The
     mechanism is in
     [player_sync.md](../../guides/player_sync.md#host-credits-and-the-restore).

     The one loss accepted: a credit sent to a peer whose session ends before it applied it is
     lost, and for a transfer the sender has paid. Still open: the avatar drift
     (`forward_progress_delta`, `xrr_absorb_proxy_progress_drift`) is a second writer of rank and
     reputation ([player_sync.md](../../guides/player_sync.md#known-gaps)).
   - **The reach window of the credit rows.** `FORCED_TASK`, `MAP_SPOT_DELTA`, `QUEST_REWARD`,
     `STAT_INCREMENT` and `ACHIEVEMENT_EARNED` reach `WORLD`, so a loading peer, and a first joiner
     past its rows cut, receives a reward or an earn the party gets meanwhile †. An earn sent then
     precedes the `JOIN_ACHIEVEMENTS` its `CLIENT_READY` brings, and both are parked in wire order,
     so its reward runs before the bulk sets the bit.
   - **`HOST_FACTION_SET`** is lost in both windows: a late apply would need the peer to report
     the change after `DISGUISE_RESTORE` arms its reporter, not seed it as the joined faction.
   - **A transfer gift (`ITEM_INTENT` `GIVE`) in flight at a level change** is lost: the host
     already moved the item into the recipient's avatar, which its own level change does not save.
3. **Unread around the item ops and the intents** †:
   - the reject senders of the drop's hook are decided (A2): `CFlare::OnAnimationEnd` and
     `CActor::Die`'s active slot are routed as any drop, and the failed `CanTakeItem` take
     passes, since its item never got a client parent. A dying peer's active-slot item reaches
     the host's ground at its id through the routed drop (`drop_on_death.lua`, base Anomaly,
     host + one peer); the host avatar's own `CXrrPeerAvatar::Die` grounds nothing itself. A dead
     peer's drop answered after its respawn or rejoin is unread;
   - **a sent drop re-reported on the next level**: the peer's actor respawn there re-takes every
     held item (`CActor::OnItemTake` → `xrr_on_actor_item_take` sends `ADD`), the in-flight one
     included, since the drop's mark ended with the old level, so the host's PeerDb lists an item
     its own transfer grounded. `host_materialize_avatar_inventory` finds the id held by the old
     level's ground copy and keeps the row ("NOT materialised … kept in PeerDb",
     `drop_answer_across_transition.lua`); the retire's `REMOVE` and the next inventory report
     erase it once the held answer applies. A save taken in that window would carry the row, and
     a load of it would restore the item to the peer beside the ground copy †. Not fixed: the
     peer cannot tell the item is in flight once the level is gone;
   - **a busy item consumed in place, open by decision**: a reload from an ammo box whose drop is
     in flight, unloading or detaching from such a weapon, and attaching such an addon (or to
     such a weapon) change or destroy the peer's copy while the host grounds the avatar's. The
     follow-up `REMOVE` or `MUTATE` finds nothing in the avatar (`REMOVE` decides from the
     parent), so the host's ground copy keeps the old state, or a consumed addon or box survives
     there. Vanilla's server applies a consume in order to the entity wherever it sits; the
     closure is either one veto per path or a host rule for a sender's consume after its own drop;
   - **a drop the host could not read or answer stays busy until the level ends**: an unreadable
     `DROP`, one arriving with no a-life or no level, and one naming no shared id get no answer
     (each logs one line), and the drop's mark has no time-out by decision;
   - **a local-first drop still answered**: a reject the hook lets through reaches the old tail of
     `xrr_on_actor_item_drop`, and the host's granted answer follows it. A copy already on the
     ground is a no-op and keeps its own pose (`apply_item_move`); a script give to a live NPC with
     no transfer mark is pulled out of the NPC onto the ground, as the host grounded it;
   - whether the money sections are untracked, which would let the drop's hook pass them;
   - where a traded item's price comes from and where the trade-money wrap sits (A2);
   - which GAMMA mods listen to the sell, buy and put-in-box callbacks that fire at the click;
   - the use-intent verbs carried unread from the first pass.
4. **The four `esc_trader_*_played` names** (`hello_first`, `hello_return`, `bye_garbage`,
   `bye_first_search`), each decided after an in-game look: whether a peer should hear its own
   greeting, and what sharing `esc_trader_hello_first_played` does to
   `esc_space_restrictor_wait_trader` on a peer (A1).
5. **In-game checks**, which the code cannot settle. Each is the gate of the step that would fix
   it:
   - whether a torch attached before a join is unattached on the joiner's mirror (D.1): answered
     for a prop, attached on the mirror once its child row carries the flag; the torch itself not
     run †;
   - whether role marks are missing on a peer after a host save load (F.1): answered for a mark the
     peer had tracked and the host sends again, missing before the tracked set ended with the world;
     whether the standing role NPCs' mirrors place their own spot is not established †;
   - whether a stash spot survives a peer's own level change (F.1): answered, it survives, and a
     remove sent during the load skipped the peer at `READY` reach; the remove's delivery at
     `WORLD` reach is not run †;
   - whether the campfire slide of §6 is the script-animation clear the host does not send (G);
   - whether a pin on the peer's copy survives that copy cycling offline and online while the
     host's object stays online (C1).
6. **Accepted, stated.** Neither pstor nor se data has a refusing gate (decided, P2 and S3; not
   built; [script authority gates](xrr_script_authority_gates.md)): a peer's write to a key or id the
   host sends lasts until the host next sends that key or id, and so does a write that reaches the
   tables past the wrapper. A drift nobody has
   named lasts until the peer's next rebuild (C4). A routed `DropItemAndTeleport` loses its
   target position (A2). A refused take, gift or use intent is logged on the host and stays silent for the peer (A2).
   The quest accept stays optimistic (A2). A corpse searched on one machine grants its story flag
   again on another (A1). A peer's script write to goodwill or the relation matrix lands on the
   peer's copy; the matrix is replaced by the host's snapshot at the peer's next `CLIENT_READY`
   (A1). An NPC's info other than `npcx_` written on a peer stays local (A1).
7. **Left by steps 1, 2 and 3, read in the code, not fixed** †:
   - **The level request.** A queued `TRANSITION_PENDING` is not purged beside
     `purge_type(PEER_LEVEL_REQUEST)` (`XrrNetManager`); the accepted path's relay of the notice to
     the other peers goes out after their `LOAD_LEVEL` (`handle_peer_level_request`).
   - **Save and load.** `CCC_LoadLastSave`'s own refusals still reach no peer; a typed `save` and
     the death screen's load are answered with a message now but still skip the peer's own check
     of the host's rule. When two players' accepts overlap, the notice latch keeps only the last
     raiser, and the one broadcast cancel un-fades both (`XrrHostTransition`).
   - **A lost `DISGUISE_SUSPICION`.** It is sent on change and unreliable, so a lost packet leaves
     the meter stale until the next change; the stale check does not help there.
   - **The row parks with no deadline** (step 3). A creation entry whose root gets no release
     message outlives that release: an online parentless non-item with no spawn id may get none
     from the host (inferred, not traced). A child claimed on the offline path stays free in the
     generator until it registers; a peer's own mint takes a host id only when its lease pool is
     empty (`xrr_lease_draw` returns none and `xrServer::PerformIDgen` falls back to the
     generator), so only a mint inside that window with a dry pool could take the child's id. A squad
     squatter whose release never completes is released again every few frames. The online
     client-slot wait has no bound. Each of these waits is traced once a minute by its park's
     `still waiting` line, but none ends. Held states replay when the entry lands, possibly ahead of an
     `ITEM_MOVE` still pending for the same id; after a landing into an online parent the replay
     still logs `applied, no client object` for fields already baked into the spawn; an
     already-held online root does not register its missing children, whose held states are
     replayed and refused. Parented parks for one id can pile up as duplicates
     (`xrr_park_parented_spawn`). The role-spot wait and the other object waits are untouched.
   - **The claim waits outside the row parks.** A creature's parked child row does not
     fingerprint its parent, so if the creature's id is re-minted before the park's next retry the
     child can land in a different creature; a creature that goes offline and back while its child
     is parked gets the older row's data. A world object killed while its spawn is parked lands
     lit (a `DESTROYABLE_DESTROY` for an absent object is dropped); physics state that settles
     during the park is not replayed, so the copy lands at the spawn pose; a split copy whose source
     is itself parked is skipped. The grenade visual and the gift still have a bound (2 s and 60
     frames or the fuse; `pending_parented`'s 3600 frames); a grenade copy that lands late still
     gets a fresh full fuse (`peer_activate_throw`).
   - **The join after a world swap.** The `HELLO` hold closes a joiner served from a world being
     replaced, but three items remain ([session_lifecycle.md](../../guides/session_lifecycle.md#known-gaps)).
     The level-mismatch redirect (`handle_client_ready`) sends a cut-less `LOAD_LEVEL` whose world
     create frees and re-mints the peer's lease (`host_mint_lease_inline` → `host_free_lease`), unsafe
     after a swap because the peer's cross-level transition keeps its old world at the freed ids;
     which paths still reach it is inferred, not established (track H). A connect begun during a long
     host load can hit the transport's initial-connect timeout. The host's own scripted
     `change_level` between a save load's commit and its teardown takes the illegal edge
     `SaveLoading → Transitioning`.
   - **Host item state for an item not yet announced.** `item_state_target`
     (`sync/xrr_item_facts_host.cpp`) withholds `ITEM_STATE` while the item's creation is queued
     and, for a free-standing item the rows do not carry, until it has been sent to peers as a
     ground `ITEM_SPAWN` (`announced_ground`, `unannounced_ground_item`); peers keep their copy across
     the host's offline switch, which sends no `ITEM_REMOVE`, so an announced item's state still
     goes out while it is offline. Every item se apply merges, not replaces
     (`apply_se_data_to_cse`, `xrr_host_row_store_blob`), a re-announced ground item's on a copy the
     peer already holds among them, so a key the host deleted survives; S3 step a closes it (decided,
     not built). The item-parts resync queue is keyed by id alone, so a mark left by an id's
     previous tenant may fire on the new one (not verified).
8. **The two A5 identity entries not built — open decisions.** Of A5's three Lua entries only the
   quicksave entry is built ([§6](#6-migration), step 2 of B).
   - **The use-intent entry.** A swap around every verb in `dispatch` changes nothing for most
     verbs and breaks `gso:corpse_stash`, whose rare-stash counter GAMMA's `treasure_manager` keeps
     in the host actor's pstor; the verbs that need the requester open the identity themselves.
     Open: whether any verb still needs an entry-level swap.
   - **The `__dlg:` entry.** Its one `db.actor` row, the ISG psi helmet, credits the host on
     purpose. Open: whether any other `__dlg:` effect needs the requester.
9. **Left by track G's pollers, read in the code, not fixed** †: the pollers that still move their
   baseline or consume their queue on a failed send, and the two unreliable change-only streams with
   no keepalive ([code_architecture.md](../../guides/code_architecture.md#known-gaps)); the cost of a
   send that keeps failing on a live connection, retried every poll (some every frame) and logged
   each time. A host fan-out counts as sent once any peer took it (`broadcast_reliable`, `fan_out`),
   so a peer whose copy failed while another accepted misses that report until the next change;
   such a peer is closing, or is closed by that failure when its send buffer was full (item 11) †.
10. **Gear ids taken at a held `CLIENT_READY`, cause not determined.** Under
    `xrr_test_hold_client_ready`, the release of the held `CLIENT_READY` logged eight host lines
    `[possess] gear id N (bolt/bolt_bullet) already taken at CLIENT_READY — occupant reserved, NO entity`
    (`retake_recorded_gear_ids`, `sync/xrr_possession.cpp`, which logs at most eight). "NO entity"
    came from a lookup in the a-life registry alone; `xrr_describe_id_occupant` falls back to the
    server's entity list, so an unregistered occupant (a bolt) is named and marked `(unregistered)` †.
11. **A live connection whose GNS send buffer fills — decided and built, not run** †. Once its queued
    bytes pass `XRR_NET_SEND_BUFFER_BYTES` (`net/xrr_net_sockets.h`), every reliable send to it is
    refused with `k_EResultLimitExceeded` (25) and lost with no repair. Decided: this handler ends
    the link on 25 alone, never on 3 or 8 (the not-ready world joiner's own paths still close on any
    failure). The host closes such a peer once with `ui_xrr_connection_lost`, through the disconnect
    queue, since sends also run on `GameThread`; a peer whose send to the host is refused ends its own
    session with the same reason, with a lingering close that still delivers what was queued; the
    relay follows the same rule; a refused unreliable send is ignored (`xrr_reliable_send_refused`,
    `net/xrr_net_rpc.cpp`; [session_lifecycle.md](../../guides/session_lifecycle.md#roles)).
    Rejected: a larger buffer (delays the loss), a warning alone (the player stays desynced), a
    per-peer resync (withdrawn). Open: the scripted test through `xrr_test_fail_send … 25`, host + one
    peer and a three-player fan-out; whether the close reason crosses the Steam relay † (the direct
    UDP path delivers it); until the next drain the closed peer stays in the fan-outs, and each send
    to it logs `res=8`.

**Claims a decision rests on, and the cheapest check.** Each was read, not run, unless its row
says run.

| Claim | Rule | Cheapest check |
|---|---|---|
| A drop whose item the script releases on its next line sends nothing | A2 | a scripted test under `tools/xrr_test/tests`: a peer picks up a wallet; assert no ground item on the host |
| No `REMOVE` follows a put or a sell of an item that is not on the ground | A2 | the host log: no `InvRemove no-op` line for the put or sold item (`put_sell_put_back` in `base_pass`) |
| A peer's corpse copy derives its body-search flags itself | A1 | scripted: `has_info("dar_password_info1")` on a peer's `dar_corpse_kalugin` after a join; read to pass today † |
| The dispatcher holds a verdict through the load | C2 | partly run, host + one peer: `tools/xrr_test/tests/forced_task_during_load.lua` — a verdict sent while the host held the peer's `CLIENT_READY` applied after the peer's `set_game_loaded(true)` and the task left its journal; the test does not place the send before the peer went live, so the hold through the load itself is not shown |
| A reward item given before `CLIENT_READY` survives | C2 | the same test with an item reward; look for it on the host's avatar |
| Only two causes of drift are proven | C4 | grep a long session's peer log for `dropped … messages that preceded LOAD_LEVEL`, by type |
| A refused buy is reachable without the lock's timeout or a divergence | A2 | read `xrr_host_process_buy`: its `!obj` and `!owner` returns |

Confirmed in the code and assigned to a track, none seen in play †: a container arrival is skipped while its creation row is queued (D); the join seed's
`PLAYER_STATE` runs ahead of earlier reliable messages (B).

## 9. The resulting system in diagrams

The target system after every step of §6, in Mermaid. Names are the doc's; the ones that exist
today are the dispatcher and its context, the `dir` and `reach` columns, the sends, the create and release gates, the
apply markers, the classifiers, the records and the snapshot emitters, and the rest is proposed. Each diagram names
the rules it draws.

### 9.1 Structure (E1, E2, A1, A5, A6, C1–C3)

```mermaid
classDiagram
    direction LR

    class MsgTableRow {
        <<xrr_msg_table.h>>
        name
        jf
        dir  UP / DOWN / ANY
        reach  READY / WORLD / CONNECTED / NONE
        scope  LEVEL / WORLD, if the mark is a column
    }
    class XrrRpcDispatcher {
        enqueue()  first reader of the type byte
        dispatch_pending()
        dispatch_typed()  builds the context, runs the chain for the role
        sender check
    }
    class DispatchContext {
        <<XrrUp or XrrDown, built per message>>
        XrrHost or XrrPeer
        sender netid and connection
        reader, raw packet, Lua state
    }
    class ApplyMarkers {
        <<one per kind, as built, A6>>
        set by that kind's apply
        read by its echo guard and the npcx_ gate
    }
    class Sends {
        <<free functions overloaded on the role, E1>>
        xrr_send(peer, type, payload)  up to the host
        xrr_send(host, type, payload)  fan-out, reach from the row
        xrr_send_except(host, exclude, type, payload)
        xrr_send_to(host, netid, type, payload)
        xrr_send_to_conn(conn, type, payload)  join bulk, rows cut
        xrr_send_any(type, payload, originator)  role-agnostic sites
        xrr_relay(host, exclude, raw)  reach from the packet's row
        reliable and unreliable by name
    }
    class EngineGates {
        <<bridge area headers, A1>>
        script entry: create, release, kill_entity, set_switch, health, ammo
        setter hook: npcx_ NPC info
    }
    class Classifiers {
        host_owns()
        is_own_actor_or_item()
        infofilter is_local()
        pstor essentials
    }
    class LuaStateConvergence {
        <<A1, Lua-only state, no refusing gate>>
        pstor: host apply written raw, reconcile at SNAPSHOT_END
        se data: host apply replaces, a peer write logged
    }
    class LuaIdentityEntries {
        <<A5, XrrPlayerIdentityCall>>
        OnWorldUseIntent
        xrr_story_quest_handlers
        OnPeerQuicksaveRequest
    }
    class Record {
        <<CSE on the peer, C3>>
        registered when its row lands
        every fact writes here
    }
    class ParkedRow {
        <<the record in transit, C3>>
        row bytes
        facts waiting for it
    }
    class ClientObject {
        <<view, C3>>
        built from Record at online
    }
    class DesiredState {
        <<per id, client-only, C3>>
        pin, prop attach, placement, zone state
        lives as long as the copy
    }
    class SnapshotEmit {
        <<join snapshot emitters, per domain, C1>>
        sent at the four join points
    }
    class SnapshotReceiver {
        <<per domain, C2>>
        reconcile the scope to the set
        apply_entry()  shared with deltas
    }

    MsgTableRow <.. XrrRpcDispatcher : reads columns
    MsgTableRow <.. Sends : reads reach
    XrrRpcDispatcher --> DispatchContext : builds per message
    XrrRpcDispatcher ..> LuaIdentityEntries : fires under identity
    XrrRpcDispatcher ..> Record : facts and rows
    XrrRpcDispatcher ..> ParkedRow : row that must wait, facts for it
    ParkedRow --> Record : lands
    XrrRpcDispatcher ..> SnapshotReceiver : DOWN snapshot
    Record --> ClientObject : net_Spawn at online
    XrrRpcDispatcher ..> DesiredState : facts for an object not online
    DesiredState --> ClientObject : applied at spawn
    EngineGates --> Classifiers : asks
    LuaStateConvergence --> Classifiers : the send filter
    EngineGates ..> ApplyMarkers : the npcx_ hook passes while set
    SnapshotReceiver --> ApplyMarkers : sets its kind
    SnapshotEmit ..> SnapshotReceiver : wire, rebuild
```

### 9.2 An intent end to end (E2, A2, A5, A6)

```mermaid
sequenceDiagram
    participant PL as Peer Lua
    participant PD as Peer dispatcher
    participant HD as Host dispatcher
    participant HL as Host Lua
    participant W as Host world
    participant O as Other peers

    PL->>PD: request(verb, obj)
    Note over PL: nothing applied, resolve poll started
    PD->>HD: WORLD_USE_INTENT (UP)
    Note over HD: dir = UP ok
    Note over HD: context filled (conn, netid, avatar), sent_by checked
    HD->>HL: OnWorldUseIntent under XrrPlayerIdentityCall
    HL->>W: write as the acting player
    W-->>HD: facts raised by the write
    HD->>O: DOWN facts
    HD->>PD: DOWN facts, the requester too
    Note over HD: context restored
    PD->>PL: facts applied to the replicated state
    Note over PL: resolve poll sees the change
```

### 9.3 A peer write against a gate, beside a host apply (A1, A6)

```mermaid
sequenceDiagram
    participant M as Mod Lua on peer
    participant T as luabind thunk
    participant C as host_owns()
    participant PD as Peer dispatcher
    participant R as RELATION_REGISTRY

    rect rgb(245, 235, 235)
    M->>T: alife():kill_entity(npc)
    T->>C: host-owned?
    C-->>T: yes
    T-->>M: nil, one budgeted log line
    Note over T: a script gate asks no apply scope
    end

    rect rgb(235, 245, 235)
    PD->>PD: RELATION_SYNC from the host
    Note over PD: GoodwillApplyScope opened
    PD->>R: SetCommunityGoodwill()
    Note over R: no gate, writes
    Note over R: post-write share hook silent under the scope
    Note over PD: scope closed
    PD->>R: SetGoodwill() per mirror, no scope, no hook
    end

    rect rgb(245, 240, 230)
    PD->>PD: NPC_DIED from the host
    PD->>PD: Die() on the mirror
    Note over M: death callbacks run as the peer's own scripts
    M->>T: alife():create(loot)
    T-->>M: refused, as today
    end
```

### 9.4 Convergence

**A fact writes the record, or waits with the record's row (C3).**

```mermaid
sequenceDiagram
    participant H as Host
    participant P as Peer dispatcher
    participant K as ParkedRow
    participant R as Record (CSE)
    participant A as Peer a-life

    H->>P: row for X
    Note over P: X's id still being freed, no deadline
    P->>K: park the row
    H->>P: ITEM_STATE for X
    P->>K: held with X's row
    Note over A: old tenant gone
    K->>R: register_object(X), replay the held states
    Note over A: X comes into range
    A->>R: net_Spawn from the record
```
