# Mod investigation — Anomaly Magazines Redux (Arti / RavenAscendant)

Investigated 2026-09-02. Mod source read from the GAMMA MO2 root
`D:\GAMMA\mods\Anomaly Magazines Redux (need to disable GAMMA unjam reload same key)`
(byte-identical to `207- Mags Redux …` and `207- Anomaly Magazines …`; all three are
**disabled** in our `G.A.M.M.A` profile — the reporting tester enables one of them, plus the
third-party `MAGS BONE HIDER QAW` / `QAW MAGS AMMO DISPLAY` addons, which are not present here).

Evidence: peer log `xray_wildj (2).log` (`C:\Anomaly`, `xrr_host_session off`), crash at line 8981.
The tester's own earlier host session is `xray_wildj (1).log`; there is **no matching host log**
for the crash run.

> ⚠ The three local folders are byte-identical **to each other**, but not to the crashing install:
> the log names `magazines.script:510` and the unguarded `return se_mag.id` is at **:507** in the
> copy read here. Line numbers below are this copy's; the tester runs a different build of the same
> mod (they also have the third-party `MAGS BONE HIDER QAW` / `QAW MAGS AMMO DISPLAY` addons, which
> wrap `delay_load_weapon` and were not reviewed).
>
> Resolved 2026-09-02: **GAMMA Mags Reloaded 1.05** has the site at exactly `:510` and bundles both
> QAW addons — the tester runs that build. See `docs/gamma/mods/mags_reloaded.md`; the patch applies
> to it unchanged.

## 1. What the mod does

Replaces vanilla's "ammo box → weapon" reload with a magazine item. Each magazine carries a stack
of ammo section names. Ejecting, loading, unloading and retooling magazines are inventory verbs;
the engine reload is intercepted, its ammo consumption undone and refunded.

Wiring, which decides where a patch can attach:

| Verb | Wiring | Interceptable by `module.field` |
| --- | --- | --- |
| Eject magazine (RMB) | `custom_functor_autoinject.add_functor("mags_load", …, eject_magazine, true)` — **by value**, at `magazines.on_game_start` | no — re-register the functor |
| same, via `mags_patches` | `eject = magazines.eject_magazine` at file scope — **by value** | no — rebind `mags_patches.eject` |
| same, via shift-click | `magazines.eject_magazine(obj)` by name | yes |
| Unload ammo | `use1_action_functor = magazines.func_unload_ammo` (ltx, resolved by name) | yes |
| Retool | `use7_action_functor = magazines.retool_mag_functor` | yes |
| Drag-drop load | `magazines.on_item_drag_dropped` → `fast_load_magazine` / `load_magazine`, both resolved through the script namespace at call time | yes |

Every `.script` runs under `setfenv(1, this)` (`script_storage.cpp:43`), so a bare `function foo()`
in `magazines.script` is `magazines.foo`, and `eject = …` in `mags_patches.script` is
`mags_patches.eject`. There is no `_G` leakage to exploit.

## 2. The crash

```
!XRR: alife():mag_ppsh_7.62x25_default blocked on client
!ERROR [mag_ppsh_7.62x25_default] is not spawned by ItemProcessor
! [SCRIPT ERROR]: magazines.script:510: attempt to index global 'se_mag' (a nil value)
FATAL ERROR … CScriptEngine::lua_pcall_failed … 1 : [Lua] magazines.script(510) : ActionCustom
```

`magazines.eject_magazine` (`magazines.script:474`):

```lua
se_mag = alife_create_item(mag_data.section, weapon:parent())
if se_mag then
    create_time_event(…)
else
    print_dbg("Could not create magazine %s", mag_data.section)
end
set_mag_data(id, { section = "no_mag", loaded = {}, is_weapon = true })
dump_data(mag_data)
return se_mag.id          -- <- outside the guard
```

The nil arrives from **our** client-side alife-spawn gate: `weapon:parent()` is the corpse, so
`id_parent != 0` and `xrr_gated_spawn_item2` refuses (`alife_simulator_script.cpp:633`,
`xrr_mirror_registry.cpp:364`). The mod guards the branch it uses and then dereferences the same
value unguarded one line later. The stack frame is `ActionCustom`, i.e. the RMB custom functor —
the tester's report ("unloading a mag while it is still in a corpse") matches exactly.

