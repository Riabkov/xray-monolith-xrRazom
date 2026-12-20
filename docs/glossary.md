# Glossary

The in-house terms the guides in [`guides/`](guides/) use without defining, one short entry each, in
alphabetical order, each with a link to the section that explains it. The X-Ray engine terms the guides
assume are listed separately at the end. Code paths are relative to `src/xrGame/xrRazom/`.

## xrRazom terms

**†** — Marks a claim or status that has not been confirmed in-game. See
[conventions](README.md#conventions).

**Actor half / world half** — The two parts of a peer's action on the shared world: the actor half
(the acting player's own inventory, screen and sounds) runs on the requester, and the world half
(create, release or change a world object) runs only on the host. The result reaches every player
through ordinary sync. See [peer_world_actions.md](guides/peer_world_actions.md).

**Avatar (peer avatar, player dummy)** — The body that stands for another player on each machine: a
`CXrrPeerAvatar` (`CActorMP` → `CActor`, section `[xrr_avatar]`) that the engine's remote-actor path
animates, but that is never the local player. The host spawns one per peer at `CLIENT_READY`; a peer
holds one for the host and for every other peer. The code also calls it a *player dummy*
(`xrr_is_player_dummy`, `XrrPlayerDummyRegistry`) or a *peer proxy* (`player/xrr_peer_proxy.cpp`). See
[the model](guides/player_sync.md#the-model) and [the registry](guides/player_sync.md#the-registry).

**Boot hold, actor-state hold, load-screen hold** — The three holds of a peer's world entry. The boot
hold keeps the load going until `WORLD_CREATE` and the actor snapshot are in; the actor-state hold parks
actor-scoped messages (info portions, pstor, the task bulk, `JOIN_PRE_COMPLETE`) until the actor
binder's first update; the load-screen hold keeps the load image up until `JOIN_BULK_COMPLETE` has
landed and the mirror spawn queue has drained. See [one ordered stream](guides/session_lifecycle.md#one-ordered-stream)
and [the load-screen hold](guides/session_lifecycle.md#the-load-screen-hold).

**Claim, the** — `xrr_claim_host_id` (`sync/xrr_mirror_map.cpp`), which every site that materialises a
host object on a peer calls first. It evicts a stale local occupant, withdraws the id from the peer's
lease pool and adopts it, and answers Claimed, Wait or Refused; a refusal leaves the object absent,
never at a fresh id ("identity or nothing"). See [the claim](guides/world_sync_objects.md#the-claim).

**`CLIENT_READY`** — The peer's message to the host once its world is live. The host then marks the
peer ready and sends it the join bulk. See [a join, end to end](guides/world_sync_overview.md#a-join-end-to-end).

**Co-op hook, engine fix, engine feature** — The three kinds of engine edit, sorted by one test: is the
change correct with no co-op session? A co-op hook is not, and is gated on the engine-bridge
predicates; an engine fix (a defect) and an engine feature (an intended change) are, run ungated, and
each gets a row in [upstream-divergence.md](engine/upstream-divergence.md). See
[engine edits](../CONTRIBUTING.md#engine-edits).

**Config fingerprint** — A CRC over the merged `pSettings` (minus the per-install `[string_table]`),
plus the load-time script rewrites (`xrr_local_config_fingerprint`), sent in `HELLO`. A mismatch rejects
the join as a mod mismatch unless the host's `xrr_skip_mod_check` waives it; the per-file *config
manifest* beside it lets both sides log which files differ. See
[connect: the HELLO checks](guides/session_lifecycle.md#connect-the-hello-checks).

**`CONTAINER_OPEN` / `CONTAINER_READY`** — The peer's request to open a box, corpse or trader, and the
host's reply (flags, money, trade profile, never items) once it has prepared the container. The items
are already on the peer as rows and item facts. See
[boxes, corpses and traders](guides/world_sync_objects.md#boxes-corpses-and-traders).

**Creation row** — An object the host creates at run time, sent to every world-subscribed peer as rows
(`WORLD_FIXTURE` sub-action `DELTA`). The host records each new a-life entity at `register_object`
(`xrr_on_alife_object_added`) and drains the queue every frame and at every cut
(`xrr_creation_rows_host_tick`); the peer parks entries and applies them when its world is ready. See
[runtime creations: creation rows](guides/world_sync_objects.md#runtime-creations-creation-rows).

**Cut, the** — The host's whole non-creature a-life registry, sent as save rows whenever a peer builds
a world: a first join, a host save load, a same-level ChangeLevel. It leaves out the actor, creatures,
squads and break debris, is compressed whole and travels as `WORLD_ROWS` `BEGIN`, chunks and `END`
ahead of `WORLD_CREATE`; the peer registers it inside vanilla `new_game` at the host's ids. A
cross-level transition sends none. See [the cut](guides/world_sync_objects.md#the-cut) and
[when a cut is made](guides/world_sync_overview.md#a-join-end-to-end).

**Destroy window** — The frame or two after an offline or release in which the old client object still
sits in the object list; a spawn at the same id inside it is refused. The online drain and the claim wait
it out (`xrr_client_slots_clear`). See [the online drain](guides/world_sync_creatures.md#the-online-drain).

**`DETACH`** — The `LOAD_LEVEL` kind (`XRR_LOAD_SAVE_LOAD_DETACH`) the host sends each peer when it
loads a save. The peer drops its world and rejoins fresh: a new cut, gear rebuilt from PeerDb. See
[the host's save load](guides/session_lifecycle.md#the-hosts-save-load).

**Emote** — A full-body gesture the player picks from the gesture wheel, seen by everyone and played in
third person on the player's own screen. Players see it as "gesture"; the code says emote, because
*gesture* there covers every phased clip. See [emotes](guides/player_sync.md#emotes).

**Engine bridge** — the `bridge/xrr_bridge_<area>.h` headers, the only xrRazom headers engine files
include, bar two declaration-only boot headers in `x_ray.cpp` and the avatar class in
`object_factory_register.cpp`; `core/xrr_engine_bridge.h` includes them all for xrRazom's own files. It declares the free functions engine code calls
(`xrr_is_host_session()`, `xrr_peer_world()`, `xrr_is_npc_mirror()`, the `xrr_on_*` hooks …), each of which
returns at once without a peer session. See [the engine boundary](guides/code_architecture.md#the-engine-boundary).

**Fixture, `SE_MUTATE`** — A fixture is a parentless object that is not the actor, an avatar, an item, a
creature, a squad or break debris (`xrr_is_world_fixture_se`): all.spawn statics, helis, beds, placed
furniture. `SE_MUTATE` is the `WORLD_FIXTURE` sub-action that carries a change to a fixture's Lua data
(`m_data.se_object[id]`, written by `se_save_var`), flushed at most every 500 ms. See
[fixture se data](guides/world_sync_objects.md#fixture-se-data-se_mutate).

**GAMMA** — G.A.M.M.A., a mod pack of about 577 mods for Anomaly, installed through MO2. xrRazom
supports it with per-mod patches and structural fixes. See [gamma/README.md](gamma/README.md) and
[installing with MO2](guides/hosting_guide.md#with-mod-organizer-2-and-gamma).

**`HELLO`** — The first message a peer sends once its connection is up: protocol version,
message-table fingerprint, config fingerprint and per-file manifest, task-ltx crc, world fingerprint,
LAN id, nickname, mod version. The host checks each in order and closes the connection with a reason on
the first failure. It is row 0 of the message table. See
[connect: the HELLO checks](guides/session_lifecycle.md#connect-the-hello-checks).

**Host** — The machine that runs the only authoritative simulation: a listen server with its own
a-life, its own actor and one avatar per connected peer. It owns the world, the ids and the saves;
when it quits, the session ends (there is no host migration). See
[roles](guides/session_lifecycle.md#roles).

**Host actor wire id** — The stand-in id under which the host's actor travels to peers, because id 0
means each receiver's own actor. `host_actor_wire_id` (`player/xrr_peer_proxy.cpp`) mints it from the
host's reservation at the first join bulk. See [records, not rows](guides/world_sync_creatures.md#records-not-rows).

**Host-owned** — On a peer, an object the host's channels put there (`host_owns`,
`sync/xrr_entity_release.cpp`): anything parented to something other than the peer's actor, and a
parentless row-built non-item, world fixture, host creature or corpse, squad or avatar. The peer's own
Lua release of one is refused. See [rules every path follows](guides/world_sync_overview.md#rules-every-path-follows).

**Intent (`ITEM_INTENT`, use intent)** — A peer's request or report to the host. `ITEM_INTENT` carries
item ops by op byte: `ADD` / `REMOVE` / `MUTATE` report the peer's own inventory, and `TAKE`,
`TAKE_GROUND`, `DROP`, `PUT`, `BUY`, `SELL`, `GIVE` and the container ops ask the host to move host
items. A *use intent* (`WORLD_USE_INTENT`, sent by `xrr_use_intent.request{verb, …}`) names a verb whose
registered host handler runs the world half. See [peer actions on items](guides/item_sync.md#peer-actions-on-items)
and [use-intent verbs](guides/peer_world_actions.md#use-intent-verbs).

**Item fact** — A host message that keeps an item both sides already hold current: `ITEM_MOVE` (a
parent change), `ITEM_REMOVE` (a removal with its cause) and `ITEM_STATE` (a field mask and values).
Every holder class takes facts, a live NPC included. See [item facts](guides/world_sync_objects.md#item-facts).

**Join bulk** — What the host sends a peer at its `CLIENT_READY` (`handle_client_ready`): the id lease if
needed, join phase A, `JOIN_PRE_COMPLETE`, join phase B, every online creature and squad
(`ALIFE_ONLINE_BULK`), the joiner's avatar spawn, then `JOIN_BULK_COMPLETE`. See
[a join, end to end](guides/world_sync_overview.md#a-join-end-to-end) and
[host](guides/world_sync_creatures.md#host).

**Join-flow message** — A message whose row in the message table has `jf=1`: it may dispatch on a peer
before its world is live. Every other message is held until the world is live, then applied in order.
See [rules every path follows](guides/world_sync_overview.md#rules-every-path-follows) and
[networking.md](engine/networking.md#the-inbound-queue-and-the-dispatch-pumps).

**Join phase A / phase B** — The two halves of `XrrPlayerManager::sync_join_all`. Phase A carries the
tasks, the world m_data and the role markers; `JOIN_PRE_COMPLETE` closes it. Phase B carries difficulty,
time, weather, emission, stash spots, squads, map marks, the roster, interactables, zone states, player
items, vehicles and the rest of the join snapshots. See [a join, end to end](guides/world_sync_overview.md#a-join-end-to-end).

**`JOIN_PRE_COMPLETE` / `JOIN_BULK_COMPLETE`** — `JOIN_PRE_COMPLETE` ends join phase A; the peer holds it
with the actor-state messages, so it dispatches after the actor binder's first update, and its handler
marks the join complete. `JOIN_BULK_COMPLETE` closes the whole join bulk and is the peer's world-ready
signal; it releases the load-screen hold once the mirror spawn queue has drained. See
[one ordered stream](guides/session_lifecycle.md#one-ordered-stream).

**Lease** — A block of ids the host reserves for one peer (`LEASE_INITIAL`, 512), from which the peer
mints the items it creates in its own inventory. The first lease rides `WORLD_CREATE`; the peer asks for
a refill (`ID_LEASE_REFILL` → `ID_LEASE_GRANT`) when its pool falls to half. The few peer mints outside
the claim are listed in [peer mints outside the claim](guides/world_sync_objects.md#the-claim). See
[the lease](guides/item_sync.md#the-lease).

**Live-state refresh** — The host copies an online object's live state into its server entity before
writing its row, as `ClientSave` does before a save (`net_Save` → `se->load`, `refresh_for_row`), then
restores the entity, so a cut never changes the host. Without it a row would carry the stale server
entity: spawn pose, empty `client_data`. See [live-state refresh](guides/world_sync_objects.md#live-state-refresh).

**`LOAD_LEVEL`** — The host's message that moves a peer, kind `TRANSITION` or `DETACH`. The peer takes
one of three branches: a plain boot, a cross-level reload (a local ChangeLevel, no cut), or a fresh
rejoin (a new world from the cut). See [`LOAD_LEVEL` and its three branches](guides/session_lifecycle.md#load_level-and-its-three-branches).

**m_data manifest / world manifest** — Two lists of top-level m_data keys. The per-player manifest
(`manifest` in `xrr_peer_mdata.script`, extended with `xrr_peer_mdata.register`) names the keys that
belong to the player: the peer sweeps them to the host every 5 s, PeerDb stores them, and `WORLD_CREATE`
gives them back. The world manifest (`xrr_world_mdata.script`) names world registries peers read: the
host rotates one key every 5 s as `WORLD_MDATA`, and a peer replaces its copy wholesale. See
[the peer's m_data](guides/session_lifecycle.md#the-peers-m_data),
[§5.2](guides/modding_guide.md#52-mod-data-in-m_data-add-it-to-the-manifest) and
[§5.6](guides/modding_guide.md#56-world-registries-in-m_data-the-world-manifest).

**m_data rider, the prime** — An item's declared m_data keys (`m_data.<key>[item_id]`, declared in
`xrr_item_mdata.script`), which ride in the item's se blob under the reserved key `"m_data"`. The prime
fires the mods' `save_state` into a scratch table from `actor_on_update` and adopts only the declared
keys, so captures read current values. See
[Lua item data: se data and m_data riders](guides/item_sync.md#lua-item-data-se-data-and-m_data-riders).

**Message table (`XrrMsgType`)** — `net/xrr_msg_table.h`, one `XRR_MSG(name, jf, dir, reach, scope,
short_name)` row per message slot; `dir` is `UP` (peer → host), `DOWN` (host → peer) or `ANY`, `reach`
is the *reach* of a host fan-out, and `scope` is `WORLD` for a type whose copy queued on a peer survives
that peer's cross-level `LOAD_LEVEL` drop, `LEVEL` otherwise. The `XrrMsgType` enum, the RPC-stats
names, the join-flow set and the direction, reach and scope tables are expanded from it; rows carry no
wire value, the compiler numbers them in row order, and a hash of the row names, join-flow flags,
directions, reaches and scopes, in order, goes into `HELLO` (`xrr_msg_table_hash`). See [the message table](guides/code_architecture.md#the-message-table) and
[adding a message](guides/code_architecture.md#adding-a-message).

**Mirror (mirror NPC)** — On a peer, the local copy of a host creature: every `CCustomMonster` and
`CAI_Crow`, alive or dead. It is drawn and animated from the host's stream, and its own AI does not run.
See [world_sync_creatures.md](guides/world_sync_creatures.md) and
[what keeps a mirror passive](guides/world_sync_creatures.md#what-keeps-a-mirror-passive).

**MirrorRegistry** — The peer-side holder of the mirror spawn and setup queues and the per-mirror state
(weapon binding, torch, script animation, goodwill, input edges), keyed by id (`mirror/xrr_mirror_registry.*`).
It keeps no list of mirrors: "is this a mirror?" is answered by the peer-world flag and the class. See
[MirrorRegistry](guides/world_sync_creatures.md#mirrorregistry).

**MO2** — Mod Organizer 2, the mod manager GAMMA runs under; it overlays its mods through a virtual file
system. xrRazom's gamedata installs as an MO2 mod, while the engine files go into the real game folder.
See [installing with MO2](guides/hosting_guide.md#with-mod-organizer-2-and-gamma).

**Modded Exes** — The community engine build for Anomaly 1.5.3 (`themrdemonized/xray-monolith`) that
xrRazom is built on; repo-root `gamedata/` is its companion script and config side. See
[README-modded-exes.md](../README-modded-exes.md) and
[the companion gamedata](engine/lua-script-env.md#the-companion-gamedata).

**Netid** — A machine's `u64` identity in a session: its Steam ID in Steam mode, its persistent LAN id in
the standalone GNS mode. It crosses into Lua as a decimal string, never a number, and the host takes a
sender's netid from the connection, never from a payload. See
[`u64` across the Lua boundary](guides/code_architecture.md#u64-across-the-lua-boundary).

**NPC stream (`ALIFE_NPC_STATE_BULK`)** — The host's per-tick (16 ms), unreliable delta of every
relevant NPC's pose, movement, aim and flags (`AiStateMask` bits), one packet of at most 1100 bytes per
peer, sent more often for what that peer can see. Discrete edges (planner, weapon change, weapon
state, invulnerability, control-com) go reliably in `NPC_EDGE_BATCH`. See [the NPC stream](guides/npc_mirror_sync.md#the-npc-stream).

**Online drain** — The peer's per-tick pass that switches queued mirrors online
(`drain_pending_mirror_spawns`): outside precache frames, at most 4 per tick, each only once its destroy
window is clear, then pinned so only the host's edge takes it offline. See
[the online drain](guides/world_sync_creatures.md#the-online-drain).

**Online edge / offline edge** — The host's a-life switch of a creature online (`add_online`) or
offline (`remove_online`). The online edge sends the creature's rows (`ALIFE_ENTITY_ONLINE`) and the
peer creates or refreshes its record; the offline edge (`ENTITY_OFFLINE`) switches the mirror offline
and keeps the record, frozen. Objects outside the rows (`ITEM_SPAWN`, `WORLD_OBJECT_SPAWN`) are also
announced at the host's online edge. See [the edges](guides/world_sync_creatures.md#the-edges).

**Peer** — A machine that joins a host's session. It runs a full single-player a-life of its own,
filled with the host's world at the host's ids, and makes no saves of its own. See
[roles](guides/session_lifecycle.md#roles) and [the model](guides/world_sync_overview.md#the-model).

**Peer chain window** — A scoped flag (`XrrNet():SetPeerChainWindow`) around a peer's click in a
workshop, cooking or repair dialog, so the same Lua chain runs on the peer as on the host: item creates
pass the create gate, a host-owned release is forwarded to the host, and a write to a container-held
item is forwarded as `CONTAINER_MUTATE`. See
[container-held writes: the chain window](guides/item_sync.md#container-held-writes-the-chain-window).

**Peer vars** — A small per-player string key→value store (`XrrPlayers():SetPeerVar` / `GetPeerVar`)
kept in the player's PeerDb record and handed back on every rejoin, for state a mod keeps only in
module-local variables; the host reads and writes any player's by nickname (`SetPeerVarOf`). See
[§5.3](guides/modding_guide.md#53-peer-vars-the-explicit-per-player-store) and
[peer vars](guides/lua_api.md#peer-vars--persistent-per-peer-keyvalue-store).

**Peer world (`xrr_peer_world()`)** — The flag that says "this machine's world is a peer's": set from
`xrr_on_alife_load` on a peer, cleared only once the level's objects are destroyed, so it outlives the
session by that window. Inside a creature-class method it alone means "this creature is the host's".
See [MirrorRegistry](guides/world_sync_creatures.md#mirrorregistry).

**PeerDb, the sidecar** — `XrrPeerDb` (`player/xrr_peer_db.*`), the host's record of every peer, keyed
by lowercased nickname: faction, money, position, vitals, inventory with ids, equipment, relations,
statistics, pstor, m_data keys and peer vars. A peer has no save, so this record is its player's only
memory; it reaches disk at each host save as the *sidecar* file `<save>.xrr_peers`. See
[the player's record](guides/player_sync.md#the-players-record) and [saves](guides/session_lifecycle.md#saves).

**pstor** — The actor's script storage (`save_var(db.actor, …)`). In a session each key is either the
host's (an allowlist of task, `_target_id`, story and faction keys, sent to peers at join and with task
updates) or the player's (every other key, reported to the host every 5 s and stored in PeerDb); both
directions ride `PEER_PSTOR`. See [actor pstor and m_data](guides/session_lifecycle.md#actor-pstor-and-m_data).

**Reach** — The tier a host fan-out goes to (`XrrReach`), declared per message by the table's `reach`
column: `Ready` (peers past `CLIENT_READY`), `World` (also peers that hold a row-built world but are not
ready, called *world-subscribed* from the moment their cut was sent), `Connected` (every connection: the
join flow, and chat, tags and gear changes, which a loading peer applies at its first live frame) and `None` (a type the host never fans out). A fact goes only to a peer that can hold its
object. See [rules every path follows](guides/world_sync_overview.md#rules-every-path-follows)
and [the sends](guides/code_architecture.md#the-sends).

**Record** — The a-life entity a peer holds at a host id, built from the host's row; a row is the bytes,
the record what the peer registers from them. *Records, not rows* (`XRR_ONLINE_RECORD`, kind 0) are the
hand-built entries for avatars, crows, psy-dog phantoms and the host actor, which carry a section, pose
and a few fields instead of rows. "PeerDb record" means a player's PeerDb entry. See
[the model](guides/world_sync_overview.md#the-model) and [records, not rows](guides/world_sync_creatures.md#records-not-rows).

**Refresh in place** — On a peer, a new row for a creature whose record it kept offline is read onto that
record instead of tearing it down and registering it again; its inventory is reconciled by id
(`refresh_from_rows`). See [peer](guides/world_sync_creatures.md#peer).

**Remote-authored** — An object whose state another machine authors: an avatar or a live npc mirror
(`xrr_is_remote_authored`; the `_or_corpse` forms include dead mirrors). Engine sites ask it so that a
replayed shot, throw or condition loss never acts twice. See
[MirrorRegistry](guides/world_sync_creatures.md#mirrorregistry).

**Row (world row, save row)** — One object in the format `CALifeObjectRegistry::save` writes: `u16 len +
Spawn_Write(TRUE)` and `u16 len + UPDATE_Write`, children after their parent. The name treats the host's
a-life registry as a table keyed by object id: the cut copies the table, a creation row inserts, a
release deletes, an `SE_MUTATE` updates one row's Lua data. The cut, creation rows,
creature online entries (kind 1, with a tail of live state) and squad rows (kind 2) all carry rows. See
[rules every path follows](guides/world_sync_overview.md#rules-every-path-follows).

**Script event** — A named mod event (`SCRIPT_EVENT`, sent with `xrr_script_event.send(name, target,
args)`) to one player, the host, or every other player, for a purely local effect on the receiving
machine: a message, a sound, a HUD cue. It carries no state; the host stamps the sender. See
[§7](guides/modding_guide.md#7-telling-another-players-machine-to-do-something-xrr_script_event).

**se blob, se_object sidecar** — An object's Lua data carried beside its row: the `m_data.se_object[id]`
table that `se_save_var` writes, plus an item's declared m_data riders. In the cut it travels as a
sidecar section after the rows. See [the stream](guides/world_sync_objects.md#the-stream) and
[Lua item data](guides/item_sync.md#lua-item-data-se-data-and-m_data-riders).

**Session** — A host plus its connected peers. `is_session_active()` is true on a host, and on a peer
while it is connected; in Lua `XrrSessionActive` says the same, `XrrHosting` is the host's predicate
and `XrrPeering` the peer's (true until the peer's world unloads, past a lost link), and none is
true in solo play. See [roles](guides/session_lifecycle.md#roles).

**Sim bubble, scope tier** — The host extends each of its distance throttles (a-life switching, AI think
rate, per-frame updates, bone computation) from its own actor or camera to the nearest player, so NPCs
near a peer run as finely as near the host. The scope tier sends NPCs in a scoped peer's sightline at
20 Hz or more. See [the sim bubble and the scope tier](guides/npc_mirror_sync.md#the-sim-bubble-and-the-scope-tier).

**Squad row** — A squad sent like a creature (`XRR_ONLINE_SQUAD`, kind 2): a peer holds a squad whenever
it holds at least one of its members, as a pinned record at the host's id. See
[squads](guides/world_sync_creatures.md#squads).

**Task shadow** — A peer-local, permanently offline record of a task target (of any class: a creature,
an item, a box, a zone), created by `xrr_create_task_shadow` as an anchor for the task's markers. Shadows
are the only creatures a peer mints, and the one set MirrorRegistry keeps. See [MirrorRegistry](guides/world_sync_creatures.md#mirrorregistry).

**`WORLD_CREATE`** — The message that follows the cut on every boot: the first id lease, the host's
clock and time factor, the host's new-game modes, and the peer's own record (faction, health, m_data
blob, gear bundle from PeerDb). Seeing it means the cut has arrived. See
[one ordered stream](guides/session_lifecycle.md#one-ordered-stream).

**`XrrItemSnapshot`** — The one description of an item's state (`sync/xrr_item_snapshot.h`): condition,
ammo, uses, addons, upgrades, se blob and more. Every channel that hands over a whole item uses it, and
its fields map to the `InvFieldMask` bits of a delta. See [the snapshot](guides/item_sync.md#the-snapshot).

## X-Ray engine terms

**A-life** — The engine's simulation of every entity on every level (`CALifeSimulator`), a registry of server entities the savegame stores ([alife-objects-ids.md](engine/alife-objects-ids.md)).

**all.spawn** — The spawn file a new game builds its initial entities from ([create, spawn, register](engine/alife-objects-ids.md#create-spawn-register)).

**Binder** — The Lua object attached to a client object that runs its script update, save and load, e.g. the actor's in `bind_stalker.script` ([callbacks and registries](engine/lua-script-env.md#callbacks-and-registries)).

**`client_data`** — Binder and logic state kept in a server entity, cleared on many paths unless `keep_saved_data_anyway()` ([online and offline](engine/alife-objects-ids.md#online-and-offline)).

**`db.actor`** — Vanilla Lua's reference to the local player's actor; an avatar is never `db.actor` ([a CActor is not the player](guides/player_sync.md#a-cactor-is-not-the-player)).

**`flCanSave`** — The server-entity flag the save walk tests; off on a root, it drops the whole subtree from a save ([saving](engine/alife-objects-ids.md#saving)).

**Level changer** — A restrictor (`CLevelChanger`) that changes the level when an actor touches it ([level transitions and time](engine/vanilla-game-logic.md#level-transitions-and-time)).

**luabind** — The C++ ↔ Lua binding library; shipping builds skip its type checks, and it carries a `u64` as a double ([luabind binding rules](engine/lua-script-env.md#luabind-binding-rules)).

**m_data** — The Lua save table (`alife_storage_manager.get_state()`) mods fill in `save_state` and read in `load_state` ([actor pstor and m_data](guides/session_lifecycle.md#actor-pstor-and-m_data)).

**Online / offline switching** — A-life gives an entity a client object when an actor comes near and removes it when none is ([online and offline](engine/alife-objects-ids.md#online-and-offline)).

**Precache** — The frames after a level load (`Device.dwPrecacheFrame > 0`); an object created in them is never drawn ([online and offline](engine/alife-objects-ids.md#online-and-offline)).

**Server entity (CSE, se object) and client object** — An entity's a-life record (`CSE_*`), online or not, versus its `CGameObject`, which exists only while online; not the Lua table `m_data.se_object[id]` ([ids](engine/alife-objects-ids.md#ids)).

**Smart terrain** — A place (`se_smart_terrain`) that gives NPCs jobs and respawns squads; on a peer it keeps only its geometry ([what keeps a mirror passive](guides/world_sync_creatures.md#what-keeps-a-mirror-passive)).

**`Spawn_Write` / `UPDATE_Write`** — A server entity's spawn-packet and update-packet serializers; a save stores each entity as both ([rules every path follows](guides/world_sync_overview.md#rules-every-path-follows)).

**Squad** — An a-life group of creatures (`CSE_ALifeOnlineOfflineGroup`) that switches online and offline with its members ([the engine facts squads rest on](engine/alife-objects-ids.md#the-engine-facts-squads-rest-on)).

**Story id** — A unique name for a story object, registered in Lua's `story_objects`, which refuses a second claim ([create, spawn, register](engine/alife-objects-ids.md#create-spawn-register)).
