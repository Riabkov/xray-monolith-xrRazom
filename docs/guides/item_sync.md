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
  runtime explosives, bake then apply, ammo, scopes, the attached flag, se data and m_data riders, parts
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

A lease is freed when its peer disconnects and when the session ends. The host never revokes an id
from the peer's pool: `ID_LEASE_GRANT` carries a count and ids, with no revoke.

**The lease survives a host world reload.** The host re-takes every leased id at the generator-rebuild
seam, `xrr_on_alife_ids_restored` (`mirror/xrr_mirror_registry.cpp`, through
`host_reserve_lease_records_after_load`). It is called from `CALifeStorageManager::load` right after
every saved entity's id is re-taken and before `registry().load` and the `on_register()` pass, and from
`CALifeUpdateManager::new_game` after `spawn_new_objects()`. At that instant the generator holds
exactly the saved entities, and no fresh mint has run yet.
- **On a transition no leased id can be lost.** The transition's lease was minted inline from the
  world being left, and that world's save was written while those ids were reserved, so no saved
  entity sits on one.
- **On a save load a loss is harmless.** The save-load notify's `WORLD_CREATE` frees the lease and
  mints a new one from the new generator (`xrr_level_flush_save_load_notify` → level send →
  `host_mint_lease_inline`), and the peer's old pool dies with its world.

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
1. **Disconnect** (the disconnect loop in `net/xrr_net_manager.cpp`): the avatar is destroyed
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
- Into the world, it places the server entity itself (position, level vertex, game vertex), because
  `GE_CHANGE_POS` moves only the shell.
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
  (`XrrPeerDb::store_inventory`, `player/xrr_peer_db.cpp`).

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
id). Most of its fields have an `InvFieldMask` bit (`net/xrr_net_rpc.h`) that carries the same field as
a delta. One codec reads and writes the fields for every message (`xrr_read_inv_fields` /
`xrr_write_inv_fields`, `sync/xrr_possession.cpp`).

| Field | Bit | Source on the item |
|---|---|---|
| `condition` | `INV_F_CONDITION` | `CInventoryItem` condition |
| `ammo_count` | `INV_F_COUNT` | a `CWeaponAmmo` box's stack |
| `ammo_elapsed`, `ammo_type` | `INV_F_AMMO_ELAPSED`, `INV_F_AMMO_TYPE` | a weapon's loaded rounds and `m_ammoType` |
| `remaining_uses` | `INV_F_REMAINING_USES` | an eatable's uses |
| `addon_state`, `scope_index` | `INV_F_ADDON_STATE` (two bytes) | addon flags, `m_cur_scope` |
| `gl_grenades` | `INV_F_GL_GRENADES` | the underbarrel launcher, packed `type << 6 \| count` |
| `upgrades` | `INV_F_UPGRADES` | the installed upgrade list |
| `se_data_blob` | `INV_F_SE_DATA` | the item's Lua data (below); always last on the wire |
| `attached` | `INV_F_ATTACHED` | bone-attached to its NPC owner (below) |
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
   online (`bake_into_cse`): condition, upgrades, ammo, ammo type, addon flags and scope. With an
   offline or absent parent, the item is spawned with `spawn_item` and baked. With an online parent, a
   temporary entity is baked at the requested id, written into one spawn packet and spawned with
   `Process_spawn`, the way vanilla spawns into an online parent. A temporary at a fresh id would leak
   it: on a peer it would draw a lease id that `FreeID` returns to the engine, not to the pool.
2. **Apply.** `xrr_defer_item_props` (`sync/xrr_container_sync.cpp`) first writes the Lua blob to the
   server entity, before the item's binder can run. After the item is online it calls `apply_to`,
   which re-applies every field. That is what sets the fields only the client object holds:
   remaining uses, the launcher's grenades, fire mode and launcher mode. A state fact that arrives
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

**The launcher is never baked.** The single-player branch of `CWeaponMagazinedWGrenade::net_Spawn`
sets the round count but never fills `m_magazine2`, so a baked count gives a launcher that reads
loaded and cannot fire. `apply_to` instead refills `m_magazine2` with `SetAmmoType2` +
`SetAmmoElapsed2` after the weapon is online, when its size differs from the snapshot's count.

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

- `scope_index` rides beside `addon_state` everywhere: the snapshot, `PeerInventoryItem`, the PeerDb
  record and every bake (`bake_into_cse`, `xrr_apply_item_refresh`, the link bake in
  `sync/xrr_item_facts_peer.cpp`). `INV_F_ADDON_STATE` carries both bytes; a peer's mutate reads the
  index off the live weapon (`send_inv_item_mutate_addon_state`, `net/xrr_item_intent_send.cpp`).
