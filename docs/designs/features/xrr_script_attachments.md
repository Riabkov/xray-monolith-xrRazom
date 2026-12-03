# Script attachments: item state and the World relay

How mods built on the engine's `ScriptAttachment` (weapon rails, sights, lasers, worn gear) reach other
players. Status is in [the designs table](../README.md). Layer 1 is built and nothing was run
in-game: every claim is read from code or from a mod's scripts, †. "Inferred" marks a path not traced to
its end.

The engine facts, the upstream changes and the mod this is measured against are in
[09_2026.11.27.md](../../mt/upstream/09_2026.11.27.md#scripted-weapon-attachments-prs-714-719-724-740-741-817).
The reference mod is "GAMMA Overhaul for Attachable Tacticoolness (BETA 1)" (below: the mod). It is
outside the `G.A.M.M.A` profile.

## Decision

1. **Item state, built.** What is installed on an item travels in the item's own Lua data, and a mod
   rebuilds its attachments from it on every machine. An installed attachment is an item: state that does
   not travel is a lost or a duplicated item. No new message.
2. **The World relay, not built (user, 2026-12-02).** A copy of what an owner's scripts draw on the
   third-person model, for a mod whose attachments are not a function of item state. No mod read is one:
   of six, one keeps a World attachment (the mod's `owc_world_twins`), built from item state; 3DSS, FDDA
   Redone, Wearable Devices, Living Devices and UTLF build HUD type only. `ScriptAttachment` is a local
   scene graph with no ids, and every machine already runs the mod, so replicated state is enough. The
   relay's design stays [below](#layer-2-the-world-relay) for the first mod that needs it.

"World" is the engine's type name (`script_attachment_type`): drawn on an object's third-person model,
for anyone looking. `Hud` and `CamAttached` are drawn for the local player only.

**The author of an item's state** is the machine that already authors the item: the holder for an item in
a player's inventory, the host for every other item. Both layers use that one rule.

## Layer 1: what the code does today

### The two stores share one blob

- `xrr_write_item_se_data` (`sync/xrr_item_se_data.cpp`) captures all of `se_object[id]` and appends the
  item's declared m_data set under the reserved key `m_data` (`write_item_mdata_pair`,
  `xrr_item_mdata_capture`). The blob rides `INV_F_SE_DATA` in `ITEM_STATE`, a peer's `ITEM_INTENT`
  MUTATE and `CONTAINER_MUTATE`, every whole-item snapshot (`ITEM_SPAWN`, ADD, DROP, GIVE, trade, PUT,
  PeerDb), the join cut and each creation or mirror row.
- **The se half merges; the m_data half replaces.** `xrr_read_item_se_data` writes only the keys it
  received. `apply_set` (`xrr_item_mdata.script`) walks the manifest and stores nil for a declared key the
  set lacks. A delete therefore travels for m_data and is lost for se data.
- `xrr_item_mdata.prime` adopts the table each mod publishes at `save_state`, by reference. The mod's
  modules assign theirs that way (`m_data[STATE_KEY] = saved`), so an applied entry lands in the module's
  live table. The alias holds as long as no `load_state` fires on an already primed state table:
  `owc_rail_place`, `owc_rail_adapter`, `owc_rail_magnifier` and `owc_rail_gl_sight` copy into a fresh
  table there. `xrr_peer_mdata_apply` fires it at world create, before the first poll (inferred).
- A change is voiced through `xrr_mark_se_object_dirty` → `xrr_enqueue_parts_resync` (100 ms coalesce).
  The `se_save_var` wrapper calls it for any id. The m_data poll (`poll`, 1 s) calls it only for items in
  the local actor's inventory.
- **Who is voiced.** Host, `host_voices_item` (`net/xrr_item_intent_send.cpp`): the host actor's items,
  ground items, box and corpse children, companion items, an NPC's ruck. For se data, `host_resync_parts`
  also voices any item of a live NPC, its slotted weapon included (`xrr_npc_held_item`), with the mask
  `INV_F_SE_DATA` alone; never an avatar's item. Peer, `peer_resync_parts`: its own actor's items, and a
  container item inside the chain window.
- **A peer's write is forwarded.** `xrr_handle_inv_item_op` case MUTATE replaces the PeerDb blob, merges
  into the host's copy (`xrr_mutate_avatar_item`) and calls `xrr_forward_item_state` with the blob as
  received; `xrr_handle_container_intent` does the same for a chain-window `CONTAINER_MUTATE`. Each other
  peer applies it in `xrr_apply_item_state`, which merges. Two holes:
  `xrr_mutate_avatar_item` skips the host's own apply when the avatar's copy has no client object, yet the
  forward and the PeerDb write still happen; and an ADD for an item the avatar already holds is merged on
  the host and not forwarded (inferred).
- `xrr_apply_item_state` refuses an item whose parent is the local actor, so the holder is never
  overwritten.

### The mod's keys

| Key | Store | Records | Installing | Travels today |
| --- | --- | --- | --- | --- |
| `ver_laser`, `owc_rail_bipod`, `utlf_tactical_light` | se | `{section, cond}` of a consumed item | releases the item | yes; its delete (`se_save_var(…, nil)`) does not |
| `owc_secondary_sights` | se | `{irons, secondary_rds}` | releases; `lift` creates | yes; a part removed inside it does (the value is rewritten whole), the last one does not |
| `owc_rail_defaults` | se | which factory items were already given | gates factory spawns | yes |
| `utlf_battery` | se | `{battery_type, charge}` | no item | yes; rewritten every 250 ms while the light is on |
| `owc_rail_place` | m_data, per id | every rail entry: `sight`, `adapter…`, `laser`, `light`, `bipod`, `irons`, `magnifier`, `gl_sight` | — | no: not declared |
| `owc_rail_adapter`, `owc_rail_magnifier`, `owc_rail_gl_sight` | m_data, per id | **the only record** of a consumed adapter, magnifier, GL sight | releases the item | no |
| `owc_rail_adapter_height`, `owc_model_variants_per_gun`, `owc_model_variants_secondary_rds_per_gun`, `owc_magnifier_states`, `owc_laser_states` | m_data, per id | layout and toggle choices | — | no |
| `owc_scope_lists` | m_data, per weapon section | scope order, per save | — | no, and not to be; see [scope identity](#scope-identity) |

Not for sync: `owc_npc_scopes` (the host's pending NPC rolls), `3dss_attachment_view_canted_start` (UI),
`utlf_light_state` (the local player's light). Machine-local files hold preferences that change a twin's
look (`3dss_attachment_view_scope_options.ltx`, eye cups); those stay per machine.

### What happens to an item today

"Carried" means the other machines end with the writer's value.

| Event | se keys | Undeclared m_data keys |
| --- | --- | --- |
| Install on a held gun (host or peer) | carried | stays on the writer: the adapter, magnifier or GL sight **exists on one machine only** |
| Detach | the key stays on every other machine: **the next holder can detach the same item again** | — |
| Drop, pick up, give, trade, container | carried, by the snapshot of each transfer; stale keys ride along | lost at the first change of holder |
| Host write on an NPC's slotted gun | carried (`host_resync_parts`, `INV_F_SE_DATA` alone) † | stays on the host |
| Host write on an avatar's gun | stays on the host | stays on the host |
| Offline switch | kept: the Lua tables are id-keyed and the switch does not touch them | kept |
| Rejoin | world items from the cut, own gear from the PeerDb blob | lost |
| Host save and load | host's in the save, peers' in the `.xrr_peers` sidecar | host's only |

An item keeps one id through every transfer (`xrr_transfer_item`, the lease promote). It changes when a
peer's gear is re-keyed at serve (`xrr_serve_peer_gear_ids`) or minted without identity at a failed
adopt (`inject_at_world_create`); the blob is id-free and is applied to the new id, so declared state
follows, and any undeclared id-keyed table is orphaned.

### The second writer

The mod's rebuild paths write state, on every machine that runs them. `laser.tick`, `light.tick`,
`bipod.tick`, `owc_rail_sights.sync`, `owc_rail_gl_sight.ensure` and `owc_rail_magnifier.update` re-place
an entry they find missing and, when it does not fit, call `owc_rail_place.give_back`:
`alife_create_item(section, db.actor)` and a nil for the record. `owc_world_twins.layout` reaches
`owc_rail_main_sight.config` → `place_scope` → `make_room` → `take_off` → `give_back` for NPC guns and guns
on the ground (read link by link; the outcome is inferred).

A machine that holds part of a gun's state is therefore a second writer of it, and its `give_back` mints
an item on its own actor. Partial state is the normal case today (a stale se key beside a missing m_data
entry), and stays possible under this design during a join, between the se half and the m_data half.

## Layer 1: the changes

### 1. S3, with its missing rows

Built †; run by eye only as the mod's two-player install and detach on GAMMA: build plan steps 1–6 and step 8 without the gates doc's table; step 7 left. Replace on apply, as decided in
[xrr_script_authority_gates.md](../architecture/xrr_script_authority_gates.md). It is a hard prerequisite:
without it a detach is not a detach anywhere else. This section supersedes that doc's per-site table
(its "S3: the changes" item a). **Two hazards are not closed** and are accepted as known gaps in
[item_sync.md](../../guides/item_sync.md#known-gaps): the chain window (2) and part of the forwarded
`MUTATE` (4).

**What replace means.** Per half, and only for a `CSE_ALifeItem`:

- **se half.** The received keys are written through `se_save_var` as today, then every key of
  `se_object[id]` the blob did not carry is removed raw by `drop_se_keys_except` (`name` kept).
  Write first, prune after: a `hold_voice` filter still sees the previous value of the key it is
  given.
- **m_data half.** Already a replace: `apply_set` (`xrr_item_mdata.script`) walks the manifest and stores
  nil for a declared key the set lacks. A blob without the `m_data` pair states nothing about m_data.
- Creature and fixture blobs through the same reader keep merge (the gates doc keeps creatures out;
  fixtures replace through `drain_pending_mutations`).

**Clear and absent.** An empty capture never reaches the wire as a blob: `xrr_capture_item_se_blob`
returns nothing for a zero count, and `xrr_write_se_blob_field` then writes `has = 0`, the same byte as a
snapshot captured without a blob (`with_se_data` false, `matcher_of`). So `has = 0` never reaches Lua:
`apply_se_data_to_cse`, `xrr_host_row_store_blob` and the cut's readers return on an empty blob, whatever
the mask. The stored slots differ: `xrr_merge_inv_fields` and PeerDb `on_item_mutate` assign the blob
whenever the mask has `INV_F_SE_DATA`, so a masked empty field empties a parked spawn's blob or a PeerDb
record; they skip an empty field (build plan). A clear still travels: once primed, `xrr_item_mdata_capture` returns a
table for every item (`item_remaining_uses` is declared unconditionally, so the manifest is never
empty), so a primed author's capture always carries the `m_data` pair and an item with its last se key
removed sends `count` 1 (inferred: an empty table round-trips through `pstor_write_mdata_value`). The
mask is therefore not needed to tell clear from absent, and `stated_mask` (all bits by default, unset in
`xrr_mutate_avatar_item`, `host_bake_item` and the `after` snapshot of `xrr_peer_take_item`) is not
used for it. Such a clear reaches the end of `xrr_read_item_se_data`, which raises
`xrr_on_item_data_applied` as for any blob. What does not travel: a delete of an item's last se key by a
machine not yet primed (capture returns no pair before the prime, outside a world cut). The voice path
sets the field in every case (`peer_resync_parts`, `host_resync_parts` → `host_broadcast_item_state`,
`xrr_send_container_mutate`); only the blob inside it can be empty.

**Two passes at a join.** The build pass (`xrr_world_rows.cpp`, peer build) applies the se half
only, onto a fresh world; `flush_pending_blobs` (`sync/xrr_world_seed.cpp`) applies the m_data half
only. The second pass then cannot clear or revert the first, and the notice is raised by the second pass
and held by Lua until the prime as today (`xrr_raise_item_data_applied`).

**Local writes off the author.** A write a non-author makes is removed at the author's next blob;
`hold_voice` stores on every machine, and only the author's store survives, which refuses inbound states
for its own items. Nothing in `mod_patches/xrr_patch_tacticoolness.script`, `se_voice_hold.lua` or
`item_data_applied.lua` relies on a merged leftover: the patch's one-writer rule depends on replace (a
rebuild's re-place writes are "left to be overwritten"); `hold_battery_write` ignores a gun this machine
does not author before it reads the previous value; the two tests check keys only the host or only the
writer holds. Not traced †: whether `owc_rail_defaults`, a gate on factory spawns, is ever written by a
non-author, which replace would then wipe and let it gate again.

#### The five hazards

1. **The join cut's flush after a live state.** Peer: the build applies the cut's blob B0 for a world
   item; `ITEM_STATE` carrying B1 (the host's later write) is applied in the first frames, since
   `dispatch_typed` holds no item fact; `flush_pending_blobs` waits for `Level().CurrentEntity()` and
   then re-reads B0 whole, reverting B1 (a known gap in world_sync_objects.md, merged today).
   **Rule:** the flush applies the m_data half only (above), and an apply of a blob that carries the
   `m_data` pair drops the id's entry from `s_pending_blobs`, as `forget_pending_mutation` does for
   fixtures (last one wins on the parked slot). Closes both halves. Leaves: a live blob without the pair
   (a host past its 30 s prime ceiling) lets the cut's older m_data half land after it. Inferred: that
   nothing between the build and the world going live rewrites the build's se keys, which the
   m_data-only flush no longer restores; if something does, the fallback is a whole-blob flush with the
   same drop.
2. **A box item in the chain window — Unresolved.** The host writes key `a` on a box item and its
   `ITEM_STATE` is in flight while the peer, in the chain window, writes `b`; each machine applies the
   other's blob after its own, so the host and the other peers end on `{b}`, the writer on `{a}`. A
   host write still queued when the peer's `CONTAINER_MUTATE` lands converges by losing that write: the
   host's drain captures after the replace and reaches the writer too. Options: (a) forward an `SE_DATA` `CONTAINER_MUTATE` to
   its sender as well (`exclude_conn` 0 in `xrr_handle_container_intent`): converges in host order, but a
   second window write to the same item landing between the echo and the writer's 100 ms capture is lost,
   and `item_data_applied.lua`'s `reverse_after` checks change; (b) leave it: the writer keeps the
   crossing state until the host's next state for the item, and its next window write restates it;
   (c) the window's writes become host-run verbs, so the host is the only writer.
3. **A host write pending at a handoff.** Host: a script writes on a ground, box or host-actor item
   (queued for 100 ms); in the same window the host moves it into an avatar (`xrr_peer_take_item`, a
   `BUY`, the host's gift). At the drain `host_resync_parts` finds an avatar's item and voices nothing,
   the taker's `ADD` carries its copy without the write, and the host replaces its own with it.
   **Rule:** flush before handoff: `host_transfer_item` (`sync/xrr_possession.cpp`), when `to_avatar`,
   first takes the id's entry out of `pending_parts_resync` and runs `host_resync_parts` while the host
   still voices the item; the state goes ahead of the move (inferred: same lane). Closes it for writes up
   to the transfer, the take callback's included. Leaves: a host write after the move, unvoiced by
   design (the holder authors).
4. **A forwarded `MUTATE` — partly unresolved.** The holder gate exists: `xrr_handle_inv_item_op` drops
   an `SE_DATA` `MUTATE` silently when the sender's PeerDb row for the id is gone, and every transfer
   off an avatar erases that row synchronously (`host_transfer_item`, the `REMOVE` arm, the party
   consume). A late `MUTATE` after the sender's own `DROP`, `PUT` or `GIVE` arrives behind it on the same
   connection and is dropped. **Rule:** none to add for those paths. Unresolved where the row and the
   holding disagree, each inferred from the guides, not read through: a `PLAYER_INVENTORY` captured
   before a host move and landing after it restores the row (`store_inventory` replaces it wholesale); a
   host-side move of a live avatar's item that bypasses `host_transfer_item`; an id left
   `NOT materialised` because the loaded world owns it, where the forward would replace that other
   entity's blob on every peer. Closing these needs a refusing gate (forward only while the host entity
   is parented to the sender's avatar), which the gates doc decided against.
5. **A parked parented spawn with an older blob.** Peer: `ITEM_SPAWN` into a parent is parked
   (`xrr_park_parented_spawn`) while an entity already sits at the id (the move was in flight, or the
   holder unresolved); a later `ITEM_STATE` applies to that entity, since `xrr_handle_item_state` merges
   into a park only when no entity is there; the park then lands through `xrr_defer_child_props` with the
   spawn's older blob. `merge_into_parked` itself already keeps the newest: `xrr_merge_inv_fields`
   assigns the blob. **Rule:** a state applied to the entity is also merged into a parked parented spawn
   for the id, as `xrr_apply_item_state` already does for queued props (`xrr_merge_pending_item_props`).
   Closes it; the park then carries every field the states stated.

#### Apply sites

"Replace" applies only to a blob present on the wire; every site never clears on `has = 0`.

| Site | Machine | Blob is | S3 |
|---|---|---|---|
| `xrr_handle_item_state` → `xrr_apply_item_state`: host voice, forwarded `MUTATE` and `CONTAINER_MUTATE`, held states replayed | peer | the author's | replace |
| `CONTAINER_MUTATE` in `xrr_handle_container_intent` → `xrr_apply_item_state` | host | the chain-window writer's | replace; hazard 2 |
| `MUTATE` → `xrr_mutate_avatar_item` | host | the holder's | replace; riding fix 1 |
| `ADD`, avatar already holds the id → `apply_se_data_to_cse` | host | the holder's | replace; riding fix 2 |
| `host_transfer_item` refresh: `DROP`, `GIVE` (peer's and the host's own), `PUT` arm 1, `SELL` | host | the holder handing over | replace |
| the same, `xrr_peer_take_item` (`after`), `host_bake_item`, `xrr_test_state_cmd` | host | none | never clears |
| `xrr_defer_item_props`: ground `ITEM_SPAWN`, its park drain, `retarget_parked_spawn`, `spawn_item_into_parent` | peer | the host's | replace |
| `xrr_defer_child_props` in `spawn_item_into_parent` (three calls) | peer | the host's | replace; hazard 5 |
| gift receive, `xrr_spawn_gift_into_actor` | peer | the giver's | replace |
| `xrr_defer_item_props` on the host: the promotes in `xrr_handle_player_item_drop`, `xrr_apply_container_put` and the sell, `host_promote_leased_id` into an avatar, the avatar materialise (`sync/xrr_possession.cpp`) | host | the peer's or PeerDb's, onto a fresh entity | replace |
| the same, `PUT` onto an item already in that box | host | the peer's copy of a box item | replace; a stale duplicate is last one wins |
| `xrr_host_row_store_blob`: creation rows, mirror `register_child_rows` and `refresh_from_rows` | peer | the host's row | replace for items, merge kept for creatures and fixtures; a refreshed row's order against a live `ITEM_STATE` for an NPC's item not traced |
| creation row for an item already held ("already held — kept") | peer | not stored | never clears |
| peer build, `xrr_world_rows.cpp` | peer | the cut | se half only |
| `flush_pending_blobs` | peer | the cut | m_data half only; hazard 1 |
| `inject_at_world_create` | peer | PeerDb, onto a fresh spawn | replace |
| `drain_pending_mutations` | peer | a fixture's | already replace |
| `merge_into_parked` | peer | — | already last one wins |
| `peer_hold_item_state` | peer | — | replays in order, so last one wins; keeping an earlier `SE_DATA` state becomes unnecessary |
| PeerDb `on_item_add`, `on_item_mutate` | host | the holder's, before its prime without the `m_data` pair | replace, but a blob without the pair keeps the stored one (`xrr_se_blob_keep_mdata`): a respawn re-reports every held item before the prime |
| PeerDb `store_inventory` | host | the holder's, held until its prime | already a whole value |

#### Riding fixes

1. `xrr_mutate_avatar_item` returns when `avatar_held_item` finds no client object, after the PeerDb write
   and while the forward still goes. It tests the server parent instead and applies a copy with no client
   object to the CSE (`xrr_item_snapshot_of_se`, `xrr_apply_item_refresh` with no live item), as
   `xrr_apply_item_state` does. The `ADD` arm's `xrr_avatar_holds_item` has the same client-object test:
   such an `ADD` falls through to the promote, which refuses an id already made (from item_sync.md, not
   read in code), so it needs the same server-parent test.
2. An `ADD` for an id the avatar holds writes its blob on the host and is not forwarded; the other peers
   keep the copy they had before the take. The holds arm forwards `INV_F_SE_DATA` with the `ADD`'s blob
   through `xrr_forward_item_state`, sender excluded, when the blob carries the `m_data` pair
   (`xrr_se_blob_states_mdata`). A primed take always does; a respawn's re-report of every held item,
   sent before the prime, never does, so it is not forwarded N items × every peer.

#### Build plan

1. `xrr_read_item_se_data` (`sync/xrr_item_se_data.cpp`): the `apply_mdata` flag becomes a choice of
   halves (whole, se only, m_data only); for an item, prune the se keys the blob lacks after writing the
   received ones; after an apply that carried the `m_data` pair, drop the id from `s_pending_blobs`.
2. The peer build (`xrr_world_rows.cpp`) passes se only; `flush_pending_blobs` passes m_data only and
   moves the vector out before its loop, since the apply now erases from it.
3. `xrr_handle_item_state` (`sync/xrr_item_facts_peer.cpp`): an applied state is also merged into a parked
   parented spawn for the id.
4. `net/xrr_item_intent_send.cpp`: a flush of one id's `pending_parts_resync` entry through
   `host_resync_parts`; `host_transfer_item` calls it when `to_avatar`, before the refresh and the move.
5. `xrr_mutate_avatar_item` and the `ADD` arm of `xrr_handle_inv_item_op`
   (`net/xrr_rpc_player_sync.cpp`): the server-parent test, the CSE apply, the `ADD` forward.
6. `xrr_merge_inv_fields` (`sync/xrr_possession.cpp`) and `on_item_mutate` (`player/xrr_peer_db.cpp`)
   keep the stored blob when the received field is empty.
7. Optional: `peer_hold_item_state` drops the `SE_DATA` exception.
8. Docs in the same commit: item_sync.md ("this half is additive"), world_sync_objects.md (the held-state
   rule and the cut-blob gap), the gates doc's table pointing here.

No wire change: every rule is receiver-side or reuses `ITEM_STATE`. Everything rides protocol 160.

**Scripted tests.** `tools/xrr_test/tests/se_data_replace.lua` †, host + peer, on a box item: the host
writes `a` and `b`, deletes `b`, then `a`, its last se key, and the peer follows each step and announces
the clear; the peer takes the item while the host's `xrr_on_peer_item_take` handler writes a key
(hazard 3; a host gift would not test it, the `GIVE` snapshot carries the write), and the taker has the
key and the host keeps it after the taker's `ADD`; as the holder, the peer writes `a` and `b`, deletes
`b`, then `a`, and the host follows and announces the clear.

Not written: hazard 1 by spread (the host keeps writing a box item while the peer rejoins); riding
fix 2 with `-Peer -Peer2`, inferred not separable, since the taker's next voice converges peer2 within
100 ms anyway. Not expressible: hazard 5 (a parented spawn parked over a present entity), hazard 4's
residual paths, riding fix 1 (an avatar copy with no client object), any crossing that needs network
latency, which the harness cannot inject.

### 2. One notification per applied item

`xrr_on_item_data_applied(id)`, a script callback, fired once after both halves of a blob are stored.

- **Where.** At the end of `xrr_read_item_se_data`, when the m_data half is applied. The a-life build
  pass applies the se half only, so a join-cut item is announced by the second pass, `flush_pending_blobs`
  (`sync/xrr_world_seed.cpp`), unless a live state announced it first. Wiring follows `raise_peer_item_drop`: `xrr_lua_call_safe` into a global
  that `xrr_callbacks.script` turns into `SendScriptCallback`.
- **Thread.** Main thread. `xrr_tick` runs in `CLevel::OnFrame` ahead of `Objects.Update`, so a handler
  runs before that frame's `UpdateCL` and while no worker runs. Own gear is applied in
  `inject_at_world_create`, before the item has a client object: a handler looks the object up and returns
  when there is none.
- **Inside `ApplyingGuard`.** A handler's own `se_save_var` is not voiced. That is the intent: what a
  non-author derives must not travel.
- **Per item, not `(id, key)`.** The blob is the item's whole state, C++ holds no previous value to
  compare, and a mod rebuilds a gun, not a key. `declare`'s `apply` hook stays for a setter with a side
  effect; it is no change notification, since `apply_set` runs every declaration's hook on every applied
  set, changed or not.
- **Is the data there at `weapon_on_net_spawn` during a join?** For a world item of the cut: the se half
  yes, the m_data half no; it arrives at the first live frame (`worldseed::peer_tick`), and its
  notification waits for the m_data prime (`xrr_raise_item_data_applied`, `xrr_item_mdata.script`): before it, a mod that
  copies its table at `load_state` does not see the entry. For own gear both
  are there. For a mid-game creation row or `ITEM_SPAWN` both are there (inferred: the client `net_Spawn`
  is one `net_Queue` drain after the blob is stored). A mod rebuilds in the notification and treats its
  net-spawn build as provisional. The mod has no `weapon_on_net_spawn`; it queues from
  `game_object_on_net_spawn`.

### 3. Voice

- A host write to an NPC's slotted weapon is voiced: `host_voices_item` accepts any NPC-held item for a
  mask of `INV_F_SE_DATA` alone. Why slotted items were excluded was not traced; the mirror stream owns
  their ammo and addon state, which this mask does not carry (inferred).
- A host write to an avatar's item stays unvoiced: the holder is the author.
- A host m_data change off the host actor's inventory needs a `MarkSeObjectDirty(id)` from whoever made
  it. The poll is not widened: it would walk every online item. Left unvoiced it is also deleted at the
  next pickup: the picker's ADD carries its own copy's m_data set, which replaces the host's.

### 4. Engine setters: derived, not carried

Neither the mod nor any mod in the local GAMMA install calls them. No wire field is designed without a
consumer; each is derivable from the item's state on every machine.

| Setter | Finding (`WeaponAK74.cpp` bindings, `Weapon.cpp`, `WeaponMagazined.cpp`) | A consumer does |
| --- | --- | --- |
| `SetShootSound`, `SetFlameParticles`, `SetSmokeParticles`, `SetLightShotDisabled` | not saved; reset by every `CWeaponMagazined::InitAddons`, which xrRazom itself runs from `XrrItemSnapshot::apply_to` and `apply_addons`. A remote shot plays the observer's own copy's sound (`fire_mirror_shells` → `OnShot`), which is also what the host's NPCs hear | re-apply from state in the notification; a hook after `InitAddons` is owed when the first consumer appears |
| `SetSilencerName` | not saved; accepted only while detached or inside `_G.CWeapon_NetSpawn`. `xrr_route_container_addon_detach` compares the live name locally and sends the addon type, so the host detaches whatever its own copy names | derive in `CWeapon_NetSpawn` on every machine |
| `SetAmmoMagSize` | `iMagazineSize` is on no wire and in no save; reset by `Load`, upgrades and `PerformSwitchGL` | derive; the count is synced and not clamped to the size |
| `SetAmmoType(string)`, `set_ammo_type` | `m_ammoType` is saved and synced, but these skip `xrr_on_item_ammo_set`, so a type change on a host-voiced item waits for the next elapsed set | one call in `SetAmmoType_Script` and `CScriptGameObject::SetAmmoType`, when a consumer appears |
| `use_engine_attachments`, `handle_zoom_parameters` | config only, read in `CWeapon::Load` | nothing |

### Scope identity

Decided (user, 2026-12-03): the scope's section travels beside its index. The alternative, a mod patch
that gives every machine the host's order, has no channel that reaches a peer before its weapons load
except the MCM authority overlay, which is not meant for it. The orders differ today with the mod and no
host save: a new-game host has the default order, a peer with saved m_data the mod's release order.

`scope_index` is `CWeapon::m_cur_scope`, an index into `m_scopes`, built in `CWeapon::Load` from
`scopes_sect`. `owc_scope_groups.apply` rewrites each weapon section's `scopes_sect` in the system ini: with
a saved list (`m_data.owc_scope_lists`) in that list's order, new scopes appended sorted; without one, in
config order then sorted. Without a save the order is a function of the configs alone. A host with a save
and a peer without one can map one index to two scopes (inferred).

Built: every carrier of `scope_index` carries the section it names beside it (the snapshot codecs,
`INV_F_ADDON_STATE`, the equipped-weapon writer, the PeerDb record v20), and a row carries the section
after its flags byte (`XRR_ROW_SCOPE`). The live weapon's own `m_scopes` is the authority, the one list
that holds this machine's order and its upgrades. A snapshot on a live weapon resolves in
`apply_weapon_addons` (`sync/xrr_item_snapshot.cpp`). For a weapon with no live object,
`xrr_queue_scope_section` writes the index from the config list into the record where that list is
knowable and keeps the section in a per-world map; `CWeapon::net_Spawn` takes it once
(`xrr_take_pending_scope`), after the upgrades are installed and before the optic is built. The per-path
table is in [item_sync.md](../../guides/item_sync.md#modular-scopes) †. A payload change, so a protocol
bump.

Known gaps †: the map is not saved, so a host save written before the weapon comes online keeps the
sender's index for an upgraded modular weapon or a section the config list lacks; a modular weapon's
entry 0 is read as "no optic" (true of MAS's `placeholder` convention, not enforced by the engine); a
weapon in hands whose scope is re-pointed shows no optic model until the next HUD attach; no scripted
test reaches `xrr_take_pending_scope`.

Rejected: sending the host's `owc_scope_lists` to peers as a world key (`xrr_world_mdata`). That channel
applies on change in a live world (`xrr_world_mdata_apply`), and a weapon builds `m_scopes` once, in
`Load`; a list that lands after the first weapon loaded leaves that weapon on the old order (inferred:
when the first world keys land relative to the world build was not traced).

### 5. The mod's patch: `mod_patches/xrr_patch_tacticoolness.script`

| Part | Change |
| --- | --- |
| Declarations | `owc_rail_place`, `owc_rail_adapter`, `owc_rail_adapter_height`, `owc_rail_gl_sight`, `owc_rail_magnifier`, `owc_magnifier_states`, `owc_laser_states`, `owc_model_variants_per_gun`, `owc_model_variants_secondary_rds_per_gun`. No `apply` hooks |
| Rebuild | On `xrr_on_item_data_applied`: `owc_weapon_cache.mark(id, "addons")` (the reason `owc_rail_main_sight` syncs on) and, `queue` being a file local, the module's `pending` table it writes |
| One writer | Off the author, `owc_rail_place.give_back` returns without creating, and the rebuild's re-place writes are left to be overwritten by the author's next blob. The author is the local actor for a gun in its inventory, the host for the rest. `give_back` takes no gun, so the patch brackets the two entry points that reach it for a foreign gun: `owc_world_twins.refresh` and `owc_rail_main_sight.sync`, which the cache listener runs for the notification's mark and for every `"load"` mark |
| Ownership | `owc_world_twins.npc_owned` also accepts an avatar (`XrrPlayers():IsPlayerDummy(parent:id())`); it tests `IsStalker`, so today `refresh` strips a teammate's gun. `owc_rail_place.npc_gun` already reads an avatar as an NPC; its `attach_pending` release is covered by the row above |
| Host-only rolls | `owc_native_scopes.npc_update` (`give_scope` and `put_mount` roll with `math.random`; it also runs `owc_rail_defaults.check` for an NPC's gun) runs on the host only already, a file local. The patch marks the gun dirty at the roll's only itemless write, `owc_rail_adapter.place_section` and `unplace`. It works from guns noted during an NPC's loadout (`note_weapon`), so an avatar's gun is not among them (inferred) |
| HUD children | `owc_optics.ensure_optic_visual`, `ensure_rail_child` and `ensure_irons_child` have no held test, and are file locals: the patch wraps their six public entry points (`refresh_optic_visual`, `refresh_adapter_visual`, `refresh_magnifier_visual`, `refresh_gl_sight_visual`, `sync_3dss_irons`, `sync_standard_irons`), which return false for a gun outside the local actor's inventory. The first attachment of any type on a `CHudItem` already loads its HUD model (`CGameObject::add_attachment` → `CHudItem::add_visual_callback` → `HudItemData`), so the patch saves the child models, not that load |
| Battery | The 250 ms `utlf_battery` drain write is voiced on toggle and every 10 s, not per write: each voice sends the gun's whole blob to every peer. The writers are file locals, so the patch registers a value filter with `xrr_patch_se_store.hold_voice`; it ignores a gun this machine does not author, so a received write neither stamps the window nor owes a voice |

Left as it is: `owc_world_twins.layout` builds no flashlight and no bipod twin, so a teammate's gun shows
neither; key types in `owc_model_variants`, `owc_magnifier` and `owc_laser_controls`, which do not
normalise ids at load (a string-keyed entry would capture as nil, a delete; whether marshal ever yields
one was not traced). 3DSS keeps its own per-weapon table (`m_data.scripted_canted_irons`) and needs its
own declaration.

## Layer 2: the World relay

Not built and in no build order: no mod read needs it. Kept as the design to start from.

### Thread safety

**Can a visbox callback walk an attachment map on a worker while the main thread edits it? No. It can
while Lua on `GameThread` edits it**, and that is an upstream race the relay neither causes nor fixes.

- `CRenderDevice::on_idle` runs `FrameMove` on the main thread (every `UpdateCL`, serially, and
  `xrr_tick`), then starts `CalculateBonesThread` and `GameThread`, renders on the main thread, and joins.
- `update_visbox`, `update_visbox_hud` and `update_visbox_attachment` run inside
  `CKinematics::CalculateBones`, under that skeleton's `UCalc_Mutex`, on whichever thread computes the
  bones. The mutex does not cover `m_script_attachments`, `m_children` or `m_visual_callback`.
- The bones worker reaches only spatially registered objects: bodies, ground items, level-parented
  attachments. A held weapon is unregistered (`CObject::H_SetParent`).
- An edit made in `FrameMove` is separated from both workers by the join. Every xrRazom edit is there
  (`xrr_attach_prop`, the dispatch, the ticks).
- An edit made by Lua on `GameThread` (a binder `update()` under `mt_scheduler`, a physics contact
  callback) races the bones worker for a registered owner and the main thread's render for any owner;
  `CGameObject::remove_child` also deletes before it erases. Whether a shipped mod edits attachments from
  there is not known.

So a second map costs nothing in safety as long as it is written and read in `FrameMove` and the main
thread's render only.

### Design

- **Author.** The item's author, as in layer 1. Stage 1: a player's held and slotted guns. Stage 2: the
  host's NPC guns and ground items. A player's body waits for a consumer: no mod read keeps a World
  attachment on the actor.
- **Capture, no Lua per frame and no engine hook in stage 1.** In `xrr_tick`, at about 4 Hz, the local
  actor's slotted items are walked; each one's World nodes are hashed and sent on a change, an emptied
  item sending an empty tree. Walking finds attachments made before the session began, which a hook in
  `add_attachment` would miss. Stage 2 has too many owners to walk: there `CGameObject::add_attachment`
  records the owner's id through one bridge call into a lock-guarded set (the call may come from
  `GameThread`), in a session or not.
- **Wire: a field of the item's state, not a message.** A tree blob under a new `INV_F_*` bit rides
  `ITEM_STATE` and MUTATE, and so gets the author rule, the host's forward, parked states and the id for
  free: an avatar's gun has the same item id on every machine, so no netid mapping is needed. The `u16`
  mask (`core/xrr_item_wire.h`) has bits free above `INV_F_ATTACHED`; `INV_F_SE_DATA` stays the field
  read last. Per node: name, model, parent bone by name, position, rotation, origin, scale, hidden bones,
  texture overrides, motion name; roughly 150 to 200 bytes. Caps: 24 nodes, depth 3, 4 KB; a tree past a
  cap is not sent, and logged once. A protocol bump.
- **Receiver.** A side table in xrRazom keyed by item id, apart from `m_script_attachments`, so Lua never
  sees, replaces or removes a relayed node. The relay constructs and owns the nodes in `xrr_tick` when the
  object is online and never passes them to `add_attachment`, so no HUD model is loaded for them; it drops
  them at `net_Destroy` and keeps the spec, so the tree survives an offline switch. Engine hooks, one
  bridge call each, no-ops without a tree: `CGameObject::RenderAttachments`, `CGameObject::UpdateCL`,
  `CGameObject::net_Destroy`, `CUI3dStatic::QueueVisuals`; the visbox merge is a callback the relay
  registers itself (`add_visual_callback`).
- **Instead of, by name.** An object with a relayed tree does not draw its own Lua's World attachments,
  except those under an opted-out prefix (below): the same mod on both machines would otherwise draw
  everything twice.
- **Lifetime.** Sent to a joiner after the cut, from the host's table. Cleared when the id is released,
  when the receiver becomes the holder, and when the item leaves its author's inventory: until stage 2 the
  host states nothing for a ground gun, so receivers go back to what their own Lua draws.
- **Missing models.** `::Render->model_Create` is fatal on a missing file and `script_attachment::LoadModel`
  asserts a skinned model. Each model name is checked once with `models_Exists` (which loads it); a node
  that fails is skipped and logged once. A file that exists but is not skinned on the receiver stays fatal
  (inferred: needs differing meshes under one name).
- **Opt-out.** A mod patch names attachment-name prefixes, once at `on_game_start`: the capture skips
  them and the receiver keeps drawing its own. The mod's patch names `owc_world_`: with layer 1 its own
  rebuild draws a remote gun from state. The price is what that rebuild lacks, the flashlight and bipod
  twins.

### Not carried

HUD and camera children (their skeleton is not the world model's; the mod ships over 900 world meshes
for that reason), lights, script UI, userdata, Lua bone callbacks and their poses, motion phase (no
getter; a relayed motion starts when it arrives), model instances, physics and collision, and
level-parented attachments. Sampled bone poses need an unreliable channel and wait for a consumer.

## Open

- The alias between `xrr_item_mdata` and a module that copies in `load_state`, on a host save load with
  peers connected.
- Why `host_voices_item` leaves out slotted NPC items.
- Whether a `xrr_handle_item_state` call site can carry a blob older than one already applied (open in
  S3 as well); under replace an old blob deletes.
- A flashlight and a bipod twin in `owc_world_twins.layout`, so a teammate's gun shows them: a mod
  feature, not decided.
- Upstream, recorded and not fixed here: the `GameThread` race above, `remove_child`'s delete before
  erase, and Lua run inside `CGameObject::UpdateCL`'s walk of the map (a motion-end callback that removes
  a sibling).

## Order and gates

Scripted tests are `tools/xrr_test/tests/*.lua`, host + peer unless named `_3p`. Those that need
attachment state use a fixture script in the test, not the mod: it consumes an item into a se key and a
declared m_data key and gives it back on detach.

1. **S3 and its rows.** `se_data_replace.lua` as S3 specifies it, plus `se_data_forward_delete_3p.lua`:
   peer A deletes a key on its own gun; the host and peer B lose it; the same with A's avatar offline on
   the host.
2. **Notification, voice and the scope section.** `scope_section.lua`: with `scopes_sect` reordered on
   the peer alone, a scope attached on the host is the same section on the peer, and the reverse, for a
   gun in a box and for the gun an avatar holds. `item_data_host_write_pickup.lua`: the host writes both
   stores on a box gun and on an NPC's gun, the peer takes it, and the state is equal on both.
   `item_data_applied.lua`: one callback per applied blob, both halves
   readable inside it, for a box item, a given item, and after a rejoin (`reloads`).
   `item_data_npc_slot.lua`: a host write on an NPC's slotted gun reaches the peer.
3. **Item round trip.** `attach_install_detach.lua` and `_3p`: install and detach on the host and on a
   peer, then drop, pick up by the other player, box, give, rejoin, save and load. On every machine the
   item count is unchanged and the state equal.
4. **The mod's patch.** Needs the mod in a GAMMA environment. Host + 2 peers by eye: every kind installed
   and detached on each machine; a teammate's gun shows its rail set; an NPC's rolled scope is the same on
   all three; no item appears or vanishes over drop, loot, trade, rejoin; a scope picked on the host is the
   same scope on a peer with no save. Bytes per second with the light on.
