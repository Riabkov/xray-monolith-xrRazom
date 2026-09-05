# Per-item state in top-level `m_data` keys: declared riders on the `se_object` carrier

Design doc, rev 5 (2026-09-05). Status: **awaiting re-test.** Rev 3 was verified host + 1
peer on GAMMA — exo power/PSU and meat spoil timers persisted across a save reload and a
level transition — but rev 4 changed the blob's wire form and rev 5 the carrier's seams,
so that evidence does not carry: §7 has to be re-run, G1–G17 all outstanding.
Closes [issue #42](https://github.com/Riabkov/xray-monolith-xrRazom/issues/42).
Lands on `feat/item-mdata`, stacked on `fix/gamma-mags-redux`, so the carrier and the
patch's collapse (§5 item 3) are tested in one session against the tester's build. Two
commits on that branch: the carrier, then the patch — a structural fix and a mod patch
never share a commit.

Rev 3 changes, all from the pre-ship audit the rev 2 §4.3 asked for: the prime fires
**only from `actor_on_update` in a live session** — never from inside a capture or an
apply — because the `save_state` registry is not alias-only (§4.3); the declared set is
appended for `CSE_ALifeItem` entities only (§4.2); an undeclared inbound key is dropped
with one warning rather than stored as an orphan (§4.3); the peerless host sets its
baseline to nil instead of polling (§4.4); the session reset rides `xrr_register_cleanup`
(§4.6).

Rev 5 changes, from the second PR review — every one a place where a complete set could
be stated by a machine that does not hold the truth, or before it has primed: the poll
baseline is seeded by every apply, whether or not the item is in this inventory (§4.3,
§4.4); the MUTATE relay forwards the peer's diff instead of re-reading the entity (§4.3,
G15); the host holds CLIENT_READY until it has primed, 30 s at most (§4.3, G17); an ADD
for an item the avatar already holds applies the peer's blob (§4.3); the matcher-only
intents capture through `matcher_of`, no blob by construction (§4.3); inbound state
applies capture no local blob — the diff's replaces it or the field is absent (§4.2);
the writer gives the wrapper set depth
9 so values keep their 8 (§4.2); the session reset also zeroes the poll throttle (§4.6);
and Mags Reloaded's keys are declared from the module's built-ins, not the Redux patch
(§5).

Rev 4 changes, from the PR review: all declared entries share **one** `"m_data"` pair
carrying the complete set, rather than one nil-bearing pair per key — same delete
semantics, 11 B/item instead of 80–142 (§3), and a plain map instead of the
array-of-pairs workaround; every declaration is gated on its mod's module global, the
built-in three included (§4.1); `store` no longer mints a mod's table to hold a nil
(§4.3); and the holder-states-it rule is enforced where the ITEM_INTENT MUTATE relay
could broadcast a host-side wipe to a third machine (§4.3, G15).

Rev 2 changes: the prime is keyed on the `m_data` table's identity, not the session (§4.3);
absent declared entries propagate deletion (§3, §4.3); the ejected corpse magazine rides
the container creation seam, no extra broadcast (§4.5, G10); value depth is 8 everywhere;
the host poll is gated on peers being present.

No new `XrrMsgType`, no protocol bump, no sidecar bump. One new Lua module, ~50 lines
of C++ in `xrr_item_se_data.cpp`, and the contents-mirror half of
`xrr_patch_mags_redux.script` collapses into a three-line declaration.

Canonical values read at source 2026-09-04: PeerDb sidecar carries the blob as opaque
bytes since v5 (`player/xrr_peer_db.cpp:262`); the item drain is
`xrr_tick_pending_parts_resync` (`net/xrr_item_intent_send.cpp:627`), fed by
`xrr_enqueue_parts_resync` (`:614`), with ownership decided by `xrr_actor_owned_item`
(`:362`) and `xrr_host_container_held_item` (`:392`). `net/xrr_net_manager_send.cpp` no
longer exists — every reference below that named it means this file.

---

## 1. The gap, in one paragraph

`xrr_item_se_data.cpp` captures per-item Lua state by rooting at
`alife_storage_manager.get_state().se_object[id]` and shipping every string key under
it (`push_se_object_for_id`, `xrr_write_item_se_data`). A second family of mods keeps
the same kind of state one level up and one index over: `m_data.<key>[id]`, a
module-local table aliased into `m_data` by `save_state`, pruned in
`server_entity_on_unregister`. Same save blob, different index. The carrier never looks
there, cannot be widened to discover it (see the issue — `m_data` is full of id-keyed
tables that are not per-item), so the state is silently absent on a peer after every
reload and after every transfer between machines.

The precedent is base `bind_item.script`: `item_remaining_uses` / `item_condition` are
the identical shape and are not broken only because both ride dedicated wire fields.
That does not scale; this design is the generalisation.

## 2. Investigation results

### 2.1 The class, with the in-play verdict per row

The issue's storage-shape enumeration stands. What was still open was whether each row
is a *live* symptom or degrades gracefully. Read against the winning MO2 copy of each
script (`profiles\G.A.M.M.A\modlist.txt` is stored highest priority first — the rule
`lib/xrr-gamma.ps1:231` also relies on):

