# World sync: objects

How everything that is not a creature reaches a peer: statics, items, boxes and traders, world
objects, anomalies, restrictors, helis, stashes and beds. Read
[world_sync_overview.md](world_sync_overview.md) first. It has the model, the rules shared with
creatures, the join sequence and the design decisions. Paths are relative to `src/xrGame/xrRazom/`
unless stated otherwise.

**In short:** at every world build the peer gets the host's whole non-creature registry, as save
rows (**the cut**). After that, each object the host creates arrives as a **creation row**, each
change to a fixture's Lua data as an **`SE_MUTATE`**, and each release as a **release message**. In
between, the peer's own a-life brings these objects online and offline by its own distance, exactly as
a single-player game does with its own save. **Item facts** (move, remove, state) keep held items
current, and **`CONTAINER_OPEN` / `CONTAINER_READY`** tells the host to prepare a box, a corpse or a
trader before the peer looks inside.

## The cut

### What goes in

`build_cut` (`sync/xrr_world_rows.cpp`) walks `alife->objects()` the way `CALifeObjectRegistry::save`
does: parentless roots, then each root's children recursively, skipping a child that
`!can_save()`. Three rules differ from a save:

- **Roots that are filtered out** (`filter_root`): the actor (id 0), every creature (avatars too),
  every squad, and break debris. Creatures and squads are covered in the creatures guide. Debris is a
  `CSE_PHSkeleton` whose `source_id` is set (`xrr_is_break_spawn_debris`, `sync/xrr_world_seed.cpp`):
  `CPHDestroyable::GenSpawnReplace` and physics splits set it, and the host's next save clears it
  (`CSE_PHSkeleton::load`, run by `ClientSave`). Debris has its own channel (see
  [outside the rows](#outside-the-rows)).
- **Unsaved zones are kept.** Mods spawn anomaly zones with `flCanSave` off, and a peer still needs
  them. Their flag rides in the row, so the peer's save matches the host's.
- **Redundant roots are skipped,** as the save walk does.

`xrr_world_rows_skips_root` exposes the filter, and `xrr_rows_carry_root` exposes the whole rule
(parentless, not filtered, not redundant, saveable or a zone). The creation drain applies the same
tests (the filter, then its own `redundant()` and `can_save()` checks), and the item and world-object
channels announce only the complement of `xrr_rows_carry_root`. So the peer holds the same set however
an object reached it.

A mod seeder that runs on the peer (a `treasure_manager` registry scan, an `lc_*` `get_story_se_item`)
finds the host's objects already registered at the host's ids, with the host's story ids.

### Live-state refresh

An online object's CSE does not hold its live state. Connect spawn clears its `client_data`,
`RestoreNetState` clears a physics shell's saved bones, and single-player `net_Export` never updates
an item's pose. A save fixes this with `ClientSave`. The cut does the same per object, in
`refresh_for_row`:

1. Gate: the CSE is online, `net_Find(id)` is live and not being destroyed, and
   `net_SaveRelevant()`.
2. Snapshot every field that `se->load` overwrites (`LoadTouched`): `client_data` and the pose, plus
   `_flags`, saved bones and `source_id` on a `CSE_PHSkeleton`, plus doors, wheels and health on a car.
3. `go->net_Save(pkt)`, then `se->load(pkt)`. If `r_tell != w_tell`, restore and write the old row.
4. A parentless item also takes its pose from the live object.
5. `Spawn_Write`, then restore the snapshot. **The host's own entity is never changed by a cut.**

Saveability is decided after the live-state refresh, as the save walk decides it after `ClientSave`. An object
whose refreshed flags fail `can_save()` is skipped with its subtree. That is an object just destroyed
or exploded, which has turned `flNotSave` on.

A Lua error in a binder `save` during the refresh is fatal in Release, the same exposure as any save.
There is deliberately no guard.

A DETACH cut needs no refresh: every row is offline, since the registry is the save just loaded. Its
item m_data riders come from that save too: `xrr_capture_item_se_blob(id, /*for_cut*/ true)` calls Lua
`xrr_item_mdata_capture(id, for_cut)` (`xrRazom/gamedata/scripts/xrr_item_mdata.script`), which reads
`alife_storage_manager.get_state()` while the tables are not yet primed.

### The stream

One byte stream per cut, compressed whole:

```
u32 n_rows, n_rows × (u16 len + Spawn_Write(TRUE), u16 len + UPDATE_Write)   — parent first
u32 n_se,   n_se   × (u16 id, se blob field)                                 — the se_object sidecar
u32 n_flag, n_flag × (u16 id, u8 flags [+ scope section])                    — rows with flags or a scope section
```

The rows are vanilla's save rows (read by `CALifeObjectRegistry::get_object`), which have no room for
client-only state or a scope section, so a row's flags (`XRR_ROW_*`, [wire](#wire)) ride the third
section, written by `xrr_host_row_write_flags` as a row's tail is. Creature subtrees are filtered out of
the cut, so in practice it carries `XRR_ROW_FIXED`, `XRR_ROW_MODES` and `XRR_ROW_SCOPE`. The peer's
build queues each kept id's flags and section (`xrr_peer_build_rows` → `xrr_queue_row_flags`); the record
keeps the host's index until the weapon is live and the section is resolved in its own `m_scopes`
([item_sync.md](item_sync.md#modular-scopes)). The framing check (`walk_stream`) reads the same tail †.

The sidecar is `m_data.se_object[id]` for every written row that has one (all.spawn statics included),
plus an item's declared m_data riders (`xrr_capture_item_se_blob`).

**Transport** (`xrr_world_rows_send`), on `WORLD_ROWS`, by leading `u16` sentinel:
- `BEGIN` (`0xFFFF`): the codec byte, and whether `rtc9`'s dictionary (`$game_config$\mp\lzo-dict.bin`,
  outside the config fingerprint) is present. The peer fails an `rtc9` cut when the two machines
  disagree on it.
- `CHUNK` (`0xFFFC`): `u16` index + 64 KB of packed bytes.
- `END` (`0xFFFB`): chunk count, packed length and crc, raw length and crc.

The codec is `rtc` (LZO1X-1, the save's codec) by default. A typical aged GAMMA cut is 25–30k rows,
about 6 MB raw and 1.3–1.5 MB packed. The send rate floats between 256 KiB/s and 4 MiB/s
(`XRR_NET_SEND_RATE_MIN` / `_MAX`, `net/xrr_net_sockets.h`, applied as GNS's `SendRateMin` / `SendRateMax`); GNS's estimator picks it, and a cut has been measured
at about 0.8 s when it reached the maximum. The cut logs the live rate and both settings
(`log_send_rate`).

**The cut is checked before anything is sent.** If pending + packed + 256 KB would overflow the
16 MiB send buffer (a cap, not an allocation), the cut is not sent: GNS drops an overflowing send
silently. Any failed send closes the connection with a reason, because the peer cannot build a world
from a partial cut.

**Two cuts in one frame** (a DETACH flush, or a same-level ChangeLevel with several peers) reuse the
first one inside an `XrrWorldRowsBatch`. Outside a batch, every cut is rebuilt.

**Pending creations are drained first** (`xrr_creation_rows_host_tick` at the top of the send), so
peers that already hold a world get them as rows, and the joiner gets them in its cut.

## The peer build

### The await step

Before `net_start1`, on the loading screen, `XrrRpcDispatcher::take_boot_cut` removes every
`WORLD_ROWS` message ahead of the first `WORLD_CREATE`, `LOAD_LEVEL` or `SESSION_RESET` from the
inbound queue and feeds it to the assembler (`xrr::worldrows::peer_handle`). That is pure C++: no
Lua runs. The assembler checks the packed crc before decompressing (the LZO decoders are the
unchecked variants), then the raw crc, then walks the whole stream framing. It accepts at most 4096
chunks and 256 MB raw (`XRR_ROWS_MAX_CHUNKS`, `XRR_ROWS_MAX_RAW`); a duplicate chunk fails the cut.

`BEGIN` also drops what was queued against the world it replaces: `peer_begin` calls
`xrr::worldseed::peer_drop_pending`, which drops parked creation rows, pending se blobs and pending
fixture mutations.

A building boot whose `WORLD_CREATE` arrives without a verified cut **aborts to the menu** with a
reason; so does a malformed `WORLD_CREATE` head (`xrr_await_world_cut` → `boot_abort_no_cut`). The peer
has no all.spawn build to fall back on. A `WORLD_ROWS` that arrives behind a held `LOAD_LEVEL` is
deferred with it, so a newer boot never resets the current boot's assembler. When a newer `LOAD_LEVEL`
is held or queued ahead of `WORLD_CREATE`, a building boot aborts (`boot_abort_superseded`,
`net/xrr_net_level_change.cpp`): it requeues that `LOAD_LEVEL` and what followed it, and the menu's
join pump starts the newer boot. A ChangeLevel reload, which builds nothing, proceeds.

### Inside `new_game`

Vanilla `CALifeUpdateManager::new_game` runs unchanged. Bridge calls around vanilla's
`spawn_new_spawns` in `CALifeSurgeManager::spawn_new_objects` (`alife_surge_manager.cpp`) change what
it builds; `xrr_peer_build_end` runs step 3, then closes the window:

1. **`xrr_peer_build_begin`** (`sync/xrr_alife_send.cpp`) keeps only the creature spawn points, which on
   a fresh world means the actor. It prepares the lease (`peer_prepare_world_ids`). It moves the a-life
   clock forward to the host's, because rows carry host-timeline `CTime` fields: `host_ms − local`
   when positive, in `u32` steps through `CALifeTimeManager::change_game_time`. It cannot use
   `xrr_apply_clock_delta_ms`, since `game_sv_Single::alife()` is still null inside `new_game`.
2. **`spawn_new_spawns`** (vanilla) creates the peer's actor at id 0 through vanilla `create()`. The level
   registry exists from then on, and every later `on_register` needs it.
3. **`xrr_peer_build_rows`** registers the rows, using the middle of `CALifeStorageManager::load`:
   - **Pass 1, stream order:** `CALifeObjectRegistry::get_object`. Then drop the row, with its
     subtree, if its section is unknown, its parent was dropped, its id is taken, or its story id is
     already held. An orphan child would be a null dereference: the parent lookups in
     `register_object` and `on_register` are only `VERIFY`-guarded, which is a no-op in Release. A
     duplicate story id asserts in the story registry; one reaches the peer when the host runs with
     `duplicate_story_id_crash 0` (a `user.ltx` console var outside the config fingerprint). Otherwise
     `PerformIDgen(id)` and `objects().add`.
   - **Pass 2, by id:** `register_object(obj, false)` for every kept row.
   - **The sidecar:** `se_object` keys are written now, before `new_game`'s `on_register` loop reads
     them. An item's m_data rider is deferred to the world (`xrr::worldseed::defer_blob`, flushed once
     `xrr_se_data_ready()`), so that mod `apply` hooks do not run inside the a-life constructor.

`objects().load` itself cannot be used: it clears the registry and would drop the actor. Why the buffer
load cannot be used either is in the overview's [decisions](world_sync_overview.md#decisions-that-stand).

New_game's own `on_register` loop then runs, actor first, as on a save load. The engine itself drops
`client_data` for objects off the actor's level, by vanilla's `keep_saved_data_anyway()` rule, so the
host does not filter it.

**No `[spawn]` supplies during the build.** `xrr_peer_world_build_active()` is true from the end of
`xrr_peer_build_begin` (only in a peer session with a verified cut, `xrr::worldrows::peer_rows_ok()`)
until `xrr_peer_build_end`. While it is, `CSE_ALifeObject::spawn_supplies` (`alife_object.cpp`) and
`CSE_ALifeTrader::spawn_supplies` (`alife_trader.cpp`) return: the rows carry the contents, and a roll
would only add items the host does not have. The second guard also covers the trader's `device_pda`,
which `CSE_ALifeTraderAbstract::spawn_supplies` creates with a direct `spawn_item`. The actor reaches the
abstract through `CSE_ALifeCreatureActor::spawn_supplies`, not the trader, so its PDA is the one child a
peer build still creates, from the lease. Separately, `CSE_ALifeHumanAbstract::spawn_supplies`
(`alife_human_abstract.cpp`) returns for every stalker in a peer session, build or not.

The build keeps two peer-side sets:
- **`s_row_owned`**: parentless non-items the build (or a later creation row) registered. They count
  as host-owned (`xrr_world_rows_peer_owns`), so a peer script cannot release a host static. The set
  is section-fingerprinted, because ids recycle.
- **`s_row_data_kept`**: ground items on the actor's level that came with `client_data`. A failed
  switch-online clears `client_data` twice (`on_failed_switch_online`, then
  `CALifeSwitchManager::try_switch_online`; † both check the set), and the peer's first switch pass
  runs right after the build. Without this set, an eatable far from the peer would come up with full
  uses. A row that arrives without `client_data` (an item offline at the host's save) is covered by
  the `item_remaining_uses` rider instead ([item_sync.md](item_sync.md)).
  The set lasts until the next boot, a move of that item, or a newer ammo fact for it as a launcher
  weapon ([item_sync.md](item_sync.md#ammo-and-the-grenade-launcher)).

**Peer Lua creates are gated.** The `alife():create` family in `alife_simulator_script.cpp` asks
`xrr_client_alife_create_blocked` (`sync/xrr_entity_release.cpp`), which is armed by the peer
session itself (`xrr_peer()`), from the moment the link exists, so it covers the whole boot of a
peer world, `on_game_start` included †. A join asked for while a world is loaded only opens a trial
link no predicate reads, and becomes the session at the menu once that world is gone
([the join trial](session_lifecycle.md#the-main-menu), `start_join_trial`, `net/xrr_net_manager.cpp`),
and a world started while a join is in
flight ends that session before it builds (`xrr_await_world_cut`), so no peer session sits over a
solo world †.
On a peer it returns nil except for a create parented to the peer's own actor (`id_parent == 0`)
and inside the peer-chain window ([item_sync.md](item_sync.md#container-held-writes-the-chain-window)).
It logs three blocked creates a frame by name, then a count. After the link drops or the session
ends, the old peer world is ungated until it is torn down. `XrrNet():SetClientCreateGate` is a
deprecated no-op ([lua_api.md](lua_api.md)).

## Runtime creations: creation rows

### Host

- **Record point.** `CALifeSimulatorBase::register_object(…, add_object = true)`
  (`alife_simulator_base2.cpp`) calls `xrr_on_alife_object_added`. Every new a-life entity passes this
  exactly once: `spawn_item`, all three `create` overloads, `Process_spawn`, spawn-id creates. A load
  registers with `add_object = false`, so it never trips it. The hook records only `{id, section}`,
  because every mint site finishes the entity after this point. **There is no level test:** an object
  created on another level reaches every world-subscribed peer and waits there offline, as the model
  requires.
- **Drain** (`xrr_creation_rows_host_tick`). It runs first in the host's per-frame polls, and at every
  cut. It clears its queue outright when no peer can take it (no session, no peers, no level, no
  world-reachable peer): such a peer gets the objects in its later cut. For each recorded id, it climbs
  to the top of what was created in the same pass, so a box and its contents go as one entry. Then it
  skips (`skip_reason`):

  | Skip | Why |
  |---|---|
  | creatures, squads | the creature online edge carries them |
  | items whose root is the actor or an avatar | player inventories ride `ITEM_SPAWN` |
  | items whose root is an offline creature | that creature's next online edge carries them |
  | roots the cut filters, redundant roots | another channel, or nothing, carries them |
  | a top whose parent chain breaks (`parent gone`) | it has nowhere to land |
  | an unsaved top or root, except a zone or a creature root | the cut never gave a peer that root, so its contents have nowhere to land |
  | withheld sections (`xrr_item_withheld_from_peers`: transient anywhere, or cform-less on the ground) | nothing to show |
  | a spawn already announced elsewhere (`xrr_world_item_route`) | its own channel carried it |

  A peer's own drop is not skipped: `xrr_world_item_route` pops the dropping peer's connection from the
  suppression ledger, and the entry goes to every other peer alone (`send_single`).
- **Write** (`xrr_write_creation_rows`): the top and its subtree by the cut's rule, each live one
  refreshed first. A condition, an ammo count or a freeze set after the mint therefore rides the row.
  Each row's client-flags byte is read off the live client object (`xrr_creation_row_flags`,
  `sync/xrr_item_facts_host.cpp`), which a fresh creation usually does not have yet. So a pin or a torch
  set later travels as `ITEM_STATE` into the same peer queue (see [item facts](#item-facts)).
- **Send:** at most 128 roots per tick, in batches of up to 128 KB. An entry over 480 KB is logged and
  not sent: one over GNS's 512 KB message limit would close the connection. A peer between connect and
  its cut gets these objects in its cut.

The creature online edge also drops its own subtree from the queue
(`xrr_creation_rows_forget_subtree`), so a creature created and onlined in one Lua call is not sent
twice.

### Wire

`WORLD_FIXTURE`, sub-action `XRR_FIXTURE_DELTA`: `u16 n_entries`, then each entry is `u16 n_rows`,
the rows. A row (`xrr_host_row_read`, the same entry as creature and squad rows) is `u16 id`, the two packets,
the se blob field and one `u8` of flags (`xrr_host_row_write_flags` / `xrr_host_row_read_flags`,
`sync/xrr_host_row.cpp`):
- `XRR_ROW_FIXED`: a ground item with every physics element `Fix()`-ed (a mod pin);
- `XRR_ROW_ATTACHED`: a stalker's bone-attached prop (a head torch);
- `XRR_ROW_MODES`: a live weapon off its default fire mode or in grenade mode; the modes themselves
  are the row's record fields ([item_sync.md](item_sync.md#fire-mode-and-launcher-mode));
- `XRR_ROW_SCOPE`: wire only. The record's scope index names a section, and the section
  (`xrr_write_scope_section`, a u8 length then the bytes) follows the byte; the record carries the
  index. The reader strips the bit and keeps the section on the row (`XrrHostRow::scope_section`);
  `xrr_queue_row_flags` hands it to `xrr_queue_scope_section` where the row is registered, and it is
  resolved against the weapon's own scope list in its `net_Spawn`, or at once when it is already live
  ([item_sync.md](item_sync.md#modular-scopes)) †. Set by the writer for every row
  kind, the creature root and the a-life online edge's unrefreshed children included; a row for
  anything else costs nothing more.

### Peer

`xrr::creationrows` (`sync/xrr_creation_rows.cpp`). Entries are parked in arrival order and applied
from `peer_tick`, only while the world is ready (an a-life, a level, no precache frame).

| The row's situation | What the peer does |
|---|---|
| Same id and same section already held | **Never overwritten**: the copy may be the peer's own newer prediction. A fixture's se blob still lands. Missing children are claimed, then registered, under an offline held root †. A parent mismatch is logged |
| Parent not held | Waits while the parent's own entry is still parked, otherwise dropped. Nothing is lost: in the creature model, an absent parent is a creature the peer does not hold |
| Parent online on the peer | Vanilla's spawn into an online parent: every row is claimed first (`spawns_online`), then each is spawned with one `Process_spawn` packet. Never registered first and onlined later: if the parent went offline in between, the engine asserts on the unknown child. A child whose own parent was refused or skipped is not spawned, logged `child row … not spawned` |
| Otherwise | Claim the root's id (`xrr_host_row_claim_id`), then every child's (`claim_children`), and only then register the record, store the se blob, queue the flags and register the children, parent first (`register_claimed`) †. A parentless non-item joins `s_row_owned` |

**An entry has no deadline** †. Every child is claimed before anything registers †. The host sends a
row once, so an entry leaves the park only when:
- it lands;
- its root's claim is refused (`not taken — …`), or the row is unreadable, or its parent is not held and
  not parked;
- the host releases its root: `STATIC_RELEASED` or `ITEM_REMOVE` reach `peer_forget`, which drops every
  entry with that root (a duplicate announcement parks a second one);
- `xrr::worldseed::peer_drop_pending` drops every entry: a rows cut's `BEGIN`, a superseded boot, session
  end. A cross-level transition sends no cut, so an entry survives it.

**A long wait leaves a trace** † (`XrrParkWaitLog::due`, `sync/xrr_entity_release.cpp`, shared by every
park below). An entry's clock starts at its first Wait; once the oldest waiting entry has waited 10 s,
`peer_tick` logs one line, then one a minute while an entry still waits. Nothing is dropped for it:
`[creation] id=… sec=… still waiting after N s on <cause> (M entries waiting)`. The cause is `the row of its parent id=…`, or what the claim waits on (`xrr_claim_wait_cause`): `the
release of <section> at id=…`, `the old client object at id=…`, or `the claim of id=…, no occupant or
client object left`.

A claim that must wait (an occupant's release is still in flight) keeps the whole entry parked, the
root's and every child's alike: no child is dropped for a wait †. A child the host releases while its
entry is parked (`peer_forget` on the child's id), or whose claim is refused here, is **skipped** for
good: it is not registered, nor is anything it held, and the entry still lands †. Records keep the host's
`flCanSave`, so the peer saves them.

Facts for an id inside a parked entry wait with it (`peer_parked`):
- `ITEM_MOVE` re-arms its wait while the entry is parked.
- `ITEM_STATE` applies at once when the item's own object is here and stays (`keeps_own_object`): the
  entry's root is held as its row's section, the id holds its row's section, and neither is being
  released, so the entry will land through "already held — kept", which leaves every held entity as it
  is. `peer_hold_item_state` then replays that id's earlier held states and returns false, so the caller
  applies the new one last †. Otherwise the state is held with the entry (`peer_hold_item_state`,
  logged `held with its parked row`); a later state for the same id that carries all of a held state's
  fields replaces it, and one carrying fewer is kept beside it. A held state with `SE_DATA` is never
  replaced, which is now redundant: the replay runs in arrival order and an item's blob replaces its se
  keys, so the last state wins either way. How a held state reaches the copy
  depends on how `apply_entry` ends †:
  - **Landed into an online parent** (`spawn_entry_online`): after every claim and before the first
    `spawn_online`, `bake_held_states` merges each held state's record fields (condition, count, ammo,
    ammo type, addon state, upgrades) into the row's entity (`xrr_item_snapshot_of_se` →
    `xrr_merge_inv_fields` → `bake_into_cse`). `xrServer::Process_spawn` writes the client object's
    packet from the entity, so a write to the record after the spawn would never reach the object.
    Then `peer_tick` replays the states through `xrr_handle_item_state` in arrival order, which lands
    `SE_DATA`, the pin and `ATTACHED`.
  - **Landed offline** (or kept as already held): the replay alone, which writes the record; the
    object is built from it at the next online.
  - In both, a state for an id in `skipped` (a child released, refused or whose spawn failed) is not
    replayed.
  - **Ended without landing** (root refused, unreadable, parent not held, the online spawn failed):
    the states are discarded, logged `id=… never landed — N held states discarded`. The host's release
    of the root and `peer_drop_pending` discard them with the entry too.
- A fixture's `SE_MUTATE` restarts its frame count ([below](#fixture-se-data-se_mutate)).

## Fixture se data: `SE_MUTATE`

A fixture is a parentless object that is not the actor, an avatar, an item, a creature, a squad or
break debris (`xrr_is_world_fixture_se`, `sync/xrr_world_seed.cpp`); all.spawn statics, helis and beds
included. A mod keeps its per-fixture state in `m_data.se_object[id]` (a lamp's fuel, a workbench's
link). The join half is the cut's sidecar; live changes go as `SE_MUTATE`.

**The seam.** `xrr_patch_se_store.script` wraps `_G.se_save_var` on both roles (numeric ids only) →
`XrrWorld():MarkSeObjectDirty(id)` → `xrr_mark_se_object_dirty` (`sync/xrr_world_seed.cpp`). It drops
the call during a remote apply (`xrr_se_apply_in_progress`) and outside a session, sends an item to the
item channel ([item_sync.md](item_sync.md#the-runtime-voice-of-se-data)), and on the host puts a
fixture into the dirty set (`se_dirty`). A peer's write to a fixture is not voiced.

**Host flush** (`host_flush_se_mutations`, from `xrr::worldseed::host_tick`, which the manager's host
tick list runs every live frame):
- With no active peer or no a-life, the dirty set is cleared: a later peer's cut carries
  the current blob.
- At most once per `XRR_SE_FLUSH_MS` (500 ms), one clock for every id.
- Per dirty id: skip a released id or a non-fixture; skip an id whose creation row is still queued
  (`xrr_creation_rows_pending`: the row captures the blob when written); capture the blob
  (`xrr_capture_item_se_blob`) and skip it if its crc32 equals the last *sent* crc.
- **The analog heartbeat:** if the blob's shape crc (`xrr_se_blob_shape_crc`, `sync/xrr_item_se_data.cpp`:
  keys and value types, not number magnitudes) matches the last sent one and less than `XRR_SE_ANALOG_MS`
  (10 s) has passed, the id is re-armed, not sent. A running scalar ships at most every 10 s; a key,
  string or bool change ships at the next flush.
- Batches of `{u16 id, str section, se blob field}`, each `u16 0xFFFD (XRR_SEED_SE_MUTATE), u16 n,
  entries`, sent as `WORLD_FIXTURE` (`xrr_send`, World reach). The crcs commit only after a successful send; on failure
  the ids go back into `se_dirty`, because the channel is edge-triggered and a write-once mod never
  writes again.
- `xrr_world_seed_forget(id)` drops the dirty and last-sent state on every destroy path
  (`xrr_on_alife_entity_release`, `xrr_on_world_object_destroy`), so a recycled id's first mutation is not
  suppressed by a stale crc. Both are world state (`HostWorldSeedWorldState`), reset at the end of a
  world: session end and the host's save load.

**Peer** (`xrr::worldseed::peer_handle_fixture`, `sync/xrr_world_seed.cpp`):
- Every field is read before any entry is rejected, or the rest of the batch would desync; a short batch
  logs `mutate batch TRUNCATED`.
- Nothing applies on arrival. Every entry goes to `s_pending_mutations`, newest blob per id, and the tick
  drain is the only apply site, so a newer batch cannot overtake an older one still queued. Dispatch runs
  before `worldseed::peer_tick` in the same update, so this costs no frame.
- `drain_pending_mutations` (needs a level and `xrr_se_data_ready()`) applies an entry when the id holds an
  entity of the same section, through `xrr_apply_se_blob_replace`: **replace, not merge**.
  `drop_se_keys_except` (nothing kept) drops the data keys but keeps the table and its `name`, because mod binders
  index the table unguarded; then the blob is read in.
- An entry that keeps missing is dropped after `XRR_SEED_RETRY_FRAMES` (3000 frames, `mutation gave up`).
  The count restarts while the fixture's creation row is parked †.
- In one tick, creation rows apply first, then deferred blobs, then mutations: a fixture that lands this
  tick gets its queued mutation in the same tick. `STATIC_RELEASED` forgets the id's pending mutation, and
  `peer_drop_pending` (an abandoned world) drops all.

## Releases

Each release has one voice, with one overlap: an online release of a row-carried `CSE_PHSkeleton` root
(a placed lamp or prop) sends both `WORLD_OBJECT_REMOVE` and `STATIC_RELEASED`. The peer handles each by id
**and section**, so the second finds nothing, and a stale message can never release a successor that the
host minted at a recycled id.

| What the host releases | Message | Sent from |
|---|---|---|
| A parentless non-creature released offline; any non-creature with a spawn id; a script-created world fixture (`xrr_is_static_world_seed_se`); a squad the host sent a peer a row for (`xrr::squadrows::host_held`) | `STATIC_RELEASED` | `xrr_on_alife_entity_release` (`sync/xrr_alife_send.cpp`) |
| An item destroyed online, on the ground or in a holder that takes item facts | `ITEM_REMOVE` with its cause | `xrr_on_world_item_destroy` |
| An item released inside an offline box, trader or creature | `ITEM_REMOVE` `DESTROY` | `xrr_on_host_alife_item_release` |
| A world object destroyed online | `WORLD_OBJECT_REMOVE` | `xrr_on_world_object_destroy` |
| A child of any of these | none | its root's release takes it on the peer |
| A creature | `ENTITY_RELEASED` | see the creatures guide |

`xrr_is_static_world_seed_se` (`sync/xrr_world_seed.cpp`) is a parentless object with no spawn id that
is not an item, creature, squad or break debris, with `flCanSave` read directly (physics classes override
`can_save()` with `need_save()`, which tests `flNotSave`); zones pass with `flCanSave` off. A host box's
own offline switch sends nothing per child: `Perform_destroy` rejects every child first, so the release
reaches `xrr_on_host_alife_item_release` already parentless, and it returns.

The release logs are budgeted at 16 lines a second per side: a trader restock destroys thousands of
items in two short windows.

On the peer, `STATIC_RELEASED` (`xrr_handle_static_released`) also forgets everything queued against the
id: a parked creation row (or a child inside one), a pending fixture mutation, zone state, a squad row
(`xrr::squadrows::peer_forget`), the heli interpolation state, a parked stash spot, a parked
`WORLD_OBJECT_SPAWN` (`xrr_world_objects_peer_forget`).

**A binder does not tick on a lost entity.** Vanilla `server_entity_on_unregister` nils
`se_object[id]` a frame before the client object is destroyed, and a binder that indexes its m_data
unguarded (`bind_light_furniture`) would crash in that frame. In a session `CGameObject::shedule_Update`
(`GameObject.cpp`) skips the script binder's update while `xrr_server_entity_lost(this)`
(`sync/xrr_entity_release.cpp`): the server entity is gone or holds another section.

## The claim

`xrr_claim_host_id(id, section, site, spawns_online)` (`sync/xrr_mirror_map.cpp`), in this order:

1. `0xFFFF`: **Refused**. No server: **Wait**.
2. If the id is taken: a local occupant with a server entity is released through
   `xrr_release_squatter` (`sync/xrr_entity_release.cpp`), which **refuses** for this peer's own actor or
   items, a mirror or corpse, or an avatar, and counts an occupant already being released as freed. A
   lease-pool id with no server entity is withdrawn from the pool (`xrr::idspace::peer_pool_withdraw`):
   erased, and `FreeID`-ed only when the pool belongs to this world's generator. A pool from a previous
   world is forgotten, not freed: its reservation died with the old generator, and a `FreeID` on the
   rebuilt one would overrun its free lists. An id taken with no server entity and no lease is
   **Refused** †, logged `reserved here with no entity and no lease, refused`: a release frees an id
   together with its entity ([alife-objects-ids.md](../engine/alife-objects-ids.md#ids)), so nothing in
   flight would free it and a wait would never end. What reserves such an id was not found.
3. `xrr_adopt_host_id(id)`. It also destroys an orphan client object at the id
   (`xrr_destroy_client_object`): an online release frees the id but only queues the old object's
   `GE_DESTROY`, and a left-over object would be read as the adopted class. If the id is still not free
   (mid-destroy): **Wait**.
4. Only then, when `spawns_online`: **Wait** while `xrr_client_slots_clear` is false, that is while
   `net_Find(id)` resolves, `Level().PostponedSpawn(id)` holds the id, or any child of the CSE still has a
   live client object. Tested before the adopt, an orphan would keep this false for good. The test
   cannot see a spawn the prefetch thread has swapped out, or one still in `game_events` (spawned in
   the same dispatch drain), so it can answer clear while the squatter's `M_SPAWN` is still queued;
   `CLevel::ProcessSpawnEvents` then skips that packet in a peer world because its section is not the
   adopted CSE's (`stale spawn of […] skipped`) †. A same-section squatter's spawn is not skipped: it
   takes the id's client object and the claimant's spawn fails, which is why every caller links a
   same-section copy before claiming.
5. **Claimed.**

A release on the peer is synchronous on the server side: `CLevel::Send` runs the local server inline
(`/single` sets direct connect), so the server id is free in the same frame. Only the old *client*
object lingers, until a later destroy pass, and step 4 waits for it.

The claim has no "present" outcome. Every caller first runs its own same-section link (the ground
`link_existing_copy`, the parented `fact_entity` + move, the gift's copy link, the stash link). So the
claim only ever meets an absent id, or an occupant of another section.

| Caller | `spawns_online` | On Wait |
|---|---|---|
| Creation rows (`xrr_host_row_claim_id`) | only into an online parent | the whole entry stays parked, no deadline |
| A squad row (`xrr::squadrows`, `sync/xrr_squad_rows.cpp`, through `xrr_host_row_claim_id`) | no | the row parks, no deadline; any other refusal discards it (`squad row id=… not registered`) |
| Parented `ITEM_SPAWN` (`spawn_copy`) | when the holder is live | parks in the parented queue |
| Ground `ITEM_SPAWN` (`spawn_ground_copy`) | yes | parks in `pending_ground`, no deadline (`on the ground — id still being freed, parked`) † |
| `WORLD_OBJECT_SPAWN` (before a split) | yes | parks in `parked_spawns`, no deadline (`id still being freed, parked`) † |
| A peer grenade (`MirrorRegistry::drain_grenades`) | yes | retried until 2 s and 60 frames have both passed or the fuse has run, then no visual (the damage is the host's); dropped if another object takes the id meanwhile † |
| A gift with a host id | yes | parks under the peer's own actor; the gift notice still shows |
| A creature row | no (the online drain waits separately) | the root falls back to the hand-built record; a child is parked as a creation-row entry † (see the creatures guide) |
| A mirror record (avatars, crows, phantoms, that fallback) | no | retried for 5 s (`MIRROR_CLAIM_RETRY_MS`), then dropped: the queue holds the join load screen |

Under the scripted-test switches (`-xrr_test`, `-xrr_suite`) three console commands exist for forcing
these waits: `xrr_test_claim_hold <id|section|off>` makes the claims of one id or section return Wait
after step 2, and `xrr_test_reserve_id` / `xrr_test_free_id <id>` reserve or free a peer id with no
entity behind it (`core/xrr_console_commands.cpp`, `sync/xrr_mirror_map.cpp`).

`xrr_host_row_claim_id` adds one rule for rows: a story id the peer already holds is cleared from the
row, and the row registers without it.

**Peer mints outside the claim.** These draw the peer's lease ([item_sync.md](item_sync.md#the-lease)),
or are local by design:
- **Gear restore** (`player/xrr_pending_restore.cpp`) mints the peer's *own* gear from its PeerDb record,
  through the bare `xrr_adopt_host_id` (no squatter eviction). On a failed adopt it mints at a fresh id
  and logs `minting identity-less`: the one place that still does.
- **The avatar's local bolt** (`CXrrPeerAvatar::mint_local_bolt`, `player/xrr_peer_avatar.cpp`) and the
  **squad beacon** (`BEACON_SECTION`, `sync/xrr_squad_sync.cpp`).
- **A section-only gift** ([item_sync.md](item_sync.md#gifts)).
- **Task shadows** (`xrr_create_task_shadow`, `mirror/xrr_mirror_registry.cpp`, from
  `xrr_create_shadow_npc`): local marker anchors, never a copy of a host object.

## Outside the rows

**`ITEM_SPAWN`** keeps what the register seam or the rows never see:
- items in the host actor's or an avatar's inventory, with the actor-relative parent encoding, plus the
  join's player items. The creation fact is queued and sent from the next frame on, under the parent the
  item was created in; a take before then sends it at once, ahead of the take's `ITEM_MOVE`
  (`xrr_on_world_item_taken`) †;
- registered but unsaved items (a scripted `alife():create` of a bolt), and unsaved or redundant ground
  items at their online edge (`xrr_on_world_item_online`);
- items the a-life registry never holds: the NPC bolt (`InventoryOwner.cpp` relies on it), and an item
  spawned into an online monster;
- an item a creature ejects (an NPC's death drop, a drop). `xrr_on_world_item_reject` queues it in
  `pending_rejects`, and `xrr_item_facts_host_tick` re-tests it a frame later: if it is free-standing
  then, it goes out as a ground `ITEM_SPAWN` (World), because the rows skip creature subtrees and the
  item is new to a joiner. An offline item leaving a player is skipped, since the offline hook stated it.
  An item with no registry row is looked up as a server entity when it leaves a holder, because its
  creation fact put it there on every peer (Painter of the Zone's `painter_debris_physics_*` gore, a
  promoted bolt). A thrown missile's fake leaves the in-hand missile, which is no holder, so the throw
  relay stays its only announcement.
  The seam is host-only: a peer leaves its mirror's ejected copy where the engine put it, and the host's
  next fact re-homes it.

**`WORLD_OBJECT_SPAWN` / `_REMOVE`** (`sync/xrr_world_objects.cpp`): break debris, unsaved physics
props, and lamps whose `flCanSave` is clear. These are announced at the host's online edge (the host
client's `net_Spawn`, `xrr_on_world_object_online`) and taken back at its offline edge. The message
carries no CSE state. A peer's copy carries `CSE_PHSkeleton::flNotSave`, which every physics class reads
(lamps read `flCanSave`). So the copy never enters the peer's level-change save, and never squats an id
the host recycles. The host's timed destroy reaches the peer as `WORLD_OBJECT_REMOVE`.

A spawn whose id claim waits (an occupant still leaving) parks in `parked_spawns`
(`PeerWorldObjectsLevelState`, level lifetime), one per id, logged `id still being freed, parked`, and is
retried each tick before the fixups (`retry_parked_spawns`) †. It has no deadline: the host sends a spawn
once. It ends when the spawn lands, when a same-section object appears at the id (which is then linked
and placed, as on arrival), when the claim is refused (`not claimed here (refused)`), or when
`WORLD_OBJECT_REMOVE`, `STATIC_RELEASED` (`xrr_world_objects_peer_forget`) or a newer spawn for the id
arrives; the level's end clears it. A long wait is traced as in the creation-row park, from the oldest
spawn: `WorldObject <id> (<section>) still waiting after N s on <cause> (M spawns waiting)`.

**Split copies.** A physics split on the host (`CPHSkeleton::PHSplit` → `SpawnCopy`, `PHSkeleton.cpp`)
makes a `ph_skeleton_object` with `flSpawnCopy` and `source_id` = the source. Its spawn message names the
source and the split bone (`write_object_fields`). The peer forces the same break with `xrr_split_at` and
spawns the copy into it (`spawn_world_object`). If the source is not live on the peer, or the split
fails, the copy is skipped (`WorldObject split copy … skipped`) and not retried.

**Car wrecks.** `CCar::CarExplode` (`Car.cpp`) destroys a car that has a `destroyed` section through
`CPHDestroyable::Destroy`: one piece per destroyed visual (`GenSpawnReplace`), each break debris. The host
releases the hull once its pieces have notified. A car without a `destroyed` section keeps its hull,
which rides the cut, and `JOIN_DESTROYED_OBJECTS` restores `b_exploded`.

## Item facts

Once an item exists on both sides, facts keep it current (`sync/xrr_item_facts_host.cpp` /
`_peer.cpp`):

- **`ITEM_MOVE`**: a parent change. The ground arm carries a placement.
- **`ITEM_REMOVE`**: a removal, with its cause.
- **`ITEM_STATE`**: a field mask plus values (condition, ammo, uses, addons, se data, attach,
  fixed…).

**Every holder class takes facts** (`holder_takes_item_facts`), a live NPC included: its inventory
reaches a peer with its rows, and every change after that is a fact. `xrr_classify_holder`
(`sync/xrr_item_facts.cpp`) names the holder: Player is an avatar or this machine's actor; a live object
is a Box (`CInventoryBox`), a LiveNpc or a Corpse by `g_Alive()`; with only a CSE, a box is a Box, a
creature is a Corpse or LiveNpc by `get_health() <= 0`, and a static trader is a LiveNpc. So a release
under an offline box or trader still sends `ITEM_REMOVE`. An item arriving in a live NPC goes out through
`xrr_on_world_item_taken`; `xrr_on_npc_item_added` (`sync/xrr_container_intent.cpp`) stays corpse-only,
so no arrival sends two moves.

**Reach.** Moves and removes go World. A state goes World unless the item's root is one the rows
skip, or its root CSE is missing, in which case it goes Ready (`item_state_reach`). A world-only peer has
nothing to apply it to, and the join bulk that later brings the item already carries its live value.
Parking such a state would put an older value back. No state goes out at all while the item's announcing
fact is still queued or yet to be sent (`item_state_target`; see
[item_sync.md](item_sync.md#the-runtime-voice-of-se-data)) †.

**Who voices a state change: `host_voices_item`** (`net/xrr_item_intent_send.cpp`). It covers the host
actor's items, live free-standing items (`host_free_standing_item`: vanilla `bind_item`'s first-update
restore writes a ground item's condition after the spawn has gone out), items in a box or corpse,
items a companion holds anywhere, slotted too (`xrr_companion_held_item`), and items in the ruck of a live
NPC (`xrr_npc_ruck_item`). An NPC's slotted weapon's ammo, addons and condition are left to the
mirror-weapon stream; its se data is not (below).

- **Condition** (`xrr_on_item_condition_set`): the host actor's, free-standing and box or corpse items go
  out on every write, per-shot wear (`CInventoryItem::ChangeCondition`) included; companion and NPC-ruck
  items only on a discrete write (`CScriptGameObject::SetCondition`). Every write is capped at 1 % change
  per item, section-fingerprinted (`ItemSendSessionState::condition_sent`).
- **Addon change, upgrade, remaining uses and the parts re-sync** ask `host_voices_item`; the parts
  re-sync (`host_resync_parts`, every host `se_save_var` on an item) also sends for any item of a live
  NPC, slotted included (`xrr_npc_held_item`, the place-free half of `xrr_npc_ruck_item`), and for an
  item on the world channel (`xrr_item_rides_world_channel`). Its mask is `SE_DATA` alone, which a
  peer applies without changing its mirror weapon's live fields
  ([item_sync.md](item_sync.md#the-runtime-voice-of-se-data)) †.
- **Ammo** has its own hook, `xrr_on_item_ammo_set`. It is called from the script entries
  (`CScriptGameObject::SetAmmoElapsed`, the `cast_Weapon():SetAmmoElapsed` export and `AmmoSetCount`),
  never from `CWeapon::SetAmmoElapsed` itself, which reloads call constantly. It covers ground (on the
  world channel), box, corpse and NPC-ruck items. The host actor's own weapons ride the player channel.
  A peer reports the rounds of its own weapons and boxes from here too, with the messages that a reload
  sends: GAMMA loads a weapon from the inventory by moving rounds between a box and a magazine in Lua.

**Parented `ITEM_SPAWN` into an offline holder** (`spawn_item_into_parent`, `sync/xrr_item_facts_peer.cpp`).
The holder resolves through `resolve_fact_holder`; an offline holder is any CSE with `!m_bOnline`, except
the host actor's avatar, where a miss means "not ready" and the spawn parks.
- The same section already at the id: under that holder, its props are deferred
  (`xrr_defer_child_props`); elsewhere, `xrr_move_item` re-parents it (in flight → park; refused → logged,
  the copy kept).
- Otherwise `spawn_copy` claims the id and spawns on the offline CSE, then `xrr_defer_child_props`
  (`sync/xrr_container_sync.cpp`): a holder queued to come online defers the props 120 s, a live holder
  2 s, and a plain offline holder bakes them into the CSE (client-only fields dropped).
- A bolt into an offline holder parks instead: the host's bolt lives one online of its holder.

**Parking and supersede** (`sync/xrr_item_facts_peer.cpp`). An unresolved parented spawn parks in
`pending_parented` (`PeerItemFactsLevelState`) for `PARENTED_WAIT_FRAMES` (3600), then logs `never landed — fact dropped`. A newer
fact supersedes it: a ground `ITEM_SPAWN` or an `ITEM_REMOVE` drops it (`drop_parked_spawn`), an
`ITEM_MOVE` retargets it (`retarget_parked_spawn`), an `ITEM_STATE` merges into it (`merge_into_parked`),
except a pin alone, which the parented snapshot has no field for.

A ground `ITEM_SPAWN` whose claim waits parks in `pending_ground` (same level state), one entry per id,
newest wins, logged `on the ground — id still being freed, parked`. It has no deadline †: a Wait is an
occupant on its way out. Each tick retries it, through the same-section link only when the entity at the
id has the spawn's own section, and straight to the spawn otherwise: another section is the occupant
still leaving, so the link's mismatch line does not repeat each tick. On landing it defers the item props
itself. A long wait is traced from the oldest entry (`XrrParkWaitLog`, 10 s, then once a minute):
`ItemSpawn: id=… sec=… still waiting after N s on <cause> (M ground spawns waiting)` †. A later fact for the id
ends or changes it: an `ITEM_REMOVE` or a parented `ITEM_SPAWN` drops it, a ground `ITEM_MOVE` replaces
its placement, a move into a holder turns it into a parented park, and an `ITEM_STATE` merges into its
snapshot, a pin into its placement. While it is parked, an `ITEM_STATE` merges into it even when an
entity still sits at the id: that is the old tenant.
`xrr_handle_item_remove` drops a parked spawn, a parked move, a parked creation row and a parked stash
spot before it looks for the entity, so a spawn parked for a holder not yet up cannot land later as a
ghost. An in-flight move parks in `pending_moves` for `MOVE_WAIT_FRAMES` (120; 3600 when the
destination is the host actor), re-armed while the item's creation row is parked or while the item's
or the destination's spawn is still queued (`xrr_client_spawn_queued`) †, then logs `fact
dropped, this is a divergence`. A newer move replaces a parked one.

**The ground link** (`link_existing_copy`). A ground `ITEM_SPAWN` for an id that holds the same section
bakes condition, ammo, addons and the scope index, and the pose into the copy (not upgrades, uses or the
GL magazine); the scope's section resolves at once on a live copy, else waits for the copy's `net_Spawn`
([item_sync.md](item_sync.md#modular-scopes)). A parented copy is first re-parented to the ground by the move verb; a refusal leaves it
untouched and spawns nothing. A different section at the id is left to the spawn's claim, which evicts
it. `apply_item_move` writes the placement after every ground move, the angle included
(`apply_placement_to_copy`), except a move out of a live actor, which the engine's drop throws and
the physics stream settles ([item_sync.md](item_sync.md#drops)) †. Applying host moves is
[item_sync.md](item_sync.md#how-a-peer-applies-host-moves).

**Correcting a peer.** When a peer acts on an item the host does not hold where the peer thinks it does,
`xrr_restate_item_to_sender` sends that peer the truth. If the host has no entity at the id, or one of
another section, it sends `ITEM_REMOVE RETIRE`. If the host has the same section elsewhere, it sends an
`ITEM_MOVE` to where the host has it. A contended take stays silent: the winner's broadcast move already
converges the loser.

**Client-only flags.** `fixed` and `attached` cannot live in a CSE, and a weapon's modes live in
record fields `net_Spawn` never reads. They go to one per-id queue on the
peer (`xrr_queue_client_flags`), fed by the cut's flags section (`xrr_peer_build_rows`, for the ids it
kept), by creation rows, by a creature's child rows, and by `ITEM_STATE` (attach only), which applies them once the
copy is online; each applied attach logs `client flags: id=… sec=… attach to … -> attached=0|1`, and
modes that changed the object log `client flags: id=… sec=… modes fire=… gl=… -> fire=… gl=…`. The queue is section-fingerprinted, and its deadline is 600 online frames
(`CLIENT_FLAGS_WAIT_FRAMES`). The pin is a host fact: `cphysics_shell_scripted::freeze` / `unfreeze`
(`physics_shell_scripted.cpp`) call `xrr_on_item_shell_frozen`, which sends `ITEM_STATE` `FIXED` for a
ground item on the world channel. The peer pins on the first tick with a shell, an offline copy takes
the pose into its CSE, and a pinned item skips the 0.15 m anti-sink lift.

`PHYS_IMPULSE` stays Ready (its row's reach, `sync/xrr_physics_sync.cpp`): it is transient, and replayed
late it would undo the row's pose.

## Loose bodies in motion: props and artefacts

A row and its facts place an object; a body the host's physics moves afterwards needs its pose
streamed. Two channels do it; cars have a third ([vehicle_sync.md](vehicle_sync.md#the-motion-stream)).

| Body | Host sender | Peer receiver |
|---|---|---|
| Physics prop, loose item, off-path artefact | `XrrPhysBroadcast::on_host_tick` (`PHYS_STATE_BULK`) | `xrr_handle_phys_state_bulk` → the kinematic ring (`xrr_kin_push`), played by `apply_kinematic_interp` |
| Path artefact | `xrr_artifact_pos_host_tick` (`ARTIFACT_POS`, `sync/xrr_artifact_sync.cpp`) | `xrr_handle_artifact_pos`: the peer simulates it and is corrected; an entry no newer than that artefact's last taken one (`u32` host stamp, `XrrStampGate`) is dropped † |

**What is a prop** (`is_physics_prop`, `sync/xrr_physics_sync.cpp`): a game object with an active
physics shell and a sync item, not a creature, not a door. An artefact counts only parentless, and on
the host only without a patrol path (`GetPatrolVertexId() == u16(-1)`); a peer takes any host entry for
a parentless artefact, because the host alone decides the split, except one whose activation started
there (`ActivationStarted`), which its own activation grounds †.

**The prop channel.** The host discovers a prop once it sits 10 cm from its CSE position, or 30 cm from
where it last settled, within 50 m of a player; an impulse, an explosion or a telekinesis grab marks it
at once. So does an item a peer may throw its copy of: any actor's drop (`xrr_on_actor_item_drop`), a
promoted drop, a restate to the ground and a ground `ITEM_SPAWN` ([item_sync.md](item_sync.md#drops)).
Those marks retire once settled like loose loot (`PhysSyncEntry::loose_item`), explosives and grenades
included, and wait out the 3 s motion window for a client spawn still queued †. While tracked, its sender rule is the shared motion gate (`XrrMotionGate`,
`sync/xrr_physics_sync.h`), the same one cars use:
- at 10 Hz the gate checks whether the pose moved more than the peer's re-apply epsilon (2 mm, ~0.7°);
  the prop is *active* while that happened within the last 3 s;
- active: an entry once 3 cm or a 0.9998 quaternion dot has accrued, at the distance band's rate
  (every tick within 10 m, ~20 Hz to 25 m, ~7.5 Hz to 50 m, ~3 Hz beyond); under that, an entry every
  100 ms (`SLOW_PERIOD_MS`), so slow script motion keeps a cadence the ring learns;
- settled: a world item sends three settled poses and retires (re-tracked when displaced 30 cm); any
  other prop sends a settled keep-alive every 500 ms near a character, 3 s otherwise.

A slowly moving body costs one entry per 100 ms per peer (19–31 B inside a batch; a car's
`VEHICLE_STATE` is ~30 B); a resting one costs only its keep-alive. Settled entries carry
`FLAG_SETTLED` and never teach the ring a cadence. The ring learns only gaps of at
most 150 ms (`INTERVAL_SAMPLE_MAX_MS`); the gate's 100 ms keeps an active body inside that. On the peer
the prop is frozen and replayed a learned delay behind the host clock. A replayed artefact has its patrol
path cleared there (`FollowByPath("NULL", …)`), so vanilla's path force never pushes the frozen copy.

**The artefact channel.** A path artefact runs vanilla's path-follow (`SArtefactDetectorsSupport::
UpdateOnFrame`) on both machines toward the same vertex. The host sends position and vertex at 5 Hz once
it moved 5 cm (keep-alive 2 s), only for detector artefacts (`CanBeInvisible`); the peer re-binds the
vertex, ignores an error under 10 cm, nudges up to 50 cm and teleports beyond. A tick's entries go out as
packets of up to `XRR_BULK_CHUNK_BYTES` (68 entries), all under the tick's one stamp, with no cap on the
count. Reveal, detector beeps and
visibility stay on `xrr_artifact_sync` for both kinds. The host passes a peer's reveal and its beep on
to the other peers (`xrr_handle_artifact_reveal_up`, `xrr_handle_detector_beep_up`) †.

## Boxes, corpses and traders

The peer already holds every item through rows and facts. What it asks the host for is *preparation*:
loot generated on first open, a trader's resupply, treasure, money.

1. **Peer → host: `CONTAINER_OPEN`**, with a kind (box, corpse, trader). `peer_request_container_contents`
   marks the container synced as it sends, because one open can arrive through both `StartCarBody` and
   `xrr_on_object_use`. That second seam sits in `CUsableScriptObject::use`, before the use callback
   from which `ui_inventory` opens a box or a corpse; the use key and a script's `obj:use(db.actor)`
   both pass through it, and `StartCarBody` returns early once that UI is up. It asks for a
   `CInventoryBox` or a dead `CAI_Stalker` used by the local actor.
2. **Host** (`handle_container_open`, `net/xrr_rpc_npc_trade.cpp`):
   - **Box:** `xrr_host_dispatch_box_open(box, avatar)` spawns planned treasure (`try_spawn_treasure`
     when `treasure_manager.caches[id]` is a string), then fires `physic_object_on_use_callback` with
     the peer's avatar as `who`, with `xr_sound.set_sound_play` muted and `xrr_host_box_open_for_peer()`
     true for mod patches. Treasure is generated on open, as in vanilla: both run in the request's
     frame, so `xrr_creations_pending_for_parent` counts their items and the reply waits for them.
   - **Corpse:** Lua `xrr_ensure_corpse_loot`, and the money-to-item conversion.
   - **Box and corpse reply** (`xrr_schedule_deferred_box_send`): a floor of 3 frames (box,
     `BOX_SETTLE_FRAMES`: a listener that defers its work by a `CreateTimeEvent`, such as Perk-Based
     Artefacts' artefact cull, lands inside it) / 250 ms (corpse), then ready when the box has no pending creations and, for a treasure box or one with
     creations queued, its item count has reached the expected one; at most 1 s
     (`BOX_SEND_DEADLINE_MS`). A box the host holds offline answers from its CSE children.
   - **Trader:** the NPC lock must be the requester's (`xrr_npc_lock_is_held_by`, else dropped). Then
     `xrr_prepare_trader_stock` runs Lua `trade_manager.update(npc, false)`, the resupply check; the
     restock itself (`buy_supplies`) is host-only (`script_game_object3.cpp`). The reply waits until the
     inventory converges (`xrr_npc_inventory_converged`: no pending creations for the NPC, every item in
     both the client list and the CSE children), at most 3 s, and then logs the first disagreeing item.
     An empty or dead NPC still answers. A restock that re-uses a freed id is safe: the `ITEM_REMOVE`
     goes out inside `Process_event_destroy`, the creation drains at least a frame later, and the
     generator hands a freed block out last.
   - Products are creations, moves and releases, which go out as rows and facts **ahead of** the reply,
     on the same ordered stream. Parts minted on look (`xrr_mint_parts_on_look`) run in the reply sender
     and voice themselves as `SE_DATA`.
3. **Host → peer: `CONTAINER_READY`**: `u8 kind`, `u8 flags` (`TREASURE`, `NONEMPTY`; box only), `u32 id`,
   then money for a corpse or trader, then the trade profile cfg for a trader. **Never items.**
4. **Peer** (`xrr_receive_container_ready`): a box reply re-marks the box synced only when `NONEMPTY`
   (an empty treasure stays re-requestable once the request's own mark runs out) and fires the treasure
   callback when `TREASURE` is set too; a corpse reply sets the money and always re-marks. The mark is a
   5 s TTL (`CONTAINER_SYNC_TTL_MS`). A trader has its own 5 s TTL (`TRADER_SYNC_TTL_MS`,
   `sync/xrr_trade_sync.cpp`) and opens a pending trade the next frame.

The loot panel never waits for the reply. A trade does: its first open sends `CONTAINER_OPEN` and
opens the window only when `CONTAINER_READY` arrives (`xrr_trade_open_after_lock`). Inside the TTL the
window opens at once. Items whose client object lands after a panel opens are added by an **arrival
refresh**: the peer's `xrr_on_object_net_spawn` refreshes the panel when an inventory item spawns inside
the container or trader that this peer opened last (`xrr_note_open_partner`, keyed on the CSE parent).

`NONEMPTY` is decided by the host. A peer-side count would include the peer's own predicted put, and
taking it back out would clean the map spot of a treasure that never existed.

A peer's own box children survive an a-life offline: `CSE_ALifeInventoryBox::add_offline` keeps a
`!can_save()` child in a peer session ([item_sync.md](item_sync.md#container-contents-across-the-offline-switch)).

## Classes with their own rules

### Helis

Helis ride rows. A heli is born with `flSwitchOffline` off. Its a-life onlines it at any range while its
level is current, and never offlines it by distance. So a heli row on the peer comes online and goes
offline exactly when the host's does. On the peer every heli is a passive mirror (gated on
`xrr_is_peer_session()`), driven by `HELI_STATE`. `HELI_LIFECYCLE` carries the death and explosion
edges, and a joiner learns about a shot-down hull from the death edges the host sends it at
`CLIENT_READY` ([helicopters](npc_mirror_sync.md#helicopters)). Its release is the ordinary
`STATIC_RELEASED`. On the peer, `patch_peer_heli_binder` (`xrr_patch_common.script`) mutes `xr_logic`,
the smart-terrain setup and `heli_alife`: rows carry the heli's custom data, and its story logic must run
only on the host.

### Beds and stashes

Tents and sleeping bags ride rows like any object. A PDA stash spot reaches the peer before the deployed
object's row, because the host sends the spot inside the deploy's Lua call, while the row waits for the
next drain. So the peer's anchor is **link or wait** (`sync/xrr_pda_stash.cpp`). It links to the same id
and section, of any class, or parks the spot in `parked_adds` (World lifetime) until the object lands, the
spot is removed, the id is released, or the peer's world ends. **The peer never spawns or claims a stash object.** The
host's join bulk prunes spots whose object is gone or changed section.

A stash a peer reveals by reading a looted PDA message is rolled only on the host, as in vanilla: the
peer's `pda_npc_tab:OnSelectMessage` runs with `treasure_manager.set_random_stash` swapped for a capture,
and `PDA_STASH_REVEAL` carries the box id and vanilla's hint up (`xrr_patch_pda`). The host's roll reads
its own `toolkit_reward_count`, so rarity and the content agree, and its marker reaches the peer as a
`STASH_ADD`. A peer-side roll would place its own marker, and with a different rarity the box carries two. †

### Restrictors and doors

Doors and other logic objects come up in the host's section from the row's `client_data`; live changes
ride `LOGIC_SECTION` (World). Restrictors follow the NPC model: the host decides, peers follow the
section (`xrRazom/gamedata/scripts/xrr_patch_restrictor_logic.script`, "RL" below).

**Local or replicated.** Each restrictor is classified once from its whole ini (`classify` / `scan`, RL),
in `determine_section` and in the `initialize` wrap (a loaded restrictor skips the first), only in a
session or when about to host. The verdicts sit on `db.storage[id]`: `xrr_local`, `xrr_positional` (some
switch waits for a player to arrive), `xrr_scene` and `xrr_kill_gate`. A restrictor is **local** when
every `%…%` effect is either an info write the co-op filter keeps local (`XrrPda():IsLocalInfoPortion`)
or a machine-only effect (`MACHINE_EFFECTS`: `run_tutorial`, `stop_tutorial`, `disable_ui`,
`disable_ui_only`, `enable_ui`, `sr_teleport`) (`block_is_shared`). A local restrictor runs vanilla on
every machine and is never replicated: psy zones that test each player's own helmet, the sleep prompt,
`sr_teleport`'s own transition prompt. Every other restrictor is **replicated**.

**Host: team predicates.** `try_switch` replaces `xr_logic.try_switch_to_another_section`. On a host with
peers, a replicated restrictor whose `st.logic` holds an `on_actor_*` condition (`has_actor_conds`, cached
per `st.logic` identity) is switched by `team_try_switch`, which reads the conditions against every alive
player:

| Condition | Fires when |
|---|---|
| `on_actor_inside` | any player is inside the restrictor (`XrrPlayers():AnyPlayerInside`) |
| `on_actor_in_zone` | any player is inside the named zone; in the three arena zones (`ALL_PLAYERS_ZONES`, `xrr_patch_common.script`) every player (`AllPlayersInside`) |
| `on_actor_outside` / `on_actor_not_in_zone` | no player is inside |
| `on_actor_dist_le_nvis` / `on_actor_dist_ge_nvis` | the nearest player (`NearestPlayerDistSqr`) is within / beyond N |
| `on_actor_dist_le` | the restrictor sees a player within N |
| `on_actor_dist_ge` | the nearest player is beyond N, and it sees one |

The C++ primitives are `xrr_players_any_inside`, `xrr_players_all_inside` and `xrr_players_nearest_dist_sq`
(`player/xrr_player_manager.cpp`), alive players only; `AllPlayersInside` needs at least one, so a dead host
is not inside. The condlist functors follow (`patch_functors`, RL): `dist_to_actor_le/ge` are team-wide
only when `actor` is the host's own actor (combat-ignore condlists pass an enemy there), `actor_see_npc`
also asks every avatar, `actor_near_smart` takes the nearest player, and `actor_has_item` on a kill gate
means every player inside holds it. On a local restrictor they fall back to vanilla (`actor_has_item`:
the host's own inventory). `CScriptZone::shedule_Scale`
(`script_zone.cpp`) ticks a restrictor by the nearer of the host camera and the nearest peer
(`xrr_nearest_peer_dist_sq`), so a restrictor beside a lone peer does not drop to about 1 Hz.

**Peer: never evaluates a replicated restrictor.** `try_switch` returns false. `determine_section` returns
the pending replicated section (`take_pending`, `xrr_patch_logic_section.script`) if the ini has it, else
`"nil"`. `switch_to_section` refuses outside the replication apply (`_G.xrr_applying_logic_section`).
`sr_timer`'s `on_value` is emptied around its `update` (`patch_sr_timer_peer_gate`). The peer still runs the
active scheme's `update` for its own actor, because presentation schemes act on the local actor:
`sr_psy_antenna`, `sr_particle`, the `sr_timer` HUD, `sr_cutscene`.

**Section replication: `LOGIC_SECTION`.** The host writes it from the `switch_to_section` wrap and after
`initialize`, only with peers. `xrr_world_send_logic_section` (`net/xrr_rpc_world.cpp`) sends it World
from the host, and to the host from a peer (doors, written by any machine in a session from a wrap of
vanilla `ph_door.action_door:use_callback`, `xrr_patch_activatables.script`; an NPC's door use on the
host reaches it through vanilla `try_to_open_door` / `try_to_close_door`). `handle_logic_section` on the host refuses a restrictor section from a
peer, and applies and relays a door's. The peer applies through `OnLogicSection` →
`_G.xrr_apply_logic_section` (`xrr_patch_logic_section.script`): it parks the section until the binder
binds, refuses an unknown section, refuses `"nil"` for a door only (a save bakes it as deactivation), and
skips a local restrictor. A joiner gets the current section from the row's `client_data`;
`JOIN_INTERACTABLES` carries only campfires (`xrr_collect_interactable_states`); the peer applies them
in C++ (`handle_join_interactables` → `xrr_world_apply_campfire`).

**Effects: `RESTRICTOR_EFFECT`** (host → peer: `u8 effect, u16 restrictor_id, str args`;
`xrr_world_send_restrictor_effect`). The code is the row index of RL's `FX` table after `apply()` sorts it
by name, so the order mods register in does not matter. A peer runs `OnRestrictorEffect`: the `REPLAY`
handler or `xr_effects[name](db.actor, its copy, args)` under `replaying`. One arriving at the host is
dropped. `deliver(name, npc, p)` decides each effect a replicated restrictor's condlist fires on the host:

| Mode | Effects | Host | Peers |
|---|---|---|---|
| `GATED` | `disable_ui`, `disable_ui_only`, `run_tutorial`, `kill_actor`, `hit_actor`, `save_actor_position`, `restore_actor_position`, `jup_teleport_actor` | runs it only if in the audience | relayed to the audience |
| `ALWAYS` | `enable_ui`, `enable_imput`, `stop_tutorial`, the three `bar_arena_*` | always runs it | relayed to the audience |
| `MOVES` | registered by mods | runs it for the world work, steps back unless in the audience (`wrap_moving`) | the audience gets `move_actor` to where the host landed |
| `ROUTED` | `teleport_actor` | `xrr_patch_teleport` decides through `deliver` | what `xrr_patch_teleport` routes |
| `SOUND` | `play_sound`, `stop_sound` and the looped pair | see Sounds below | see Sounds below |
| `PEER` | `resume_sound`, `move_actor` | none (no xr_effect) | peer-only replays |

**The audience** (`audience`, `restart_audience`). An arrival condition that switches the section
restarts it from the players it matched (`st.xrr_arrival`). It grows with whoever is inside at later
effects, so an `enable_ui` still reaches whoever the `disable_ui` hit. A non-positional restrictor with
nobody inside and nothing recorded takes the whole party (a story trigger). It is cleared when the
section returns to `nil`. A **scene** (positional, with some effect in `GATHERS`: `disable_ui`,
`disable_ui_only`, `teleport_actor` and every `MOVES` effect) also gathers the players within
`xrr_teleport_radius` (30 m; 0 = the whole level) of those who walked in, then freezes the audience: a
latecomer gets none of it. A **kill gate** (`KILL_GATES`: `x16_timer_restrictor` spares a
`good_psy_helmet` holder) relays at most once per 500 ms per restrictor (`KILL_RELAY_MS`), and each peer
tests its own inventory in `OnRestrictorEffect`.

**Sounds** (`patch_sounds`, RL) are relayed on the start that `xr_sound`'s own guards let through, never per
call. The host's sample index leads the args, and the peer plays exactly that sample, past its own cooldown
(`replay_play_sound`). An `actor_sound` theme goes to the audience and plays muted on a host outside it, so
`sound_end` still advances the chain. Loops and world tracks still playing are replayed to a joiner
(`replay_sounds`, from `OnClientReady` in `xrr_net_server.script`, through `SendRestrictorEffectTo`).

News a replicated restrictor's condlist picks is shared by scope ([quest_task_sync.md](quest_task_sync.md#pda-news)).
A mod adds its own actor effects with `register_effect(name, mode)` at file scope; `apply()` refuses later
registrations ([modding_guide.md](modding_guide.md#49-cutscenes-and-restrictor-effects-register_effect)).

Physics-object logic (`ph_door`, `ph_idle`, `ph_button`) still runs on both machines; making it
host-authoritative is the open design
[xrr_host_authoritative_ph_logic.md](../designs/world/xrr_host_authoritative_ph_logic.md). Until
then, a peer's `create_squad` self-latch info stays off the wire (`xrr_suppress_condlist_info_sync`,
`xrr_patch_quest_story_effects.script`).

### Anomaly zones

**The host owns every zone's engine state** (`CCustomZone::m_eZoneState`); the peer's zones behave like a
vanilla MP client's. On a vanilla client `OnServer()` is false, so `SwitchZoneState` generates no
`GE_ZONE_STATE_CHANGE` and the client follows the server's events. In Anomaly both machines run a server,
so xrRazom gates generation itself (`xrr_is_peer_session()` in `CCustomZone::SwitchZoneState` and
`CCustomZone::UpdateOnOffState`) and carries the stream as `ZONE_STATE`.

Engine seams (`CustomZone.cpp`):
- `CCustomZone::SwitchZoneState` returns at once on a peer, timer reset included: zeroing `m_iStateTime`
  would replay `UpdateBlowout`'s one-shot thresholds every `blowout_time`.
- `CCustomZone::UpdateOnOffState` returns on a peer: its `GoEnabledState` / `GoDisabledState` bypass
  `SwitchZoneState`, and its phase is this machine's `m_StartTime`. `GoEnabledState` / `GoDisabledState`
  themselves are not gated; `CZoneCampfire::turn_on_script` / `turn_off_script` call them, which on a peer
  only happens as the host's interact apply.
- Upstream's `CCustomZone::net_Spawn` starts idle particles only for an enabled zone, which also covers a
  peer's zone that arrives disabled: particles started there are ones `Disable()` would never stop.
- `CCustomZone::OnStateSwitch` calls `xrr_on_zone_state_switch(this, old, new)` after the assignment.
- `CCustomZone::shedule_Scale` measures from the nearer of the host camera and the nearest peer. Only
  `shedule_Update` notices objects, asks `anomaly_on_before_activate` and wakes the zone, and vanilla
  slows it to 1 s at 200 m from the camera, which can miss a peer running through a small anomaly. Fast
  mode (the host's own particles, light and sound) stays measured from the host's camera. †

**Host send** (`xrr_on_zone_state_switch`): only when the state changed, on a host with active peers:
`ZONE_STATE` `u16 n=1, {u16 id, u8 state, u32 crc32(section)}`, Ready reach. Every transition source lands
here after the event queue drains, so the send order is the applied order. The join bulk
(`XrrJoinSync::zone_states`, `sync/xrr_join_sync.cpp`) walks `Level().Objects` for every `CCustomZone` in
the same shape, chunked, before `JOIN_TORRID_ZONES`, because enabling a torrid zone restarts its animator.

**Peer apply** (`XrrZoneStateSync::handle`). An online zone with a matching section crc gets a one-byte
packet through `zone->OnEvent(P, GE_ZONE_STATE_CHANGE)`, the vanilla client door, so subclass `Enable` /
`Disable` run. Otherwise the state waits in `pending[id]` (last writer wins, no TTL) and
`XrrZoneStateSync::apply_pending` applies it from `xrr_on_object_net_spawn`, crc checked again. It is
forgotten by `STATIC_RELEASED` and cleared with the level's objects
(`PeerZoneStateObjectsState`, reset at the end of `XrrNetManager::end_objects`). The peer's own state machine keeps ticking (timers,
`feel_touch`), and subclass side effects on its suppressed attempts (`CAmebaZone`, `CVisualZone`) still
fire, as on a vanilla client. Zone damage stays local: the peer's zone hits the peer's actor, and
`xrr_relay_npc_hit_to_peer` (`net/xrr_rpc_npc_hit.cpp`) drops a hit whose `who` is a zone. Zones never
switch offline (`CSE_ALifeSpaceRestrictor::can_switch_offline` is false), so every zone of the current
level is online on both machines and authority needs no handoff.

**The host's dynamic anomaly table.** On the peer, `xrr_patch_client.script` stubs
`bind_anomaly_field.load_state`, `dyn_anomalies_refresh`, `_suffle`, `_update` and `_spawn`, so it never
rolls its own table. With peers, the host replaces `bind_anomaly_field.dyn_anomalies_update` with
`dyn_update_peer_aware` (`xrr_patch_anomalies.script`): vanilla's 15 m "don't switch a zone on top of the
player" window is measured from the nearest player, avatars included. A zone skipped that way waits for
the next emission on every machine. An id in the table whose object is no longer an anomaly (a released
zone's id reused) is dropped with `![xrRazom][AnomalySync] dyn anomaly id … not a zone`; vanilla would
call `enable_anomaly` on it, which faults in `CScriptGameObject::EnableAnomaly` and leaves busy hands.
What releases such a zone is not known.

**Zone layers: `ANOMALY_ZONES_SYNC`** (World). Only the anomaly-field binder layers, `u16 count, {u16 id,
u8 layer}`, from Lua `xrr_collect_anomaly_zone_states` through `xrr_world_send_anomaly_zones_sync`. The
host sends it 3 s after `emission_end` / `psi_storm_end` (`on_emission_end_sync`) and 2 s after its own
`actor_on_first_update` (`on_arrival_sync`), because an arrival re-rolls the layers. The peer applies
through `OnAnomalyZoneLayer` → `try_zone_layer`, else queues it, retried every 2 s for 120 s. A joiner
needs no layer bulk: `anomaly_zone_binder:save` writes `cur_layer` into the binder's client data, which
the cut carries. Torrid zones keep `JOIN_TORRID_ZONES` (animator time, a dimension `EZoneState` lacks);
the campfire flame stays on the interact channel.

### Lamps and cars

Lamps and cars keep their `JOIN_DESTROYED_OBJECTS` entry: a broken lamp re-lights from its saved health,
and a car keeps `b_exploded`. Cars also keep their join state (engine and lights have no CSE field).
`VEHICLE_DAMAGE` edges are World ([vehicle_sync.md](vehicle_sync.md)).

## What the peer saves

The peer's saves hold the host's non-creature registry, with the host's flags. That is what lets a
cross-level transition skip the cut.

- Items in boxes, on the ground and in other non-player holders are saved. The peer's own moves keep
  `flCanSave` on (`sync/xrr_possession.cpp`), and a parented spawn into an offline holder sets no flag.
- Never saved: mirror and corpse records (and so their inventories), avatars and their gear,
  `WORLD_OBJECT_SPAWN` copies (`flNotSave`), and grenade copies.

## Decisions that stand

The world-wide ones (why rows, why not the host's save, why the whole registry) are in the
[overview](world_sync_overview.md#decisions-that-stand).

- **A live NPC's inventory is facts like any holder's.** Dropping its creations ("a snapshot owns it")
  once forced a peer-minted torch, two identities for one object, and a corrective snapshot after every
  restock.
- **Seed once, maintain by facts; never re-announce a box on its online edge.** A re-announce re-sends
  every item of a boundary box at every flip and needs per-peer bookkeeping. The cut is the seed; the
  a-life switch is the range gate, so no proximity scanner finds boxes.
- **`CONTAINER_OPEN` stays although the reply carries no items.** It triggers the host's resupply (vanilla
  resupplies on dialog, which a peer cannot), the parts look, the money and the trade profile, and it is
  the barrier the peer's trade window waits on.
- **No peer sweep of ejected items.** Releasing the peer's ejected copy is what made the host's next fact
  miss. An item a mirror's own AI drops stays a peer-only ground item; that is the mirror-AI gap, not a
  reason for a sweep.
- **Debris stays off rows.** The host decides whether a piece is saved only at its next `ClientSave`:
  `NotificatePart` gives it `SetAutoRemove` (→ `SetNotNeedSave`) only if its visual has an autoremove
  section. A row written before that would arrive as a saveable record, its `source_id` would hide the
  piece on the peer, and a split copy would need `flSpawnCopy` stripped and a per-index split bone.
  Vanilla MP broadcasts debris and never persists it. `WORLD_OBJECT_SPAWN` carries no CSE state: anything
  persistent rides rows, so there is one source of truth.
- **Fixture se data: wrap `_G.se_save_var`, nothing else.** The store is a plain Lua table the engine
  touches only at save and load. A `__newindex` metatable fires only on new keys and proxy tables change
  what `pairs` returns to every mod; a periodic scan-diff costs world size; a save-seam capture is minutes
  late. No GAMMA mod localizes `se_save_var`. The accepted hole is a mod that mutates a fetched sub-table
  in place and never writes it back; `XrrWorld():MarkSeObjectDirty(id)` is its one-line escape hatch.
- **`SE_MUTATE` is a sentinel on `WORLD_FIXTURE`, not on `ITEM_STATE`:** it rides the same stream as the
  creation rows, so a mutation never overtakes the creation it mutates, and `ITEM_STATE` resolves inventory
  items with a mask codec that has no opaque blob for a non-item. Items and creatures are not fixtures; a
  second writer for an item's keys would be two sources of truth. The change gate compares with the last
  *sent* value, so a mod rewriting identical state costs no wire.
- **A mod binder that crashes on a missing se table is a delivery bug.** Fix the carrier; no nil-guard in
  the binder.
- **Zones: replicate the whole engine state, not "is it enabled".** That makes blowouts coincide and covers
  map-placed zones a mod toggles. With generation gated on the peer nothing can emit a competing
  `GE_ZONE_STATE_CHANGE`, so there is no apply-verify loop (one was written and reverted). No Lua in the
  apply path (the Lua wrappers are one-line calls into C++). A fixed-size section crc, not a string. No
  sub-state timer sync: `m_iStateTime` stays local, parity is per transition. Vanilla's
  `dyn_anomalies_update` runs on the host, so a zone the host wrongly enables is the peer's too: parity
  means both machines agree, even when wrong. The peer keeps no `dyn_anomalies` table: DAO's id
  classification falls back to its own `vanilla_anomaly_cache`, and a peer save is not a supported load.
- **Restrictors join the NPC model.** Running `xr_logic` on both machines against two different
  `db.actor`s let a peer close a host gate (a `{-info}` latch) before the host's spawn ran. The peer cannot
  simply switch restrictors off, because presentation schemes act on its own actor.
- **Condlist effects are positional** (the audience), never triggerer-only (that misses the timer-, info-
  and signal-fired majority) and never broadcast (that teleports bystanders). Scheme-internal effects
  (`sr_cutscene`) run on every machine that applied the section, and the host must run every
  signal-emitting scheme or `on_signal` chains never advance.
- **`LOGIC_SECTION` is the old door row widened**, not a second "scripted section" row. **`RESTRICTOR_EFFECT`
  is a new row:** `WORLD_EFFECTOR` is broadcast-only, `TELEPORT_ALL` covers one effect, and the avatar hit
  relay downs before it kills. Its codes live in Lua, because the engine never branches on the effect.
  Effectors stay broadcast: in the base game every effector paired with a condlist effect is info- or
  timer-fired. New Storylines needed its own gated effects (`xrr_patch_new_storylines.script`).
- **Off-path artefacts ride the prop channel, not a smoother `ARTIFACT_POS` correction.** Nothing drives
  the peer's copy of an artefact without a path, so a correction fights a free body; replay is what props
  and cars already do. Every parentless off-path artefact (dropped, thrown, non-detector) is therefore a
  world item like any other dropped `CInventoryItem`.
- **The host decides the artefact split.** A replicated path waits on the peer until its artefact is
  online, so a peer testing the path itself would disagree for a while, and `apply_kinematic_interp`
  drops any entry that fails `is_physics_prop`, leaving the artefact with no pose channel at all.
- **One sender rule for the kinematic ring** (`XrrMotionGate`), shared by cars and props: displacement
  above the peer's re-apply epsilon over a trailing 3 s window. See
  [vehicle_sync.md](vehicle_sync.md#decisions-that-stand) for why not velocity or the instant reading.
- **The very-far prop band (~3 Hz, beyond 50 m) steps.** Its 333 ms gaps are past what the ring learns,
  fast or slow; accepted as level of detail.
- **Ground items are not host-owned on the peer** (`host_owns`, `sync/xrr_entity_release.cpp`, which
  counts only non-items in `s_row_owned`). The peer keeps no id set for them, and one would be a new
  id-keyed registry with the recycled-id hazard for little gain. The one destructive ground sweep,
  `release_item_manager.clear`, is switched off on a peer (`xrr_patch_client.script`).

## Log lines that prove it

Host:
- `[rows] cut for peer N: R rows + S se blobs + F client flags, raw … -> rtc … B; serialize … ms, compress … ms`, then
  one line per level, `filtered roots: …`, `refresh: N live objects in X ms, 0 load/save mismatches;
  largest row B (section)`, and `cut -> peer N: … send rate …`.
- `Sent WORLD_CREATE + actor snapshot to peer … cut=0|1`: `cut=0` on a transition.
- `[creation] sent N roots (R rows, B B); skipped: …`, once a second during activity.
- `[sestore] mutate -> peers: N ids (B bytes)`.
- `[zonestate] join bulk: N zones (C chunks) -> peer`.
- `[idspace] STATIC_RELEASED: id=… section=…`.

Peer:
- `[rows] rx BEGIN: codec=rtc`, then `rx complete: R rows + S se blobs + F client flags, … crc ok`.
- `[rows] peer build: N of N rows registered (0 unknown section, 0 orphaned, 0 ids taken, 0 story
  duplicates) …, F client flags queued, …`. The `rx` and host counts are the flags table's entries,
  scope-only ones included; `queued` counts only entries with client flags left.
- `client flags: id=… sec=… attach to … -> attached=1` for each attach applied.
- `[worldseed] deferred blobs flushed: N stored, M orphaned`.
- `[creation] created: id=… parent=…, N children (K skipped)`, `created online: … into …`, `already held —
  kept`.
- `[diag] ItemState id=… -> held with its parked row`, and `held=` in the item-state census.
- `[sestore] mutate applied: id=… sec=…`.
- `[zonestate] queued id=… (offline)`, `apply id=… (on spawn)`.
- `[idspace] STATIC_RELEASED: n/m applied`.

Warning signs: `rx FAILED`, `WORLD_CREATE without a complete cut`, `reserved here with no entity and no
lease, refused`, `not taken — …`, a non-zero `ids taken` or `story duplicates` in the build line,
`ItemState … refused` outside the first seconds after a load, `mutation gave up`, `section crc mismatch`,
`fact dropped, this is a divergence`, `never landed — N held states discarded`, and any `still waiting
after N s on …` from a park (creation rows, squad rows, ground spawns, world objects): it names what the
wait is on and repeats once a minute while it lasts.

## Known gaps

Each needs rare conditions. None has been seen to cause a visible problem in a test session. † = the
path exists but has not been seen in-game.

**Rows and the stream**
- **An se blob over 64 KB** breaks the whole cut: its length field is a `u16` (`xrr_write_se_blob_field`).
  The same field in a creation row drops the rest of that message (`entry … malformed`), and in an
  `SE_MUTATE` desyncs the batch.
- **The drain at the cut sends at most 128 roots,** like any tick. The rest go out after the cut, in later
  ticks.
- **When the drain skips a queued row,** the state the host held back for it is never sent.
- **The dropper's exclusion is popped before the entry is written,** so an entry that then has no rows or
  is over the cap still consumes it.
- † **A parked entry whose root gets no release message** outlives the root's release on the host. An
  online parentless non-item with no spawn id may be one: whether the host voices its release was not
  traced. The entry then waits until the next rows cut or session end.
- † **A child claimed in the offline path** stays free in the generator until it is registered, after the
  root's registration in the same apply. A peer's fresh mint draws from its lease pool, never a host id;
  only with the pool empty (none granted yet, or `lease pool DRY`) does `xrServer::PerformIDgen` fall back
  to the generator's own free ids, and a mint run inside that window (from the root's registration
  callbacks) could then take the child's id.
- † **An online client-slot wait has no bound:** a creation row into an online parent, or a ground
  `ITEM_SPAWN`, waits for as long as an old client object holds the id or a child id.
- † **Held states replay when the entry lands,** possibly ahead of an `ITEM_MOVE` for the same id that is
  still pending.
- **A root the peer already holds** gets its children's flags queued, not its own.
- † **The cut's deferred item m_data half** applies after the world goes live (`flush_pending_blobs`,
  m_data only; the build applied the se half). A live state carrying the `m_data` pair drops the id's
  deferred blob, but one without it (a host past its 30 s prime ceiling) lets the cut's older m_data
  half land after it.
- **An all.spawn static carrying mod se data at a join** is carried by the sidecar; the positive case has
  never been seen in-game †.

**Item facts**
- † **After a landing into an online parent, the replay still queues a client-spawn replay** (`applied,
  queued for the client spawn`) for fields that were in fact baked into the spawn; it re-applies the
  same values ([item_sync.md](item_sync.md#the-snapshot)).
- † **An already-held online root does not register its missing children,** so their held states are
  replayed and refused.
- **`ITEM_MOVE` carries no section,** so a move can move a stale copy of another item at a recycled id.
- **A peer drop at a host-held id of another section** destroys the dropper's item.
- **The peer's client-flags queue is cleared on a cross-level `LOAD_LEVEL`.** A join carries a host pin in
  the cut; after a same-level reload or a save load the pin reaches the cut only if the host has pinned
  the item again before the cut is built (vanilla does not save it) †.
- **A quest spot on an item an NPC carries** loses its marker on the peer when that item is released there.
  It comes back at the next join.
- **A phantom item on the peer** (one the host does not hold) is not swept when the box opens. It is
  corrected only when the peer acts on it.
- **A host se var write on an item held offline** never leaves the host. A ground item is not in this
  gap: once announced to peers (`announced_ground`, `sync/xrr_item_facts_host.cpp`) its state goes out
  while it is offline too, and before that its online `ITEM_SPAWN` carries it †.
- † **Parented parks for one id can pile up:** `xrr_park_parented_spawn` appends without looking for an
  entry already parked for the id, from a parented `ITEM_SPAWN` and from a parked ground spawn that a move
  sends into a holder (`retarget_parked_spawn`).
- **A host-actor item put into a box between the cut and `CLIENT_READY`** may be missing on the joiner (not
  traced).
- **Peer trades never change the host trader's money.** The reply's money value hides this.

**Fixtures, releases and ownership**
- **A peer's write to a fixture's se data** stays local until the host's next mutation replaces it.
- **`dynamic_items_by_level`'s fallback is inert on a peer** because `unlocalizer_xrr_game_setup.ltx`
  promotes `world_itm_info` to a module field that `xrr_patch_game_setup.script` reads. If a pack renumbers
  the level graph, patch it there.
- **A peer mod that releases ground items** releases host items on the peer, which are then gone there:
  only `release_item_manager` is switched off.
- **A peer squatter eviction erases a parked stash spot,** because the forget runs before the host gate.
- † **A lamp killed while its `WORLD_OBJECT_SPAWN` is parked lands lit:** a `DESTROYABLE_DESTROY` for an
  absent object is dropped.
- † **Physics state that settles while a `WORLD_OBJECT_SPAWN` is parked is not replayed,** so the copy
  lands at the spawn pose.
- † **A split copy whose source is itself parked is skipped** (`WorldObject split copy … skipped`).
- **Evicting a host-named occupant is not flagged as an id-space break.** `xrr_release_squatter` refuses only
  this peer's own actor and items, host creatures and avatars; it evicts a world static or an item parented
  to a mirror or avatar with the same `id collision, releasing the local squatter` line as a genuine
  peer-local mint.
- † **A peer between the cut and READY can keep a parked NPC bolt fact past its holder's release.**
  `ITEM_SPAWN` has world reach, but `ENTITY_RELEASED`, which runs `xrr_release_bolts_of`, has ready reach.
  If the bolt's id is then reused, the parked fact evicts the new occupant when its holder lands (the
  holder's row still in the cut bulk, or another creature at the holder's id).

**Debris, helis and zones**
- **A joiner sees no debris and no hull** from a break or a car explosion since the host's last save (a
  timed piece never), unless the piece goes offline and online again on the host. It sees no hull and no
  wreck of a heli that exploded before it joined.
- **A joiner never gets a split copy.** Its source arrives with the part missing when the source was online
  on the host at the cut, and still whole when it was offline and the host has not saved since. A copy whose
  source is not live on the peer is skipped.
- † **A split copy the peer's own a-life takes offline and back online** before a peer save keeps
  `flSpawnCopy`, finds no source or no parked shell in `CPHSkeleton::Spawn`, and is drawn whole with no
  physics shell.
- **A heli's pending explosion or death edge can be lost** on the peer (cosmetic). † An online peer heli
  under a host teleport; † peer helis running their own movement briefly at session end; † `se_heli:on_unregister`
  running one `xr_logic` setup on a peer release.
- **A door's `LOGIC_SECTION` parked while the door is offline on the peer** is lost at a cross-level
  transition.
- **Zone layers carry no section crc,** and the peer's queue keys on the id for 120 s.
- **Runtime `ZONE_STATE` leaves no log line** on the host send (`xrr_on_zone_state_switch`) or the peer's
  online apply (`XrrZoneStateSync::handle`); only the queued and on-spawn applies and a section crc
  mismatch log.
- **The host keeps a visual for a disabled toxic anomaly** after enable → disable (host-side vanilla render
  path, seen once, cosmetic).

**Loose bodies in motion**
- † **Not run in-game:** a prop pushed slowly by script or by an avatar, a dropped or thrown off-path
  artefact (verified: hovering cars, DAO's moving artefacts), and whether a resting scene's `PHYS` and
  `VEHICLE_STATE` rates match the rates before the motion gate.
- **A body that starts moving slowly** is picked up only once it drifts 10 cm from its CSE position: a
  one-time step, not a recurring one.
- **A pure bob slower than ~3 cm/s peak** settles at its turnarounds and steps when it wakes.
- **The distance bands count host emit ticks,** one per frame below 60 FPS, so at a low host frame rate
  the far band's gaps stretch past 150 ms and step like the very-far band.
- † **A host artefact that gains a patrol path while tracked as a prop** stays on the prop channel until it
  settles and retires (the classification is cached per object), while `ARTIFACT_POS` starts for it too.
- † **A peer copy that still holds a patrol path the host's artefact lost** (a third player's copy after
  a pickup and drop) follows that path while the host's body rests: no channel carries a resting
  off-path artefact until it is displaced on the host. `ARTIFACT_POS` used to correct it.

**Restrictors**
- **Physics-object logic** (`ph_door`, `ph_idle`, `ph_button`) still runs on both machines (the open design
  linked above).
- **`end_final_peace`** teleports the other players mid-video.
- **A respawned peer's new avatar** is not in an audience recorded before it; a dead peer still in one is
  relayed to.
- **Quest NPC logic and task functors** still act on the host's actor (`ht_npc_set_visual`).
