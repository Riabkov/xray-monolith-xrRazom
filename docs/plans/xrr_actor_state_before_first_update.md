# Actor-scoped join state lands before the peer's first update

Design doc, rev 4 (2026-09-05). Status: **implemented and verified in GAMMA (2026-09-05).**
Built as designed except for one correction recorded in §3.5: the wait releases where
`SNAPSHOT_END` is *held*, not where its handler runs. Verified gates: G1, G5, G6, G6b (see
§8); G2, G3, G4, G7, G8, G9 unrun, as is the DETACH hold-drop — on a save load the peer is
in-game, so its previous group has already replayed and the hold is empty.
Rev 2 added §3.5: rev 1 left the host save load open, because there the peer boots on the
DETACH and the loaded world's snapshot can arrive after its first update. Rev 3 pulled the
join-clock section ([issue #56](https://github.com/Riabkov/xray-monolith-xrRazom/issues/56))
back out: same gap read through the world clock, but the clock's save-reload semantics are
their own pass (§7). Rev 4 is the review round: the snapshot now follows `LOAD_LEVEL` on the
wire instead of preceding it (the peer's hold never engaged on in-game paths, and a same-level
rebuild lost the snapshot outright); the snapshot group ends in an explicit `SNAPSHOT_END`
sentinel that the first-update wait keys on; on a host save load the group is owed and sent
with the host's answer to that peer's `CLIENT_READY`, because the alife-load seam has no host
actor to read pstor from; the redundant load-screen term is gone; and `XRR_PROTOCOL_VERSION`
is bumped.
Fixes [issue #50](https://github.com/Riabkov/xray-monolith-xrRazom/issues/50) — the GAMMA
psy-field kill on every north join — as the general gap it is: any `actor_on_first_update`
handler that one-shots on host-authoritative actor state reads pre-join state on a peer.
Retires the `xrr_patch_psy_north.script` stopgap (never committed; sits in `git stash`
`north-stash`).

No new `XrrMsgType`, no wire-format change to any existing message. One `PEER_PSTOR`
sub-action is added, one send moves, one hold is added, one seam gains a replay, the first
update waits on one flag, and two ad-hoc compensations are deleted. `XRR_PROTOCOL_VERSION`
**is** bumped (§3.7).

## 1. The defect, measured

Three host-authoritative actor snapshots ride Phase A of the join sync
(`XrrPlayerManager::sync_join_all`, `player/xrr_player_manager.cpp:95-109`): `JOIN_INFO_PORTIONS`,
`JOIN_ACTOR_PSTOR` (host-owned essentials) and `PEER_PSTOR` RESTORE (the peer's own bucket).
The comment above them says they are "sent before the gate-open sentinel so peer can run
`actor_on_first_update` against fully-populated state". That has never been true, and the
2026-09-04 jupiter join (issue timeline) shows why:

| peer clock | event |
| --- | --- |
| 02:38:02.006 | `CLIENT_READY` sent — from the end of `CActor::net_Spawn` |
| 02:38:02.7 → 03.7 | binder's first `update` → the whole `actor_on_first_update` chain |
| 02:38:07.705 | `JoinInfoPortions: applied 420` |
| 02:38:07.718 | `JOIN_PRE_COMPLETE` |

Phase A cannot start until `CLIENT_READY`, `CLIENT_READY` is sent from the actor's
`net_Spawn`, and the first update is the next frame. Phase A loses that race by a round trip
plus the host's snapshot build, every time, on every machine.

"First-update gate" in the code and the older plan docs means the **dispatch gate**
(`m_game_loaded`), which xrRazom's own `actor_on_first_update` handler *opens*
(`xrr_callbacks.script:43-50`). Nothing in the join flow ever landed before the binder's first
update. The pstor design's "essentials before own bucket before first-update is a wire property"
(`xrr_actor_pstor_ownership.md` §9) described dispatch order, not binder order; its §7
residual — "any mod that reads `m_data` at first update cannot be served" — is this same defect
seen from the m_data side.

A fresh join boots a **new game** on the peer, so its actor has the new-game info set and an
empty pstor when the chain runs. On a cross-level transition the peer's own alife carries the
actor's infos and pstor across, so the chain sees the previous level's state there — stale by
however many deltas arrived during the load, but not blank.

xrRazom already compensates for this twice, ad hoc, which is the tell that it is a class:

- `OnJoinPreComplete` re-runs `pda.fill_primary_objects()` "if first-update already ran"
  (`xrr_net_client.script:672-678`) — it always has.
- `xrr_patch_client.script:601-602` unregisters and NOPs `tasks_defense.actor_on_first_update`
  on the peer.

GAMMA scale (script-level co-occurrence, an upper bound): 339 mod scripts touch
`actor_on_first_update`; 81 of those also call `has_alife_info`/`has_info`, 105 read
`load_var`/`get_state()`.

## 2. The model: the peer's actor is born with the host's actor state

Vanilla loads a save with the actor's known infos already in the alife registry and its pstor in
the binder before the first update; nothing in the game reads actor state before the actor
exists. The co-op shape that matches it: the host sends the actor-scoped snapshot **when it tells
the peer to build a world**, the peer **holds** it until its actor exists, and applies it at the
one point that precedes every first-update reader.

The host knows the peer is about to build a world at `LOAD_LEVEL`, more than ten seconds before
the peer's actor spawns (the peer boots the engine and loads the level in between). The world
seed already rides that stream for the same reason (`xrr_msg_table.h:67-70`). This design puts
the actor snapshot on the same stream, **right behind** `LOAD_LEVEL` rather than ahead of it:
the seed is consumed at the world-create seam, so it must be stashed before the world exists;
the actor snapshot is consumed at the first update, and it must arrive *after* the peer has
processed the `LOAD_LEVEL` that arms its hold (§3.3).

## 3. Design

### 3.1 Host: the snapshot group follows LOAD_LEVEL

`xrr_level_send_load_level` (`net/xrr_net_send_level.cpp`) resolves the peer's connection for
the seed (`:170-176`) and sends `LOAD_LEVEL` at `:178`. Add, **after** that send and gated on
`kind != XRR_LOAD_SAVE_LOAD_DETACH`, one call:

```
xrr_send_actor_snapshot(conn, peer_netid, L);      // L = ai().script_engine().lua()
```

defined in `sync/xrr_join_sync.cpp` as the group, in this order:

```
XrrJoinSync::info_portions(conn, netid);
XrrJoinSync::actor_pstor  (conn, netid, L);
xrr_peer_pstor_send_restore(conn, netid);
xrr_peer_mdata_send_restore(conn, netid);         // stashes peer-side, fires at world-ready (unchanged)
PEER_PSTOR sub-action XRR_PSTOR_SNAPSHOT_END      // empty; the peer's first-update wait keys on it (§3.5)
```

and delete the same four sends from `sync_join_all` (`xrr_player_manager.cpp:100-109`, keeping
`XrrJoinSync::tasks` at `:101`) together with the comment that claimed they preceded the first
update. Phase A keeps everything else — tasks, role markers, `WORLD_MDATA`, the
`JOIN_PRE_COMPLETE` sentinel — unchanged.

**Why after `LOAD_LEVEL`.** All five messages are join-flow, and `dispatch_pending_join`
(`xrr_net_rpc.cpp:894-925`) drains the whole queue in arrival order in one pass. A peer that is
in-game when the group arrives still has `m_game_loaded == true`; only `handle_load_level`
clears it — Lua `OnLoadLevel` at `xrr_net_client.script:451` on the `ChangeLevel` branch, C++
`set_game_loaded(false)` at `xrr_rpc_join.cpp:609` on the fresh-rejoin branch, both synchronous
within the dispatch. Sent ahead of `LOAD_LEVEL`, the group would apply into the world the peer
is about to discard; on a same-level rebuild (fresh new game) it would be lost outright, and
Phase A no longer resends it. Sent behind, the hold is armed before the first group message is
looked at, on every path. (Review finding, rev 3 → rev 4.)

**The host must have a live actor at the send.** `XrrJoinSync::actor_pstor` collects through
Lua `xrr_get_actor_pstor` (`xrr_core.script:220-225`), which returns nil without `db.actor` and
then sends nothing. Four of the five `LOAD_LEVEL` sites run from a live host world. The
save-load bundle does not: it is flushed from `xrr_on_alife_load`
(`alife_update_manager.cpp:318`, via `xrr_level_flush_save_load_notify`), after
`CALifeStorageManager::load` and before `Level().OnAlifeSimulatorLoaded()` — the host's own
actor does not exist yet. On that path `xrr_level_send_load_level` sends nothing and marks the
snapshot **owed** (`PeerInfo::snapshot_owed`, or a netid set on `XrrPlayerManager`);
`handle_client_ready` (`xrr_rpc_join.cpp:1085-`) pays it — the same group, same function —
immediately before `sync_join_all`. At that point the host is game-live with its actor and
binder up (the handler already reads `Actor()` at `:1101`), and the group precedes Phase A,
`JOIN_PRE_COMPLETE` and `JOIN_BULK_COMPLETE` on the wire by construction, which §3.5's backstop
relies on. Cost, save loads only: the peer's first update waits one host round trip past its
actor spawn (§3.5), instead of the whole host level load a flip-time flush would have cost when
the host's boot is the slower one. Infos and both bucket sends *could* go at the alife seam, but
splitting the group would put `SNAPSHOT_END` in two places; one owed group is simpler.

**Why every non-DETACH `LOAD_LEVEL` and not only `with_seed`.** The host-owned pstor essentials
have no live delta channel (task-bound keys ride the task messages; `*_target_id` and the
base-game literals do not), so today they refresh only through Phase A at every `CLIENT_READY`,
i.e. at every level entry. Riding every `LOAD_LEVEL` keeps that cadence. Info portions do have
deltas and re-giving a known portion is a registry no-op (`CInventoryOwner::OnReceiveInfo`
returns false on a known id, `inventory_owner_info.cpp:53-61`), so their cross-level re-send
costs ~12 KB and nothing else — the same re-give Phase A performs today. The DETACH exclusion is
the seed's: that message is sent from the world the host is discarding.

The six `LOAD_LEVEL` call sites, what the peer's actor is afterwards, and where the group goes:

| call site | kind | peer actor afterwards | snapshot group |
| --- | --- | --- | --- |
| character select, `xrr_rpc_join.cpp:924` | TRANSITION | fresh new game | behind LOAD_LEVEL |
| returning-peer reconnect, `xrr_net_script.cpp:601` | TRANSITION | fresh new game | behind LOAD_LEVEL |
| host transition, `xrr_net_level_change.cpp:488` | TRANSITION | same-level: fresh rebuild; cross-level: `ChangeLevel`, actor persists | behind LOAD_LEVEL |
| wrong-level redirect, `xrr_rpc_join.cpp:1136` | TRANSITION | `ChangeLevel`, actor persists | behind LOAD_LEVEL (refresh) |
| save-load DETACH, `xrr_net_level_change.cpp:671` | SAVE_LOAD_DETACH | none — world being discarded; **the peer boots on this one** | none |
| save-load bundle, `xrr_net_level_change.cpp:830` | SAVE_LOAD | fresh rebuild, already in flight since the DETACH | **owed** → with the host's `CLIENT_READY` answer |

Every path that gives the peer a fresh actor sends a `LOAD_LEVEL` first. The only
`CLIENT_READY` that arrives without one is the stranded-on-`fake_start` report
(`xrr_net_send_level.cpp:262-276`), which the host answers with a redirect `LOAD_LEVEL` — the
group then follows that.

### 3.2 Host: actor-state deltas reach joining peers

`send_rpc_all_except` filters on `is_ready` (`xrr_net_manager.cpp:1188-1195`): a peer between
`HELLO` and `CLIENT_READY` receives no deltas, on the reasoning that a delta must not outrun the
peer's own bulk snapshot. With the snapshot now sent at `LOAD_LEVEL`, a give or disable on the
host between `LOAD_LEVEL` and `CLIENT_READY` — the peer's whole level load — would be lost.
Today Phase A's later snapshot absorbs that window.

Fix it at the source instead of re-sending: the two info-portion senders in `xrr_rpc_join.cpp`
(`send_info_portion`, `send_info_portion_disabled`, both via `route_any_to_any`) fan out with
`include_joining=true` — the flag `ready_conns` already takes and the raw relays already use.
The ordering concern that motivated the `is_ready` filter does not apply here: the peer holds
everything in arrival order (§3.3), and the snapshot is a union give, so a delta that lands
*before* it is subsumed and one that lands *after* it is exactly what is needed. The stream
`… D1, S, D2 …` replayed in order yields the host's state at D2 regardless of where S sits.

`route_any_to_any` is also the relay for a peer-originated give (peer → host → other peers), so
the same change covers it. No other message type changes its audience.

`INFO_PORTION_DISABLE` flips from join-flow 0 to 1 in `xrr_msg_table.h` so that it drains into
the hold at menu time in order with the gives; left at 0 it would queue in `dispatch_pending`
(gated on `game_live`, `xrr_net_manager.cpp:526-540`) and land after a give it preceded on the
wire. Say so in the row comment.

### 3.3 Peer: hold until the actor exists

`dispatch_typed` (`xrr_net_rpc.cpp:706-735`) already holds `LOAD_LEVEL` while a boot is in
flight and replays it at world-ready. Add the sibling hold, before it:

```
if (peer && !mgr->is_game_loaded() && is_actor_state_msg(type))
{
    xrr_world_entry().hold_actor_state(sender, raw);
    return;
}
```

where `is_actor_state_msg` is a four-case switch: `JOIN_INFO_PORTIONS`, `INFO_PORTION_DISABLE`,
`JOIN_ACTOR_PSTOR`, `PEER_PSTOR` (every sub-action, `SNAPSHOT_END` included — it is what the
wait in §3.5 reads, and it must sit in the replay stream at its true position). Not a new table
column — four rows do not earn one; a comment on each row names the hold.

The predicate is `!m_game_loaded`, not "no actor": the flag is false from the peer's
`OnLoadLevel`/`set_game_loaded(false)` until the gate flip inside the binder's first update
(§3.4), which is the replay point, and it is already false at the menu. Because the group
follows `LOAD_LEVEL` (§3.1), it is false before the first group message is looked at on every
path. Holding on the same flag the replay clears makes the order airtight — nothing applies
directly between the actor's spawn and the seam and jumps ahead of what is held. The predicate is
peer-only: the host receives these types only as peer-authored `PEER_PSTOR` saves and
peer-originated info deltas, which it must apply immediately.

The queue is `xr_vector<XrrRawMessage>` on `XrrWorldEntry`, next to `m_deferred_load_level`,
with the same lifetime rules: **not** cleared by `reset_for_level()` (it clears three bools,
`net/xrr_world_entry.h:128-129`, and runs as part of the very boot the hold outlives), cleared
by `reset()` at session end, and dropped with a log line on a `SAVE_LOAD_DETACH` `LOAD_LEVEL`
(§5). `PEER_PSTOR` MDATA_RESTORE passes through the hold like the others and then stashes itself
for world-ready exactly as today.

The hold is unbounded while a peer sits at the faction-select screen with §3.2's deltas
flowing: one `XrrRawMessage` per host give until it boots. A few hundred bytes a minute in the
worst case; no cap.

### 3.4 Peer: replay at the gate flip — the seam that precedes every reader

`XrrNetManager::set_game_loaded(true)` is called from xrRazom's `actor_on_first_update`
(`xrr_callbacks.script:50`), which `xrr_first_update_guard` (`:221-230`, installed `:288-290`)
runs **first** — before `bind_stalker_ext.actor_on_first_update` and therefore before every
third-party registrant and before the vanilla binder's own `pda.fill_primary_objects()` and
`activate_slot` (`bind_stalker.script:215-230`). It is already a seam: the lease and the world
seed apply there (`xrr_net_manager.cpp:180-185`). Add the replay after them and after
`clear_boot_latches()` (`:190`), peer-only:

```
xr_vector<XrrRawMessage> held;
xrr_world_entry().take_held_actor_state(held);
for (auto& m : held) m_rpc.dispatch_one(L, m.sender, m.data);   // L = ai().script_engine().lua()
Msg("[xrRazom] actor-state hold: replayed %u before first update", (u32)held.size());
```

`m_game_loaded` is already true when this runs, so the replayed messages do not re-hold.
`dispatch_one` is a three-line unwrap into `dispatch_typed` (`xrr_net_rpc.cpp:1203-1213`) with
nothing tick-bound in it. The handlers are the existing ones, untouched:
`handle_info_portion_payload` finds `db.actor` live (the binder's `net_spawn` ran `db.add_actor`
frames ago), applies under `InfoPortionApplyScope` so nothing echoes to the host, and skips
re-broadcast because the peer is not the host (`xrr_rpc_join.cpp:299`);
`handle_join_actor_pstor` lands `save_var(db.actor, …)` on a pstor that, on a `ChangeLevel`, the
binder's `load` has already restored — so the host's essentials overlay the peer's carried copy,
which is the intended precedence. The hold shroud is still up at this point (world-ready comes
seconds later), so the 420 gives' side effects happen behind it as they do today.

No new binding for the replay: the gate flip already crosses into C++ at the right instant.
This is not a DLL→Lua→DLL round trip — the flip exists for the dispatch gate; the replay rides
it.

`actor_on_net_spawn` registrants run before the seam; §7 counts them.

### 3.5 The first update waits for the snapshot group

Rev 1 assumed the group is always in the hold before the peer's world exists. It is not, on
one path: a host save load sends two `LOAD_LEVEL`s (`xrr_net_level_change.cpp:655-680`,
`:815-840`). The DETACH goes out the moment the host starts loading; the peer disconnects and
boots a fresh new game at once, so the two loads overlap. The owed group (§3.1) goes out with
the host's answer to the peer's `CLIENT_READY`, i.e. always after the peer's actor has spawned —
and the first update is the next frame. Without a wait, the loaded world's infos and pstor
land after the chain on every save load. Save loads are the most frequent world entry in a
session.

So the peer's first update waits for `SNAPSHOT_END`, on every path, by one flag:

- **`actor_state_pending` on `XrrWorldEntry`.** Armed by **every** `LOAD_LEVEL` dispatch,
  DETACH included (a snapshot follows each of them — for the DETACH, on the bundle's
  `CLIENT_READY` answer). Cleared where `SNAPSHOT_END` is **held** (§3.3), in `dispatch_typed`
  — *not* where its handler runs. **As built, correcting the draft:** the replay lives in
  `set_game_loaded(true)`, and on a peer that function is reachable from exactly one place —
  Lua `actor_on_first_update` → `xrr_first_update_guard`, inside the `bCheckStart` block of
  the very update this flag gates. Releasing on the handler would mean waiting for a flip that
  only the release can produce; the peer hangs until the `JOIN_BULK_COMPLETE` backstop fires,
  on every world entry. Holding the sentinel is already the fact the wait needs: the whole
  group is on this machine and will replay ahead of every reader. There is likewise no "arrives
  live" path — `m_game_loaded` is false from the peer's `OnLoadLevel` / `set_game_loaded(false)`
  until the flip, so the group is held on the save load too; the handler's clear is kept for
  its log line only. Cleared in `reset()`. Survives `reset_for_level()` like the hold it protects.
  No DETACH-specific arm and no "the snapshot precedes the bundle" reasoning: the wait is the
  same on the join, the transition and the save load. On the four live-host paths the group is
  in the queue behind `LOAD_LEVEL` before the boot even starts, so the wait is already
  satisfied when the first update comes; only the save load ever waits, for one round trip.
- **The binder's first update is held on it.** In `xrr_callbacks.script`, next to the
  first-update guard, wrap `bind_stalker.actor_binder.update`:

  ```lua
  function(self, delta)
      if self.bCheckStart and XrrNet():ActorStatePending() then return end
      return _orig_binder_update(self, delta)
  end
  ```

  `bCheckStart` is true only until the first update runs (`bind_stalker.script:214-215`), so
  the C++ read happens only in those frames and the wrap is inert for the rest of the
  session. Held frames skip the task-manager, weather and `actor_on_update` chain behind a
  load screen where nothing observes them; the C++ actor keeps updating, and
  `object_binder.update` is `CScriptBinderObject::shedule_Update`, an empty body
  (`script_binder_object.cpp:51-53`), so nothing on the C++ side is skipped either. Wrapping
  the class's own method is safe (the class-method-copy rule bites only inherited methods),
  and it is installed per VM from `on_game_start` with the same `_orig` double-wrap guard the
  first-update guard uses. `ActorStatePending` is one boolean accessor on `XrrNetType`.
- **The load screen already covers the wait.** The DETACH arms `pending_world_sync`
  (`xrr_rpc_join.cpp:636`); the peer's `reset_level_state` runs only inside `handle_load_level`
  (`:478`), never at world-create, and the bundle's own dispatch re-arms it (`:664`). The hold
  releases on `world_sync_ready()` — `JOIN_BULK_COMPLETE` plus a drained mirror queue — and
  `JOIN_BULK_COMPLETE` follows the owed group on the wire (§3.1). So on the save load the first
  update is held strictly inside a load screen that was going to stay up anyway; on the other
  paths the wait is already over. (Rev 3 added a second `xrr_should_hold_load` term for a
  "gearless window" between the peer's world-create and the bundle; the review showed the
  window does not exist, and the term is gone.)
- **Release backstop: `JOIN_BULK_COMPLETE`.** Because the owed group is sent before
  `sync_join_all` and the non-owed group before the boot, `SNAPSHOT_END` precedes
  `JOIN_BULK_COMPLETE` for every peer on every path. Bulk-received with the flag still set
  therefore means the host never sent a group — a bug, or a host that skipped the bundle and
  then answered `CLIENT_READY` with no PeerDb entry (`xrr_net_level_change.cpp:815-825`);
  `mark_join_bulk_received` clears the flag with a warning so the peer enters rather than
  hangs.

The engine-side alternative — a guarded early return in `CScriptBinder::UpdateCL` for the local
actor — is two lines but an engine edit that every object's binder pays a predicate for; the
Lua wrap stays in xrRazom's tree and costs nothing after the first update.

### 3.6 What retires

- `OnJoinPreComplete`'s `fill_primary_objects` re-run and its comment
  (`xrr_net_client.script:672-678`). The binder's own call now sees the portions.
- The four Phase A sends and their comment in `sync_join_all` (§3.1).
- `xrr_patch_psy_north.script`: drop `stash@{0}`; it was never committed. The mod's own
  `actor_on_first_update` now reads both story infos and returns.
- `xrr_player_manager.cpp:95-98` and `xrr_actor_pstor_ownership.md` §5.5/§9 stop being cited for
  "before first-update"; the old doc is history and stays as written.

`tasks_defense.actor_on_first_update` stays NOP'd: it reads `m_data`, and the m_data surrogate
still fires at world-ready (§7).

### 3.7 Protocol version

No slot is added and no payload changes, so `xrr_msg_table_fingerprint` — which hashes
enumerator names only (`xrr_net_rpc.cpp:116-123`) — is blind to this change, and an old peer
against a new host completes `HELLO`. It would then receive the group at the menu with no hold,
drop all 420 portions on a nil `db.actor` (`xrr_rpc_join.cpp:245-255`), and never get a Phase A
resend. That is the "stale install mis-parses instead of rejecting" case the version byte exists
for: the sequencing contract is part of the wire contract. **Bump `XRR_PROTOCOL_VERSION`** in
`xrr_net_handshake.cpp` (read the current value there; never from a doc). The new
`XRR_PSTOR_SNAPSHOT_END` sub-action (`xrr_net_rpc.h:45-48`, next value `0x04`) would on its
own be a payload change for an old receiver too.

## 4. Rejected alternatives

**A. Hold the binder's first update until `JOIN_PRE_COMPLETE`.** The wrapper exists
(`xrr_first_update_guard`), so the chain could be deferred. But `actor_binder:update` runs
`actor_on_update` every frame after clearing `bCheckStart` (`bind_stalker.script:214-248`), so
deferring only the chain runs every mod's per-frame handler before its one-shot init; holding
the whole binder `update` instead freezes weather, task manager, HUD and sound updates for the
round trip. Either way it *adds* the Phase A round trip (~5 s in the measured run) to every
world entry's load, and it leaves the model at two timelines: an actor born blank, patched
later. §3.5 does hold the binder update — but only on the save load, for one round trip, inside
a load screen that is up regardless.

**B′. Same as this design but keep Phase A's sends as a second copy.** Two sources of truth for
one snapshot, and the second one is the one that never precedes the first update. The
delta-audience fix (§3.2) makes it redundant; without §3.2 it would be needed, which is the
argument for doing §3.2.

**B″. Send the group ahead of `LOAD_LEVEL`, like the seed.** Rev 1–3. The peer's hold keys on
`m_game_loaded`, which an in-game peer still has set until `handle_load_level` runs, so the
group applied into the world about to be discarded; on a same-level rebuild it was lost. The
seed can precede `LOAD_LEVEL` because it is stashed by its own handler regardless of world
state; this group is held by a gate that `LOAD_LEVEL` closes.

**B‴. Save load: flush the owed group from the host's own gate flip.** Game-live by definition,
but a `CLIENT_READY` already queued can be dispatched in the host's first live tick before its
binder's first update, putting `JOIN_BULK_COMPLETE` ahead of `SNAPSHOT_END` and tripping §3.5's
backstop falsely. Flushing at that peer's `CLIENT_READY` is game-live too and fixes the order by
construction.

**D. Save load: boot the peer on the bundle instead of the DETACH.** Would put every path on
the "group behind the boot-triggering `LOAD_LEVEL`" shape. Rejected because it serialises the
two loads: today the peer's fresh boot (~15–25 s in GAMMA) overlaps the host's save load, and
this is the most frequent world entry in a session. §3.5's wait costs one round trip.

**C. Write the info snapshot straight into `CInfoPortionRegistry` at `xrr_on_object_net_spawn`
(before the binder), silently, as a save load does.** The most vanilla-shaped apply: no 420
`on_info` callbacks. Rejected for now because pstor cannot take the same seam (`db.storage`
does not exist before the binder's `net_spawn`), so it would split one seam into two, and
because today's join already applies by `give_info_portion` with callbacks — changing the
apply's side effects is a separate decision with its own test. Noted as a follow-up in §7.

## 5. Edge cases

- **Join aborted at the menu / host quits mid-load.** `end_session` → `XrrWorldEntry::reset()`
  drops the hold and the flag with the other peer stashes; a later SOLO new game sees nothing.
- **Dead-on-arrival peer** (`join_health == 0`). `actor_binder:update` returns before
  `bCheckStart` on a dead actor (`bind_stalker.script:211-213`), so the gate never flips and the
  hold never replays — the same as the dispatch gate today; the peer is dead and rejoins into
  death by design.
- **Peer still joining when the host quickloads.** A peer at the menu or mid-load has held
  gives from the world the host is now discarding (§3.2 delivers them to joining peers). The
  DETACH `LOAD_LEVEL` drops the hold: a discarded-timeline give is not a fact in the loaded
  world, the same reasoning as `xrr_released_statics_clear` on a save load, and a union snapshot
  could not undo it. Gives the host emits *after* the DETACH describe the loading timeline and
  are correctly held and replayed. An in-game peer has no hold to drop — its gives applied live
  into the world it is about to discard with them.
- **Host save load, peer's boot wins the race.** DETACH arms the wait and the load-screen hold;
  the peer's world goes live under the load screen; the binder's first update waits; the peer's
  `CLIENT_READY` reaches the host after its load, the owed group and `SNAPSHOT_END` come back
  ahead of Phase A, the flag clears, the next frame's first update flips the gate and replays
  the group.
- **Host save load, host wins the race.** The bundle lands mid-boot; the group is still owed
  (the host has no actor at the alife seam either way), so the wait runs for the same one round
  trip after the peer's actor spawns.
- **Host skips the bundle** (PeerDb miss) and later answers `CLIENT_READY` without one.
  `JOIN_BULK_COMPLETE` releases the wait with a warning; the peer plays snapshot-less and
  gearless as it does today on that path.
- **Wrong-level redirect.** The peer's first `LOAD_LEVEL` group applied on the wrong level; the
  redirect's group refreshes it; the `ChangeLevel` carries both across.
- **The hold is non-empty at `game_live` in the tick.** Cannot happen: the flip is the only way
  to `game_live`, and §3.5 keeps the flip behind `SNAPSHOT_END`. A log showing `replayed 0` on
  a fresh join while the host logged `SyncJoinInfoPortions` is a bug to chase, not a case to
  paper over.

## 6. Changes

C++:

- `sync/xrr_join_sync.cpp/.h` — `xrr_send_actor_snapshot(conn, netid, L)`: the four sends plus
  `SNAPSHOT_END`.
- `net/xrr_net_send_level.cpp` — call it after the `LOAD_LEVEL` send under `kind != DETACH`
  when the host has a live actor; otherwise mark the snapshot owed.
- `net/xrr_rpc_join.cpp` — `handle_client_ready` pays an owed snapshot before `sync_join_all`;
  `send_info_portion` / `send_info_portion_disabled` fan out including joining peers (a
  `route_any_to_any` variant or a flag); `handle_load_level` arms `actor_state_pending` on
  every kind and drops the hold on DETACH; `SNAPSHOT_END` sub-action handler clears the flag.
- `player/xrr_player_manager.cpp/.h` — remove the four Phase A sends + comment; the owed mark.
- `net/xrr_net_rpc.cpp` — the hold in `dispatch_typed`; `is_actor_state_msg`.
- `net/xrr_net_rpc.h` — `XRR_PSTOR_SNAPSHOT_END`.
- `net/xrr_msg_table.h` — `INFO_PORTION_DISABLE` join-flow 1; row comments naming the hold on
  the four types.
- `net/xrr_world_entry.h` / `xrr_rpc_join.cpp` — `hold_actor_state`, `take_held_actor_state`,
  `drop_held_actor_state`, `actor_state_pending` (cleared with a warning in
  `mark_join_bulk_received`), all cleared in `reset()`.
- `net/xrr_net_manager.cpp` — replay in `set_game_loaded(true)`, after the seed apply and
  `clear_boot_latches()`.
- `net/xrr_net_script.cpp` — `ActorStatePending` accessor on `XrrNetType`.
- `net/xrr_net_handshake.cpp` — `XRR_PROTOCOL_VERSION` bump.

Lua:

- `xrr_net_client.script` — delete the `fill_primary_objects` re-run.
- `xrr_callbacks.script` — the `actor_binder.update` wrap (§3.5), installed from
  `on_game_start` beside the first-update guard.

No `xrr_engine_bridge.h` change, no engine file touched.

## 7. Residuals and follow-ups

- **`actor_on_net_spawn` readers** run before the seam. GAMMA has one script that hooks it and
  reads infos — `420- Tactical Compass`'s `bind_stalker.script`, an unmodified vanilla copy —
  so effectively none. If one appears, seam C (§4) is the answer for infos.
- **m_data at first update.** Vanilla fires `load_state` from `CALifeStorageManager_load`,
  before the binder exists (`alife_storage_manager.script:273-275`, and the binder's own
  `load` calls it "fake because binder not ready when load_state callback is really made").
  The peer's m_data surrogate fires at world-ready, after the whole chain. The seam in §3.4 is
  the earliest point with `db.actor` live; whether the surrogate can move there — with
  `save_state` then `load_state` running before the chain, as the manifest's rejected keys
  (`bolts`, `npe`, `disguise_can_communicate`, `drx_da_opened_articles`) need — is the
  pstor design's §7 question and is left to it. This design gives it the seam.
- **Module-load and `on_game_start` readers** (`has_alife_info` at file scope) run before any
  actor exists on any machine, vanilla included; not this class.
- **The join clock (issue #56) — separate pass.** The join `TIME_SYNC` rides Phase B and is
  join-flow 0, so it lands after gear injection and after the first update; every game-time
  baseline stamped before it records the new-game start clock. The same route works — a copy
  behind `LOAD_LEVEL`, stashed when no world exists, applied at the world-create seam in
  `xrr_inject_peer_gear` before gear — but the clock has a property nothing in this design
  has: it is forward-only, and a host save reload moves it *backwards* relative to whatever
  the peer applied last. Which `TIME_SYNC`s a rebuilding peer may apply, what a DETACH must
  drop, and whether forward-only survives save reloads at all are one design, not a bullet
  here. Nothing in this document depends on it, and nothing here makes it harder.

## 8. Verification gates (host + 1 peer, GAMMA unless stated)

| gate | run | expected evidence |
| --- | --- | --- |
| G1 | host holds both story infos; peer joins on jupiter | peer survives; no `grok_adb\heartbeat` / `grok\psisfx` in the peer log; `actor-state hold: replayed N` precedes `collectgarbage before` (the binder's first-update marker); no held first-update frames logged (group was in the queue before the boot) |
| G2 | peer joins a north level with the north still hot on the host | peer gets the message and the kill exactly like the host would — the mod's gate reads the host's state, not a blank one |
| G3 | host gives an info (any dialog) while the peer's load screen is up | peer has it after entry; `JoinInfoPortions`-single held then replayed, none dropped |
| G4 | host disables an info during the same window | disable lands in order — the portion is absent on the peer after entry |
| G5 | cross-level transition, host-driven | `replayed N` with N = the group + window deltas, all applied **after** `ChangeLevel` (none into the old world); no duplicate map spots; `fill_primary_objects` re-run gone |
| G5b | same-level rebuild (debug PDA teleport on the host's level) | peer boots fresh; `replayed N` at the flip with the full group — the rev 1–3 loss case |
| G6 | host QuickLoad with the peer connected, host's load finishes first | DETACH logs the drop; host logs `snapshot owed` at the bundle and pays it at `CLIENT_READY`; peer logs held first-update frames, `SNAPSHOT_END`, then `replayed N`; essentials **non-empty**; infos/pstor match the loaded save |
| G6b | same, peer's boot finishes first (host loads a large save, peer a small level, or the host is the slower machine) | peer stays on the load screen past its world-create; first update held until `SNAPSHOT_END`; `replayed N` precedes `collectgarbage before`; no gearless window |
| G7 | vanilla Anomaly join (non-GAMMA) | unchanged behaviour; `replayed N` present |
| G8 | pstor: a `*_target_id` essential changed on the host, peer transitions | peer reads the new value at its first update after the transition (the refresh cadence §3.1 preserves) |
| G9 | old-build peer against new-build host | rejected at `HELLO` on the version byte, not admitted and silently snapshot-less |