| `m_data` key | Winning copy | Live symptom on a peer | Declare |
| --- | --- | --- | --- |
| `device_condition` | `447- FDDA Redone` (over Beef's NVG and vanilla; the three differ only in whitespace around `dev_condition`) | **No.** `device_binder:update` restores `dev_condition[id]` on first update only if present, then overwrites it from `obj:condition()` every tick. The peer's device condition already arrives on `XrrItemSnapshot.condition` (join bundle, every transfer) and tracks live via `INV_F_CONDITION` — the condition-set bridge at `xrr_item_intent_send.cpp:686` names battery drain explicitly. The table restores what the item already holds. | **No** — pure cost: every device in the inventory would re-sign each poll while draining. |
| `cond_t` (Artefacts Reinvention) | single copy | **No, except mint-on-look.** First update (`zz_item_artefact.script:136-158`): no entry and `condition < 1` → adopt the live condition; entry and `condition >= 1` → restore. A peer spawns every artefact with the host's live condition (`inventory_item.cpp:368` reads the CSE, our spawn writes it), so it adopts. The randomiser only fires on `condition >= 1`; the roll range is 29–44 %, so a host-rolled artefact never reads 1.0. The residual is an artefact **nobody has rolled yet** (a stash the host never opened): the peer that looks first rolls locally on a host-owned item — the same class as `item_parts.evaluate_parts`, closed for parts by the ownership gate in `xrr_patch_client.script:425`. | **No.** Optional mod-specific follow-up: gate the first-update roll to `parent == actor`, mirror of the evaluate_parts gate. |
| `exo_devices` (Powered Exos) | `G.A.M.M.A. Armors repair like WPO` (line 398) beats `47- Powered Exos` (line 760); both copies keep the table identically (`set_data` validates `supply` against the ini cache, then stores) | **Yes.** `power` (0–400) and the installed PSU have no engine field. After a peer reload `init_data` mints `power = 0`, `exo_charged()` is false, the peer is speed-capped by `slow_player` until it finds a battery. | **Yes** |
| `mark_switch_current_marks` | `410- 3DSS for GAMMA` (line 186) beats `409- Mark Switch` (line 189); same table, 3DSS adds upgrade-refresh hooks | **Yes.** Pure Lua state; reticle resets to mark 0 per weapon. Cosmetic. | **Yes** |
| `expiration_table` (Meat Spoiling) | `ilrathCXV's Meat Spoiling Timer in Tooltips` (modlist line 246) beats `349- HF Expansion` (494) | **Yes.** The peer's table is empty every session, so its meat never ages — `PEER_PERSISTENCE.md:126`. `tick_expiration` has one live driver, `actor_on_first_update` (`:187`; the `actor_on_update` caller at `:51` is registered nowhere), and `actor_on_item_take` re-mints at **full** duration on re-pickup, so a rejoin resets the clock. Ageing is timestamp-based (`duration -= curr - last_update`), so a session that restores the entry after its tick defers ageing rather than losing it. | **Yes**, plain. This lifts the exclusion in `xrr_actor_pstor_ownership.md:525` — that finding refused *per-peer* persistence for an objective item property and asked for host authority; per-entry ownership by the holder is that, so the key belongs here rather than in the peer manifest. |
| `mags_storage` (Mags Redux, tester-enabled) | three byte-identical folders, all disabled here | **Yes** — `docs/gamma/mods/mags_redux.md` §4. | **Yes**, declared by its patch (needs an apply hook, §4.3) |
| `pouches` / `speed_loaders` (GAMMA Mags Reloaded 1.05, tester-enabled) | re-extracted 2026-09-04 to `D:\GAMMA\mods\GAMMA.Mags.Reloaded-1.05`, disabled in the profile like Redux; `docs/gamma/mods/mags_reloaded.md` §3.1 | **Yes** — the pouch or loader item is released at install and exists only as the entry; gone after a peer reload. Shape re-read at source: `mag_pouches.script` keeps `pouches[outfit_id] = { section, cond }` (`:148`, aliased in `save_state :213`, pruned `:230`); `speed_loaders.script` keeps `speed_loaders[weapon_id]` (`:245`, `save_state :334`, unregister `:342`) and hand-carries the entry across a clone id (`migrate_loader :274`) — the old id's unregister prunes both machines and the new id sits in the actor's inventory, so the poll voices it. Direct table writes, no setter at all. | **Yes**, from the Mags patch alongside `mags_storage`; no hook, and declared by module presence so they stay inert while the mod is disabled |

So the class in play is three mods, all GAMMA (five keys once Mags Reloaded is counted). `item_device` stays a *shape* member —
the enumeration was right — but is not a symptom, and the design must not pay for it.

### 2.2 Facts the design leans on

- **Every member aliases, none rebuilds.** All five `save_state` bodies are
  `mdata.<key> = <local table>` and all five `load_state` bodies are
  `<local> = mdata.<key> or {}`. After a fire in either direction `m_data[key]` *is* the
  mod's live table, so reading and writing through `m_data` reaches the mod. Before the
  first fire it is not: a host that installed the mod and never saved has
  `m_data[key] == nil` while the mod holds entries. `xrr_peer_mdata` already solves this
  on the peer with one `save_state` fire (`xrr_peer_mdata_prime`, fired from
  `sync/xrr_peer_pstor.cpp:1068` for a first-time peer, and inside `apply` otherwise).
  The host has no equivalent today.
- **Every member writes through a setter that stores a fresh table**, except the
  scalar ones. `exo_devices`: `get_data` returns `dup_table`, `set_data` stores the
  caller's table; `manage_drain` rewrites the worn exo every 400 ms. `mags_storage`:
  `get_data` copies out, `set_data` stores the caller's table; `prep_weapon` rewrites the
  weapon on every shot. `current_marks`: a number, on keypress. This is why a
  content-signature poll works and an identity poll *almost* works (§4.4).
- **Setter side effects on apply.** `exo` `set_data`: drops an unknown `supply` — inert
  for data the other machine validated already. `mark_switch`: none. `mags`
  `set_data`: re-aliases `carried_mags[id]` when the magazine is in the vest — the one
  real hook. `cond_t` is not declared.
- **`cond_t` hand-carries between ids** (`zz_item_artefact.script:32-39, 77-84`): the
  old id is released on the same call, so `server_entity_on_unregister` prunes both
  machines. Not declared anyway, so the double-write concern in the issue is moot for
  rev 1; if it ever is declared, the unregister prune closes it.
- **Both roles already apply the peer's blob into local Lua.** A peer's
  `MUTATE(SE_DATA)` reaches `xrr_mutate_avatar_item` (`sync/xrr_possession.cpp:1603`)
  → `xrr_apply_item_refresh` → `apply_se_data_to_cse` (`:64`). So the host will write
  `m_data[key][avatar_item_id]` for a peer-held item. That is the desired state: when
  the peer drops or hands the item over, the host's capture-at-transfer reads it — and
  it is what makes the relay in §4.3 safe when it lands, and unsafe when it does not.
- **Every capture funnels through `xrr_capture_item_se_blob`** (`xrr_item_snapshot.cpp:130`,
  `xrr_world_items.cpp:666`, `xrr_world_seed.cpp:124/227/909`,
  `xrr_item_intent_send.cpp:665`) and every item apply through
  `xrr_read_item_se_data`. Two functions to change; no channel enumerates keys.

### 2.3 Measured: what a poll costs

LuaJIT 2.0.4 (the engine's own), `scratchpad/poll_bench2.lua`, worst case: an
inventory of 150 items where *every* item is a 60-round magazine record, four declared
keys, one full pass:

| Strategy | Per pass |
| --- | --- |
| content signature, sorted keys + `tostring` per element | 22 300 µs |
| content signature, `table.concat` for arrays, unsorted `pairs` for the rest | **450 µs** |
| identity compare (`rawequal` on the stored table / scalar) | 6 µs |
| walk every declared table wholesale (4 200 entries) | 437 000 µs |

A whole-table walk is out — `mags_storage` alone holds a record for every weapon and
magazine ever looked at. The bounded walk with the cheap signature is 0.45 ms *worst
case* once per second, typically an order of magnitude less; no rotation is needed.
The naive signature is the trap: sorting per level is what made the first attempt
50× slower.

## 3. Shape

**Declaration, not discovery — riding the existing carrier.** A declared key's per-id
entry travels *inside the same se blob*, under a reserved key, so every channel that
already carries the blob carries it unchanged: `XrrItemSnapshot` (container, trade,
gift, join world items, ITEM_INTENT ADD), the PeerDb `se_data_blob` sidecar, the join
seed, `ITEM_STATE(SE_DATA)` host→peer and `MUTATE(SE_DATA)` peer→host.

Wire form of the blob is unchanged: `u16 count, [key][value]*`. All declared keys share
**one** pair, whose key is the reserved string `"m_data"` and whose value is a table of
the entries this item actually has. That table is the item's **complete** declared set,
so a declared key missing from it is a delete — which is what makes a sender-side
deletion reach the other machine, and what the additive `se_object` path never could.

The alternative — one `"m_data:<key>"` pair per declared key, an explicit nil for the
absent ones — says the same thing and was the first shape, but it pays the key string
per *key* rather than per *item*: `m_data:mark_switch_current_marks` alone is 35 bytes
on every blob whether the entry exists or not. Measured against the real key set that is
~80 B/item with the three built-ins and ~142 B with all six, versus **11 B** for the
aggregate (2 len + 6 key + 1 tag + 2 count) — and it grows with every future
declaration, on the join world-items walk, every container snapshot, every trader's
stock, the PeerDb sidecar on disk. The aggregate also drops the array-of-pairs
workaround the per-key form needed (a Lua table cannot hold a nil value), so the capture
is a plain map and the apply is one call per item instead of one per key.

Once anything is declared, no item blob is empty, so the `has_se_data == 0` fast path
stops applying to items. With nothing declared — no such mod installed — the capture
returns nil and the cost is exactly zero.

Ownership is the drain's existing rule, per **entry**: a peer voices only items parented
to its own actor; the host voices its own and box/corpse items
(`xrr_item_intent_send.cpp:652-666`). Nothing about a top-level key is host- or
peer-owned wholesale, which is why the world manifest (wholesale replace, host writer)
is the wrong instrument — it would delete every entry for a peer's own items.

## 4. Design

### 4.1 The Lua module — `xrr_item_mdata.script`

Sibling to `xrr_peer_mdata.script` and `xrr_world_mdata.script`; shares their codec
(`xrr_mdata_encode` / `xrr_mdata_decode`, depth 8, CTime-safe).

```lua
-- Per-ITEM m_data keys: m_data[key][item_id] = <plain data>. Each entry rides the
-- item's se blob; ownership is per entry (the item's holder), never per key.
manifest = {}

-- The mod-author route. Unlike the peer and world manifests — plain arrays an
-- integrator edits — a declaration can carry a hook, so this one is a call.
-- `apply(id, value)` runs after the entry is stored, for a setter with side effects.
function declare(key, opts)

-- …and in on_game_start, each behind its module:
if item_exo_device then declare("exo_devices") end
if z_mark_switch   then declare("mark_switch_current_marks") end
if meat_spoiling   then declare("expiration_table") end
```

Two exported functions, called by C++ only:

- `xrr_item_mdata_capture(id)` → a map `{ [key] = encode(m_data[key][id]) }` of the
  entries this item **has**. `nil` — never an empty table — when nothing is declared,
  outside a session, or before the prime: an empty map is the statement "everything
  here is gone", so silence has to be spelled differently.
- `xrr_item_mdata_apply(id, set)` → for **every** declared key, ensure `m_data[key]` is
  the mod's live table (§4.3) and write `set[key]` decoded — nil where the sender did
  not carry it, which is the delete. Runs each declared `apply` hook with the same
  value and seeds the poll baseline for `(id, key)`.
- `xrr_item_mdata_manifest()` is **not** needed: C++ never sees the key list; the two
  calls above bound the channel from the Lua side.

Wiring: its own `on_game_start()` (convention 2 in the patch-wiring note) — nothing
wraps a shared symbol. Every declaration sits behind a check for the owning mod's
module global, the built-in three included: a key declared for a mod this install lacks
taxes every item blob for nothing, and at file scope those globals are not loaded yet.
`xrr_patch_mags_redux.script` declares the same way from its `install()`.

### 4.2 Capture (C++)

`xrr_write_item_se_data` today returns early when `se_object[id]` is absent. It must
not: the declared part is independent of the se_object part. New shape:

```
count_off ← w_u16(0)
if push_se_object_for_id: walk as today, ++count each
xrr_item_mdata_capture(id) → table? pstor_write_lua_str("m_data");
                                    pstor_write_value(set, 8); ++count
                             nil?   nothing
patch count
```

Depth 8 on both sides — Lua pre-encodes to `MAX_DEPTH` 8, and a shallower writer would
truncate what the encoder kept. `xrr_capture_item_se_blob` keeps its `size > 2` test; it
simply never trips for an item once a key is declared (§3).

**Items only.** The pair is appended only when `alife->objects().object(id, true)` is a
`CSE_ALifeItem` — the same cast `xrr_mark_se_object_dirty` makes to route a write to the
item channel. The seed captures fixtures through this very function
(`xrr_world_seed.cpp:124/227/909`), and a fixture id never indexes an item-keyed table,
so without the class check every fixture in the join seed would pay for one.

Cost per captured item: one pcall and N table lookups. A 100-item container snapshot
pays ~100 µs more, plus 11 B per item on the wire (§3).

### 4.3 Apply (C++ routing, Lua storage)

`xrr_read_item_se_data`: the reserved key `"m_data"` goes to
`xrr_item_mdata_apply(new_item_id, set)`; everything else goes through `se_save_var` as
today. `ApplyingGuard` wraps both — the se_save_var wrap's dirty-mark still drops during
an apply, and the poll (§4.4) never runs inside one.

`xrr_apply_se_blob_replace` is untouched: it serves the fixture channel, and a fixture id
never indexes an item-keyed table.

**Only the holder may state a set.** Because the set is complete, a capture taken where
the entries do not live is a delete of all of them. Every cross-machine channel already
respects this — the capture side is the owner, and the receive side refuses facts aimed
at the local actor's inventory (`xrr_world_items.cpp` `resolve_fact_parent`,
`xrr_possession.cpp:1716`) — with two seams that needed naming:

- Three intents snapshot the *other* machine's item purely to name it (the peer's
  container detach and unload, and the trade BUY arm from both its senders — the
  container router and the trade seam; the routed take carries id + section only). They
  capture through `XrrItemSnapshot::matcher_of`, which leaves the blob empty by
  construction — a refresh added to one of those handlers later cannot state a set.
  (Rev 4 relied on their handlers passing `refresh=nullptr` and a comment.)