Immediately before it, from the same corpse open (id 48390), `powder_2` and `casing_r5` are
blocked too: a handloading mod sits on the same seam.

## 3. Three more peer-unsafe operations in the same mod

Found by walking every `alife_create*` / `alife_release*` / `create_ammo` / `ammo_set_count` call
in the mod's 22 scripts against the peer create gate and the peer release gate
(`xrr_entity_release.cpp:88` `host_owns`). The table below lists the sites that misbehave; the rest
are either parent-0 (gate-exempt: `refund_ammo:425`, the default-magazine and arena mints in
`mags_patches`) or already guarded and inert on a peer (`magazines_loot:147`, `mags_patches:356`,
`trader_autoinject:196`, `actor_stash_patch:33`). The drag-drop sites `magazines:304`, `:385/387`,
`:721/724` and `:804/806` are all reached through `on_item_drag_dropped` and are covered as one by
the `mags:drop` verb in §5.1.

| Site | Condition | Result on a peer |
| --- | --- | --- |
| `eject_magazine` (`:495`) | weapon inside a box/corpse | **fatal Lua error** (§2) |
| `fast_unload_magazine` (`:828`) via `func_unload_ammo` | magazine inside an **inventory box** (`parent_is_box`) | `mag_data.loaded` is emptied first, then `create_ammo(…, box_id, n)` is refused — **the rounds are destroyed** |
| `fast_load_magazine` (`:804`) | source ammo box inside a box/corpse | `alife_release_id(box)` is refused by the release gate — the magazine gains the rounds and **the box survives: duplication** |
| `retool_mag_functor` (`:932`) | magazine inside a box/corpse | guarded (`if new_obj`) — silently does nothing, tool not consumed. Cosmetic; left alone |

`unload_magazine` (the slow per-round path) hard-codes `mag_parent = db.actor`, so unloading a
magazine out of a **corpse** already works — the rounds land in the peer's own pockets, which is
the mod's own behaviour. Only the box branch is broken.

`magazines_loot.npc_on_death` → `alife_create_item(to_create, npc)` is guarded and correctly inert
on a peer: the host spawns the corpse magazines and the container channel replicates them.

## 4. "Ammo vanishes on save reload on the peer"

Root cause is not a spawn gate — it is **where the mod keeps a magazine's contents**.

`magazine_binder.script` holds them in a file-local, id-keyed table:

```lua
local mags_storage = {}
local function save_state(mdata) mdata.mags_storage = mags_storage end
function load_state(mdata)       mags_storage = mdata.mags_storage or {} end
```

That is a top-level `m_data` key. Consequences in co-op:

