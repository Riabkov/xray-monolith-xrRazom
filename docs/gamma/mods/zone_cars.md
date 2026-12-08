# Zone Cars — Vehicle Overhaul 2.0

Triage of Zone Cars 2.0 (`ZoneCars_VehicleOverhaul_v2.0.zip`, 65 scripts, ~7.9k lines), slated for
the next GAMMA release. It is not in the current GAMMA profile, and neither is its 1.9. Nothing below
was run: the mod is not installed anywhere, and every co-op claim is read from its scripts and our
code †. Nothing is patched yet.

The work is designed in [xrr_car_state_zone_cars.md](../../designs/world/xrr_car_state_zone_cars.md).
How cars work in co-op is in [vehicle_sync.md](../../guides/vehicle_sync.md); the world-half rule
and use-intent verbs are in [peer_world_actions.md](../../guides/peer_world_actions.md).

## What it adds

| Area | Scripts | What the player gets |
|---|---|---|
| Cars and models | configs, `models/vehicles/zonecars_*.ltx` | VAZ-2101/2108/2109/2110, GAZ-24/3102, Lada 2107, BMW M5 (new and worn), Kreosan; new visuals for vanilla's Niva, Moskvich, UAZ, ZAZ and tractor; rescaled bodies and collision |
| Dealers | `vehicle_dealer`, `zonecars_vasyan`, `zonecars_dealers` | A dealer NPC in the Cordon garage and Vasyan on a chair in Garbage. Each sells cars, delivered to a parking bay. The Kreosan is sold once. An MCM switch removes both dealers |
| Repair | `zonecars_repair`, `ui_zonecars_trunk` | A three-stage field repair minigame from the trunk menu (tools and parts items, up to 80 %). A paid full repair, tools, parts and a route to the parking bay at the dealers |
| Trunks | `zonecars_trunks`, `zonecars_uaz_cargo_visual`, `zonecars_trunk_models` | Per-car storage with a weight limit, behind an animated lid. The storage is a `hidden_box` created 50 m under the opener and saved in `save_state` |
| Fuel and service | `vehicle_service` | Refuel from a jerrycan (use action), a status tip on held F, map markers on owned cars, and fuel kept across loads |
| Level change | `vehicle_travel` | Drive through a level changer and arrive seated, with the car moved to a clear spot. It rewraps Cars Fixes' and YACS's eject so the driver stays seated |
| Driving | `zonecars_manual`, `_handbrake`, `_engine_wear`, `_suspension_limits` | Sequential manual gearbox (LShift/LCtrl), a latching handbrake, failed starts and stalls below 60 % health, and authored spring and damper rates |
| Cockpit | `zonecars_driver*`, `_gears`, `_ignition`, `_steering75`, `_dashboard`, `_cabin_sway` | First-person hands on the wheel, key and gear lever; a ±75° steering wheel; HUD gauges; head inertia |
| Doors | `zonecars_doors`, `_door_audio` | Front doors swing open; the first Use opens the door and the second boards; exiting opens the door first |
| Lights, marks, sound | `zonecars_rear_lights`, `_skidmarks`, `_skid_audio`, `_engine_audio`, `_radio`, `_vehicle_suspension`, `_niva_suspension_visual` | Brake, tail and reverse lamps; surface-dependent tyre marks and squeal; replacement engine sound; an in-car radio; render-only suspension parts and a mirror charm |

Every engine method the mod calls exists in our build (`CarScript.cpp`, `script_attachment_script.cpp`,
`level_script.cpp`), `force_set_rotation` and the 8-argument `wallmarks_manager():place` included.
Every car model carries a `seat_right` bone, and the UAZ, ZAZ and Kreosan also carry `seat_back`. So
passenger seats exist on all cars except the tractor.

## Works as it is

- **Driving the car.** Gearbox, handbrake, engine wear and suspension rates act only on the
  simulating machine, and their result rides the pose stream (gear byte, engine flag). Suspension
  rates are written from the same asset tables on every machine, so the host's copy of an undriven
  car has them too.
- **Cockpit and HUD** for the driver: hands, ±75° wheel (it reads the native steer bone, so it turns
  on copies too), gauges, cabin sway.
- **Tools and parts purchase:** an actor-parented `alife_create`, which the peer create gate allows.
- **Dealers are seen by peers.** A parentless stalker rides creature rows
  ([world_sync_creatures.md](../../guides/world_sync_creatures.md)), so the host's dealers are mirrors
  on a peer.
