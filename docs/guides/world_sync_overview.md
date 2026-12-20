# World sync: how a peer gets the host's world

This guide describes how the objects and creatures of the host's world reach a peer, and how the
peer keeps them current. It gives the model and the shared rules; the detail is in two companions.
Terms such as *row*, *cut*, *claim* and *lease* are defined in the [glossary](../glossary.md).

| Guide | Sections |
|---|---|
| [world_sync_objects.md](world_sync_objects.md): everything that is not a creature (statics, items, boxes, traders, world objects, anomalies, helis, stashes and beds) | [the cut](world_sync_objects.md#the-cut) · [live-state refresh](world_sync_objects.md#live-state-refresh) · [the stream](world_sync_objects.md#the-stream) · [the peer build](world_sync_objects.md#the-peer-build) · [creation rows](world_sync_objects.md#runtime-creations-creation-rows) · [fixture se data](world_sync_objects.md#fixture-se-data-se_mutate) · [releases](world_sync_objects.md#releases) · [the claim](world_sync_objects.md#the-claim) · [outside the rows](world_sync_objects.md#outside-the-rows) · [item facts](world_sync_objects.md#item-facts) · [boxes, corpses and traders](world_sync_objects.md#boxes-corpses-and-traders) · [special classes](world_sync_objects.md#classes-with-their-own-rules) (helis, stashes, restrictors and doors, anomaly zones) · [what the peer saves](world_sync_objects.md#what-the-peer-saves) · [decisions](world_sync_objects.md#decisions-that-stand) · [logs](world_sync_objects.md#log-lines-that-prove-it) · [known gaps](world_sync_objects.md#known-gaps) |
| [world_sync_creatures.md](world_sync_creatures.md): NPCs, monsters, corpses, squads, and the creatures that are not rows (the live layer, once a mirror exists: [npc_mirror_sync.md](npc_mirror_sync.md)) | [the edges](world_sync_creatures.md#the-edges) · [host](world_sync_creatures.md#host) · [peer](world_sync_creatures.md#peer) · [the online drain](world_sync_creatures.md#the-online-drain) · [what keeps a mirror passive](world_sync_creatures.md#what-keeps-a-mirror-passive) · [live state](world_sync_creatures.md#live-state) · [MirrorRegistry](world_sync_creatures.md#mirrorregistry) · [records, not rows](world_sync_creatures.md#records-not-rows) · [squads](world_sync_creatures.md#squads) · [logs](world_sync_creatures.md#log-lines-that-prove-it) · [known gaps](world_sync_creatures.md#known-gaps) |

State that is not an object (the emission schedule) is in [world-wide state](#world-wide-state); the
reasons behind the model are in [decisions that stand](#decisions-that-stand).

Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise.

## The model

**The peer's world is the host's a-life registry.** Vanilla MP works the same way. The server owns
every entity and mints every id. On connect it sends each entity as `Spawn_Write` + `UPDATE_Write`,
parent first, and the client creates its objects from those packets at the server's ids. An alife
save stores the same rows in the same format.

xrRazom's peer is not a vanilla MP client: it runs a full single-player a-life of its own. So
"holds an object" means that the peer has an a-life record at the host's id, built from the host's
row. The peer's own a-life then brings that record online and offline.

There are two regimes, because the two kinds of object live differently.

| | Non-creatures | Creatures |
|---|---|---|
| What the peer holds | The host's whole registry, every level | Only what the host has had online while the peer was on that level |
| How it arrives | The [**cut**](world_sync_objects.md#the-cut) when the peer builds a world, then [**creation rows**](world_sync_objects.md#runtime-creations-creation-rows) | The host's a-life [**online edge**](world_sync_creatures.md#host), and a bulk at `CLIENT_READY` |
| Online / offline on the peer | The peer's own a-life, by its own actor's distance | Only on the host's edges; the record is pinned in between |
| Deleted by | A host release ([table](world_sync_objects.md#releases)) | A host release (`ENTITY_RELEASED`) |
| Saved by the peer | Yes, with the host's flags ([details](world_sync_objects.md#what-the-peer-saves)) | Never (`flCanSave` cleared on the record) |

Creatures follow the vanilla client rule (it holds an object only while the server has it online),
because the host's offline a-life moves, kills and re-equips them. A frozen copy of every creature on
the map would always be stale. Non-creatures barely change while offline, so the peer holds them all.
Squads ride the creatures' edges: the peer holds a squad whenever it holds at least one of its members
([squads](world_sync_creatures.md#squads)).
This is what lets a peer walk into a level the host has not visited and find its boxes, stashes and
ground items already there.

**Not rows,** each for a stated reason:
- **The host's actor and the peer avatars.** Players are per-machine and have their own channels
  (`PLAYER_STATE`, `PLAYER_EQUIPPED`, the PeerDb record, `ITEM_SPAWN` for their inventories).
- **Crows and psy-dog phantoms.** They keep the hand-built mirror record (`XRR_ONLINE_RECORD`;
  [records, not rows](world_sync_creatures.md#records-not-rows)).
- **Break debris and unsaved world objects.** They have their own channel, `WORLD_OBJECT_SPAWN`. The host
  decides whether a debris piece is saved only after the piece exists, so a row would arrive with the
  wrong save flags ([outside the rows](world_sync_objects.md#outside-the-rows)).
- **Unsaved and redundant ground items.** These go through `ITEM_SPAWN` at the host's online edge
  ([outside the rows](world_sync_objects.md#outside-the-rows)).

## Rules every path follows

**Host ids, always ("identity or nothing").** A peer never creates a host object under an id of its
own. Every site that materialises a host object first calls `xrr_claim_host_id`
(`sync/xrr_mirror_map.cpp`). The claim evicts a stale local occupant, withdraws the id from the
peer's lease pool, adopts it, and refuses when the id holds the peer's own actor or items, a mirror
or an avatar. A refusal leaves the object absent. A duplicate at a fresh id is never the fallback. The steps and the
callers are in [the claim](world_sync_objects.md#the-claim).
The peer mints ids only for its own actor's items, from its lease
([item_sync.md](item_sync.md#the-lease)).

**A row is a save row.** Each row is `u16 len + Spawn_Write(TRUE)` and `u16 len + UPDATE_Write`, the
format `CALifeObjectRegistry::save` writes. Children follow their parent, by the save walk's rules.
Before an online object is written, its live state is saved into the row exactly as a save would save
it (`net_Save` → `se->load`; see [live-state refresh](world_sync_objects.md#live-state-refresh)). The host's own entity is
restored afterwards, unchanged. A row therefore carries what a save made at that moment would carry:
`client_data` (binder logic, remaining uses, fire mode), physics bones, car damage and the live pose.

**One rule for who announces existence.** `xrr_rows_carry_root` (`sync/xrr_world_rows.cpp`) names
the parentless objects that the cut and the creation rows carry. The old online-edge announcements
(`ITEM_SPAWN`, `WORLD_OBJECT_SPAWN`) fire only for its complement. So no object reaches a peer
through two channels.

**One voice per removal.** Each kind of release has exactly one message (the
[release table](world_sync_objects.md#releases)). A child of a released root rides its root's release, because the peer's own release
takes the children with it.

**Reach: a fact goes only to a peer that can hold its object.** Every world send picks one of three
reaches (`XrrReach`, `net/xrr_net_manager.h`):

| Reach | Peers | Used for |
|---|---|---|
| `Ready` | Marked ready at `CLIENT_READY`, just before its join bulk is sent | Creature edges and state, player state, item state for items under a creature or a player |
| `World` | Subscribed since their cut was sent, ready or not | Non-creature facts: creation rows, releases, item facts, fixture state, logic sections |
| `Connected` | Every connection | The join flow itself |

A peer between its cut and its `CLIENT_READY` holds the non-creature world but nothing else. So a
World fact keeps its world current, and a Ready fact would find nothing to land on. `item_state_reach`
(`sync/xrr_item_facts_host.cpp`) applies this per item: an item whose root the rows skip (the actor,
a creature, an avatar) gets Ready reach ([item facts](world_sync_objects.md#item-facts)).

The peer holds every non-join-flow message until its world is live, then applies them in order. A
cross-level `LOAD_LEVEL` drops undispatched messages that preceded it, except the rows whose scope
column is `WORLD` (`net/xrr_msg_table.h`): they apply after the reload, to the same persisted world †.
A world fact with `WORLD` reach is scoped `WORLD` too, unless replaying it is not idempotent and
something re-seeds it (`INTERACT`).

**One ordered stream.** All reliable traffic goes on one GNS lane, so the order in which messages are
sent is the order in which they are applied. Several mechanisms rely on that. The row chunks precede
`WORLD_CREATE`, so seeing `WORLD_CREATE` means the cut arrived. The creation rows of a restock precede
the trader's `CONTAINER_READY` reply. A creature's row precedes every item fact about its inventory. The
host releases an id before it re-mints it, so a peer that meets another entity at a mirror's id treats it
as a missed release, tears it down and logs `mirror stale teardown` (`mirror/xrr_mirror_spawn.cpp`).

**The host decides what is the host's.** On the peer, `host_owns` (`sync/xrr_entity_release.cpp`)
counts as host-owned anything parented to something other than the peer's actor, and a parentless
object only if a channel voiced it there: a row-built non-item (`xrr_world_rows_peer_owns`), a
script-created world fixture (`xrr_is_static_world_seed_se`), a host creature or corpse, a squad or an
avatar. The peer's own Lua release of a host-owned object is refused. Ground items are not covered (the
reason is in the [objects guide's decisions](world_sync_objects.md#decisions-that-stand)).

**Solo play and a host without peers are unchanged.** Every engine edit is a bridge call
(the `bridge/` headers), and each one returns at once without a peer session.

## A join, end to end

1. **Host: [the cut](world_sync_objects.md#the-cut).** When the host sends `WORLD_CREATE`, in the
   same call, it drains its pending creation rows, writes its registry minus the actor, creatures,
   squads and debris, compresses it, and sends `WORLD_ROWS` `BEGIN`, the chunks and `END`
   ([the stream](world_sync_objects.md#the-stream)). From that moment the peer is world-subscribed.
2. **Peer: [the await step](world_sync_objects.md#the-await-step).** On the loading screen, before
   `net_start1`, the peer takes the queued `WORLD_ROWS` messages out of its inbound queue, assembles and
   crc-checks them. No Lua runs.
3. **Peer: [the build](world_sync_objects.md#inside-new_game).** Vanilla `new_game` runs. Inside it,
   the peer creates only its own actor from all.spawn, then registers every row at the host's id
   (`xrr_peer_build_rows`). The rest of `new_game` (the `on_register` loop, Lua `STATE_Read`, binders)
   then runs as on a save load.
4. **Peer: the world goes live.** The World facts queued since the cut apply in order.
5. **Peer → host: `CLIENT_READY`.**
6. **Host: the join bulk** (`handle_client_ready`, `net/xrr_rpc_join.cpp`):
   - the id lease;
   - `sync_join_all` (`XrrPlayerManager::sync_join_all`), which marks the peer ready, then Phase A
     (tasks, world m_data, markers), `JOIN_PRE_COMPLETE`, and Phase B in this order: difficulty, time,
     weather, emission, stash spots, squads, map marks, roster, map focus, interactables, zone states,
     torrid zones, player items, vehicles, artefact paths, destroyed objects, telekinesis, achievements,
     routes, encyclopedia;
   - `xrr_proxy_emit_join_sync_to`: every creature the host has online, as rows (`ALIFE_ONLINE_BULK`),
     then every online squad (kind 2), plus the kind-0 records (crows, avatars, the host actor). See
     [the join bulk](world_sync_creatures.md#host) and, on the peer,
     [creation and refresh](world_sync_creatures.md#peer);
   - the avatar spawn for the joining peer, then Lua `OnClientReady` (the joined tip, restrictor
     sounds, radio);
   - `JOIN_BULK_COMPLETE`, the peer's world-ready signal.
7. **From then on:** [creature edges](world_sync_creatures.md#the-edges),
   [creation rows](world_sync_objects.md#runtime-creations-creation-rows),
   [releases](world_sync_objects.md#releases) and [item facts](world_sync_objects.md#item-facts).

**When a cut is made.**

| Boot | Cut? | Where the host cuts |
|---|---|---|
| A first join, or another peer joining mid-session | yes | `xrr_level_send_world_create`, from `PEER_CHARACTER_SELECT`, or from `OnPlayerConnected` (`SendLoadLevel`) for a returning peer |
| The host loads a save (DETACH) | yes | after the host's own a-life load, so the cut is the save just loaded |
| A same-level ChangeLevel on the host | yes | before the host's own save and reload |
| A cross-level transition, a `CLIENT_READY` redirect, the peer's own level changer | no | the peer reloads its own autosave, which holds the host's registry |

The no-cut boots work because the peer saves the host's non-creature registry. World facts that arrive
while it reloads are kept (see Reach). Creatures come back through the next join bulk. The `with_cut`
argument of `xrr_level_send_load_level` / `xrr_level_send_world_create` (`net/xrr_net_level_change.h`)
decides the cut: a join passes `true`, the transition loop `same_level`, the `CLIENT_READY` redirect
`false`, and a host save load cuts only at its destination's `WORLD_CREATE`.

## World-wide state

The world clock (`TIME_SYNC`) is in [peer_world_actions.md](peer_world_actions.md#the-world-clock); how the
engine blends weather is in [networking.md](../engine/networking.md).

**Weather** (`WEATHER_SYNC`, `handle_weather_sync`, `net/xrr_rpc_world.cpp`). A name in `WeatherFXs` starts that FX at
once (`SetWeatherFX`, which does nothing while an FX already plays). A cycle name goes to Lua
`OnWeatherChanged`. A join carries a tail: `XrrWeatherJoinTail::Fx` forces the cycle and resumes the running
FX at its remaining time, `Blend` resumes the cycle's blend. A name that is neither is dropped with a log line. A forced
`SetWeather` ends a running FX (`Invalidate` clears it). `stop_weather_fx` has no relay and
`start_weather_fx_from_time` drops its offset. Rain wetness is local to each machine.

The emission schedule is mirrored here: on a peer, vanilla's own fields hold the host's numbers, so every
reader (vanilla, modded, future) sees them. Code: `xrRazom/gamedata/scripts/xrr_patch_weather.script`.

**Wire** (`XrrEmissionWire`, `core/xrr_emission_wire.h`): `bool is_psy, bool active`, the `inited_time`
anchor (year … second), `u32 delta` (game seconds), the `last_*_time` anchor. A short message leaves the
tail zero, read as "no phase, no schedule". `EMISSION` (`xrr_world_send_emission_psy`,
`net/xrr_rpc_world.cpp`) goes Ready. `EMISSION_SYNC_WITH` is the joiner's copy with a leading `u64` netid,
sent in Phase B after `time_sync` (`XrrJoinSync::emission`, `sync/xrr_join_sync.cpp`), because its anchor is
measured against the host's clock.

**Host** (`apply_host`):
- `start` / `end_surge` (surge) and `start` / `finish` (psi storm) send the edge. `active` is read as
  `mgr.started and mgr.inited_time`, not from the call site, because those functions skip themselves on
  invalid levels.
- The schedule rides the same message. `update()` (vanilla `main_loop`, 1 Hz) is wrapped: after it runs,
  `sched_host_push` sends when `_delta` or the anchor changed since the last send. That one check covers
  every writer: `new_surge_time` (from `end_surge` and `skip_surge`), the `time_forwarded` correction inside
  `update()`, and any mod.
- The join collector `xrr_collect_emission_state` returns 28 numbers, surge then psi; the schedule half is
  sent even at rest.

**Peer** (`apply_peer`):
- `_delta` and `last_surge_time` / `last_psi_storm_time` are the host's. `xrr_apply_emission` with an
  anchor year above 0 sets them and marks that manager seeded; year 0 means no schedule. `active` starts the
  manager (`start(true, true)`) if it is not started and sets `inited_time`. `active = false` is not an end:
  the peer's own timer runs `finish` / `end_surge`, so the afterglow plays.
- The `update()` wrapper (`sched_peer_tick`) does nothing until the manager is seeded, then saves `_delta`
  and the anchor, runs the original and puts both back. `new_surge_time` / `new_psi_storm_time` do nothing
  while connected. `start` runs only when forced by the host's `EMISSION`, and `kill_objects_at_pos` is held
  (`hold_npc_sweep`, on `XrrPeering`, so the frames after a host drop hold too, until the world unloads †): NPC deaths are
  the host's.
- A cycle `WEATHER_SYNC` that arrives while the peer's own surge or psi storm runs is stored (the latest one
  wins) and applied at that emission's end, from the wraps of `end_surge` and the psi `finish`
  (`apply_deferred_weather`). An FX name and the join's FX tail are applied in C++ and never stored. The old empty-name branch, which re-selected weather on the peer, is
  gone †.
- `peer_init_emission_managers` (on `on_game_load`) creates and initializes both managers at world entry,
  surge first (psi's `initialize()` reads `surge_manager.SurgeManager.ini`). A peer's m_data holds no
  manager state, so without it both stay nil until the first `main_loop` tick, and
  `level_weathers.WeatherManager:change_period` indexes nil if the hour turns on the first actor update.
  Test: `tools/xrr_test/tests/peer_emission_managers.lua`.

This makes Preblowout Murder's crows (its `surge_manager.script` override), `dynamic_news_manager`'s
`ReportNextEmission`, psi storm's surge deconfliction and `WeatherManager:change_period`'s pre-blowout
period read the host's schedule on a peer.

### Level music

A peer plays the host's level music track, from the host's position in it. Vanilla `CLevelSoundManager`
(`level_sounds.cpp`) picks tracks from the level's `game.ltx` `music_tracks` by game time; its `Update` may
run on a worker (`seqParallel`), so the shared fields sit behind `m_HostMusicLock`.

**Wire:** `LEVEL_MUSIC` = `str file, u32 elapsed_ms` (`sync/xrr_level_music_sync.cpp`).

**Host:** `PublishPlaying` records each track start with a process-wide serial, and `Update` keeps the
elapsed time while a session is active. `xrr_level_music_host_tick` (from `XrrNetManager::run_host_broadcasts`)
sends to all once per serial, recording the serial only when the send went: a failed one retries next
tick with a fresher offset †. `xrr_level_music_send_current` answers a peer's `PEER_LIVE`
(`net/xrr_rpc_join.cpp`), so a join, rejoin or peer level load starts mid-track.

**Peer:** while `xrr_is_peer_session()`, `Update` runs no picker of its own; it plays only what
`xrr_handle_level_music` queued (`QueueHostTrack` → `PlayHostTrack`: find the file in this level's tracks,
stop the current one, `Play(offset)`). Between host tracks the peer is silent.

Every drop logs a `[xrRazom][music] peer:` line: a message before the peer's `PEER_LIVE` or with no
level, an unreadable one, a resend of the track already playing, an offset past the track's length, and
a track missing from the peer's level music. One case sends nothing at all: nothing playing on the host
when `PEER_LIVE` arrives (the peer waits for the next track).

## Message map

| Message | Reach | Carries | Details |
|---|---|---|---|
| `WORLD_ROWS` | join flow | The cut: `BEGIN` (codec), `CHUNK`s, `END` (sizes and crcs) | [the stream](world_sync_objects.md#the-stream) |
| `WORLD_CREATE` | join flow | Follows the cut, when there is one: the first id lease, the host clock and time factor, the host's new-game modes, and the peer's own record (faction, health, m_data and its timestamp, the PeerDb gear) | [inside new_game](world_sync_objects.md#inside-new_game) |
| `WORLD_FIXTURE` | World | `DELTA`: creation rows. `SE_MUTATE`: a fixture's `se_object` changes | [creation rows](world_sync_objects.md#runtime-creations-creation-rows), [fixture se data](world_sync_objects.md#fixture-se-data-se_mutate) |
| `STATIC_RELEASED` | World | A non-creature release, by id + section; also a squad the host sent an entry for | [releases](world_sync_objects.md#releases), [squads](world_sync_creatures.md#squads) |
| `ITEM_SPAWN` | World | What creation rows don't carry: player inventories, unsaved items, items the registry never holds (the NPC bolt, an item spawned into a monster), an item a creature ejects onto the ground | [outside the rows](world_sync_objects.md#outside-the-rows) |
| `LOGIC_SECTION` | World | A door's or replicated restrictor's active `xr_logic` section | [restrictors and doors](world_sync_objects.md#restrictors-and-doors) |
| `RESTRICTOR_EFFECT` | the audience, or every ready peer (world sounds); the joiner (replay) | A restrictor condlist effect, run on the peer's copy; sub-action first | [restrictors and doors](world_sync_objects.md#restrictors-and-doors) |
| `ZONE_STATE` | Ready | A zone's whole engine state, per transition and in the join bulk | [anomaly zones](world_sync_objects.md#anomaly-zones) |
| `ANOMALY_ZONES_SYNC` | World | The anomaly-field layers, after an emission and on each host arrival | [anomaly zones](world_sync_objects.md#anomaly-zones) |
| `EMISSION` / `EMISSION_SYNC_WITH` | Ready / to the joiner | An emission's edge and the schedule | [world-wide state](#world-wide-state) |
| `LEVEL_MUSIC` | Ready; the sender of `PEER_LIVE` | The host's music track and its position | [level music](#level-music) |
| `ITEM_MOVE` / `ITEM_REMOVE` / `ITEM_STATE` | World (`ITEM_STATE`: Ready when its root is a creature or player) | Parent changes, removals with a cause, field changes | [item facts](world_sync_objects.md#item-facts) |
| `WORLD_OBJECT_SPAWN` / `_REMOVE` | World | Break debris and unsaved world objects | [outside the rows](world_sync_objects.md#outside-the-rows) |
| `CONTAINER_OPEN` → `CONTAINER_READY` | to the requester | The reply to opening a box, corpse or trader: flags, money, trade profile; never items | [boxes, corpses and traders](world_sync_objects.md#boxes-corpses-and-traders) |
| `ALIFE_ENTITY_ONLINE` | Ready | One creature's online edge: kind 1 = rows + tail, kind 0 = record; kind 2 = a squad's row + its online flag, at the squad's edges | [host](world_sync_creatures.md#host), [records](world_sync_creatures.md#records-not-rows), [squads](world_sync_creatures.md#squads) |
| `ALIFE_ONLINE_BULK` | to the joiner | The same entries for every creature online at `CLIENT_READY`, then the online squads | [host](world_sync_creatures.md#host), [squads](world_sync_creatures.md#squads) |
| `ENTITY_RELEASED` / `NPC_DIED` | Ready | Creature release and death | [the edges](world_sync_creatures.md#the-edges) |
| `ENTITY_OFFLINE` | every peer | Creature offline. Not gated on ready: a rejoining peer may already hold the creature | [the edges](world_sync_creatures.md#the-edges) |
| `SQUAD_REGISTRY` | Ready | Squad upserts with member ids, moves and removes | [squads](world_sync_creatures.md#squads) |
| `HELI_STATE` / `HELI_LIFECYCLE` | Ready; a death edge also to the joiner | A heli's pose, combat and flame flags; the death and explosion edges | [special classes](world_sync_objects.md#classes-with-their-own-rules) |

## Where the code lives

| Module | What it does | Described in |
|---|---|---|
| `sync/xrr_world_rows.*` | The cut: root filter, refresh, row writer, transport, the peer assembler and `xrr_peer_build_rows` | [the cut](world_sync_objects.md#the-cut), [the peer build](world_sync_objects.md#the-peer-build) |
| `sync/xrr_creation_rows.*` | Runtime creations: the host record point and drain, the peer park and apply | [creation rows](world_sync_objects.md#runtime-creations-creation-rows) |
| `sync/xrr_world_seed.*` | `WORLD_FIXTURE` dispatch, `SE_MUTATE`, the deferred blobs, the fixture and debris predicates | [fixture se data](world_sync_objects.md#fixture-se-data-se_mutate) |
| `sync/xrr_zone_state_sync.*` | `ZONE_STATE` on both sides | [anomaly zones](world_sync_objects.md#anomaly-zones) |
| `sync/xrr_host_row.*` | One row on the wire: read, create, read-in-place, the claim wrapper | [the claim](world_sync_objects.md#the-claim) |
| `sync/xrr_mirror_map.cpp` | `xrr_claim_host_id`, `xrr_adopt_host_id` | [the claim](world_sync_objects.md#the-claim) |
| `sync/xrr_entity_release.*` | Online-safe release, squatter eviction, the destroy-window checks, `host_owns` | [the claim](world_sync_objects.md#the-claim), [the online drain](world_sync_creatures.md#the-online-drain) |
| `sync/xrr_alife_send.cpp` | The creature online / offline / release hooks, `STATIC_RELEASED`, `xrr_peer_build_begin` | [host](world_sync_creatures.md#host), [releases](world_sync_objects.md#releases) |
| `sync/xrr_online_bulk.*` | The creature online entry (rows + tail) and the join bulk accumulator | [host](world_sync_creatures.md#host) |
| `mirror/xrr_mirror_spawn.cpp` | The peer's creature create / refresh and the online drain | [peer](world_sync_creatures.md#peer) |
| `sync/xrr_item_facts_*` | Item facts (move, remove, state) on both sides | [item facts](world_sync_objects.md#item-facts) |
| `sync/xrr_container_sync.*` | `CONTAINER_OPEN` / `CONTAINER_READY` | [boxes, corpses and traders](world_sync_objects.md#boxes-corpses-and-traders) |
| `sync/xrr_squad_rows.*` | Squad rows: the host's dirty set and flush, the peer's create, refresh, link and parked rows | [squads](world_sync_creatures.md#squads) |
| `sync/xrr_squad_sync.*` | `SQUAD_REGISTRY`: squad spots, beacons, task anchors | [squads](world_sync_creatures.md#squads) |
| `player/xrr_peer_proxy.cpp` | The join emit (`xrr_proxy_emit_join_sync_to`) | [host](world_sync_creatures.md#host) |

The engine seams are `alife_surge_manager.cpp` (the build), `alife_simulator_base2.cpp` (the creation
record point), `alife_switch_manager.cpp` (the creature edges), `alife_dynamic_object.cpp` (the peer's
online gates), `alife_online_offline_group.cpp` (the squad edges and the peer's squad gates) and
`alife_simulator_base.cpp` (the release hook).

## Debugging

- Logs anchor on `[xrRazom][rows]`, `[xrRazom][creation]` and `[xrRazom][idspace]` (claims, releases).
  Each guide ends with the lines that prove its paths ran.
- **Online and offline edges are hard to see in-game.** The a-life bubble is the union of every
  player's bubble, so an object goes offline only when every player is far from it. Use
  `xrr_goto <id>` (it puts the actor 2 m from an object) on both machines to force edges, and read the
  logs instead of trusting what is on screen.
- Dev console vars: `xrr_rows_codec` (0 = `rtc`, the default; 1 = `rtc9`) and `xrr_rows_drop_chunk`
  (skip one chunk of the next cut, to test the abort; it resets to −1 after one use). Both persist in
  `user.ltx`: a stale codec there changes every later cut, and a stale drop costs the next session's
  first cut.

## Decisions that stand

- **Host-authoritative, never a parallel simulation.** Peer mints would diverge in ids, in random rolls
  (`math.random` per smart terrain in GAMMA's radiation areas) and in writes after a create
  (`utils_stpk.set_anom_zone_data`).
- **A peer cannot rebuild the host's world from all.spawn and trust the ids.** An all.spawn build is not
  deterministic: `CSE_ALifeObject::spawn_supplies` rolls each `[spawn]` item with `randF(1.f) < p` at
  `p == 1`, and `randF` can return 1.0 ([alife-objects-ids.md](../engine/alife-objects-ids.md#create-spawn-register)),
  so about one build in 300 skips a child and shifts every later id by one; `[spawn_loadout]` picks vary the
  count too. A host save that carries a skip misaligns every session on it (a trader one id off, so the
  talk request hit a PDA). An intermediate design sent only the host's decisions (which statics exist, at
  which ids) for the peer to build from its own all.spawn; the cut sends the rows themselves. The `randF`
  engine fix stays declined: it changes solo behaviour, and a peer build no longer rolls.
- **A complete substitute, not an overlay or a recreate.** The peer builds no static from all.spawn
  (`xrr_peer_build_begin` keeps only creature spawn points). An overlay would send a little less for an
  aged world but keeps the build-alignment machinery whose premise, "both builds come out the same",
  failed.
- **Ids are right when an object registers, never renumbered after.** An a-life id is held by the registry
  key, parent links, the story and smart-terrain registries and the spawn registry's index. Rows register at
  the host's id (`PerformIDgen(id)` in pass 1).
- **Identity or nothing, no translation map.** An earlier model minted fresh peer ids and recorded host ↔
  local pairs; every per-domain send then needed a translation, and a fallback mint at a taken id became a
  permanent mapped object. Adoption makes the wire id the local id. Creatures adopt host ids too; recycling
  is guarded by the stream's order (above), not by a second key.
- **No partition of the id space; the host leases individual ids.** A mature save has allocated across the
  whole range: on two long campaigns every one of the 256 blocks held a live id and none was empty, so no
  range or band can be reserved for the peer. Details: [item_sync.md](item_sync.md#the-lease).
- **A peer does not load the host's save; it gets the host's registry, filtered on the host, so nothing
  arrives to be discarded.** A shipped save would carry what the peer has to strip: the host's actor and
  inventory, the `.scoc` (per-player Lua), the a-life registry chunk (info portions, relations, tasks and
  stats, which keep their own channels), every squad and creature (held only while the host has them
  online), and every player's m_data. Per-player Lua data would then arrive opt-out, instead of through the
  allowlist and the manifest. The cut leaves all of that out at the source: `filter_root` drops the actor,
  creatures, squads and debris, and the stream has no `.scoc`, no registry chunk and no m_data beyond each
  row's se sidecar. The short form is in [session_lifecycle.md](session_lifecycle.md#decisions-that-stand).
- **The seam is `new_game` plus rows, not the buffer load.** `CALifeStorageManager::load(buffer)` fails four
  ways: the stream has no actor, while every `on_register` dereferences `graph().level()`; an actor added
  mid-load is skipped by the `on_register` loop and its registry entry cleared; the spawn file must exist on
  disk and the registry chunk is mandatory; and `xrr_on_alife_ids_restored(…, true)` would read a stale
  `<name>.xrr_peers`.
- **The whole registry on every level, not a level-scoped cut.** Mods scan the registry globally and look
  up story ids across levels (`treasure_manager`'s caches, the `lc_*` cross-level tables), PDA stash spots
  sit on other levels, and id-keyed queues assume the object eventually exists. A partial registry is a new
  divergence class, and a per-level cut turns one join cost into a top-up at every transition.
- **No re-cut on a cross-level transition, and the transition is no repair channel.** The peer's own
  autosave already holds the host's registry with the host's flags. An object a peer loses to a failed
  delivery stays lost until the next cut (a rejoin or a host save load).
- **No host-side strip of off-level `client_data`.** The engine drops it on the peer at `on_register` by the
  same `keep_saved_data_anyway()` rule the host's own load applies; a host strip would save 13–20 KB and add
  a second rule.
- **No per-object pstor sidecar.** Statics have no persisted pstor in Anomaly:
  `CALifeStorageManager_before_save` (`alife_storage_manager.script`) copies `db.storage[id].pstor` only for
  actors, stalkers, monsters and traders. So `client_data` without pstor is exactly what the host's own load
  produces.
- **The peer world-init mutes stay.** A row-built peer still has fresh m_data, its own actor and no
  `.scoc`, so first-run mods still see a new game; their results already arrive as host rows, and running
  them again would duplicate content (`xrr_patch_peer_world_init.script`). Its three tables: `NOPS` for a
  module-global initializer (ZCP's `bar_medic_remove_stuff` and `darkscape_remove_physics_objects`, and
  Fair Fast Travel's `spawn_fast_travel_zones`, since the peer never loads its `zone_spawn_version`),
  `CALLBACKS` for a callback registered by value (GAMMA Snipers Remover's `actor_on_update` sweep among
  them †), and `SEEDS`, m_data first-run flags set at the actor's `on_game_load` for a check inside a
  local callback no NOPS row can reach (ZCP's `item_removal_done`). `TB_Remove_Bugged_Stashes` is not
  muted (an empty file in the G.A.M.M.A. profile).
- **Creatures follow the vanilla client rule,** holding an object only while the server has it online (see
  [the model](#the-model)).
- **`rtc` by default, never PPMd.** `rtc` (LZO1X-1) compresses a 6 MB cut in about 15 ms against about
  500 ms for `rtc9`, for about 17 % more bytes. xrCore's PPMd is the 32-bit variant and corrupts its own heap
  on x64.
- **The cut is checked up front, never paced.** An outbox cannot help: `WORLD_CREATE` and every
  send to one peer would overtake it, and no host tick runs during a DETACH load.
- **Mirror vanilla's emission fields, don't intercept the mods that read them.** One dirty check per host
  tick and one save-and-restore around the peer's `update()` cover every writer; a list of send hooks
  reopens the gap with the next mod that pokes `_delta`. Rejected: `WORLD_MDATA` (the managers write their
  m_data only in `save_state`, and `load_state` nils it), `TIME_SYNC` (C++-authored from engine hooks with
  no Lua; two senders for one message type), a new `EMISSION_SCHEDULE` slot (same domain, cadence and
  recipients as `EMISSION`), a peer-computed schedule (the next emission is a random draw the host already
  made). The peer's tick waits for a received schedule, so a schedule from its own save cannot latch a
  mod's stages first.

## Known gaps

- **An out-of-tick `end_surge` or psi `finish` on the peer** (`stop_surge` on a level change) writes the
  schedule anchor directly; the next join bulk re-seeds it.
- **Each install's own emission options** (`freq`, `emission_state`) still decide whether a peer runs the
  emission at all: `start` honours the peer's option.
