# Per-item state in top-level `m_data` keys: declared riders on the `se_object` carrier

Design doc, rev 3 (2026-09-04). Status: **SHIPPED.** Verified host + 1 peer on GAMMA:
exo power/PSU and meat spoil timers persisted across a save reload and a level transition.
Closes [issue #42](https://github.com/Riabkov/xray-monolith-xrRazom/issues/42).
Lands on `feat/item-mdata`, stacked on `fix/gamma-mags-redux`, so the carrier and the
patch's collapse (§5 item 3) are tested in one session against the tester's build. Two
commits on that branch: the carrier, then the patch — a structural fix and a mod patch
never share a commit.

Rev 3 changes, all from the pre-ship audit the rev 2 §4.3 asked for: the prime fires
**only from `actor_on_update` in a live session** — never from inside a capture or an
apply — because the `save_state` registry is not alias-only (§4.3); declared pairs are
appended for `CSE_ALifeItem` entities only (§4.2); an undeclared inbound key is dropped
with one warning rather than stored as an orphan (§4.3); the peerless host sets its
baseline to nil instead of polling (§4.4); the session reset rides `xrr_register_cleanup`
(§4.6).

Rev 2 changes: the prime is keyed on the `m_data` table's identity, not the session (§4.3);
absent declared entries are written as explicit nils so deletion propagates (§3, §4.3); the
ejected corpse magazine rides the container creation seam, no extra broadcast (§4.5, G10);
value depth is 8 everywhere; the host poll is gated on peers being present.

No new `XrrMsgType`, no protocol bump, no sidecar bump. One new Lua module, ~60 lines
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
  `MUTATE(SE_DATA)` reaches `xrr_mutate_avatar_item` (`sync/xrr_possession.cpp:1608`)
  → `xrr_apply_item_refresh` → `apply_se_data_to_cse` (`:63`). So the host will write
  `m_data[key][avatar_item_id]` for a peer-held item. That is the desired state: when
  the peer drops or hands the item over, the host's capture-at-transfer reads it.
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
entry travels *inside the same se blob*, under a namespaced key, so every channel that
already carries the blob carries it unchanged: `XrrItemSnapshot` (container, trade,
gift, join world items, ITEM_INTENT ADD), the PeerDb `se_data_blob` sidecar, the join
seed, `ITEM_STATE(SE_DATA)` host→peer and `MUTATE(SE_DATA)` peer→host.

Wire form of the blob is unchanged: `u16 count, [key][value]*`. Every declared key adds
one `[key][value]` pair whose key is `"m_data:" .. key` — **present or not**: an absent
entry is written as an explicit nil, and the receiver deletes its copy. That is what makes
a sender-side deletion reach the other machine, which the additive `se_object` path never
could. Cost: about ten bytes per declared key per item on every snapshot, and once any key
is declared no item blob is empty, so the `has_se_data == 0` fast path stops applying to
items. Delete-by-omission at apply time would be the zero-byte equivalent if that cost
ever bites.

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
manifest = {
	-- Powered Exos — exosuit power + installed PSU.
	{ key = "exo_devices" },
	-- Mark Switch / 3DSS — per-weapon reticle index.
	{ key = "mark_switch_current_marks" },
}

-- Mod-author route, same as the other two manifests. `apply(id, value)` runs after
-- the entry is stored, for a setter with side effects.
function declare(key, opts)
```

Three exported functions, called by C++ only:

- `xrr_item_mdata_capture(id)` → an array of `{ "m_data:"..key, encode(m_data[key][id]) }`
  pairs, one per declared key, the second element nil when the entry is absent. An array
  of pairs, not a map: a Lua table cannot hold a nil value, and the nil is the message.
- `xrr_item_mdata_apply(id, key, value)` → ensure `m_data[key]` is the mod's live
  table (§4.3), `m_data[key][id] = decode(value)` (nil deletes), run the declared `apply`
  hook with the same value, seed the poll baseline for `(id, key)`.
- `xrr_item_mdata_manifest()` is **not** needed: C++ never sees the key list; the two
  calls above bound the channel from the Lua side.

Wiring: its own `on_game_start()` (convention 2 in the patch-wiring note) — nothing
wraps a shared symbol. `xrr_patch_mags_redux.script` calls `declare` from its
`install()`, after the mod-presence check, so a session without the mod declares
nothing for it.

### 4.2 Capture (C++)

`xrr_write_item_se_data` today returns early when `se_object[id]` is absent. It must
not: the declared part is independent of the se_object part. New shape:

```
count_off ← w_u16(0)
if push_se_object_for_id: walk as today, ++count each
xrr_item_mdata_capture(id) → for i = 1..n: pair = rawgeti(i);
                              pstor_write_lua_str(pair[1]); pstor_write_value(pair[2], 8);
                              ++count   (pair[2] nil → PSTOR_NIL)
patch count
```

Depth 8 on both sides — Lua pre-encodes to `MAX_DEPTH` 8, and a shallower writer would
truncate what the encoder kept. `xrr_capture_item_se_blob` keeps its `size > 2` test; it
simply never trips for an item once a key is declared (§3).

**Items only.** The pairs are appended only when `alife->objects().object(id, true)` is a
`CSE_ALifeItem` — the same cast `xrr_mark_se_object_dirty` makes to route a write to the
item channel. The seed captures fixtures through this very function
(`xrr_world_seed.cpp:124/227/909`), and a fixture id never indexes an item-keyed table,
so without the class check every fixture in the join seed would pay one nil pair per
declared key.

Cost per captured item: one pcall and N table lookups. A 100-item container snapshot
pays ~100 µs more, plus the nil pairs (§3).

### 4.3 Apply (C++ routing, Lua storage)

`xrr_read_item_se_data`: a key that starts with `"m_data:"` goes to
`xrr_item_mdata_apply(new_item_id, key + 7, value)`; everything else goes through
`se_save_var` as today. `ApplyingGuard` wraps both — the se_save_var wrap's dirty-mark
still drops during an apply, and the poll (§4.4) never runs inside one.

`xrr_apply_se_blob_replace` is untouched: it serves the fixture channel, and a fixture id
never indexes an item-keyed table.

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

- `xrr_item_mdata_capture` returns **no pairs**. Omission is no statement, and every item
  apply path is additive, so the receiver's copy is simply left alone.
- `xrr_item_mdata_apply` parks the decoded value in a module-local `pending[id][key]`; the
  prime flushes it into the freshly aliased tables through the same `store` path, so the
  declared `apply` hooks run then.
- A pre-prime **delete** is dropped. On a never-primed machine the mod's table holds
  nothing the sender could be deleting, except a local mint-on-look — which the next
  statement overwrites.

A mod absent on this machine leaves `m_data[key] == nil` after the fire; the apply then
creates the table and stores the entry — an orphan the host's next save carries and
nothing reads. Accepted (the config fingerprint makes a script-only mismatch rare).

**An undeclared inbound key is dropped**, with one warning per key per session, rather
than stored as an orphan table. The config fingerprint makes the two mod sets identical
and the Mags patch declares from the same mod-presence check on both machines, so an
undeclared key is a bug worth a log line, not a save entry nothing reads. (Rev 2 accepted
those orphans; refusing is simpler and louder.)

**Hooks.** `mags_storage` declares
`apply = function(id, v) magazine_binder.set_data(id, v) end` — the mod's own setter,
which keeps `carried_mags[id]` aliased; it receives nil on a delete, which is what the
mod itself passes there. `exo_devices` and `mark_switch` need none.

**Baseline seed.** The apply records the entry's signature as "what the other side
holds", so the next poll pass does not voice it back. This is the whole echo story for
the poll — there is no flag, because apply and poll never interleave.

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

**Session edge.** On the first pass after the session goes live the baseline is
rebuilt **silently** from the current inventory: the join walk has already served the
current blobs, and on the host every local item would otherwise fire once. A mint that
lands before that pass (Mags' empty-magazine mint, `init_data`) is a deterministic
default the other side would re-mint identically, so nothing of value is lost.

**Idle host.** While a listening host has no peers the poll does not merely skip — it
drops the baseline. Otherwise the first pass after a join would voice every change that
accumulated peerless, one message per item, when the join walk has already served those
blobs. A dropped baseline rebuilds silently, which is the same edge as above.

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
- Session end clears the baseline table, the parked `pending` entries, the warned-key set
  and the primed-table reference — through `xrr_register_cleanup` (`xrr_core.script:38`),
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
  build receiving a prefixed key stores it in `se_object` via `se_save_var` (a nil pair
  is vanilla's own delete there), captures it back verbatim, and a new build on the
  other end routes it home. Nothing mis-parses.

## 5. Changes

1. `xrRazom/gamedata/scripts/xrr_item_mdata.script` — new, ~220 lines: manifest,
   `declare`, capture / apply exports, prime, poll, unregister, session reset.
2. `src/xrGame/xrRazom/sync/xrr_item_se_data.cpp` — `xrr_write_item_se_data` no longer
   returns early on a missing `se_object` entry and appends the pairs
   `write_item_mdata_pairs` collects (class-gated, §4.2); `xrr_read_item_se_data` routes
   the prefix. Header comment gains the second family.
3. `xrRazom/gamedata/scripts/xrr_patch_mags_redux.script` — delete the contents-mirror
   half (dirty/synced bookkeeping, `flush`, the `set_data` alias wraps, the
   `se_save_var` hydrate wrap, `seed_from_mdata`, the before-move flush); add one
   `xrr_item_mdata.declare("mags_storage", { apply = … })` in `install()`, plus plain
   declarations of `pouches` and `speed_loaders` when those modules are present. The verb
   half is untouched. `docs/gamma/mods/mags_redux.md` §5.2 gets a superseded note
   pointing here; its "unflushed seams" row in §7 closes structurally (capture reads live
   at transfer; no debounce exists to be behind) and its "host deletions" row closes
   through the explicit-nil pairs (§3). This item is the second commit on the branch,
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

## 7. Gates (host + 1 peer, GAMMA)

| # | Test | Pass |
| --- | --- | --- |
| G1 | Peer wearing a Powered Exo with a PSU and partial power; host saves; party reloads | power and PSU unchanged on the peer after rejoin |
| G2 | Peer installs a PSU, then drops the exo for the host to pick up | host's tooltip shows the PSU and power |
| G3 | Peer cycles a 3DSS reticle on its weapon; save; reload | same mark after rejoin |
| G4 | Host loots a weapon from a corpse the peer had a reticle on (peer dropped it there) | host sees that mark |
| G5 | Mags Redux G5–G7 from `mags_redux.md` §6, unchanged expectations | pass with the mirror half deleted |
| G6 | Sustained full-auto on a peer with Mags Redux, 30 s | ≤ 1 `MUTATE(SE_DATA)` per second for the weapon; no poll hitch visible in `rs_stats` |
| G7 | Peer hovers a corpse exo / weapon (never looks in its own inventory) | no `MUTATE` from the peer for that id — ownership gate |
| G8 | Solo, all three mods: play, save, inspect the save | no `m_data:` keys anywhere; no `[xrRazom][ItemMData]` line in the log |
| G9 | Host never saved since installing Powered Exos, hosts, peer joins and loots an exo the host charged | peer sees the charge — the host-side prime |
| G10 | Peer ejects a magazine from a corpse (Mags Redux G1) | the magazine shows its rounds on the peer **without** reopening the corpse — the creation seam's capture lands after the mod's next-frame write |
| G11 | Host loads a save mid-session with peers connected; after the rejoin the peer installs a PSU, drops the exo, host picks it up | host sees the PSU — the prime re-fired on the new `m_data` |
| G12 | Peer removes a PSU from its exo, hands the exo to the host | host's copy has no PSU — the nil pair deleted the entry |

## 8. References

- `src/xrGame/xrRazom/sync/xrr_item_se_data.cpp` — the carrier
- `src/xrGame/xrRazom/sync/xrr_world_seed.cpp:167` — `xrr_mark_se_object_dirty`;
  `src/xrGame/xrRazom/net/xrr_item_intent_send.cpp:627` — the ownership drain
- `docs/plans/xrr_parts_ownership.md` §2 — the ownership model this extends
- `docs/gamma/mods/mags_redux.md` §5.2, §8 — the hand-rolled predecessor
- `xrRazom/gamedata/scripts/xrr_peer_mdata.script`, `xrr_world_mdata.script` — sibling
  manifests and the shared codec
- scratchpad `poll_bench.lua` / `poll_bench2.lua` — the §2.3 numbers
