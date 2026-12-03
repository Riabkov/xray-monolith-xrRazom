# Mod investigation — GAMMA Overhaul for Attachable Tacticoolness (BETA 1)

Read from the mod's unpacked archive; the mod is outside the `G.A.M.M.A` profile. Run by eye on GAMMA
with two players: attachments install and detach, and one player's changes show on the other's
machine. Nothing else here was run: every other claim is read from the mod's scripts, †. The model
the patch implements is [xrr_script_attachments.md](../../designs/features/xrr_script_attachments.md),
layer 1.

Patch: `mod_patches/xrr_patch_tacticoolness.script`. It is inert without the mod
(`owc_rail_place` absent) and its UTLF battery part without `utlf_battery`.

## 1. What the mod does

Rails on every supported gun, and items that sit on them: sights, adapters (mounts), magnifiers,
GL sights, irons, lasers, flashlights, bipods. Installing an item usually consumes it; the gun's
record is then the only trace of it. Each attachment is drawn twice: a HUD child for the holder's
first-person view (`owc_optics`) and a World twin on the third-person model (`owc_world_twins`),
built from the gun's layout when it is not in the local actor's hands.

State lives in two stores: se vars (`ver_laser`, `owc_rail_bipod`, `utlf_tactical_light`,
`owc_secondary_sights`, `owc_rail_defaults`, `utlf_battery`), which travel in the item blob
already, and id-keyed m_data tables, which did not.

## 2. What the patch does