- The MUTATE relay **forwards the peer's diff as received** (`xrr_forward_item_state`)
  instead of re-reading the entity. A re-read is the host's own complete set, and when
  the mirror did not take the peer's diff — no avatar-held item, no CSE, or an empty
  blob, which `apply_se_data_to_cse` skips — it names none of the peer's entries: a wipe
  on every *other* machine. Forwarding also makes an empty blob a no-op at the receiver.
  (Rev 4 gated the relay on a bool from `xrr_mutate_avatar_item`, which only proved the
  entity existed.)
- **The host holds CLIENT_READY until it has primed** (`xrr_item_mdata_ready`, beside the
  post-transition settle hold in `dispatch_typed` / `replay_deferred_client_ready`). A
  same-level QuickLoad force-raises the dispatch gate before the first actor update
  primes the new table; a join served in that window carries no set, and the peer's
  silent post-join seed would then never fill it — a stash magazine reads empty until
  the host next touches it (G17). The hold has a 30 s ceiling: a `save_state` handler
  that throws leaves the module un-primed for good (and that host's own quicksave
  broken the same way), so past the ceiling the join is served without riders, with a
  log line, rather than hanging. 30 s because an honest GAMMA save-load already leaves
  the host un-primed for ~9 s of loading screen (measured 2026-09-05), and the ceiling
  must fire only for a broken prime. Known residual, same session: the world seed goes
  out with LOAD_LEVEL from the alife-load seam, before that prime, so seeded entities
  ship without their pair on a save-load rejoin; an omitted pair is no statement, and
  the join world-items walk, every container open and the online hook re-capture after
  the prime, so the exposure is a stale peer-side entry on an offline seeded item until
  it is next served. Not gated yet.