- **The zero rule** (`apply_to`): on a modular weapon, 0 under a set scope bit means "unknown" (an old
  server entity or record, or a capture before any seam wrote it), and `net_Spawn`'s roll stands. With
  the bit clear, 0 is the truth. An index past the scope list keeps the local one.
- On a change, `apply_to` follows vanilla Attach's order (`set_cur_scope`, `SetAddonsState`,
  `LoadScopeKoeffs`, `UpdateAddonsVisibility`, `InitAddons`), and only on a real change, because
  `InitAddons` re-registers geometry while the physics worker iterates.
- A weapon that never had a truth (all.spawn, older saves, script loadouts that set the bit without an
  index) rolls once and keeps it.
- An index means the same scope on every machine because the HELLO config fingerprint rejects a
  different merged config, and the scope list comes from it.
- A mirror's weapon needs nothing: the world model toggles one `wpn_scope` bone whatever the index.

### The attached flag

Whether an item is bone-attached to its NPC owner (a guitar in the hands, a head torch) is an item
field, `INV_F_ATTACHED`, sent host → peer only. It is never persisted (vanilla's
`CAttachableItem::reload` detaches too) and kept out of `xrr_inv_fields_diff`.

- **Host:** `CScriptGameObject::enable_attachable_item` (`script_game_object_inventory_owner.cpp`)
  calls `xrr_on_npc_item_attach` (`sync/xrr_alife_send.cpp`) for a stalker owner, which broadcasts
  `ITEM_STATE(ATTACHED)`. Every caller lands there: `state_mgr` props, `sr_light`'s head torch,
  `xr_effects` detectors. `g_xrr_trace_prop_sync` traces it.
- **Snapshot:** filled from the owner's attached list, so NPC snapshots carry the state and a mirror
  joining mid-song shows the prop.
- **Peer apply** (`xrr_apply_mirror_item_attached`, `sync/xrr_item_snapshot.cpp`, from `apply_to`): only
  for a live npc mirror parent, never an avatar (whose attachments follow its slots). It compares
  `owner->attached(itm)`, not `enabled()`.
- **Before the item's client object exists**, the state is queued as a row flag
  (`xrr_queue_client_flags(id, XRR_ROW_ATTACHED, …)`, `xrr_handle_item_state`,
  `sync/xrr_item_facts_peer.cpp`); a detach clears one.
- **Teardown:** a server-driven destroy rejects children before the parent, and the orphan branch of
  `xrr_destroy_client_object` (`sync/xrr_entity_release.cpp`) detaches the owner's attached items first.

The avatar's own torch is its real item in the torch slot; see [player_sync.md](player_sync.md).

### Lua item data: se data and m_data riders

Mods keep per-item state in two Lua places. Both ride in the snapshot's blob
(`sync/xrr_item_se_data.cpp`): `u16 count`, then key/value pairs.