| Part | Mod functions it touches | Change |
| --- | --- | --- |
| Declarations | each module's `save_state` / `load_state` | `xrr_item_mdata.declare` for `owc_rail_place`, `owc_rail_adapter`, `owc_rail_adapter_height`, `owc_rail_gl_sight`, `owc_rail_magnifier`, `owc_magnifier_states`, `owc_laser_states`, `owc_model_variants_per_gun`, `owc_model_variants_secondary_rds_per_gun`. Each table is keyed by weapon id (its module clears it in `server_entity_on_unregister`). `owc_scope_lists` (`owc_scope_groups`) is keyed by weapon section and is not declared |
| Rebuild | `owc_weapon_cache.mark(w, reason)`, `owc_world_twins.pending`, `owc_world_twins.remove(o)` | On `xrr_on_item_data_applied` (held by `xrr_item_mdata` until this machine's prime, or 30 s of failed primes), an online weapon is marked `"addons"` and queued for its twins. A gun on the ground has its twins removed first: `refresh` keeps a ground gun's twins as they are |
| One writer | `owc_world_twins.refresh(o)`, `owc_rail_main_sight.sync(w)`, `owc_rail_place.give_back(sec, cond, owner)` | In a session, `refresh` and `sync` set the bracket to whether this machine does not author the gun, so a call for an authored gun nested in a foreign gun's call hands parts back; while it is set, `give_back` returns nil without creating. The previous value is restored after the call, also when it throws |
| Ownership | `owc_world_twins.npc_owned(o)` | Also true for a gun an avatar holds (`XrrPlayers():IsPlayerDummy`), in a session |
| Mount rolls | `owc_rail_adapter.place_section(w, sec, rail_name, models)`, `owc_rail_adapter.unplace(w, k)` | The host marks the gun dirty after each |
| HUD children | `owc_optics.refresh_optic_visual`, `refresh_adapter_visual`, `refresh_magnifier_visual`, `refresh_gl_sight_visual`, `sync_3dss_irons`, `sync_standard_irons` | In a session, return false for a gun outside the local actor's inventory |
| Battery | `utlf_battery.stop_drain`; the `utlf_battery` se var through `xrr_patch_se_store.hold_voice` | A drain step of `utlf_battery` on a gun this machine authors is stored without a voice when the gun was voiced under 10 s ago; `stop_drain` voices what was held back |

The author of a gun is the local actor for a gun in its inventory and the host for every other gun
(`authors` in the patch). With no session every wrapper passes through.

### Where the mod differs from the design table

- `owc_rail_place.give_back(sec, cond, owner)` takes no gun. Its callers that run every frame
  (`owc_rail_accessories`' `update` over `laser.tick`, `light.tick`, `bipod.tick`; `owc_rail_sights`'
  `frame`; `owc_rail_gl_sight`'s `update` → `ensure`; `owc_rail_magnifier`'s `update`) all work on
  `db.actor:active_item()`, which the local actor authors. `light.tick` does not call `give_back` at
  all: it detaches through `utlf_modular.detach_item`. Someone else's gun reaches `give_back` through
  `owc_rail_main_sight.sync` → `place_scope` → `gone` → `take_off_riders` (a detach) or `make_room` →
  `take_off`. `sync` is reached from `owc_world_twins.refresh` → `layout` → `owc_optics.child_specs` →
  `owc_rail_main_sight.config`, and synchronously from the `owc_weapon_cache` listener
  `owc_rail_main_sight` registers, for every `"addons"` and `"load"` mark: the patch's own
  `on_item_data_applied` mark, and `on_game_load` marking every id the cache knows. The patch brackets
  `refresh` and `sync`, both called by name inside the mod, so every one of those routes runs inside
  the bracket. The 3D inventory icons and the icon test call the same `refresh`. The 2 s sweep in
  `owc_world_twins`' `actor_on_update` only releases twins (`release` → `remove`). Not covered: the
  engine-side detach of `sight_owner.detach` (`weapon_addon_detach(scope, true)`), reached only by
  `take_off(w, "sight")`; `place_scope` takes off the sight's riders and what it displaces, never the
  sight itself (read, not run).
- `owc_world_twins.queue` is a file local; the patch writes the module's `pending` table, as `queue`
  does.
- `owc_native_scopes.npc_update` is a file local, registered by its own `arm`. It is already
  host-only: it works from guns noted inside `xrs_rnd_npc_loadout.create_item_on_npc`, which
  `xrr_patch_client` makes a no-op on a peer, or loaded from `m_data.owc_npc_scopes`, which no peer
  world carries. So the patch marks the roll's only itemless write, the mount, at
  `owc_rail_adapter.place_section` and `unplace`. The rolled scope is a real item attached through
  the engine. Factory items (`owc_rail_defaults.check`) end in an `se_save_var` of the marker, which
  is voiced already.
- `ensure_optic_visual`, `ensure_rail_child` and `ensure_irons_child` are file locals of
  `owc_optics`. Their callers from outside the file are the six public functions the patch wraps;
  inside the file, `rebuild_runtime_visuals` builds the held gun only. The test is the local
  actor's inventory, not its hands: the Attachment View edits a gun in the ruck, and the held gun's
  children are rebuilt when it is drawn (`update_runtime_visual_lifecycle`).
- `utlf_battery`'s `drain_tick` and `save_for_weapon` are file locals, and `drain_tick` runs from a
  time event, so its write cannot be bracketed. The patch registers a filter for the `utlf_battery`
  key with `xrr_patch_se_store.hold_voice`; xrRazom's `se_save_var` wrapper asks it before the
  store, under `pcall`, and skips only the dirty mark, so the store and every other wrapper still run
  whatever the wrap order, and a filter that throws voices the write. Received blobs are stored
  through the same `se_save_var`, so the filter first ignores a gun this machine does not author or
  that has no client object. It then tells a drain step by value: the same `battery_type`, a charge no
  higher than the stored one and above `BATTERY_CRITICAL`, with the gun voiced under 10 s ago. A new
  battery, a removal, a charge rise and the last write before depletion are voiced at once and restart
  the window.
- **Scope order on a peer.** `owc_scope_groups.load_state` with no `owc_scope_lists` (a peer's
  m_data never has them from a save) seeds the lists from `release_seed` and re-applies, so a peer's
  order can differ from the one `on_game_start` applied, and from the host's. xrRazom resolves a scope
  by section against each live weapon's own `m_scopes`
  ([item_sync.md](../../guides/item_sync.md#modular-scopes)), so a difference between machines is
  harmless. Within a peer the order is settled before any weapon object exists: `load_state` fires only
  from Lua `xrr_peer_mdata_apply`, reached through `xrr_apply_join_world` in
  `CLevel::xrr_net_start_world`, ahead of `SLS_Default` and while the actor is still offline (the
  precondition `inject_at_world_create` checks), so no object has gone online and no `CWeapon::Load` has
  run for a game object. `IGame_ObjectPool::create` loads every object fresh; the prefetched instances
  are never handed out. With an empty peer blob, or nothing pending, `load_state` does not fire and the
  `on_game_start` order stands for the session. The patch adds nothing here (read, not run).

## 3. Open cases †

- None of the cases below was checked on its own; the two-player run covered installing, detaching
  and seeing the other player's changes.
- **3DSS hooks given a nil item.** Off the author `give_back` returns nil, and two callers pass it on:
  `owc_rail_sights`' `lift` to `on_canted_removed`, and `owc_rail_magnifier`'s `give_back` to
  `z_3dss_thermal_battery.on_magnifier_removed`. The local 3DSS (`410- 3DSS for GAMMA`) guards a nil
  in `on_canted_removed` and has no `on_magnifier_removed`, so the mod expects a 3DSS build not read
  here.
- **Every applied blob re-lays the gun**, changed or not, including a teammate's battery voice every
  10 s while the light is on. A layout is per gun per change, not per frame.
- **The rolled scope's rail entry** (`owc_rail_place`'s `sight`) is written by each machine's own
  `place_scope`, from the engine scope. It is assumed to come out the same everywhere; only the mount
  is voiced. The alternative, a `owc_weapon_cache.on_change` listener voicing every host mark on an
  NPC or ground gun (`place` and `remove` mark through `changed`), would voice every layout pass
  of every NPC gun that comes online.
- **Rebuild writes off the author.** A non-author's layout still writes `owc_rail_place` entries
  locally; they stay until the author's next blob replaces them (design, "The second writer").
- **Key types.** `owc_magnifier` also clears `states[tostring(id)]`; whether a string-keyed entry is
  ever written was not traced. A string key captures as nil, a delete.
- **No flashlight or bipod twin** on a teammate's gun: `owc_world_twins.layout` builds neither.
- The by-eye checks in the design's "Order and gates", step 4: host + 2 peers, every kind installed
  and detached on each machine, an NPC's rolled scope and mount the same on all three, no item gained
  or lost over drop, loot, trade and rejoin, and bytes per second with the light on.