- An ITEM_INTENT ADD for an item the avatar **already holds** (a routed take) applies
  the peer's blob to the entity in the ADD handler, as the promote arm does through its
  spawn. Otherwise the host's Lua copy sits at its pre-transfer state until the peer's
  poll happens to voice it, and every host-side capture in between — a corpse search
  serve, the relay above, a host save — states that stale set. ADD only:
  `xrr_record_avatar_item` is also the MUTATE branch's record writer, fed from the
  PeerDb record, and an apply there would re-play a cached blob on every condition tick.

**Aliasing.** Before the first read or write of `m_data[key]`, the module fires
`SendScriptCallback("save_state", get_state())` on **both** roles (§2.2: the peer already
does this in `xrr_peer_mdata`; the host has the same hole for a never-saved game). The
fire is keyed on the **identity of the `m_data` table**, not on the session: a save load
assigns a brand-new table (`alife_storage_manager.script:266`) and the mods re-alias into
it through `load_state`, while the host's listening session survives the load. The module
remembers which table it primed and fires again whenever `get_state()` returns another
one — one comparison per call, no callback to depend on.

**The prime fires only from `actor_on_update` in a live session.** Rev 2 let a capture or
an apply trigger it; the pre-ship audit this doc asked for says it must not. All 265
`save_state` bodies in the GAMMA profile plus vanilla were read: the registry is not
alias-only. `surge_manager` / `psi_storm_manager` call `mgr:initialize()` and
`game.get_game_time()`; `hf_obj_manager` walks `game_objects_iter()` and calls every
wrapper's `save_data()`; `itms_manager` reads `db.actor:item_in_slot(6)` and iterates the
inventory; `warfare` walks squads; `xr_meet` walks alife objects; `item_radio` validates
its RF targets. The fire is a quicksave's registry fire and needs a live world — and on a
joining peer both a capture and an apply happen during Phase A, before the actor's first
update.