- **Level change on GAMMA.** `axr_main` runs `on_game_start` in name order, so
  `xrr_patch_level_change_cars` wraps `_G.CALifeUpdateManager__on_before_change_level` around
  `vehicle_travel`'s hook. Today every player leaves the car before the mod's `capture` runs, so the
  mod's arrive-seated feature is off in a session, though it works solo. The design's
  [2i](../../designs/world/xrr_car_state_zone_cars.md#2i-seated-through-a-level-change) makes our
  eject follow the loaded mods instead.

## Needs work

Ranked by what a player notices.

### 1. Another player's car is silent

The mod's car configs set the native engine loop to a silent file (`snd_name =
zonecars\engine_global1\silent` in every `zonecars_manual_*.ltx`; `bmw_i6_v2\engine_silent`).
`zonecars_engine_audio` plays the real sound, gated on `native:IsActiveEngine()` in its local `tick`.
On a frozen copy `IsActiveEngine()` is always false, so a car driven by another player has no engine
sound for anyone, passengers included. The streamed rpm is already in `m_current_rpm`, so `GetRPM()`
is right on a copy.

The same false engine flag also:
- leaves the dashboard tachometer at 0 for a passenger (`zonecars_dashboard`);
- keeps the reverse lamp off (`zonecars_rear_lights`);
- lets `zonecars_repair.quote` start a repair on a car someone else is driving, because its
  engine-running refusal reads the flag.

**Cause, in our sync.** `freeze` clears the flag (`CCar::xrr_engine_to_replay`), and the stream's
engine edge drives `m_car_sound` directly (`apply_flags`), so the copy's engine state is a
hand-rolled substitute for the engine's own. The flag was cleared to keep fuel, stalls and drive
forces inert on a copy. The stall check and `UpdatePower` are already skipped on a copy
(`xrr_vehicle_is_kinematic` in `CCar::PhDataUpdate`), and `Drive` stays inert because a copy's clutch
is never engaged. `UpdateFuel` and the drone branch still read the flag ungated.

**Proposed, a general fix in its own commit:** the copy's engine follows the stream through the
engine's own state.
- The engine edge calls `StartEngine` / `StopEngine`, which set the flag, the sound and the exhausts.
- `freeze` keeps the flag and only puts the drive in neutral.
- `UpdateFuel` and the drone branch move under the kinematic gate, which also moves inside
  `UpdatePower`.

Then `IsActiveEngine()` is right without a Lua change, exhaust smoke replicates (today it does not),
and `CarExplode`'s own `StopEngine` silences a wreck, so `silence` is deleted. The starter and stall
clips play only on a change in the stream; a car that is already running when a peer first sees it
starts silently (`xrr_engine_from_replay`, reworked), so a joiner hears no phantom starter. A script
that stops a copy's engine locally, such as `zonecars_engine_wear` on a passenger, is undone silently
at the next replay tick once `apply_flags` compares the stream's flag with the car's own. The
design is [xrr_car_state_zone_cars.md](../../designs/world/xrr_car_state_zone_cars.md#1a-the-engine-flag-on-a-copy).

### 2. Passengers are treated as the driver

`get_attached_vehicle()` returns the car for a passenger (passengers share `m_holder`), and Lua has no
seat query. Every Zone Cars script reads "attached" as "driving". For a passenger:
- `zonecars_driver` draws a second pair of hands on the wheel;
- `zonecars_ignition` plays the key gesture on kDETECTOR;
- `zonecars_manual` swallows LShift/LCtrl and advances a gear counter that does nothing;
- `zonecars_gears` moves the lever by that counter;
- `zonecars_handbrake` toggles a latch that does nothing;
- `zonecars_rear_lights` lights brake and reverse lamps from the passenger's own W/S;
- `zonecars_engine_audio` takes the passenger's W/S as throttle load;
- `zonecars_doors` opens the driver's door (`left_door`) when a right-seat passenger exits;
- `vehicle_travel.finish` calls `attach_vehicle(car, true)` with the default seat, so a passenger can
  take the driver seat after a level change. With the passenger gate the passenger's `capture` never
  runs, so only the driver's `finish` does. Whether a player stays seated at all follows the loaded
  mods: the design's 2i makes our eject stand down where Zone Cars keeps the driver seated.

Every target is a `local function current()` or similar, called from the module's `actor_update`.
**Decided:**
- Bind a seat query, `vehicle_seat()` on the game object (`CCar::SeatOf`, already in C++). This is an
  engine feature, ungated, with a row in `upstream-divergence.md`.
- In `xrr_patch_zone_cars`, gate the affected entry points for a passenger (`vehicle_seat() > 0`)
  only. On foot the modules run their cleanup, and `zonecars_engine_audio`, `zonecars_rear_lights`
  and `zonecars_doors` do world-wide work in the same `actor_update`, so those three get key-level
  gates only. `zonecars_engine_wear` is gated too. The per-module table is in the design (2h).
- A passenger may work the radio, as the mod allows anyone seated. `vehicle_service.track` skips the
  car a passenger sits in, so riding along never marks a car as "My vehicle".

The `zonecars_*` modules register their callbacks in their own `on_game_start`, which runs after ours
(name order), so the wrap is in place before they register. `vehicle_travel` runs before ours, and
its level-change capture replaces `_G.CALifeUpdateManager__on_before_change_level` directly, so that
global is wrapped.

**Rejected:** `get_attached_vehicle()` returning nil for a passenger. The getter's readers need it to
mean "in a car":
- on a peer, `_g.CALifeUpdateManager__on_before_change_level` is the only thing that moves the car
  the local actor sits in, in any seat, and the host refuses its own move of that car;
- Areas Transition's `ui_sr_teleport` takes its vehicle branches only when it sees a car;
- Zone Cars itself refuses refuel, field repair and trunks while the getter returns a car.

### 3. Gear on a copy and after a hand-over

`zonecars_manual` keeps the gear in a local `records[car:id()]` on each machine, starting at 1, and
never reads the engine gear: its comment calls the getter unsafe on old exes. Attaching does not
reset the engine's transmission. So after another player drove the car, the new driver's HUD, lever
and shift target count from 1 while the car sits in the gear the stream left it in.

`records` is a column-0 local, so an unlocalizer entry makes it a module field. **Decided:** one
update after the local actor takes the driver seat, the patch writes the car's record with its real
gear (`CurrentTransmission()`), so the counter follows the car. The delay is needed because our own
`release` runs after the attach callback and sets the streamed gear. Shifting the car to 1 instead
(`Transmission(1)`) was rejected: it clunks and cuts wheel torque until the shift completes. On an
automatic car (BTR, VAZ-2108, and the Volga, whose "manual" config sets `auto_transmission = on`)
`get_gear` returns nil and the record is unused. On an observer's screen the lever is only cosmetic: `zonecars_gears` samples it only
for the attached car.

A copy's own gear field does not follow the stream today: `apply_flags` plays the gear-change clip
but sets the gear only at freeze and release, so `CurrentTransmission()` on a copy is stale. The
design fixes that in 1a.

### 4. Peers cannot buy cars

`vehicle_dealer` and `zonecars_vasyan` spawn the car with a parentless `alife_create`, which a peer is
refused. The script then tips "spawn failed" and takes no money. **Proposed:** a
`zc:buy` verb carrying the section and dealer:
- The peer pays only after the host has spawned the car. The host checks the parking bay and, for the
  Kreosan, its own `kreosan_sold`.
- The car reaches every peer as a world row.
- `zonecars_vasyan`'s saved state joins the synced world data, and a wrap of `kreosan_available` reads
  it on a peer, so a sold Kreosan shows as sold in every player's dialog.

The seam is the generated `buy_<section>` dialog actions (module globals). `parking_free` checks only
the local actor and a-life creatures, so the host can drop a car on a peer standing in the bay. The
check should include avatars †.

### 5. Repairs never reach the other machines

`zonecars_repair` writes health with `SetfHealth` (`pay_repair`, `update_field` via a local
`set_health`).
- **On the host** the write fires no `ApplyDamage`, so no `VEHICLE_DAMAGE` goes out. This is the
  existing repair gap in vehicle_sync.md.
- **On a peer** the write lands on its own copy only, and the next damage message overwrites it. A
  peer pays a mechanic for nothing and spends its parts on a field repair for nothing.

Two engine defects also bite solo play:
- **A repair from level 2 is undone at once.** Level 2 arms the fuse, and the armed fuse
  (`CDelayedActionFuse::Update`) drains health back to about 0.33 at the next update, in vanilla too.
- **`StopDamageParticles` can crash.** `CCarDamageParticles::Stop1` / `Stop2` look the bone up by
  exact name with only a `VERIFY`, while `Play1` / `Play2` used the nearest listed bone. Zone Cars'
  Moskvich (`particle_bones1 = right_light`) and vanilla's Moskvich, GAZ and bus configs have a damage
  bone outside `[particle_bones]`, and Zone Cars' repair calls `StopDamageParticles` †.

- **General fixes, own commits.**
  - Engine, ungated: particles stop by name; `DamageLevel` clamps health; the fuse gains a `Disarm`;
    `CCar::shedule_Update` detects a health rise from any writer (`set_health_ex` bypasses
    `CCar::SetfHealth`), lowers `CDamagableItem::m_level_applied`, which never goes down today, stops
    only the particles of the levels dropped, and disarms the fuse below level 2.
  - Co-op: the host sends health whenever it differs by 0.01 or more from what it last sent, either
    way, not only on a damage level. A repair inside one level (0.70 → 1.0) reaches peers, and so does
    damage inside one (1.0 → 0.70), which today leaves the mod's "healthy" refusal, field-repair limit,
    engine wear and dashboard up to a third off on a peer.
- **Mod patch.** A `zc:repair` verb carrying the car and either `full` (the mechanic) or the field
  repair's rise. The host applies it to its own health and clamps it: 1.0 near a dealer, the mod's
  `field_limit` elsewhere. The seams are `pay_repair` and `update_field`, which are globals.

### 6. Trunks on a peer

A peer opening a trunk gets the menu and the repair minigame, but **Open** fails: `ensure_storage`
creates the `hidden_box` with a parentless `alife_create`, refused on a peer, so the script tips
"unavailable". The link from a car to its box (`saved`) lives in the host's `save_state` only, so a
peer also sees the host's loaded trunk as 0 kg. The design needs:
- a host-created box per car, keyed in the host's table;
- a verb that brings it online under the opening player;
- container sync for the contents, which an `S_INVBOX` row already has.

After a load, `saved` is the host's `m_data.zonecars_trunks` itself (`reset` adopts it by
reference), so the host can add entries there. The mod opens the box with `ui_inventory.start`, which
skips our container-open request, and its `reset` closes an open trunk, so the peer mirror must never
call it per update. The design (2g) covers both. Two players opening one trunk at once are not
handled. The lid and the UAZ cargo doors animate on the opener's screen only.

### 7. Peer world-init noise and a mirror's logic

These run in `actor_update` every 3 s on every machine:
- `vehicle_dealer` and `zonecars_vasyan` re-create or `TeleportObject` their dealer and chair. On a
  peer the creates are refused, the NPC teleport is refused as host-owned, and the chair teleport
  becomes an `ALIFE_TELEPORT` request to the host.
- `zonecars_vasyan.keep_seated` runs `xr_logic.activate_by_section` on the mirror. A mirror's
  logic must not be switched.
- `zonecars_dealers.cleanup` releases host NPCs, which a peer is refused.

**Proposed:** rows in `xrr_patch_peer_world_init` for these three modules' world halves.

### 8. Settings that must match

The `vehicle_dealer` MCM keys `vs_dealers` and `vs_price_multiplier`, and `zonecars_engine_wear`'s
`vs_engine_stalls`, plus `vehicle_service`'s `vs_refuel` and `vs_litres` (litres per jerrycan use),
change what the host's world does. They should be host-authored:
`xrr_mcm_authority.declare("vehicle_dealer/vs_dealers", "host")` and the like. The rest is local, but
`xrr_mcm_authority` locks a whole panel and every Zone Cars MCM file adds to the one `vehicle_dealer`
panel, so a peer sees the whole page greyed out.

### 9. The host's world-row build cancels a door cycle

`zonecars_doors` wraps `bind_car.car_binder.save` to close an animating door before the save
(`prepare_save`). The host's row build calls `net_Save` on every live car (`refresh_for_row`,
`sync/xrr_world_rows.cpp`), so a row build, for example a joiner arriving, snaps shut a door the host
is opening and drops its two-step boarding. `zonecars_trunks` wraps the same `save` and closes an
open lid the same way. This is minor and rare. The fix is to skip the wrap outside a real save, if
the row build can be told apart.

### 10. Effects only their author sees

Each of these shows or sounds only on the machine that caused it. All of them are to be replicated:
a car that sounds, lights and moves differently on each screen is an incomplete replica.

**The rule, as in 1:** where the effect shows the car's own state, the copy holds that state in the
engine's own fields, filled from the stream, so any script reading the car sees the truth. Where the
state is the mod's invention, it needs a carrier of its own.

| Effect | State it shows | Engine side | Mod side |
|---|---|---|---|
| Brake and reverse lamps | the service brake (`CCar::b_breaks`), gear 0 | a brake bit in the `VEHICLE_STATE` flags (`0x40` is free) sets `b_breaks` on the copy, with its brake joints gated off; the copy's gear set from the stream (today only the clip plays); a Lua brake getter (none is bound) | `zonecars_rear_lights` decides braking from the local W/S keys (`level_input` wrap, `kFWD` / `kBACK`). It has to read the car instead, for every car in range |
| Tail lamps, dashboard headlight lamp | the headlights | already replicated (`xrr_set_lights` toggles the light bones) | same: every car in range, not only the attached one |
| Handbrake lamp (dashboard) | the handbrake (`CCar::brp`) | the second free bit (`0x80`) and a getter | read the car, not the `zonecars_handbrake` latch |
| Doors | native `CCar` doors: every Zone Cars config declares `doors = left_door,right_door`, and `CSE_ALifeCar` already saves their state. Every Zone Cars door bone is rigid, so its `SDoor` has no joint and is a state only | replicate native door state: the existing "doors are not replicated" gap, closed generally (vanilla cars benefit too); and the Lua door calls, which today refuse a door with no joint (`CCar::is_Door`), find it | `zonecars_doors` hides the native door bone and swings an attachment on a Use-key timer. It has to drive the native door (`DoorOpen` / `DoorClose`, bound) and animate from its state |
| Suspension travel | the wheel positions | per-wheel travel in `VEHICLE_STATE`, about 4 B; `hold_parts` stops pinning wheels at their freeze-time offset | nothing: its suspension scripts already run for every car and read the wheel bones |
| Skid marks and squeal | slip, from wheel bone motion | sideways slip shows in the replayed pose; a copy's wheels roll without slip, so wheelspin and locked wheels do not | run for every car in range, not only the attached one |
| Fuel | `m_fuel` | the existing fuel gap: the simulating machine burns it and is its one writer; the level rides `VEHICLE_STATE`; a refuel is a request to that machine through the host. Open, save included, since the engine refills the tank at every load | `vehicle_service.action_refuel` (a global) is the seam |
| Trunk lid, UAZ cargo doors | the mod's own open/closed, unless a model's lid is a declared native door (none is today) | a generic per-object state carrier, if one is wanted, or the trunk verbs of 6 | animate from that state |
| Radio | the mod's own receiver | none; one message (car, source, track, start time) | the receiver and player live in locals, and `command` works only for the seated menu car; tracks come from each machine's own folders |

So the engine side is the foundation: brake and handbrake bits with getters, native door replication,
wheel travel, fuel. All are general gaps in their own commits, useful to any car mod and to vanilla
cars. They are not enough alone: the lamp, door and skid-mark scripts read the local keyboard and
the car the local actor sits in, both in module locals. The mod side is reached without copying any
of its scripts: wraps, unlocalizer entries for the locals, a few exact-string rewrites and two
script events (`zc:lid`, `zc:radio`). Each rewrite keeps the mod's solo behaviour. The per-effect
seams are in the design's
[stage 3](../../designs/world/xrr_car_state_zone_cars.md#stage-3-the-effects-other-players-see).

## Classification

- **General gaps, each its own commit:**
  - A copy's engine follows the stream through the engine's own state (1).
  - Seat query binding (2).
  - Damage levels un-applied on a health rise (engine), and health sent to peers within 0.01 (5).
  - The Lua door calls reach a door with no joint (engine, 10).
  - A peer's level-change request runs no change-level hook, and the host's carry saves a car before
    moving it (design 2i).
  - `b_breaks` cleared when the driver leaves (engine, 10).
  - `StartEngine` clears a pending stall, `SDoor::Close` on a broken door, a door restored mid-swing
    (engine; design 1a, 1d).
  - Fuel (10).
  - Brake and handbrake on the copy, with Lua getters, and wheel travel, in `VEHICLE_STATE` (10).
  - Native door state replicated (10).
- **One mod patch, `xrr_patch_zone_cars.script`:**
  - Passenger wraps (2).
  - Gear seed (3).
  - `zc:buy` (4), `zc:repair` (5) and trunk verbs (6).
  - MCM declarations (8).
  - Observer effects (10): lamps, doors and skid marks for every car through unlocalizer entries and
    rewrites (`configs/unlocalizers/`, `configs/xrr_rewrites/`); the lid and radio carriers.
- **Rows elsewhere:** the peer world-init mutes (7) go in `xrr_patch_peer_world_init`.

The mod's `veh_btr_u_01.ltx` and `meshes/dynamics/vehicles/veh_zaz968/part/*` collide with G.A.M.M.A.
Vehicles Edits and Anomaly 1.5.2 fixes; MO2 priority decides the winner. Model userdata is outside
the config fingerprint, so every machine must run the same files.

