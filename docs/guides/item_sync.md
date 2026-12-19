# Item sync: the items players hold, move and loot

How an item keeps one identity and one state across machines while players carry, drop, give, trade
and loot it. Read [world_sync_objects.md](world_sync_objects.md) first: it covers how every
non-creature item reaches a peer (rows, creation rows, item facts, `CONTAINER_OPEN` /
`CONTAINER_READY`). This guide starts where that one stops: what an item carries, how a peer acts on
items, and how the peer's own inventory survives. Engine and vanilla item rules (condition
authorities, upgrades, addons, ammo order) are in
[alife-objects-ids.md](../engine/alife-objects-ids.md#items) and are not repeated here. Mod authors
want [modding_guide.md](modding_guide.md) §4.6 and §5.7.

Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise. Lua scripts are in
`xrRazom/gamedata/scripts/`.

**In short:** an item has one id, the host's, for its whole life. The host holds every item,
including each peer's inventory, which sits on the peer's avatar as real entities. A peer never takes
a host item by itself: it sends an `ITEM_INTENT`, and the host moves the real entity, which then
reaches every peer as an item fact. What a peer moves out of its own inventory it moves first and
reports after. Wherever an item is created from data, it is built from an `XrrItemSnapshot`, baked
into the spawn first and finished after it comes online.

## Contents

- [Identity](#identity) — host ids, the peer's lease, ids kept across rejoin and load
- [Possession on the host](#possession-on-the-host) — the transfer, the avatar's real inventory,
  death settlement
- [What an item carries](#what-an-item-carries) — `XrrItemSnapshot`, which items ride the channels,
  runtime explosives, bake then apply, ammo, scopes, the attached flag, fire and launcher mode, se
  data and m_data riders, parts
- [The peer's own inventory](#the-peers-own-inventory) — reports, PeerDb, restore
- [Peer actions on items](#peer-actions-on-items) — the intent ops, routing, takes, drops, gifts,
  money, container-held writes, how a peer applies host moves
- [Bolts](#bolts)
- [Containers and loot](#containers-and-loot) — stash reads, contents across the offline switch,
  corpse loot, mutant loot, traders, a dead player's body
- [Rules](#rules)
- [Decisions that stand](#decisions-that-stand)
- [Logs and debugging](#logs-and-debugging)
- [Known gaps](#known-gaps)

## Identity

**One id per item, minted by the host.** A peer mints ids only for items it creates in its own
inventory, and only from a block the host leased to it.

### The lease

The host leases each peer a block of `LEASE_INITIAL` (512) ids (`core/xrr_id_space.h`). The peer asks
for a refill when its pool falls to half. All three hand-out paths go through `host_mint_into_lease`:
- `host_mint_lease_inline`, inside the level send (`net/xrr_net_send_level.cpp`);
- `host_grant_lease`, at `CLIENT_READY` (`net/xrr_rpc_join.cpp`), but only when the peer has no lease
  yet (`host_has_lease`): a re-grant would free ids the peer holds, so the grant is skipped with
  `already holds its LOAD_LEVEL lease — CLIENT_READY grant skipped`;
- `host_refill_lease`, on the peer's request.

Lease and possession mints stop `HOST_ID_RESERVE` (1024) ids short of the generator's end, so vanilla
mints keep a reserve (`host_free_id_count`, `host_mint_possession_id`, `core/xrr_id_space.cpp`).

**The first lease rides the `WORLD_CREATE` head** (`xrr_level_send_world_create`); `ID_LEASE_GRANT`
carries refills and the `CLIENT_READY` fallback. The peer stashes the head's lease (`peer_stash_lease`)
and applies it from `peer_prepare_world_ids`, after the world-generation bump and before its first fresh
mint.

**A grant is reserved on receipt** (`peer_apply_lease_grant`): each id goes through `PerformIDgen`, and
an id already taken locally is dropped with `lease grant: id … already taken locally — dropped`. A pool
stamped with an older world generation is discarded first, without freeing its ids.

**One refill in flight.** `xrr_lease_draw` asks when the pool is below `REFILL_AT` (`LEASE_INITIAL / 2`)
and no refill is in flight: `ID_LEASE_REFILL` with wanted = `LEASE_INITIAL` minus the pool. Any applied
grant clears the latch. The host answers nothing when it holds no lease record for the peer or has no free
ids, so a refill unanswered after `REFILL_RETRY_FRAMES` (1200 frames) is asked again †. The host (`xrr_handle_id_lease_refill`) takes the peer's identity from the sending
connection, never from the payload's netid (a mismatch is logged, `using the sender`). `host_refill_lease`
clamps the count to `LEASE_INITIAL`, and `host_mint_into_lease` caps it at the host's free ids (`short
grant`).

A lease is freed when its peer disconnects, at a host save load and when the session ends. The host
never revokes an id from the peer's pool: `ID_LEASE_GRANT` carries a count and ids, with no revoke.

**A host save load frees every lease** (`reset_for_save_load`, `net/xrr_net_level_change.cpp`), while
the generator being left is still alive †. Each is superseded: a peer sent `SESSION_RESET` has left
the roster, a `DETACH` peer clears its pool when the `LOAD_LEVEL` unloads its world
(`leave_live_world` → `peer_clear_lease_pool`) and gets a fresh lease in the notify's
`WORLD_CREATE`, and a peer kept on the faction screen holds none: a lease is minted only into a
`WORLD_CREATE` (`xrr_level_send_world_create`) or at `CLIENT_READY`, and both follow its character
select, which `handle_peer_character_select` holds while the world is being replaced (until
`XrrHostTransition::settled()`) †.

**A transition's lease survives the host's world reload.** The host re-takes every leased id at the
generator-rebuild seam, `xrr_on_alife_ids_restored` (`net/xrr_net_level_change.cpp`, through
`host_reserve_lease_records_after_load`). It is called from `CALifeStorageManager::load` right after
every saved entity's id is re-taken and before `registry().load` and the `on_register()` pass, and from
`CALifeUpdateManager::new_game` after `spawn_new_objects()`. At that instant the generator holds
exactly the saved entities, and no fresh mint has run yet. No leased id can be lost there: the
transition's lease was minted inline from the world being left, and that world's save was written
while those ids were reserved, so no saved entity sits on one. A save load reaches the seam with no
lease left to re-take.

A lost id is logged (see [Logs](#logs-and-debugging)). `host_audit_lease_records("alife load")`,
called from `xrr_on_alife_load`, checks afterwards that every leased id is still reserved.

### Peer-held items keep their ids

Across rejoin, host save load and level transition, each peer-held item keeps its id. PeerDb is the
only id record (`player/xrr_peer_data.h`): `PeerPlayerData::inventory`, keyed by id and persisted, and
`reserved`, an in-memory set of generator marks. A mark is a recorded id that no entity holds.

Every re-take goes through one helper, `retake_recorded_gear_ids` (`sync/xrr_possession.cpp`). Per
entry: an id already in `reserved` counts as held; a bolt is skipped while `bolts_await_report` is set
([Bolts](#bolts)); an id the world already owns is logged with its occupant (at most 8 lines) and left
alone; otherwise the id is taken (`PerformIDgen`) and marked. Keys above 0xFFFF are skipped.

The seams, in the order a session meets them:
1. **Disconnect** (`XrrNetManager::unregister_peer`, `net/xrr_net_manager.cpp`): the avatar is destroyed
   (`xrr_proxy_release`), `mark_disconnected` stamps `last_seen`, the lease is freed, then
   `xrr_reserve_gear_ids_at_disconnect` re-takes the recorded ids, and only then is the peer removed.
   The re-take runs after the lease free so a recorded id drawn from the pool is kept, and before
   `remove_peer` so the nickname still resolves.
2. **A-life load** (`xrr_on_alife_ids_restored`, at the same seam as the lease): PeerDb is reloaded
   from the sidecar (or kept live on a level transition), every old mark is forgotten
   (`xrr_forget_gear_reservations`), `xrr_reserve_gear_ids_after_load` re-takes the gear, and only then
   are the leases re-taken. Gear goes before the lease because a lost lease id is cheap and a lost gear
   id re-keys an item.
3. **The gate on that re-take is world history, not the session:** it runs on any machine that is not
   a session peer (host or solo) when the sidecar has any character
   (`!xrr_is_peer_session() && peer_db().has_any_character()`). The load that starts a hosting
   session runs before the session exists, so a session gate would reserve nothing after quit →
   relaunch → load → host. A single-player world has no sidecar characters and never reaches it.
4. **Order and floor.** Characters only, connected peers first, then the others by `last_seen`,
   newest first. `last_seen` is host game time, stamped at disconnect and for every connected peer at
   `xrr_on_alife_save`. Before each peer it checks the free ids against the floor,
   `xrr_gear_reserve_floor()` = (max players + 1) × `LEASE_INITIAL`; a peer is never split, and once
   free ids are below the floor every remaining peer is skipped with a `skipped at floor` line. A skipped peer's items get new ids when it next
   joins.
5. **`CLIENT_READY`**: `xrr_reserve_recorded_gear_ids` runs before the lease grant, so the grant cannot
   hand out a recorded id. On every path the other seams cover it re-reserves nothing; it is a second
   chance.
6. **World-create serve** (`xrr_serve_peer_gear_ids`, called from the level send before the inline
   lease mint): it clears `bolts_await_report` and re-takes first, so a fresh mint cannot take a later
   entry's free id. It keeps each entry whose id is marked, or that this peer's live avatar already
   holds with the same section (a same-level host transition sends the bundle while the avatar still
   holds everything). The rest are re-keyed onto `host_mint_possession_id`, and the bundle carries the
   new id, so the peer learns it; only host-side script state holding the old id goes stale. Orphan
   marks are freed last.
7. **Materialise** (`host_materialize_avatar_inventory`) creates the avatar's items at their recorded
   ids: a marked id is freed and spawned at; an id in this peer's lease is consumed for the spawn; any
   other free id is spawned at directly; an id the loaded world owns is left in PeerDb only
   (`NOT materialised`), never minted fresh. An entry whose spawn fails is dropped from PeerDb.
8. **Session end** (`xrr_drop_all_gear_reservations`) frees only the marks no PeerDb entry names. The
   named marks outlive the session, so solo play between two hosting sessions of one world cannot mint
   them. This is safe only because every a-life load forgets the marks first.

On the peer, `XrrPendingRestore::inject_at_world_create` (`player/xrr_pending_restore.cpp`) adopts each
served id. A failed adopt is the only remaining place a peer mints an item without the host's id.

A first-ever character's starting kit (`PEER_CHARACTER_SELECT`) is keyed from `0x10000` upward
(`synth_id`, `net/xrr_rpc_join.cpp`), above every u16, so the serve mints every entry; the wire never
sees such a key.

Why the marks of a replaced generator are forgotten, never freed, is in
[alife-objects-ids.md](../engine/alife-objects-ids.md#ids).

**No path mints a fresh id for an item that already exists.** A peer's drop, sale or gift moves the
host's entity. The host spawns an item for a peer only when no entity stands behind the id: an item
the peer made itself and has not reported yet. `xrr_promote_leased_id` spawns it at the peer's id,
leased or free, never at a new one, and returns nothing when the id is taken.

## Possession on the host

### The transfer

`xrr_transfer_item` (`sync/xrr_possession.cpp`) moves a live item through vanilla's ownership events
(table in [xrr_sync_reference.md](xrr_sync_reference.md#possession-transfer-events)):
- It reads the current parent from the server entity (`ID_Parent`), never `H_Parent()`: two moves in
  one dispatch drain would read the stale client parent
  ([alife-objects-ids.md](../engine/alife-objects-ids.md) has the frame lag).
- A refresh snapshot, when given, is applied to the server entity and the live object before the move
  becomes visible (`xrr_apply_item_refresh`).
- It owns `flCanSave`: off into an avatar, on anywhere else.
- Into the world it sends only the reject: the holder's engine drop throws the shell, as in single
  player. The server entity takes the live holder's position, level vertex and game vertex, because nothing
  refreshes the vertices of the avatar entity vanilla's detach copies from †.
- Between owners (`GE_TRADE_SELL` then `GE_TRADE_BUY`) the item is briefly free-standing; a peer that
  already made the move locally is spared the echo (`xrr_suppress_world_item`).
- It updates PeerDb for both avatars at the moment of the move.

### The avatar's real inventory

The avatar holds the peer's gear as real host entities, spawned at their recorded ids. Each has
`flCanSave` off (the avatar is never saved, so a saved child would dangle), and the owner is excluded
from the creation fact.

- **Materialise waits for the avatar.** `xrr_queue_avatar_materialize` (from `net/xrr_rpc_join.cpp`)
  queues it at `CLIENT_READY`, and `xrr_tick_possession` drains it once the avatar's client object
  exists, with no deadline †. The entry drops when the avatar is no longer that player's
  (`dummies().avatar_id`) and at world teardown; the next `CLIENT_READY` re-queues. While it waits, and for `GEAR_INFLIGHT_MS` (3 s) after, `xrr_avatar_gear_pending` keeps the
  weapon-arm drain from fallback-spawning into an empty hand.
- **`ADD`** for an id the avatar does not hold promotes the peer's new item into the avatar at the
  peer's id, or not at all (`xrr_promote_peer_item_into_avatar`, from `xrr_handle_inv_item_op`,
  `net/xrr_rpc_player_sync.cpp`). It refuses untracked sections, an id another channel already made, a
  join-bundle reservation, and an id that is neither leased nor free; the peer then keeps its item and
  the avatar does not. Bolts never promote here. When the avatar already holds the id (a routed take),
  the `ADD` only writes the peer's se-data blob onto it (`apply_se_data_to_cse`).
- **`MUTATE`** is applied to the avatar's entity too, except `SLOT` and `PLACE`, which the equip
  channel owns (`xrr_mutate_avatar_item`).
- **`REMOVE`** destroys the entity only while its server parent is still this peer's avatar
  (`xrr_destroy_avatar_item`). The reason byte (`XrrInvRemoveReason`) is telemetry, so a `REMOVE` after
  a `DROP` is a no-op: the drop already re-homed the entity. When the client parent lags the server one,
  the destroy waits up to `AVATAR_DROP_WAIT_FRAMES` (4) and is logged if the avatar never took it.
- **`PLAYER_INVENTORY`**, the full report, replaces the PeerDb record wholesale
  (`XrrPeerDb::store_inventory`, `player/xrr_peer_db.cpp`). The peer keeps an owed report armed
  (`inv_force_send`) and re-sends it each tick until a send goes (`xrr_player_inventory_tick`) †.

Untracked items are covered in [Which items ride the channels](#which-items-ride-the-channels).

### Death settlement

A dead peer keeps its gear: it comes back from PeerDb on the rejoin. Anything taken off the avatar's
body in between is settled out of PeerDb, so it does not also restore.
`xrServer::Process_event_reject` (`xrServer_process_event_reject.cpp`) calls
`xrr_note_avatar_item_reject`, which queues the id for a dead avatar; `xrr_tick_possession` decides a
frame later. If the server entity still exists, the item was looted and its PeerDb entry is erased. If
it is gone, it was a destroy cascade (rejoin, teardown) and the entry is kept.
`xrr_possession_end_objects` drops undecided entries at world teardown, with the pending
materializes and gear marks. The loot window shows a dead
player's body as empty ([below](#a-dead-players-body)), so settlement is reached mainly by host
scripts that move items off the avatar.

## What an item carries

### The snapshot

`XrrItemSnapshot` (`sync/xrr_item_snapshot.h`) is the one description of an item's state. Every
channel that hands over a whole item uses it: intents, gifts, PeerDb records, restores, container
writes. It starts with `item_id` (0xFFFF when the identity is not shared; `from_item` sets the object's
id). Most of its fields have an `InvFieldMask` bit (`core/xrr_item_wire.h`) that carries the same field as
a delta. One codec reads and writes the fields for every message (`xrr_read_inv_fields` /
`xrr_write_inv_fields`, `sync/xrr_possession.cpp`).

| Field | Bit | Source on the item |
|---|---|---|
| `condition` | `INV_F_CONDITION` | `CInventoryItem` condition |
| `ammo_count` | `INV_F_COUNT` | a `CWeaponAmmo` box's stack |
| `ammo_elapsed`, `ammo_type` | `INV_F_AMMO_ELAPSED`, `INV_F_AMMO_TYPE` | a weapon's loaded rounds and `m_ammoType` |
| `remaining_uses` | `INV_F_REMAINING_USES` | an eatable's uses |
| `addon_state`, `scope_index`, `scope_section` | `INV_F_ADDON_STATE` (three bytes without a scope) | addon flags, `m_cur_scope` and the `m_scopes` entry it names |
| `gl_grenades` | `INV_F_GL_GRENADES` | the underbarrel launcher, packed `type << 6 \| count` |
| `upgrades` | `INV_F_UPGRADES` | the installed upgrade list |
| `se_data_blob` | `INV_F_SE_DATA` | the item's Lua data (below); always last on the wire |
| `attached` | `INV_F_ATTACHED` | bone-attached to its NPC owner (below) |
| `instance_record` | `INV_F_INSTANCE` | the engine's per-item instance record, as bytes ([below](#the-instance-record)) |
| `fire_mode`, `gl_mode` | none | the weapon's fire mode and launcher mode |

The delta has three bits with no snapshot field: `INV_F_SLOT`, `INV_F_PLACE` (where the owner keeps
the item) and `INV_F_FIXED` (a pinned physics shell).

**An offline item's condition is resolved, not read off the CSE.** A plain degradable item's CSE
keeps its spawn condition, and vanilla carries the real one in `bind_item`'s m_data table
([engine](../engine/alife-objects-ids.md#items)). On the host, `xrr_item_condition_of_se` returns the
live object's value, else that table's, else the CSE's; a peer's CSE is host-fed, so a peer reads only
the live object and the CSE. The table is m_data's until the binder's `load_state` aliases it, and the
module's own in a game never saved or loaded. `xrr_item_snapshot_of_se` uses it, and every host row
write bakes it into the host CSE; the cut's `refresh:` log line counts the values a table corrected.
Without that, an item the cut sends from a loaded save (a stashed multitool or swiss knife) arrives
on the peer at full condition. `item_condition` is not in the peer's m_data manifest, so the peer's
own `bind_item` has no entry for a host item and nothing corrects it later. Devices are resolved the
same way from `item_device`'s `m_data.device_condition` (`xrr_item_saved_condition`). Multi-use items
are skipped: `bind_item` keeps their uses, not their condition.

**A fact for a copy with no client object also writes those tables.** The binder restores
`bind_item.item_uses` / `item_condition` (and `item_device.dev_condition`) at the item's first update
after every spawn, over whatever the record and `client_data` gave it. So `xrr_apply_item_state`
(`sync/xrr_possession.cpp`), for a copy with no client object, calls
`xrr_item_write_binder_tables` (`sync/xrr_item_facts.cpp`), which makes one Lua call,
`xrr_item_saved_set(id, uses, condition)` (`xrr_item_mdata.script`), per fact and only when the mask
carries `REMAINING_USES` (nonzero) or `CONDITION` for a plain degradable item (the class filter of
`xrr_item_condition_of_se`, so a weapon's condition tick never reaches Lua) †:
- **Uses** are written as the `item_remaining_uses` rider's single-key store would write them (the
  entry, its apply hook, the poll baseline). Uses have no record home, so this entry is what the
  copy comes online with. Unlike `xrr_item_mdata_apply`, nothing else is touched: that one applies
  a complete set and deletes every declared key it omits.
- **Condition** overwrites only an entry that exists, in m_data's table and in the module's own: an
  entry exists only once a binder ran here, and a stale one would undo the record write at the next
  first update. An offline item that never had a binder here comes online with the record's condition.

**A copy online with no client object replays the fact once the object exists.** The engine builds
the spawn packet at the online edge (`CLevel::ProcessPrefetchEvents` holds it until
`ProcessSpawnEvents`), so a record write after that never reaches the client object, and a copy that
never had a binder has no table entry to correct it. GAMMA's `itms_manager.ItemProcessor` sets the
condition of fresh corpse loot one tick after its creation, which lands in that window. The peer's
`ITEM_STATE` handler (`xrr_handle_item_state`, `sync/xrr_item_facts_peer.cpp`) applies such a fact
to the record as above and also queues its mask and diff (`pending_states`, minus `SE_DATA` and
`ATTACHED`, which have their own homes). The tick replays them in arrival order through
`xrr_apply_item_state` once the client object exists; the live apply merges only the stated fields
onto the object. If a later fact arrives once the copy is no longer awaiting a client spawn, any
queued entries for its id are flushed first (replayed onto a live object, or discarded if offline,
released, or recycled), and a newer `ITEM_SPAWN` or `ITEM_REMOVE` drops them so an older replay
never lands over a fresher fact. An entry waits 120 frames, re-armed while the spawn is still queued
(`xrr_client_spawn_queued`), and is dropped when the entity is released, wears another section, or
goes offline (its record already holds the state) †. The host's own copies are not covered: the
container write to a host copy whose client spawn is still queued reaches only the record.

The peer's `ITEM_STATE` handler reaches the table write for an offline copy, and so do held states
replayed after a parked creation row lands. On the host the container write (`XRR_INTENT_CONTAINER_MUTATE`,
`net/xrr_rpc_npc_trade.cpp`) to an item offline on the host reaches it for condition; a uses write
there is still refused (`offline on host — uses write dropped`).

Two constructors matter. `from_item(itm)` captures everything, the Lua blob included.
`matcher_of(itm)` captures without the blob, for an item this machine does not hold (container detach
and unload, trade `BUY`). Only the item's holder may send its blob. The blob's m_data part is a
complete set, so a blob captured on another machine would delete the entries that machine lacks.

Three converters copy a PeerDb item into a snapshot (`snapshot_of` in `sync/xrr_possession.cpp`,
`bundle_snapshot` in `player/xrr_pending_restore.cpp`, `xrr_peer_item_from_snapshot`), and the sidecar
has its own field order (`XrrPeerDb::save`). A new snapshot field goes into each of them.

### Which items ride the channels

- **Untracked** sections are `release_on_first_update` (transient: `device_pda`, FDDA's
  `items_anm_dummy`) or have no `cform` (`items_anm_dummy`, vanilla `device_flare`)
  (`xrr_section_is_untracked`, `sync/xrr_possession.cpp`, cached per section). Every peer → host seam
  (drop, take, voice, container write, avatar promotion) and every PeerDb write refuses them, so a take
  and its drop always agree.
- **Withheld from peers** (`xrr_item_withheld_from_peers`, `sync/xrr_item_facts_host.cpp`): a transient
  item anywhere, and a cform-less item on the ground, where AI vision dereferences its missing
  `CFORM()` in `Feel::Vision::o_new`. The same rule decides spawns and states, so they never disagree.
- **Everything else rides the normal channels**, `anim_item` props included (guitar, harmonica,
  cigarette, radio): a peer can carry and keep them, and an NPC's prop is an ordinary item fact. Bolts
  pass both rules.

`anim_item` survives only as a draw test for the avatar's hands (`avatar_can_hold`,
`player/xrr_player_sync.cpp`; see [player_sync.md](player_sync.md)).

### Runtime explosives

**Membership is by origin.** A parentless explosive rides the world channel only when it was minted at
runtime (`m_tSpawnID == -1`, `xrr_item_rides_world_channel`, `sync/xrr_item_facts_host.cpp`). A saveable
mint becomes a creation row; an unsaved one goes as `ITEM_SPAWN` at its online edge
(`xrr_on_world_item_online`, unless rows carry its root). So a player-dropped runtime explosive
(`explo_metalcan_powder`) rides too.

**A peer never explodes one itself.** `CScriptGameObject::explode` returns on a peer for a
`CExplosiveItem` (`xrr_is_explosive_item`); grenades and cars are not covered by that gate.

**The host's explosion replays on the peer.** `CExplosive::OnEvent(GE_GRENADE_EXPLODE)` on the host sends
`EXPLOSIVE_EXPLODE` (`xrr_on_explosive_exploded`, `sync/xrr_destroyable_sync.cpp`), for a
`CExplosiveItem` or a `CCar`. The peer (`xrr_handle_explosive_explode`) replays at once when the object
resolves. Otherwise it parks a `PendingExplosion`, fingerprinted by section, if the server entity is
online or a runtime mint; an offline all.spawn barrel is dropped silently. `xrr_tick_pending_explosions`
drains the queue through `xrr_drain_deferred` for up to 600 frames (`dropped after N frames`; a section
change logs `now […], not […] — dropped`). `replay_explosion` sets `s_peer_explosion_in_progress` (a car
runs `CCar::xrr_explode` first) and calls `xrr_force_explode_object`, which runs
`GE_GRENADE_EXPLODE` synchronously; while the flag is set `CExplosive::Explode` deals no frag hits and no
blast wave, because the damage is the host's. `JOIN_DESTROYED_OBJECTS` replays cars the same way.

### Bake, then apply

An item built from a snapshot is finished in two steps (`xrr_spawn_item_with_snapshot`,
`sync/xrr_item_snapshot.cpp`):

1. **Bake.** The engine fields that `net_Spawn` reads go into the server entity before the item comes
   online (`bake_into_cse`): condition, upgrades, ammo, ammo type, addon flags, scope and the
   launcher's rounds (`a_elapsed_grenades`, count and type). With an
   offline or absent parent, the item is spawned with `spawn_item` and baked. With an online parent, a
   temporary entity is baked at the requested id, written into one spawn packet and spawned with
   `Process_spawn`, the way vanilla spawns into an online parent. A temporary at a fresh id would leak
   it: on a peer it would draw a lease id that `FreeID` returns to the engine, not to the pool.
2. **Apply.** `xrr_defer_item_props` (`sync/xrr_container_sync.cpp`) first writes the Lua blob to the
   server entity, before the item's binder can run. After the item is online it calls `apply_to`,
   which re-applies every field. That is what sets the fields only the client object holds:
   remaining uses, fire mode and launcher mode; it also refills a launcher whose magazine does not
   match the snapshot's count. A state fact that arrives
   while an entry is still queued is merged into it (`xrr_merge_pending_item_props`, from
   `xrr_apply_item_state`), so the queued snapshot cannot undo a later fact.

Callers: the peer's parented `ITEM_SPAWN` (`spawn_copy`, `sync/xrr_item_facts_peer.cpp`), the gift
recipient (`xrr_spawn_gift_into_actor`, `sync/xrr_send_to_peer.cpp`), avatar materialisation and
promotion (`sync/xrr_possession.cpp`). The rejoin restore
(`XrrPendingRestore::inject_at_world_create`, `player/xrr_pending_restore.cpp`) bakes by hand the same
way.

**Why bake at all.** Anything that captures the item between its spawn and the deferred apply sees
section defaults. For example, the recipient's `ADD` would record a gifted weapon without its scope
and upgrades, and the next rejoin would restore it that way. A baked item is complete before any
callback can read it.

### Ammo and the grenade launcher

**The loaded ammo type rides with the count** on every path: snapshot, delta, PeerDb, and the
mirrors' magazines (`CWeaponMagazined::RefillMagazineForMirror` refills from `m_ammoType`). The
order rule (type before count) is in [alife-objects-ids.md](../engine/alife-objects-ids.md#items).

**A reload reports the count and the type together.** On a peer, `xrr_on_weapon_reload`
(`net/xrr_item_intent_send.cpp`) sends one mutate with `AMMO_ELAPSED | AMMO_TYPE`, a second one with
`GL_GRENADES` for a weapon with a launcher, and a `COUNT` mutate for the ammo box it drew from. On
the host it broadcasts one `ITEM_STATE` with all three weapon bits. A reload commits a pending ammo
switch, so the type can change there.

**A peer's shots are reported when it stops firing.** Shots spend rounds without passing the reload
seam, so the actor branch of `xrr_on_weapon_shot` marks the active weapon
(`xrr_note_own_weapon_shot`) and `CWeapon::FireEnd` → `xrr_on_weapon_fire_end` sends the live
`AMMO_ELAPSED | AMMO_TYPE` (canonical magazines for a launcher weapon) for a marked weapon and clears
the mark. `FireEnd` runs on every exit from fire (trigger release, `StopShooting`, hiding, reload), so
a burst is reported once and an unfired weapon never is. Without it PeerDb kept the last reload's count and a
rejoin refilled the magazine. The host sends nothing here: its own magazines persist through its
save.

**The launcher's round is reported on load and on fire.** Firing bypasses the reload seam, so
`CWeaponMagazinedWGrenade::LaunchGrenade` calls `xrr_on_gl_grenade_change` right after it consumes the
round. On a peer that sends a `GL_GRENADES` mutate; on the host it broadcasts `ITEM_STATE`.

**Capture the launcher by mode.** In grenade mode the engine swaps the two magazines.
`GetCanonicalMagazines` returns them in fixed roles, and every capture uses it.

**The launcher's rounds live in the record.** `CSE_ALifeItemWeapon::a_elapsed_grenades` (packed like
`gl_grenades`) is the server entity's home for them. The engine writes the canonical launcher
magazine there at `CWeaponMagazinedWGrenade::net_Export` and refills `m_magazine2` from it at
`net_Spawn` ([upstream-divergence.md](../engine/upstream-divergence.md)) †. Every xrRazom write of a
snapshot into a record writes it too: `bake_into_cse`, `xrr_apply_item_refresh` (so an `ITEM_STATE`
with `GL_GRENADES` for an offline peer copy lands in the record) and the link bake
(`link_existing_copy`, `sync/xrr_item_facts_peer.cpp`) †. On a live copy `apply_to` refills or
empties `m_magazine2` with `SetAmmoType2` + `SetAmmoElapsed2` when its size differs from the
snapshot's count. The count is a statement, 0 included, whenever the snapshot has a launcher (the
addon bit in `addon_state`, or a permanent launcher); otherwise only a nonzero count is, since a
weapon with no launcher carries 0 †. Every producer fills it truthfully except a snapshot built from
a record with no live object (`xrr_item_snapshot_of_se`) of a weapon loaded from a save that predates
the record write and not online since: its record says 0 while the rounds are in its `client_data`
(Known gaps).

**A type past two bits is an empty launcher.** The packed byte has two type bits. The engine
records a launcher whose grenade type index is 4 or more as empty, and `from_item` states it the
same way, so co-op and the record agree; such a launcher's rounds are lost on every path †.

**A launcher weapon's record has two layouts**, picked by `CSE_ALifeItemWeaponMagazinedWGL::m_bGrenadeMode`
(set by `UPDATE_Read` from the last export):
- **Normal mode:** `a_elapsed` / `ammo_type` are the primary magazine, `a_elapsed_grenades` the
  launcher.
- **Grenade mode:** `a_elapsed` / `ammo_type` are the launcher's rounds and grenade type (the export
  writes the active magazine raw), `a_elapsed_grenades` is 0, and the primary's rounds are recorded
  nowhere but the blob.

At the online edge, with a blob, `load()` switches to grenade mode before `CWeapon::net_Spawn` fills
the active magazine from `a_elapsed`. With no blob and the record in grenade mode, the engine loads
`a_elapsed` / `ammo_type` into the launcher, empties the primary and comes up in normal mode †.

**One decode and two writers, one per layout.** `xrr_read_weapon_record` (`sync/xrr_item_snapshot.cpp`)
returns the canonical magazines, the mode, the fire mode and whether the primary is known (not in a
grenade-mode record). `xrr_write_weapon_record_normal_layout` writes the normal-mode layout and clears
`m_bGrenadeMode`, so a primary count can never be read as grenades; it does nothing when the record
already holds those values in that layout. It is for a copy whose blob is gone or being dropped.
A row of a weapon live on the host travels with a fresh blob in the live mode, so its record must be
in the layout the engine itself exports: `export_live_weapon_into_record` (`sync/xrr_world_rows.cpp`,
in `write_subtree` and `write_row_entry`, before `bake_item_condition`, since the export's condition
is 8-bit) runs the object's own `net_Export` into the record with `UPDATE_Read`, as `Process_update`
does every frame, for a live `net_Relevant` weapon only. A weapon not live on the host has no blob
refresh, and nothing in the row path rewrites its record †.

**A newer launcher fact on an offline copy drops its blob.** When the write changes the record of
a launcher weapon (`CSE_ALifeItemWeaponMagazinedWGL`) that is not online and still holds
`client_data`, it drops that blob, through `xrr_world_rows_drop_kept_data` for a peer's kept ground
copy (so the switch manager's keep hook no longer protects it) and directly otherwise †. Left in
place, the blob's `load()` would switch an old mode back on and refill the launcher to its older
size, which only adds rounds. Every fact the blob carries that can change while the copy is offline has its own home: the record
(magazines, launcher, scope index), the pending `XRR_ROW_MODES` entry copied at row read (modes),
the `bind_item` tables (uses, condition). A fact rewrites the magazines only for what it states
(`XrrItemSnapshot::write_weapon_record`, from the fact's mask in `stated_mask`, set by
`xrr_apply_item_state`, `bake_held_states` and the host's `host_bake_item`) †:

| Fact states | Normal-mode record with a blob | Grenade-mode record with a blob | No blob |
|---|---|---|---|
| `AMMO_ELAPSED` (with anything) | written; blob dropped if it changed | written; blob dropped | written |
| `GL_GRENADES` without `AMMO_ELAPSED` | written; blob dropped if it changed | written with an empty primary; blob dropped (the loss below) | written; an unknown primary becomes empty, as the engine would bring it up |
| `AMMO_TYPE` alone | written; blob dropped if it changed | nothing (primary unknown); blob kept | written when the primary is known, else nothing |
| `ADDON_STATE` alone | nothing; blob kept (the record's addon flags win at spawn) | nothing; blob kept | nothing |
| `ADDON_STATE` removing the launcher | written with the launcher empty; blob dropped | written with the launcher and primary empty; blob dropped | written with the launcher empty |
| none of these (condition, uses, se data) | nothing | nothing | nothing |

None of them duplicates rounds or grenades: every fact that lowers the primary or the launcher, or
removes the launcher, drops the blob that would refill or re-enable them. The same rule holds on the
host's own offline entities. Callers:
`bake_into_cse`, `xrr_apply_item_refresh`, `link_existing_copy`, `xrr_item_snapshot_of_se`,
`spawn_online` (a re-encode only for a row with no blob, whose `load()` sets the mode itself) and
`spawn_entry_online` (`sync/xrr_creation_rows.cpp`) and `xrr_queue_client_flags`. A mode the encode
clears is not lost where something applies it after online: `apply_to` through the deferred props
for a snapshot bake and the link bake, and `apply_row_modes` for a row (`spawn_entry_online` reads
the modes before `bake_held_states` re-encodes the records). The pending entry states the host's
mode when the row was written, and no later fact carries a mode, so it is applied even after a
magazine fact rebuilt the record in the normal layout †. `xrr_item_snapshot_of_se` states the mode the copy would
come online in: grenade mode only under a blob.

**An emptied stack is a removal.** When a peer drops an empty ammo box or an empty eatable,
`xrr_on_actor_item_drop` reports a `REMOVE` (`DEPLETED` or `CONSUMED`) instead of a drop, so the host
never spawns a full box from the husk.

**A thrown grenade is a removal.** `CGrenade::State(eThrowEnd)` destroys the held grenade while it is
still parented, so neither the drop seam nor the release seam sees an actor-held item: the drop runs
with `just_before_destroy`, and the server's reject clears the parent before `alife().release`. The
peer reports it right before the destroy, `xrr_on_actor_item_spent` → `REMOVE CONSUMED`; without it
the avatar and PeerDb kept the grenade and a save/reload gave it back.

### Modular scopes

A modular weapon's attached optic is `CWeapon::m_cur_scope`, an index into the scope list its group
config builds. Vanilla kept it only in the client save, so a peer and every offline → online switch
re-rolled it. The engine now keeps it on the server entity (`CSE_ALifeItemWeapon::m_cur_scope`),
copied there by `CWeapon::sync_cur_scope_to_server` at every attach, detach and spawn. This is a deliberate
single-player change: a modular weapon keeps its optic across offline in solo too.

- `scope_index` rides beside `addon_state` everywhere, with `scope_section`, the `m_scopes` entry it
  names: the snapshot, `PeerInventoryItem` and the PeerDb record (v20). `INV_F_ADDON_STATE` and both
  snapshot codecs write the pair with `xrr_write_scope` (`sync/xrr_item_snapshot.cpp`): the index, then
  a u8-length section (`xrr_write_scope_section`), empty when the scope bit is clear and for a modular
  weapon's 0. A peer's mutate reads both off the live weapon (`send_inv_item_mutate_addon_state`,
  `net/xrr_item_intent_send.cpp`).
- **The section wins over the position, resolved on the live weapon only.** A mod can rewrite
  `scopes_sect` per save (`owc_scope_groups.apply`), so one index can name two optics on two machines;
  the config fingerprint does not see an in-memory rewrite. The only authoritative list is the live
  weapon's own `m_scopes`, which `CWeapon::Load` builds from the ini as it stands then and
  `install_upgrade_addon` extends or rebuilds. So the section is resolved against that list: in
  `CWeapon::net_Spawn` for a copy that was not online (`xrr_take_pending_scope`), and by
  `apply_weapon_addons` (`sync/xrr_item_snapshot.cpp`) for a live one: the section's position in
  `m_scopes`, or the given index when the section is empty or not listed. A record's index is also
  resolved against the config list, but only so a save written before the online holds it.
- **A record's section is resolved where its weapon comes online.** Every record write from another
  machine's state (`bake_into_cse`, `xrr_apply_item_refresh` with no live item, the link bake in
  `link_existing_copy`, `sync/xrr_item_facts_peer.cpp`, and the peer's row flags,
  `xrr_queue_row_flags`) stores the index as sent and hands the section to `xrr_queue_scope_section`
  (`sync/xrr_item_snapshot.cpp`):
  - a weapon already live resolves at once, through `apply_weapon_addons` with its own flags;
  - otherwise the record's index is rewritten to the section's position in `CWeapon::Load`'s list
    rebuilt from config (`record_scope_list`), when that list is known and holds it, so a save taken
    before the online writes this machine's index;
  - and the section is kept, per world (`XrrPerWorld`), in a map keyed by id with the record's item
    section, the newest writer replacing it; an empty section drops the id.

  `CWeapon::net_Spawn` consumes the entry once (`xrr_take_pending_scope`, gated on
  `xrr_is_host_session() || xrr_peer_world()`), after `inherited::net_Spawn` has installed the upgrades
  and before anything reads `m_cur_scope`: the section's position in the final `m_scopes` replaces the
  record and blob index, and a modular weapon skips its roll, so the optic is loaded once and right.
  An entry under another item section, or naming a section this list lacks, is dropped and the engine's
  own choice stands. A section at a modular group's entry 0 counts as not listed, in the record write
  and the take alike (`stated_scope_index`), as the zero rule below reads that index as unknown.
  `xrr_on_alife_entity_release` drops the id's entry (`xrr_forget_pending_scope`), and so does a
  failed `Process_spawn` in `xrr_spawn_item_with_snapshot`, whose temporary record is destroyed without
  that seam. An entry whose weapon never comes online lasts until the world ends: on the host a save
  load or the session's end, so a record on another level still gets it after the host's transition;
  on a peer every `LOAD_LEVEL`, after which the next cut queues the sections again †.
- **One writer on the live weapon.** `apply_weapon_addons` is also `apply_to`'s addon step, so a
  snapshot applied to a live weapon resolves the same way, after its upgrades are installed, as
  `net_Spawn` orders them. It drops the id's waiting section (the snapshot is newer) and ends with
  `sync_cur_scope_to_server`, so the record matches the live index whether or not it changed, and a
  save or a later online reads that.
- **Naming without a live weapon** (`xrr_scope_section` on a record, used by `xrr_item_snapshot_of_se`
  and the row writer): the waiting section when there is one, since the record's index may still be
  the sender's; otherwise the entry the index names in the ini list `CWeapon::Load` reads
  (`config_scope_entries`), read as that one entry rather than a rebuilt list, since the join's row
  writer names every scoped weapon record. An entry an upgrade appended is past that list, and a modular record with
  upgrades gets no list; both send no section, so the receiver keeps the index †.
- **The zero rule** (`apply_weapon_addons`, on the resolved index): on a modular weapon, 0 under a set
  scope bit means "unknown" (an old server entity or record, or a capture before any seam wrote it),
  and `net_Spawn`'s roll stands. With the bit clear, 0 is the truth. An index past the scope list keeps
  the local one. A non-modular section that resolves to 0 is set like any other: the live weapon is
  written, not the record that `net_Spawn` reads 0 from as "none".
- On a change, `apply_weapon_addons` follows vanilla Attach's order (`set_cur_scope`,
  `SetAddonsState`, `LoadScopeKoeffs`, `UpdateAddonsVisibility`, `InitAddons`), and only on a real
  change, because `InitAddons` re-registers geometry while the physics worker iterates.
- A weapon that never had a truth (all.spawn, older saves, script loadouts that set the bit without an
  index) rolls once and keeps it.
- **Rows carry the section beside the record.** A join-cut, creation or creature row is the engine's
  `Spawn_Write`, whose record carries `m_cur_scope` alone, so the row's flags byte adds `XRR_ROW_SCOPE`
  and the section after it when the index names one (`xrr_host_row_write_flags` /
  `xrr_host_row_read_flags`, `sync/xrr_host_row.cpp`; the cut's flags table writes the same tail). The
  host names it from the live weapon when there is one, else from the record. The peer hands it to
  `xrr_queue_scope_section` with the row's client flags, where the row is registered
  (`xrr_queue_row_flags`), and nowhere else: a row built only to be discarded, or one whose id is
  already held here, queues nothing.
- A mirror's weapon needs nothing: the world model toggles one `wpn_scope` bone whatever the index.

Where the section waits, per path †:

| Path | Waits in | Resolved when |
| --- | --- | --- |
| Join cut (`xrr_peer_build_rows`) | the pending map, from the flags table | the record's `net_Spawn` |
| Creation row (`apply_entry`, `register_claimed`, `spawn_entry_online`) | the pending map (`xrr_queue_row_flags`) | the same; `spawn_entry_online` queues after `Process_spawn`, whose client `net_Spawn` runs later from the game-event queue, and a held `ITEM_STATE` replayed after the landing replaces the row's section |
| Creature row (`register_child_rows`, `refresh_from_rows`) | the pending map, or at once for a kept child already live | the creature's online brings its children up |
| Peer's own gear at WORLD_CREATE (`inject_at_world_create`) | the pending map (`bake_into_cse`) and the 120 s deferred props | the actor's online, in `net_Spawn`; the later `apply_to` finds the index already right |
| Snapshot spawn (`xrr_spawn_item_with_snapshot`) | the pending map (`bake_into_cse`, on the record or on the temporary entity whose id the spawn reuses) and the caller's deferred props | the copy's `net_Spawn`, so the take a gift's `OnItemTake` reports already names the right optic |
| Offline holder (`xrr_defer_child_props`) | the pending map (`bake_into_cse`) | the holder's online |
| Fact on a copy with no client object (`xrr_apply_item_refresh` with no item) | the pending map | the copy's online |
| Fact on a live copy (`xrr_apply_item_refresh`, deferred props) | none | at once, `apply_to` |
| Link to an existing copy (`link_existing_copy`) | the pending map for an offline copy, and the caller's deferred props | at once for a live copy; the online for an offline one |
| Host applying a peer's `MUTATE` to an avatar's weapon (`xrr_mutate_avatar_item`) | none | at once: `avatar_held_item` needs a live object, so a copy without one takes no mutate at all |

A host save keeps the pending map out, so what it writes is the record's index. That index is this
machine's wherever `record_scope_list` knows the list; it stays the sender's for a modular weapon with
upgrades (its list comes from the upgrade's group) and for a section the config list lacks, and a
load then reads that index. A non-modular weapon resolved to 0 also loses it to a stale blob index,
since the record's 0 reads as "none" †.

**A non-modular weapon's index is in the record too.** Attach and detach write it for every weapon
(`CWeaponMagazined::Attach` / `Detach` call `sync_cur_scope_to_server`), and `CWeapon::net_Spawn`
reads the record's `m_cur_scope` for every weapon: the record wins when it is nonzero and inside the
scope list, otherwise the index `CWeapon::load` read from the blob stands, which keeps a weapon whose
optic was attached before the record field existed (an engine fix,
[upstream-divergence.md](../engine/upstream-divergence.md)) †. So a copy built from a row carries the
index its record holds without the blob, and a waiting section overrides both in `net_Spawn`.

### The attached flag

Whether an item is bone-attached to its NPC owner (a guitar in the hands, a head torch) is an item
field, `INV_F_ATTACHED`, sent host → peer only. It is never persisted (vanilla's
`CAttachableItem::reload` detaches too) and kept out of `xrr_inv_fields_diff`.

- **Host:** `CScriptGameObject::enable_attachable_item` (`script_game_object_inventory_owner.cpp`)
  calls `xrr_on_npc_item_attach` (`sync/xrr_alife_send.cpp`) for a stalker owner, which broadcasts
  `ITEM_STATE(ATTACHED)`, for a call that flips `enabled()` only: `CAttachableItem::enable`
  attaches or detaches only then, so a repeated call sends nothing †. The callers are `state_mgr`
  props, `sr_light`'s head torch and `xr_effects` detectors. `g_xrr_trace_prop_sync` traces it.
- **Snapshot:** filled from the owner's attached list (`XrrItemSnapshot::from_item`). A join carries
  it as the `XRR_ROW_ATTACHED` flag of the item's creature row in the join bulk; at the creature's
  online edge that flag is 0 ([world_sync_creatures.md](world_sync_creatures.md#known-gaps)).
- **Peer apply** (`xrr_apply_mirror_item_attached`, `sync/xrr_item_snapshot.cpp`, from `apply_to`): only
  for a live npc mirror parent, never an avatar (whose attachments follow its slots). It compares
  `owner->attached(itm)`, not `enabled()`.
- **Before the item's client object exists**, the state is queued as a row flag
  (`xrr_queue_client_flags(id, XRR_ROW_ATTACHED, …)`, `xrr_handle_item_state`,
  `sync/xrr_item_facts_peer.cpp`); a detach clears one. **Before its record exists**, while its creation
  row is parked, the whole `ITEM_STATE` is held with the row and replayed when it lands, the attach
  flag included, or discarded if it never lands ([creation rows](world_sync_objects.md#peer)) †.
- **Teardown:** a server-driven destroy rejects children before the parent, and the orphan branch of
  `xrr_destroy_client_object` (`sync/xrr_entity_release.cpp`) detaches the owner's attached items first.

The avatar's own torch is its real item in the torch slot; see [player_sync.md](player_sync.md).

### Fire mode and launcher mode

A weapon's fire-mode index and launcher mode have record fields
(`CSE_ALifeItemWeaponMagazined::m_u8CurFireMode`, `CSE_ALifeItemWeaponMagazinedWGL::m_bGrenadeMode`)
that the export fills and `net_Spawn` never reads, and the record's default (0) is not the object's
(the last mode, `ModesCount - 1`). A row therefore states them as a client-only fact, the row flag
`XRR_ROW_MODES` †:
- **Host** (`xrr_creation_row_flags`, `sync/xrr_item_facts_host.cpp`): the flag is set only for a
  live weapon whose index is not the last or that is in grenade mode. A weapon offline on the host,
  or never online there, gets no flag, so its copy keeps the object's default exactly as the host's
  own copy would. Before each row is written, `export_live_weapon_into_record` (above) puts the live
  weapon's own export into the record, modes and magazines in one layout, because a row can go out
  before the next export.
- **Peer** (`xrr_queue_client_flags`, `sync/xrr_item_facts_peer.cpp`): when the row is read, right
  after `UPDATE_Read` put the host's values into the record, both are decoded
  (`xrr_read_weapon_record`) into the pending entry, since the copy's own export, and any re-encode,
  rewrites the record later. A creation row spawned into an online parent goes through
  `Process_spawn` with `Spawn_Write`, which carries no update data: `spawn_entry_online`
  (`sync/xrr_creation_rows.cpp`) decodes the modes before `bake_held_states`, passes them to the
  queue, and `spawn_online` re-encodes each record so the client's entity reads the normal-mode
  layout. After the client
  object exists, `xrr_item_facts_peer_tick` applies them with `apply_to`'s rules (`apply_row_modes`):
  the index only if below `GetFireModesCount()` (upgrades are installed by then), then
  `SetGrenadeLauncherMode`, which swaps the canonical magazines and so relies on the launcher's
  rounds being in the record ([above](#ammo-and-the-grenade-launcher)). A copy that comes online
  with its row's `client_data` has both set by its `load()` already, and the apply is a no-op.

A copy built from a snapshot carries both in `fire_mode` / `gl_mode` and `apply_to` sets them.

### The instance record

An item's instance record (`CSE_InstanceRecord`, `src/xrServerEntities/InstanceRecord.h`, the
engine's per-item overrides, script modifiers and runtime block; design in
[instance_record.md](../instance_record.md)) is one opaque item field, `INV_F_INSTANCE`. It travels as
the bytes `CSE_InstanceRecord::write` produces (`xrr_instance_record_bytes`,
`sync/xrr_item_snapshot.cpp`), empty for an empty record, so two records compare as bytes and a clear
is a stated empty field †.
- **Rows** need nothing of their own: `CSE_Abstract::Spawn_Write` carries the record, and the peer's
  `g_sv_Spawn` builds the generated section from it before `Load`.
- **Snapshot:** `from_item` reads the game-side record, `xrr_item_snapshot_of_se` the server entity's.
  `bake_into_cse` writes it into the entity, so the spawn builds the generated section, and
  `apply_to` sets it on a live item after the upgrades and before the addons, only when the bytes
  differ (`set_instance_record` queues the item's own rebuild). PeerDb keeps it per item (sidecar v21),
  and the rejoin restore bakes it.
- **Live changes:** `CInventoryItem::send_instance_record` calls `xrr_on_item_instance_record_changed`
  (`net/xrr_item_intent_send.cpp`) on its event path, not on the direct write at save and
  `net_Destroy`. That works like an upgrade: the host broadcasts `ITEM_STATE(INSTANCE)` for an item it
  voices, a peer sends `MUTATE(INSTANCE)` for its own item, or `CONTAINER_MUTATE` for a box item in the
  chain window. A record applied from another machine reaches the same seam but stops there, since
  the host does not voice an avatar's item and a peer does not voice one it does not own.
- `xrr_test_state <id> instance` broadcasts it by hand.

### Lua item data: se data and m_data riders

Mods keep per-item state in two Lua places. Both ride in the snapshot's blob
(`sync/xrr_item_se_data.cpp`): `u16 count`, then key/value pairs.

**`se_object[id]`.** The whole sub-table that `se_save_var(id, …)` writes travels with the item. Known
keys: `parts`, `info` (a PDA's contents), `unpatched` (an armour disguise), `healing_charge`. Only the
key `name` (`se_save_var`'s own metadata) is stripped, together with values that are not plain data.
Tables nest up to 6 levels. The blob is applied to the server entity right after spawn, which works
before the item is online because `se_save_var` needs only the server entity. For an item
(`CSE_ALifeItem`) a received blob is a replace †: its keys are written first, so a `hold_voice` filter
still sees the previous value, then `drop_se_keys_except` removes every key of `se_object[id]` the blob
lacks (`name` kept). Creature and fixture blobs through the same reader keep merge.

**Clear and absent.** An empty capture is written as `has = 0`, the same byte as a snapshot taken
without a blob, so `has = 0` never clears: the readers return on it, and the stored slots
(`xrr_merge_inv_fields`, PeerDb `on_item_mutate`) keep the blob they hold. A clear still travels: once
primed, `xrr_item_mdata_capture` returns a set for every item (`item_remaining_uses` is always
declared), so an item whose last se key was deleted sends `count` 1 with the `m_data` pair, and the
receiver removes every se key (inferred: that an empty set round-trips through
`pstor_write_mdata_value`; `se_data_replace.lua` checks it †). A delete of the last key on a machine not yet primed does not travel.

**Declared m_data keys.** Some mods keep `m_data.<key>[item_id]` tables instead. A declared key rides
as one extra pair under the reserved key `"m_data"`, whose value is the item's complete declared set
(`write_item_mdata_pair`, depth 9 so each value keeps 8). Only items carry it (`CSE_ALifeItem`), and an
item can carry it without any `se_object` entry. Declaring a key, its rules and its `apply` hook are in
[modding_guide.md](modding_guide.md) §5.7. `xrr_item_mdata.script` owns the capture
(`xrr_item_mdata_capture`) and the apply (`xrr_item_mdata_apply`).

| Key | Mod | Declared in |
|---|---|---|
| `exo_devices` | Powered Exos | `declare_builtins` |
| `mark_switch_current_marks` | Mark Switch / 3DSS | `declare_builtins` |
| `scripted_canted_irons`, `magnifier_switch_bone_states` | 3DSS 5.x | `declare_builtins` |
| `expiration_table` | Meat Spoiling | `declare_builtins` |
| `pouches`, `speed_loaders` | GAMMA Mags Reloaded | `declare_builtins` |
| `saved_lasers_id` | BaS / GAMMA Laser Settings | `declare_builtins` |
| `item_remaining_uses` | vanilla `bind_item`: uses have no CSE home. Its `get` (`remaining_uses_of`) reads a live multi-use item's uses off the object, which the table lags, and an offline item's from the table; it states nothing for an item in the local actor's inventory, whose uses are `INV_F_REMAINING_USES`'s (stated there, every bite would also voice an `SE_DATA` mutate). Its `apply` sets the live object | `declare_builtins` |
| `mags_storage`, `xrr_vested` | Mags Redux | `xrr_patch_mags_redux` |
| `filters`, `tanks`, `tank_cond`, `suit_tanks` | Toxic Air | `xrr_patch_toxic_air` |

Each built-in is declared only when its mod's module is loaded.

**The receiving side** (`xrr_read_item_se_data`): the `"m_data"` pair goes to Lua
`xrr_item_mdata_apply`, every other key to `se_save_var(id, nil, key, value)`, all under the apply
guard (`xrr_se_apply_in_progress`), so the `se_save_var` dirty-mark wrap does not voice remote state
back. The reader takes a choice of halves (`XrrSeHalves`): the peer's a-life build passes `SeOnly`,
so the rider is read past but not applied and mod hooks never run inside it; `flush_pending_blobs`
passes `MdataOnly`, so it neither clears nor reverts what the build or a live state wrote to the se
half. An apply that carries the `m_data` pair drops the id from the cut's pending blobs
(`forget_pending_blob`): a live state then supersedes the cut's older m_data half. A release drops it
too (`xrr_on_alife_entity_release`), so a recycled id does not take the old tenant's half; a pending
blob holds no section to check it against.

**The notification.** When the m_data half is applied, after the last key and still under the guard,
`raise_item_data_applied` calls Lua `xrr_raise_item_data_applied(id)` (`xrr_item_mdata.script`), which
fires the script callback `xrr_on_item_data_applied` (added in `xrr_callbacks.script`) once per applied
blob, for a `CSE_ALifeItem` only
(mirror and creation rows store NPC blobs through the same reader). A handler's `se_save_var` is
therefore not voiced. A world item of the join cut is announced once, by the second pass
(`flush_pending_blobs`, `sync/xrr_world_seed.cpp`), which re-reads the m_data half only, unless a
live state applied first and announced it; the build pass announces nothing. An empty blob
(`count` 0) announces nothing, but a primed author's clear is never empty (above). Where a whole
snapshot is applied to a live item (`xrr_apply_item_refresh`), `apply_to` writes the live object
first, so the callback sees the new engine fields. `xrr_defer_item_props` stores the blob first: it
must reach the CSE before the object comes online and its binder runs, so the callback finds no
object yet. The mod-facing contract
is in [modding_guide.md](modding_guide.md) §5.7 †.

**Before this machine's prime the notification is held.** Until `xrr_item_mdata`'s prime, the m_data
half sits in `m_data`, and a mod that copies its table at `load_state` (Tacticoolness'
`owc_rail_place`, `owc_rail_adapter`) does not see it until the prime merges it in. The join cut's flush
runs as soon as the actor's client object exists, which can be before the first `actor_on_update`
primes. So `xrr_raise_item_data_applied` fires at once only when `xrr_item_mdata_ready` is true;
otherwise it keeps the id in `held` (once per id however many blobs it took meanwhile). `prime`
announces the held ids at its end, after the merge, through `announce_held`: each under `pcall`, inside
`XrrWorld():BeginSeApply()` / `EndSeApply()`, which enter and leave the same apply guard
(`xrr_se_apply_enter` / `xrr_se_apply_leave`, a depth), so a handler's `se_save_var` is still not
voiced. A prime that keeps failing (a mod's `save_state` handler throws, aborting `prime` every
second) does not hold them forever: `actor_on_update` notes the first prime attempt per `m_data`
table, and once `PRIME_MAX_MS` (30 s, the same ceiling as the join hold below) has passed it logs,
announces the held ids, and from then on announces at once for that table. This clock is Lua's own:
the join hold's C++ clock starts only when something asks `xrr_item_mdata_ready` from C++. The held
ids are module state, so a level change's new VM starts without them; they are also dropped at
session end (`reset`, for a rejoin inside a live VM) and per id at `server_entity_on_unregister` †.

- **Apply walks the declared keys, not the received set:** a declared key the sender omitted is
  written nil, which is how a delete travels. Each declaration's `apply` hook runs after the store,
  under `pcall`.
- **Apply writes straight into `m_data`, primed or not.** Before this machine's prime, the prime merges
  those entries into the table the mod publishes at its `save_state`.
  `xrr_item_mdata_ensure_tables` gives every declared key a table before the peer's `load_state` fire
  (called from `xrr_peer_mdata.script`), so each mod aliases a table the riders already reached.
- **An inbound key not declared here is dropped**, with one warning per key per session. The config
  fingerprint makes it a bug, not a version skew.
- **Every store seeds the baseline** for that entry, for any item, so the poll never voices a received
  set back.

**Capture** returns nothing (no pair, which is no statement) when no key is declared, outside a session,
or before the prime; otherwise the entries the item has, possibly none, and an empty map deletes
everything. A declaration's `get(id, stored)` hook, when present, supplies the outgoing value for both
the capture and the poll: Mags Redux's `xrr_vested` derives it from the mod's vest for a peer's own
items, and on the host keeps it only while a peer avatar holds the item, because `carried_mags`
describes the holder, not the item. A key the mod does not own is the patch's to prune
(`server_entity_on_unregister`); the carrier clears only its baseline. A world cut (`xrr_capture_item_se_blob(id, true)`) can run inside the host's save load,
before the prime, so it reads the loaded `m_data` directly.

Four timing rules keep the riders correct:
1. **The prime runs only from `actor_on_update`.** It fires the mods' `save_state` into a scratch
   table and adopts only the declared keys into `m_data`: mods read `save_state` as "a save is
   happening" and stamp `m_data` (DAO's previous level would make it skip rebuilding a new level's
   anomalies). Many `save_state` bodies need a live world, and a joining peer applies blobs before its
   first update, so the prime must never run inside a capture or an apply.
2. **The host holds a joiner's `CLIENT_READY` until its own prime is done** (`xrr_item_mdata_ready`,
   `dispatch_typed` in `net/xrr_net_rpc.cpp`, at most 30 s). After the ceiling it serves the join
   without riders and logs it.
3. **The peer holds its full inventory report** (`PLAYER_INVENTORY`, `xrr_player_inventory_tick`,
   `player/xrr_player_sync.cpp`) until its prime, because the host replaces its whole record with it.
4. **Change detection is a once-a-second content poll** of the local actor's inventory
   (`actor_on_update`). A content signature is used, not table identity: some mods mutate the same
   table in place. Powered Exos rewrites its power every 400 ms, so a worn exo voices one mutate per
   second. The first pass after a prime only re-seeds; an item with no baseline is voiced (first sight
   is this machine's own creation). A host with no peers only arms a silent rebuild. A change marks the
   item dirty (`XrrWorld():MarkSeObjectDirty`), and the item drain voices it.

`server_entity_on_unregister` clears an id's baseline (ids recycle), and the session end clears the
module's state. Solo play captures, applies and polls nothing.

### The runtime voice of se data

Every `se_save_var` write in a session reaches the other machines through one seam, parts included:

1. `xrr_patch_se_store.script` wraps `_G.se_save_var` (numeric ids only) and calls
   `XrrWorld():MarkSeObjectDirty(id)`. A mod patch can hold back one key's voice while the store still
   happens: `xrr_patch_se_store.hold_voice(varname, filter)`, one filter per key, run before the store
   (`filter(id, value)` true = no voice); `xrr_patch_tacticoolness.script` uses it for the UTLF battery
   drain †.
2. `xrr_mark_se_object_dirty` (`sync/xrr_world_seed.cpp`) drops it during a remote apply and outside a
   session. An item goes to `xrr_enqueue_parts_resync`; a world fixture on the host goes to the
   [fixture channel](world_sync_objects.md#fixture-se-data-se_mutate).
3. `xrr_enqueue_parts_resync` (`net/xrr_item_intent_send.cpp`) coalesces writes 100 ms and records
   whether the peer chain window was open (`in_window`).
4. `xrr_parts_resync_host_tick` / `xrr_parts_resync_peer_tick` sends it. The host broadcasts `ITEM_STATE(SE_DATA)` for an item it
   voices (`host_voices_item`: its own, container-held, companion-held, an NPC's ruck or trader stock),
   for any item of a live NPC, slotted included (`xrr_npc_held_item`), and for a ground item
   (`xrr_item_rides_world_channel`). The slotted case is this write's alone: the mirror weapon stream
   carries none of an NPC weapon's Lua data. A peer's `xrr_apply_item_state` for `SE_DATA` alone takes
   every other field from its own live copy (`XrrItemSnapshot::from_item`): `xrr_apply_item_refresh`
   copies them into the CSE unchanged, `write_weapon_record` writes no magazines for an unstated mask,
   and `apply_to` and `xrr_apply_mirror_item_attached` find nothing different, so only the blob
   changes. The mirror's children sit at the host's ids (`MirrorRegistry::refresh_from_rows`) †.
   An avatar's items stay unvoiced: their holder is the author. A peer sends `MUTATE(SE_DATA)` for its own
   item, or `CONTAINER_MUTATE(SE_DATA)` for a container-held item when `in_window` was set.
5. At a handoff the host voices first †: `host_transfer_item` (`sync/xrr_possession.cpp`), moving an
   item into an avatar, sends the id's queued entry at once (`xrr_flush_parts_resync`), so a write up
   to the move, the take callback's included, reaches the taker before its `ADD` blob replaces the
   host's copy. A take is routed, so the taker's copy is still in the container when the state lands
   and `xrr_apply_item_state` does not refuse it as its own (inferred: the state and the `ITEM_MOVE`
   share one ordered lane).

On the host, `xrr_mutate_avatar_item` applies a holder's `MUTATE` to the server entity also when the
avatar's item has no client object (`xrr_item_snapshot_of_se`, `xrr_apply_item_refresh` with no live
item) †; it tests the server parent. The `ADD` arm of `xrr_handle_inv_item_op` takes the same test, and
for an item the avatar already holds it stores the `ADD`'s blob and, when the blob carries the `m_data`
pair (`xrr_se_blob_states_mdata`), forwards it as `ITEM_STATE(SE_DATA)` to the other peers, the sender
excluded (`xrr_forward_item_state`) †. A respawn's `ADD` for every held item goes out before the
peer's prime, without the pair, so it is not forwarded; PeerDb `on_item_add` and `on_item_mutate` keep
the stored pair for such a blob (`xrr_se_blob_keep_mdata`). On a peer, a state applied to the entity at
an id is also merged into a parked parented spawn for that id (`merge_into_parked_parented`,
`sync/xrr_item_facts_peer.cpp`); a park of another section is the id's next tenant and, as a parked
ground spawn, takes the state instead of the entity (`parked_parented_other_tenant`). So the park does
not land an older blob
over it †.

The host sends no `ITEM_STATE`, this one or any other, for an item whose announcing fact is still
queued or has yet to go out (`item_state_target`, `sync/xrr_item_facts_host.cpp`): a queued creation row
or creation fact (`creation_queued`), or a free-standing item the rows do not carry that is
unannounced: not yet sent to peers as a ground `ITEM_SPAWN` and with no client object
(`unannounced_ground_item`) †. Such an item reaches peers as the ground `ITEM_SPAWN` at its online edge
(`xrr_on_world_item_online`), and that snapshot carries its se data. "Sent" is a per-level set,
`announced_ground` (`HostItemFactsLevelState`): `broadcast_item_spawn_to` adds an item it sends with a
ground parent, `xrr_on_world_item_online` adds one whose spawn was announced elsewhere
(`spawn_announced_elsewhere`), and `xrr_on_world_item_destroy`, `xrr_on_host_alife_item_release` and
the level's end remove it.

The two deferred-fact queues, queued creation facts (`pending_creations`) and the free-standing
re-test of a reject (`pending_rejects`), end with the world's objects, not with the level
(`HostItemFactsObjectsState`, reset by `end_objects` after `CLevel::remove_objects`). The level ends
first, at the save-load gate (`reset_for_save_load`) and in `on_host_level_change`, and the teardown
that follows still fires `xrr_on_world_item_reject` for what its holders drop. Those entries die with
the destroyed world instead of draining at the next world's first live poll as ground `ITEM_SPAWN`s
for whatever that world holds at the ids. A session end does not end the objects: entries queued on
its last hosted frame drain once at a later re-host in the same world, before any peer has joined †.

**Peers keep their copy of a ground item across the host's offline switch.** The engine's offline
switch destroys the object through `xrServer::Perform_destroy` (`xrServer_sls_clear.cpp`), which
broadcasts `GE_DESTROY` itself and never enters `xrServer::Process_event_destroy`, where
`xrr_on_server_object_destroy` hooks `xrr_on_world_item_destroy`. So no `ITEM_REMOVE` goes out at the
host's offline edge ([alife-objects-ids.md](../engine/alife-objects-ids.md#release-and-destroy)), and an
announced item stays announced while it is offline: its state keeps going to the peers' copy.

### Parts

Weapon Parts Overhaul keeps each part's condition in `se_object[id].parts`, so parts ride the blob.
What needs a rule is *who rolls them*, because vanilla rolls on first look and a second roll changes
the numbers.

- **A peer rolls only items its own actor holds.** `xrr_patch_client.script` replaces
  `item_parts.evaluate_parts` inside `apply()` (not at file scope, because Momopate's Anti Savecum and
  Loot Stabilizer replace it at file scope) and calls the original only when the item's parent is the
  peer's actor.
- **The host rolls for a peer's look.** When it builds a `CONTAINER_READY` reply,
  `xrr_mint_parts_on_look` (`sync/xrr_item_se_data.cpp`, from `xrr_send_container_ready`) rolls every
  item in that online box, corpse or trader stock that has no `parts` yet, through Lua
  `xrr_evaluate_parts_for_capture` (`xrr_patch_workshop.script`). An offline box is skipped (its
  children already carry their blobs), and so are items an avatar holds: they are the peer's. The roll
  goes out through the se-data voice.
- **Roll on look, never at capture.** A capture is world state going out. An item's condition is not
  settled right after it spawns, and WPO freezes the first roll for good.
- **WPO's own verbs need no voice**: `set_parts_con` writes through `se_save_var`.
- **Applying is silent.** The machine that moves an item records the move; the machine that applies a
  host-issued move does not echo it back. `xrr_verb_applying()` (`sync/xrr_possession.cpp`) marks the
  window in which `xrr_move_item` sends its engine events, so the two routing seams in
  `sync/xrr_container_intent.cpp` let them through. The item's client-side reactions run after the
  window closes, so no mutation seam can check it.

## The peer's own inventory

The peer is the authority on its own inventory. It reports, and the host records.

1. **The peer reports** each change as an `ITEM_INTENT` op (wire layout in
   [xrr_sync_reference.md](xrr_sync_reference.md#item_intent-wire-layout)): `ADD` with a full
   snapshot, `REMOVE` with a reason, `MUTATE` with a field mask.
2. **The host records** it in PeerDb (`player/xrr_peer_db.cpp`; saved beside the host's save as
   `<save>.xrr_peers`) and applies it to the avatar's real item
   ([Possession on the host](#the-avatars-real-inventory)).
3. **The host forwards a `MUTATE` as received** (`xrr_forward_item_state`), to every other peer. It
   does not re-read the item: a re-read would state the host's own complete m_data set and wipe the
   other peers' entries.
4. **A `MUTATE` for an id the host does not record** logs `MUTATE for unknown pid` and asks the peer to
   resend its inventory (`REQUEST_INVENTORY`), at most once per 5 s per connection. A mask of only
   `SLOT`, `PLACE` and `SE_DATA` is the exception and is dropped silently: `CInventory::Take` places an
   item before its owner's `ADD`.

**Restore.** On a rejoin the host serves the peer its recorded gear at the recorded ids, and the
peer's world build creates it baked (`inject_at_world_create`). The peer's own save is never the
source: the host's record is.

**Vitals ride the same record.** Hunger, thirst, sleep, boosters, radiation and wounds are a
Lua-built blob (`xrr_collect_condition_blob`, `xrr_net_client.script`). The peer's Lua rebuilds it
every 5 s, and C++ sends it as `PEER_CONDITION` only when it changed from the last blob sent
(`sync/xrr_peer_report.cpp`), so a failed send retries on the next push †. The host stores it in the peer's record and sends it back when the avatar spawns.
`OnPeerConditionRestore` sets the saved levels exactly and re-baselines the thirst and sleep
checkpoints, so the restore causes no catch-up jump. See also
[player_sync.md](player_sync.md#health-and-vitals).

## Peer actions on items

A peer acts on items in two directions:
- **Takes of a host-held item are routed, never predicted.** A take into the local actor from a box, a
  corpse or a live NPC (`xrr_route_transfer_item`, `sync/xrr_container_intent.cpp`) or from the ground
  (`xrr_route_ground_pickup`) is consumed before any engine event runs. The peer sends an intent and
  moves nothing; the host's `ITEM_MOVE` to `XRR_ITEM_DEST_SELF` is the take, and it reaches the taker
  too. The engine seams are `CScriptGameObject::TransferItem` and `TakeItem`
  (`script_game_object_inventory_owner.cpp`) and `game_cl_GameState::SendPickUpEvent`
  (`game_cl_base.cpp`). Every Tronex inventory move ends in `TransferItem`, so one seam covers the UI
  and the base scripts.
- **A drop is routed**: the peer moves nothing until the host answers ([Drops](#drops)).
- **A put and a sell are done first, then reported.** They move the peer's own item, which it owns.
  The host then moves the avatar's copy and leaves the sender out of the resulting fact
  (`fact_exclude_conn`). A put and a sell send no `REMOVE` behind the intent, and every refusal arm of
  `xrr_apply_container_put` and `xrr_host_process_sell` answers the sender with
  `xrr_put_back_item_to_sender` (`sync/xrr_item_facts_host.cpp`). While the avatar still holds the
  item, that is an `ITEM_SPAWN` into `XRR_PARENT_OWN_ACTOR` carrying the intent's own snapshot, sent to
  the sender alone: `spawn_item_into_parent` (`sync/xrr_item_facts_peer.cpp`) moves the sender's copy
  back when it has one † and spawns it when its copy went down with its copy of a released container
  or NPC. Otherwise it is the restate (`xrr_restate_item_to_sender`): an `ITEM_MOVE` to where the item
  is, or a `RETIRE` of the sender's copy when the host has no entity for it †. The
  host's transfer clears the sender's PeerDb row itself (`host_transfer_item`,
  `sync/xrr_possession.cpp`); a promotion, or a put-back that lands anywhere but the sender's avatar,
  clears it with `xrr_forget_sender_item_row` †. `xrr_host_process_buy` restates on its refusal arms
  too; the buyer moved nothing, so that only clears its in-flight mark.
- **Detach, unload and disassemble are requests.** Nothing changes locally; the answer comes back as
  facts (`ITEM_STATE`, or `ITEM_REMOVE` + `ITEM_SPAWN` when a scope detach swaps the weapon's section).
- **A gift moves nothing on the giver** until the host's `ITEM_MOVE` returns.

The peer's own inventory is its own: `xrr_apply_item_state` refuses a host state fact aimed at an
item of the local actor, and `xrr_move_item` refuses a move out of it unless the host stated it.

| Op | Host handler | What the host does |
|---|---|---|
| `TAKE_GROUND` | `xrr_handle_player_item_pickup` | checks, then `xrr_peer_take_item` (below) |
| `TAKE` | `xrr_handle_container_intent` → `xrr_apply_container_take` | `xrr_peer_take_item` for each item named |
| `DROP` | `xrr_handle_player_item_drop` | moves the avatar's item to the ground (below) |
| `PUT` | `xrr_handle_container_intent` | moves it into the container |
| `DETACH_ADDON`, `DISASSEMBLE` | `xrr_handle_container_intent` | acts on a container-held item |
| `UNLOAD` | `xrr_handle_container_intent` | acts on a container-held item or a weapon on the ground |
| `BUY`, `SELL` | `xrr_handle_trader_intent` | moves the item between the avatar and the trader (`sync/xrr_trade_sync.cpp`) |
| `GIVE` | `host_give_item` | moves the item to the recipient's avatar and tells the recipient |
| `CONTAINER_MUTATE` | `xrr_handle_container_intent` | applies a field write to a container-held item (below) |

`dispatch_item_intent_up` (`net/xrr_net_rpc.cpp`) routes the op byte; ops 0–2 (`ADD`, `REMOVE`, `MUTATE`) go to
`xrr_handle_inv_item_op`. The pickup and drop handlers are in `net/xrr_rpc_player_sync.cpp`, the
container ops in `net/xrr_rpc_npc_trade.cpp`. Container ops name a kind (`XrrIntentContKind`): box,
corpse, or ground (`UNLOAD` only, naming the weapon itself). The peer classifies with
`xrr_container_kind` (`sync/xrr_item_facts.cpp`): any `CInventoryBox` is a box, any dead `CEntityAlive`
a corpse. `GIVE` also travels host → recipient on the same slot.

### Routing and the in-flight guard

- **Takes are batched per container per frame.** `queue_container_take` → `xrr_tick_intent_takes`
  (`sync/xrr_container_intent.cpp`) sends one `TAKE` per container naming every id and section, so a
  Take All is one message.
- **A take from a live NPC (companion loot) is a `BUY`** with a matcher snapshot
  (`xrr_send_trader_buy`). The host asks `xrr_companion_item_take_allowed` (Lua, through
  `companion_item_hook`, `sync/xrr_trade_sync.cpp`) and refuses an item not assigned to that companion.
- **The in-flight guard** (`xrr_intent_mark_inflight` / `xrr_intent_inflight`,
  `sync/xrr_possession.cpp`): a routed take, ground pickup or disassemble marks the id, and a second
  click on it is swallowed until an `ITEM_MOVE` or `ITEM_REMOVE` for the id clears it, or 5 s pass (a
  refused take gets no answer; a refused `BUY` is restated where the item is, which clears the mark). The inventory UI vetoes the cell move meanwhile
  (`XrrWorld():IsItemIntentPending`, read by `on_item_before_move` in `xrr_callbacks.script`). A world
  teardown clears every mark.
- **A drop's mark has no time-out**: one per-level map holds each id's start time, whether it is a
  drop, and whether its `DROP` is still queued (`xrr_intent_queue_drop`, `xrr_intent_mark_drop_sent`). The host answers
  every drop, so the mark ends at that answer, at the drain dropping the request, at a failed send
  †, or with the level. The item stays busy past 5 s under lag, and repeated drops send one `DROP`
  (`drop_routed.lua`). Meanwhile `on_item_before_move` refuses the window move of the item exactly
  as for a take, with no exemption for drops (not scriptable †); equip is not refused, and the
  engine's slot move still works (`drop_routed.lua`). `CInventory::Eat` refuses using it on every
  path: the UI path and a bare `db.actor:eat` both leave it uneaten (`xrr_actor_item_use_refused`,
  `drop_routed.lua`); `CInventory__eat` still returns its script verdict. Once the `DROP` is sent,
  `xrr_peer_release_blocked_se` refuses a script release or `destroy_object` of it; a queued one is
  released freely, and the drain then drops the request (the picked-up wallet,
  `drop_routed.lua`).
- **Resolve by id only** (`xrr_held_item_by_id`, `sync/xrr_container_intent.cpp`), never by section. A
  section mismatch is a collision; another parent is contention and gets no answer, because the
  winner's `ITEM_MOVE` converges the loser; no entity is divergence and gets the truth back
  (`xrr_restate_item_to_sender`, see
  [world_sync_objects.md](world_sync_objects.md)). Buy, detach, unload and disassemble follow the same
  rule.
- **Unload on the ground**: the host empties its copy and spawns nothing (`UnloadMagazine(false)` in
  `xrr_host_container_unload`); the calling script mints the rounds itself, as Dot Marks'
  unload-and-take does. A live NPC's weapon cannot be unloaded from a peer.
- **Disassemble** runs on the host as Lua `xrr_host_on_container_disassemble` with the requester's
  avatar id, skipping `item_parts.func_disassembly`'s confirmation gate (which reads the host's own
  settings and keys) and muting the actor-facing news and effects. A detach runs
  `xrr_host_on_container_detach` → `utils_item.detach_addon`.
- **A container-held weapon's addon detach** on a peer goes through the engine:
  `CScriptGameObject::Weapon_AddonDetach` calls `xrr_route_container_addon_detach` before `CanDetach`.
  For a host-owned weapon in a box or corpse it sends `DETACH_ADDON` and returns. The Lua wrap of
  `utils_item.detach_addon` (`xrr_patch_client.script`) still owns the section-swap detach, which never
  reaches the engine method.

### Takes

A peer's take fires no `actor_on_item_take` on the host, because a reparent fires no engine take
callback. Host scripts that track items by id would never hear of it.

**Ground pickup checks** (`xrr_handle_player_item_pickup`), before anything moves:
- the id must be a shared id (0 is ignored) and name something on the host: the a-life registry, then
  the server entity for a non-a-life thrown missile;
- an item that already has a parent is a contended take: counted (`xrr_note_possession_contended`)
  and not answered;
- it must be an item of the same section, within 16 m of the peer's pickup point (id and section can
  agree by accident); otherwise it is an id collision and ignored;
- it must be online or live, and the peer must have an avatar;
- no host Lua handler may veto it: `xrr_host_peer_pickup_allowed` (`xrr_net_server.script`) raises
  `xrr_on_peer_item_before_pickup`. Mods refuse pickups of their display copies from tables only the
  host fills, which the peer's own `actor_on_item_before_pickup` cannot see.

**The take seam** (`xrr_peer_take_item`, `sync/xrr_possession.cpp`), used by the ground pickup and the
container take (a trade is not a take, and neither is companion loot, which travels as a `BUY`):

1. It resolves the live item (`net_Find`). Without one there is no seam and no take:
   `xrr_transfer_item` refuses an item with no live client object, and the caller logs the refusal.
2. It snapshots the item (`from_item(itm, false)`).
3. It fires the Lua callback `xrr_on_peer_item_take` (through `xrr_host_on_peer_item_take`,
   `xrr_net_server.script`) while the item is still the host's.
4. It snapshots again. A difference (`xrr_inv_fields_diff`: condition, count, ammo, addons and scope,
   uses, upgrades and the launcher, not `ATTACHED` or the fire modes; se data only when both sides have
   a blob) goes out as `ITEM_STATE` and also rides the transfer as a refresh,
   applied before the move is visible.
5. It transfers the item to the avatar. If the transfer refuses, nothing is rolled back: the item keeps
   its baked state, and the log says so.

Handlers: `xrr_patch_game_setup` (the condition roll), `xrr_patch_anomalies`, `xrr_patch_drx_da`,
`xrr_patch_rf_packages`, `xrr_patch_radio`, `xrr_patch_release_item_manager`.

**Never replay `actor_on_item_take` on the host for a peer.** Many of its handlers act on the host's
own screen, input or inventory, and they cannot be told apart by registration, so a filtered replay is
impossible. `item_weapon.ammo_aggregation`, for one, would release the peer's item and recreate it in
the host's actor. Host bookkeeping gets a small adapter on the seam instead. Also rejected:
shipping a mod's own tables to peers (a per-mod wire), and per-mod polling of `parent_id`.

**Write a roll synchronously** (`set_condition`, `set_remaining_uses`, `ammo_set_count`). A roll
queued through `alife_process_item` applies a tick later, after the peer already owns the item.
`xrr_patch_game_setup` is the worked example: on the host it bakes the mod's pending world-loot rolls
right after each spawn (`XrrAlife():SetItemCondition` / `SetAmmoCount`, `host_bake_item` in
`net/xrr_net_script.cpp`), writing the binder tables beside the entity, and on a peer's take it releases
the spot and re-seeds. Its file-locals are reached through
`configs/unlocalizers/unlocalizer_xrr_game_setup.ltx`.

When a GAMMA value differs between host and peer, check first whether the mod reads it from the item
at all: a Lua table in actor `m_data` is the more likely owner.

The handler API is in [modding_guide.md](modding_guide.md) §4.6.

### Drops

A peer's drop is routed, as a take is. Run by script on base Anomaly, host + one peer unless noted:
`drop_routed.lua` (the item held until the host's answer, then on the ground at the same id on both;
a refused drop retiring the peer's copy; the wallet; an emptied ammo box, an eaten last-use item, a
script release and a thrown grenade as before; a bolt first heard of at the drop promoted and
ending as one copy on each side), `drop_refused_by_host.lua` (the "neither leased nor reported"
arm), `drop_on_death.lua`, `drop_routed_3p.lua` (host + two peers: the drop reaches the other peer
at the same id, and two peers dropping at once each resolve) and
`drop_answer_across_transition.lua` and `drop_before_ready.lua` (a drop read before the dropper's
gear is materialised stays the dropper's). Not run †: an all.spawn explosive, a drop still queued at a
level change, the artefact activation, a script give to a live NPC, GAMMA, the thrown landing and
its convergence (*Where the item lands*, below), and anything by eye.

1. **Peer, the request.** Every drop of the actor's own item reaches the in-process server as a
   `GE_OWNERSHIP_REJECT`, and `xrServer::Process_event` (`xrServer_process_event.cpp`) asks
   `xrr_route_actor_item_drop` (`sync/xrr_container_intent.cpp`) first. It swallows a reject whose
   parent is the local actor and whose item's client parent is the actor, marks the id queued and
   moves nothing. It lets through, to vanilla: a host-stated move being applied
   (`xrr_verb_applying()`), a release in flight (`xrr_destroy_client_object` marks it before its
   bare reject), an untracked section, an emptied eatable or ammo box, an artefact whose activation
   started (`CArtefact::ActivationStarted`), and a failed take's rollback (its item never got the
   client parent). A second drop while the first is in flight is swallowed. `CActor::Die`'s
   active-slot drop and a flare's drop are routed like any other.
2. **Peer, the send.** `xrr_tick_intent_drops` (`net/xrr_item_intent_send.cpp`, from
   `XrrNetManager::run_peer_frame_polls`) sends `DROP` with the actor's position, the shared id and
   a full snapshot (the position is read only by the promote arm below), unless the actor no longer
   holds the item there; then the request is dropped
   and the mark cleared. Not sending inside the reject is what lets a script drop and release in
   one call (`item_money.actor_on_item_take` for a picked-up wallet): the release lands first.
3. **Host** (`xrr_handle_player_item_drop`, `net/xrr_rpc_player_sync.cpp`) answers the dropper on
   every arm, at once and to it alone:
   - the avatar holds the id: transfer it to the ground at the same id, which the avatar's own
     engine drop throws, then the ground `ITEM_MOVE` (`xrr_answer_drop_to_sender`,
     `sync/xrr_item_facts_host.cpp`); a refused transfer (no live client object on the host) is
     restated as still the dropper's;
   - the host has some other entity at the id: the restate (`xrr_restate_item_to_sender`), a move to
     where it is or a `RETIRE`;
   - an id the dropper neither leases nor reported (a host destroy raced the drop), or a refused
     promotion: the restate, which retires the dropper's copy. The dropper's own gear its avatar has
     not materialised yet (a recorded id whose mark no entity holds: a `DROP` sent before the host's
     level change and read after it, or one right after a join) is restated as still the dropper's
     (`drop_before_ready.lua`), for a refused put or sell too †;
   - otherwise `xrr_promote_leased_id` spawns it baked at that id where the dropper stands (the
     promote arm: there is no held copy to throw), its PeerDb row is erased
     (`xrr_forget_sender_item_row`, `drop_promoted_row.lua`) and the ground `ITEM_MOVE` answers.
   An `ITEM_INTENT` from a timeline a save load discarded never reaches this: the dispatcher drops it
   ([session_lifecycle.md](session_lifecycle.md#the-hosts-save-load)).
   The other peers get the ground `ITEM_SPAWN` a frame later, as before. The dropper stays out of it
   (`xrr_suppress_world_item`, pushed after a granted drop, for an item that rides the world
   channel): that capture's se blob would clear the item's `m_data` entries on the dropper's copy.
4. **Peer, the answer.** `xrr_handle_item_move` clears the mark and `apply_item_move`
   (`sync/xrr_item_facts_peer.cpp`) runs the real drop through `xrr_move_item`, whose reject the hook
   lets through, so `actor_on_item_drop` fires once, on landing, and the engine throws the item from
   the actor's own camera. The seam then sends
   `REMOVE TRANSFERRED` (the `xrr_verb_is_moving_own_item` arm of `xrr_on_actor_item_drop`), which
   finds nothing in the avatar or the record. An answer that applies after
   a level change names the old level's game vertex; the peer then releases its own copy as a
   `RETIRE` would, instead of grounding it here, and the host keeps the item on the old level's
   ground (`drop_answer_across_transition.lua`, Zaton → Jupiter; the PeerDb row it leaves for a
   while is under [Known gaps](#known-gaps)).
5. **Host Lua:** after the transfer, with the item on the ground, `xrr_host_on_peer_item_drop`
   (`xrr_net_server.script`) fires `xrr_on_peer_item_drop`. `xrr_patch_release_item_manager` uses it to
   age the peer's litter like the host's own.

**Where the item lands** †. A drop states no resting pose, as vanilla multiplayer does: every machine
runs the same engine drop off its own copy of that actor (`CInventoryItem::activate_physic_shell`:
hand height, 0.3 m ahead along the camera heading, 4 m/s forward), and the host's shell is the
physics authority. An avatar's camera follows the sender's streamed aim (`apply_player_state`), so
its heading is the player's. On the host, `xrr_on_actor_item_drop` marks every actor's dropped item
for the physics stream (`XrrPhysBroadcast::mark_interesting`, [world_sync_objects.md](world_sync_objects.md#loose-bodies-in-motion-props-and-artefacts)),
just before `CInventory::DropItem` activates the shell. Each peer replays the host's flight on its
copy and rests it where the host's rests. The same holds for the host player's own drops, an
avatar's death drop and a script drop on an avatar: on a peer, a ground move out of a live actor
(`xrr_engine_throws_drop`) sends no `GE_CHANGE_POS` and queues no fixup. Wherever a peer may throw a
copy the host's item did not fly, the host marks the item too, so its resting pose is streamed: the
promote arm's spawn (`xrr_handle_player_item_drop`), a restate to the ground
(`xrr_restate_item_to_sender`) and every ground `ITEM_SPAWN` but a pinned one
(`broadcast_item_spawn_to`). These marks retire once settled, explosives and grenades included,
and a mark on an id whose client spawn is still queued waits for it. The throw itself is in
[physics.md](../engine/physics.md#physics); vanilla multiplayer's item interpolation is not reused,
because its gates hold in every xrRazom process
([networking.md](../engine/networking.md)).

`xrr_on_actor_item_drop` still reports what the hook lets through: `REMOVE TRANSFERRED` for a move it
did not make as a drop (a gift, a host-stated move), `REMOVE DEPLETED` when a drop callback already
released the item, nothing for a put or a sell (`xrr_is_container_transfer`,
`xrr_is_trade_transfer`) unless a marked item's server entity is on the ground, and a local-first
`DROP` plus `REMOVE` for a reject the engine grounds itself (an artefact's activation; its answer is
a no-op that keeps the artefact's own pose: a peer never replays the host's stream onto an artefact
whose activation started, `is_physics_prop` in `sync/xrr_physics_sync.cpp` †).

A sale to a host trader takes the same three arms (`xrr_host_process_sell`), and like a put it
restates the item to the seller on every refusal: the NPC gone, the transfer refused, the promotion
refused †. The money the trade UI moved at the click stays moved.

### Gifts

A "Send To" on a stacked inventory cell opens an amount box (prefilled with 1) instead of sending
(`xrr_Action_SendTo`, `xrr_patch_inventory.script`). Confirming re-reads the cell and sends that many
of its items, best condition first, one `GIVE` each; the box counts items, so ammo goes by the box.
The recipient merges a sender's burst into one tip naming the sections (`OnPeerGiftReceived`,
`xrr_net_client.script`).

A "Send To" gift moves the real item. The host's `GIVE` handler (`host_give_item`,
`net/xrr_net_rpc.cpp`) transfers it from the giver's avatar to the recipient's, and that transfer
updates both PeerDb records. If the giver's avatar does not hold the item, nothing is relayed and the
giver keeps it. A gift to the host goes into the host's actor. On a peer recipient,
`xrr_spawn_gift_into_actor` (`sync/xrr_send_to_peer.cpp`):
- when a copy of the same section is already here, under any holder, links it: it states the move
  into the actor itself (`xrr_apply_host_move`, `sync/xrr_item_facts_peer.cpp`, the `ITEM_MOVE`
  apply) and queues the snapshot as a refresh (`xrr_defer_item_props`). The `ITEM_MOVE` ahead of
  `GIVE` may still be parked: when the host creates an item and gives it at once, the copy's spawn is
  still queued on this machine. A claim here would release that copy without cancelling its spawn,
  and the gift's own spawn would then fail on the duplicate id †. The host's creation fact is never
  behind the move: a take of an item whose creation is still queued sends the creation first, under
  the parent it was made in (`xrr_on_world_item_taken`, `sync/xrr_item_facts_host.cpp`) †;
- otherwise claims the host id ([the claim](world_sync_objects.md#the-claim)) and spawns the item
  baked. A claim that must wait parks the spawn.

`GIVE` reaches any connected peer (`xrr_send_to`), but `ITEM_SPAWN` and `ITEM_MOVE` reach only a
world-reachable one. A gift sent while the peer is still joining arrives alone, and takes the spawn
arm.

The giver marks the item (`xrr_mark_send_to_peer_transfer`), so its own drop seam reports a
`REMOVE TRANSFERRED` instead of a drop.

When the host is the giver (`xrr_host_item_intent_give`, `net/xrr_item_intent_send.cpp`), it transfers the
item to the recipient's avatar and sends `GIVE`. When the recipient has no avatar or the transfer is
refused, the gift is refused and the host keeps the item, as on the peer-giver path †.

**Section-only gifts** are the host handing a peer a fresh item, as a use-intent pickup does:
`XrrPlayers():SendGiftSection(netid, section, condition)` → `xrr_item_intent_gift_section`. It sends
a snapshot with no id and an empty sender nick, which makes it a quiet grant with no notice. Only the
recipient's own `ADD` records it. It carries section and condition only, so use it for simple items.

### Money

A player's money lives on its own machine, and the peer is its only writer: a transfer is a message
the target applies to its own actor after its world's progress restore
([player_sync.md](player_sync.md#host-credits-and-the-restore)) †. The sender clamps to its own
balance and sends. The host does not check the sender's balance; its copy of a peer's money
(`PeerPlayerData::money`, refreshed by `PEER_PROGRESS` only; `PLAYER_INVENTORY` carries none) only mirrors the
peer's reports and is always a little stale.

`MONEY_TRANSFER` (`net/xrr_rpc_player_sync.cpp`) has two kinds, `XRR_MONEY_SEND` and
`XRR_MONEY_REFUND` (`XrrMoneyTransferKind`). The sender is `xrr_player_send_money_transfer`, Lua
`XrrPlayers():SendMoneyTransfer(netid_str, amount)`; it refuses without a session, an amount or a
balance, and returns the amount sent (0 when nothing was paid).
- **A peer sender** refuses before its world's progress restore, sends to the host, and deducts only
  when the send went.
- **The host as sender** checks that the target is connected, sends straight to it, and deducts only
  when the send went, so it never needs a refund.
- **The host receiving** (`handle_money_transfer`): for itself, it credits its actor and fires
  `OnMoneyReceived(nick, amount)`; for a connected peer, it
  relays unchanged; when the target has left or the relay fails, it sends a `REFUND` back on the
  sender's connection, and a refund whose send fails is logged as lost. A transfer from a peer whose
  reports a host save load discards is dropped by the dispatcher before this handler. No site touches
  a PeerDb record.
- **A peer receiving** has the message parked until its world's progress restore (both kinds; the
  row is scoped `WORLD`), then credits its actor (`credit_local_actor_money`) and fires
  `OnMoneyReceived`, or `OnMoneyRefunded` for a refund.
- **The accepted loss** †: a transfer parked or in flight when the target's session ends is lost, and
  the sender has paid.

The Lua handlers (`xrr_net_client.script`) refresh the open inventory's money readout and show a tip.
The send button and dialog are in `xrr_patch_inventory.script`: an envelope beside the money readout,
then a recipient list (players whose avatar is live here), then an amount box.

### Container-held writes: the chain window

Workshop, cooking and repair dialogs change items that sit in a box: a toolkit's charge, a part's
condition. On a peer these writes would stay local. So:

1. **`xrr_patch_workshop.script`** wraps `InitCallBacks` of the craft, repair and upgrade dialogs,
   cooking and item repair (and the artefact melter, if installed). After the original, it re-adds the
   button callback so that on a peer it runs the dialog's method inside the **peer chain window**
   (`run_peer_chain`, which closes the window in a `pcall`, so an error cannot leave it open). On the
   host and in solo the click runs the plain method (`XrrOwnsWorld` is true with no session). The
   re-added callback wins because `CUIDialogWndEx::AddCallback` (`ui/UIScriptWnd.cpp`) replaces an
   existing callback for the same control and event. It never overrides the class methods, so mods that
   hook those methods after us still run inside the window.
2. **The window** (`XrrNet():SetPeerChainWindow`, `XrrNetManager::peer_chain_window`, cleared by
   `reset_session_flags` at session end) lets the same Lua chain run on the peer as on the host. Inside
   it:
   - the peer's create gate lets item creates through;
   - a host-owned release is forwarded to the host instead of refused (`alife_release`,
     `xrr_core.script` → `XrrAlife():RequestEntityDespawn`), except for a creature or a squad, which
     stay refused. The forward bypasses the C++ release gate (`xrr_peer_release_blocked`). The host's
     `handle_despawn_request` (`net/xrr_rpc_world.cpp`) refuses a missing entity, an id whose section
     differs from the one the peer read off its own CSE (a stale id must not release the id's
     successor), the actor, any creature, a squad and a player avatar †, then releases with
     `xrr_release_entity`;
   - a write to a container-held item is forwarded (`peer_container_mutate_parent`);
   - a create parented to a box or corpse (Craft From Stashes' partial-ammo remainder into the Hideout
     Furniture `workshop_stash`) is queued at the gated create (`xrr_note_client_alife_create`) and,
     once its client object exists, sent as an ordinary `PUT` (`xrr_tick_window_creates`,
     `sync/xrr_container_intent.cpp`). The host's no-entity arm of `xrr_apply_container_put`
     promotes the leased id into that container, so the later `SE_DATA` report finds its entity †.
3. **The forward is a report, not a request:** `CONTAINER_MUTATE` (`xrr_send_container_mutate`,
   `sync/xrr_container_intent.cpp`) with condition, remaining uses or se data. The peer's
   `xrr_on_remaining_uses_changed` and `xrr_on_item_condition_set` send it only inside the window, not
   while applying a host move, for an item whose parent is a box or a dead `CEntityAlive`, and for a
   tracked section. Condition writes keep the same 1 % change cap as the peer's own items. The local
   write stays.
4. **The host** (`xrr_handle_container_intent`, `net/xrr_rpc_npc_trade.cpp`) accepts only those three
   fields, and only when the item's server parent is the named container: a box, a corpse or a dead
   avatar. It applies the write (`xrr_apply_item_state`), re-reads the item and forwards `ITEM_STATE`
   to the other peers. PeerDb is not touched.

**Why only inside the window.** Outside a click, the peer's own `bind_item` restores its cached
condition and uses onto box children coming online; forwarding those would undo the host's writes. A
peer write from a time event or a scheme is therefore not forwarded, and the next open corrects the
peer.

A parts re-roll queued inside the window keeps that fact (`in_window`), so its later `SE_DATA` is
forwarded too.

**A uses write to an item the host holds offline is dropped**, with a log line. Remaining uses are not
on the server entity, so a silent apply would lose the charge.

The host's own writes to a box or corpse item reach peers as `ITEM_STATE` (`host_voices_item`), its
condition on every write, under the same cap.

### How a peer applies host moves

`xrr_move_item` (`sync/xrr_possession.cpp`) is the peer's counterpart of `xrr_transfer_item`, with the
same vanilla events. Only the fact handlers call it (`apply_item_move`, `link_existing_copy`,
`sync/xrr_item_facts_peer.cpp`), with `host_stated = true`. It returns `XrrMoveResult`:
- `Applied`;
- `NoOp`: the server entity already says so (tested before any look at the local copy);
- `InFlight`: online, but the client object is still in the net queue, so the caller defers;
- `Refused`: logged, naming the server-entity parent.

It keys online-ness on the server entity's `m_bOnline`, never on "has a client object", and reads
parentage from the server entity. It refuses a destination that would refuse the take (`CanTakeItem`,
checked first, because a refused take on a peer is destructive), and moves offline holders through the
a-life graph.

- A host-stated move out of the local actor is marked (`xrr_verb_is_moving_own_item`, 3 frames †), so the drop
  seam reports `REMOVE TRANSFERRED` rather than a drop.
- **A ground move out of a live actor is thrown, not placed** (`xrr_engine_throws_drop`): the
  local actor or an avatar mirror runs the engine's drop, the placement writes only the server
  entity, and neither `GE_CHANGE_POS` nor the 0.15 m fixup touches the shell; the host's physics
  stream settles it ([Drops](#drops)) †. Any other holder's ground move is placed as stated.
- **An applied move leaves the item saved** (`flCanSave` on): it carries the host's id, so every
  re-sync links it instead of duplicating it.
- `ITEM_MOVE` and `ITEM_SPAWN` never name an actor with id 0, and a raw 0 parent is dropped. The host's
  own actor is `XRR_PARENT_HOST_ACTOR` (0xFFFD); the receiving peer's own actor is `XRR_ITEM_DEST_SELF`
  (0xFFFE) on moves and `XRR_PARENT_OWN_ACTOR` (0xFFFC) on spawns (`core/xrr_id_space.h`).
- **A peer's `ITEM_REMOVE` releases the copy wherever it sits**, the peer's own inventory included
  (`xrr_handle_item_remove`): the host decided from the authoritative view. The one host cause that
  reaches a peer's own pockets is a quest turn-in; see
  [quest_task_sync.md](quest_task_sync.md).
- **Peer-local cleanup that would delete host items is off.** `release_item_manager.clear()` (the aged
  ground-item cleaner, a 5 s timer) is gated on a peer (`xrr_patch_client.script`): the host's own
  releases reach peers as `ITEM_REMOVE`.

**Deferred props.** A moved item's client-only fields wait for its holder's client object
(`xrr_defer_child_props`, `sync/xrr_container_sync.cpp`):
- a holder with a queued online (`MirrorRegistry::awaiting_online`) defers for
  `HOLDER_ONLINE_PROPS_DEADLINE_MS` (120 s), and the holder's container refresh runs on apply;
- a live holder takes the default defer (2 s);
- otherwise the props are baked into the item's server entity when it is offline, the se data is applied,
  and every pending entry for the item is dropped: the item may predate this fact, and an older deferral would replay
  pre-fact state when the holder came back online. A distance-offline holder has no client object coming.

On a peer, `xrr_defer_item_props` keeps one entry per item, with the later deadline, and writes the se blob
into the server entity first. `xrr_tick_pending_item_props` drops an entry whose server entity is gone
silently, one whose live object now wears another section with `DROPPED … recycled id`, and one past its
deadline with no live object with `EXPIRED`.

## Bolts

Vanilla never saves bolts: `CSE_ALifeItemBolt::can_save()` is always false, and the actor's bolts live
in its `m_data`. So a peer's bolts need their own rules.

- **A thrown bolt has one id, the host's, on every machine.** The peer destroys its fake missile, and
  the host spawns the real one and relays it to everyone, the thrower included (the throw is in
  [player_sync.md](player_sync.md)). The host's twin has `flCanSave` off and vanilla's own destroy
  timer, and so does each peer's copy (`drain_pending_grenades`, `mirror/xrr_mirror_spawn.cpp`). A copy
  flies at the host's id or not at all: a failed claim drops it.
- **The relay is the announcement.** `xrr_suppress_world_item(id, 0, spawn_only = true)`
  (`sync/xrr_item_facts_host.cpp`) swallows only the duplicate `ITEM_SPAWN`; a pickup within the next
  2 s still sends its `ITEM_MOVE`.
- **Picking one up.** The host's own thrown bolt is a non-a-life fake missile, so the ground pickup
  falls back from the a-life registry to the server entity, and the transfer gate is "online or live".
  This also covers an NPC's bolt on the ground. `xrr_transfer_item` does not warn about `flCanSave` on a
  thrown missile still waiting to expire.
- **Expiry.** A free-standing destroy goes out as `ITEM_REMOVE DESTROY`
  (`xrr_on_world_item_destroy`, `sync/xrr_item_facts_host.cpp`), looked up as a server entity so an
  unregistered item counts: for the host's thrown bolt or dropped gore debris it is the only thing
  that ends the peers' copies. A thrown grenade detonating is not sent: every machine runs its own fuse.
- **Destroyed in its holder.** A held destroy is looked up the same way, so an unregistered item
  destroyed in a holder sends its `ITEM_REMOVE` too †: an NPC's bolt, a corpse's gore debris, an item
  spawned into a monster, the host actor's or an avatar's bolts. For an NPC's bolt that remove also
  drops a peer's parked spawn of it (`xrr_handle_item_remove`), which would otherwise claim the id
  after the host reused it. The holder's offline switch never reaches this hook (`Perform_destroy`);
  `ENTITY_OFFLINE` drops the peer's bolt instead (`xrr_release_bolts_of`).
- **Leaving a holder.** A bolt-class item with no registry row that is rejected by a holder (a
  corpse's gore debris, an avatar's promoted bolt) goes out as a ground `ITEM_SPAWN` like any other
  reject (`xrr_on_world_item_reject` falls back to the server entity). A throw is not such a reject: the
  fake missile leaves the in-hand missile, not a holder.
- **An NPC's bolt is client-only** (`m_bALifeControl` false, no simulator pointer): vanilla's
  `remove_online` drops it rather than filing it offline. So a parented bolt fact for a holder that
  is offline here waits for the holder's online, even when this machine already holds a bolt at the
  id (`spawn_item_into_parent`, `sync/xrr_item_facts_peer.cpp`), and `xrr_move_item` refuses any
  client-only item bound for an offline holder: `switch_offline` on one dereferences a null simulator.
- **In a hand,** a bolt is machine-local: the peer's copy of an avatar mints its own
  (`CXrrPeerAvatar::mint_local_bolt`, `bolt` and `bolt_bullet` only, `xrr_section_is_bolt`).
- **PeerDb is a peer's only bolt carrier** across joins and loads. A bolt `ADD` records it and never
  promotes it into the avatar.
- **After a cross-level host transition** the peer re-mints its bolts from its own save under new ids,
  so the recorded bolt ids name nothing. The host sets `bolts_await_report`
  (`net/xrr_net_level_change.cpp`); while it is set, the gear re-take and the materialise skip bolt
  records, so neither squats an id the new lease may hold. The next inventory report or gear serve
  clears it, and `xrr_promote_reported_lease_bolts` (from `handle_player_inventory`) promotes the
  reported bolts on the sender's own lease ids into the avatar.

## Containers and loot

What `CONTAINER_OPEN` prepares and what `CONTAINER_READY` carries is in
[world_sync_objects.md](world_sync_objects.md#boxes-corpses-and-traders). Contents reach every peer as
item facts, opener or not; `CONTAINER_READY` only says the host's preparation is done. The sections
below cover what sits on top.

### Stash reads: the world m_data mirror

Some mods read a whole world registry in `m_data` to find stashes near the player. A peer has no such
table, because a peer never saves the host's `m_data`. `WORLD_MDATA` mirrors a short manifest of keys
(`xrr_world_mdata.script`): `player_created_stashes`, `workshop_stashes`, `anomalous_hidden_stash`,
`anomalous_stashes`, `multifetch_data`. A mod patch may append its own key at `on_game_start`;
`xrr_patch_inverno.script` adds `xrr_inverno_world`, the host's day temperature and snow state.

The rotation, the immediate push (`XrrWorld():TouchWorldMData`) and the apply are described for mod
authors in [modding_guide.md](modding_guide.md) §5.6. The host side (`sync/xrr_world_mdata.cpp`):

- **The rotation runs only on a host with peers** (`xrr_world_mdata_tick`): one key every 5 s, read
  straight from `m_data` (no `save_state` fire), byte-diffed against a cache, sent to every peer
  including one still joining. A key that went absent is sent empty and the peer clears it; an
  unreadable `m_data` is never sent as absent.
- **The host's join push leaves the broadcast byte cache alone** (`xrr_world_mdata_send_join`, at
  `CLIENT_READY`). That cache records what the already-connected peers hold; refreshing it at a join
  would leave them on stale bytes. The join push sends every key, absent ones too, so a rejoining peer
  drops a stale entry.
- **A key joins the manifest only if a peer-side whole-table reader exists and is safe to run.**
  `harvester_stashes` fails that test: `bind_artifact_harvester` walks the whole table, and a peer
  running it duplicates artefacts. `stove_stashes` has no whole-table reader, so there is nothing to
  gain; `xrr_patch_hf_expansion.script` handles it.

`WORLD_MDATA` is not a join-flow message, so the peer applies the join push after its first update.

### Container contents across the offline switch

Vanilla's offline switch releases a child that `!can_save()`. A peer holds the host's items with the
host's flags, so such a child is a host item, and releasing it would delete it on the peer. Two engine
guards keep them:
- `CSE_ALifeInventoryBox::add_offline` (`alife_dynamic_object.cpp`) skips the release under
  `xrr_is_peer_session()`;
- the trader and NPC version (`alife_trader_abstract.cpp`) skips it for a remote-authored entity or a
  corpse (`xrr_is_remote_authored_or_corpse_se`).

### Corpse loot

**Corpse loot is generated at the first open, by vanilla, on the host.** Nothing generates it at death.
That keeps every mod wrapper on `death_manager.create_release_item` in the chain (Haruka's Scavenging
XP, FDDA body search, Ironman).

1. **Peer → host: `CONTAINER_OPEN`** with kind corpse.
2. **Host:** `handle_container_open` (`net/xrr_rpc_npc_trade.cpp`) calls Lua `xrr_ensure_corpse_loot`
   (`xrr_net_client.script`). It sets `_G.xrr_looting_for_peer`, so a wrapper can tell the looter is a
   peer, runs `create_release_item` through the module field (so wrappers fire), then
   `item_money.actor_on_loot_money`. The reply waits a server tick
   (`xrr_schedule_deferred_box_send`), so the created items are in the inventory. A dead player's
   avatar (`xrr_is_player_dummy`) skips the Lua call: its body holds the player's real gear.

**Each machine's per-player riders fire at its own first open.** Vanilla's `death_dropped` flag is set
inside `create_release_item` on the machine that runs it. The peer runs its own vanilla branch at its
first open, over a body whose item-minting leaves are muted, and sets its own flag. So XP, the faction
encyclopedia unlock and `npc_on_use` fire once per machine. The cost: after a peer opens a corpse first,
the host's own later open finds the flag set and gets no XP or unlock for it.

**On a peer, only the leaves are muted** (`xrr_patch_client.script`): `death_manager.create_item`, the
`try_spawn_*` family, `spawn_cosmetics`, `set_weapon_drop_condition`, `keep_item`, money, treasure and
random loadouts. `death_manager.item_by_story_id` is emptied and kept empty, because its condlist's
info effects would replicate. `create_release_item` itself stays, so mod wrappers on it still run.
`guaranteed_loot`'s `npc_on_use` is unregistered on the peer. The mutes cut noise; what makes a peer
inert is the peer's create gate (`xrr_client_alife_create_blocked`), which refuses every create that is
not parented to its actor, and the host-owned release refusal in `alife_release` (`xrr_core.script`).

**Haruka Scavenging, the worked example** (`xrr_patch_skills.script`): on a peer the scavenge effect
runs with skill 0 (the XP grant only) and sends the use-intent verb `skills:scavenge` with the peer's
skill, and the host runs the world pass with that skill. On the host, the patch's `create_release_item`
wrap cancels Haruka's XP time event when `xrr_looting_for_peer` is set.

### Mutant loot

Mutant parts are virtual. Vanilla `ui_mutant_loot` rolls the table on first open, caches it in the
corpse's pstor (`loot`), and spawns straight into the looter. Monsters are not inventory owners, so
container sync cannot carry it. `MUTANT_LOOT` (`sync/xrr_mutant_loot_sync.cpp`) has four sub-actions:
`REQUEST`, `STATE`, `CLOSE`, `LOOTED`.

1. **Peer → host: `REQUEST`.** The peer's wrap of `ui_mutant_loot.start` sends it and opens nothing
   yet.
2. **Host** (`OnMutantLootRequest`, `xrr_net_server.script`): takes the per-corpse lock, sets the
   `looted` flag, and replies `STATE` with a verdict:

   | Verdict | Meaning |
   |---|---|
   | 0 | granted; the stored remainder of a part-looted corpse follows |
   | 1 | nothing to loot |
   | 2 | decayed (`mutant_loot.ltx`, default 7200 s) |
   | 3 | in use by another player |
   | 4 | granted; nothing stored yet |

3. **Peer:** on 0 or 4 it opens vanilla's own UI. On 4, vanilla `FillList` rolls the loot **on the
   looter**, so the looter's skill XP, hunt-kit bonus and kill tracker all fire on the peer.
4. **Peer → host: `CLOSE`**, with what remains. The host stores it (a nil table stores nothing: an
   empty table would read as "rolled, empty"), releases the lock and broadcasts `LOOTED`.

**The lock has no timeout.** Only `CLOSE` or the peer's disconnect releases it.

**FDDA's animation re-enters `start`.** The wrap passes a call carrying `ea_flag` through
synchronously, because FDDA reads `ui_mutant_loot.GUI` right after it, and only defers the first
call. If the request cannot be sent (the corpse is not mirrored), it falls back to a local open.

**The host must not roll for a peer.** The roll's tail (XP, voice lines, kill tracker) is
looter-centric; on the host it would credit the wrong player. It is the same mistake as replaying the
take callback.

### Traders

A peer's trader mirror runs no `xr_logic`, and vanilla `trade_init` would read the spawn's `[logic]`
rather than the host's live one. So the peer would price with the wrong trade profile. The trade UI
is Lua, so the peer's local `trade_manager` entry is the whole pricing truth.

1. The host's `CONTAINER_READY` for a trader carries the trader's live trade cfg path, read by Lua
   `xrr_get_trader_cfg`.
2. The peer applies it before the window opens: `apply_trader_profile`
   (`sync/xrr_trade_sync.cpp`) → Lua `xrr_apply_trader_profile`, which stores it in
   `XrrTraderProfiles[id]` and re-inits trade.
3. `xrr_patch_client.script`'s `trade_init` wrap substitutes the stored profile, so a later generic
   re-init cannot undo it, and its `trade_manager.update` keeps the profile without restocking.

No vanilla trader changes its cfg at runtime, so one profile per open is enough. Buying and selling
are intents; see [xrr_sync_reference.md](xrr_sync_reference.md#trade-has-no-message-slots).

### A dead player's body

Opening a dead avatar opens the loot window (`CUIGameSP::StartCarBody` does not check the class), but
the list is empty: vanilla `UIInventory:IsInvOwner` (`ui_inventory.script`) accepts only
`IsStalker(npc)`, `IsStalker` (`_g.script`) admits only the stalker and actor classes, and the avatar
is `clsid.xrr_avatar`. xrRazom's `IsStalker` substitution (`xrr_patch_common.script`) covers named call
sites, not the loot window. Script looters skip it the same way (`xrr_patch_autolooter.script` tests
`IsStalker`).

This is deliberate: looting a dead peer was enabled once and moved most items onto the ground under
new ids, so it was hidden rather than fixed. That was measured before drops and puts became
identity-or-nothing; today's behaviour is unmeasured. A dying peer drops only its active-slot item
(`CActor::Die`), through the routed drop, and it ends on the host's ground at its id
(`drop_on_death.lua`); nothing else reaches the rest of its items. The settlement code ([Death settlement](#death-settlement)) and `CONTAINER_MUTATE`'s
acceptance of a dead avatar stay in the tree.

## Rules

- **Never mint a fresh id for an existing item.** Move it, restate it, or refuse. A fresh mint under a
  number the peer cannot reach is how items duplicate.
- **Resolve a named id by that id alone.** Never chain a section or position match behind it.
- **Bake before online.** Never let a callback capture an item that is still at section defaults.
- **Only the holder states an item's Lua blob.** Use `matcher_of` for anyone else's item.
- **Never run actor-centric vanilla for a peer on the host** (the take callback, the mutant roll).
  Give host bookkeeping an adapter on a seam instead.
- **Roll on the looker or the looter,** not at capture and not on a machine that substitutes for
  them.
- **The machine that moves an item records it; the machine that applies a move stays silent.**
- **A peer applies a host fact; it does not second-guess it** from its own, laggier view of the holder.
  A fact handler lands the fact or logs a divergence; it never drops it on its own liveness view.
  Facts carry no detection payload (no section on `ITEM_MOVE`): a stale copy is fixed at its producer.
- **Adding a snapshot field** means the field table, the codec, the three PeerDb converters and the
  sidecar order.

## Decisions that stand

- **Possession is a parent transfer of one entity, never destroy and re-mint** (`sync/xrr_possession.h`).
  The earlier channels destroyed and re-minted, matched by section and condition.
- **Intent up, facts down: two channels, not one.** `ITEM_INTENT` `ADD`/`REMOVE`/`MUTATE` are a peer's
  report on its own inventory, recorded in PeerDb; `ITEM_SPAWN`/`MOVE`/`REMOVE`/`STATE` are the host's
  statements about entities it owns. Merged, the peer would lose authority over its pockets or gain it
  over the world, and a fact about an entity cannot fill a PeerDb record that outlives it (the avatar is
  destroyed at every transition and save load). They share one field codec. The fact is named
  `ITEM_STATE`, not `ITEM_ACTION`, because `ITEM_INTENT` is already the verb. There is no MOVE report:
  a move needs two endpoints and an existing entity, which is the verb's job.
- **Takes are routed, not predicted.** With no optimistic local take there is nothing to correct; a
  refused intent is answered only on divergence, and contention gets nothing.
- **Detach stays a request.** A section-swap scope detach creates a new weapon and an addon and
  destroys the old weapon; an in-place detach changes the weapon and creates one addon. Neither is one
  entity moving.
- **The CSE parent is the claim.** Contention is counted, never arbitrated: no claim registry, no
  first-wins arbitration with revocation. Vanilla never speculates, so it never undoes.
- **`REMOVE` decides from the parent, not the reason byte.** A reason-driven destroy destroyed an item a
  same-drain `DROP` had already grounded.
- **`0` never names an actor on the wire.** A real reserved id for the host actor would fight
  `AC_ID = 0` in the base scripts and need a translation on every send; sentinels make the ambiguity
  inexpressible.
- **No host-side alias table.** When the loaded world owns a recorded id, the item stays PeerDb-only at
  the key the peer uses. Re-keying and telling the peer has only two implementable forms, destroy and
  respawn in the player's hands or a host-side id map. Acquired items are not re-keyed onto protected
  ids either.
- **A departed peer's gear is a bare generator mark**, vanilla's own "exists, not online" shape. Kept
  as saveable offline entities, they would dangle in a save whose avatar is not saved.
- **No renumber-and-announce**, no persistent translation map: every mod that stores an id would need
  the announcement, including ones nobody has read. Pre-v13 sidecars are not migrated; they re-key once,
  loudly.
- **`reserved` is a set**: a duplicate would free one id twice, and the generator's free has no check in
  Release.
- **The floor counts max players, not sidecar characters**: only connected peers hold a lease.
- **No runtime eviction of reserved ids** (declined on measured numbers; re-read the freshest census
  before reopening). If ever built: free marks only, never PeerDb records; skip connected peers and
  bundles in flight; free with the engine's timer, never 0. A per-peer reservation cap was rejected: no
  rule says which items keep their ids.
- **Lease 512**: a world entry draws 6–40 ids, and one 542-id spree survived two refills.
- **No lease revoke.** After the seam fix no path loses a leased id that matters. If the loss line ever
  fires on a transition, the shape is a leading sub-action byte on `ID_LEASE_GRANT` (grant/refill,
  revoke), sent from `CLIENT_READY` ahead of the drain.
- **Direction, not built: the peer never mints at all**, as in vanilla MP; that would retire the
  lease.
- **`new_game` reserves after `spawn_new_objects`**: every object is in the registry first, and a peer
  build registered the host's rows at the host's ids.
- **Softcore death:** a dead peer's gear survives death; settlement closes the corpse-dupe window
  instead of a hardcore loss.
- **The dead avatar's loot window stays empty.** Re-enabling it is a design job, not a flag to flip.
- **Bolts stay in PeerDb**, the only persistence they have. Dropping them from reporting was rejected,
  and so was a lease → gear id handoff, in favour of `bolts_await_report`.
- **A thrown missile has one minter**, as vanilla MP had it. The thrower's prediction bought one round
  trip of local flight the host overwrote anyway, at the cost of a link message and a translation table;
  the throw swing masks the round trip. Under unlimited bolts, `CanTake` stays vanilla's default
  (takeable): computing it on the host could read "unlimited" before the difficulty lands and lock bolts
  under limited bolts.
- **Lua item data is declared, not discovered**: `m_data` is full of id-keyed tables that are not
  per-item. One aggregate pair with a complete set makes a missing key a delete (11 B per item against
  80–142 B per key). Ownership is per entry, not per key. The reserved key `"m_data"` cannot be renamed:
  PeerDb sidecars store blobs opaque.
- **Content signature, not table identity**, bounded to the local inventory; a whole-table walk was
  measured at about 1000× the cost. The baseline advances at detection, not at send: a voice dropped as
  an unknown pid is restated by the `ADD` that follows.
- **Not declared, on purpose:** `device_condition` (the snapshot's resolved condition carries it) and
  `cond_t` (Artefacts Reinvention adopts the live condition).
- **No peer-side fallback parts mint.** Minting a missing table locally fixes the crash and makes the
  peer improvise host state; a host item without a table is a delivery bug. Host settings are
  authoritative for WPO rolls.
- **One runtime seam for se data**, the `se_save_var` wrap.
- **An item row keeps its `client_data`**, the item's starting state on a peer, including what the
  record cannot hold (a grenade-mode primary, the pose, zoom, a mod binder's `load`). Each fact that
  can change while the copy is offline has its own home instead
  ([why](../designs/architecture/xrr_network_architecture.md#7-rejected-alternatives)).
- **A modular weapon's scope lives on the server entity**, where vanilla keeps the other addon state.
  Rejected: a deterministic roll (loses the attached optic), spare `addon_state` bits (assigned straight
  into `m_addon_flags`), applying after spawn (too late: `net_Spawn` already loaded the wrong scope).
  `INV_F_ADDON_STATE` grew a byte instead of a new mask bit. The container detach is routed at the
  engine seam every caller passes, not in a MAS patch.
- **Animation props are real items, never a cosmetic copy.** The copy duplicated the host's item and
  showed props the host refuses. `anim_item` was the wrong key ("NPC-only, never on corpses"); the
  hazards were "no cform" and "transient", and using it dropped real loot from peers. The avatar's own
  guitar-style prop and its detector-slot devices stay cosmetic.
- **Container-held writes are a report, not a request**, addressed like a container op but applied like
  `MUTATE`. Not `MUTATE` itself, which resolves against the sender's avatar and would trigger
  `REQUEST_INVENTORY`. One C++ seam catches every direct `set_remaining_uses` / `set_condition`, with no
  per-mod list. The gate sits on the button callback, not the class method, so a mod that binds after us
  (a `zzzzzz_*` wrap of the method) still runs inside the window.
- **The chain window is scoped, never global.** Outside it the peer's refusal of a host-owned release is
  load-bearing: corpse loot, furniture and mod sweeps rely on it. Inside it the peer runs the mod chain
  rather than a re-implementation: the old hand-written peer branches lost Keep Crafting Window Opened
  and copied the mods' `local` constants by hand.
- **Mirror the host's actual stash tables, not an inference from map spots.** Hideout Furniture
  registers a stash with no map spot, and writers add the spot before the table entry. `WORLD_MDATA` is
  its own host-authored channel, not a `PEER_PSTOR` sub-action (that one is peer-authored and
  per-peer). If peer saving ever lands, every manifest key must stay out of it.
- **Corpse loot is lazy, as in vanilla**: the first open is the event mods hook, and generating at
  death broke every rider. Mute the leaves, not `create_release_item`. The world half runs once, on the
  host; the per-player half runs on each machine's first open.
- **Money is sender-authoritative**, with no request and echo. The only race, the target leaving before
  the host receives it, is what the refund covers. No range check: money is digital.

## Logs and debugging

Host:
- `[xrRazom][idspace] host session start …`: the id census (`log_high_water`), four lines ending in
  `offline gear reservations=N floor=F free=M`. It runs once per session start, before the session's
  growth.
- `re-reserved N leased id(s) after alife load (M lost to the loaded world)`, after up to 8
  `lease id … already taken AT ALIFE LOAD — occupant …` lines (`host_reserve_lease_records_after_load`).
  On a transition M must be 0; a save load prints neither, its leases freed before the load.
  `lease id … is NOT reserved` comes from the audit.
- `gear serve: N served (M newly marked), K minted`, and `gear serve: recorded id … re-keyed to …` for
  each re-keyed entry.
- `skipped at floor`: a peer whose gear ids were not reserved at load.
- `[xrRazom][INV] MUTATE for unknown pid=…`: a peer reported an item the host does not record.
- `InvRemove no-op`: a `REMOVE` after the entity was already moved; expected after a drop, never
  after a put or a sell, which send no `REMOVE` †.
- `container-put: … put back to the sender`, `… restated to the sender`,
  `trade-sell: … the sender's copy retired`: a refused put or sell put back, restated where the host
  holds it, or retired with no host entity †.
- `pickup: id … names nothing here — refused`, `id collision, ignored`: a ground pickup refused.
- `drop: … names key …, not a shared id — refused, unanswered`: a drop the host cannot tie to an
  entity; the dropper's item stays busy until the level ends †.
- `[xrRazom][route] DROP queued: …`, `DROP sent: …`, `DROP of … dropped before sending`: the peer's
  routed drop; `drop: DROP of … from …` and `drop: id … grounded — answered to the sender`: the
  host receiving and granting it; `use of … refused: its drop awaits the host`: a use refused
  meanwhile.
- `take: xrr_host_on_peer_item_take missing`: the item moved with no take callback.
- `![xrRazom] container_mutate: refused item=… cont=… mask=…`: a container write with a wrong field,
  holder or parent.
- `offline on host — uses write dropped`: a container write to an item whose box is offline on the
  host.
- `settlement: … looted off … corpse`: an item taken off a dead avatar left its PeerDb record.
- `[xrRazom][ItemMData] prime still pending after N ms — serving …`: the m_data hold hit its
  ceiling.
- `[parts] minted on look id=… con=…`: a parts roll for a peer's look.

Peer:
- `Gear injected … (N id fallback(s), …)` and `gear restore: id=… taken locally — minting
  identity-less`: a served id could not be adopted. Any nonzero count is a finding.
- `[xrRazom][ItemMData] primed on […]`: the declared keys, once per session.
- `inbound key … is not declared here — dropped`: a rider key this machine does not declare.
- `already parented — no-op`, `mid-destroy … refused`, `online with no object yet … in flight,
  deferred`: the three answers of `xrr_move_item` before it moves anything.
- `[route] DETACH_ADDON intent: weapon=… addon=…`: a container-held addon detach sent to the host.
- `[xrRazom][srm] refused host-owned`: the peer's `safe_release_manager` refused a host id.

Warning signs: repeated `MUTATE for unknown pid` lines, and `ItemState … refused` outside the first
seconds after a load.

**Reproducing an offline-box bug on GAMMA.** GAMMA's Alife optimization takes a box offline when it
is more than 495 m from every player, and widens the switch radius to 1250 m for 10 s after every
level load and sleep (through vanilla's `auto_switch` mechanism, `xr_patch.script`). So a repro needs
the box far away *and* some minutes on the level; otherwise the box never goes offline and the test
silently reads as "no bug".

## Known gaps

The gaps shared with all non-creature sync (client-only fields on a still-spawning item, the item
props timer, the parks with no deadline) are in
[world_sync_objects.md](world_sync_objects.md#known-gaps).

Instance record:
- † **Each machine rewrites the runtime block of its own copy.** `CWeapon::instance_runtime_sync` runs
  on every copy from `UpdateCL`, so a copy whose magazine came from the ammo fields (one type) replaces
  a mixed-magazine block it was sent. Only the holder's copy and what it reports keep the round order:
  the host's copy of an avatar's weapon, and the rows built from it, end with the host's view.
- † **Script modifiers run wherever their script does.** A modifier a script adds on every machine is
  applied by each copy and also sent by the holder; the record is only consistent if such scripts run
  on the holder alone.

Ids:
- **A `DROP` for an id the host has already destroyed re-creates the item only at a leased id.**
  `xrr_handle_player_item_drop` refuses an id the dropper neither leases nor reports and retires the
  dropper's copy, so a turn-in racing the peer's drop is not re-created. An item at an id still
  leased to the dropper is promoted again (`xrr_promote_leased_id`) †.
- **A gear record can sit on a saved entity**: the after-load re-take logs it as taken and skips it each
  load (up to 8 lines), and nothing removes the record.
- **The census samples only at session start**, so the id budget during a long session is not logged.
- **A peer grenade's copy whose claim waits** is retried until 2 s and 60 frames have both passed
  (`GRENADE_WAIT_MS`, `GRENADE_WAIT_FRAMES`) or the section's `destroy_time` has passed in real time,
  whichever comes first (`MirrorRegistry::drain_grenades`), then shows no visual (`not claimed here in
  time — no visual`) †; the damage is the host's either way. The fuse is the bound because the host says
  nothing to peers when a detonated missile is released: `xrr_on_world_item_destroy` skips one
  (`is_thrown_grenade_detonating`), so the host's id may be re-minted after the fuse. A copy whose id is
  taken by another object during the wait (one not being released) is dropped, `taken here by … while
  waiting — no visual`, so the claim never evicts what may be the host's re-mint; an `ITEM_REMOVE` for
  the host's id ends a waiting copy (`MirrorRegistry::drop_waiting_grenade`, from
  `xrr_handle_item_remove`). A copy that lands late still gets a fresh full fuse from
  `peer_activate_throw` †.
- † **A chain-window write can cross a host write on the same box item.** The host's `ITEM_STATE` with
  key `a` is in flight while the peer, in the chain window, writes `b`; each machine applies the other's
  blob after its own, so the host and the other peers end on `b`, the writer on `a`, until the host's
  next state for the item. A host write still queued when the `CONTAINER_MUTATE` lands is lost. Accepted:
  closing it needs an echo to the writer or host-run window verbs.
- † **A forwarded `MUTATE` can come from a sender that no longer holds the item** where its PeerDb row and
  the holding disagree: a `PLAYER_INVENTORY` captured before a host move and landing after it restores
  the row; a host move of a live avatar's item that bypasses `host_transfer_item`; an id left
  `NOT materialised` because the loaded world owns it. The forward then replaces that item's se data on
  every peer. Accepted: closing it needs a gate that refuses a `MUTATE` unless the host entity is
  parented to the sender's avatar.
- † **The item-parts resync queue is keyed by id alone** (`xrr_enqueue_parts_resync`), so a mark left by an
  id's previous tenant may fire on the new one. Not verified.
- **A peer mint before the first grant logs nothing**: `xrr_lease_draw` returns no id silently and the
  caller mints a fresh local id. Only a dry pool after a grant logs `lease pool DRY`.
- Older-sidecar residuals: a pre-v13 sidecar's re-take order is arbitrary; an inventory report after the
  materialise can leave bolts at old ids; a dry-pool local mint on an offline peer's mark is refused at
  `ADD`.

Possession:
- **A host-issued move's client-side reactions are not silenced.** `xrr_verb_applying()` is
  call-scoped and the client events run a step later, so the mutation seams may report a host-issued
  move back. The host's `SLOT`/`PLACE` skip absorbs part of it.
- **A promotion the host refuses retires the sender's copy** (`RETIRE`) †, where it used to stay in
  the peer's container.
- **An item whose drop is in flight can still be consumed in place** †: a reload from such an ammo
  box, unloading or detaching from such a weapon, and attaching such an addon (or to such a weapon)
  change or destroy the peer's copy while the host grounds the avatar's. The follow-up `REMOVE` or
  `MUTATE` finds nothing in the avatar, so the host's ground copy keeps the old state, or a consumed
  box or addon survives there. Open by decision; eating and a script release are refused.
- **A drop still unanswered at a level change is re-reported on the new level**: the actor's respawn
  there sends an `ADD` for every held item (`xrr_on_actor_item_take`), the in-flight one included,
  because the drop's mark ended with the old level. The host's PeerDb then lists an item its own
  transfer grounded; `host_materialize_avatar_inventory` skips the id, held by the old level's
  ground copy, and keeps the row until the retire's `REMOVE` and the next inventory report erase
  it (`drop_answer_across_transition.lua`). A save in that window would carry the row, and loading
  it would hand the item back beside the ground copy †.
- **A drop the host could not read or answer stays busy until the level ends** †: a `DROP` the host
  cannot parse, one that arrives with no a-life or no level, and one naming no shared id get no
  answer (each logs one line on the host), so the peer's mark has no answer to end it.
- **A script give of an own item to a live NPC with no transfer mark** still reaches the local-first
  tail of `xrr_on_actor_item_drop`: the host grounds the avatar's copy and the granted answer then
  moves the peer's copy out of the NPC onto the ground †.
- **A thrown drop converges only through the unreliable physics stream** †. A peer whose ground
  move was still deferred until after the host's item retired from the stream (its flight, about
  3 s of 100 ms entries at rest, then three settled poses), or that lost every entry, keeps the
  copy where its own throw put it. A peer holding the item under an offline avatar mirror gets the
  host's record, the holder's spot at the drop, not where the host's shell came to rest.
- **The promote arm is not thrown on the host** †: an item the avatar did not hold (a bolt, whose
  `ADD` never promotes, among them) is spawned at rest where the dropper stood, so the dropper sees
  its own throw pulled back there by the stream.
- **A moving dropper sees its item step** †: it throws from where it stands when the answer
  arrives, then the replay moves the copy onto the host's flight, which starts from the avatar's
  interpolated position, so at a run the copy jumps about half a metre to a metre.
- **A peer's `drop_item_and_teleport` loses its point** †: the routed reject leaves the item held
  when the `GE_CHANGE_POS` arrives, and the answer throws it from the actor (vanilla's
  `xr_effects.drop_object_item_on_point` is the one base caller).
- **The dropper's exclusion from the ground spawn pops on the first fact for the id** within 2 s
  (`xrr_suppress_world_item`): a fact other than that spawn in the window skips the dropper †.
- **A `REMOVE` with no PeerDb row for the id checks no section**: it names none, so it acts on
  whatever the avatar holds at the id. `ADD`, and a `REMOVE` with a row, check the section the peer
  named (`xrr_avatar_holds_item`).
- **An `ADD` recorded before `CLIENT_READY`** (no avatar yet) is recorded without a promote.
- **A mid-play bolt `ADD` never promotes**; only an inventory report does.
- **`xrr_move_item`'s server-entity-to-world arm** writes position, node and game vertex but not the
  angle.
- **A refused host-as-giver gift gives the host no feedback** beyond a log line.

Item data:
- **Only `CWeaponMagazined::ReloadMagazine` reports a peer's reload.** `CWeaponSSRS::ReloadMagazine` (no
  `inherited` call) and every item weapon's `AddCartridge` (`CWeaponShotgun`, `CWeaponAutomaticShotgun`,
  `CWeaponRG6`, `CWeaponSSRS`) bypass `xrr_on_weapon_reload`, so a shotgun's or
  launcher's reload reaches the host only with a later report; whether `store_inventory` corrects the count
  is unverified.
- **A gifted or looted weapon may record an empty launcher** where the engine does not refill
  `m_magazine2` at `net_Spawn`: the recipient's `ADD` captures the launcher before `apply_to`
  refills it, so its PeerDb record can say 0 rounds. With the engine's refill from the baked
  `a_elapsed_grenades` the capture sees the rounds †.
- **A weapon in grenade mode has no record home for its primary count** † (two layouts, above). A
  copy that reaches a peer in grenade mode without a blob comes back with an empty primary. A
  snapshot of a weapon offline in grenade mode (`xrr_item_snapshot_of_se`) states its primary as
  empty, because a whole-item snapshot has no "unknown" count, so a recipient's live copy loses its
  primary rounds (a loss, never a duplicate). The masked `ITEM_STATE` path never sends that 0: the
  host states `AMMO_ELAPSED` only from a live weapon. A launcher fact (`GL_GRENADES` without
  `AMMO_ELAPSED`, or an `ADDON_STATE` that removes the launcher) on an offline copy in grenade mode
  with a blob drops that blob, the primary's only carrier, so the copy comes back with an empty
  primary; a fact that also states `AMMO_ELAPSED` keeps it, and an `ADDON_STATE` or `AMMO_TYPE` fact
  alone leaves the magazines and the blob untouched. Dropping the blob also loses what only it held for that one item: its
  ground pose and any mod binder tail.
- **An old save's launcher reads empty in a record-only snapshot** †: on a save from a build before
  the launcher record write, the record's grenade byte is 0 while the blob holds the grenade, so
  `xrr_item_snapshot_of_se` of such a weapon states an empty launcher to a peer's live copy until the
  weapon has been online on the host once, whose export writes the record.
- **A mode baked into an offline holder is lost** †: `xrr_defer_child_props`' offline branch bakes the
  record, which clears grenade mode, and drops the deferred apply that would set it.
- **A mode change on a weapon live on the host reaches no peer copy that is offline** †: modes travel
  only in rows (`XRR_ROW_MODES`) and snapshots, never as an `ITEM_STATE` delta, and a copy's switch
  offline clears its `client_data`, so a peer copy that goes offline and back while the host's stays
  live returns at the default mode (or the row's, if a row reached it since).
- **`remaining_uses == 0` cannot be stated** in a snapshot: `apply_to` treats zero as "not set", and
  `xrr_item_write_binder_tables` writes no table entry for it.
- **A fact landing between a copy's spawn and its binder's first update is undone** by a stale table
  entry †: the copy has a client object, so only `apply_to` runs, and the binder's restore then
  sets the entry's older uses or condition. The window is the frame or so between `net_Spawn` and
  the first update.
- **A plain degradable item read in its first update after spawn gives the stale CSE condition.**
  `xrr_item_condition_of_se` trusts the live object before its binder has restored it. A cut built
  inside a save load has no live objects, so it is not affected.
- **A snapshot baked into an item whose holder is offline loses its uses** †: the offline branch of
  `xrr_defer_child_props` (`sync/xrr_container_sync.cpp`) bakes the record and drops the deferred
  apply, and the rider states nothing for an item that was in the sender's actor inventory, so
  `remaining_uses` reaches no table there.
- **A snapshot of an offline item carries no uses**: `xrr_item_snapshot_of_se` leaves
  `remaining_uses` at 0, so a whole-item send from an offline record (a trade answer, a host fact
  re-read from the record) states none; the rows' rider carries them for rows.
- **The prime still runs every mod's `save_state` once per world.** The scratch table only stops
  writes through the argument; handlers that write `get_state()` or the world directly still act
  (vanilla binders, NPE, Soulslike's `set_spawn(false)`, Laser Settings' `flush_user_cfg()`), and one
  that throws aborts the prime (`make_callback` has no `pcall`).
- **A host player editing a declared m_data entry of an item in a box a peer has open** leaves it stale
  on the peer until the box is reopened: the poll covers only the local actor's inventory.
- **The se-object half strips only `name`**; other keys were never checked for machine-local ids,
  timestamps or runtime flags.
- **Ground items have no look seam**: a parts-bearing weapon dropped to the world is rolled by nobody.
  The agreed fix (let the peer's gate accept world-parented items) waits for a death-drop mod in use.
- **An item pushed into a box a peer already has open** gets no parts roll until the next open.
- **A weapon in the local actor's hands when a scope change applies** shows no scope model until it is
  drawn again.
- **MAS drag-drop onto a container-held rifle** needs a second drag: the detach routes, and the local
  re-attach fails `CanAttach` until the host's fact lands.

Actions and loot:
- **A trader buy the host refuses still costs the peer its money** †, and a second click on Buy
  inside the 5 s in-flight window charges again. `UIInventory:TMode_Buy` (`ui_inventory.script`)
  moves the whole sum after its item loop, whatever the host decides, and nothing wraps it. The
  network design's rule A2 holds the money until the item's move is applied.
- **A live NPC's weapon (a companion's inventory) has no unload or addon-detach channel.** On a peer
  `xrr_route_weapon_unload` and `xrr_route_container_addon_detach` refuse both with a log line and no
  feedback to the player; `weapon_addon_attach` is not routed at all †.
- **After a peer opens a corpse first, the host gets no XP or faction unlock** from its own later open.
- **Agroprom's quest case** (`main_story_1_quest_case`): the bloodsucker squad never spawns when a peer
  takes it; no adapter on the take seam covers it.
- **A take of an item whose host copy is online but has no client object yet is refused without an
  answer**: the container take resolves it as dying, the ground pickup's transfer refuses, and the
  peer's click unlocks only when its 5 s in-flight mark expires.
- **The chain window is one flag**, so a chain nested inside another closes it early.
- **A forwarded release is not gone at once**: a mod that re-reads the item right after the release
  still finds it until the host's `ITEM_REMOVE` lands.
- **A chain-window create whose client object never appears within 120 frames is not reported**, and
  stays a peer-local entity at a leased id.
- **Ground unload discards the rounds on the host** and relies on the calling script to mint them; a
  mod that unloads a ground weapon without minting loses them.
- **A credit to a machine with no local actor is lost** (`credit: no local actor — … lost`): a money
  receipt or refund during a load.
- **The money recipient list shows only players whose avatar is live here.**
- **Under unlimited bolts a peer-thrown bolt is takeable** (vanilla: not).
- **A host disconnect mid-throw loses the bolt**: the peer destroyed its fake and the spawn never comes.
- **The host's `safe_release_manager` is vanilla.** The id + section check on deferred releases is
  installed on peers only (`xrr_patch_client.apply()`). On the host, a release queued by a stored id
  releases whatever holds that id when the queue drains. A mod that stores an item's id across a
  rejoin is exposed (NTA's stash tasks queue such a release). A fix must fingerprint a bare `{id=…}`
  table (it reads `"?"`) and gate its refusal on a peer being connected.
- **Peer trades never change the host trader's money.**
- **A host save while a peer holds a mutant-loot lock** leaves that corpse locked.
