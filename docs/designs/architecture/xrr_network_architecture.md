# xrRazom network and sync architecture

**Status: proposed, nothing built.** This is the target model for the network and sync layer: the
rules every message, every sync domain and every peer-side write follow, what enforces each rule,
and the order in which the tree gets there. It joins the three flaws
[xrr_declared_message_semantics.md](xrr_declared_message_semantics.md) names (F1 the envelope, F2
peer-side mutation, F3 convergence) into one model, gives F2 and F3 the depth that doc gives F1,
and places the other open designs as stages of it. Every claim about today's code was read in the
tree; † marks a claim about today's behaviour that was read but not seen in-game. The proposal
itself is unbuilt throughout.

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
| **Envelope** (F1) | What a message *is* — direction, delivery class, relay, which world epoch it belongs to, who sent it, which lifetime of an id it names, whether a result comes back — is declared once per row or carried in the frame, and the dispatcher enforces it; handlers never re-decide it. | columns in `net/xrr_msg_table.h`, a `u16` epoch in the frame, the `dispatch_typed` pre-gates and three sends that read the row (`net/xrr_net_rpc.cpp`, `net/xrr_net_manager.cpp`); the table fingerprint in `HELLO` |
| **Authority** (F2) | Every piece of state has one owner class. A peer writes only what it owns; a write to host-owned state is refused by the engine at the mutation *kind*; a peer changes host-owned state only through an intent the host runs as the acting player. | one classifier per kind behind `core/xrr_engine_bridge.h` gates; one dispatch context carrying the sender, filled by the dispatcher; one apply-scope shape for the two engine setters a host apply passes through |
| **Convergence** (F3) | A peer's copy of host-owned state is the host's own serialization, written to the peer's *record* and replaced on a snapshot; the client object is a view built from the record; drift is found by one digest and repaired by re-sending the snapshot domains. | one serializer per kind; snapshot receivers that begin with a clear; a fact for a record still in transit waits with that record's row; one explicit snapshot emitter, run at join and on request |

The three lock together, which is why they are one design:

- Authority defines the host-owned class. That class is exactly what the digest covers (F3) and what
  a lifetime-tagged fact names (F1).
- The envelope resolves the sender once into the dispatch context (F1); the acting player is read
  from it (F2).
- The envelope's `RESULT` (F1) is what every intent answers with (F2).
- The envelope's epoch (F1) is what makes a stale fact, a stale `RESULT` and a stale digest one drop
  in one place (F3).
- A rebuild (F3) is the join's snapshot domains sent again, carried by rows the envelope already
  declares (F1).

The recurring move in every rule below: what a handler or call site used to decide for itself
becomes a column the dispatcher reads, a field in the frame, or a record the engine already owns.

## 2. The envelope (F1)

The envelope is designed in [xrr_declared_message_semantics.md](xrr_declared_message_semantics.md)
§4. Its rules, named so the sections below can cite them, with the two this doc amends marked:
**E1** the `dir` / `relay` / `rel` columns enforced by `dispatch_typed` — **amended**, below; **E2**
the sender resolved once from the connection (`netid_by_conn`, `sent_by` run by the dispatcher),
into the dispatch context (§3 A6); **E3** the `RESULT` row, a per-request token and one pending
table on the peer; **E4** delivery classes (reliable edges from hooks, stamped unreliable state with
one stale check, pollers that move their baseline only on a successful send); **E5** the section
crc on bare-id facts, and the world epoch — **amended**, below; **E6** the relay frame.