**`se_object[id]`.** The whole sub-table that `se_save_var(id, …)` writes travels with the item. Known
keys: `parts`, `info` (a PDA's contents), `unpatched` (an armour disguise), `healing_charge`. Only the
key `name` (`se_save_var`'s own metadata) is stripped, together with values that are not plain data.
Tables nest up to 6 levels. The blob is applied to the server entity right after spawn, which works
before the item is online because `se_save_var` needs only the server entity. This half is additive:
a key deleted on one machine is not deleted on the other.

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
| `item_remaining_uses` | vanilla `bind_item`: uses have no CSE home. Its `get` sends only an offline item's (a live one's are `INV_F_REMAINING_USES`'s), its `apply` sets the live object | `declare_builtins` |
| `mags_storage`, `xrr_vested` | Mags Redux | `xrr_patch_mags_redux` |
| `filters`, `tanks`, `tank_cond`, `suit_tanks` | Toxic Air | `xrr_patch_toxic_air` |

Each built-in is declared only when its mod's module is loaded.

**The receiving side** (`xrr_read_item_se_data`): the `"m_data"` pair goes to Lua
`xrr_item_mdata_apply`, every other key to `se_save_var(id, nil, key, value)`, all under the apply
guard (`xrr_se_apply_in_progress`), so the `se_save_var` dirty-mark wrap does not voice remote state
back. The a-life build passes `apply_mdata = false`: the rider is read past but not applied, so mod
hooks never run inside it.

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
   `XrrWorld():MarkSeObjectDirty(id)`.
2. `xrr_mark_se_object_dirty` (`sync/xrr_world_seed.cpp`) drops it during a remote apply and outside a
   session. An item goes to `xrr_enqueue_parts_resync`; a world fixture on the host goes to the
   [fixture channel](world_sync_objects.md#fixture-se-data-se_mutate).
3. `xrr_enqueue_parts_resync` (`net/xrr_item_intent_send.cpp`) coalesces writes 100 ms and records
   whether the peer chain window was open (`in_window`).
4. `xrr_parts_resync_host_tick` / `xrr_parts_resync_peer_tick` sends it. The host broadcasts `ITEM_STATE(SE_DATA)` for an item it
   voices (`host_voices_item`: its own, container-held, companion-held, an NPC's ruck or trader stock)
   and for a ground item (`xrr_item_rides_world_channel`). A peer sends `MUTATE(SE_DATA)` for its own
   item, or `CONTAINER_MUTATE(SE_DATA)` for a container-held item when `in_window` was set.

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
every 5 s, and C++ sends it as `PEER_CONDITION` only when it changed (`sync/xrr_peer_report.cpp`).
The host stores it in the peer's record and sends it back when the avatar spawns.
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
- **Moves out of the peer's own inventory are done first, then reported.** `DROP`, `PUT` and `SELL`
  move the peer's own item, which it owns. The host then moves the avatar's copy and leaves the sender
  out of the resulting fact (`xrr_suppress_world_item` for a drop, `fact_exclude_conn` for put and
  sell).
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
  refused intent gets no answer). The inventory UI vetoes the cell move meanwhile
  (`XrrWorld():IsItemIntentPending`, read by `on_item_before_move` in `xrr_callbacks.script`). A world
  teardown clears every mark.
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

1. **Peer:** `xrr_on_actor_item_drop` (`net/xrr_item_intent_send.cpp`) sends `DROP` with the position,
   the shared id and a full snapshot, then `REMOVE` with reason `TRANSFERRED`. The drop seam reports
   `REMOVE TRANSFERRED` instead of a drop for a move it did not make as a drop (trade, container,
   gift, a host-stated move), and `REMOVE DEPLETED` when a drop callback already released the item.
2. **Host** (`xrr_handle_player_item_drop`, `net/xrr_rpc_player_sync.cpp`), in this order:
   - the avatar holds the id: transfer it to the ground, at the same id;
   - the host has some other entity at the id: tell the peer the truth
     (`xrr_restate_item_to_sender`);
   - otherwise `xrr_promote_leased_id` spawns it baked, at that id: a leased id, or a free id that is
     in no lease.
3. **Host Lua:** after the transfer, with the item on the ground, `xrr_host_on_peer_item_drop`
   (`xrr_net_server.script`) fires `xrr_on_peer_item_drop`. `xrr_patch_release_item_manager` uses it to
   age the peer's litter like the host's own.

A sale to a host trader takes the same three arms (`xrr_host_process_sell`).

### Gifts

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

`GIVE` reaches any connected peer (`send_rpc_to`), but `ITEM_SPAWN` and `ITEM_MOVE` reach only a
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

A player's money lives on its own machine, and a transfer is decided by the sender: it clamps to its
own balance, deducts and sends. The host does not check the sender's balance; its copy of a peer's
money (`PeerPlayerData::money`, refreshed by `PEER_PROGRESS` and `PLAYER_INVENTORY`) is always a
little stale.

`MONEY_TRANSFER` (`net/xrr_rpc_player_sync.cpp`) has two kinds, `XRR_MONEY_SEND` and
`XRR_MONEY_REFUND` (`XrrMoneyTransferKind`). The sender is `xrr_player_send_money_transfer`, Lua
`XrrPlayers():SendMoneyTransfer(netid_str, amount)`; it refuses without a session, an amount or a
balance, and returns the amount sent.
- **A peer sender** deducts and sends to the host.
- **The host as sender** checks that the target is connected *before* deducting, so it never needs a
  refund, and sends straight to the target.
- **The host receiving** (`handle_money_transfer`): for itself, it credits its actor and fires
  `OnMoneyReceived(nick, amount)`; for a connected peer, it relays unchanged; for a peer that has left,
  it sends a `REFUND` back on the sender's connection.
- **A peer receiving** credits its actor (`credit_local_actor_money`) and fires `OnMoneyReceived`, or
  `OnMoneyRefunded` for a refund.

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
- **An applied move leaves the item saved** (`flCanSave` on): it carries the host's id, so every
  re-sync links it instead of duplicating it.
- `ITEM_MOVE` and `ITEM_SPAWN` never name an actor with id 0, and a raw 0 parent is dropped. The host's
  own actor is `XRR_PARENT_HOST_ACTOR` (0xFFFD); the receiving peer's own actor is `XRR_ITEM_DEST_SELF`
  (0xFFFE) on moves and `XRR_PARENT_OWN_ACTOR` (0xFFFC) on spawns (`net/xrr_net_rpc.h`).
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
`anomalous_stashes`, `multifetch_data`.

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
identity-or-nothing; today's behaviour is unmeasured. A peer drops nothing on death, so nothing else reaches
those items. The settlement code ([Death settlement](#death-settlement)) and `CONTAINER_MUTATE`'s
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
  On a transition M must be 0. `lease id … is NOT reserved` comes from the audit.
- `gear serve: N served (M newly marked), K minted`, and `gear serve: recorded id … re-keyed to …` for
  each re-keyed entry.
- `skipped at floor`: a peer whose gear ids were not reserved at load.
- `[xrRazom][INV] MUTATE for unknown pid=…`: a peer reported an item the host does not record.
- `InvRemove no-op`: a `REMOVE` after the entity was already moved; expected after a drop.
- `pickup: id … names nothing here — refused`, `id collision, ignored`: a ground pickup refused.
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

The gaps shared with all non-creature sync (state before a row lands, client-only fields on a
still-spawning item, the item props timer) are in
[world_sync_objects.md](world_sync_objects.md#known-gaps).

Ids:
- **A `DROP` for an id the host has already destroyed re-creates the item.** With no avatar-held entity
  and nothing at the id, `xrr_promote_leased_id` adopts the free id. A host-side destroy of an avatar
  item (a turn-in, a host script) racing the peer's drop would do it.
- **A gear record can sit on a saved entity**: the after-load re-take logs it as taken and skips it each
  load (up to 8 lines), and nothing removes the record.
- **The census samples only at session start**, so the id budget during a long session is not logged.
- **A peer mint before the first grant logs nothing**: `xrr_lease_draw` returns no id silently and the
  caller mints a fresh local id. Only a dry pool after a grant logs `lease pool DRY`.
- Older-sidecar residuals: a pre-v13 sidecar's re-take order is arbitrary; an inventory report after the
  materialise can leave bolts at old ids; a dry-pool local mint on an offline peer's mark is refused at
  `ADD`.

Possession:
- **A host-issued move's client-side reactions are not silenced.** `xrr_verb_applying()` is
  call-scoped and the client events run a step later, so the mutation seams may report a host-issued
  move back. The host's `SLOT`/`PLACE` skip absorbs part of it.
- **A drop whose transfer to the ground fails** leaves the dropper with an untracked copy: the paired
  `REMOVE` destroys the avatar's entity (`xrr_handle_player_item_drop` logs it).
- **`ADD` and `REMOVE` on the avatar do not check the section**: they act on whatever the avatar holds
  at the id.
- **An `ADD` recorded before `CLIENT_READY`** (no avatar yet) is recorded without a promote.
- **A mid-play bolt `ADD` never promotes**; only an inventory report does.
- **`xrr_move_item`'s server-entity-to-world arm** writes position, node and game vertex but not the
  angle.
- **A refused host-as-giver gift gives the host no feedback** beyond a log line.

Item data:
- **Only `CWeaponMagazined::ReloadMagazine` reports a peer's reload.** `CWeaponSSRS::ReloadMagazine` (no
  `inherited` call) and every `AddCartridge` override (`CWeaponShotgun`, `CWeaponAutomaticShotgun`,
  `CWeaponRG6`, `CWeaponSSRS`, `CWeaponStatMgun`) bypass `xrr_on_weapon_reload`, so a shotgun's or
  launcher's reload reaches the host only with a later report; whether `store_inventory` corrects the count
  is unverified.
- **A gifted or looted weapon may record an empty launcher.** The recipient's `ADD` captures the
  launcher before `apply_to` refills it, so its PeerDb record can say 0 rounds.
- **`remaining_uses == 0` cannot be stated** in a snapshot: `apply_to` treats zero as "not set".
- **A plain degradable item read in its first update after spawn gives the stale CSE condition.**
  `xrr_item_condition_of_se` trusts the live object before its binder has restored it. A cut built
  inside a save load has no live objects, so it is not affected.
- **An offline host item's uses ride only the rows' rider**: `xrr_item_snapshot_of_se` leaves
  `remaining_uses` at 0, so a single item fact for an offline item does not correct them.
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