So, until the prime has run against the current table:

- `xrr_item_mdata_capture` returns **nil** — no pair at all. Omission is no statement, and
  every item apply path is additive, so the receiver's copy is simply left alone.
- `xrr_item_mdata_apply` parks the whole set in a module-local `pending[id]`; the prime
  flushes it into the freshly aliased tables through the same `apply_set` path, so the
  declared `apply` hooks run then. Parking the **set** rather than its entries is what
  makes a second set during the join replace the first: a delete that arrives after the
  value it deletes is not lost behind it, which the per-key form could not express.

A mod absent on this machine leaves `m_data[key] == nil` after the fire. `store` refuses
to mint the table to hold a nil, so a set that merely fails to name that key writes
nothing at all; only a real inbound entry creates an orphan, which the host's next save
carries and nothing reads. Accepted (the config fingerprint makes a script-only mismatch
rare), and the presence-gated declarations make it unreachable for the built-in keys.

**An undeclared inbound key is dropped**, with one warning per key per session, rather
than stored as an orphan table. The config fingerprint makes the two mod sets identical
and every declaration sits behind the same mod-presence check on both machines, so an
undeclared key is a bug worth a log line, not a save entry nothing reads. (Rev 2 accepted
those orphans; refusing is simpler and louder.)

**Hooks.** `mags_storage` declares
`apply = function(id, v) magazine_binder.set_data(id, v) end` — the mod's own setter,
which keeps `carried_mags[id]` aliased; it receives nil on a delete, which is what the
mod itself passes there. `exo_devices` and `mark_switch` need none.

