# Mod investigation — Anomaly Magazines Redux (Arti / RavenAscendant)

Mod source read from the GAMMA MO2 root's
`mods\Anomaly Magazines Redux (need to disable GAMMA unjam reload same key)\`
(byte-identical to `207- Mags Redux …` and `207- Anomaly Magazines …`; all three are
**disabled** in our `G.A.M.M.A` profile — the reporting tester enables one of them, plus the
third-party `MAGS BONE HIDER QAW` / `QAW MAGS AMMO DISPLAY` addons, which are not present here).
As of the current profile every magazine-overhaul folder (the three above, `GAMMA.Mags.Reloaded-1.05`,
`ATHI's Mags Redux Mod Madness`) is disabled here; the patch has run only on testers' machines
(GAMMA Mags Reloaded 1.05, §7 `carried_mags`). Enable one on both machines before testing locally.

Evidence: a tester's peer log (`xrr_host_session off`); there is **no host log** for the crash run.

> ⚠ The three local folders are byte-identical **to each other**, but not to the crashing install:
> the unguarded `return se_mag.id` in `eject_magazine` sits three lines earlier in the copy read here
> than the logged `magazines.script:510`. The tester runs a different build of the same
> mod (they also have the third-party `MAGS BONE HIDER QAW` / `QAW MAGS AMMO DISPLAY` addons, which
> wrap `delay_load_weapon` and were not reviewed).
>
> Resolved: **GAMMA Mags Reloaded 1.05** has the site at exactly the logged line and bundles both
> QAW addons — the tester runs that build. See [mags_reloaded.md](mags_reloaded.md); the patch applies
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

Every `.script` runs under `setfenv(1, this)` (`script_storage.cpp`), so a bare `function foo()`
in `magazines.script` is `magazines.foo`, and `eject = …` in `mags_patches.script` is
`mags_patches.eject`. There is no `_G` leakage to exploit.

## 2. The crash

```
!XRR: alife():mag_ppsh_7.62x25_default blocked on client
!ERROR [mag_ppsh_7.62x25_default] is not spawned by ItemProcessor
! [SCRIPT ERROR]: magazines.script:510: attempt to index global 'se_mag' (a nil value)
FATAL ERROR … CScriptEngine::lua_pcall_failed … 1 : [Lua] magazines.script(510) : ActionCustom
```

`magazines.eject_magazine` (`magazines.script`):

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
`id_parent != 0` and `xrr_gated_spawn_item2` refuses (`alife_simulator_script.cpp`,
`xrr_mirror_registry.cpp`). The mod guards the branch it uses and then dereferences the same
value unguarded one line later. The stack frame is `ActionCustom`, i.e. the RMB custom functor —
the tester's report ("unloading a mag while it is still in a corpse") matches exactly.

Immediately before it, from the same corpse open (id 48390), `powder_2` and `casing_r5` are
blocked too: a handloading mod sits on the same seam.

## 3. Three more peer-unsafe operations in the same mod

Found by walking every `alife_create*` / `alife_release*` / `create_ammo` / `ammo_set_count` call
in the mod's 22 scripts against the peer create gate and the peer release gate
(`xrr_entity_release.cpp` `host_owns`). The table below lists the sites that misbehave; the rest
are either parent-0 (gate-exempt: `refund_ammo`, the default-magazine and arena mints in
`mags_patches`) or already guarded and inert on a peer (`magazines_loot`, `mags_patches`,
`trader_autoinject`, `actor_stash_patch`). The drag-drop sites in `magazines`
are all reached through `on_item_drag_dropped` and are covered as one by
the `mags:drop` verb in §5.1.

