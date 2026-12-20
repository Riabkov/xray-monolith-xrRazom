# Mod investigation — Hideout Furniture (Aoldri) + satellites

Investigated on a GAMMA host and a flattened GAMMA peer. Method:
[CONTRIBUTING.md](../../../CONTRIBUTING.md#mod-compatibility).

Inventory and root causes from the original investigation: the world seed it names
(`JOIN_WORLD_SEED`) and the join objects-auth (`JOIN_OBJECTS_AUTH`) have since been replaced by world
rows ([world_sync_objects.md](../../guides/world_sync_objects.md)). How it works now:
[peer_world_actions.md](../../guides/peer_world_actions.md#hideout-furniture).

> The log excerpts below are from the CTD run. The peer's log was not kept.

## 1. Mod identity

Active MO2 profile is `G.A.M.M.A` (`ModOrganizer.ini` → `selected_profile`). The
enabled core is:

| Mod | modlist | Role |
| --- | --- | --- |
| `245- Hideout Furniture - Aoldri` | **+** | core — placement, binders, types, obj manager |
| `245- Hideout Furniture 1.2.0 - Aoldri` | **−** | **disabled** — older, different architecture |
| `349- Hideout Furniture Expansion - Maid & HarukaSai` | + | stoves, clocks, fans, storage boxes |
| `385- Even More Hideout Furnitures - facelessez` | + | walls, doors, artefact displays |
| `470- Gadgets for Hideout Furniture` | + | alarm, harvester, trading computer |
| `473- Hideout Cat for Hideout Furniture` | + | cat |
| `SixSloth's & Veerserif's … 2.2.1 GAMMA patch` | + | GAMMA rebalance of lights/stashes/workshop |
| `Veerserif's Hideout Furniture Craft and Trade` | + | craft/trade recipes |
| `Barnacle's Double Click to Place Furniture` | **−** | disabled |

> ⚠ Read `245- Hideout Furniture - Aoldri`, **not** the `1.2.0` folder. The disabled 1.2.0 copy has a
> different, older API (`createObject`/`createLightData` globals, `aol_bbox`, no `hf_obj_manager`).
> Reasoning from it produces wrong conclusions.

The satellites all reuse the core's `bind_hf_base` wrapper class, `hf_obj_manager` store and
`hf_furniture_types` dispatch — so a fix at the core level covers the family.

## 2. Mechanism — four instruments

Placement flow: inventory item → `func_place_item` → `start_placing_item` (bbox preview,
`actor_on_update`) → `on_key_press(kUSE)` → `create_object` → item released.

`create_object` (`placeable_furniture.script`) uses **four** distinct persistence/state
instruments. Only one of them is something xrRazom replicates today.

### I1 — Server-entity creation
`alife_create(placeable_section, location, lvid, gvid)`, then `obj.angle = …`. Plain runtime
CSE mint, world-parented (`ID_Parent == -1`). The source inventory item is then
`alife():release(alife():object(item_id), true)`.

### I2 — CSE state-packet rewriting
`utils_stpk.set_lamp_data(data, obj)` / `set_physic_data(data, obj)`, which terminate in
`sobj:STATE_Read(stpk, size)` (`utils_stpk.script`). This rewrites **the server entity's
own serialized state**:

- lamps: `main_color`, `main_range`, `main_bone`, `main_cone_angle`, `light_flags`,
  `volumetric_*`, `visual_name` — assembled in `hf_furniture_types.modify_light_data`
- every placeable: `object_flags` bit 128 cleared in `create_object`

**This is load-bearing.** `[placeable_light_altar]` (`items_hf_nomad_lights.ltx`) declares
*no* engine light parameters at all — no `color`, `range`, `light_flags`, `main_bone`. They exist
only in `[definition_light_altar]`, which is read by the **script**, not the engine. A lamp
reconstructed from section + visual alone is a default-constructed
`CSE_ALifeObjectHangingLamp` with zeroed light data.

### I3 — `se_object` mdata
`hf_obj_manager` (`hf_obj_manager.script`) stores `hf_data = {is_on, condition, is_world_obj}` via
`se_save_var(id, nil, "hf_data", …)` → `alife_storage_manager.get_state().se_object[id]`
(`se_save_var` in `_g.script`). Read back with `se_load_var`. Purely Lua-side; invisible to the CSE packet.

### I4 — Callback surface
`aaa_hf_callbacks.script` declares three callbacks, which is a clean hook surface for a future
peer→host placement-intent patch (no monkey-patching needed):

- `hf_on_furniture_spawn` (id) — fired inside `create_object`
- `hf_on_furniture_place` (id) — fired after placement completes
- `hf_on_before_furniture_release` (id) — must be called by anything releasing furniture

## 3. Entity classes — why replication splits

| Furniture | Section base | `class` | CSE type | `CSE_PHSkeleton`? |
| --- | --- | --- | --- | --- |
| Psy-lamp / lights | `placeable_light_altar` | `SO_HLAMP` | `CSE_ALifeObjectHangingLamp` | **yes** |
| Props / countertops | `placeable_*` | `O_PHYSIC` | `CSE_ALifeObjectPhysic` | **yes** |
| Crates / stashes | `placeable_case`→`inv_backpack`→`inventory_box` | `S_INVBOX` | `CSE_ALifeInventoryBox` | **no** |

Declarations: in `xrServer_Objects_ALife.h`, `CSE_ALifeObjectPhysic` and `CSE_ALifeObjectHangingLamp`
use `SERVER_ENTITY_DECLARE_BEGIN2(…, CSE_PHSkeleton)`; `CSE_ALifeInventoryBox` uses
`SERVER_ENTITY_DECLARE_BEGIN(CSE_ALifeInventoryBox, CSE_ALifeDynamicObjectVisual)`, with no skeleton
mixin.

This single fact explains the observed split, because
`xrr_is_world_object_se` ([`xrr_world_objects.cpp`](../../../src/xrGame/xrRazom/sync/xrr_world_objects.cpp)) requires the
`CSE_PHSkeleton` mixin.

## 4. Coverage now — world rows

Of the two channels this investigation found, the join-only world seed is retired, and
`WORLD_OBJECT_SPAWN` now carries only what rows do not: break debris and unsaved objects
(`filter_root`, `sync/xrr_world_rows.cpp`). Every furniture class (lamp `CSE_ALifeObjectHangingLamp`, prop `CSE_ALifeObjectPhysic`,
crate `CSE_ALifeInventoryBox`) is a saveable, parentless runtime mint, so the cut and the creation rows
carry it alike ([world_sync_objects.md](../../guides/world_sync_objects.md)); the `CSE_PHSkeleton` split
of §3 no longer decides anything. A row is `Spawn_Write(TRUE)` + `UPDATE_Write` + the `se_object` blob
(`write_row_entry`, `sync/xrr_world_rows.cpp`). `create_object` finishes its state-packet rewrites and
`hf_obj_manager.set_data` inside one Lua call, and the creation drain (`xrr_creation_rows_host_tick`)
writes the row later, so the row sees the finished entity.

| Instrument | Join (cut) | Placement (creation row) | Later changes |
| --- | --- | --- | --- |
| I1 entity | ✅ row, all three classes | ✅ row, all three classes; a peer places through the `hf:place` verb | pickup: `STATIC_RELEASED` (an online lamp or prop also gets `WORLD_OBJECT_REMOVE`) |
| I2 CSE state | ✅ in the row (`STATE_Write`) | ✅ in the row, light data included | none needed: HF writes it only at creation. An unfrozen prop's pose rides `PHYS_STATE_BULK`; the radial freeze toggle is local |
| I3 `se_object` | ✅ cut sidecar, applied before `on_register` | ✅ the row's se blob, stored before the record goes online | ✅ `SE_MUTATE`: lamp `is_on`, fuel, links. A peer's own write is not voiced |
| I4 callbacks | host-local | host-local; `hf_on_furniture_place` is not fired for a peer's placement | — |

Crate contents ride the row's subtree, then item facts. The linked boxes (workbench, stove, harvester)
are separate rows created by host verbs ([peer_world_actions.md](../../guides/peer_world_actions.md#linked-stashes)).

**S1** is closed by the row's se blob (and `CGameObject::shedule_Update` skips a binder whose server
entity is lost). **S2 no longer holds**: the lamp's light data rides the row. **S3 no longer holds**: a
crate is a creation row the moment the host places it. **S4** is the `hf:place` verb. Read from code, not
re-run in-game †.

**The save migration is muted on the peer.** `hf_version.actor_on_init` compares `m_data.hf_version` with
the mod's version. A peer's m_data is fresh, so it has none, and the migration's `reinit_obj_data` would
reset `hf_data` to `{}` on every placed fixture: lamps go dark, and fuel and `is_world_obj` are lost. The
rows already carry the host's migrated state, so `xrr_patch_peer_world_init` unregisters the callback.

## 5. Observed symptoms → root causes

### S1 — Peer CTD when host places a psy-lamp — **CONFIRMED**

Host log:
```
[21:57:20.315] placeable_furniture: state=PLACING
[21:57:20.659] [LSS] Spawning object [placeable_light_altar3052][placeable_light_altar][3052]
```
Peer log:
```
[LSS] Spawning object [placeable_light_altar3052][placeable_light_altar][3052]
! [LUA] bind_light_furniture.script:10: attempt to index a nil value
FATAL ERROR … CScriptEngine::lua_pcall_failed
… CPHScriptCondition::is_true → CPHCommander::update → CLevel::OnFrame
```

Root cause: the failing line in `bind_light_furniture.script` is
`if not hf_obj_manager.get_data(obj_id).is_on then` — an unguarded index of `se_load_var(…,
"hf_data")`, which is **nil on the peer** because **I3 is not replicated**. The lamp itself
arrived fine (it passes `xrr_is_world_object_se`), which is precisely what makes the binder run.

Two crash sites, not one: `placeable_light_wrapper:update` has the identical unguarded
pattern and would fire on the next tick regardless.

The mod is not wholly at fault — `create_object` calls `hf_obj_manager.set_data(obj.id, {})`
before the binder can run, so on a single machine the invariant "data exists before binder" holds.
Replication breaks the invariant, not the mod.

### S2 — Mirrored lamp would be wrong even without the crash — **CONFIRMED (static)**

Even with S1 guarded, `spawn_world_object`
([`xrr_world_objects.cpp`](../../../src/xrGame/xrRazom/sync/xrr_world_objects.cpp)) mints
the lamp from section + visual + transform. Because **I2 is not carried** and the section declares
no engine light params (§2), the peer's lamp has zeroed light data — no bone, no range, no colour.

Not yet observed in-game (the CTD pre-empts it). Static-only finding.

### S3 — Crates only appear after a peer restart — **ROOT CAUSE CONFIRMED, mechanism partially verified**

Crates are `CSE_ALifeInventoryBox`, which fails `xrr_is_world_object_se` (§3). They are therefore
invisible to **both** the runtime broadcast and the join objects-auth. Nothing about a crate is
live-replicated.

They *do* pass `xrr_is_static_world_seed_se` — runtime mint, `flCanSave` true, not an
item/creature/heli/group. So a **rejoin** ships them complete via the world seed, which is why a
peer restart materialises them. The host's log shows the seed carrying 1139 entries
including `475 x inventory_box`; the peer's shows `seed applied: 1139/1139 (present=0 taken=0
bad=0) in 15 ms`.

> ✅ **Verified in-game.** With the census cap raised 48→256 the full
> 54-section manifest prints, and it contains `1 x placeable_countertop`, `1 x placeable_storage01`,
> `1 x placeable_prop_med_case_1`. The latter two are `placeable_type = stash` →
> `[placeable_storage01]:inv_backpack` → `S_INVBOX` → `CSE_ALifeInventoryBox`. So **the crate class
> that fails `xrr_is_world_object_se` is carried by the seed**, which is the direct confirmation.
> (At cap 48 these were among the 6 hidden sections — `xr_map<shared_str,…>` orders by interned
> pointer, so what got cut was arbitrary.)

> ⚠ **The observed symptom does not uniquely implicate the seed.** `build_gamma.ps1` copies the
> host's entire `appdata\` over the peer's on every flatten (`/E` robocopy in `New-XrrPeerFlatten`,
> `lib/xrr-gamma.ps1`, excluding only `xrrazom_lan_id.bin`) — **savedgames included**. So a peer that was re-flattened
> starts from *the host's save*, which already contains the host's furniture. That reproduces
> "crates appear after a peer restart" with no replication at all.
>
> What survives this confound is the **source** reading: crates fail `xrr_is_world_object_se`
> (§3) and pass `xrr_is_static_world_seed_se` (§4). Those are verifiable statically and are what
> the design rests on. The log corroboration below is *not* independent evidence — read it as
> consistent-with, not proof-of.

Previously read as corroboration, now known to be explainable by the save copy: the three
pre-existing placeables (`placeable_countertop` 31746, `placeable_storage01` 32004,
`placeable_prop_med_case_1` 32256) come online on **both** machines at the same ids, and the
peer's join auth (a log line of that build, gone since) reported
`WorldObjectAuth: host=139 local_released=0 identity_links=94 spawned=0 skipped_unsafe=0`. Identical alife content — hence identical ids and a 94-way identity link — is
exactly what a copied save produces.

### S4 — Peer-placed furniture does not appear — **expected, not a defect**

No peer→host placement intent exists. `create_object` runs peer-locally, minting a peer-local id
the host never learns. Out of scope until host→peer is correct.

## 6. Classification

**General gap, not a mod patch.** Per the [triage in CONTRIBUTING.md](../../../CONTRIBUTING.md#mod-compatibility):

- I3 (`se_object` on world entities) is a *class* of mod behaviour. Any mod hanging `se_save_var`
  state off a world object hits it. The generic carrier already exists for items and is documented
  in its own header as "a GENERIC carrier … so any current/future mod key rides along with no
  per-feature code".
- I2 + I1-at-runtime is an *architectural* split: two channels model the same engine concept
  ("host created a persistent world entity"), one complete but join-only, one lossy but
  runtime-capable. That is the "two sources of truth" smell [CONTRIBUTING.md names](../../../CONTRIBUTING.md#before-you-change-something), and the reason the
  same object behaves differently depending on whether the peer was connected when it was placed.

No per-mod patch is proposed. Explicitly **rejected**: nil-guarding `bind_light_furniture` as a
band-aid — it hides S1 without addressing S2/S3 and leaves the next mod in the class to
rediscover it. (User decision.)

## 7. Open / unverified

1. **Seed manifest:** settled; at cap 256 the full manifest shows the placeables (S3).
2. **Debris `flCanSave`.** `CPHDestroyable::GenSpawnReplace` creates
   debris via `F_entity_Create` and never clears `flCanSave`; `SetNotNeedSave()` is called on the
   **source** object's skeleton, not the debris. Settled: break debris (`xrr_is_break_spawn_debris`)
   is left out of the rows and travels as `WORLD_OBJECT_SPAWN`.
3. **Peer save provenance is a test-validity hazard.** The GAMMA peer flatten
   (`New-XrrPeerFlatten`, `lib/xrr-gamma.ps1`) robocopies the host's `appdata\` over the peer's with
   `/E`, so logs *and* savedgames are overwritten: after a flatten both installs' `savedgames\` are
   byte-identical, and the peer's log carries the host's `cwd`. A freshly flattened peer starts from
   the host's world, so a test that asks "did this reach the peer?" can false-pass.
4. **Satellite binders** were not audited for the same unguarded `get_data(...)` pattern.
   `bind_hf_base:is_pickupable` guards correctly (`if not data then return true end`);
   `bind_hf_base:set_frozen` does **not**. Others unchecked.
5. Whether `S_INVBOX` furniture should route through the container channel (which already owns
   inventory-box *contents*) or the seed. Settled: world rows carry it (§4).
6. **A harvester's offline switch on the host gives its artifacts to the host's player**, whoever
   stocked it (§8) †.

## 8. Artifact harvester (`470- Gadgets for Hideout Furniture`)

The harvester stores artifacts in a hidden inventory box that it creates on first open
(`get_or_create_harvester_stash`, `bind_artifact_harvester.script`). The mod's file-local
`harvester_stashes` table maps the harvester's id to the box's id.

**The box is ephemeral by design.** `artifact_harvester_wrapper:net_destroy` always calls
`cleanup_harvester_stash(obj_id, true)`, which:
1. moves every item in the box into `db.actor`;
2. releases the box with `alife_release_id`;
3. clears the mapping.

`net_destroy` runs on every offline switch, not only on release. `CALifeSwitchManager::remove_online`
calls `xrServer::Perform_destroy`, and the client then runs `CGameObject::net_Destroy`, which calls
`CScriptBinder::net_Destroy`. So walking away from a harvester gives its artifacts back to the player and
deletes the box. On a peer this would look like a peer-side `alife_release` sweep ([cross-mod finding 1](../SUPPORT_STATUS.md#cross-mod-findings)), but it is the mod's design.

**On a peer the sweep is inert, because the peer never learns the mapping.** Two places fill
`harvester_stashes`:
- `get_or_create_harvester_stash`, only after its `alife_create` succeeds. On a peer the spawn gate
  refuses that create.
- `harvester_load_state`, from `m_data.harvester_stashes`. A peer's own save never holds a mapping,
  since the peer never creates one, and xrRazom's PeerDb `m_data` manifest
  (`xrRazom/gamedata/scripts/xrr_peer_mdata.script`) has no `harvester_stashes` key.

So `harvester_stashes` stays empty on a peer, and `cleanup_harvester_stash` returns at once.

xrRazom keeps it that way. A peer opens the box through the `hf:harvester_stash` use-intent verb: the
host runs the mod's own open and sends back the box id under the `se_object` key `xrr_harv_stash_id`
(`xrRazom/gamedata/scripts/mod_patches/xrr_patch_hf_gadgets.script`). The peer's resolver passes that id straight to
the open, with no `mirror_fn` writing it into the mod's table. Writing it there would arm the sweep on
the peer: every peer offline switch would then move the artifacts into the peer's inventory and release
a box the host owns, racing the host's own transfers. The artifact return is a host-only operation.

**A peer's pickup waits for an empty box.** The patch registers the harvester's box with
`xrr_use_intent.register_linked_box`: the host reads it through `harvester_save_state` into a scratch
table, the peer through the bridge key. The host's `hf:pickup`
(`xrRazom/gamedata/scripts/mod_patches/xrr_patch_hideout_furniture.script`) refuses while the box is stocked or
offline on its side; once it is empty, releasing the harvester runs the host's `net_destroy`, which frees
the box with nothing to move (`tools/xrr_test/tests/gamma_furniture_pickup.lua`).

**The artifact on top is a display copy.** `spawn_display` creates a second, frozen world artifact of the
active section above the harvester and records it in the file-local `harvester_displays`;
`harvester_actor_on_item_before_pickup` refuses a pickup of it. Only the host fills that table, so the
peer's own check passes and a detector shows the copy as a free artifact. The host refuses the take
instead: `host_harvester_veto` (`xrr_patch_hf_gadgets.script`) forwards
`xrr_on_peer_item_before_pickup` to the mod's own handler. Like any loose artifact with a non-zero
`af_rank`, the copy hides 5 s after it was last revealed (`SArtefactDetectorsSupport::UpdateOnFrame`),
so it shows only with a detector out, solo too.

**A peer's insert and removal run the mod's own move handlers**, since the mod's checks and the active
slot are keyed on the mapping a peer lacks. Mechanism: [peer_world_actions.md](../../guides/peer_world_actions.md#linked-stashes).

**Known conflict, not xrRazom: FDDA Redone takes the display copy.** The host takes it in
single-player too. Its
`actor_on_item_before_pickup` sets `ret_value = false` regardless of earlier vetoes and then calls
`db.actor:take_item` after its animation. Its `zzzz_liz_fdda_redone_hideout_furniture_patch` exempts
`weapon_showcase` displays only.

**Known gap: an offline switch on the host still evacuates into the host's player** †. The cleanup runs
on the host whenever the harvester leaves the host's online radius, so a box a peer stocked goes to the
host's `db.actor`. Whether that radius is the host's alone in a co-op session is unchecked.

**It rewrites its `se_object` entry every 10 s on the host, while the harvester is online.**
`artifact_harvester_wrapper:update` runs on an `UPDATE_INTERVAL_SEC = 10` timer and stores
`last_time_sec` through `hf_obj_manager`. The value differs on every tick, so the CRC change check
never suppresses it. xrRazom holds a change that only moves numbers to one send per `XRR_SE_ANALOG_MS`
(10 s, `sync/xrr_world_seed.cpp`), which matches the mod's timer. So:
- the host logs `[xrRazom][sestore] mutate -> peers: N ids` every 10 s (a count, no id);
- the peer logs `[xrRazom][sestore] mutate applied: id=… sec=…` with the harvester's id.

When an idle session shows a steady `sestore mutate` stream, read the ids in the peer's log before
suspecting an xrRazom echo.