**E1, amended: `rel` is read from the row by three sends.** Today a call site picks one of about
fourteen routing primitives (`send_rpc_all` / `_except` / `_unreliable` / `_incl_joining`,
`send_rpc_world` / `_to_conn`, `send_rpc_to` / `_to_conn` / `_unreliable`, `send_to_host_reliable` /
`_unreliable`, `send_up_or_fanout`, `route_any_to_any`, the two relays;
[code_architecture.md](../../guides/code_architecture.md#routing-primitives)), and 33 sites in 17
files call `XrrRpcDispatcher::send_reliable` / `send_unreliable` / `broadcast_*` directly (the
join-bulk chunkers, `sync_join_all`, the rows cut). Each call fixes reliability by which function
it names; the semantics design keeps that and checks it against `rel` under `DEBUG` — two sources
of truth for one concept, which is what E1 exists to remove. So the reliable / unreliable pairs
collapse: `send_down(type, payload, reach)` to peers, `send_to(peer, type, payload)`,
`send_up(type, payload)`, each reading `rel` from the row (a `BOTH` row passes it). **Reach stays
a send argument**, because it is a property of the object, not the type: `item_state_reach`
(`sync/xrr_item_facts_host.cpp`) answers `Ready` or `World` per item from its root, and `XrrReach`
is already the argument `ready_conns` takes. An `ANY` row goes up or down by role. The relay stays
one dispatcher path (E1's `RAW_*`). The routing refusals in
[code_architecture.md](../../guides/code_architecture.md#decisions-that-stand) are about call-site
spelling and are not contradicted; the semantics doc's §4.1 is.

**E5, amended: the epoch is a frame field, not an echo.** Five mechanisms answer "is this message
from the current world?": the dispatcher watermark (`xrr_msg_queue_drop_preceding`, read through
`is_dropped_by_watermark`, whose only use of the hand-kept `is_world_family` switch is to keep the
world family across a cross-level `LOAD_LEVEL`), the semantics doc's epoch echoed in
`CLIENT_READY` / `PEER_LIVE`, the pending table's clear at `LOAD_LEVEL` (E3), the digest's own
epoch field, and the host's per-peer report discard (`begin_report_discard`,
`client_ready_passes_discard`, `player/xrr_player_manager.cpp`, `net/xrr_net_rpc.cpp`). One `u16`
epoch after the type byte on every message replaces them:

- **Two counters, per peer, owned by the host.** The *world* epoch bumps when the host rebuilds
  that peer's world (a save load, a fresh rejoin); the *level* epoch bumps on every level change.
  They are per peer because `LOAD_LEVEL` is per peer (`xrr_level_send_load_level` → `send_rpc_to`)
  and a peer can be redirected or held back alone (`handle_client_ready`'s redirect;
  `on_host_save_load` keeping a peer on the faction screen).
- **The row's `epoch` column** says which counter a row is checked against: `WORLD` (the
  non-creature world persists across a level change, so its facts stay valid — the membership the
  `is_world_family` switch encodes today), `LEVEL` (everything about the live level), or `NONE`
  (session-scoped rows: `HELLO`, `SESSION_RESET`, the MCM and character-select rows, the join
  handshake up to `LOAD_LEVEL`).
- **Adoption and drops.** A peer adopts both values from `LOAD_LEVEL` / `WORLD_CREATE`. The
  dispatcher drops a message whose epoch is older than the adopted one, on both roles, with one
  budgeted line. A newer one can only sit behind a `LOAD_LEVEL` the peer has deferred, and it is
  held with it, as today's deferral already does (`replay_deferred_load_level`).
- **What stays.** The `CLIENT_READY` level-name compare is not a staleness check but a repair (up
  to three redirects with a re-sent `LOAD_LEVEL`) and stays; `requeue_superseded_boot` and
  `purge_type(PEER_LEVEL_REQUEST)` are boot-flow edits of the queue, not staleness checks, and stay.
  Whether the report discard is fully replaced is §8.

Cost: two bytes per message (about 3 % of a `PLAYER_STATE`) and one protocol bump, where the
semantics doc's E5 chose two echo fields to touch no payload; the semantics doc's §4.5 is amended.

What else this doc adds:

- Three more rows, all plain: `RESULT` (E3, `dir=DOWN, relay=NONE, rel=REL`), `WORLD_DIGEST`
  (§4 C4, `DOWN`, `NONE`, `REL`) and `RESYNC` (C4, `UP`, `NONE`, `REL`).
- [xrr_packed_reliable.md](xrr_packed_reliable.md) stays buildable under the four constraints of
  semantics §5.1: nothing here reads `data[0]` before `enqueue`; the epoch sits after the type
  byte, inside what the wrap compresses, like the relay frame.
- Whether the token rides every `UP` row or only the rows that opt in is semantics §7 Q2 and stays
  open here; §3 A2 only says which rows are answered.

## 3. Authority (F2)

### 3.1 The three owner classes

Today's tree already has three classes, but only for the kinds somebody noticed. The flaw is that
membership is implicit, so an unknown kind lands in no class and diverges silently.

| Class | What is in it | Classifier today |
|---|---|---|
| **Host-owned** | Every entity that is not the peer's actor or its inventory; creatures' infos; the community matrix and personal (NPC ↔ player) goodwill; essential pstor keys; tasks; host-authored map spots; world fixtures' se data; the world clock | `host_owns` (`sync/xrr_entity_release.cpp`: a parent other than 0 and −1, a rows-owned or seed-owned parentless object, a host creature, squad or avatar), wrapped by `xrr_is_host_owned_entity(id)`; `xrr_is_host_creature_se`; the essentials list (`sync/xrr_pstor_essentials.h`); `xrr_time_advance_blocked` |
| **Player-owned** | The peer's actor and the items in it (leased ids); its own goodwill ("own" scope); its stats, condition and progress blobs; per-player pstor keys (`sync/xrr_peer_pstor.h`); se data of its own items; `ui_` and the `kLocalInfoPortions` names (`net/xrr_info_filter.cpp`) | `xrr_is_own_actor_or_item`; `XrrOwnGoodwillScope`; `xrr::infofilter::is_local`; the PeerDb key set |
| **Shared by forwarding** | Community goodwill a peer's play changes ("shared" scope); actor info portions that are world facts; news | `xrr_on_community_goodwill_written` (`sync/xrr_relation_sync.cpp`) sends `PEER_GOODWILL` shared; `send_info_portion` (`net/xrr_rpc_join.cpp`) sends `JOIN_INFO_PORTIONS` through `route_any_to_any`. The peer sends up; the host applies to its own copy and fans out, so the host's copy is the one that counts. Today the fan-out is hand-rolled per kind: shared goodwill rides the write hook on the host's actor (`share_with_peers`, to every peer including the sender); an info is re-sent per name after `InfoPortionApplyScope` closes in `handle_info_portion_payload`, filtered by `is_local`, to every peer but the originator. Under E1 + A6 both are the row's declared relay, `HANDLER` in both cases because the host rewrites or filters |

A player-owned write is made locally and replicated **up** as a fact (`PLAYER_STATE`, `ITEM_INTENT`
add / remove / mutate, `PEER_GOODWILL` own, `PEER_PROGRESS`, the pstor and mdata ticks). A
host-owned write on a peer is today refused only for some kinds; for the kinds A1's table marks
**add**, the write lands on the peer's copy and nothing reports it †. The classes stay; the first
rule makes membership explicit for every kind.

### 3.2 Rules

**A1 — Every mutation kind has one classifier and one gate, and a refused kind names what its
legitimate peer caller becomes.** A gate asks the kind's classifier and logs one budgeted line
naming the kind, as `xrr_client_alife_create_blocked` (`mirror/xrr_mirror_registry.cpp`) already
does. The gate sits where the engine sees the write. Two placements, and they decide whether a
host apply can meet the gate:

- **A script entry point** — a luabind thunk or a Lua wrapper. A host apply never passes one: a
  handler calls the engine directly (`Die()`, `register_object`, `SetCommunityGoodwill`), so a
  script gate needs no apply exemption, and must have none — the callbacks a handler's apply fires
  (a death callback's loot spawn, a `+info` cascade in `xr_logic`, a task callback) are the peer's
  own scripts writing, and the gate refuses them exactly as it does today.
- **An engine setter** — a hook inside `RELATION_REGISTRY` or `CInventoryOwner::TransferInfo`. The
  host's apply does pass it, so it asks its kind's apply scope (A6).

| Kind | Class | Gate | Peer callers today → becomes |
|---|---|---|---|
| alife create / register | host-owned unless parented to the peer's actor | exists, script: the `xrr_gated_*` thunks (`alife_simulator_script.cpp`). The parented `spawn_item` overloads pass `id_parent == 0`; `create(spawn_id)` and the unparented `spawn_item` refuse every call. Armed by A3 | mods minting world objects → `WORLD_USE_INTENT` verbs; the peer's own items keep passing |
| release / destroy | host-owned | exists, script (`xrr_peer_release_blocked_se`) | `release_item_manager` is muted; a mod's own release → none known, logged |
| script health, ammo | host-owned | exists, script | streamed from the owner |
| `kill_entity` | host-owned | **add**, script: a thunk for all three luabind overloads (`&CALifeSimulator::kill_entity`, `kill_entity0`, `kill_entity1`, `alife_simulator_script.cpp`) that asks `host_owns` | none known; a peer's own kill of a mirror is `PEER_NPC_KILLED` (A2) |
| `set_switch_online` / `set_switch_offline` from script | host-owned | **add**, script: the same thunk shape. The peer's own switch manager is untouched: it moves the peer's copies by its actor's distance, which is the model | none known, logged |
| community goodwill | own scope: player-owned (forwarded, as today); shared scope: class 3; any other target: host-owned | **add**, setter: a pre-write `xrr_goodwill_write_refused` in `SetCommunityGoodwill` and `ChangeCommunityGoodwill` (`relation_registry.cpp`), asking the goodwill apply scope. The existing post-write hook `xrr_on_community_goodwill_written` stays as the share hook: it reports the stored, clamped value, so it cannot move ahead of the write | a peer's condlist effects: already forwarded or muted (`xrr_in_condlist_effects`) |
| personal goodwill (NPC ↔ player) | host-owned | **add**, setter: `RELATION_REGISTRY::SetGoodwill` has no hook today; `ChangeGoodwill` funnels into it, `ForceSetGoodwill` writes beside it, so two sites of the same pre-write refusal. Host → peer stays `RELATION_SYNC` | dialog effects → host-delegated dialogs (A2); mods → none known, logged |
| info portions on an NPC | host-owned | exists, setter, for `npcx_` only (`xrr_npc_info_write_blocked`, `sync/xrr_npc_info_sync.cpp`), and `XrrNpcInfoSync` replicates only `is_npcx` names. Widening the gate without widening the replicated set would leave those infos held nowhere on the peer, so the two widen in one commit, or the non-`npcx_` NPC infos stay peer-local by omission, recorded as a gap | peer dialogs that set an NPC info → host-delegated dialogs |
| info portions on the actor | `is_local` names: player-owned; the rest: shared by forwarding | exists. Open: the derived scene togglers ([quest_task_sync.md](../../guides/quest_task_sync.md#known-gaps)) belong in `is_local` by a rule, not by name | unchanged |
| essential pstor keys | host-owned | Lua-only state, so the gate is Lua, script: a **new** `save_var` wrapper (xrRazom has none; only `_G.se_save_var` is wrapped, `xrr_patch_se_store.script`) that refuses an essential key on a peer. The host's apply writes the table from C++ (`xrr_pstor_apply_host_value`) and never meets it | quest scripts → the host-owned task flow (`TASK_UPDATE`, A2) |
| `se_save_var` on a host-owned id | host-owned (the peer's own items are player-owned and ride the item channel) | the existing wrapper marks dirty; it refuses instead. The host's `SE_DATA` apply is C++ and never meets it | mods marking fixtures (looted, used) → `WORLD_USE_INTENT` verbs |
| squads, smart terrains | host-owned | the `xrr_peer_world()` returns in `CSE_ALifeOnlineOfflineGroup` exist; the Lua half stays a denylist row (A4) | — |
| actor money | player-owned, moved by `MONEY_TRANSFER` | exists | — |
| the clock, level change | host-owned | exists | — |

Enforced by: the gate functions, each a bridge entry point. A new kind without a gate is found by
the budgeted log line of the nearest existing one, or not at all — the compiler cannot enforce
completeness, and the doc says so.

Closes: `kill_entity` / `set_switch_*` / goodwill / se-data writes diverging silently (semantics
§1 F2); "a peer's write to a fixture's se data stays local until the host's next mutation"
([world_sync_objects.md](../../guides/world_sync_objects.md#known-gaps)) by refusing it;
"peer-side Lua can still write its own community matrix"
([player_sync.md](../../guides/player_sync.md#known-gaps)).
Does not close: a mod's redundant world *simulation* on the peer (A4 is for that); the
scene-toggler churn until the `is_local` rule exists; non-`npcx_` NPC infos until the replicated
set widens.

**A2 — A peer's change to host-owned state is an intent, every intent is answered, an upward fact
is not, and an intent applies on its result.** Two kinds of `UP` row:

- **Intents**, answered with `RESULT` (E3): `ITEM_INTENT`, `WORLD_USE_INTENT`
  (`xrr_use_intent.request` → `handle_use_intent`, `net/xrr_rpc_world.cpp` → Lua `dispatch`),
  `QUEST_ACCEPT` including the `__dlg:` pseudo-ids of `xrr_dialog_delegate.run_on_host`,
  `MONEY_TRANSFER`, `PEER_NPC_KILLED` (sent from the peer's death callback,
  `sync/xrr_alife_send.cpp`, when a mirror dies on the peer by a path other than the peer's own
  hits, which mirrors do not take — a script `kill()`, a crow; the host can refuse: invulnerable,
  already dead), the save and load requests, map-mark add, teleport, time advance. The use-intent `resolve` poll (every
  0.5 s, 12 s timeout, `xrr_use_intent.script`) gives way to the result callback. Where the host
  decides later — the deferred box and trader replies, a creation it emits next tick — the token
  travels with the deferred work and the `RESULT` goes out when the decision is made, not inside
  the handler.
- **Upward facts**, unanswered: `PLAYER_STATE`, `PEER_NPC_HIT`, `PEER_GOODWILL`, `PEER_PROGRESS`,
  the blobs and ticks. They report player-owned or forwarded state; a result per hit would be
  bandwidth for nothing, and divergence on them is C4's job.

An intent is **pessimistic, without exception**: the peer applies the change when `RESULT` says
granted or when the host's fact lands, as a client-server game does. The current round trips are
judged fine in play, item ops included, so the item ops lose their optimistic local apply too and
the in-flight mark (`sync/xrr_possession.cpp`) becomes their pending entry; no request names a
rollback, because nothing is applied that could need one (semantics §4.3's rollback list is
void). The quest_task_sync gap "the peer still gives a task locally on its own accept" closes by
this rule.

Enforced by: the pending table (E3). Whether the token is a column or an opt-in is semantics §7 Q2.

Closes: every "refusal is silent on the peer" gap — save and load denials, use-intent pickups,
companion take, map-mark add, the gift to a host-as-giver, the take of an item with no client
object yet ([session_lifecycle.md](../../guides/session_lifecycle.md#known-gaps),
[peer_world_actions.md](../../guides/peer_world_actions.md#known-gaps),
[npc_mirror_sync.md](../../guides/npc_mirror_sync.md#known-gaps),
[item_sync.md](../../guides/item_sync.md#known-gaps), [coop_ui.md](../../guides/coop_ui.md#known-gaps));
the "drop whose transfer to the ground fails leaves an untracked copy" and the `ADD` / `REMOVE`
seams that exist only because the peer applied first ([item_sync.md](../../guides/item_sync.md#known-gaps)).
Does not close: Quick Release's own poll until it moves onto `xrr_use_intent.request`; the
local-kill window for a script `kill()` or a crow ([world_sync_creatures.md](../../guides/world_sync_creatures.md#known-gaps)),
where the peer's own death path still runs before the result — closing it means the peer's
`kill()` becomes a request too, which is A1's `kill_entity` row.

**A3 — Arming is session state, not a patch side effect.** `s_client_create_gate` is set by the
peer session's begin in C++ and cleared at its end; `XrrNet():SetClientCreateGate` and its caller in
`xrr_patch_client.apply()` are deleted. The gate's three tests (armed, peer session, chain window
closed) collapse to two.

Enforced by: the only writer is the session sequencer.

Closes: the window between session start and `apply()` in which a create lands; one of the
`XrrNet()` strays ([code_architecture.md](../../guides/code_architecture.md#known-gaps)).

**A4 — The Lua denylist is for what the engine cannot see, and each row says which.**
`xrr_patch_client.script` is one imperative `apply()` of about 70 replacements (NOP, constant
returns and wrappers) plus callback unregistrations; 85 `xrr_patch_*.script` files exist, 50 of
them in `mod_patches/`. Two kinds of row stay:

1. a *mute* of a Lua-only world simulation the engine never sees (`sim_board`, `smart_terrain`,
   warfare, `dynamic_news_manager`, `death_manager`, `treasure_manager`): an engine gate would fire
   thousands of refusals a second instead;
2. a *wrapper* that must run differently on a peer (`xr_combat_ignore.is_enemy`,
   `trade_manager.*`, `xr_effects.kill_actor`).

A row that only re-states an engine gate (`_G.alife_create`, `ph_item_box:spawn_items`) is deleted
in the commit that lands the gate. The row's comment names its kind.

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

- **C++.** The dispatch context (A6) holds the sender's avatar id (`dummies().avatar_id(netid)`)
  for the message being handled. The bridge gains `CObject* xrr_acting_player()`: that avatar while
  a context is open on the host, the host's actor otherwise, so a solo call site is unchanged.
  Sites that mean "who did this" read it: the hit draftsman where it is not already the avatar,
  and any site Stage 0 or a later gate finds reading `Actor()` for a peer's deed.
  (`PEER_NPC_KILLED` already resolves the avatar itself; Stage 0 deletes its
  `CurrentControlEntity` fallback, and A5 changes nothing there.) The recipient rule above is a
  rule about sites, not a second scope.
- **Lua.** Exactly three Lua entries run under `XrrPlayerIdentityCall` (`call_with_player_identity`,
  `xrr_patch_common.script`: swaps `db.actor`, `AC_ID`, `level.actor_moving_state` and `IsStalker`)
  of the sender's avatar, applied once at each entry, not per handler: `OnWorldUseIntent` →
  `dispatch` (today each verb handler calls `requester_avatar` by hand), the
  `_G.xrr_story_quest_handlers` entry for `__dlg:` ids (today `module[fn](db.actor, npc)` runs as
  the host's actor), `OnPeerQuicksaveRequest` (today the host's `on_before_save_input` chain reads
  the host's `db.actor`). Every other Lua callback a handler fires — `OnMoneyReceived`,
  `OnMoneyRefunded`, the news and task callbacks — runs unswapped, because it reports to this
  machine's player.

**Two uses of one identity primitive, named.** `XrrPlayerIdentityCall` already serves
[the Lua enemy filter](../../engine/npcs-against-players.md#the-lua-enemy-filter), where an NPC's perception of an
avatar runs vanilla's body under that avatar's identity. That is the *perceived player* ("whom is
this NPC judging"); A5 is the *acting player* ("who did this"). The acting identity comes from the
dispatch context; the perceived one from the NPC-side hook; a site asks the one that matches its
question. They nest innermost-wins and never need the other.

Enforced by: the dispatcher fills the context and the three Lua entries open the Lua identity, so a
handler cannot forget. A site that reads `db.actor` outside those entries gets the host's actor, as
today: the review hazard moves from "every handler" to "three entries".

Closes: the dialog delegate crediting the host; the DRX change-faction fee charged to the host
([quest_task_sync.md](../../guides/quest_task_sync.md#known-gaps)); "the host's save gate tests the
host's actor" ([session_lifecycle.md](../../guides/session_lifecycle.md#known-gaps)); the per-verb
`requester_avatar` calls.
Does not close: a peer-planted mine crediting the host — the mine's hit is re-issued by a host-side
hit callback long after any handler returned, so it needs the mine to carry its planter (an
object-level owner, the initiator latch's shape), not a scope; the literal-id and "any player"
sites (`fighting_with_actor_npcs`, Useful Idiots' host keys), which are perceived-player work and
belong to the parity designs.

**A6 — One dispatch context carries the sender; one apply-scope shape, per kind, marks a host
apply.** Two different questions, kept apart on purpose:

- **"Who sent the message I am inside?"** is asked by `sent_by` (E2), by `xrr_acting_player()`
  (A5) and today by about 24 handlers that each call `netid_by_conn(sender)` again.
  `dispatch_one` fills one `XrrDispatchContext` — the sender connection, its resolved netid, its
  avatar id — saved and restored around the handler (RAII, so a handler that dispatches another
  message inline, or the out-of-pump callers `replay_deferred_client_ready`,
  `replay_deferred_load_level`, `dispatch_pending_join` and the held actor-state replay in
  `set_game_loaded`, nest correctly). The per-handler resolutions are deleted.
- **"Is this write the host's apply, not a local one?"** is asked only by the engine-setter hooks
  of A1 (goodwill, NPC info) and by the echo guards. It is *not* ambient: a death callback or an
  `xr_logic` cascade fired from inside a handler is the peer's own script writing and must meet the
  gates. So it stays per kind, as today's `InfoPortionApplyScope`, `AchievementApplyScope`,
  `GoodwillApplyScope`, the two `s_applying` statics and `tl_in_remote_apply` are — but as one
  RAII depth-count template, `XrrApplyScope<Kind>`, opened by that kind's handler around exactly
  its own writes. Six hand-rolled shapes become one; their placement does not change.

**The host's fan-out of a forwarded write is the relay, never the write hook.** Class 3 works
today because the host's re-share runs *outside* the apply flag: `handle_info_portion_payload`
re-sends per name after its `InfoPortionApplyScope` block, and shared goodwill is re-shared by
`xrr_on_community_goodwill_written` firing on the host actor's write. Under E1 both are the row's
declared `HANDLER` relay — the host filters by `is_local` and excludes the originator for infos,
rewrites own → avatar and shared → its actor for goodwill — and the write hooks serve only writes
this machine makes on its own. This deletes two hand-rolled re-shares, which is semantics §2's
"routing undeclared" shape.

What stays: `XrrOwnGoodwillScope` (own vs shared, a Lua-driven choice) and the news suppress /
share pair (which news crosses), both re-entrant from Lua and different questions. The context
and the apply scopes are main-thread statics: the dispatcher runs only there
([networking.md](../../engine/networking.md)), and `tl_in_remote_apply`'s two readers in
`sync/xrr_pda_sync.cpp` are map-manager calls on that thread.

Enforced by: the dispatcher is the only writer of the context; the apply-scope template is the
only shape.

Closes: the two sources of the sender's identity (semantics §1) become one; the three echo-guard
idioms become one shape for the bool scopes.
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
a creation row waits as raw bytes (`ParkedEntry`, `PARK_MS` 10 s, `sync/xrr_creation_rows.cpp`)
and a fact about the object inside it finds nothing; and every resend diffs against the host's own
last-sent cache, so a peer-side divergence is never seen. The four rules below are the vanilla
split applied to the peer. The first two are already the model; the last two replace the scattered
parks and the caches' blind spot.

### 4.2 Rules

**C1 — One writer per kind, join and live.** Where the join snapshot and the live edge of a kind
serialize the same thing, they call one function.

| Kind | Today | Under C1 |
|---|---|---|
| Non-creature rows | The cut's `write_subtree` and the creation rows' `write_creation_subtree` (`sync/xrr_world_rows.cpp`) share the row format, but only `xrr_write_creation_rows` appends the flags tail (`xrr_creation_row_flags`: `XRR_ROW_FIXED`, `XRR_ROW_ATTACHED`) | the tail moves into the shared row writer, so the cut and `xrr_write_creature_rows`' children carry it; `read_rows` already replaces (`xrr_queue_client_flags` is set-and-clear) |
| Creatures | one entry builder for the join bulk and the online edge (`xrr_write_creature_online_entry`, `sync/xrr_online_bulk.cpp`): the creature's rows, then the live-state tail (`PendingMirrorSpawn::write_tail`) | unchanged; its children gain the flags tail with the row above |
| Players | the `PLAYER_STATE` join seed and the heartbeat share the full mask | unchanged |
| Snapshot domains (tasks, stash spots, role and sterrain spots, map marks, companion infos, relations, encyclopedia, info portions, essential pstor) | each has a join writer — the `XrrJoinSync::*` emitters run by `sync_join_all` after `CLIENT_READY`, and `xrr_send_actor_snapshot` sent with `WORLD_CREATE` (`net/xrr_net_send_level.cpp`) — and separate delta writers | one explicit `xrr_snapshot_emit(peer)` lists exactly the digest domains' writers (C4) and is what the join calls for them. Deltas stay deltas, with the rule that a delta's apply function is the snapshot entry's apply function, so a rebuild cannot land differently from the live stream |

Enforced by: one function per row in the table above; the netproto-reviewer pair check.

Closes: a torch lit before a join staying off for the joiner
([world_sync_creatures.md](../../guides/world_sync_creatures.md#known-gaps)); a `fix()` pin not in
the cut ([world_sync_objects.md](../../guides/world_sync_objects.md#known-gaps)); the CSE-blob
design's divergence table.

**C2 — A snapshot reconciles its scope to the host's set.** A snapshot's scope is the host-owned
subset of its domain on the peer (A1's class, which is what keeps the peer's own entries out).
The receiver makes its scope equal to the snapshot: entries absent from it go, entries missing
arrive, entries already equal are not touched. Not touching equal entries is what makes a
mid-session rebuild (C4) invisible — a map spot or a task that already matches is never removed
and re-added, so nothing blinks — and makes the apply idempotent. The join keeps its news as
today (the task and achievement lines a joiner gets); a rebuild the peer asked for runs under
news suppression, opened by the peer around the snapshots that answer its `RESYNC`, because a
rebuild must not be visible. Already a full-set apply today, though by clear-and-rebuild: map marks
(`CMapMarkManager::apply_snapshot`), companion infos (`XrrNpcInfoSync` `kClearAll`), the RF bulk
(`on_rf_bind`); already a reconcile: the community matrix (writes changed cells only), the mdata
join push (every manifest key, absent ones included). Add-only today, to change:

- **Tasks.** `OnJoinTask` (`xrr_net_client.script`) adds a missing task and overwrites stage and
  giver of an existing one; no task is removed for being absent. The bulk gains a terminal step:
  a host-owned task absent from the bulk is closed with the host's verdict. `xrr_local_tasks` are
  out of scope.
- **Stash spots.** `apply_add` (`sync/xrr_pda_stash.cpp`) applies when the anchor is held and
  parks otherwise; the bulk gains the removal half: a host-authored spot absent from it goes
  (`stash_clear` exists for the session path and is the whole-set case).
- **Role and sterrain spots.** `apply_add_local` (`sync/xrr_pda_role.cpp`, `sync/xrr_pda_sterrain.cpp`)
  is add-only; the same removal half.
- **Info portions and encyclopedia** stay monotone: a give cascade and an unlock converge by
  nature, and `INFO_PORTION_DISABLE` is the removal path. A stale info the host no longer holds is
  C4's case.

Enforced by: the receiver's shape — a snapshot handler computes the set difference and applies it,
under its kind's apply scope (A6); the `RESYNC` path on the peer wraps the answering snapshots in
news suppression.

Closes: a stash mark surviving the host's load of an older save
([coop_ui.md](../../guides/coop_ui.md#known-gaps)); a task completion or `FORCED_TASK` missed while
the peer was away ([quest_task_sync.md](../../guides/quest_task_sync.md#known-gaps)); the companion
snapshot's clear-all not stripping flags on a mirror that stays online
([npc_mirror_sync.md](../../guides/npc_mirror_sync.md#known-gaps)), once the clear covers applied
flags.
Does not close: anything the host never sends (the entity-world channel gaps: debris, split copies,
a phantom item in a box).

**C3 — A fact writes the record; the client object is a view built from the record at online; a
fact for a record still in transit waits with that record's row.** The row is the record in
transit, and the engine decides when it can be registered. A creation row waits today for five
engine reasons (`apply_entry` / `peer_tick`, `sync/xrr_creation_rows.cpp`): no a-life or
precache frame (`world_ready`), the post-load settle for a non-item root (`Apply::Settle`), an id
whose old tenant is still being destroyed (`XrrIdClaim::Wait` on `xrr_client_slots_clear`), a
parent that is online and needs the one-packet `spawn_online`, and a parked parent. Creature rows
wait the same way (`MirrorClaim::Retry`, `mirror/xrr_mirror_spawn.cpp`). None of these is stream
order, and none can be skipped. So:

- **One park, owned by the row.** A fact whose record is not registered and whose row is parked
  attaches to that row's `ParkedEntry` and is applied to the record the moment the row lands,
  before the online. A fact whose record is not registered and has no parked row is dropped with
  the log line it has today: that is a channel gap (the host never announced it), not a timing
  one. The park has the row's own clock and no other; the deadlines doc's "classify the three
  parks" is answered by this one shape. The `s_client_flags`, zone-state `s_pending`, stash
  `s_parked_adds` and role `s_pending` queues are all facts for a record in transit and fold into
  it; the stash and role "anchor held" test is `alife_object(id)`, so once the row lands they
  apply at once.
- **Every fact writes the record, and the object if it is online.** `ITEM_STATE`, `SE_DATA`,
  `ZONE_STATE`, `LOGIC_SECTION`, the row flags: each names the record field it writes, and the
  online path reads it, so a fact applied while the copy is offline is exactly as applied as one
  that found the object. Today the record half is partial — "state for an item whose client
  object is still spawning writes only the CSE side; client-only fields (remaining uses, GL rounds)
  are lost" ([world_sync_objects.md](../../guides/world_sync_objects.md#known-gaps)) — so those two
  fields are the test case. A fact kind with no record field is the stage's finding to fix in the
  serializer, not a reason for a second park.
- **Creature overlay state is sent at the online edge, not parked.** What a mirror must show that
  is not record state is live state, and the online entry already carries the weapon, slot and
  body states; the script clip and the actor's goodwill toward the mirror join that envelope (a
  bump), so `m_script_anims` and `m_actor_goodwill` go. `m_npc_torches` goes because the bulk
  restates `AI_TORCH` on every change and on a new peer. **`m_weapons` stays**: the NPC bulk sends
  `AI_WEAPON_STATE` on change only (`compute_delta_mask`, `ai/xrr_ai_broadcast.cpp`), and the latch
  exists because the weapon *item* may still be spawning or GE_DESTROY-pending — an object
  dependency the engine's own slot-activation order has too. It is the mirror's park on its own
  item, and it keeps its release edge.
- **A fact addressed to an avatar that is not there drops**, as an unreliable packet would:
  `WPN_STATE_EDGE`, `ACTOR_SHOTS`, `PEER_ANIM` before the avatar spawns. The join seed's
  `PLAYER_STATE` carries the weapon state the first of these would have set.

What stays, and why: the host's retry queues for its own emit (`s_pending_creations`, the deferred
box and trader replies) have an owner that re-emits; the materialize retry re-queues from PeerDb
(the deadlines doc's row); the grenade's phase-2 relay entry is a host-side rendezvous between two
messages, bounded as that doc says; the dispatcher's own holds (`m_deferred`, the deferred
`LOAD_LEVEL` and `CLIENT_READY`) are a known gap of their own
([code_architecture.md](../../guides/code_architecture.md#known-gaps)) and are untouched here.

Enforced by: a fact handler has two paths, the record or the row's entry, and no third.

Closes: item state before its row lands and the `ATTACHED` prop lost with it, "a ground
`ITEM_SPAWN` whose claim must wait is dropped", "state for an item whose client object is still
spawning" ([world_sync_objects.md](../../guides/world_sync_objects.md#known-gaps)); the role icon
lost across a stall frame and the three parks the deadlines doc asks to classify
([xrr_deferred_queue_deadlines.md](../ids/xrr_deferred_queue_deadlines.md)); two of the four
`MirrorRegistry` desired-state seams.
Does not close: the dispatcher holds; a fact whose record the host never announced; the wanted
weapon's wait on its item.

**C4 — Repair is a rebuild of the snapshot domains.** Every host → peer resend diffs against the
host's own last-sent cache (`xrr_world_mdata_tick`'s `s_cache`, the NPC bulk's `m_peer_sent`,
`s_art_sent`, the vehicle `last_sent_*`). Those caches stay: they are change detection for deltas
and correct for that. The domains stay event-synced as they are; the digest is only a *detector*
for the divergence those events cannot see (a lost edge, a peer-side write, a bug), and in a
healthy session every period compares equal and nothing but the four-byte digest crosses. The
rebuild is the rare repair, not a periodic resend:

- **Host.** Every N s, to each Ready peer, `WORLD_DIGEST` (`u32 digest`): one `u32` over every
  host-owned snapshot domain, walked by the same functions `xrr_snapshot_emit` walks (C1).
  **Reliable**, so it is ordered after every delta the host sent before it and compares against
  exactly the state the peer should have applied; unreliable, it could overtake a delta and
  mismatch on ordinary churn. Four bytes per N s.
- **Peer.** The same digest over its own copy of the same scope — one function in a shared TU both
  ends call, so the two agree by construction, as the row format does. Two consecutive mismatches
  send `RESYNC`. On mismatch the peer logs its per-domain sub-digests, so the log says which
  domain drifted without the wire carrying domain ids.
- **Host, on `RESYNC`.** It runs `xrr_snapshot_emit(peer)` again. That list is explicit and is
  only the digest domains: not `sync_join_all` (which marks the peer ready once, guarded by
  its stage, and ends with `JOIN_PRE_COMPLETE`), not the cut, not the creature online bulk,
  not the clock, emission or torrid-zone emitters. The peer applies each snapshot with C2's
  reconcile, under news suppression. Both ends log one line.
- **Scope.** The digest covers A1's host-owned class and nothing else: `xrr_local_tasks`, `ui_`
  infos, local marks, per-player pstor keys are out, or every digest mismatches. **Not covered:** the
  entity world — its convergence is the claim rules, the row park (C3), the frame epoch and the
  section crc (E5) — and the self-superseding streams (NPC bulk, `PLAYER_STATE`, physics).
- **Cost.** One walk of the snapshot domains per N s on the host, which is the join's own walk.
  Where the host's copy is Lua (tasks in `task_manager`, pstor in `db.storage`), the walk is
  `lua_next` over the existing table hashing scalars into the running `u32`: no table, string or
  closure is created, which is what the no-extra-Lua-garbage rule measures. A rebuild is the
  snapshot domains alone — tens of KB on vanilla ([xrr_packed_reliable.md](xrr_packed_reliable.md)'s
  table) — and happens almost never.

Enforced by: `xrr_snapshot_emit` is one list; a domain in it is digested, a domain not in it is
not rebuilt, and the join calls the same list.

Closes: "a pstor key the host holds but the peer failed to apply is missing from the peer's
baseline" ([session_lifecycle.md](../../guides/session_lifecycle.md#known-gaps)); the peer-side
community-matrix drift; the toggler churn once A1 moves those names to `is_local` (until then the
info domain is out of the digest, or it would flip); every stale task, spot or info a bug leaves
behind.
Does not close: the entity world and the streams, by scope.

### 4.3 Awaits and retries: the inventory

Every queue, park, deferral and retry in `src/xrGame/xrRazom/` that waits for something, and
what the model does with it. "Clock" is today's bound; "not read" means the entry was found by
name and its expiry not traced. Transport-side queues in `net/xrr_link.cpp` (accepts, disconnects,
the parked lost connection) are the socket thread's handoff, not state, and are not listed.

**Folded into the row's park (C3, stage 11).** Each waits for a record that is in transit; the
fact attaches to the row's `ParkedEntry` and applies when the row lands.

| Queue | Where | Waits for | Clock |
|---|---|---|---|
| `s_parked` (creation rows) | `xrr::creationrows::peer_tick`, `sync/xrr_creation_rows.cpp` | the five engine reasons of C3 | `PARK_MS` 10 s → the row's own wait, no deadline; becomes *the* park |
| `s_parked` (squad rows) | `xrr::squadrows::peer_tick`, `sync/xrr_squad_rows.cpp` | the same | `PARK_ESCAPE_MS` 5 s → the same |
| `m_pending_spawns` (mirror claim retry) | `MirrorRegistry::drain_pending_mirror_spawns`, `mirror/xrr_mirror_spawn.cpp` | the id's old tenant (`MirrorClaim::Retry`) | `MIRROR_CLAIM_RETRY_MS` 5 s → the creature row's own wait |
| `s_client_flags` | `sync/xrr_item_facts_peer.cpp` | the item's online | 600 online frames → attaches to the row, applies to the record |
| `s_pending` (zone state) | `XrrZoneStateSync::apply_pending`, `sync/xrr_zone_state_sync.cpp` | the zone's spawn | edge-cleared → the same |
| `s_parked_adds` (stash spots) | `sync/xrr_pda_stash.cpp` | `alife_object(anchor)` | none → the record exists when the row lands |
| `s_pending` (role spots) | `sync/xrr_pda_role.cpp` | the mirror's record | `PENDING_ROLE_TTL_MS` 30 s, retried at 1 s → the same |
| `s_pending_parented` | `sync/xrr_item_facts_peer.cpp` | the parent's record | 3600 frames → a child of a parked parent attaches to that parent's row (already one of the five reasons) |
| `s_pending_moves` | `sync/xrr_item_facts_peer.cpp` | the item's or the new parent's record | 120 frames, extended on retry → the same |
| `s_pending_fixups` | `sync/xrr_item_facts_peer.cpp` | the client object, for placement | 60 frames → a record field read at online (stage 12's inventory) |
| `s_pending_props` | `xrr_tick_pending_item_props`, `sync/xrr_container_sync.cpp` | the holder's online | per entry, up to 120 s → written to the record now |
| `s_pending_mutations` | `sync/xrr_world_seed.cpp` | `xrr_se_data_ready` | 3000 frames after ready → the record (the seed's load is the row landing) |
| `s_pending_explosions` | `sync/xrr_destroyable_sync.cpp` | the destroyable's client object | 600 frames → an edge for an object in transit attaches to its row; for an offline copy it writes the record's destroyed state |
| `s_pending_fixups` (world objects) | `sync/xrr_world_objects.cpp` | not read | not read → stage 12 classifies |
| `m_script_anims`, `m_actor_goodwill`, `m_npc_torches` | `MirrorRegistry`, replayed in `on_mirror_net_spawn` | the mirror's online | edge-cleared → the online entry carries the clip and goodwill; torches ride `AI_TORCH` |

**Stays as the mirror's wait on its own item (C3).**

| Queue | Where | Waits for | Clock |
|---|---|---|---|
| `m_weapons` / `m_pending_weapon_changes` | `MirrorRegistry`, `mirror/xrr_mirror_weapon.cpp` | the weapon item's spawn or its pending GE_DESTROY | none; `cancel_pending_arm` on release → unchanged |
| `m_pending_slot_activations` | `mirror/xrr_mirror_registry.cpp` | the same item | `ACTIVATE_TIMEOUT_MS` 6 s → bounded by the item's release edge instead of the clock |
| `m_pending_setups` | `MirrorRegistry` | the mirror's online | not read → it is the online step itself |

**Replaced by the pending-request table (E3, stage 14).** Each is a peer waiting for the host's
answer with its own timeout.

| Wait | Where | Today | Under E3 |
|---|---|---|---|
| the use-intent `resolve` poll | `xrr_use_intent.request`, `xrr_use_intent.script` | 0.5 s poll, 12 s timeout | `RESULT` callback |
| the possession in-flight mark | `XRR_INTENT_INFLIGHT_TTL_MS`, `sync/xrr_possession.cpp` | 5 s TTL | the table's per-type timeout (semantics §4.3) |
| the NPC lock pending claim | `sync/xrr_npc_lock*.cpp` | not read | a request row with a token |
| `s_pending_parts_resync` | `net/xrr_item_intent_send.cpp` | `ready_at_ms` | not read → stage 14 classifies |

**Stays, with its owner (host emit retries, deferred host decisions).** The sender owns the retry
and re-emits; under A2 a deferred decision carries the request's token.

| Queue | Where | Waits for | Clock |
|---|---|---|---|
| `s_pending_creations` | `xrr_item_facts_host_tick`, `sync/xrr_item_facts_host.cpp` | the host's own entity | 120 frames → unchanged |
| `s_pending_rejects` | `sync/xrr_item_facts_host.cpp` | one frame | 1 frame → unchanged |
| `s_deferred_box_sends`, `s_deferred_trader_ready` | `sync/xrr_container_sync.cpp` | the host's restock | 1000 ms / 3000 ms → unchanged, carrying the token |
| `s_pending_materialize` | `xrr_tick_possession`, `sync/xrr_possession.cpp` | the avatar's materialise | no deadline; ends when the avatar is released or the level is torn down, and the next `CLIENT_READY` re-queues ([xrr_deferred_queue_deadlines.md](../ids/xrr_deferred_queue_deadlines.md)) |
| `m_pending_grenades` phase 2 | `MirrorRegistry::drain_pending_grenades`; the host's pre-filled relay entry in `net/xrr_rpc_player_sync.cpp` | the thrower's activation | 500 ms → a few seconds or frames, per that doc |
| `s_pending_settles`, `s_pending_avatar_drops` | `sync/xrr_possession.cpp` | the next frame's possession step | frame-stamped → unchanged |
| `s_window_creates` | `sync/xrr_container_intent.cpp` | the chain-window create's client object | 120 frames → unchanged (the peer's own leased create) |
| `s_pending_take_batches` | `sync/xrr_container_intent.cpp` | the next poll | per frame → not a wait, a batch |
| `s_pending_upsert` / `s_pending_remove` (MCM) | `sync/xrr_mcm_sync.cpp` | the next flush | batch → unchanged |
| `m_pending_shots` / `m_pending_actor_shots` | `XrrNetManager` | the tick's flush | per tick → accumulators, unchanged |
| `s_pending_news`, `m_pending_join_notices`, `s_pending_refresh` | `net/xrr_rpc_world.cpp`, `XrrNetManager`, `sync/xrr_container_sync.cpp` | the game being live, or a UI refresh | not read → UI, unchanged |
| `m_pending_restore`, `m_deferred_equipped` | `XrrNetManager`, player sync | the join's gear restore | join flow → unchanged |
| `s_pending_trade_npc` | `sync/xrr_trade_sync.cpp` | not read | not read → unchanged |

**Stays as the dispatcher's own holds (a known gap, untouched here).**

| Hold | Where | Under the model |
|---|---|---|
| `m_deferred` (the budgeted backlog) | `XrrRpcDispatcher::dispatch_pending` | unchanged; the watermark it is filtered by becomes the frame epoch (E5) |
| the deferred `LOAD_LEVEL`, the actor-state hold | `XrrWorldEntry` | unchanged |
| the deferred `CLIENT_READY` | `XrrHostTransition` | unchanged |
| `requeue_superseded_boot`, `purge_type(PEER_LEVEL_REQUEST)` | `XrrNetManager` | unchanged: boot-flow edits, not waits |

Count: of about 30 state queues, 16 fold into the row's park, 3 are the mirror's own item wait, 4
become pending requests, and the rest keep an owner that re-emits or are the dispatcher's. What is
left with a wall clock after the model is the host's own retries and the two rows the deadlines
doc already covers.

## 5. How the existing designs fit

| Design | Place in the model | Conflict |
|---|---|---|
| [xrr_declared_message_semantics.md](xrr_declared_message_semantics.md) | E1–E6 and Stage 0 | two amendments (§2): its §4.1 keeps the routing primitives and checks them against `rel` — here three sends read `rel` from the row; its §4.5 echoes the epoch in two messages — here the epoch is a per-peer frame field with a `WORLD` / `LEVEL` / `NONE` column. Its §6 ("direction only") is replaced by §3–§4, and its F3 line "one per-id park, invalidated on release" by C3's row-owned park |
| [xrr_packed_reliable.md](xrr_packed_reliable.md) | an envelope wrapper under E1 (`dir=ANY, relay=NONE, rel=REL`); on hold until a GAMMA join is measured | none; §2 states why every addition here keeps it buildable |
| [xrr_gns_lane_separation.md](xrr_gns_lane_separation.md) | a `lane` column under E1, if its trigger fires | it breaks "one ordered stream" ([world_sync_overview.md](../../guides/world_sync_overview.md#rules-every-path-follows)), which C3 and the reliable digest lean on. Its own §4 names the ordering audit as the cost; E1's classification pass is that audit's first half |
| [xrr_script_fingerprint.md](xrr_script_fingerprint.md) | the handshake, beside the table fingerprint | none |
| [xrr_deferred_queue_deadlines.md](../ids/xrr_deferred_queue_deadlines.md) | C3 answers its "classify the three parks": one park, the row's. Its materialize and grenade rows stay as written | none |
| NPC-player parity (built: [NPCs against players](../../engine/npcs-against-players.md#npcs-against-players)) | the *perceived player* use of the identity primitive (A5) | the two uses share `XrrPlayerIdentityCall`; A5 names them so a site picks the right one |
| [xrr_host_authoritative_ph_logic.md](../world/xrr_host_authoritative_ph_logic.md) | A1 applied to physics-object logic: a Lua-only simulation of host-owned state on the peer (A4 kind 1) replaced by a host fact. Psy phantoms were the same case and are built: the peer reads the host monster's current enemy ([world_sync_creatures.md](../../guides/world_sync_creatures.md#records-not-rows)) | none |

## 6. Migration

Every commit is a hard cut-over that deletes what it replaces, with an in-game gate: host + 1 peer,
"3p" where relay or attribution is in play — a 3p gate is a scripted run of three instances on one
machine (`test.ps1`, `tools/xrr_test/`), not a tester session. The work is eight **tracks**. A
track is one idea landed in order; inside it, "per kind" or "per domain" means one gated commit
each, in the stated order. Tracks depend only where the graph says, so after the envelope lands,
four of them can run side by side. Twelve steps have a player-visible gate; the rest are the
refactors that make those steps one-line changes, and each is listed under the step that needs it.

Order of value, from what has been seen in play: the one divergence observed is a mirror's
position and animation stalling after a load, which is track D (the record and the online entry),
so D goes first — it depends on nothing. The silent refusals E answers and the stale snapshots F
repairs have not been seen in play, so E and F follow C and H, which close the write and identity
classes that produce divergence in the first place.

```mermaid
flowchart LR
    A[A  Stage 0 fixes]
    B[B  Envelope and sender]
    C[C  Authority]
    D[D  Rows and records]
    E[E  Requests]
    F[F  Snapshot domains]
    G[G  Delivery]
    H[H  World identity]
    A --> B
    B --> C
    B --> E
    B --> H
    B --> G
    E --> F
    C --> F
    H --> F
    D --> F
```

**A — Stage 0 fixes.** Semantics §3, as written. Gate: peer death seen by a second peer (3p); a
peer kill with no avatar credits nobody. Wire: none.

**B — Envelope and sender.** Two commits.
1. E1's columns (`dir`, `relay`, `rel`, `epoch`), the direction gate and the `RAW_*` relays in the
   dispatcher. Gate: a session with the `dir` drop line silent; RPC-out per type unchanged from a
   baseline. Wire: fingerprint only.
2. `XrrDispatchContext` filled in `dispatch_one` (RAII); the 24 per-handler `netid_by_conn`
   resolutions and the four `sent_by` calls read it; `xrr_acting_player()` over it, the C++ credit
   sites, then the three Lua identity entries (A5, A6). Needs A. Gate: every `sent_by` verdict
   unchanged from a baseline; 3p: peer B's use-intent on an NPC credits B, not A or the host; a
   `__dlg:` quest effect lands on B's avatar; B saves in a campfire world with the host away; a
   transfer to the host still credits the host. Wire: none.

`PACKED` enters wherever the GAMMA join measurement says, after B.

**C — Authority.** Needs B. Four steps.
1. Arm the create gate from the session begin; `SetClientCreateGate` deleted (A3). Gate: a
   peer-console `alife():create` before any patch runs is refused.
2. The script gates, one kind per commit: `kill_entity` + `set_switch_*`, the `save_var` wrapper,
   the `se_save_var` refusal (A1). Each commit deletes the `xrr_patch_client` rows it makes
   redundant (A4). Gate per kind: the peer-console write is refused with its log line; the host's
   same write lands on the host and reaches the peer; a death callback's loot spawn on a peer is
   still refused. The first commit also lands the drift injector behind `#ifdef DEBUG`, which F
   needs.
3. The apply-scope template, one family per commit (info, achievement, se data, NPC info, PDA,
   goodwill), and in the info and goodwill commits their fan-out becomes the row's `HANDLER` relay
   with the hand-rolled re-share deleted (A6). Gate per family: a host-applied value is not echoed
   back; 3p for info and goodwill: a peer's shared goodwill and info still reach the other peer,
   the originator excluded for infos, `is_local` names not crossing.
4. The setter gates: the pre-write goodwill refusal (community, then personal), NPC infos with the
   replicated set widened (A1). Needs 3. Gate as in 2.

**D — Rows and records.** No dependency. Three steps; creatures already come online from their rows.
1. The flags tail into the shared row writer (C1). Gate: a torch lit before the join is lit for
   the joiner; a `fix()` pin holds after a join. Wire: bump (rows).
2. The row's park: facts for a record in transit attach to its `ParkedEntry`; the client-flags,
   zone-state, stash and role parks folded in (C3). Gate: "state before its row lands" reproduced
   before, gone after; a stash spot whose object is offline on the peer appears at once; an id
   recycled while its old tenant's GE_DESTROY is pending still lands its facts; the stall-frame
   loss of the deadlines doc reproduced, gone.
3. Each fact kind writes its record, one kind per commit (`ITEM_STATE` first, with remaining uses
   and GL rounds as the test); then the clip and goodwill onto the online entry and the three
   mirror maps deleted (C3). Wire: bump where a field is added. Gate per kind: a fact applied to an
   offline copy is identical after the copy's online; a mirror that re-onlines after a stall shows
   its clip and the actor's goodwill with the maps gone.

**E — Requests.** Needs B. One step, in the semantics doc's migration order: `RESULT`, the pending
table, then each request pessimistic with its deferred host replies carrying the token, the item
ops' local apply removed last with use-intent's poll (E3, A2). Wire: bump. Gate per request:
refused on purpose, the message shows and nothing local changed; a deferred trader reply still
answers; an item drop lands on the ground only with the host's fact; 3p: two peers' concurrent
requests of one type each resolve to their own requester.

**F — Snapshot domains.** Needs C (the classifiers and the injector), E (the task accept becomes an
intent), H.1 (the epoch) and D.2 (the stash and role parks are gone). Two steps.
1. Per domain, one commit: its writer joins `xrr_snapshot_emit(peer)`, its delta apply becomes the
   snapshot entry apply, its receiver reconciles to the set (C1, C2). Order: tasks,
   stash spots, role and sterrain spots, then the domains that already replace. Gate per domain: a
   join and the same state reached by deltas produce identical peer state (one scripted test); the
   host loads an older save on another level and the peer's stash spot goes; a task completed while
   the peer was away is closed on rejoin; a re-sent snapshot raises no news.
2. `WORLD_DIGEST` + `RESYNC` over the domains converted so far; a later domain joins the digest in
   its own commit (C4). Wire: two rows. Gate: a drift injected with the debug injector is logged
   with its domain, the rebuild lands silently, the digests agree; 3p: only the drifted peer rebuilds.

**G — Delivery.** Needs B. One step, one stream per commit (E4, semantics stage 2), and the three
sends that read `rel` from the row land with it, since E4 already touches every send site for the
`bool` return. Wire: bump per stream. Gate per stream: the gap it closes, reproduced before and
after; RPC-out per type and reliability otherwise unchanged.

**H — World identity.** Needs B. Three steps.
1. The per-peer frame epoch on every message, dropped in `dispatch_one`; the watermark,
   `is_world_family`, the pending table's `LOAD_LEVEL` clear and the report discard (where §8 says
   so) deleted (E5). Wire: bump. Gate: a same-level save load during a peer's `PEER_LIVE` no longer
   re-marks it live; a cross-level transition still delivers `WORLD` facts sent before it and drops
   `LEVEL` ones; a `RESULT` from the old world is dropped; a peer held on the faction screen across
   a host save load still joins; the `CLIENT_READY` redirect still works.
2. The section crc on bare-id facts (E5, semantics stage 4). Wire: bump. Gate: a recycled-id drop.
3. The relay frame (E6, semantics stage 5). Wire: bump. Gate: 3p lag readout.

What was cut from the first draft of this table, and why: the three sends as a step of their own
(no step depended on it; G touches the same sites), the dispatch context apart from the acting
player (its only reason), the apply-scope template apart from the relays it makes declarable (the
same two families), the create-gate arming as a stage (one commit of C), and C1 and C2 as separate
passes over the same domains (one commit per domain does both).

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
  five engine reasons (C3), none of which stream order removes; the claim wait on an old tenant's
  GE_DESTROY alone makes it impossible.
- **Per-domain digests with a per-domain resync.** A domain id on the wire, a rotation and a
  resync writer per domain to optimise the size of an event that almost never happens; the log
  carries the domain instead.
- **An unreliable digest.** Four bytes saved per N s, for false mismatches whenever the digest
  overtakes a delta.
- **Re-running the whole join step as the rebuild.** `sync_join_all` is not repeatable (the
  ready-stage guard, `JOIN_PRE_COMPLETE`, the clock and emission emitters); the rebuild is an
  explicit list.
- **An ambient "host apply" flag read by every gate.** This doc's first A6. A handler's apply fires
  the peer's own callbacks (death loot, info cascades, task callbacks), and an ambient flag would
  let them past every script gate; today's narrow per-domain scopes are narrow for that reason.
- **One RAII apply-scope template per kind** is what A6 keeps; the rejected variant is leaving the
  six hand-rolled shapes as they are.
- **`reach` as a row column.** Reach is per object (`item_state_reach`), and `XrrReach` is already
  the send argument.
- **A global epoch.** `LOAD_LEVEL` is per peer, and a peer can be redirected or held alone; a
  global counter would drop a held peer's valid messages.
- **An allowlist of Lua paths instead of engine gates by kind.** GAMMA runs about 577 mods; a list
  of what may run cannot be enumerated, and a list of what may not is the denylist F2 is leaving.
- **Gating inside `CALifeSimulator` / `RELATION_REGISTRY` methods instead of the luabind thunks and
  pre-write hooks.** The engine's own callers (the switch manager, the goodwill cascade in
  `relation_registry_actions.cpp`) are the peer's copy doing its job.
- **A host-side per-peer "applied set"** to know what each peer holds. It cannot see a divergence
  the peer's own code caused, which is the class A1 is closing.
- **Full-state periodic resend instead of a digest.** Bandwidth every period, and a resend that
  merges never removes.
- **Optimistic intents, each with a rollback.** A second code path per request type, for a round
  trip that is not felt in play, item handling included. The semantics doc's rollback list for
  `QUEST_ACCEPT`, `MINE_PLANT`, `STASH_DEPLOY`, `PUT`, `SELL`, `DROP` is void under A2.
- **Clear-and-rebuild as the snapshot apply.** Correct at join, visible mid-session: a rebuild
  would blink every spot and task. A reconcile touches only what differs.
- **The acting player as a Lua global the C++ context sets** (or the reverse). A DLL → Lua → DLL
  round trip ([code_architecture.md, The Lua side](../../guides/code_architecture.md#the-lua-side)).
- **One identity scope for both the acting and the perceived player.** They answer different
  questions at the same site.
- **A registration map or a handler interface for the envelope; a runtime flag for any migration.**
  Both refused in [code_architecture.md](../../guides/code_architecture.md#decisions-that-stand).
- **GNS lanes now.** No new head-of-line stall has been seen, and C3 and the reliable digest make
  the one ordered stream more load-bearing, not less.
- **A per-id generation counter.** Deferred in semantics §4.5; the section crc covers every known
  recycle.
- **Digesting the entity world.** A per-period walk of the a-life registry on both ends, for
  divergences the claim rules, the row park and E5 already cover.

## 8. Open questions

1. **The derived info-portion togglers.** A1 wants them in `is_local` by a rule (a prefix, a
   registration from the mod patch), not by name; which rule is not decided, and until it is, the
   info domain stays out of the digest.
2. **Non-`npcx_` NPC infos.** Widen the replicated set with the gate, or record them as peer-local
   by omission (A1). Which peer-run dialogs read them decides it.
3. **The task bulk's terminal step.** Closing an absent task needs the host's verdict (completed,
   failed, reversed); whether the bulk carries it per absent id or the peer asks is open.
4. **Record fields for facts that have none.** C3 says a fact kind without a record field is fixed
   in the serializer; which kinds those are is stage 12's inventory, and whether a `client_data`
   write from the peer side is safe for every class (it is `net_Save` output) is read before that
   stage.
5. **The report discard.** `begin_report_discard` / `client_ready_passes_discard` ignore a peer's
   reports between a host transition and its `CLIENT_READY`. Whether every such report is a
   `LEVEL`-epoch row (then the frame epoch replaces the discard) or some are `NONE` (then it stays)
   is stage 16's inventory.
6. **The digest period N, and its reach.** Whether World-reach peers (holding a row-built world,
   not yet ready) get `WORLD_DIGEST` is open; a level transition already re-sends the task bulk,
   which under C4 could become the same rebuild.
7. **The pstor and se-data gates are Lua.** They are the one A1 rule the engine cannot enforce; if a
   mod reaches the tables past the wrapper, nothing refuses it. Acceptable, stated.
8. **Semantics §7's unreported audit findings** stay open and precede stage 1.

## 9. The resulting system in diagrams

The target system after every stage of §6, in Mermaid. Names are the doc's; the ones that exist
today are the dispatcher, the gates, the classifiers, the records and the snapshot emitters, and
the rest is proposed. Each diagram names the rules it draws.

### 9.1 Structure (E1, E2, A1, A5, A6, C1–C4)

```mermaid
classDiagram
    direction LR

    class MsgTableRow {
        <<xrr_msg_table.h>>
        name
        jf
        dir  UP / DOWN / ANY
        relay  NONE / RAW / HANDLER
        rel  REL / UNREL / BOTH
        epoch  WORLD / LEVEL / NONE
    }
    class XrrRpcDispatcher {
        enqueue()  first reader of the type byte
        dispatch_pending()
        dispatch_one()  epoch drop, fills the context
        dispatch_typed()  dir gate, sent_by, RAW relay
    }
    class XrrDispatchContext {
        <<one, main thread, RAII nesting>>
        sender_conn
        sender_netid
        avatar_id
        xrr_acting_player()
    }
    class XrrApplyScope~Kind~ {
        <<depth count, per kind>>
        opened by that kind's handler
        read by its setter hook and echo guard
    }
    class Sends {
        send_down(type, payload, reach)
        send_to(peer, type, payload)
        send_up(type, payload)
        rel from the row
    }
    class PendingRequests {
        <<peer, E3>>
        key (request_type, token)
        timeout per type
        apply on granted
    }
    class EngineGates {
        <<xrr_engine_bridge.h, A1>>
        script entry: create, release, kill_entity, set_switch, health, ammo
        setter hook: goodwill, NPC info
    }
    class Classifiers {
        host_owns()
        is_own_actor_or_item()
        infofilter is_local()
        pstor essentials
        OwnGoodwillScope
    }
    class LuaGates {
        <<A1, Lua-only state>>
        save_var wrapper
        se_save_var wrapper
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
    class SnapshotEmit {
        <<xrr_snapshot_emit, C1 / C4>>
        the digest domains' writers
        run at join and on RESYNC
    }
    class SnapshotReceiver {
        <<per domain, C2>>
        reconcile the scope to the set
        apply_entry()  shared with deltas
    }
    class Digest {
        <<C4, reliable>>
        host  WORLD_DIGEST every N s
        peer  compare, RESYNC
    }

    MsgTableRow <.. XrrRpcDispatcher : reads columns
    MsgTableRow <.. Sends : reads rel
    XrrRpcDispatcher --> XrrDispatchContext : fills per handler
    XrrRpcDispatcher --> Sends : RAW relay, RESULT
    XrrRpcDispatcher ..> LuaIdentityEntries : fires under identity
    XrrRpcDispatcher ..> Record : facts and rows
    XrrRpcDispatcher ..> ParkedRow : row that must wait, facts for it
    ParkedRow --> Record : lands
    XrrRpcDispatcher ..> SnapshotReceiver : DOWN snapshot
    XrrRpcDispatcher ..> PendingRequests : RESULT
    Record --> ClientObject : net_Spawn at online
    EngineGates --> Classifiers : asks
    LuaGates --> Classifiers : asks via one bind
    EngineGates ..> XrrApplyScope~Kind~ : setter hooks pass while open
    SnapshotReceiver --> XrrApplyScope~Kind~ : opens its kind
    Digest --> SnapshotEmit : RESYNC re-runs
    SnapshotEmit ..> SnapshotReceiver : wire, join and rebuild
```

### 9.2 An intent end to end (E2, E3, A2, A5, A6)

```mermaid
sequenceDiagram
    participant PL as Peer Lua
    participant PD as Peer dispatcher
    participant HD as Host dispatcher
    participant HL as Host Lua
    participant W as Host world
    participant O as Other peers

    PL->>PD: request(verb, obj, token)
    Note over PD: PendingRequests[type, token] armed, nothing applied yet
    PD->>HD: WORLD_USE_INTENT (UP, epoch, token)
    Note over HD: epoch current, dir = UP ok
    Note over HD: context filled (conn, netid, avatar), sent_by checked
    HD->>HL: OnWorldUseIntent under XrrPlayerIdentityCall
    HL->>W: write as the acting player
    W-->>HD: facts raised by the write
    HD->>O: DOWN facts (declared relay or writer)
    HD->>PD: DOWN facts
    HD->>PD: RESULT(type, token, verdict, reason)
    Note over HD: context restored
    PD->>PL: callback(verdict), apply if granted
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
    Note over PD: XrrApplyScope goodwill opened
    PD->>R: SetGoodwill()
    Note over R: pre-write hook sees the scope, writes
    Note over R: post-write share hook silent under the scope
    Note over PD: scope closed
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
    Note over P: X's id still being freed
    P->>K: park the row
    H->>P: fact about X
    P->>K: attach to X's row
    Note over A: old tenant gone
    K->>R: register_object(X), apply the waiting facts
    Note over A: X comes into range
    A->>R: net_Spawn from the record
```

**Drift is found by one reliable digest and repaired by the snapshot emitter (C4).**

```mermaid
sequenceDiagram
    participant H as Host
    participant P as Peer

    H->>P: WORLD_DIGEST(digest), reliable, after the deltas
    Note over P: own digest differs, per-domain sub-digests logged
    H->>P: WORLD_DIGEST, next period
    Note over P: differs again
    P->>H: RESYNC
    H->>P: xrr_snapshot_emit(peer)
    Note over P: each snapshot reconciles its scope, news suppressed, equal entries untouched
    H->>P: WORLD_DIGEST
    Note over P: equal
```

### 9.5 A pending request on the peer (E3, A2)

```mermaid
stateDiagram-v2
    [*] --> Sent : token minted, nothing applied
    Sent --> Granted : RESULT granted
    Sent --> Refused : RESULT refused, busy or gone
    Sent --> TimedOut : per-type timeout
    Sent --> Dropped : epoch changed, session end
    Granted --> [*] : apply, callback
    Refused --> [*] : callback, nothing to undo
    TimedOut --> [*] : the same callback as Refused
    Dropped --> [*]
```