| Site | Condition | Result on a peer |
| --- | --- | --- |
| `eject_magazine` | weapon inside a box/corpse | **fatal Lua error** (§2) |
| `fast_unload_magazine` via `func_unload_ammo` | magazine inside an **inventory box** (`parent_is_box`) | `mag_data.loaded` is emptied first, then `create_ammo(…, box_id, n)` is refused — **the rounds are destroyed** |
| `fast_load_magazine` | source ammo box inside a box/corpse | `alife_release_id(box)` is refused by the release gate — the magazine gains the rounds and **the box survives: duplication** |
| `retool_mag_functor` | magazine inside a box/corpse | guarded (`if new_obj`) — silently does nothing, tool not consumed. Cosmetic; left alone |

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
   (the join handler's `fresh_rejoin`, `xrr_rpc_join.cpp`). A fresh new game has an empty `m_data`, so `load_state` sets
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
`xrRazom/gamedata/scripts/mod_patches/xrr_patch_mags_redux.script`, installed on host and peer.

### 5.1 Container verbs → the use-intent seam

`xrr_use_intent` (`WORLD_USE_INTENT`) is the general peer→host verb channel. Four verbs:

| Verb | `obj_id` | `state` | `args` | Covers |
| --- | --- | --- | --- | --- |
| `mags:eject` | weapon id | 1 | — | RMB *Eject magazine*, shift-click, `mags_patches.eject` |
| `mags:unload` | magazine id | 1 | — | `use1_action_functor` *Unload ammo*, shift-click |
| `mags:drop` | dragged item id | 1 | drop-target id, decimal | the whole drag-drop family inside the loot panel: ammo→magazine, magazine→weapon, round→chamber |
| `mags:eject_ground` | weapon id | 1 | — | Interaction Dot Marks' eject from a weapon on the ground (`ui_hud_dotmarks.eject_mag_from_ground`); the host runs it under the requester's identity (`XrrPlayerIdentityCall`) so the magazine mints into that avatar |

The peer forwards only when the target sits in something that is not its own actor; everything
inside the actor's own inventory keeps running locally, exactly as today. The host handler
validates that the parent really is an inventory box or a corpse, runs the mod's **own** function,
then marks every item it touched dirty (`host_settle`: `MarkSeObjectDirty`, plus `SetAmmoCount` for a
loose ammo box).

`mags:drop` is deliberately one verb for three operations rather than one per branch: the mod's own
`on_item_drag_dropped` is the dispatcher, so the host re-runs it with the loot-panel slot pair and
the mod decides what the drop meant. That also keeps the patch from drifting when the mod updates.
It is a *registered callback*, not a module field, so the patch swaps the registration and leaves
`magazines.on_item_drag_dropped` pointing at the original for the host to call.

The results reach the peer through channels that already exist: a magazine spawned into a
box/corpse is announced by the container creation seam (`xrr_on_box_item_added` /
`xrr_on_npc_item_added`); the mod's 0-delay `timer_eject_magazine` runs inline in the host's eject
(`with_eject_timer_inline`), because the magazine's creation would otherwise reach the peers before
its rounds; and `host_settle` voices the weapon's and any merged ammo box's state, neither of which
fires an engine event of its own.

Two deliberate behaviour changes:

- **A container-sourced ammo→magazine load is always atomic.** The mod's per-round loop frees one
  host-owned ammo box per emptied box, which the release gate refuses, so it cannot be made
  peer-safe round by round. Note the branch selection: `is_box_mode` is true only for an inventory
  **box**, so a **corpse** takes `load_behavior`, whose default is `0` = per-round
  (`magazines_mcm.script`) — the crash-report case. Run through the dispatcher host-side that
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

### 5.2 Magazine contents → the per-item `m_data` carrier

Magazine contents (`mags_storage`) and the vest flag (`xrr_vested`) are declared keys on the
per-item `m_data` carrier, in `install`: `mags_storage` applies through the mod's own
`magazine_binder.set_data` (which re-aliases `carried_mags[id]`). The mod's `carried_mags` is never
declared itself, because it means "in this machine's vest" (§7). `xrr_vested` is a boolean.
On a peer, `vested_get` sends the mod's `is_carried_mag` for its own magazines, the received flag
while a target is still pending (so the change poll never voices a half-restored vest back), and
the stored flag otherwise. On the host it returns the stored flag only while a peer avatar holds the
item and clears it otherwise, so a flag never follows a magazine into a box, onto the ground or to
another player; the host sends none of its own. `vested_apply` queues a target on a peer for a
received `true` only — a peer's vest starts empty, so a nil has nothing to restore — and
`reconcile_carried_targets` vests magazines in that peer's own inventory, holding each target 10 s
and then dropping it whether or not it matched. `xrr_vested` is xrRazom's table, so the patch prunes
it itself: per id at `server_entity_on_unregister` (Mags Reloaded releases a magazine when it is
loaded into a weapon), and on the host's first update for ids with no server entity (avatar items
are never saved). The peer's rejoin restore reads its own blob from its PeerDb record; the host's
copy feeds the host-side recaptures into that record. Mags Reloaded's `pouches` and `speed_loaders` are declared from `xrr_item_mdata`'s own
presence-gated built-ins, not from here: one patch per mod. How the carrier works:
[item_sync.md](../../guides/item_sync.md#lua-item-data-se-data-and-m_data-riders).
`mags_storage` must not go in `xrr_peer_mdata`'s manifest: it is keyed by item id, and per-item state
rides the item ([modding_guide.md §5.7](../../guides/modding_guide.md#57-per-item-state-it-rides-with-the-item)).

### 5.3 Starter magazines

A peer never runs `new_game_equippment`, where the mod grants its default mags. The host runs
`mags_patches.default_mags` under the new peer's identity from `xrr_on_peer_new_character`
(`host_starter_mags`), so they mint into that avatar. The same file also gives `mags_patches` the
`print_err` that Mags Reloaded's tooltip calls and the mod never imports.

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
- **`carried_mags` is per-owner, not per-item: replaced by the owner-scoped `xrr_vested` key.** The rider is
  declared and a peer reconciles its vest from it (`reconcile_carried_targets`, every 500 ms, holding a
  target 10 s after it matches). But `carried_mags[id]` means "in **this machine's** actor's vest", so
  carrying it with the item puts each player's vest into the other's. Cases 1–4 below were read from
  code first and are now seen in a tester run (GAMMA Mags Reloaded 1.05, a tester's host + 1 peer
  run). Tester report: *"Mags
  sometimes unequipping from Loadouts when reloading … not a full unequip, just some of them."*

  What the peer log shows. Every mag the reconcile fights over is the **host's**: `mag_svd` 31941 and
  the `mag_nato_5.56x45_drum`s 64138 / 35979 / 34121 / 37529 / 39169 sit in, and are finally destroyed
  inside, `xrr_avatar` objects whose `PlayerDummySpawn` owner is the host's netid. ~3 s after each
  rejoin's `Deferred equip`, the same three host ids log `regressed after landing` every 500 ms for
  the whole 10 s window (3 × 20 per rejoin, 260 lines), and every rejoin logs
  `carried target stuck … carried s=0/6 m=4/4 l=1/1`. The capacity is right — the ecolog suit's
  `sspm_base` 4/2/0 plus `equ_tourist_pack` 2/2/1 — the count is not.

  The chain, all in the mod's own code (`magazine_binder.script`):
  - `get_total_carried` counts every `carried_mags` entry with no ownership test, so the host's
    mags fill the peer's pouches.
  - `validate_loadout` runs from `actor_item_to_slot` for any outfit/backpack/belt item once
    `past_first_update` is set — and our join-time `Deferred equip` slots exactly those. With the
    count inflated it sheds entries in `pairs()` order, the peer's **own** mags among them: the
    tester's "just some of them".
  - `room_in_pouch` first purges every entry not in the local inventory. Each reconcile toggle calls
    it, so reasserting host mag A evicts host mags B and C, which are reasserted next tick and evict
    A: the 10 s flap.
  - Host side (inferred, no host log line): the host's own `room_in_pouch` purges the peer's entries
    from the host's `m_data` — the only copy a peer rejoin is served from — so a rejoin can bring the
    peer's mags back un-vested.

  The five cases as first read:
  1. *Host contamination (likely blocking).* `xrr_item_mdata` stores an inbound rider into primed
     `m_data`, which is the mod's own `carried_mags`, so a peer's vested mags enter the host's vest
     table: the host's `find_magazine` can reload from a magazine in a peer avatar, its HUD and
     `validate_loadout` count them, and any host vest toggle runs `room_in_pouch`'s purge, deleting the
     peer entries — the peer's next rejoin restores an empty vest. The reconcile loop's gate also
     passes on the host, so the host re-asserts peer ids into its own vest.
  2. *A peer vests a foreign magazine.* The mod does not clear the entry when a vested magazine leaves
     the inventory; a container capture carries the rider and the receiving peer vests a magazine it
     does not hold. The reconcile loop never checks that the item is in `db.actor`'s inventory.
  3. *An unroomed target retries every 500 ms forever*: a target expires only after it has matched.
  4. *A manual un-vest within 10 s of an inbound rider is reverted* as a regression.
  5. *The peer's vest entry is a decoded copy*, not aliased to `mags_storage[id]`, until the mod's next
     `set_data`; `find_magazine` reads `.loaded` from it.

  Fix built, not run in-game †: the owner-scoped `xrr_vested` key (§5.2), through the `get` hook
  `xrr_item_mdata.declare` now takes. It closes cases 1–3 (no foreign entry reaches either vest, a
  flag dies when its magazine leaves an avatar, the host no longer reconciles, a target is dropped
  after 10 s whether or not it matched). Reviewed (code reading); not run. Case 4 stays
  by design: a regression inside the 10 s hold is still reasserted, own sheds and manual un-vests
  alike. A host save made before the fix still holds peer ids in its `carried_mags`; the mod's own
  `room_in_pouch` purge removes them at the host's first vest toggle, and a `validate_loadout` before
  that can shed some of the host's own mags once. A peer's first rejoin after the update comes back
  un-vested, since the host has no `xrr_vested` for it yet. Test: host + peer with the mod
  enabled on both, host reloads while the peer holds vested mags, toggle a host vest mag, rejoin the
  peer, check its vest; grep `[xrRazom][mags] carried target`. Cases 1–4 are rows in
  [code_issues_to_revalidate.md](../../plans/code_issues_to_revalidate.md).
- **`actor_stash_patch.script`** (shipped inside this mod) replaces
  `item_backpack.UICreateStash:OnAccept` — which `xrr_patch_client.script` also replaces, at
  `on_game_start`, so ours wins and peer backpack stashes keep working, but the mod's own
  `actor_on_before_stash_create` callback is then never fired. It *also* replaces
  `item_backpack.actor_on_item_use`, where `xrr_patch_client` does something different — it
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
  `xrr_send_container_ready` (`CONTAINER_READY`) serves a peer a box the host holds offline, from its
  server entity. Every routed verb refuses in that case.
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
  the host to mint when it serves a container, which is what `xrr_mint_parts_on_look` does for
  parts from `xrr_send_container_ready` — a C++ seam this patch cannot add.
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
  only the bridge (write mirror + ownership gate + inbound hydrate + unregister clearing).
  `xrr_item_mdata.script` carries the whole
  bridge for a *declared key*, with change detection by content poll instead of setter aliases —
  so a mod that writes its table directly, with no setter at all (Mags Reloaded's `pouches` /
  `speed_loaders`), is covered by the same one-line declaration. Issue #42,
  [item_sync.md](../../guides/item_sync.md#lua-item-data-se-data-and-m_data-riders).
- One thing the next mod of this shape will hit the same way: "the host re-runs the mod's own
  dispatcher" imports that dispatcher's *local-click* semantics wholesale — its action lock, its
  key-cancellable loops, its sounds. That is a mechanism question, not a coverage one, and it is
  the reason `host_drag` had to bypass one branch by hand.

`docs/guides/modding_guide.md` has no entry for any of this. Its §5.5 "Choosing, at a glance" table offers
the per-player m_data manifest, the pstor, Peer Vars and the world manifest — nothing for *per-item*
state — and `se_object` appears only in §6.4 as a host→peer "bridge key" for a use-intent resolve.
A mod author following that table lands on the manifest and gets a third of this fix.
[modding_guide.md §5.7](../../guides/modding_guide.md#57-per-item-state-it-rides-with-the-item) covers per-item state, with a §5.5 row and the "not keyed by item id" rule in §5.2.

## 9. Open review findings

Deferred findings against `xrr_patch_mags_redux.script` and its C++ seams, most important first.
Items 1 and 5 are fixed in code but not run; 2 is confirmed in the current code; 3, 4 and 6 are
unconfirmed or untested.

1. **The m_data hold start was not reset after the hold ceiling.** It now stays latched while the
   prime stays pending (a reset there would re-hold the replayed `CLIENT_READY`) and, as level state
   (`ItemSeDataLevelState` in `sync/xrr_item_se_data.cpp`), resets at session end and on a level
   change †.
2. **Dot Marks is folded into `xrr_patch_mags_redux.script`**, against the one-patch-per-mod rule.
   It wants its own file.
3. A ground eject with `retain_round` left peers at ammo 0 while the host had 1. Possibly closed:
   `set_ammo_elapsed` now calls `xrr_on_item_ammo_set`, which on the host voices a world item's
   count. Test it.
4. `carried_mags` ships full round stacks (`carried_mags[id]` is the mod's magazine table, `loaded`
   stack included). No item-rider size bound was found; the 32 KB cap is `XRR_PEER_MDATA_VALUE_MAX`,
   which bounds peer m_data, not item riders.
5. A failed host ground eject used to skip `MarkSeObjectDirty`; `host_ground_eject` now marks the weapon dirty either way †.
6. World-item rider writes are voiced per call site only, not at one seam.

Not yet tested in-game: the `xrr_use_intent.requester_avatar` helper and the WPO gate fix †. The WPO
fix: `mag_support.is_mag_loaded` read the empty `no_mag`
entry an eject leaves behind as loaded, so a field strip after a Dot Marks eject was refused.
Test: a peer ejects a magazine from a weapon on the ground, then field-strips it.