**Baseline seed.** The apply records the entry's signature as "what the other side
holds", so the next poll pass does not voice it back. This is the whole echo story for
the poll — there is no flag, because apply and poll never interleave. It seeds
**unconditionally** — for an item outside this inventory, and before any poll pass has
run — because the poll voices an item it has no baseline for (§4.4). A set that arrived
parked before the prime, or for an item still inside a corpse, must be seeded, or that
item's later pickup would voice the copy this machine received over whatever the holder
has written since.

### 4.4 Change detection — the bounded poll

The Mags patch cheats by wrapping five setter aliases. A generic module cannot know a
mod's accessors; it polls. Measured (§2.3), the poll is cheap **because it is bounded
to what this machine may voice**, which is the ownership rule itself:

- every 1000 ms in a live session — on the host only while `XrrPlayers():GetPeerCount()`
  is non-zero, a listening host with nobody connected has nobody to voice to — collect
  the local actor's inventory ids (`db.actor:iterate_inventory` — `m_all`, so ruck, belt
  and slots);
- for each id × declared key: `sig(m_data[key][id])` vs the baseline; on change,
  update the baseline and call `XrrWorld():MarkSeObjectDirty(id)`.

`MarkSeObjectDirty` → `xrr_mark_se_object_dirty` (`sync/xrr_world_seed.cpp:167`) →
`xrr_enqueue_parts_resync` → the drain, which coalesces bursts over 100 ms, re-checks
ownership and voices `ITEM_STATE(SE_DATA)` / `MUTATE(SE_DATA)` with a *fresh* capture.
The poll is a signal that says "id touched"; C++ classifies, gates and voices —
exactly the contract `xrr_patch_se_store.script` already states for `se_save_var`.

**The baseline advances at detection, not at send — examined, left alone.** A voice can
still be dropped host-side: `xrr_rpc_player_sync.cpp:856` returns early for a MUTATE
naming only `SLOT|PLACE|SE_DATA` whose pid PeerDb does not know, and Lua cannot learn
that, so the entry stays stale on the host until the next change to it. It is not a hole
worth plumbing a confirmation for. That early return exists for the acquisition window
(`CInventory::Take` fires `MUTATE(SLOT|PLACE)` before `OnItemTake`'s ADD), and the ADD
that follows carries a **fresh** capture of the item, which restates the set. Outside
that window an unknown pid is real drift, and drift on any other field trips
`REQUEST_INVENTORY` → a full inventory resend with fresh blobs
(`xrr_player_sync.cpp:1096`). Making SE_DATA itself trip drift recovery would fire a
`REQUEST_INVENTORY` on ordinary pickups instead.

The item drain has no crc gate of its own (the seed channel's `s_se_last_crc` is for
fixtures), so the Lua signature **is** the change gate. It must therefore be a
content signature, not an identity check: `func_install_psu` mutates the very table
`init_data` just stored and calls `set_data` with the same identity, which an identity
poll misses until the next 400 ms drain rewrite. The cheap content signature (arrays
via `table.concat`, hash parts via unsorted `pairs`, depth 8 to match the codec) costs
0.45 ms worst case per pass and has no such hole. A same-content table re-created with
a different key order can sign differently and cost one spurious voice; it cannot miss
a change.

Bounds: one message per changed item per second at most, coalesced by the drain; a
weapon under sustained fire with Mags Redux costs the same as today's 700 ms debounce.

**First sight.** An inventory item with no baseline entry is voiced, not seeded: every
set this machine received was seeded at store (§4.3), so an unseeded item carries only
this machine's own entries — its own creation, whose entries nobody else can voice.

**Session edge.** On the first pass after the session goes live the inventory is
re-seeded **silently** (a `rebuild` flag; the baseline table itself persists, so entries
seeded by an apply for items outside the inventory survive it): the join walk has
already served the current blobs, and on the host every local item would otherwise fire
once. A mint that lands before that pass (Mags' empty-magazine mint, `init_data`) is a
deterministic default the other side would re-mint identically, so nothing of value is
lost.

**Idle host.** While a listening host has no peers the poll does not merely skip — it
arms the silent re-seed. Otherwise the first pass after a join would voice every change
that accumulated peerless, one message per item, when the join walk has already served
those blobs.

**Why not the alternatives.** A whole-table walk is 1000× the cost (§2.3). Setter
wraps need per-mod knowledge and are what the module exists to remove; a declaration
may grow an optional `touch` later, nothing needs it now. A C++ poll was weighed
against the promotion criteria in the Lua-first note: per-frame cost is far under
1 ms, nothing else in C++ needs the signature, and the signature is the mod-facing
contract — it belongs next to the manifest.

### 4.5 Ownership, per entry, both roles

| Machine | Voices live (poll) | States at capture (no poll needed) |
| --- | --- | --- |
| peer | its own inventory | its own items at ADD / drop / give |
| host | its own inventory | box/corpse contents at snapshot serve, ground items, join walk, corpse loot |

Residual: a host **player** editing a declared entry of an item inside a box a peer
has open (host ejects a magazine in a shared stash) is stale on the peer until reopen.
Adding "the container the host has open" to the host's poll set is a five-line extension
if a tester hits it.

Routed verbs: unload and drop write synchronously and the patch's broadcast carries the
result. Eject creates the corpse magazine and the mod writes its rounds from
`timer_eject_magazine` on the next frame; that magazine is a new entity the container
creation seam announces on its own, with a capture that reads the entry live. No extra
broadcast is added for it (review decision) — the ordering of that capture against the
mod's next-frame write is what G10 verifies.

### 4.6 Id lifetime, session edges, solo

- `server_entity_on_unregister` clears the baseline for the id — the mods prune their
  own tables there, bypassing every setter, and a stale signature against a recycled id
  would silently suppress the next voice (why `xrr_world_seed_forget` exists).
- Session end clears the baseline table, the parked `pending` entries, the warned-key set,
  the primed-table reference and the poll throttle (a rejoin inside a live VM must not
  spend its first second un-primed, capturing pair-less blobs into the sidecar) —
  through `xrr_register_cleanup` (`xrr_core.script:38`),
  fired by `xrr_session_cleanup` from `OnSessionEnd` / `OnSessionLost`. No `was_live` edge
  detection of our own. A change of the `m_data` table's identity mid-session (host save
  load) re-fires the prime and rebuilds the baseline silently, the same way the session
  edge does.
- Solo: the prime, the poll and the apply run only under `XrrIsHosted() or
  XrrIsConnected()`; the capture is reached only from session channels. Nothing is
  written to `m_data` outside a session, and a solo save gains no key. The declared-key
  list is logged at the prime rather than at `declare`, so a solo game — where every
  patch still installs — logs nothing at all (G8).

### 4.7 Compatibility

- **No protocol bump.** No message changes shape; the blob is opaque bytes on every
  wire it rides.
- **No sidecar bump.** v5 stores the blob opaque. Old sidecars simply lack entries.
- **Mixed builds** (should not happen; the handshake rejects most mismatches): an old
  build receiving the reserved key stores it in `se_object` via `se_save_var`, captures
  it back verbatim, and a new build on the other end routes it home. Nothing mis-parses.
- **The reserved key is not free to rename later.** The PeerDb sidecar stores the blob
  as opaque bytes, so once a tester has played a build the key is on disk; a rename then
  makes those pairs fall through `is_mdata_key` into `se_save_var` and write inert junk
  into `se_object`. Which is why the aggregate shape (§3) was settled before shipping
  rather than after the first batch of declarations.

## 5. Changes

1. `xrRazom/gamedata/scripts/xrr_item_mdata.script` — new, ~250 lines: manifest,
   `declare`, capture / apply / ready exports, prime, poll, unregister, session reset.
   The presence-gated built-ins declare Powered Exos, Mark Switch, Meat Spoiling and
   Mags Reloaded's `pouches` / `speed_loaders` (no hook; one patch per mod, and Reloaded
   has no verb patch of its own to carry them).