1. **Peer save reload.** A host save load makes the peer do a *fresh new game*
   (`xrr_rpc_join.cpp:420-455`: "After engine restart … StartGame → fresh new game →
   `xrr_override_actor_level`"). A fresh new game has an empty `m_data`, so `load_state` sets
   `mags_storage = {}`. The peer's inventory is then restored from the host's PeerDb bundle —
   which carries the items but not the mod's table. Every magazine comes back empty.
   `mags_storage` is also **not** in `xrr_peer_mdata.manifest`, so the peer-m_data surrogate does
   not carry it either.
2. **Any transfer between machines.** Loot a loaded magazine off a corpse, take one out of a
   stash, receive one from the other player — the receiving machine has no `mags_storage[id]` and
   reads it as empty. The host-side contents are simply not on the wire.
3. Corpse magazines the host mints at death (`magazines_loot.random_pop_mag`) fail the same way in
   the other direction: full on the host, empty on the peer.

The id-collision lines in the same log are downstream of this mod, not of this bug:

```
![xrRazom][idspace] host_id=29254 taken locally (ammo_9x19_fmj) — occupant … spawn_id=-1 parent=0
[xrRazom] Inventory reconcile: spawned 3 of 113 bundle entries
![xrRazom] pending item props EXPIRED: id=29222 sec=ammo_9x19_fmj cont=65535
```

`refund_ammo` mints a fresh ammo box on the peer after **every** reload
(`alife_create_item(ammo_type, db.actor, {ammo = n})`, parent 0, deliberately exempt from the
create gate), so a Mags-Redux peer draws leased ids far faster than the id-space design assumed.
Three of the join bundle's 113 entries could not take their host ids. That is a pre-existing
id-space question, **not** fixed here; see §7.

## 5. Fix — both halves ride mechanisms we already have

No new `XrrMsgType`, no protocol bump, no C++ change. The patch is one loose script,
`xrRazom/gamedata/scripts/xrr_patch_mags_redux.script`, installed on host and peer.

### 5.1 Container verbs → the use-intent seam

`xrr_use_intent` (`WORLD_USE_INTENT`) is the general peer→host verb channel. Three verbs:

| Verb | `obj_id` | `state` | `args` | Covers |
| --- | --- | --- | --- | --- |
| `mags:eject` | weapon id | 1 | — | RMB *Eject magazine*, shift-click, `mags_patches.eject` |
| `mags:unload` | magazine id | 1 | — | `use1_action_functor` *Unload ammo*, shift-click |
| `mags:drop` | dragged item id | 1 | drop-target id, decimal | the whole drag-drop family inside the loot panel: ammo→magazine, magazine→weapon, round→chamber |

The peer forwards only when the target sits in something that is not its own actor; everything
inside the actor's own inventory keeps running locally, exactly as today. The host handler
validates that the parent really is an inventory box or a corpse, runs the mod's **own** function,
then calls `XrrWorld():BroadcastContainerContents(cont_id, kind)`.

`mags:drop` is deliberately one verb for three operations rather than one per branch: the mod's own
`on_item_drag_dropped` is the dispatcher, so the host re-runs it with the loot-panel slot pair and
the mod decides what the drop meant. That also keeps the patch from drifting when the mod updates.
It is a *registered callback*, not a module field, so the patch swaps the registration and leaves
`magazines.on_item_drag_dropped` pointing at the original for the host to call.

The results reach the peer through channels that already exist: a magazine spawned into a
box/corpse is announced by the container creation seam (`xrr_on_box_item_added` /
`xrr_on_npc_item_added`), the deferred `timer_eject_magazine` write reaches it one flush later over
`ITEM_STATE(SE_DATA)`, and the explicit broadcast covers the weapon's `ammo_elapsed` and any merged
ammo box, neither of which fires an engine event of its own.

Two deliberate behaviour changes:

- **A container-sourced ammo→magazine load is always atomic.** The mod's per-round loop frees one
  host-owned ammo box per emptied box, which the release gate refuses, so it cannot be made
  peer-safe round by round. Note the branch selection: `is_box_mode` is true only for an inventory
  **box**, so a **corpse** takes `load_behavior`, whose default is `0` = per-round
  (`magazines_mcm.script:108`) — the crash-report case. Run through the dispatcher host-side that
  is a multi-second loop throttled by the *host's* movement, cancellable by the *host's* keys, and
  holding the mod's action lock throughout. `host_drag` therefore calls `fast_load_magazine`
  directly for that one branch (with the dispatcher's own compatibility test) and leaves the two
  synchronous branches to the dispatcher.
- **Unloading a magazine that sits in a corpse spills the rounds into the corpse**, not into the
  clicking player's pockets. The mod's own corpse branch spawns onto `db.actor`; run host-side that
  would pay the *host* for a click the peer made, and left peer-side it empties a magazine the host
  owns while minting the rounds locally — duplication. The host therefore always takes
  `fast_unload_magazine`, which is what the mod already does for a box. This is a choice, not a
  constraint: spawning into the requesting peer's avatar is available and was not taken, because
  the container placement is one line and needs no netid plumbing.

### 5.2 Magazine contents → the per-item `se_object` carrier

> **Superseded.** This section describes the hand-rolled mirror that shipped first: five
> setter-alias wraps, a 700 ms debounce, an `se_save_var` hydrate wrap and a session-start
> seed, all of it mirroring `mags_storage[id]` onto `se_object[id].mags_redux`. That whole
> half is deleted. `mags_storage` is now a **declared key on the per-item `m_data` carrier**
> — one `xrr_item_mdata.declare("mags_storage", { apply = … })` in the patch's `install()`.
> Mags Reloaded's `pouches` and `speed_loaders` are declared from `xrr_item_mdata`'s own
> presence-gated built-ins, not from here: one patch per mod.
> The generic module does the change detection, the ownership gate and the id-lifetime
> bookkeeping this section hand-built per mod. Design: `docs/plans/xrr_item_mdata.md`.
> The reasoning below is kept because it is what motivated the generalisation.

`xrr_item_se_data` is a *generic* rider: it serialises the whole of
`alife_storage_manager.get_state().se_object[id]` (minus `name`), and every item channel already
carries it — `XrrItemSnapshot` (container snapshots, trade, gift, join world items), the PeerDb
sidecar (`se_data_blob`, sidecar v5) and the runtime mutation voice (`xrr_mark_se_object_dirty` →
`xrr_enqueue_parts_resync` → `ITEM_STATE(SE_DATA)` host-side, `rpc_inv_item_mutate_se` peer-side).

So the fix is to re-home the mod's table onto the item:

- **Out.** Wrap `set_data` at every alias the mod took by value (`magazine_binder.set_data`,
  `magazines.set_mag_data`, `mags_patches.set_data`, `magazines_loot.set_data`,
  `ammo_check_mcm.set_data` — that is the complete set) to mark the id dirty. A debounced flush
  (700 ms, from `actor_on_update`, plus a forced flush at `ActorMenu_on_item_before_move` because
  the transfer channels capture `se_object` at the instant of the move) writes the current
  `get_data(id)` into `se_object[id].mags_redux` when its signature changed. The debounce is
  load-bearing: `prep_weapon` rewrites the weapon's table on **every shot**, and the C++ resync
  queue has no change gate of its own.
- **Ownership gate.** The mod mints defaults on whichever machine *looks* at an item first —
  `magazine_binder.is_supported_weapon:361-379` fills a **full** default magazine for any weapon
  with no data (reachable from a tooltip hover), and the magazine binder's first update
  (`:588-591`) mints an empty one. Mirroring that unconditionally would let a peer who merely
  hovered a corpse weapon overwrite the host's real contents — free ammo one way, destroyed ammo
  the other. `flush` therefore voices only what this machine may author: on a peer, its own
  inventory; on the host, everything (the C++ drain filters the rest). Same rule
  `xrr_tick_pending_parts_resync` applies, and the same shape as the `item_parts.evaluate_parts`
  gate in `xrr_patch_client.script:425-430`.
- **In.** Wrap `_G.se_save_var`. Every inbound apply path for an **item** funnels through it
  (`xrr_item_se_data.cpp:145` does `lua_getglobal(L, "se_save_var")`), so a foreign write of our
  key is the exact moment the other machine's contents arrived: push it straight into
  `mags_storage` through the *original* `set_data`, which raises no dirty mark and cannot echo.
  This depends on items staying on the additive apply path — `xrr_apply_se_blob_replace` clears
  through `lua_settable`, not `se_save_var`, and today only the non-item fixture channel uses it.
- **Id recycling.** `synced` and `dirty` are cleared on `server_entity_on_unregister`. The mod
  clears its own storage directly there (`magazine_binder.script:695-699`), bypassing the wrapped
  setter, so without this a re-minted magazine of the same section and rounds matches the dead
  one's signature and is never mirrored again. Same reason `xrr_world_seed_forget` exists in C++.
- **Seeding.** The flush runs only in a session. The dirty set is filled unconditionally, and at
  the session-start edge everything already in `m_data.mags_storage` is marked dirty — after a save
  load that table **is** the live one (`load_state` takes the reference), so stashed and corpse
  magazines from before the session are covered.

This closes §4 items 1–3 at once: the peer's rejoin bundle restores each item *with* its blob, and
a magazine crossing machines carries its rounds.

`mags_storage` must **not** be added to `xrr_peer_mdata.manifest` instead — that blob applies last
and would beat this live channel, which is exactly what the manifest comment warns about.

## 6. Verification plan (in-game, host + 1 peer)

| # | Test | Pass |
| --- | --- | --- |
| G1 | Peer opens a corpse holding a weapon with a magazine, RMB → *Eject magazine* | no crash; the magazine appears in the corpse on both machines |
| G2 | Same by shift-click in the corpse panel | same |
| G3 | Peer RMB → *Unload ammo* on a magazine inside a **stash**, then on one inside a **corpse** | rounds appear as ammo boxes in that container on both machines; the peer's own count unchanged |
| G4 | Peer drags ammo onto a magazine, both inside a corpse | magazine fills, the source box is consumed on **both** machines (no duplicate) |
| G4b | Peer drags a loaded magazine onto a weapon, both inside a corpse | the weapon takes it; the magazine is gone on both machines |
| G5 | Peer loots a full magazine off a corpse and reloads with it | the weapon gets the rounds |
| G6 | Peer fills a magazine, host quicksaves, party reloads | after the rejoin the magazine still holds its rounds |
| G7 | Peer hands a loaded magazine to the host | the host sees the rounds |
| G8 | Solo (no session): eject / unload / load / retool, save, reload | unchanged from stock; no `m_data` key under any `se_object[id]` in the save |
| G8b | Solo: load a save, quit to menu, **load again**, then repeat G8 | still unchanged — the second `on_game_start` is where the drag-drop registration doubles if the re-assert is wrong |
| G9 | Sustained full-auto fire on a peer | measure **bytes**, not messages: each mutate carries the whole `se_object[id]` sub-table, ~2 KB for a 60-round magazine |
| G10 | Peer clicks *Eject magazine* three times before the result lands | one magazine in the corpse, not three |
| G11 | Peer hovers a corpse weapon, takes it, checks its rounds against the host | must not differ; this is the ownership gate's test |
| G12 | Host alone in a listening session, save, inspect the save | `se_object[id].m_data.mags_storage` entries are written — expected, but confirm the size is sane |

## 7. Not fixed here

- **Id pressure from `refund_ammo`.** Every peer reload mints an ammo box from the peer's lease
  pool. Three adopt refusals in one join in the evidence log. This is an id-space sizing question
  (`xrr_id_space.h`, lease refill), not a Mags-Redux bug — the mod only makes it visible.
- **`carried_mags` (vest loadout) is lost on a peer reload.** Same m_data locality as §4, but it
  is a UI assignment, not ammo. It is a second per-item key, aliased entry-for-entry to
  `mags_storage`, so the remedy is now one more declaration with a re-aliasing `apply` hook.
- **`actor_stash_patch.script`** (shipped inside this mod) replaces
  `item_backpack.UICreateStash:OnAccept` — which `xrr_patch_client.script:844` also replaces, at
  `on_game_start`, so ours wins and peer backpack stashes keep working, but the mod's own
  `actor_on_before_stash_create` callback is then never fired. It *also* replaces
  `item_backpack.actor_on_item_use`, where `xrr_patch_client:870` does something different — it
  registers an additional `actor_on_item_use` callback rather than replacing the mod's function, so
  both run. Untested interaction; separate row, not touched here.
- **A forwarded verb the host drops.** `host_drag` refuses when `magazines.action_in_progress()`,
  rather than letting the dispatcher's opening `do_interrupt()` cancel the host's own reload. The
  peer has to click again, and sees no reason why — refusals log on the host only. Adding a retry
  would mean a second entity mint if the first one did land; not worth it.
- **No peer-side feedback and no de-duplication.** The three `request{}` calls are
  fire-and-forget, so `xrr_use_intent`'s in-flight suppression never engages and the peer's RMB
  entry stays enabled until the host's delta arrives. Eject and unload are idempotent host-side
  (`valid_mag_data` returns nil once the weapon reads `no_mag`; unload needs `#loaded > 0`), so
  repeat clicks are harmless there. A repeated ammo→magazine drop is not idempotent.
- **Containers the host has offline.** `host_resolve` needs `level.object_by_id`, but
  `xrr_send_container_snapshot` deliberately serves a peer a box the host has offline and calls
  that routine (`xrr_container_sync.cpp:1846-1852`). Every routed verb refuses in that case.
- **Live NPC and companion bags lose these verbs.** `npc_bag` covers a live companion's inventory
  in loot mode and `check_eject_magazine` admits it, but `container_kind` returns nil for a live
  stalker so the verb is refused — a feature that works in solo. Still better than the unrouted
  behaviour (duplication), but admitting live NPCs is a design question about NPC inventory
  authority, not a one-liner.
- ~~**Host-side deletions do not reach the peer.**~~ **Closed** by the per-item `m_data`
  carrier: the item's declared entries travel as one complete set, so a key missing from
  it is a delete and the receiver drops its copy. The additive apply path is unchanged;
  the completeness of the set is the delete channel it never had.
- ~~**Drop-to-ground and peer death are unflushed seams.**~~ **Closed structurally**: there is
  no debounce left to be behind. The capture reads `mags_storage[id]` live at the instant of
  the transfer, so a weapon dropped one frame after firing carries its real rounds.
- **Lazy mint-on-look still diverges.** The ownership gate stops a fabrication being *voiced*, but
  each machine still mints its own defaults for an item neither has looked at. Closing that needs
  the host to mint at snapshot-serve time, which is exactly what `xrr_mint_parts_on_look`
  (`xrr_container_sync.cpp:1957`) does for parts — a C++ seam this patch cannot add.
- **Callback ordering.** The drag-drop registration swap moves the mod's handler to the end of the
  `ActorMenu_on_item_drag_drop` chain, in solo too. No concrete breakage found, but solo is not
  byte-identical in ordering terms.
- **`magazines.create_time_event` calls `disable_info("sleep_active")`**, and info portions
  replicate — so a peer-driven eject has that global side effect on the host.
- **The unguarded `return se_mag.id` on the host.** If `alife_create_item` ever fails host-side
  (bad section) the same fatal error happens there. Upstream bug; a patch cannot guard the inside
  of the function it calls.
- **Third-party addons** `MAGS BONE HIDER QAW` / `QAW MAGS AMMO DISPLAY` wrap `delay_load_weapon`;
  they are not installed here and were not reviewed.

## 8. General-gap read

Neither half needed a new mechanism, which is the answer to "is this a class or a one-off":

- The container verbs are a **coverage** gap, not a mechanism gap. `xrr_patch_client` hard-wires
  the three *vanilla* container verbs (`Action_Unload`, `func_disassembly`, `detach_addon`); a mod
  that adds a fourth is on its own. The general seam (`xrr_use_intent`) exists and is what this
  patch uses. Promoting a `container_verb` helper out of this file is worth doing at the **second**
  mod of this shape, not now.
- The magazine-contents half **is** a class: *any* mod keeping per-item state in a machine-local
  id-keyed `m_data` table loses it across machines and across a peer reload. The generic carrier
  for it already exists (`se_object[id]` + `xrr_item_se_data`); what a per-mod patch supplies is
  only the bridge (write mirror + ownership gate + inbound hydrate + unregister clearing). When a
  second mod needs the same bridge, lift §5.2 into `xrr_item_mdata_bridge.script` parameterised by
  (key, get, set aliases) and let both patches register against it — the four parts above are the
  ones that were individually easy to get wrong here, so they are the ones worth centralising.
  **Done**, and better than parameterising the wraps: `xrr_item_mdata.script` carries the whole
  bridge for a *declared key*, with change detection by content poll instead of setter aliases —
  so a mod that writes its table directly, with no setter at all (Mags Reloaded's `pouches` /
  `speed_loaders`), is covered by the same one-line declaration. Issue #42,
  `docs/plans/xrr_item_mdata.md`.
- One thing the next mod of this shape will hit the same way: "the host re-runs the mod's own
  dispatcher" imports that dispatcher's *local-click* semantics wholesale — its action lock, its
  key-cancellable loops, its sounds. That is a mechanism question, not a coverage one, and it is
  the reason `host_drag` had to bypass one branch by hand.

`docs/modding_guide.md` has no entry for any of this. Its §5.5 "Choosing, at a glance" table offers
the per-player m_data manifest, the pstor, Peer Vars and the world manifest — nothing for *per-item*
state — and `se_object` appears only in §6.4 as a host→peer "bridge key" for a use-intent resolve.
A mod author following that table lands on the manifest and gets a third of this fix. Worth a §5.7.
**Written**: §5.7 "Per-item state: it rides with the item", plus the §5.5 row and an explicit
"not keyed by item id" rule in §5.2.
