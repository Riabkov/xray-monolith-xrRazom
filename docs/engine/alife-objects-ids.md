# ALife, objects, ids and items

Engine behaviour to know before you touch spawning, releasing, saving, ids, items or online/offline
switching, in vanilla X-Ray and in xrRazom. Each fact names the file and function it describes, so you
can re-check it against the tree. **Vanilla** marks engine or base-script behaviour; **xrRazom**
marks what this repo adds.

[world_sync_overview.md](../guides/world_sync_overview.md) explains how the peer gets the host's
world; this doc covers the engine underneath it. Where files live:
- A bare engine file is in `src/xrGame/`. Server entities such as `xrServer_Objects*.cpp` are in
  `src/xrServerEntities/`.
- `core/`, `net/`, `sync/`, `mirror/` and `player/` are under `src/xrGame/xrRazom/`.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua. A bare `*.script` is vanilla (base archive).

## Contents

- [Ids](#ids) — the server's id generator, how freed ids return, reservations across a world
  rebuild, shared host ids, and what an id of 0 means.
- [Create, spawn, register](#create-spawn-register) — who may create entities, the peer's Lua spawn
  gate, registration, and what an object reads from its CSE at spawn.
- [Ownership and events](#ownership-and-events) — parenting, `GE_*` events that apply a frame or
  more later, death, invulnerability.
- [Release and destroy](#release-and-destroy) — tearing an entity down safely, online or offline.
- [Online and offline](#online-and-offline) — who switches what, on the host and on the peer.
- [World teardown and load](#world-teardown-and-load)
- [Saving](#saving) — what the save walk writes, `flCanSave`, bolts, what xrRazom never saves.
- [Items](#items) — item condition, parts, upgrades, addons, ammo, held items, item data kept in Lua.
- [Deferred and id-keyed queues](#deferred-and-id-keyed-queues) — queues that act on an id later, how
  to survive id reuse, and how to bound them without losing state in a join stall.

## Ids

**Vanilla: one id space, owned by the server.** Every spawn request carries `ID = 0xffff`
(`game_sv_GameState::spawn_begin`, `CLevel::g_cl_Spawn`). `xrServer::Process_spawn` then mints the id
through `PerformIDgen`: `0xffff` asks for a fresh id, and a concrete value reserves exactly that id.
Clients see the server's numbering: `xrServer::Perform_connect_spawn` replays every entity to a joiner
at its server id. A connection has its own `ClientID` (u32), unrelated to the u16 entity ids;
`xrClientData::owner` links a connection to its player's CSE.

**Vanilla: "which entity is me" is a spawn flag, not an id.** `CSE_Abstract::Spawn_Write(bLocal)`
strips `M_SPAWN_OBJECT_LOCAL | M_SPAWN_OBJECT_ASPLAYER` for every receiver except the owner, and
receivers test the pair (`CLevel::g_sv_Spawn` → `SetControlEntity`, `CActor::net_Spawn` → `g_actor`).
A listen server force-sets `M_SPAWN_OBJECT_LOCAL` on everything it spawns (`OnServer()` in
`CLevel::g_sv_Spawn` and `CActor::net_Spawn`). Every xrRazom machine runs its own server, so on every
machine only `M_SPAWN_OBJECT_ASPLAYER` decides "this is me". xrRazom's avatar spawn strips that flag
(`player/xrr_peer_avatar.cpp`).

**Vanilla: the generator covers `[0, 0xFFFE]`, and id 0 is the actor.** `id_generator_type` in
`xrServer.h` is a `CID_Generator` (`id_generator.h`) over `[0, 0xFFFE]` in 256-id blocks; `0xFFFF` is
invalid. That is 256 blocks, and the last one covers `0xFF00..0xFFFE`, 255 ids
(`CID_Generator::tfInitialCount`); on the host the wire sentinels come out of it (below). Id 0 is an
ordinary id, and a new game burns it for the actor (`PerformIDgen(0x0000)` in
`CALifeUpdateManager::new_game`). So **the local actor is id 0 on every machine**.

**Vanilla: freed ids come back slowly.** `vfFreeID` stamps the id's block with the time of the free.
`tfGetID` takes the block with the lowest stamp (`std::min_element`), and a block never freed from has
stamp 0. So new ids come from untouched blocks until those run out, and a freed id is not the next one
minted.

The stamp decides where a freed id lands in that order. An engine release (`xrServer::entity_Destroy`)
stamps `Device.TimerAsync()`, which puts the block behind every untouched block. `FreeID(id, 0)` stamps
0, the same as every never-freed block: it ties with them, and `min_element` takes the lowest-index block
among ties (the comparator, `SID_Block::operator<`, skips empty blocks). Within a block the free list is
LIFO (`vfFreeID` appends, `tfGetFromBlock` pops the end), so an id freed with stamp 0 into the block the
generator is drawing from is the very next fresh mint. Vanilla uses `FreeID(id, 0)` to hand an id back
for an immediate named re-reserve: the online-parent branch of `CALifeSimulator__spawn_item2` (and likewise
`CALifeSimulator__spawn_ammo` and `reprocess_spawn`, `alife_simulator_script.cpp`) mints, `Spawn_Write`s,
`FreeID(id, 0)`s, and `Process_spawn` takes the same id back with `PerformIDgen(E->ID)`; a fresh mint
between the two would get that id. xrRazom's `FreeID(id, 0)` callers: `host_free_lease`,
`peer_clear_lease_pool` and `peer_pool_withdraw` (`core/xrr_id_space.cpp`), `xrr_proxy_spawn`
(`player/xrr_peer_proxy.cpp`), `xrr_spawn_item_with_snapshot` (`sync/xrr_item_snapshot.cpp`) and
`sync/xrr_possession.cpp`.

**Vanilla: `vfFreeID` is unchecked.** It appends the id to its block's free list without checking that
the id was taken; the `VERIFY` and the DEBUG duplicate scan compile out in release. Freeing an id twice,
or into a generator that never issued it, pushes duplicates and then writes past the block's array. The
result is heap corruption that crashes far away, typically in `~CALifeObjectRegistry` on the next load.

**A reservation belongs to one generator instance: records of ids held across a world rebuild are
forgotten or re-taken, never freed.** The reason: every world creation (new game, save load, level
change) builds a new generator. xrRazom forgets or re-takes its records in `xrr_on_alife_ids_restored`
(`net/xrr_net_level_change.cpp`, called from `CALifeStorageManager::load` and
`CALifeUpdateManager::new_game`):
- `xrr_forget_gear_reservations` drops the gear marks (the generator reservations PeerDb keeps for each
  peer's gear).
- On the host, `host_reserve_lease_records_after_load` re-takes each leased id in the new generator with
  `xrr_id_is_free` + `PerformIDgen`.

On the peer, `peer_clear_lease_pool` runs at world unload and at session end; it frees undrawn ids
only into the generator the pool was granted against (`core/xrr_id_space.*`). Any new code that reserves ids with no entity behind them needs the
same seam. Keep "reserved in the generator" apart from "id ↔ thing" bookkeeping: the two have different
lifetimes.

**Vanilla: reserving a taken id is a CTD.** `PerformIDgen(id)` on an id that is not in its block's free
list hits the collision assert in `tfGetFromBlock` (below). Probe first: xrRazom adds the const probe
`xrServer::xrr_id_is_free` (`CID_Generator::bIsFree`) for this. The generator gains only const probes
(`bIsFree`, `uBlockCount`, `uBlockSize`, `uBlockUsedCount`, `uUsedCount`, `uUsedBlockTop`, exposed on
`xrServer` as `xrr_id_*`);
`xrr::idspace::log_high_water` (`core/xrr_id_space.cpp`) logs the occupancy at each host session start.

**Vanilla: the generator's two asserts mean different things.** Both are `R_ASSERT2`, so both are live in
release.
- `"Not enough IDs"` (`CID_Generator::tfGetID`) is exhaustion. It fires only for a fresh mint
  (`0xffff`) when `m_available_count`, the number of non-empty blocks, is 0: every block is empty.
- `"Requesting ID has already been used!"` (`tfGetFromBlock`) is a collision. It fires for a requested
  id that is not in its block's free list, including a request into an empty block: a reservation or
  bookkeeping bug, not exhaustion.

**xrRazom: `HOST_ID_RESERVE` (1024) keeps vanilla's mints clear of `"Not enough IDs"`.** It is xrRazom
policy, not a generator property. `host_free_id_count` (`core/xrr_id_space.cpp`) is
`0xFFFF − xrr_id_used_count()` minus the reserve. `host_mint_into_lease` clamps a grant to it (logs
`generator has only %u free — short grant`), and `host_mint_possession_id` refuses at 0 (logs
`possession mint: id generator exhausted`).

**xrRazom: a spawn at a requested id.** `CALifeSimulatorBase::spawn_item(…, u16 xrr_requested_id = 0xffff)`
(`alife_simulator_base.cpp`) sets `abstract->ID = PerformIDgen(xrr_requested_id)`: `0xffff` is the vanilla
fresh mint, any other value reserves exactly that id, which the caller has probed. Every peer spawn at a
host id uses it, e.g. `xrr_spawn_item_with_snapshot` (`sync/xrr_item_snapshot.cpp`),
`MirrorRegistry::create_mirror_cse` and the peer grenade (`mirror/xrr_mirror_spawn.cpp`), the world-object
spawn (`sync/xrr_world_objects.cpp`) and the gear restore (`player/xrr_pending_restore.cpp`).

**Vanilla: online ↔ offline keeps the id.** `CALifeSwitchManager::remove_online` destroys the server
entity and immediately re-reserves the same id. Only a real release (`entity_Destroy` → `vfFreeID`)
frees an id for good; a corpse keeps its id until its cleanup release. Both switches do free and re-take
the id on the way (`add_online`: `entity_Destroy`, then `Process_spawn` on the existing entity;
`remove_online`: `Perform_destroy`, then `PerformIDgen(object_id)`), so every switch restamps that block
with `TimerAsync()` and pushes it to the back of fresh-mint order.

**Vanilla: a release frees an id together with its entity.** `xrServer::entity_Destroy` (`xrServer.cpp`)
erases the entity from `entities` and calls `vfFreeID` on its id in the same call. So a release in
flight never leaves an id taken with no entity at it: an id taken in the generator while neither the
a-life registry nor the server's `entities` holds anything there was reserved directly (a
`PerformIDgen` with no entity, such as the peer's lease pool), and only a direct `FreeID` frees it. On a
peer, `xrr_claim_host_id` withdraws a lease-pool id and refuses any other such id at once instead of
waiting (`reserved here with no entity and no lease, refused`) †. What else reserves such an id on a
peer was not found.

**xrRazom: the peer uses the host's ids.** The peer's world is the host's registry at the host's ids. A
peer never creates a host object under an id of its own (`xrr_claim_host_id`, `sync/xrr_mirror_map.cpp`;
see [the claim](../guides/world_sync_objects.md#the-claim)). Every fresh mint the peer does make
(`PerformIDgen(0xffff)`) draws from a pool the host leases to it first, whatever asks: its actor's items, the local bolt of each remote avatar (`CXrrPeerAvatar::mint_local_bolt`,
`player/xrr_peer_avatar.cpp`), task shadows (`xrr_create_task_shadow`, `mirror/xrr_mirror_registry.cpp`)
and squad beacons (`ensure_beacon`, section `xrr_squad_beacon`, `sync/xrr_squad_sync.cpp`):
- `xrServer::PerformIDgen(0xffff)` first calls `xrr_lease_draw` (`core/xrr_id_space.cpp`).
- In a peer session `xrr_lease_draw` pops a leased id. Otherwise it returns `0xffff`, and
  `PerformIDgen` falls through to the vanilla mint.
- When the pool is dry, the peer logs `lease pool DRY` and mints locally.

The lease itself: [item_sync.md](../guides/item_sync.md#the-lease).

**xrRazom: the host reserves the wire sentinels.** The generator can mint up to `0xFFFE`, so
`host_reserve_wire_sentinels` reserves `XRR_PARENT_HOST_ACTOR` (`0xFFFD`) and `XRR_ITEM_DEST_SELF` /
`XRR_AIM_TARGET_SELF` (`0xFFFE`) in the host generator, at session start and after each rebuild
(`core/xrr_id_space.cpp`; the constants are in `core/xrr_id_space.h`, `XRR_AIM_TARGET_SELF` in
`ai/xrr_ai_flags.h`).

**xrRazom: a bare 0 has three unrelated meanings; classify it by where it came from, not by its
value.**
- **A local entity id 0** is this machine's actor. Host-side code that compares a local id to 0 is
  correct.
- **An entity id 0 off the wire** is never sent for the host's actor:
  - Item parentage uses `XRR_PARENT_HOST_ACTOR` instead.
  - The host actor's avatar travels under a minted stand-in id (`host_actor_wire_id`,
    `player/xrr_peer_proxy.cpp`). A peer finds the host's avatar only through
    `xrr_proxy_host_avatar_host_id(mgr)`, which returns 0 for "not known yet". The stand-in's
    lifecycle: [records, not rows](../guides/world_sync_creatures.md#records-not-rows).

  A peer that decodes a wire 0 as an id lands on its own actor.
- **A netid (u64) of 0** is "the host" as a player identity
  (`w_u64(mgr->is_host() ? 0 : mgr->get_my_snetid())`, `sync/xrr_chat.cpp`).

Separately, lookups such as `xrr_proxy_host_avatar_host_id(mgr)` and `XrrAlife():StashHostId` return 0 for
"not found", so `if (host_id == 0)` after one is a lookup guard. `mgr->dummies().avatar_id(netid)`
returns `u16(-1)` instead.

The Lua `XrrPlayers():IsPlayerDummy(id)` takes a local id (`obj:id()`).

## Create, spawn, register

**Vanilla MP: clients cannot create entities.** `xrServer::OnMessage` runs `Process_spawn` only for the
client in the server's own process (`CL->flags.bLocal`). So engine code that spawns opens with
`if (OnClient()) return;` (`CWeapon::SpawnAmmo` among others). Even on the server it does not construct
the object directly: it builds a CSE with `ID = 0xffff`, calls `Spawn_Write`, and sends it with
`Level().Send`.

**xrRazom: the peer runs its own server, so `OnClient()` protects nothing.** Each machine runs a
single-player game with its own local `xrServer`, so `OnServer()` is true on the peer too.
Engine-internal C++ spawns (`CWeapon::SpawnAmmo`, `F_entity_Create` + `M_SPAWN`) therefore run on the
peer and create objects the host never sees. The peer's spawn gate covers only the Lua bindings (next
paragraph). Any new engine-internal C++ on the peer that creates or changes a host-owned item needs its
own seam. The rule behind this: [the game type stays single](networking.md#the-game-type-stays-single).

**xrRazom: on a connected peer, the Lua spawn gate refuses world creates.** `alife():create`,
`create_ammo`, `create_on_level`, `register` and `release` are bound to `xrr_gated_*` wrappers
(`alife_simulator_script.cpp`). The wrappers refuse on a connected peer
(`xrr_client_alife_create_blocked`, `sync/xrr_entity_release.cpp`), with three exemptions:
- A create parented to the local actor (`id_parent == 0`). `alife_create_item(sec, db.actor)` works; a
  parentless world spawn returns nil.
- The peer-chain window around a dialog click (`XrrNet():SetPeerChainWindow`).
- The ungated `alife():xrr_create_direct`.

`create_ammo` covers more than its name says: `ItemProcessor:Create_Item` routes any `AMMO_S`-class
section given `{ammo = n}` through it, crafting parts included.

Known gap: an ammo hand-over that splits a box loses the split part on a peer.
`item_weapon.relocate_ammo_from_actor` (repo-root `gamedata/scripts/item_weapon.script`) moves whole
boxes with `transfer_item`. When a box holds more than is still owed, it shrinks that box and creates the
difference on the NPC with `alife_create_item`. On a peer that create is parented to a host NPC, so the
gate refuses it and the NPC gets fewer rounds than asked. Its one caller is `dialogs_devushka.devushka_2_done`.

For releases, `xrr_peer_release_blocked_se` decides which ones the gate refuses. Separately, on the peer
`_G.alife_release` (`xrRazom/gamedata/scripts/xrr_core.script`) refuses a host-owned release before it
touches the script registries.

**Vanilla: an "unregistered" create registers anyway unless the parent is online.**
`CALifeSimulator__spawn_item3(..., id_parent, reg = false)` honours `reg = false` only when the parent
exists and is online. With no parent (`65535`) or an offline parent, it calls `spawn_item` with
`registration = true`. The entity is then already in `objects()`, the graph and the level registry, and
its Lua `on_register` has run. A following `alife():register(se)` (`reprocess_spawn`) breaks the
registries:
1. It does `FreeID` + `F_entity_Destroy` on the registered entity, leaving freed pointers in the
   registries.
2. The next `objects().add` at that key is silently skipped in release.
3. The game later crashes in `CALifeSwitchManager::switch_object`.

To spawn into the world from Lua, call `alife_create(sec, pos, lvid, gvid)` and then write to the
(offline) entity. Keep create-unregistered-then-register for online parents only. In a session,
xrRazom's `xrr_gated_register` refuses to re-spawn an entity that is already registered.

**Vanilla: `create()` and `spawn_item()` disagree on unsaveable objects.**
`CALifeSimulatorBase::create` (the online `M_SPAWN` path) does not register a `!can_save()` object; it
sets `m_bALifeControl = false` instead. `spawn_item(..., registration = true)` registers
unconditionally. In practice the object this hits is the bolt (`CSE_ALifeItemBolt::can_save` is always
false). `CALifeSwitchManager::remove_online` (`alife_switch_manager.cpp`,
`remove_non_alife_controlled_predicate`) drops from any going-offline holder's child list every child
whose server entity is missing or has `m_bALifeControl == false`. A bolt spawned into an offline
holder's CSE is registered instead, so it survives that holder's `remove_online` and outlives the
host's own non-a-life bolt as an id squatter. xrRazom: peer code that
spawns into an offline CSE skips sections for which `xrr_section_is_bolt` is true
(`sync/xrr_possession.cpp`; used in `sync/xrr_item_facts_peer.cpp`).

**Vanilla: `register_object` never onlines.** A CSE created by `spawn_item` is offline
(`CALifeSimulatorBase::register_object`, `alife_simulator_base2.cpp`). The switch manager onlines it
later, by distance. To hold an object online, pin it: `switch_online` + `can_switch_offline(false)`
(xrRazom: `mirror/xrr_mirror_spawn.cpp`).

**Vanilla: `switch_online` queues the client object.** The `CObject` arrives through the game-event
queue later in the frame, so `Level().Objects.net_Find(id)` is still null when the call returns. Code
that brings something online and then needs its object has to defer to a per-tick drain that waits for
`net_Find` (xrRazom's shape: `XrrDeferred` + `xrr_drain_deferred`, `sync/xrr_item_facts.h`).

**Vanilla: `CLevel::PostponedSpawn` cannot say whether an id's spawn is pending.** It scans only
`prefetch_events` and `spawn_events->queue` (`Level.cpp`, under `SPAWN_ANTIFREEZE`). An `M_SPAWN` first
waits in `game_events`; `CLevel::ProcessGameEvents` either spawns it at once (`cl_Process_Spawn`) or moves
it to `prefetch_events`; the prefetch thread (`CLevel::ProcessPrefetchEvents`) swaps that batch into
`saved_prefetch_events` while it loads the models, then moves it to `spawn_events`. A spawn in
`game_events` or in the swapped-out batch is invisible to it. xrRazom's `CLevel::SpawnQueued` also sees
the swapped-out batch: the thread lists its ids in `prefetch_in_flight` under `prefetch_lock`, and the
keys of `spawn_events_data` stand for `spawn_events`. Only `game_events` stays unseen, for about a
frame. `xrr_client_spawn_queued` (`sync/xrr_item_facts_peer.cpp`) wraps it for an online id with no
client object †. `CLevel::ProcessSpawnEvents` then skips a
queued packet only when its CSE is absent or offline, never when the section differs, so a stale
`M_SPAWN` for a recycled id would spawn the old section over the new CSE. xrRazom skips such a packet in a
peer world (`stale spawn of […] skipped`) †.

**Vanilla: a release can reject a child the parent has not received.** Only `M_SPAWN` waits in the
antifreeze queues; `M_EVENT` does not. Releasing an item whose spawn is held there still delivers
`GE_OWNERSHIP_REJECT` to its parent (`CLevel::cl_Process_Event`, the `GE_DESTROY_REJECT` branch, which
skips only the absent child's own destroy), and `ProcessSpawnEvents` then drops the held spawn because its
CSE is gone. `CAI_Stalker::OnEvent` and `CActor::OnEvent` ignore a reject for an absent object; vanilla
`CInventoryBox::OnEvent` erased `m_items.end()` instead, which crashes in `memmove`. xrRazom guards it
(`InventoryBox.cpp`), as it guards `CAI_Trader::OnEvent`. In co-op this
happens when the host fills a box a peer is opening and removes an item at once: the peer's
`xrr_handle_item_remove` releases a copy whose spawn is still queued.

**Vanilla: the CSE is read once, at `net_Spawn`.** Whatever the object takes from its server entity, it
takes then. Writing the CSE afterwards changes nothing in the live object, and the live object cannot be
written before it exists. So seed the CSE before the object comes online:
- `CWeapon::net_Spawn` reads `E->ammo_type`.
- `CCharacterInfo::Init(trader)` (`character_info.cpp`, called from `CInventoryOwner::net_Spawn`) takes
  community, rank and reputation from the CSE; the profile fills in only what is unset (xrRazom seeds
  `m_community_index` in `mirror/xrr_mirror_spawn.cpp`). In xrRazom a player's faction is stored twice
  on each machine: in its netid-keyed metadata (party HUD) and in its entity's community (crosshair,
  target UI).
- `CGameObject::net_Spawn` copies the CSE flags into the private `m_server_flags` cache. Clearing
  `flCanSave` on the CSE later leaves the cache stale, and `CGrenade::Useful` reads the cache, so an
  unsaved ground grenade becomes unpickable. xrRazom repairs the cache for peer items in
  `xrr_on_object_net_spawn` (`sync/xrr_alife_send.cpp`).
- `xrr_on_object_net_spawn` itself fires in the middle of `CGameObject::net_Spawn`, before derived
  classes finish: movement params still hold constructor values and the inventory is empty.

**Vanilla: the CSE is refreshed from the client only on save.** A value that a UI reads from the server
entity is stale on a machine that has not saved since the value changed, and a peer saves only at its
own level transitions. Rank and reputation, which the PDA ranking reads from the SE, are the exception:
`CInventoryOwner::SetRank` / `SetReputation` (`InventoryOwner.cpp`) write the trader CSE too, and they
are the only writers of the client values. They need the live object, so for an avatar that is not
online yet `xrr_handle_peer_progress` writes the CSE itself, and `net_Spawn` reads it back.

**Vanilla: `XFORM` and `o_Angle` do not hold a creature's live heading.** The `XFORM` heading is stale
until the creature's first `UpdateCL` after `net_Spawn`. `o_Angle` is a state angle that gameplay never
refreshes; the live heading is in `o_torso`. To read a `CCustomMonster`'s heading, use
`movement().m_body.current.yaw` (xrRazom: `sync/xrr_online_bulk.cpp`). To write one:
`CCustomMonster::net_Spawn` sets the body yaw to `-E->o_torso.yaw`, so a spawn seeded from a live yaw
stores it negated (`o_Angle.y = -yaw`, `o_torso.yaw = -yaw`; xrRazom: `mirror/xrr_mirror_spawn.cpp`).

**Vanilla: zero enum values are not neutral.** `eBodyStateCrouch` and `eMentalStateDanger` are 0
(`ai_monster_space.h`): a zeroed default means crouched and in danger.

**Vanilla: `on_game_start` runs inside the `CALifeSimulator` constructor**, before `load()`
(`alife_simulator.cpp` calls `start_game_callback` first). At that point `alife()` is reachable but the
registry is not loaded: `alife():max_id()` faults natively, and `pcall` cannot catch it. Never touch
world state or call a mod's lazy factory from `on_game_start`; defer that work to
`actor_on_first_update`.

**Vanilla: `randF` includes 1.0.** `CRandom::randF()` is `randI() / 32767.f` (`src/xrCore/_random.h`), so
`randF(1.f) < p` with `p = 1` fails once in 32768 draws. `CSE_ALifeObject::spawn_supplies` rolls a
`[spawn]` item exactly that way (`alife_object.cpp`), so an item the config says always spawns is
occasionally skipped.

**Vanilla: story identity lives in Lua.** Every Anomaly consumer reads the Lua `story_objects` table,
not the CSE's `m_story_id`. An entity created from a section that carries `story_id` registers as that
story object, and `story_objects.register` refuses a second claim to the same story id. xrRazom's task
shadows (peer-created, permanently offline records of a task target) are created from the target's
section, so `xrr_create_shadow_npc` (`xrRazom/gamedata/scripts/xrr_net_client.script`) calls
`story_objects.unregister(id)` right after creating one. Otherwise the real NPC's mirror never binds.

## Ownership and events

**Vanilla MP: ownership is request, validate, echo.** A client never takes an item and then reports it.
Instead:
1. The client sends `GE_OWNERSHIP_TAKE` (`game_cl_GameState::SendPickUpEvent`). It also
   `feel_touch_deny`s the item for 1 s. There is no client prediction.
2. `xrServer::Process_event_ownership` refuses an item that already has a parent
   (`0xffff != ID_Parent`), so when two players race for one item, the first wins. Otherwise it rewrites
   `ID_Parent` / `children` and broadcasts the event to everyone, the sender included.
3. Every machine applies the broadcast in `CActor::OnEvent` (`H_SetParent` + `inventory().Take`).

Slot, belt and ruck moves are requests that the server only relays.

**Vanilla MP: the client never overrules the server.** When `CActor::OnEvent(GE_OWNERSHIP_TAKE)` finds
that the actor cannot take the item, MP only logs an error; single player instead sends
`GE_OWNERSHIP_REJECT` back (`Actor_Events.cpp`). Game-mode rules run on the server too:
- Deathmatch's occupied-slot rule and its forced weapon swap are `game_sv_Deathmatch::OnTouch`.
- A buy-menu purchase is a `GAME_EVENT_PLAYER_BUY_FINISHED` request; the server fulfils it by spawning
  the goods (`game_sv_Deathmatch::OnPlayerBuyFinished`).

**Vanilla: `ID_Parent` leads `H_Parent()` by a frame.** `CLevel::Send` hands a message to the local
server inline (`Server->OnMessage` / `OnMessageSync`), so `Process_event_ownership` and
`Process_event_reject` rewrite the CSE synchronously. The client object unlinks only later, when the
broadcast event drains from the game-event queue. When one drain handles two such messages, the second
sees a stale `H_Parent()`. Base parentage decisions on `CSE_Abstract::ID_Parent`, and use the `CObject`
only for liveness.

**Vanilla: a `GE_*` setter changes nothing until the event queue drains.** For example,
`CCustomZone::SwitchZoneState` only generates `GE_ZONE_STATE_CHANGE`. `m_eZoneState` changes in
`OnStateSwitch`, when `CLevel::ProcessGameEvents` runs a frame or more later. So `obj:disable_anomaly()`
followed by `obj:is_enabled_anomaly()` reads the old value. The same holds for every `GE_*` event. A
zone's own state machine also emits this event continuously, so a scripted write competes with it.
Confirm a write on a later pass, and find out who else writes the field. (xrRazom: the host owns zone
state, so on a peer `SwitchZoneState` returns at once, via `xrr_is_peer_session()`.)

**Vanilla: a zone's state timers reset before its state does, and on/off zones skip `SwitchZoneState`.**
`CCustomZone::SwitchZoneState` zeroes `m_iStateTime` at the call, not at the drain, so a call that lands
while the zone is still in blowout re-arms `UpdateBlowout`'s one-shot thresholds.
`CCustomZone::UpdateOnOffState` sends `GE_ZONE_STATE_CHANGE` straight from `GoEnabledState` /
`GoDisabledState`, phased on the machine's own `m_StartTime` + `m_TimeShift` (`CustomZone.cpp`).

**Vanilla: `CInventory::Activate()` completes over several ticks.** For a few frames a slot switch reads
as "not done". A single `false` from a state check therefore does not mean the item is absent; probe the
inventory before acting on it.

**Vanilla: death is a queued event.** `CEntity::Hit` applies health and calls `KillEntity`
synchronously, but `KillEntity` only sends `GE_DIE`. `Die()` and the death callbacks run when that event
drains. To test lethality synchronously right after `Hit()`, check `!g_Alive()` (that is,
`GetfHealth() <= 0`).

"Alive" means only that health is above zero, so a late health write revives the entity. xrRazom
therefore applies a streamed health value only while the mirror is still alive
(`mirror/xrr_mirror_apply.cpp`): an unreliable bulk can never undo a reliable `NPC_DIED`.

A dead stalker keeps its weapon while `CStalkerActionDead::fire()` holds (up to about 500 ms after
death); only then does `CStalkerActionDead` call `SetDropManual(TRUE)` (`stalker_death_actions.cpp`).
An inventory read in that window still sees the weapon; once `SetDropManual` has run, it does not. Do
not treat the weapon as an orphan and destroy it then: it is about to drop into the physics world, and
destroying it under the physics step has crashed in the collision sound callback (`play_object`,
`physics_game.cpp`).

**Vanilla: an entity can kill itself without a hit.** `CEntityAlive::shedule_Update` runs condition
decay and its own `KillEntity`, independent of `Hit()`. xrRazom: a remote-authored entity returns before
that (`xrr_is_remote_authored`), because its owner streams its health.

**Vanilla: `[logic] invulnerable` is one global flag per creature.** Vanilla evaluates it against the
local actor and rewrites it every logic tick (`stalker_generic.update_invulnerability`), so it cannot
express "invulnerable to one player". xrRazom:
- In a peer world `CCustomMonster::invulnerable(bool)` ignores writes; only `set_invulnerable_direct`
  sets the flag (`CustomMonster.cpp`). On the host the setter sends a change, and only a change, as a
  reliable `NPC_STATE_EDGE`, so the per-tick rewrite costs nothing on the wire.
- Explosions whose initiator is remote-authored send no hits (`CExplosive`, `xrr_remote_initiator`),
  though their visuals still play.

## Release and destroy

**Vanilla: `CALifeSimulatorBase::release` frees only the server side.** It unregisters the entity and
calls `xrServer::entity_Destroy`, which returns the id to the generator. It does not destroy the live
`CObject`. Called on an online entity, it leaves a live object with no CSE, and the next spawn can reuse
that object's id. The results are `net_Find` collisions, object-list and physics corruption, and a crash
far from the cause.

**To tear an entity down, branch on `m_bOnline`.**
- Online: send `GE_DESTROY` through `Level().Send`. The engine rejects the inventory children, destroys
  them child first, then frees the CSE and the id.
- Offline: call `release(se, true)`, which releases the children recursively.

xrRazom encodes this rule once, in `xrr_release_entity(id)` (`sync/xrr_entity_release.*`). It also sends
`GE_DESTROY` for a live non-a-life entity (the NPC bolt from `spawn_supplies` has a server entity but no
registry entry). For an orphan (a client object with no server entity) it falls back to
`xrr_destroy_client_object`. Route every teardown through it; never call `alife():release` on something
that may be online.

**Vanilla: the offline switch's destroy never enters `Process_event_destroy`.**
`xrServer::Perform_destroy` (`xrServer_sls_clear.cpp`), which `remove_online` calls, rejects the
children, calls `entity_Destroy` and broadcasts `GE_DESTROY` itself. Hooks placed in
`xrServer::Process_event_destroy` (`xrServer_process_event_destroy.cpp`) therefore see a real destroy
but not an online → offline switch. xrRazom's `xrr_on_server_object_destroy` sits there, so no
`ITEM_REMOVE` goes out at the host's offline edge and peers keep their copy of a ground item across it
([item_sync.md](../guides/item_sync.md#the-runtime-voice-of-se-data)).

**xrRazom: a detonated missile's release says nothing to peers.** `xrr_on_world_item_destroy`
(`sync/xrr_item_facts_host.cpp`) skips a thrown grenade that is detonating
(`is_thrown_grenade_detonating`: no `flCanSave`, a `CMissile` that is a `CExplosive`), so a peer learns
nothing when the host frees its id; the peer bounds a copy still waiting on that id by the section's
fuse (`destroy_time`, `MirrorRegistry::drain_grenades`) †.

**Online release is asynchronous.** The server frees the CSE at once, inside `Process_event_destroy`.
`CGameObject::OnEvent(GE_DESTROY)` only `setDestroy(TRUE)`s the object later, when the broadcast
drains, and does nothing while the object still has a parent. During that window the object:
- is still in its owner's `inventory().m_all`,
- keeps running `UpdateCL`,
- has no CSE,
- and reports `getDestroy()` false.

Consequences:
- A "find by section and destroy" loop in that window re-selects the same object and tears it down
  twice. The game crashes when the stale events process; the log shows
  `force_destroy_object: orphan path` just before. Skip released objects with `xrr_live_object`:
  `net_Find`, minus objects with `getDestroy()`, minus those `xrr_server_entity_lost` reports (a
  released or re-occupied id). `xrr_destroy_client_object` returns early on `getDestroy()`.
- Never destroy an object's physics shell at release time; it still updates for a frame.
- Hand-rolled inventory removal must clear `m_slots` the way `CInventory::DropItem` does for
  `eItemPlaceSlot`. `SetActiveSlot(NO_ACTIVE_SLOT)` changes only the active slot, and leaves the freed
  item in its slot for `ffGetTheBestWeapon` to read. Use `DropItem` (as the orphan path in
  `xrr_destroy_client_object` does).

**xrRazom: a queued destroy does not unregister a re-issued id.** `CObjectList::net_Unregister`
(`xrEngine/xr_object_list.cpp`) clears `map_NETID[id]` only while the slot still holds the dying object.
The guard does not make an id safe to adopt early (`PerformIDgen(id)`, the host-id adoption): `net_Register`
is called only by `CGameObject::net_Spawn` (`GameObject.cpp`), which refuses the spawn while `net_Find(id)`
still returns the old object (`Object with ID already exists`), and the CSE is left online with no
`CObject`. The protection is to wait on `xrr_client_slots_clear`. In vanilla the case does not arise:
`tfGetID` hands out the least recently freed block first, so a freed id does not come back within the
destroy window.

**Vanilla: `! ERROR on rejecting: entity not found` is a reject for an id whose CSE is already gone**
(`xrServer::Process_event_reject`, reached from `GE_OWNERSHIP_REJECT`, `GE_TRADE_SELL` and
`GE_LAUNCH_ROCKET`): logged and ignored, nothing changes. It is vanilla code. An online release does not
produce it: `CALifeSimulator__release` sends `GE_DESTROY`, and the inline reject in
`Process_event_destroy` has just found the entity. The line is a later reject naming an id already
destroyed; its sender in a given log is untraced (see X12 in
[known_defects.md](../mt/upstream/known_defects.md)).

**Vanilla: AI caches pointers to items it evaluates.** `CAI_Stalker::m_best_item_to_kill` and the
best-weapon evaluators hold the item. Ripping an equipped item out from under a live NPC, without the
engine's drop/relcase path, leaves them dangling. xrRazom: peers never mint a weapon for an NPC mirror.
An NPC's weapon is the host's item and arrives at the host's id; `MirrorRegistry::spawn_weapon_entity`
(`mirror/xrr_mirror_weapon.cpp`) refuses to mint one and logs. What the peer does mint is listed under
[ids](#ids) ("the peer uses the host's ids").

**Vanilla: a corpse holds its weapon's geoms.** The death ragdoll's `CreateShell` grafts the active
weapon's collision boxes into the corpse shell (`CCharacterPhysicsSupport::AddActiveWeaponCollision`),
each with `ph_ref_object` = the weapon. Vanilla removes them only when the weapon's own shell activates
while the weapon is still parented. Destroying that weapon without activating its shell leaves dangling
geoms. xrRazom strips them in `CEntityAlive::net_Relcase`: the destroy queue relcases every dying object
against the live ones before any `net_Destroy`.

**A release hook that needs the item's holder must run before `GE_OWNERSHIP_REJECT`.** `GE_DESTROY`
processing sends `GE_OWNERSHIP_REJECT` before `CALifeSimulatorBase::release` runs, so the catch-all
`xrr_on_alife_actor_item_release` in `release` already reads `ID_Parent == 0xFFFF`. Earlier places
where the holder is still known:
- the Lua binding `CALifeSimulator__release` (`alife_simulator_script.cpp`);
- on a peer, inside `xrr_release_entity`, before the `GE_DESTROY` send.

In a session, `_G.alife_release` (`xrRazom/gamedata/scripts/xrr_core.script`) sends item and prop CSEs
to `xrr_release_entity`, so Lua never reaches the `CALifeSimulator__release` binding. An engine hook
placed only in that binding therefore runs in solo play only.

**Vanilla: `alife_release` raises `server_entity_on_unregister` for item classes.** `alife_release`
(`_g.script`) reads the section's `class` and, for classes in `_ALIFE_UNREGISTER` (filled in
`class_registrator.script`: outfits, detectors, torches, PDAs, eatables, …), raises
`server_entity_on_unregister` before releasing. It is the only raise for those classes. Every
`se_*.script` `on_unregister` raises its own (vanilla, and repo-root `se_projector`, `se_stmgun`,
`sim_squad_scripted`), as each `on_register` raises `server_entity_on_register`. Both are observe-only:
they fire after the engine has committed.
xrRazom's host-ownership gate (`xrr_is_host_owned_entity`, `sync/xrr_entity_release.cpp`, and the
`_G.alife_release` wrapper) runs before the mutation, so it is never a place to refuse one.

Known gap: xrRazom's `_G.alife_release` (`xrRazom/gamedata/scripts/xrr_core.script`) replaces vanilla's
at file scope on every machine, solo included, and never raises that callback. Its consumers
(`axr_main`'s `se_object` tables, `xrr_item_mdata.server_entity_on_unregister`, the `fighting_players`
clear in `xrr_patch_common.script` `patch_combat_ignore_proxy_bypass`) never prune for those classes.

**Vanilla: `safe_release_manager` is for creatures.** It defers a release until
`db.storage[id].object` is gone (`execute_destroy_callback`). Items never enter `db.storage`, so an item
CSE gets no deferral from it. Its queue, `objects_to_release`:
- is keyed by raw id and re-resolved every frame;
- is cleared only after a successful release;
- is saved in the game's `m_data`;
- is filled by `game_setup` at new game with the `[remove_objects]` set.

See [id-keyed queues](#deferred-and-id-keyed-queues).

## Online and offline

**xrRazom: the host's bubble is every player's.** `CSE_ALifeDynamicObject::try_switch_online` /
`try_switch_offline` (`alife_dynamic_object.cpp`), `alife_group_abstract.cpp` and
`alife_online_offline_group.cpp` measure distance with `xrr_nearest_actor_distance`: the smaller of
the host actor's distance and the nearest live peer avatar's distance. So the host does keep objects
online near a peer that is far from the host's actor, and an object goes offline only when every player
is far from it.

**Vanilla: the switch walk is bound to the host actor's level.** `CALifeUpdateManager` walks
`CALifeLevelRegistry` (`CALifeSwitchManager::switch_object`). `CALifeGraphRegistry::setup_current_level`
builds that registry from the level of `actor()->m_tGraphID`. This does not limit co-op: every peer is
on the host's level ([moving the party](../guides/session_lifecycle.md#moving-the-party)), so the
walk covers every player.

**xrRazom: on the peer, a-life switches only non-creature records; host creatures follow the host.**
The peer's own a-life switches non-creature records by the distance to the peer's actor. Host creatures
come online and go offline only when the host switches them: their mirrors are pinned
(`can_switch_offline(false)`), so the peer's distance walk never switches them (see
[world_sync_overview.md](../guides/world_sync_overview.md#the-model)). `xrr_peer_blocks_online`
(`sync/xrr_entity_release.cpp`) keeps the peer's own creature records (task shadows and a-life
phantoms) from going online at all.

The peer cannot infer "offline" from distance. On a host save load or level transition, the engine's
reconciliation onlines and then offlines entities inside the shared bubble. So offline is the host's
call: the host sends `ENTITY_OFFLINE` to every connection, without waiting for that connection to be
ready (the creature may have arrived with the join bulk).

Squads: [the engine facts squads rest on](#the-engine-facts-squads-rest-on).

**Vanilla: zones never switch offline.** `CSE_ALifeSpaceRestrictor::can_switch_offline`
(`xrServer_Objects_ALife.cpp`) returns false, and `CSE_ALifeCustomZone` / anomalous zones, smart zones
and level changers inherit it; no vanilla or repo-root script class overrides it for a restrictor.

**Vanilla: `client_data` survives only where `keep_saved_data_anyway()` is true.**
`CSE_ALifeDynamicObject::clear_client_data` (called from, among others, `switch_offline`, an off-level
`on_register`, a failed switch-online, offline-adding children, `CALifeSwitchManager::try_switch_online`,
squad members in `alife_online_offline_group.cpp` and trader children in `alife_trader_abstract.cpp`) and the connect spawn (`xrServer_CL_connect.cpp`)
clear it otherwise. In C++ the base `CSE_ALifeObject::keep_saved_data_anyway` (`alife_object.cpp`) is
false and `CSE_ALifeAnomalousZone` (`alife_anomalous_zone.cpp`) returns true; campfires are that class
(`CZoneCampfire`, `object_factory_register.cpp`). It is also a luabind virtual
(`xrServer_script_macroses.h`), and the script classes registered in `class_registrator.script` return
true for cars (`se_car`), helis (`se_heli`), physic objects (`se_item.se_physic`), lamps
(`se_item.se_lamp`), food (`se_item.se_eatable`), traders (`se_stalker.se_trader`) and script restrictors
(`se_zones.se_restrictor`), as do the repo-root `se_projector` and `se_stmgun`.

**Vanilla: objects created during precache are not drawn.** A static `CObject` created while
`Device.dwPrecacheFrame > 0` is never registered by the renderer: it is present and flagged visible,
but never drawn. A moving one heals on its first real `spatial_move`. Engine lights born in that window
stay dead even across `turn_off` / `turn_on`; only recreating the object heals them. Two engine facts
make the window hard to avoid:
- The switch manager runs uncapped during precache (`update_switch` passes `dwPrecacheFrame > 0`), so
  "let natural onlining do it" still lands in the window.
- `dwPrecacheFrame` is still 0 while the world builds. `Device.PreCache(60)` is armed only afterwards,
  in `game_sv_single.cpp` and `Level_network_start_client.cpp`.

xrRazom therefore holds a peer's non-item creation rows until a post-precache settle counter runs out
(`XRR_SEED_SETTLE_FRAMES`, `sync/xrr_world_seed.cpp`).

### The engine facts squads rest on

How xrRazom builds on them: [world_sync_creatures.md](../guides/world_sync_creatures.md).

- **Vanilla: `register_member` switches** (`alife_online_offline_group.cpp`): an offline member of an
  online squad is switched online, and an online member of an offline squad switches the whole squad
  online. It dereferences the member with no null check. xrRazom: it returns at once in a peer world
  (`xrr_peer_world()`); a peer's membership comes from the host's squad rows.
- **Vanilla: a read squad holds null members.** `CSE_ALifeOnlineOfflineGroup::STATE_Read`
  (`xrServerEntities/xrServer_Objects_ALife_Monsters.cpp`) inserts every listed member with a null
  pointer; the destructor loops `unregister_member`, which dereferences the pointer unchecked.
- **Vanilla: `m_group_id` is never serialized.** It is set only in the `CSE_ALifeMonsterAbstract`
  constructor and by `register_member` / `unregister_member`; Lua's `group_id` is read-only. A member's
  `on_unregister` and `se:kill()` call `groups().object(m_group_id).unregister_member(ID)`
  (`alife_monster_abstract.cpp`, and `CSE_ALifeMonsterAbstract::kill` in
  `xrServerEntities/xrServer_Objects_ALife_Monsters.cpp`), so a dangling `m_group_id` dereferences `end()`.
  xrRazom also writes it in `xrr_peer_link_members` / `xrr_peer_unlink_members` (same file as
  `register_member`, called from `sync/xrr_squad_rows.cpp`).
- **Vanilla: a new squad is outside the graph.** `on_before_register` sets `m_tGraphID = -1` and clears
  `flUsedAI_Locations`; `graph().add` with an invalid vertex and a live level registry adds nothing
  (`alife_graph_registry.cpp`), and with no level it parks the object until `setup_current_level`.
  Initially only `register_member`'s first member puts a squad into the graph; `switch_offline` adds it
  again later.
- **Vanilla: every squad is scheduled.** `register_object` passes every object to `scheduled().add`
  (`alife_simulator_base2.cpp`), which keeps the schedulable ones whose `need_update()` is true; a squad's
  always is. A squad's `update()` copies the commander's position while `m_bOnline`; the brain and the
  member-position copy run only when `bfActive()` (`!m_bOnline` and not empty).
- **Vanilla: an online member's death unregisters it through `GE_DIE`** → `CALifeSimulatorBase::on_death`
  → `notify_on_member_death` (`alife_simulator_base2.cpp`); an offline `se:kill()` unregisters it in
  `CSE_ALifeMonsterAbstract::kill`. xrRazom's `NPC_DIED` calls `Die()` directly, which sends no `GE_DIE`;
  the host's `unregister_member` reaches the peer as a squad refresh.
- **Vanilla: a squad never goes through `add_online`.** `CSE_ALifeOnlineOfflineGroup::switch_online`
  onlines each member with `alife().add_online(member)`. xrRazom: it and `switch_offline` return at once
  in a peer world.
- **Vanilla: releasing an offline object that is not in the level registry** hits a Debug-only `THROW2`
  in `CSSafeMapIterator::remove` (`safe_map_iterator_inline.h`); Release builds are silent.

## World teardown and load

**Vanilla: a same-level save load skips `net_Stop`.** `M_LOAD_GAME` for a save on the current level
raises `Game:QuickLoad`, and `CGamePersistent`'s handler calls `Level().remove_objects()` and
`restart_simulator()` directly. Both paths, `net_Stop` and this quick load, reach
`CLevel::remove_objects`, so hook cleanup for "the world just died" there. xrRazom's
`xrr_on_level_objects_removed` sits at its end (`XrrNetManager::end_objects`,
`net/xrr_net_level_change.cpp`).

**xrRazom: teardown is two-phase.** First, `MirrorRegistry::begin_level_teardown` drops only tracking
and queues. Registry membership and the peer-world flag (`xrr_peer_world_end`) are cleared later, after
`remove_objects`, once no `CObject` is left. Clearing those two earlier leaves live objects un-gated:
the bridge predicates would no longer recognise them.

**Vanilla: delayed-object callbacks hang for ids missing from a save.** On load, an NPC's sound and hit
memory call `client_spawn_manager().add(K, npc)` for each id K they remember. When K is not in the
save, that entry hangs until the NPC dies or `remove_objects` runs. The entry is inert. Its only
symptom was a warning per key when the NPC's `~CCustomMonster` cleared it. Vanilla
`CClientSpawnManager::remove` ignored its `no_warning` flag; xrRazom makes it honour the flag, so
`clear()` no longer logs "There is no spawn callback" per hanging key.

**Vanilla: m_data scripts initialise in `load_state`.** Scripts that keep their state in m_data (for
example `tasks_defense.script`) set up their tables only in a `load_state` callback. Vanilla fires
`load_state` only when a save loads:
- A peer's fresh join builds a new game, so vanilla never fires it.
- A transition join reloads the peer's own autosave, so vanilla does fire it.

`load_state` fires before the engine loads any object: `CALifeStorageManager::load` calls the
script `CALifeStorageManager_load` before `objects().load` (`alife_storage_manager.cpp`). An item
id stored in m_data therefore names no object yet at `load_state`, and a check that drops entries
whose id is not found there wipes them all. Validate ids at the first update instead
(`xrr_patch_haru_quick_action_wheel.script`).

xrRazom also fires `load_state` on the peer from its m_data surrogate (the peer's own m_data keys,
carried in PeerDb instead of a save; `xrr_peer_mdata_apply`, `sync/xrr_peer_mdata.cpp` and
`xrRazom/gamedata/scripts/xrr_peer_mdata.script`). It does so only when the peer's record carries an
m_data blob. On a first join, which has none, an info portion or task synced into such a script still
finds its tables nil.

## Saving

**Vanilla: the save walk writes saveable roots, and children only through them.**
`CALifeObjectRegistry::save` (`alife_object_registry.cpp`) writes only parentless roots that pass
`can_save()` and are not `redundant()`. It writes children only through their parent, again filtered by
`can_save()`. So `flCanSave = FALSE` on a root excludes its whole subtree. The actor's inventory
children are filtered too, so restore `flCanSave` when an item enters the actor (xrRazom does this in
`net/xrr_item_intent_send.cpp`).

**Upstream: a transition autosave's header names the level being left.** `CALifeSpawnRegistry::save`
writes the loaded level graph's level into the header, and `CALifeUpdateManager::change_level` saves
after moving the actor to the destination vertex but before the new level loads.
`CSavedGameWrapper::level_name` returns that header level; the load itself goes to the actor's vertex.
To know which level a save loads, read the level of `CSavedGameWrapper::actor_graph_id`
(`xrr_level_on_host_save_load`).

**Vanilla: `flCanSave` is also a lifetime verdict.** When a holder goes offline, `add_offline_impl`
(`alife_trader_abstract.cpp` for inventory owners, `alife_dynamic_object.cpp` for boxes) permanently
releases every child with `!can_save()`. So clearing `flCanSave` on a loadout to keep it out of a save
also strips the loadout on its holder's next offline. xrRazom exempts its own:
- in the trader branch, remote-authored holders and corpses (`xrr_is_remote_authored_or_corpse_se`);
- in the box branch, every box child in a peer session.

**Vanilla: physics objects ignore `flCanSave`.** `CSE_ALifeObjectPhysic::can_save` and
`CSE_ALifePHSkeletonObject::can_save` return `CSE_PHSkeleton::need_save()`, which tests only
`flNotSave` (`xrServer_Objects.h`). To keep a physic object, destroyable or piece of debris out of a
save, set `CSE_PHSkeleton::flNotSave`, or do what vanilla does for break debris
(`CPHDestroyable::NotificateDestroy` → `CPHSkeleton::SetAutoRemove` → `SetNotNeedSave`). xrRazom's
world-object copies set both flags, clearing `flCanSave` and setting `flNotSave`
(`sync/xrr_world_objects.cpp`). When you mean the `flCanSave` flag, test it directly, never through
`can_save()` (`sync/xrr_world_seed.cpp`).

**Vanilla: bolts are never saved.** `CSE_ALifeItemBolt::can_save()` is always false, on every machine.
Anomaly works around this in Lua: `itms_manager.save_state` counts the actor's bolts into
`m_data.bolts` / `bolt_slot`, and on load respawns them with `alife_create_item`. On a peer that channel
is dead. The peer's m_data does not round-trip through vanilla `save_state` / `load_state`; it rides
the PeerDb surrogate, whose manifest (`xrRazom/gamedata/scripts/xrr_peer_mdata.script`) has no `bolts`
/ `bolt_slot`. A peer's bolts survive only through its PeerDb inventory record, so they must stay in the
peer's inventory reporting.

`anim_item` is not a test for a transient prop. `[bolt]` sets `anim_item = true`, and so do
`device_torch` and `wpn_binoc`, but vanilla's only meaning for it is "do not spawn on corpses"
(`defines.ltx`).

**Vanilla: smart-terrain job state rides the server entity.** `se_smart_terrain:STATE_Write` /
`STATE_Read` (`smart_terrain.script`) have their `USE_MARSHAL` early return commented out, so
`arriving_npc`, `npc_info` (job section, `begin_job`, `need_job`), the respawn bookkeeping
(`already_spawned`, `last_respawn_update`) and `smart_alarm_time` are in the packet.

**Vanilla: static objects have no persisted pstor.** `USE_MARSHAL` is `marshal ~= nil` (`_g.script`);
under it `xr_logic.pstor_save_all` writes nothing to the packet. `CALifeStorageManager_before_save`
(`alife_storage_manager.script`) copies `db.storage[id].pstor` only for ids with an `m_data.game_object`
entry, and only `get_game_object_state(obj, true)` creates one, called from `bind_stalker`,
`bind_monster`, `bind_trader` and `xr_motivator`.

**Vanilla: the actor's `STATE_Write` callbacks carry no bytes.** `se_actor.script` sends
`se_actor_on_STATE_Write` / `se_actor_on_STATE_Read` with only `self`, so a handler cannot add data to the
actor's packet.

### What xrRazom never saves

- The host never saves avatars or their inventories.
- The peer saves the host's non-creature registry, with the host's flags.
- The peer never saves creatures, squads, avatars or task shadows: each of those sets
  `flCanSave = FALSE` on its record (`mirror/xrr_mirror_spawn.cpp`, `sync/xrr_squad_rows.cpp`,
  `player/xrr_peer_proxy.cpp`, `xrr_task_shadow_on_added`).

Details: [what the peer saves](../guides/world_sync_objects.md#what-the-peer-saves).

## Items

**Vanilla: a degradable item's condition has three authorities**, lowest to highest:
1. The `client_data` blob: `CGameObject::net_Spawn` loads it, and `CInventoryItem::load` sets the
   condition from it.
2. The CSE's `m_fCondition`. `CInventoryItemObject::net_Spawn` runs `CPhysicItem::net_Spawn` (the
   blob) first and `CInventoryItem::net_Spawn` second, so the CSE value overwrites the blob's.
3. `bind_item.script`'s `item_condition[id]` / `item_uses[id]` (actor m_data). On its first update
   after every spawn, the binder calls `set_condition` / `set_remaining_uses` from these tables. It then
   refreshes them from the live object each tick and saves them. Devices go through
   `item_device.script`.

**Vanilla: a plain item's CSE condition is its spawn value.** Single player sends no condition for
it: `CInventoryItem::net_Export` writes an empty state under `IsGameTypeSingle()`. Weapons, outfits
and helmets differ, because their CSE `UPDATE_Read` carries `m_fCondition` (q8). In single player,
`SendUpdatesToAll` is off server→client only: `CLevel::ClientSend` still exports every local
object's `M_UPDATE` each frame into `xrServer::Process_update`. Devices (`item_device.bind`) are plain
items too and keep theirs in `item_device`'s `m_data.device_condition`. For a plain degradable
item (the GAMMA multitool and swiss knife), the only current copy outside the live object is
`bind_item`'s table, even right after a load. xrRazom's host resolves it through
`xrr_item_condition_of_se` (`sync/xrr_item_facts.cpp`): the live object's value, else the table
entry, else the CSE value. Every host row bakes that value into the CSE (`bake_item_condition`,
`sync/xrr_world_rows.cpp`), and an offline snapshot reads it (`xrr_item_snapshot_of_se`).

**Vanilla: remaining uses have no CSE home.** `CEatableItem::save` / `load` keep them in
`client_data` only, and nothing overwrites them after it loads. An item offline at save, or since a
vanilla offline clear, spawns at `max_uses` until `bind_item` restores `m_data.item_remaining_uses`.

So a value that must survive the item's next spawn has to be written into both the table and the
entity; a live `set_condition` alone lasts only until the next spawn. Remaining uses persist only in
that table (and the blob). Ammo count is in neither: `CWeaponAmmo` has no `save` / `load`, so writing the
CSE is enough. When a host write "does not stick", suspect the binder tables first, then the blob.

**Vanilla: parts follow condition, one way.** On `actor_on_item_take`, `item_parts.evaluate_parts`
derives each part's condition from the item's condition. The only path from parts back to condition is
the workshop repair: `ui_workshop.script` sets the condition to the average of the parts, then sets the
parts. Nothing on load or spawn recomputes condition from parts, so a stale parts blob never drags
condition with it.

**Vanilla: `new_game_equippment` damages fresh gear.** 4 s after a new game's `actor_on_first_update`,
`itms_manager` sets every weapon, outfit, helmet and device to 75–85 %. It skips this only when the
`start_equippment_handled` info is set or the level is `fake_start`. A peer joins through `start ... new`
onto a real level, so the function would fire on every fresh join and clamp the peer's restored gear.
xrRazom replaces it on the peer with a function that only gives the info
(`xrRazom/gamedata/scripts/xrr_patch_client.script`).

**Vanilla: upgrades persist only in the CSE.** Saves and transitions carry
`CSE_ALifeInventoryItem::m_upgrades`; the client `CInventoryItem::save` has its upgrade write commented
out. `upgrade_install(..., loading = true)` sends no `GE_INSTALL_UPGRADE`, so an install made only on
the client object vanishes on save or transition. Mirror the final list onto the CSE with `clear()` +
`push_back`, because `add_upgrade` FATALs on a duplicate (xrRazom: `sync/xrr_item_snapshot.cpp`).

**Vanilla: `CWeapon::SetAddonsState` is a raw bitfield write** (its comment in `Weapon.h` says "for buy
menu only"). On its own it applies nothing:
- Addon-derived parameters load only in `InitAddons()`. For example, an attachable grenade launcher's
  launch speed comes from the addon's `grenade_vel` in `CWeaponMagazinedWGrenade::InitAddons`; without
  that call the grenade drops at the muzzle.
- Bone visibility needs `UpdateAddonsVisibility`.

Apply an addon state only when it actually changes. `InitAddons` re-registers geoms while the physics
worker iterates, and an unconditional call during a reconcile has left a dangling `ph_ref_object` that
crashed in `play_object`. Pattern: `XrrItemSnapshot::apply_to` (`sync/xrr_item_snapshot.cpp`),
`mirror/xrr_mirror_weapon.cpp`.

**Vanilla: a modular scope's index lived only in the client object** (`CWeapon::save` / `load`,
`m_cur_scope`). For a modular weapon whose scope bit is set, with index 0 and more than one scope,
`CWeapon::net_Spawn` rolled `::Random.randI(1, m_scopes.size())`, so any re-spawn from the CSE (offline
and back, a transfer between machines) re-rolled the optic. xrRazom:
- `CSE_ALifeItemWeapon::m_cur_scope` is the last byte of `STATE_Write` (`xrServer_Objects_ALife_Items.cpp`),
  a trailing field with no version step (`SPAWN_VERSION` stays 128). `STATE_Read` reads it whenever the
  packet has bytes left: older saves and `utils_stpk.set_weapon_data`'s script packets end at the grenade
  byte. A saved object's spawn packet is its own length-prefixed record, so an upstream reader stops before
  the byte. It is not in `UPDATE_*`.
- `CWeapon::sync_cur_scope_to_server` copies the client value onto the weapon's own CSE, from
  `CWeaponMagazined::Attach`, `DetachScope`, `CWeapon::set_cur_scope` (the item-snapshot apply) and the end
  of `net_Spawn` for every weapon.
- `net_Spawn` takes the CSE index when it is in `(0, size)` and rolls only otherwise (a save from before the byte, or an
  all.spawn weapon). Solo play keeps the optic across offline too.
- The same holds for a non-modular weapon, whose `scopes_sect` index 0 is a real scope: it lost a non-first
  scope at an offline switch (no base-Anomaly config lists more than one; mods do). `net_Spawn` now takes a
  CSE index in `(0, size)` for every weapon, over the blob's; a CSE 0 keeps the blob's index; an
  out-of-range index clamps to 0. It syncs the result back for every weapon, so an old save's blob index
  migrates into the CSE (upstream-divergence X36) †. Every engine writer of the index syncs it (`Attach`,
  `DetachScope`, `set_cur_scope`); `CScriptGameObject::Weapon_SetCurrentScope` does not, but it is not
  exported to Lua. A non-modular weapon's
  scope coefficients stay those `Load` read for index 0, offline or not (vanilla).
- **`m_scopes` is final before `net_Spawn` settles the index** (vanilla order). `CWeapon::net_Spawn` calls
  `inherited::net_Spawn` first; through `CHudItemObject` and `CInventoryItemObject` that runs
  `CPhysicItem::net_Spawn` (so `CGameObject::net_Spawn`, where `load()` reads the blob's index) and then
  `CInventoryItem::net_Spawn`, whose `net_Spawn_install_upgrades` reaches `CWeapon::install_upgrade_addon`,
  which appends to `m_scopes` or, on a modular weapon, rebuilds it from the upgrade's group.
  `CWeaponMagazinedWGrenade::net_Spawn` also installs them before its own `inherited::net_Spawn`, so a
  launcher weapon installs them twice. Only then does
  `CWeapon::net_Spawn` pick `m_cur_scope`, load the modular optic (`m_scopeItem`) and, at its end, call
  `InitAddons`, which builds the non-modular one. xrRazom's co-op hook sits at that pick: a scope section
  another machine stated while the weapon was offline replaces the record and blob index there
  (`xrr_take_pending_scope`, [item_sync.md](../guides/item_sync.md#modular-scopes)) †.

**Vanilla: an underbarrel launcher's rounds lived only in the save blob.** `CWeaponMagazinedWGrenade::save`
writes the mode and `m_magazine2.size()`, nothing else; single player never wrote
`CSE_ALifeItemWeapon::a_elapsed_grenades` (its vanilla writers are `game_sv_mp.cpp` and `STATE_Read`), and `net_Spawn`'s
single-player branch never filled `m_magazine2` from it. So an offline switch lost a loaded grenade, and
`load()` builds its cartridges while `m_ammoType2` is still the constructor's 0, so every load turned a
non-default grenade into the default one. xrRazom (upstream-divergence X35) †:
- `net_Export` writes the launcher's count and type onto the weapon's CSE each frame in normal mode. In
  grenade mode it writes 0: `CWeapon::net_Export` already sends the swapped launcher as `a_elapsed` /
  `ammo_type`, and a second copy would be counted twice. The record packs the type into 2 bits and the
  count into 6: a type index above 3 is recorded as empty, as before.
- `net_Spawn`, outside grenade mode with a launcher attached, rebuilds `m_magazine2` in the record's type
  when it is shorter than the record or holds another type. It never shrinks it, so a save from before the
  change (record 0) keeps the blob's rounds. Nothing in base Anomaly presets the byte: the SDK's
  `CSE_ALifeItemWeapon::FillProps` has no field for it and `utils_stpk` only round-trips it (`xz1`).
  In grenade mode it does not assign the record to `iAmmoElapsed2` / `m_ammoType2`: the "2" slots hold
  the primary there. `iAmmoElapsed2` ends as `m_magazine2.size()` in either mode.
- **A weapon saved in grenade mode does not save its primary's type.** `CWeapon::load` reads the launcher's
  type, and the switch in `load` then leaves it as the primary's index (vanilla: the primary's cartridges
  were built in that type, at an unchecked index). xrRazom: `load` sets type 0 (`launcher_record_solo.lua`),
  so a primary that was not type 0 comes back as type 0 †.
- **Vanilla: grenade mode is not restored across an offline switch.** The weapon spawns in normal mode, and
  `CWeapon::net_Spawn` used to fill the primary with the launcher's count, in the primary ammo type at the
  grenade's index (an unchecked index, now bounds-checked). xrRazom: when there is no blob and the spawn's
  update says grenade mode (`CSE_ALifeItemWeaponMagazinedWGL::m_bGrenadeMode`), the launcher takes those
  rounds and type, and the primary comes back empty with type 0. The primary's real rounds have no
  record and are lost. `m_bGrenadeMode` is not in `STATE`, so a weapon that was still offline when a save
  was made and loaded keeps the vanilla result.

**Vanilla: the launcher save writes 8 bytes and reads 4.** `save_data(m_magazine2.size())` writes a
`size_t`; `load` reads a `u32`. `CGameObject::net_Load` runs `CScriptBinder::load` on the same reader next,
so a weapon binder that loads data would start 4 bytes early (the high half, zero). No vanilla weapon
binder saves anything (`bind_item.item_binder:save` is empty). Reading 8 bytes would overrun a blob from
a 32-bit build, so both sides stay as they are.

**Vanilla: set the ammo type before the count.** `SetAmmoElapsed` fills the magazine from
`m_ammoTypes[m_ammoType]` unchecked, and rebuilds the magazine only when its size changes. So set and
bounds-check the type first, and empty the magazine when only the type changed
(`XrrItemSnapshot::apply_to`). A weapon stores one `m_ammoType` plus a count, so a mixed magazine
collapses to one type. A reload commits a pending `m_set_next_ammoType_on_reload`.

**Vanilla MP: per-tick item state is for the item in hands only.** The server's periodic CSE stream
(`xrServer::MakeUpdatePackets`) skips anything whose `Net_Relevant()` is false.
`CSE_ALifeInventoryItem::Net_Relevant` is false as soon as the item has a holder
(`ID_Parent != 0xffff`); the exception is the active weapon (`CSE_ALifeItemWeapon::Net_Relevant`). In
the other direction, a client uploads only its control entity (`M_CL_UPDATE`, `CActor::net_Export`: no
per-item payload). Every client still holds a full copy of every other player's inventory, from the
unfiltered connect dump.

### Held and carried items

- **A carried a-life item is reparented, not unregistered.** Scripts that track world items by id never
  hear that one was picked up; vanilla `item_radio`, for example, keeps an `RF_targets` entry for it
  forever. xrRazom's host clears a target when a player takes it, not whenever it gains any parent (a
  fate-task target may sit in a corpse). It also drops targets whose CSE is gone
  (`xrRazom/gamedata/scripts/xrr_patch_radio.script`).
- **xrRazom: a peer-held item has no a-life object on the host across a world rebuild.** A host level
  change is an autosave plus a full load, and avatars are never saved. So on the host,
  `alife_object(id)` of a peer-held item is nil from the host's first actor update until the peer's
  rejoin re-materialises its inventory, and for as long as a peer is disconnected. Only the PeerDb
  `inventory` record remains. A mod that tracks a quest item by id and treats "missing" as failure
  needs `XrrAlife():PeerRecordHolds(id, section)`.
- **xrRazom: `xrr_on_peer_item_take` handlers always get a live item.** `xrr_peer_take_item`
  (`sync/xrr_possession.cpp`) fires `xrr_on_peer_item_take` only when `net_Find(item_id)` resolves. It
  fires before the transfer, while the item is still the host's. So handlers may use
  `level.object_by_id` without an offline fallback, and whatever they write travels with the transfer.
- **Mirror corpses on a peer are full objects with binders.** `CActor::ActorUse` calls
  `m_pUsableObject->use()` before `StartCarBody`, so `motivator_binder:use_callback` runs on the peer
  when its player opens a host corpse.

### Item data that lives in Lua

- **A lootable PDA's contents live in Lua.** The owner profile, journal and map hints are an
  `se_save_var(pda_id, nil, "info", {...})` entry in `alife_storage_manager`'s `se_object[id]`.
  `ui_pda_npc_tab.register_pda` writes it on NPC death, or when a PDA spawns in a stalker. Nothing in
  Anomaly reads the engine fields `CSE_ALifeItemPDA::m_specific_character`, `m_info_portion` and
  `m_original_owner`. xrRazom carries `se_object` entries along with their item, with nested tables
  up to depth 6 for this blob (`sync/xrr_item_se_data.cpp`).
- **Stash state is `treasure_manager.caches[id]`:**
  - a string: contents planned;
  - `true`: spawned (`try_spawn_treasure` sets it before its spawn loop);
  - `false` / nil: empty or looted.

  Gate lazy loot generation on it, as `xrRazom/gamedata/scripts/xrr_net_server.script` does.

## Deferred and id-keyed queues

**A queue that stores an id now and acts on it later is safe only while nothing reuses the id in
between.** xrRazom recycles ids much harder than solo play:
- The peer evicts local squatters at host ids (a stale local entity at an id the host just minted,
  `xrr_release_squatter`) and adopts the host's numbering.
- Host and peer id pools recycle independently.

The vanilla `safe_release_manager` shows the failure. Its `objects_to_release` entries are saved and
keyed by raw id, so they outlive their objects; later they switch offline and release whatever took the
id next. On a peer, xrRazom replaces both of its entry points with a queue that fingerprints each entry
by section and also refuses host-owned ids (`xrRazom/gamedata/scripts/xrr_patch_client.script`).

**Rule: fingerprint the entry.** Record the section when you queue the id, and require it to still
match when you act. An id that resolves to a different section, or to nothing, means your object is
gone, so drop the entry. `xrr_server_entity_lost` (`sync/xrr_entity_release.cpp`) is this test for a
live object.

xrRazom's deferred-fact queues share one shape: an id plus a frame deadline (`XrrDeferred`, drained by
`xrr_drain_deferred`, `sync/xrr_item_facts.h`). Their entries carry an `XrrItemSnapshot`, which holds
the section. Engine-side holders matter too: `CPHCommander` conditions keep ids across frames.

**Rule: bound a queue of one-shot wire state by its invalidation edges or by a frame deadline, never by
a short wall-clock deadline.** A peer's stall frame during a join
([frame time during a join](threads-timing.md#frame-time-during-a-join)) crosses a wall-clock deadline of
a few seconds in one step. The host sends each such fact once, so an expired entry is lost for the
session. `XrrDeferred` keeps `queued` / `deadline` in `Device.dwFrame` and `xrr_drain_deferred` drops
loudly at the deadline, so a stall costs one frame, not the deadline. A frame count scales with frame rate (120 frames is
about 6 s at 20 fps and 0.4 s at 300 fps), so it fits a wait on per-frame work only: a client object
appears after the spawn prefetch thread has loaded its model (`CLevel::ProcessPrefetchEvents`,
`Level.cpp`), which takes wall-clock time. Such a wait is extended while `xrr_client_spawn_queued`
holds. An engine event from the in-process server is per-frame work: `CLevel::ProcessGameEvents` drains
the whole queue each frame, so its client handler runs within a frame or two. A parented item fact waiting for
its holder is one: `PendingParentedSpawn` with `PARENTED_WAIT_FRAMES` 3600 (about 25 s at 144 fps; `xrr_park_parented_spawn`,
`sync/xrr_item_facts_peer.cpp`), invalidated by `drop_parked_spawn`, `retarget_parked_spawn` and
`xrr_release_bolts_of`, and dropped with `ItemSpawn(parent) ... never landed`.

**A wait on an id claim has no deadline where the host sends the fact once.** With the stuck id refused
by the claim (above), a claim's Wait is an occupant whose release is in flight, a client slot not yet
clear, or no server, so waiting for it ends once the occupant is gone; an old client object that never
leaves its slot has no bound. Four peer queues wait on it with no clock, each ended by named edges †:
- the creation-row park (`s_parked`, `xrr::creationrows::peer_tick`, `sync/xrr_creation_rows.cpp`): the
  entry lands, its root is refused, it is unreadable or its parent is neither held nor parked, the host
  releases its root (`peer_forget`), or the world it belongs to is abandoned
  (`xrr::worldseed::peer_drop_pending`). It has no declared lifetime and survives a
  cross-level transition. A creature's child row whose claim waits is parked here too
  (`MirrorRegistry::register_child_rows`);
- the squad-row park (`s_parked`, `xrr::squadrows::peer_tick`, `sync/xrr_squad_rows.cpp`): the row lands
  (or links no member and creates nothing), is refused, a newer row for the id replaces it, a retry finds
  no level, the host releases the id (`peer_forget`), or the peer world begins again or the session ends
  (`peer_clear`). A local release of the id's occupant keeps it
  (`peer_forget_links`);
- the ground `ITEM_SPAWN` park (`pending_ground`, level lifetime, `sync/xrr_item_facts_peer.cpp`): the
  spawn lands or is refused, or a later fact for the id ends or retargets it;
- the `WORLD_OBJECT_SPAWN` park (`parked_spawns`, level lifetime, `sync/xrr_world_objects.cpp`): the
  spawn lands, is linked or refused, or `WORLD_OBJECT_REMOVE`, `STATIC_RELEASED` or a newer spawn for the
  id ends it.

Each of the four traces a wait it cannot end: `XrrParkWaitLog::due` (`sync/xrr_entity_release.cpp`)
logs one `still waiting after N s on <cause>` line once the oldest entry has waited 10 s, then one a
minute, with `xrr_claim_wait_cause` naming the occupant, the old client object or the bare claim.

The grenade's first phase retries its claim for 2 s and 60 frames or the section's fuse, whichever is
first (`MirrorRegistry::drain_grenades`), before it drops only the visual: the host's id may be
re-minted once the fuse has run, since its release is not announced (above).

The mirror claim retry keeps its 5 s (`MIRROR_CLAIM_RETRY_MS`, `mirror/xrr_mirror_spawn.cpp`): its queue
holds the join load screen through `MirrorRegistry::has_pending_spawns`, which has no timeout of its own.

**Mirror setup waits with no deadline.** `PendingMirrorSetup` (`mirror/xrr_mirror_registry.h`) has no
deadline field; `MirrorRegistry::drain_pending_mirror_setups` (`mirror/xrr_mirror_spawn.cpp`) keeps an
entry until `net_Find(id)` resolves. Its bounds:
- `MirrorRegistry::push_mirror_setup` keeps one entry per `id`, newest wins.
- `MirrorRegistry::drop_pending_setup` runs on the despawn edges: `xrr_offline_mirror`
  (`net/xrr_rpc_alife.cpp`) and `MirrorRegistry::teardown_registered` (`mirror/xrr_mirror_registry.cpp`,
  reached from `xrr_teardown_mirror`). It also clears a stranded avatar's deferred equipped state
  (`dummies().clear_deferred_equipped(netid)` for `planner_state == 254`).
- `MirrorRegistry::begin_level_teardown` clears `m_pending_setups`.

The queue holds the join load screen by design: it feeds `MirrorRegistry::has_pending_spawns()`, the
load-hold predicate in `net/xrr_net_manager.cpp`, which has no timeout. That is safe because only the
in-process spawn pipeline pushes setups (`MirrorRegistry::reonline_mirror` and the spawn drain, never the
wire), and holding beats handing over a half-spawned world.

**A mirror weapon change waits with no deadline.** `PendingWeaponChange` (`mirror/xrr_mirror_registry.h`)
is applied by `MirrorRegistry::drain_pending_weapon_changes` (`mirror/xrr_mirror_weapon.cpp`) once
`resolve_obj(id)` succeeds. `MirrorRegistry::cancel_pending_arm` bounds it: it runs unconditionally in
`MirrorRegistry::teardown_registered` (before the registered/avatar check, since a change can target an id
whose mirror is still only queued), in `MirrorRegistry::remove` and in `xrr_offline_mirror`;
`begin_level_teardown` clears `m_pending_weapon_changes`. The release edge rides the reliable stream ahead
of any re-mint of the id (see the comment on `xrr_teardown_mirror`), which is what makes waiting without
a deadline safe against id reuse.

**Deferred item props keep a wall-clock deadline, long where the holder is still coming.** In
`pending_props` (`sync/xrr_container_sync.cpp`):
- `xrr_defer_item_props` defaults to 2000 ms (`sync/xrr_container_sync.h`).
- `xrr_defer_child_props` passes `HOLDER_ONLINE_PROPS_DEADLINE_MS` (120000) when
  `MirrorRegistry::awaiting_online(holder)`, the default for a live holder, and bakes the snapshot into
  the CSE without deferring for a distance-offline holder. On this path the long deadline outlasts a
  join stall †.
- `player/xrr_pending_restore.cpp` passes a literal 120000.
- On a peer, deferring the same id again replaces the entry and keeps the later deadline.
- `xrr_tick_pending_item_props` drops an entry whose CSE is gone (a release), logs
  `pending item props EXPIRED` at the deadline and `pending item props DROPPED` when another section now
  wears the id.

The queue is level state (`XrrPerLevel` in `sync/xrr_container_sync.cpp`): it empties at session end and on a level change. Within a level
the deadline stays: an entry that never resolves would otherwise persist, and the fingerprint drop
fires only once the id resolves.

The queues that still drop one-shot state at a short wall-clock deadline, and the frame-count waits on
a client object, are listed in
[xrr_deferred_queue_deadlines.md](../designs/ids/xrr_deferred_queue_deadlines.md).