2. `src/xrGame/xrRazom/sync/xrr_item_se_data.cpp` — `xrr_write_item_se_data` no longer
   returns early on a missing `se_object` entry and appends the one pair
   `write_item_mdata_pair` collects (class-gated, §4.2, wrapper depth 9);
   `xrr_read_item_se_data` routes the reserved key; `xrr_item_mdata_ready` is the
   CLIENT_READY hold's predicate. Header comment gains the second family.
2b. The holder-states-it rule of §4.3, structural: `XrrItemSnapshot::matcher_of` and a
   `with_se_data` flag on `from_item` / `xrr_item_snapshot_of_se`
   (`sync/xrr_item_snapshot.{h,cpp}`, `sync/xrr_world_items.{h,cpp}`); the
   matcher-only intents in `sync/xrr_container_sync.cpp` and `sync/xrr_trade_sync.cpp`
   use it; `xrr_forward_item_state` carries the MUTATE relay and the ADD handler applies
   the held-item blob (`net/xrr_rpc_player_sync.cpp`); `xrr_mutate_avatar_item` /
   `xrr_apply_item_state` capture no local blob (`sync/xrr_possession.{h,cpp}`); the
   CLIENT_READY hold (`net/xrr_net_rpc.cpp`, `net/xrr_net_manager.cpp`,
   `net/xrr_host_transition.h`, the ceiling in `sync/xrr_item_se_data.cpp`).
3. `xrRazom/gamedata/scripts/xrr_patch_mags_redux.script` — delete the contents-mirror
   half (dirty/synced bookkeeping, `flush`, the `set_data` alias wraps, the
   `se_save_var` hydrate wrap, `seed_from_mdata`, the before-move flush); add one
   `xrr_item_mdata.declare("mags_storage", { apply = … })` in `install()`. The verb
   half is untouched. `docs/gamma/mods/mags_redux.md` §5.2 gets a superseded note
   pointing here; its "unflushed seams" row in §7 closes structurally (capture reads live
   at transfer; no debounce exists to be behind) and its "host deletions" row closes
   through the complete-set contract (§3). This item is the second commit on the branch,
   after the carrier — a structural fix and a mod patch never share a commit.
4. `docs/modding_guide.md` — §5.5 gains a row *"`m_data` table keyed by item id →
   `se_save_var`, or declare the key in `xrr_item_mdata`"*; new §5.7 says: put per-item
   state in `se_object` via `se_save_var`/`se_load_var` and it rides for free; if the
   mod already ships with a top-level table, declare it — never list a per-item key in
   the per-player manifest (§5.2's rules already forbid it implicitly; make it explicit,
   the Mags investigation shows an author would land there).
5. Memory `project-per-item-mdata-class` updated with the §2.1 verdicts.

Not in scope, recorded: `carried_mags` (Mags vest loadout) is a second per-item key
aliased entry-for-entry to `mags_storage`; declaring it with an apply hook that
re-aliases (`m.carried_mags[id] = m.mags_storage[id] or v`) is a one-liner once this
lands. The `cond_t` first-look roll gate (§2.1) is a mod-specific patch, separate
commit if wanted.

## 6. The issue's open questions, answered

1. **Change detection** — bounded content-signature poll, measured at 0.45 ms worst
   case per second (§2.3, §4.4). Shape fixed; no setter wraps.
2. **Setter side effects** — optional `apply` hook per declaration; only Mags needs one.
3. **`cond_t` hand-carry** — not declared; derivable from the item's condition on the
   receiving machine. Unregister prune would cover it if it ever were.
4. **Id lifetime** — baseline cleared on `server_entity_on_unregister`.
5. **Solo neutrality** — every write gated on a live session; capture unreachable in solo.

Plus the "not yet verified" item: two of five rows degrade gracefully (§2.1). The
`item_device` override question is resolved (FDDA Redone wins; irrelevant to the shape).

## 7. Gates (host + 1 peer on GAMMA, except G15 — host + 2)

| # | Test | Pass |
| --- | --- | --- |
| G1 | Peer wearing a Powered Exo with a PSU and partial power; host saves; party reloads | power and PSU unchanged on the peer after rejoin |
| G2 | Peer installs a PSU, then drops the exo for the host to pick up | host's tooltip shows the PSU and power |
| G3 | Peer cycles a 3DSS reticle on its weapon; save; reload | same mark after rejoin |
| G4 | Host loots a weapon from a corpse the peer had a reticle on (peer dropped it there) | host sees that mark |
| G5 | Mags Redux G5–G7 from `mags_redux.md` §6, unchanged expectations | pass with the mirror half deleted |
| G6 | Sustained full-auto on a peer with Mags Redux, 30 s | ≤ 1 `MUTATE(SE_DATA)` per second for the weapon; no poll hitch visible in `rs_stats` |
| G7 | Peer hovers a corpse exo / weapon (never looks in its own inventory) | no `MUTATE` from the peer for that id — ownership gate |
| G8 | Solo, all three mods: play, save, inspect the save | no `m_data` key under any `se_object[id]`; no `[xrRazom][ItemMData]` line in the log |
| G9 | Host never saved since installing Powered Exos, hosts, peer joins and loots an exo the host charged | peer sees the charge — the host-side prime |
| G10 | Peer ejects a magazine from a corpse (Mags Redux G1) | the magazine shows its rounds on the peer **without** reopening the corpse — the creation seam's capture lands after the mod's next-frame write |
| G11 | Host loads a save mid-session with peers connected; after the rejoin the peer installs a PSU, drops the exo, host picks it up | host sees the PSU — the prime re-fired on the new `m_data` |
| G12 | Peer removes a PSU from its exo, hands the exo to the host | host's copy has no PSU — the key missing from the set deleted the entry |
| G13 | Peer picks up meat, host saves, party reloads; check the spoil timer on the peer | timer survives, and the elapsed game time is charged once, not twice |
| G14 | Peer eats the meat / it spoils away, then hands a second meat to the host | the eaten id's entry is gone on both — the delete, on the key with no `apply` hook |
| G15 | **Host + 2 peers.** Peer A's exo drains while peer B watches A's avatar; then A hands the exo to the host mid-drain | B's mirror of the exo never loses its power/PSU. This is the relay gate (§4.3): a host + 1 peer session cannot reach it, because the wipe only shows on the *other* peer |
| G16 | Peer detaches a scope from a weapon inside a host corpse, then the host inspects that weapon's declared entries | unchanged — the peer's matcher snapshot must not have stated a set for a host-held item |
| G17 | Host QuickLoads the same level with a peer connected; the save has a loaded magazine in a stash; peer opens the stash after the rejoin without the host touching it | the magazine shows its rounds — the log has `CLIENT_READY deferred (m_data prime pending)` followed by the prime, then the replay |

## 8. References

- `src/xrGame/xrRazom/sync/xrr_item_se_data.cpp` — the carrier
- `src/xrGame/xrRazom/sync/xrr_world_seed.cpp:167` — `xrr_mark_se_object_dirty`;
  `src/xrGame/xrRazom/net/xrr_item_intent_send.cpp:627` — the ownership drain
- `docs/plans/xrr_parts_ownership.md` §2 — the ownership model this extends
- `docs/gamma/mods/mags_redux.md` §5.2, §8 — the hand-rolled predecessor
- `xrRazom/gamedata/scripts/xrr_peer_mdata.script`, `xrr_world_mdata.script` — sibling
  manifests and the shared codec
- scratchpad `poll_bench.lua` / `poll_bench2.lua` — the §2.3 numbers
