# Car state on every copy, and Zone Cars 2.0 in co-op

Zone Cars 2.0, slated for the next GAMMA, shows things about a car that our car sync never carried:
- engine state through Lua;
- the brake and handbrake;
- doors;
- suspension travel;
- fuel.

It also adds dealers, repairs and trunks that a peer cannot use, and its scripts treat a passenger as
the driver. The triage is [zone_cars.md](../../gamma/mods/zone_cars.md); how cars sync today is
[vehicle_sync.md](../../guides/vehicle_sync.md). Nothing here is built or run †.

**The rule this design follows.** A replay copy holds the driver's state in the engine's own fields,
so any script that reads the car sees the truth, in a mod-agnostic way. The engine paths that
*simulate* from those fields are gated off on a copy. Two sorts of state need carriers of their own:
state a mod invents (a trunk lid, a radio), and writes to a car the machine does not simulate.

Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise; engine files are under
`src/xrGame/`; scripts under `xrRazom/gamedata/scripts/`.

## Contents

- [Stage 1: car state in the engine](#stage-1-car-state-in-the-engine)
  - [1a. The engine flag on a copy](#1a-the-engine-flag-on-a-copy)
  - [1b. Passengers in the Lua contract](#1b-passengers-in-the-lua-contract)
  - [1c. Brake, handbrake, fuel and wheel travel in the stream](#1c-brake-handbrake-fuel-and-wheel-travel-in-the-stream)
  - [1d. Native doors](#1d-native-doors)
  - [1e. A script repair reaches peers](#1e-a-script-repair-reaches-peers)
- [Stage 2: the mod patch](#stage-2-the-mod-patch)
- [Stage 3: the effects other players see](#stage-3-the-effects-other-players-see)
- [Decisions](#decisions)
- [Order and gates](#order-and-gates)
- [Open](#open)

## Stage 1: car state in the engine

These are general fixes, each in its own commit, with no knowledge of Zone Cars. They also correct
vanilla cars and any other car mod. 1c and 1d change the wire, so they share one protocol bump.

### 1a. The engine flag on a copy

**Today:**
- `freeze` (`sync/xrr_vehicle_sync.cpp`) calls `CCar::xrr_engine_to_replay`, which clears
  `b_engine_on`.
- `apply_flags` starts and stops `m_car_sound` directly.
- `release` restarts a running engine with `xrr_engine_from_replay`.
- `silence` stops a wreck's replayed sound, because `CarExplode` stops only an engine whose
  `b_engine_on` is set.

So Lua's `IsActiveEngine()` is false on every copy, and every script that gates on it goes wrong:
Zone Cars' engine sound, its dashboard, the reverse lamp, the repair check.

**Why the flag was cleared:** to keep fuel, stalls and drive forces inert on a copy. In `CCar`, these
read `b_engine_on`:
- `UpdatePower` and the stall check: skipped on a copy, but only at their call in
  `CCar::PhDataUpdate` (`xrr_vehicle_is_kinematic`). `StopEngine` also calls `UpdatePower`, which on
  an `auto_transmission` car can shift the copy's gear.
- `Drive`: reached from drive input, `StopBreaking`, `Transmission`, `TransmissionUp` / `Down`,
  `DriveBack` and `ReleaseHandBreak` (from `attach_Actor`). A copy's clutch is usually disengaged
  (`Init`; `detach_Actor` → `Unclutch`), but a script-controlled car engages it with no owner
  (`CarInput.cpp` `bfAssignMovement` → `PressForward` → `DriveForward` → `Clutch`). Ungated.
- `UpdateExhausts`: particles only, wanted on a copy.
- `UpdateFuel`, called from `PhDataUpdate`: ungated.
- `CCarDrone::PhDataUpdate`: drones ride the stream too (`attach_Actor` → `m_car_drone->attach_Actor`),
  and it returns before every gate, applying hover forces and rotor motors whenever `b_engine_on` is
  set. Ungated. No Zone Cars car is a drone.

**Change:**
1. The kinematic gate moves inside `CCar::UpdatePower` and `CCar::Drive`, so `StopEngine`'s call and
   every path into `Drive` are covered. `CCar::PhDataUpdate` calls `UpdateFuel` only when the car is
   not kinematic, and runs the drone's `PhDataUpdate` only then; the drone branch keeps its `return`
   either way, since a drone may have no steering wheels and the code after it reads the first one.
   Three Zone Cars cars have `auto_transmission = on` (the BTR, the VAZ-2108 and the Volga, whose
   `zonecars_manual_gaz3102.ltx` sets it), so the `UpdatePower` gate is needed in practice.
2. `freeze` stops clearing the flag and calls `NeutralDrive` instead of `xrr_engine_to_replay`. A
   running engine keeps its sound and exhausts.
3. `apply_flags` sets the car's `b_engine_on` from the stream's bit, two ways:
   - *An edge*, the bit changed between two received states: `StartEngine()` / `StopEngine()`, which
     play the starter or stall clip, the exhausts and the flag, as on the driver's machine.
   - *A disagreement with no edge*, the car's own flag differs from an unchanged bit (the first state
     a joiner or a newly onlined car receives, or a local script's stop on a copy): set silently, with
     no starter or stall clip. `xrr_engine_from_replay` becomes this silent setter: on, it plays the
     exhausts and the looped engine sound (`SCarSound::Drive`), leaves `b_starting` clear and clears
     a pending `ascSndStall` / `ascExhoustStop`, as `StartEngine` does after the engine fix below;
     off, it stops both.

   The fuel byte (1c) is written before the engine edge, since `StartEngine` refuses an empty tank.
4. `release` no longer restarts anything: the engine already runs. It raises `m_current_rpm` to at
   least `m_min_rpm` while the engine runs, as `detach_Actor` does: the streamed rpm is a rounded byte,
   and below idle the first `PhDataUpdate` stalls the engine. It clears `b_starting`, which
   `StartEngine` sets without `m_dwStartTime` and which only the gated `EnginePower` clears.
   `xrr_engine_to_replay` and `silence` are deleted. A wreck is silenced by `CarExplode`'s own
   `StopEngine`.
5. `apply_flags` calls `xrr_set_gear(wire_gear)` whenever the wire gear differs from the car's own
   (`m_current_transmission_num`), and plays the `TransmissionSwitch` clip only when it differs from
   `applied_gear`. Today it plays only the clip, and `CCar::Init` ends in gear 1, so a fresh copy
   shows gear 1 whatever gear the driver is in, until the driver shifts. `xrr_set_gear` is silent and
   leaves the rpm alone.
6. `StartEngine`, `StopEngine` and `NeutralDrive` are private in `Car.h`; the sync calls them through
   public `xrr_` wrappers, as it calls `xrr_set_gear` now.

**Engine fix (ungated, own commit, a divergence row):** `CCar::StartEngine` clears the pending
`ascSndStall` and `ascExhoustStop` calls. `StopEngine` queues them for `UpdateCL`, and
`CLevel::OnFrame` runs our tick before the objects' `UpdateCL`. So a stop followed by a start before
the next `UpdateCL` ends with `b_engine_on` set and the sound and exhausts off, and nothing restarts
them.

**Fuel at `StartEngine`.** `StartEngine` refuses with `m_fuel < EPS`. A copy's fuel comes from the
stream (1c), so a copy whose driver has fuel can always start. Until 1c lands, the copy holds the
engine's full tank, the value set at definition load.

**A local stop on a copy.** `replay` runs `apply_flags` every tick, parked or driven, so a local
script's `StopEngine()` on a copy is undone silently at the next tick; the stop's own stall clip
plays only if the car's `UpdateCL` ran in between. 2h keeps Zone Cars' passenger-side `StopEngine` calls from happening at all.

Gate: `car_engine_copy.lua` (host + peer, new):
- The host starts and stops a car's engine.
- The peer's `IsActiveEngine()` follows both edges.
- A peer script `StopEngine()` on the copy is undone at the next tick, with the host driving and with
  the car parked.
- The host shifts gears; the peer's `CurrentTransmission()` follows. A car the host parked in gear 3
  shows gear 3 on a peer that joins afterwards.
- A peer joining near a car whose engine already runs hears no starter clip; neither does a peer that
  brings a running car online by walking up to it.
- The peer takes over a car it froze with the engine running; the engine does not stall.
- `GetfFuel()` on the copy does not fall while it plays back.

### 1b. Passengers in the Lua contract

**Today:** `CScriptGameObject::GetAttachedVehicle` returns `Holder()`, which a passenger shares, and
Lua has no seat query. Vanilla Lua never had passengers, so a car script cannot tell a passenger from
the driver.

**The getter keeps meaning "in a car".** Its readers depend on that for a passenger:
- `_g.CALifeUpdateManager__on_before_change_level` teleports the held car. On a peer this is the only
  move of a car the local actor sits in, in any seat (`sync/xrr_alife_teleport.cpp`
  `peer_teleport`, `local_actor_holds`); the host refuses its own move of that car.
- Areas Transition's `ui_sr_teleport` takes its vehicle branches (`allow_vehicle`) only when it sees
  a car; without one it moves a seated player with `set_actor_position`.
- Zone Cars refuses while seated: `vehicle_service`'s refuel (`vs_exit_first`), the mechanic's
  quote (local `mechanic_quote`, `zc_r_exit_car`), `zonecars_repair.update_field`
  (`zc_r_interrupted`), `zonecars_trunks`.

**Change (engine feature, ungated, one row in `docs/engine/upstream-divergence.md`):** a new
`vehicle_seat()` on the game object returns 0 in a car's driver seat, k in passenger seat k, and −1
otherwise, a stationary gun included (`CCar::SeatOf`). `get_attached_vehicle`, `attach_vehicle` /
`detach_vehicle`, the attach callbacks and the `HOLDERCUSTOM_NEW` stalker path are unchanged. The
mod's driver-only modules are gated on it in the patch (2h).

Gate: `car_passenger_lua.lua` (host + peer, new):
- A peer seats as passenger in a host-driven car.
- On the peer: `get_attached_vehicle()` is the car and `vehicle_seat()` is 1.
- On the host: `vehicle_seat()` is 0.
- Off a car and on a stationary gun, `vehicle_seat()` is −1.

### 1c. Brake, handbrake, fuel and wheel travel in the stream

**Names in `CCar`.** In CCar, "brake" means two things:
- **`b_breaks`** is the service brake: S held while rolling forward (`PressBack` → `StartBreaking`,
  ended in `UpdateBack` / `ReleaseBack`).
- **`brp`** is the handbrake on Jump (`PressBreaks`).

Reverse is gear 0 (`DriveBack` → `Transmission(0)`), already on the wire.

**Wire.** `VEHICLE_STATE` (`write_state`, `read_state_msg`) grows from 29 B to 31 B + one byte per
wheel:

| Field | Type | Meaning |
|---|---|---|
| flags `0x40` | bit | `VF_BRAKE`: `b_breaks` |
| flags `0x80` | bit | `VF_HANDBRAKE`: `brp` |
| `fuel` | u8 | `m_fuel / m_fuel_tank` × 255 |
| `n` + `travel[n]` | u8 + s8 each | wheel travel, in `m_wheels_map` order, 2 mm per step (±0.254 m) |

- Both new bits join `VF_STATE_BITS`. They are not edge bits: a brake change is sent unreliably at
  the next due sample (`stream` already sends whenever the flags differ) and repeated by the 500 ms
  keep-alive.
- A fuel change is sent reliably: `stream` ORs `VF_EDGE` into the flags when the fuel byte differs
  from the last one sent (`sent_fuel` beside `sent_flags`). A refuel lands on a parked car with its
  engine off, which `stream` otherwise never sends, and an unreliable one-off would never be repeated.
- The byte rounds up: any `m_fuel >= EPS` encodes as at least 1, so a near-empty tank the driver still
  runs on never reads as empty on a copy. `m_fuel_tank > EPS` is checked and the share clamped to
  [0, 1], since Lua's `SetfFuel` / `SetfFuelTank` do not clamp.
- `take_state` takes `fuel` and `travel` only from a newer stamp, as it takes rpm and gear. A copy
  keeps the last wire fuel and travel, so `send_join_states` can write them for a kinematic car.
- `freeze` seeds `wire_fuel` from the car's own tank when no state has arrived yet, beside rpm and
  gear; `apply_flags` would otherwise write an empty tank every tick until the first packet.
- A car's first send (`!has_sent`) carries `VF_EDGE`, so it is reliable. Today a car the host brings
  online mid-session gets only three unreliable final emits, and `peer_on_state` drops a non-edge for
  a car it has no entry for, so a copy could keep the load-time full tank. The send is not made from
  `host_on_car_spawned`: that runs inside `net_Spawn`, before `vehicle_service`'s `restore_fuel` (the
  car binder's first update) writes the saved fuel, and would always send the config's full tank.
  When `restore_fuel` then changes the fuel, the fuel rule above sends one more reliable state.

**Wheel travel.**
- *One frame for both sides:* the root element's frame, the one `take_parts` stores
  `PartRef::in_root` in. The wheel's rest position in it is `inv(bind[root]) * bind[wheel]` from
  `LL_GetBindTransform`, which is model-space; using the model-space bind directly would be wrong on
  any model whose root bone bind is not the identity.
- *The up axis* in that frame is `up = inv(bind[root])` applied to the model's up direction (0, 1, 0);
  the root element's own Y is not the chassis up when the root bone's bind is rotated.
- *Measuring, on the simulating machine:* travel = `dot(wheel_in_root.c − rest_in_root.c, up)`. A
  broken wheel, with no active joint, sends 0. Every machine runs the same model, so every machine has
  the same bind pose.
- *Applying, on a copy:* `hold_parts` places a wheel at
  `in_root.c + up × (dot(rest_in_root.c − in_root.c, up) + travel)`: the freeze-time offset across
  the up axis (`PartRef::in_root`), and the rest height plus the streamed travel along it, instead of
  pinning the freeze-time height. `PartRef` gains the wheel's index into the travel array. `turn_wheels` is
  unchanged.
- A change in the travel bytes sets `wheels_turning`, as a steer change does, so a parked copy's
  `play_back` does not return early before `hold_parts`.
- A count mismatch skips travel and is logged once per car, as `apply_damage` does for wheels.

**Copy side (`apply_flags`):**
- Set `b_breaks` and `brp` from the bits.
- `CCar::PhDataUpdate`'s `if (brp) HandBreak()` and `if (bkp) UpdateBack()` move under the
  kinematic gate, so a copy's brake joints do nothing.
- `m_fuel` is set from the byte every tick, which also overrides any local script write on a copy.
  `UpdateFuel` is already gated (1a), so a copy never burns fuel.
- `release` clears `b_breaks`: the stream set it, and the new driver's own input sets it again.
  `release` leaves `brp` as the stream set it: vanilla keeps the handbrake across exit and entry
  (`ReleaseHandBreak` and `ResetKeys` do not clear it; only `ReleaseBreaks` does). Zone Cars does not
  depend on it either way: `zonecars_handbrake` re-applies its own latch on every entry.

**Engine fix (ungated, own commit, a divergence row):** `CCar::detach_Actor` clears `b_breaks`.
`ResetKeys` clears `bkp` but not it, so a car left with S held keeps `b_breaks`, and its brake lamp,
until someone presses and releases S again.

**Fuel has one writer, the simulating machine.**
- While nobody drives, that is the host.
- A refuel is a write by someone else. It goes to the host as the use intent `car:refuel(id, count)`,
  the number of jerrycan uses to pour; the host turns them into litres with its own settings (2d). The host applies it (`AddFuel`, through
  an `xrr_` wrapper, since it is private) only while it simulates the car, so it refuses while
  another player holds the driver seat. That matches Zone Cars' own rule that refuelling needs the
  engine stopped.
- *Persistence:* the engine still resets fuel at load (`m_fuel = m_fuel_tank`), as vanilla does.
  Zone Cars' `vehicle_service` saves fuel in the host's `save_state` and restores it on the host,
  which then streams it.

**Lua getters (engine feature):** `IsBraking()` → `b_breaks`, `IsHandBrake()` → `brp`. With 1a and
1b, a script can read everything a lamp shows from the car: engine, lights (bone visibility), gear,
brake, handbrake.

Gate: `car_state_stream.lua` (host + peer, new). The host drives a car scripted through
`level.press_action`; on the peer:
- `IsBraking()` follows S while rolling forward;
- `IsHandBrake()` follows Jump;
- `CurrentTransmission()` reaches 0 in reverse;
- `GetfFuel()` follows the host's fuel within 1/255 of the tank;
- with fuel at 0 on the host, the peer's copy shows the engine off;
- the host refuels a parked car with its engine off; the peer's `GetfFuel()` follows;
- a car the host brings online mid-session shows the host's fuel on the peer, not a full tank;
- a wheel driven over a kerb reports non-zero travel.

The by-eye half: on a peer, the suspension of a host-driven car moves.

### 1d. Native doors

**Today:** "Doors are not replicated" ([vehicle_sync.md](../../guides/vehicle_sync.md#decisions-that-stand)).
A door's health already reaches peers in `VEHICLE_DAMAGE`, so a door broken by damage replicates. An
open or closed door does not. Its state already exists, and already joins in the world rows:
`SDoor::state` is saved into `CSE_ALifeCar::SDoorState::open_state` and restored by
`SDoor::RestoreNetState`. Every Zone Cars car config declares native doors
(`doors = left_door,right_door`); all but `zonecars_manual_tractor`, `zonecars_manual_uaz` and
`veh_btr_u_01` also have a `[doors]` section, which holds only an optional torque factor.

**Zone Cars' doors have no joint.** Every door bone in `meshes\zonecars\doors_v1\*.ogf` is
`jtRigid` (read from the models' IK data, where the wheels read `jtWheel`), so it is part of its
parent's physics element and `SDoor::Init` leaves `joint` null. Such a door is a state only:
`SDoor::Open` / `Close` take their `!joint` branches, and `CanEnter` / `CanExit` / `TestPass` ignore
`state` for it. The copy rules below are for a car whose doors do have joints.

**Wire: `VEHICLE_DOOR`, new:** `u16 car`, `u8 door` (`m_doors` order, as in `VEHICLE_DAMAGE`), `u8
open` (1 = open, 0 = closed). Reliable, `ANY` direction, `LEVEL` scope, as `VEHICLE_SEAT`. The reader
drops a `door` index at or past the car's `m_doors` size, on the host and on a peer. A door's
open state has no existing carrier:
- `VEHICLE_DAMAGE` is host → peers only;
- `VEHICLE_SEAT` carries a seat and an occupant, not a part.

So a message is minted, with the four symmetric changes
([code_architecture.md](../../guides/code_architecture.md#adding-a-message)).

**Authority: report first, the host's state wins, as for seats.**
- The machine whose actor or script opens or closes a door applies it at once and reports it.
- The host applies a peer's report and sends the resulting state to every peer on the level, the
  reporter included, as `host_seat_send` does for seats. A host change that crosses a peer's report
  then ends the same on every machine.
- The host sends its own changes to all.
- The hook is in `SDoor::Open` / `SDoor::Close`, on every call that changes `state`: `Open` from
  `closed` or `closing`, `Close` from `opened` or `opening` (`SDoor::Use` reverses a moving door this
  way), and the `!joint` branches. Applying a remote change runs inside a scope flag, so the apply,
  the reporter's echo included, is not reported again.
- `SDoor::Break` is not hooked; damage carries it.

**On a copy, a door is posed, never simulated**, as its wheels are (`rotate_part`). A live joint
cannot work on a copy:
- `freeze` fixes every active element. `PHJoint.cpp` `body_for_joint` gives 0 for a fixed element, so
  a door opened on a copy (`ClosedToOpening` → `joint->Activate`) is hinged to a fixed point in the
  world, not to the chassis. `CPHElement::ReleaseFixed` never rebuilds a joint, so the door stays
  pinned after `release` too. `SDoor::Break` of a closed door on a copy takes the same path today,
  through `xrr_damage_apply`.
- A door open at freeze is fixed and re-posed by `hold_parts` to its freeze-time transform each frame,
  so a remote `Close()` never reaches `closed_angle`.

So, on a kinematic car (all of this concerns jointed doors; a door with no joint has no element of
its own and carries only its state):
- `PartRef` marks a door's element, as it marks a wheel, and `hold_parts`' generic loop skips it:
  the door pass below poses it. Otherwise a door open at freeze is snapped back to its freeze-time
  transform, and one opened later has no `PartRef` body at all.
- `freeze` deactivates every active door joint (a door open at freeze has one) and records the door's
  angle (`SDoor::GetAngle`) as its posed angle. A live joint would fight `hold_parts`.
- `SDoor::Open` / `Close` / `Break` set `state` and, for a closed door, activate its element the way
  `ClosedToOpening` does, but fixed and with its joint left inactive. `SDoor::Update` and the torques
  are skipped.
- `hold_parts` poses each door element from `state`: it swings it about the joint's hinge axis toward
  `opened_angle` or `closed_angle` at a fixed rate, and holds a broken door at its last pose. Reaching
  `closed_angle` runs `ClosingToClosed`'s teardown (bone callback back to the chassis, element
  deactivated).
- `release` hands each active door back to physics. `CPHJoint::CreateHinge` takes the pose at
  activation as the hinge's zero and applies the configured limits from there, as vanilla's
  `ClosedToOpening` relies on by activating at the bind pose. So `release` places the door element at
  its closed pose relative to the now-unfixed chassis, activates the joint, puts the element back at
  its posed angle, and restores the door's motion: `PlaceInUpdate` and the open or close torque for
  `opening` / `closing`, the holding torque for `opened`.

On the simulating machine, a door opened by a remote report swings under its own torque, as today.

**Engine fixes (ungated, own commit, a divergence row):**
- `SDoor::Close` gets a `case broken:` that does nothing. Without it a release build's `NODEFAULT` is
  undefined behaviour, reachable from Lua's `DoorClose` and from a `VEHICLE_DOOR` that lands after the
  door broke.
- `SDoor::RestoreNetState` puts a jointed door restored as `opening` or `closing` in update and
  applies its torque. Today it only sets `state`, so a door saved mid-swing never finishes, and the
  world rows save it that way for a joiner. A door with no joint is never mid-swing.
- `CCar::DoorOpen` / `DoorClose` / `DoorUse` / `DoorSwitch` find the door in `m_doors` directly.
  Today they go through `is_Door(id, i)`, which refuses a door with no joint ("temp for fake
  doors"), so from Lua they do nothing on every Zone Cars car. `is_Door(id, i)` itself is unchanged:
  `UseDoors` relies on it refusing such a door, so that a ray hit on one falls through to `Exit`.
  No vanilla, repo or Zone Cars script calls these four today, and nothing in the engine reads a
  jointless door's `state` but its save.

**Join:** door state rides the rows (`refresh_for_row` → `net_Save`) and needs no join send. A copy
poses the restored state as above.

**Lua getter (engine feature):** `DoorState(bone_id)` → 0 closed, 1 opening, 2 opened, 3 closing, 4
broken, −1 not a door. It maps `SDoor::eState` explicitly (the engine's order is opening, closing,
opened, closed, broken), never by cast, and finds the door in `m_doors` directly, as the four above
do. `DoorOpen` / `DoorClose` / `DoorUse` / `DoorSwitch` are already bound.

Gate: `car_doors.lua` (host + peer, new):
- The host opens and closes a door; the peer's `DoorState` follows.
- A door open before the peer joined closes on the peer's copy.
- The host reverses a door mid-swing; the peer ends in the same state.
- The peer opens one; the host and a second peer follow (`car_doors_3p.lua`).
- A joiner sees an open door open.
- The peer opens a closed door on a parked copy, then takes the driver seat and drives off; the door
  moves with the car, and then closes fully and opens to its full angle.
- The same with a door that was already open when the peer froze the car.
- `DoorClose` on a broken door does nothing.
- On a Zone Cars car, `DoorOpen(left_door)` on the host returns true and the peer's `DoorState`
  reads opened; solo, the same call changes `DoorState` and does not stop the player leaving the car.

### 1e. A script repair reaches peers

**Today:**
- The host marks a car dirty for `VEHICLE_DAMAGE` only in `ApplyDamage`
  (`xrr_vehicle_on_car_damage`), so a script raising health is never sent. This is the known
  "Repair" gap. On a peer, `CCar::xrr_damage_apply` already sets a raised health.
- `CDamagableItem::m_level_applied` never goes down (`DamagableItem.cpp` `HitEffect` applies only the
  levels above it). After a repair, damage back down to an already-applied level runs no
  `ApplyDamage`: no smoke, no fuse, and no `xrr_vehicle_on_car_damage` mark, so peers never hear of
  it. This is vanilla's own gap, and the reason a copy never un-applies a damage level.
- Level 2 arms the fuse (`CCar::ApplyDamage` → `CDelayedActionFuse::CheckCondition`), and every car
  has a timer (`time_to_explosion`, default 120 s). While armed, `CDelayedActionFuse::Update` drains
  health toward zero along a line that starts at the level-2 threshold, and clamps only a rise. So a
  repair from level 2 is undone at the next `shedule_Update`, back to about 0.33. In vanilla too.
- `CCarDamageParticles::Stop1` / `Stop2` stop by sender id on an exact bone
  (`CParticlesPlayer::StopParticles(u16, u16, bool)`, guarded only by `VERIFY`), while `Play1` /
  `Play2` started on the nearest listed bone. A damage bone missing from `[particle_bones]`
  dereferences null in a release build. Zone Cars' Moskvich (`particle_bones1 = right_light`) and
  vanilla's Moskvich, GAZ and bus configs have one, and Zone Cars' repair already calls
  `StopDamageParticles` †. A stop by sender also kills the other level's and the wheels' particles
  on a shared bone.
- `CDamagableItem::DamageLevel` clamps a local copy of health and then reads `Health()` again. Health
  above 4/3 of the maximum (reachable only through Lua's uncapped `get_car():SetfHealth`) casts a
  negative float to `u16` and returns level 3, which empties the tank.
- `CEntity::SetfHealth` is not virtual, and `CCar::SetfHealth` overrides nothing. `set_health_ex`
  calls through `CEntity*`, so a hook in `CCar::SetfHealth` misses it.

**Engine fixes (ungated, a divergence row each):**
1. *Own commit, first:* `Stop1` / `Stop2` stop by name, through the `shared_str` overload
   (`StopParticles(m_car_damage_particles1, BI_NONE, false)`), which walks every bone with no exact
   lookup.
2. `DamageLevel` clamps health to [0, max] and returns 0 for an item never initialised.
3. *Own commit:* `CDelayedActionFuse` gains `Disarm()`, which clears the active flag and restores the
   time and condition `Initialize` was given; `Initialize` stores them, since `SetTimer` overwrites
   both in place (from `CCar::Init` or Lua's `SetExplodeTime`).
4. *Same commit as 3:* the rise is detected where every writer is seen: `CCar::shedule_Update`, when
   `m_level_applied > DamageLevel()`, **before** the fuse's own `Update(GetfHealth())` there, which
   would otherwise drain the repaired health first. It lowers `m_level_applied` to `DamageLevel()`,
   stops only the particles of the levels dropped (level 2's above 1, level 1's above 0), and disarms
   the fuse once the level falls below 2. A partial repair that stays inside level 1 keeps its smoke.
   The next damage across a level runs `ApplyDamage` again, on every machine.

**Co-op hook:** a level crossing is the wrong trigger for sending health. A repair inside one level
(0.70 → 1.0, 0.40 → 0.55) crosses none, and neither does damage inside one: a car hit from 1.0 to
0.70 stays at 1.0 on every peer, so Zone Cars' "healthy" refusal, its field-repair limit, its engine
wear and its dashboard read up to a third off there. So the host's car entry keeps the health it last
sent in `VEHICLE_DAMAGE`, and on its housekeeping tick (`HOUSEKEEP_MS`, 100 ms) the host marks the car
dirty when its health differs from that by 0.01 or more, either way, whatever wrote it. A level edge
still marks it at once (`xrr_vehicle_on_car_damage`). Peers' health then stays within 1% of the
host's; a crash sends at most ten small messages a second while health falls. On a peer, `xrr_damage_apply` writes the host's health, and the next `shedule_Update`
un-applies the levels with no co-op code. A copy's fuse is never armed (`ApplyDamage` skips
`CheckCondition` in a peer session).

**Peer writes:** a peer's script health write lands on its copy and is overwritten by the next
`VEHICLE_DAMAGE`, as today. Routing a peer repair is the mod patch's job (2b).

Gate: `car_repair.lua` (host + peer, new):
- The host damages a car to level 2, then `SetfHealth(1)`; the host's health stays 1 over the next
  seconds (the fuse is disarmed), the peer's `GetfHealth()` reaches 1 and its damage particles stop.
- The same through `set_health_ex(1)`.
- The host damages it to level 1 again; the peer gets the new health and its smoke starts.
- A partial repair inside level 1 keeps the smoke on both machines.
- Repairs inside one level, 0.75 → 1.0 and 0.40 → 0.55, reach the peer.
- Damage inside one level, 1.0 → 0.70, reaches the peer within 0.01; then a repair 0.70 → 0.85
  reaches it too.
- Solo, on Zone Cars' Moskvich: damage to level 1, then `StopDamageParticles()`; no crash.

## Stage 2: the mod patch

One file, `mod_patches/xrr_patch_zone_cars.script`, plus rows in two existing files. Every handler
registers only when its module exists.

### 2a. Peer world-init mutes (`xrr_patch_peer_world_init.script`)

- **`CALLBACKS`:**
  - `vehicle_dealer.actor_update` (dealer spawn, move, appearance), registered on
    `actor_on_update`. It sorts before `xrr_`, so it is unregistered. The helper unregisters with the
    function's name as the callback name, which fits only the rows where the two match; the table
    gains an optional third column for the callback name (`{ "vehicle_dealer", "actor_update",
    "actor_on_update" }`).
- **`NOPS`:**
  - `zonecars_vasyan.actor_update` (chair, NPC, `keep_seated` on the mirror). It sorts after `xrr_`,
    so replacing the field before the module registers it is enough.
  - `zonecars_dealers.cleanup` (host NPC releases), which is called by name.

On the peer the dealers are the host's mirrors, since a parentless stalker rides creature rows. Their
look needs nothing: `character_desc_vehicle_dealer.xml` and `character_desc_zonecars_vasyan.xml`
declare the same visual `apply_appearance` sets.

### 2b. Repair

**A timeout callback for use intent (general, own commit).** `xrr_use_intent.request` takes an
optional `on_timeout`. Today a timed-out poll only clears its in-flight entry and logs, so a refund or
a failure tip has nowhere to run. In-flight requests are keyed by verb, object and state, so a second
request on the same object while one is pending is dropped; 2b and 2c accept that.

`zc:repair` use intent: `obj_id` = car, `args` = `full` for the mechanic, or the field repair's rise
(the mod's own `j.target` is `min(field_limit, health + points/100)`, a rise on the current health).
- **Peer, mechanic:** wraps `zonecars_repair.pay_repair(a, b)` (a global; its arguments are the dialog
  speakers, and `offers` / `parked` are locals). Before and after the original runs, the wrap finds
  the car the way the mod does: the live car within `parking_radius` of that dealer's bay. It takes
  the cost as the money difference.
- **Peer, field repair:** wraps `zonecars_repair.update_field` (a global). The original spends a parts
  item (`zc_car_parts` or `zc_car_parts_NN`) in the same call as the health write, so the wrap records
  the section it spent.
- **Both:** the original runs, so the mod's own confirmation plays. The wrap then reads the rise, puts
  the old health back at once and sends the request. `VEHICLE_DAMAGE` is the only writer of health on
  the peer, and a refused or capped request leaves the copy at the host's value. The copy's health is
  the host's within 0.01 (1e), so the mod's checks on the peer see what the host would.
- **Refunds:** the poll resolves on the copy's health: at 0.99 or more for the mechanic, above the
  health the wrap put back (by more than 0.005) for a field repair. On timeout the mechanic's fee comes back
  (`db.actor:give_money(cost)`, not a transfer from a mirror NPC that may be offline), and a field
  repair's parts come back as a new actor-parented item of the recorded section, which a peer may
  create.
- **Host:** while the car is not destroyed, applies `SetfHealth(min(cap, 1.0))` for `full` and
  `SetfHealth(min(cap, health + rise))` for a rise, on its own health, so damage the peer had not yet
  heard of is not healed away. The cap is 1.0 when the requester's avatar is within 5 m of a dealer
  NPC (`vd_vehicle_dealer`, `zc_vasyan`), otherwise the mod's `field_limit` from
  `zonecars_repair.ltx`. 1e sends it to everyone.
- **Route to the bay:** `zonecars_repair.locate` creates a parentless `hidden_box` anchor, which a
  peer is refused. On a peer the patch replaces it with a tip that the route is unavailable.
- With 1a, the mechanic's quote reads a driven copy's engine as running and refuses, as it does for
  the driver.

### 2c. Buying a car

`zc:buy` use intent: `obj_id` = dealer, `args` = section.
- **Peer:** replaces `vehicle_dealer.buy_<section>` and `zonecars_vasyan.buy_<section>` (globals made
  at load). It checks money ≥ price locally, then sends the request. It pays only when the car
  arrives: a `resolve` poll finds a car of that section at the dealer's parking spot, newer than the
  request. Then it pays and runs `vehicle_service.track(car)`. The buyer may have walked away by
  then, so it pays with `db.actor:transfer_money(cost, npc)` only while the dealer is online
  (`level.object_by_id`), otherwise with `db.actor:give_money(-cost)` and the money news.
- **Host:**
  - Checks that the dealer exists and that the requester's avatar is within 5 m of it.
  - For the Kreosan, checks the host's own `kreosan_sold` and sets it. `zonecars_vasyan`'s `state`
    is a local; its global `save_state(data)` hands the table out with no side effect
    (`data.zonecars_vasyan = state`), which is the seam.
- **A sold Kreosan on a peer's dialog.** `zonecars_vasyan` joins `xrr_world_mdata.manifest`. The
  host's `m_data.zonecars_vasyan` is the live `state` table after a load (`load_state` adopts it);
  on a new game the host patch calls `zonecars_vasyan.save_state(get_state())` once at first update,
  so it is live from then on and every `kreosan_sold` change reaches peers. On a peer the patch wraps
  the global `kreosan_available` to return false when the mirrored `kreosan_sold` is set;
  `kreosan_unavailable` calls it by name. So the dialog shows the Kreosan as sold.
  - Spawns with `alife_create` at the parking spot. The spot is read from the mod's `vehicle_dealer.ltx`
    / `zonecars_vasyan.ltx` with Vasyan's `face_spawn` angle, because the mod's `location` and
    `parking_free` are locals.
  - The free-spot test copies `parking_free` and adds every avatar.
  - The car reaches the peer as a world row.
- A refusal (bay taken, Kreosan sold) leaves the poll to time out; `on_timeout` tips
  `vd_spawn_failed`, or `zv_spawn_failed` for Vasyan. Use intent has no reply channel. So a refusal
  costs the buyer nothing.
- Known costs of a poll with no reply: it can match a car another player bought at the same bay at
  the same moment, a car that arrives after the 12 s timeout is free, and a second purchase at the
  same dealer while one is pending is dropped.
- Price: `vs_price_multiplier` is host-authored (2e), so both machines quote the same.

### 2d. Refuel

`vehicle_service.action_refuel` (a global) on a peer sends `car:refuel` (1c) instead of calling
`SetfFuel`. The mod's own checks live in a local `refuel` (`nearby`, `snapshot`, uses left,
velocity), so the wrap re-implements them in the patch. It also computes the mod's
`count = min(floor(uses), floor((tank - fuel + 0.00001) / litre))` on the copy's fuel and sends that
count; the copy's fuel is quantized to 1/255 of the tank, so its count can differ from the host's by
one use, and the host clamps the result to the tank. The litres per use come from `vs_litres`, which
is host-authored (2e), and the host computes them.

The uses are spent only when the host's fuel rises within the poll, the way the mod spends them
(`set_remaining_uses`, and `alife_release` of an emptied can). At that point the patch checks again that the
can is the actor's (the mod's local `actor_item`, re-implemented like the other checks) and spends `min(count, uses left)`: the player may have dropped, stashed or
cooked with it during the poll. Fuel poured for a can that is gone by then is a known cost.

`vehicle_service`'s `restore_fuel` is a local called from a local binder wrap and cannot be muted. It
needs no mute: on a peer its write lands on a copy, and the next replay tick sets `m_fuel` from the
stream (1c).

### 2e. Settings

`xrr_mcm_authority.declare` with `"host"`:
- `vehicle_dealer/vs_dealers`
- `vehicle_dealer/vs_price_multiplier`
- `vehicle_dealer/vs_engine_stalls`
- `vehicle_dealer/vs_refuel`
- `vehicle_dealer/vs_litres`
- `vehicle_dealer/vs_travel` and `vehicle_dealer/vs_modded_travel`, which decide whether a car is
  carried through a transition (2i), so every machine must decide alike

Known costs:
- `xrr_mcm_authority` locks a whole panel when any key on it is host-authored, and every Zone Cars
  `*_mcm` file adds to the one `vehicle_dealer` panel. So a peer's local settings (radio key,
  dashboard, rear lights, skid marks, cabin sway) are greyed out, though their saved values stay in
  effect. Per-key locking would be a change to `xrr_mcm_authority` of its own.
- `zonecars_dealers.enabled()` latches once `db.actor` exists and ignores `on_option_change`, so a
  host `vs_dealers` change reaches a peer only at its next `load_state`.

### 2f. Gear after a hand-over

`zonecars_manual` counts gears in a local `records` table: a car with no record starts at gear 1,
and attaching does not reset the transmission. So after a hand-over the counter and the car's real
gear disagree. The patch makes the counter follow the car rather than shift the car:
`CCar::Transmission(1)` would queue a gear-change clunk and set `b_transmission_switching`, which
zeroes the wheel torque and holds the rpm high until the shift completes.
- **Unlocalize:** `local records={}` (column 0 in `zonecars_manual`).
- One update after `actor_on_attach_vehicle` with `vehicle_seat() == 0`, the patch writes
  `records[car:id()] = { name = car:name(), gear = car:get_car():CurrentTransmission(), until_time = 0,
  forward = false, back = false }`, the fields the mod's local `state` creates. It waits an update
  because the callback fires before `xrr_on_vehicle_attached` (`CActor::on_vehicle_attached`), whose
  `release` sets the streamed gear. The mod's gear numbering is the engine's (0 = reverse).
- On an automatic car (BTR, VAZ-2108, Volga) `get_gear` returns nil and the record is unused.
- The record's field names are a point a mod update can break: the patch checks that `records` is a
  table and writes nothing otherwise.

### 2g. Trunks

**State:** the mod keeps car → box in `saved`, keyed by `identity(car)` = section `:` name, written to
the host's `m_data.zonecars_trunks`. `saved`, `session` and `ensure_storage` are locals. The box is a
`hidden_box` (`S_INVBOX`), a world row, and its contents sync as items. A peer's car and box carry the
host's names (rows carry `name_replace`, built from section and the host's id), so `identity` and the
mod's name checks hold on a peer.

**One table on the host.** `zonecars_trunks.reset(data)` adopts `data.zonecars_trunks` by reference.
- `on_game_start` runs before `load_state` (`CALifeSimulator` calls the start callback before
  `load`), and `CALifeStorageManager_load` replaces `m_data` wholesale, so a seed made at game start is
  lost on every load.
- The patch registers its own `load_state` before the mod's (`xrr_` runs `on_game_start` first, and
  `axr_main` keeps registration order). On the host it sets
  `data.zonecars_trunks = data.zonecars_trunks or {}`, so the mod adopts the `m_data` table even on a
  save made before Zone Cars.
- `load_state` never fires on a new game, so at the host's game start the patch also seeds
  `get_state().zonecars_trunks` and calls `zonecars_trunks.reset(get_state())`.

**Mirror on a peer.**
- `zonecars_trunks` joins `xrr_world_mdata.manifest`.
- The patch keeps one mirror table `M` for the session. Its early `load_state` sets
  `data.zonecars_trunks = M` on a peer, so the mod's `reset` adopts `M` whenever the peer's
  `load_state` runs (`xrr_peer_mdata_apply` fires it at session boundaries).
- `xrr_world_mdata.on_apply("zonecars_trunks", fn)` copies the decoded value into `M` in place and
  never calls `reset`: `reset` hides the trunk window, drops the session and orphans the lid
  attachment, and the host rewrites the key on every open (`last_weight`), so a reset per apply would
  close every peer's open trunk.
- An entry is copied into `M` only once its box's row exists on the peer (`alife_object(box_id)`);
  `ensure_storage` errors on an entry whose box it cannot find. The host sends the key only when its
  bytes change (`push_if_changed`), so a skipped entry is never sent again. So `on_apply` keeps the
  latest decoded table, and the entries still waiting for their box are promoted into `M` later: by
  the `zc:trunk_create` poll, and on the box's registration (`server_entity_on_register`).

**Create on the host.** Creation is reachable only through `request_storage` → `update_session` →
`ensure_storage`. `request_storage()` takes no arguments; it marks the local `session`, which holds
the car. So on a peer the patch also wraps `zonecars_trunks.try_use` (a global, called by
`zonecars_doors`), which picks the car from `level.get_target_obj()`, and records that car when
`try_use` opens a session. The patch's wrap of `zonecars_trunks.request_storage` (a global, looked up
at call time by `ui_zonecars_trunk`) then reads the recorded car: with no entry for it, it sends
`zc:trunk_create` (`obj_id` = car) and runs the original once the poll has promoted the entry into
`M`. The host creates a box of the section
`ensure_storage` uses, 50 m under the requester's avatar, writes the entry (`box_id`, `box_name`,
`car_id`, `car_section`, `car_name`) into `get_state().zonecars_trunks` under the car's identity, and
touches the key (`TouchWorldMData`). On timeout the peer tips `zt_unavailable`.

The trunk window stays open and usable while the poll runs. If the player starts a field repair in
it meanwhile, the session leaves the `menu` phase and the original `request_storage` does nothing when
the poll resolves; the entry exists by then, so pressing **Open** again opens the trunk.

**Open.** With the entry in place, the mod's own branch runs on the peer:
- It calls `TeleportObject` on the box, which a peer routes to the host as `ALIFE_TELEPORT`; the host
  moves the box and echoes the move to every peer.
- It calls `set_switch_online` and waits up to 6 s. The peer gate refuses only host creatures, squads
  and avatars (`xrr_peer_switch_write_refused`), so a box is allowed.
- Race †: the box can come online on the peer at its old spot before the host's echo arrives; the
  echo then cycles it offline and online, possibly after the window opened. `xrr_peer_online_waits`
  can hold a re-online up to 5 s against the mod's 6 s.
- The mod opens the window with `ui_inventory.start("loot", box)`, which never passes through
  `box:use` or `CUIGameSP::StartCarBody`, the callers of `xrr_request_container_open`. The peer holds
  the items through rows already; what it misses is the host's box-open preparation and the
  open-partner refresh for an item row that lands after the window opens. The patch calls
  `XrrWorld():RequestContainerContents(box_id, 0)` before the original `request_storage` runs on an
  entry.

**Destroyed cars.** On a peer, `cleanup_destroyed` tries every 500 ms to release a dead car's box and
is refused (rate-limited log) until the host's own run releases it.

**Two openers: unbuilt.** The box is teleported under whoever opened last. The host knows nothing of
a peer's trunk session, and refusing a routed `ALIFE_TELEPORT` per box would put Zone Cars knowledge
into a generic handler ([open](#open)).

The lid is 3's.

The fallback, only if the online path fails in testing: the trunk is host-only, and on a peer **Open**
tips `zt_unavailable`.

### 2h. Driver-only modules

With the getter meaning "in a car" (1b), these act for a passenger as for the driver. The gate is
**passenger only, `vehicle_seat() > 0`**: on foot (−1) the modules run their cleanup (`zonecars_driver`
`clear`, `zonecars_manual` hides its HUD, `zonecars_handbrake` re-syncs its latch, …), and several do
world-wide work in the same `actor_update`.

| Module | What a passenger triggers | Gate |
|---|---|---|
| `zonecars_driver` | hands on the wheel | `actor_update` |
| `zonecars_ignition` | key gesture on kDETECTOR | `actor_update`, key handlers |
| `zonecars_manual` | LShift / LCtrl and the gear counter | `actor_update`, key handlers |
| `zonecars_handbrake` | latch; its entry sync calls `level.press_action` | `actor_update`, and the veto below |
| `zonecars_engine_wear` | `StopEngine` on a failed start or a damage stall, and stall tips | `actor_update`, `before_press` |
| `zonecars_engine_audio` | W/S as throttle load; its `actor_update` sounds every nearby car | `key_press` only |
| `zonecars_rear_lights` | lamps from the local W/S; its `actor_update` drives every tracked car's tail lamps | none: 3a reads the keys only for the car the local actor drives |
| `zonecars_doors` | the driver's door on a passenger's exit; its `actor_update` runs closing visuals and on-foot boarding | `on_before_key_press` only |
| `zonecars_gears` | the lever, from `zonecars_manual.get_gear` | through `get_gear` |
| `zonecars_radio` | the radio key opens the radio; its commands send `zc:radio` (3f) | none: anyone seated may work the radio, as the mod allows |
| `vehicle_service` | its `actor_update` calls `track` on the car the actor sits in, marking it "My vehicle" and adding it to `owned` | a wrap of the global `track` that skips the car a passenger sits in; other callers (refuel, a purchase) pass |

- **The veto.** `zonecars_handbrake` wraps `level_input` from its own `on_game_start`, which runs
  after `xrr_`, so its wrap sits outside ours. It reads the result of vanilla's `on_key_press`, which
  returns `not flags.ret_value` after `on_before_key_press`, and does nothing when it is blocked. So
  the patch vetoes kJUMP in `on_before_key_press` for a passenger, only while the HUD is free (`actor_menu.is_hud_free()`) and the key is not already
  consumed, so chat and menus keep those keys. It needs no `level_input` wrap. Whether a passenger
  needs those keys for anything else is unchecked †.
- **The gear.** `zonecars_gears` has no update or key handler of its own; `zonecars_steering75`
  installs its bone callback on every supported car. `zonecars_dashboard` and `zonecars_engine_audio`
  read `get_gear` too, and `zonecars_gears` calls it from bone callbacks on every nearby car. For a
  passenger, and only for the car the passenger sits in, the wrapped
  `zonecars_manual.get_gear(car)` returns the car's `CurrentTransmission()`: the driver's real gear
  once 1a step 5 lands, in the mod's own numbering (0 = reverse).
- **Order.** Every gated function is a global that its module registers by name in its own
  `on_game_start`, after `xrr_`, so the wraps are in place first. `zonecars_manual.install` re-wraps
  `level_input` when it is not outermost; its wrapper only observes.
- **`vehicle_travel`** sorts before `xrr_`. Its level-change capture is not a callback: `on_game_start`
  replaces `_G.CALifeUpdateManager__on_before_change_level` with a local `hook`, whose `capture` →
  `stop_motion` calls `StopEngine` and `HandBreak` on a passenger's car too. The `hook` wraps
  vanilla's change-level function, so skipping the global would skip vanilla's path as well. The patch
  wraps the global from its own `on_game_start` and always calls through; for a passenger it makes
  `vehicle_service.option("vs_travel")` return false for the duration of the call, so the hook's first
  line hands straight to vanilla (`travel_enabled`), unless a driver's travel is already pending. Its `finish` seats a
  traveller in the default seat. It runs only where `capture` ran, the driver's machine, so it reseats
  the driver in the driver seat; a passenger is reseated by our carry.
- A driver who moves to a passenger seat without leaving the car keeps the hands and the gear HUD
  until on foot. `zonecars_driver.load_state()` would clear the hands, but it also resets the module's
  `disabled` and `blocked`, so it is not called.
- A passenger's door gesture is gated with `on_before_key_press`, so the mod animates no door on a
  passenger's exit; Oleh's enter and exit clip covers it (3b).

### 2i. Seated through a level change

**The rule:** in a session a player leaves the car before a transition exactly when the loaded mods
would make that player leave it in a solo game. xrRazom adds no eject of its own and removes none.

**Today:** Darkasleif's Cars Fixes and YACS press Use in `on_before_level_changing`, which only the
accepting machine raises. `xrr_patch_level_change_cars.script` makes that every machine's outcome:
when either mod is loaded, it ejects every player, the host's avatars included, ahead of the host's
carry. It ejects unconditionally, so it ignores any mod that cancels the eject.

**Zone Cars cancels it.** `vehicle_travel`'s `install_gamma_compat` replaces both mods'
`on_before_level_changing` with a wrapper that keeps the actor seated when `travel_enabled()`, the
car's section is in `whitelist`, and `route_allowed(level.name(), modded_travel_enabled())`. So in a
solo GAMMA game with Zone Cars a driver arrives seated, and in a session our eject would still put
everyone on foot.

**Change:** `xrr_patch_level_change_cars` ejects a player only when the effective mod stack would:
- Cars Fixes or YACS is loaded, as today, and
- no loaded mod keeps that player seated. For Zone Cars that is `vehicle_travel`'s own predicate,
  evaluated for that player's car. Its parts are column-0 locals (`local function travel_enabled()`,
  `local whitelist = {`, `local function route_allowed(`, `local function modded_travel_enabled()`),
  so an unlocalizer entry for `vehicle_travel` makes them module fields the patch calls. The
  predicate reads the car and the level, not `db.actor`, so the host can evaluate it for each avatar's
  car too.

A player who is not ejected rides the existing carry ([vehicle_sync.md](../../guides/vehicle_sync.md#level-change-while-seated)):
landing slots on the host, every occupant reseated after the load. The guide's "No car is carried on
GAMMA" changes with this step.

**Two placements of one car.** `vehicle_travel` also moves the car itself:
- `hook` suppresses the Lua `TeleportObject` of the driven car during the change and leaves the
  transfer to the engine;
- after the load, `process` (from `actor_update`) searches for a free spot near the destination and
  places the car with `force_set_position`.

It does this only on the machine whose `capture` ran: the driver's, since 2h keeps a passenger's
`capture` from running. A peer driver simulates its car after the load, so its placement streams; a
host driver's does too. So the host's landing slot is where the car arrives, and `vehicle_travel`'s
search then moves it, which matches its solo behaviour †.

The suppressed `TeleportObject` does not stop a peer moving its own car. On the host-directed pass,
`peer_teleport` (`xrr_alife_teleport.cpp`) would have moved it through that global; without it,
`CALifeUpdateManager::change_level`'s holder block moves the car after `ClientSave` (`m_holderID` to
the actor's new position, and `xrr_on_level_change_holder` shifts its saved bones). That block is
what `vehicle_travel` relies on solo.

**Two general fixes, each its own commit**, needed by this step but not about Zone Cars:
- **A peer's request runs no change-level hook.** `change_level` runs the Lua hook
  (`_G.CALifeUpdateManager__on_before_change_level`) before `xrr_intercept_level_change`, so a
  peer's own changer contact, which only forwards a request and aborts, runs every mod's hook first:
  today `xrr_patch_level_change_cars` ejects the peer then, and `vehicle_travel`'s `capture` would
  stop the car and latch `saved.pending`. If the host refuses (a peer in flight, the load-screen
  hold), the player was ejected for nothing, or `pending` stays latched until the player next reaches
  that level (`process` waits for `level.name() == p.target`). The fix splits the peer's
  forward-and-abort out of `xrr_intercept_level_change` and calls it before the hook, so a peer runs
  the hook only on the host-directed pass, as the host already refuses before its hook
  (`xrr_level_change_refused`). Nothing on the host-directed pass depends on the first pass's hook
  (vanilla's hook only releases bodies and teleports the car and containers, which `peer_teleport`
  leaves to the host then), and a hook that rewrites the destination still runs in the host's own
  change. Its commit updates
  [session_lifecycle.md](../../guides/session_lifecycle.md#who-starts-a-transition).
- **The host's carry keeps the car's live state.** `on_host_level_change` moves a carried car with
  `xrr_alife_teleport_host` before `change_level`'s `ClientSave`, which switches it offline holding
  only its last save's doors, wheels and bones; vanilla's own early `TeleportObject` loses them the
  same way, and `vehicle_travel` suppresses that solo to keep them. The carry first runs the vanilla
  save step for the car, as `refresh_for_row` does (`net_Save` into its server entity). That runs the
  car binder's `save`, so `zonecars_doors` and `zonecars_trunks` close an animating door or lid, as at
  any real save.

Gate: `car_level_change.lua` (host + peer, new), on GAMMA with Zone Cars:
- with `vs_travel` on, the host drives a whitelisted car through a transition with the peer as
  passenger; both arrive seated;
- the same with the peer driving;
- with `vs_travel` off, or a car outside `whitelist`, both arrive on foot, as solo GAMMA would;
- without Zone Cars, both arrive on foot, as today;
- a car the host drives through arrives with the wheel damage it had at the changer;
- a peer touches a changer while the host refuses (another peer in flight): the peer stays seated,
  its engine runs, and a later transition carries the car normally.

## Stage 3: the effects other players see

Zone Cars draws its lamps, door swing and skid marks only for the car the local actor sits in, from
the local keyboard, with its state in module locals. The lid and the radio are the mod's own state.
xrRazom ships no copy of any Zone Cars script. Everything here goes in `xrr_patch_zone_cars`, built
from three tools:
- wraps of module globals;
- the unlocalizer, which makes a column-0 `local` a module field
  ([lua-script-env.md](../../engine/lua-script-env.md#rewriting-a-script-at-load)); its entries go in
  `xrRazom/gamedata/configs/unlocalizers/unlocalizer_xrr_zone_cars.ltx`;
- exact-string rewrites (`xrRazom/gamedata/configs/xrr_rewrites/xrr_zone_cars.ltx`).

Stage 3 uses 14 unlocalized names in 5 files, 4 rewrites in 2 files and 2 script events. With 2f's
`records` and 2i's four `vehicle_travel` names, the unlocalizer file holds 19 names in 7 files. Each
is a point a mod update can break.

**Shared rules:**
- **Finding cars.** One `level.iterate_nearest(actor_pos, R, fn)` pass about twice a second lists the
  supported cars in range, for the rear lamps, the door poll and the skid marks. A car someone drives
  is `car:get_car():engaged()` (bound on `holder`); an avatar is its car's `Owner()`.
- **A car's id and name match on every machine** (rows carry the host's ids and names), so an event
  carries `car:id()` and the receiver checks `car:name()`, as the mod does.
- **A missed unlocalize is silent.** The patch checks every name before use (`rawget(module, name)`
  for a table or function; at run time for a name that starts nil) and turns that effect off.
- **A missed rewrite turns off every rewrite in its file** and logs `INSTALL FAILED`.
- **A rewrite also runs solo**, since it acts at load. Each rewrite here leaves the solo behaviour as
  the mod has it.
- **Order.** `xrr_` runs `on_game_start` before `zonecars_*`, and the mod calls these names by bare
  name at call time, so it reaches the patch's wrapped fields.

### 3a. Rear lamps (`zonecars_rear_lights`)

Lamps are drawn only for entries in `sessions`, and only the attached car is added; `update_car` gets
`driven` only for the attached car; braking and reverse come from the local W/S.
- **Unlocalize:** `local sessions={}`, `local function new_state(id,name)`.
- **Rewrite 1**, "driven" for any car someone drives:
  `driven and id==driven:id()and session.name==driven:name()or false` →
  `driven and id==driven:id()and session.name==driven:name()or car:get_car():engaged()`.
- **Rewrite 2**, braking: the line `local braking=` + the original expression
  `(back and not forward and signed>.05)or(forward and not back and signed<-.05)or(forward and back)`
  becomes `local braking=xrr_patch_zone_cars.rl_braking(native,car,` + the same expression + `)`,
  with `update_car`'s own `car` parameter. That returns the key-based
  value for the car the local actor drives, which keeps the mod's own rule (W while rolling back, W+S)
  solo and for the driver, and `native:IsBraking()` for every other car.
- **Rewrite 3**, reverse: the whole line
  `local reverse=driven and root_visible and session.reverse and native:IsActiveEngine()` (unique;
  `session.reverse` alone is not), with `native:CurrentTransmission()==0` in place of
  `session.reverse`. `DriveBack` puts the car in gear 0 at a standstill and it stays there until W,
  the mod's own rule.
- **The patch** adds a `new_state` entry to `sessions` for each scanned car that has a
  `zonecars_rear_lights_data` profile, is driven or has a headlight bone visible, and has none yet; it
  reads `sessions` afresh each time, since `reset()` replaces it. The mod's loop does the rest,
  cleanup of an undriven unlit car included.
- **Half-installed:** with the rewrites missing, added cars show only their tail lamps, as today.
- Needs 1a (gear, engine) and 1c (`IsBraking`). The 2h veto no longer needs kFWD / kBACK for this
  module; kJUMP stays for the handbrake.

### 3b. Door swing (`zonecars_doors`)

`update_visuals` already animates every car in `visuals`, with the hidden bone and the 3D open and
close sound; only the opener calls `start_visual`.
- **Unlocalize:** `local function clear_visual(id,object)`, `local function start_visual(car,bone)`,
  `local function close_visual(id)`.
- **One visual per car.** The mod keeps `visuals[car:id()]`, one door at a time, and
  `close_visual(id)` / `clear_visual(id, object)` take the car's id, not a bone. Every
  `start_visual` goes through the patch's wrap, so the patch keeps `active_bone[car_id]`, the bone of
  the visual it last started, and clears it in the `clear_visual` wrap.
- **On the opener:** the wrap of `start_visual` calls `DoorOpen(bone)` on the car when it returns
  true (after `DoorClose` if `DoorState` already reads open, so the others see an edge) and records
  `(car_id, bone)` in `local_opened`. The wraps of `close_visual` and `clear_visual` call
  `DoorClose` on `active_bone[id]` only when `(id, active_bone[id])` is in `local_opened`, so a
  receiver's own end-of-swing `clear_visual` cannot close a door the opener reopened.
- **On every machine:** for scanned cars, the patch watches `DoorState` on `left_door` /
  `right_door`. An edge to open on a door not in `local_opened` calls `start_visual(car, bone)` under
  an `applying` flag; an edge to closed calls `close_visual(id)` only when `active_bone[id]` is that
  bone, so the left door finishing its close cannot snap shut a right door opened meanwhile.
- **Join:** door state rides the rows (1d).
- **Before a level change and on actor destroy,** the patch closes its `local_opened` doors; the
  mod's `reset()` empties `visuals` without closing them.
- **Sound:** `xrr_patch_oleh_misc_sounds` plays Oleh's enter and exit clip at the avatar for every
  car. For a Zone Cars door model (a supported section with a `zonecars\doors_v1\` visual) it is
  skipped in the driver seat, as `zonecars_door_audio` skips it locally, or remote doors sound twice.
  A passenger seat keeps it: the mod animates no door for a passenger (2h).
- **Zone Cars' doors have no joint** (1d), so `DoorOpen` / `DoorClose` only change `state`, which is
  all this needs, and 1d's copy has nothing to pose. It needs 1d's engine fix that lets the Lua door
  calls reach a door with no joint.
- Needs 1d.

### 3c. Skid marks (`zonecars_skidmarks`)

The mod tracks one car: its per-car state is in module locals, and `update` takes the attached car.
The patch runs the mod's update once per remote car, swapping that state in and out.
- **Unlocalize:** `local previous={}`, `local identity,last,manager,probe` (one listed name takes the
  whole line).
- **Rewrite:** `local car=actor:get_attached_vehicle()` → `local car=xrr_patch_zone_cars.skid_car(actor)`,
  which returns the patch's override or the attached car.
- **The patch,** in its `actor_on_update`, for each driven supported car in range that the local actor
  does not sit in, in any seat (the mod's own update already samples a passenger's car, so running it
  again would stamp that car twice): saves the local car's `previous`, `identity` and `last`; swaps
  `zonecars_skid_audio.update` / `.stop` for no-ops (that module has one set of voices); loads the
  car's saved state, sets the override, calls `zonecars_skidmarks.actor_update()`, stores the state
  back; then restores everything, all inside its own `pcall`.
- **Half-installed:** if the rewrite is missing, `skid_car` is never called, and the loop runs only
  after its first call proves the rewrite. If `identity` stayed local while `previous` was
  unlocalized, the swap would wipe the local car's marks every frame: after the first remote call, a
  non-empty `previous` with a nil `identity` turns the loop off for good and logs it.
- **Limits:** a copy shows sideways marks only (`turn_wheels` rolls without slip); remote skids are
  silent; an error on any car sets the mod's `disabled` for all. The swap assumes these three names
  are all of the per-car state; a new per-car local in a mod update would mix cars silently. Whether
  `shell:get_joint_by_bone_name(wheel)` answers on a frozen copy is unverified †.

### 3d. Dashboard handbrake lamp

`zonecars_dashboard` reads `zonecars_handbrake.is_engaged(car)`, its only caller. The patch wraps
`is_engaged` for a passenger (`vehicle_seat() > 0`) to return `car:get_car():IsHandBrake()`; the
driver keeps the latch, which equals `brp` anyway. No unlocalize, no rewrite. Needs 1c.

### 3e. Trunk lid (`zonecars_trunks`, the UAZ included)

- **Unlocalize:** `local visuals={}`, `local function clear_visual(id,object)`,
  `local function start_visual(car,p)`, `local function close_visual(id)`. These already branch to
  `zonecars_uaz_cargo_visual` for the UAZ's compound lid; a static profile has no lid.
- **Did it start?** Unlike the doors', this `start_visual` returns nothing in every case: a static
  profile, a hidden lid bone, a destroyed car, a created lid and the UAZ's compound lid alike. So the
  wrap reads `visuals[car:id()]` after the call (the mod may replace `visuals`, so it is read afresh).
- **`zc:lid` (car, open)** over `xrr_script_event`, sent from the wraps: `start_visual` when
  `visuals[car:id()]` is set after it, outside the `applying` flag (marking `local_opened`), `close_visual` and
  `clear_visual` for a `local_opened` car only. The `clear_visual` that `start_visual` itself calls
  first is suppressed with a "starting" flag. The session's end (`finish`, `prepare_one`) goes through
  `clear_visual`, so the wraps see it.
- **The receiver** calls `start_visual(car, zonecars_trunk_models.get(car:section()))` or
  `close_visual(id)`; the mod's `update_visuals` animates it.
- **Limits:** `reset()` and `destroyed()` empty `visuals` without `clear_visual`, so a lid can stay
  open on receivers after the opener's reset; a joiner misses an open lid; the host's row build closing
  a lid (see [open](#open)) now also closes it on every peer.

### 3f. Radio (`zonecars_radio`)

- **Unlocalize:** `local sources`, `local receivers={}`, `local function receiver(car)`.
- **Sender:** the patch wraps the global `command(action)` (`request` calls it by bare name). Any
  seated player may work the radio, a passenger included (2h). After the original, for any action but
  `close`, it reads the receiver of the attached car and sends `zc:radio`
  with the car id, `enabled`, the source's kind and number, the volume, and for a playlist the track
  path, last, since a file name may hold commas.
- **Receiver:** calls `scan()` if `sources` is unset; maps the kind and number to a local source and
  the path to a track; gets `receiver(car)`; stops its sound (`s.sound:stop()`, `s.sound = nil`) if
  the source or track changed or `enabled` is false; sets `selected`, `index`, `volume`, `enabled`.
  The stop on `enabled` false matters for a playlist: `update_audio` skips a receiver that is off
  without touching its sound, so a playlist turned off would play on until the listener walked 45 m
  away. A station is silenced anyway, since `update_broadcasts` zeroes its volume every tick. It does not call the local `play`, which mutes the PDA
  radio; with `enabled` set, the mod's `update_audio` starts the voice itself.
- **Limits:** a station picks its songs with `math.random` per machine (`broadcast`), so each machine
  hears a different song; `sound_object` has no seek, so a playlist lines up only at a track's start
  and drifts after; a machine without the file plays nothing; a joiner misses the current state. Exact
  station sync would need a host-authored schedule replacing `broadcast`, which no seam reaches.

## Decisions

Agreed with the user:
- **A copy holds the driver's state in the engine's own fields**; simulation readers are gated (1a,
  1c). This removes code.
- **Every effect another player only sees locally is replicated.**
- **`get_attached_vehicle()` keeps meaning "in a car"**; a passenger is told apart with
  `vehicle_seat()`, and the mod's driver-only modules are gated on it in the patch (1b, 2h). Splitting
  the getter was rejected: it broke the peer's own carry of a passenger's car, Areas Transition's
  vehicle branch and Zone Cars' "get out first" refusals.
- **One writer each for fuel, doors and health.** Fuel: the simulating machine. Doors: the host's
  state, reported first and confirmed to the reporter. Health: the host; a peer's repair puts its
  local write back and asks (2b).
- **A health rise un-applies damage levels and disarms the fuse in the engine** (1e), ungated,
  detected in `CCar::shedule_Update` so every writer is seen, rather than a co-op particle stop.
- **On a copy, doors are posed, not simulated** (1d), as wheels are; `release` hands them back to
  physics.
- **Host-authored Zone Cars settings grey out the whole Zone Cars MCM page on a peer** (2e); accepted
  for now.
- **Whether a player stays seated through a level change follows the loaded mods** (2i): xrRazom
  ejects only when the mod stack would in a solo game, so with Zone Cars' travel on, GAMMA carries
  cars as the base build does.
- **Trunks are built in this work** (2g). The host-only fallback is used only if the online path
  fails in testing.
- **Lua's door calls reach a door with no joint** (1d), an engine fix, rather than a `zc:door` script
  event: the state stays native and reaches a joiner through the rows.
- **Health streams within 0.01 of the host's** (1e), not only on damage levels, so a mod's checks
  read the same health on every machine.
- **A peer's level-change request runs no change-level hook, and the host's carry saves a car before
  moving it** (2i), both general fixes.
- **No replacement copies of Zone Cars scripts.** Stage 3 is wraps, unlocalizer entries, exact-string
  rewrites and two script events; each rewrite keeps the mod's solo behaviour.

## Order and gates

Every step is a commit of its own. Tests are `tools/xrr_test/tests/*.lua`, host + peer unless named
`_3p`. None exist for cars yet, so each step brings its own.

1. **Engine fixes, each its own commit with a divergence row**, solo-testable before any co-op work:
   - damage particles stop by name (1e) — a crash today;
   - `StartEngine` clears the pending stall and exhaust-stop (1a);
   - `SDoor::Close` on a broken door, and `RestoreNetState` of a moving door (1d);
   - the Lua door calls find a door with no joint (1d); solo on a Zone Cars car, `DoorOpen` changes
     `DoorState` and the player still gets out;
   - `detach_Actor` clears `b_breaks` (1c);
   - `DamageLevel` clamp, the fuse `Disarm`, and the rise detection (1e).
2. **1a**, `car_engine_copy.lua`. By eye on GAMMA: another player's Zone Cars car is audible, and its
   exhaust smokes.
3. **1b**, `car_passenger_lua.lua`.
4. **1e's co-op hook**, `car_repair.lua`.
5. **1c + 1d**, one protocol bump. `car_state_stream.lua`, `car_doors.lua`, `car_doors_3p.lua`; the
   `netproto-reviewer` agent over `VEHICLE_STATE` and `VEHICLE_DOOR`.
6. **The use-intent `on_timeout`** (2b), its own commit.
7. **2a, 2e, 2f, 2h.** By eye on GAMMA: no gate log lines from the dealers on a peer; a hand-over's
   gear HUD is right and the car does not clunk or rev on taking off; a passenger has no hands on the
   wheel, no gear HUD and no ignition gesture, its lever follows the driver's gear, and a car it rides
   in is not marked "My vehicle"; a passenger can still type W, S and Space in chat. Off GAMMA, a
   passenger's level change still runs vanilla's carry.
8. **2b, 2c, 2d.** By eye on GAMMA, host + peer: a peer buys a VAZ-2101 and the Kreosan (sold once
   for both, and shown as sold on the other player's dialog), gets a mechanic and a field repair seen
   by the host, a mechanic away from the dealer is
   refunded, a refused field repair returns the parts, and the peer refuels a parked car.
9. **2g**, `car_trunks.lua`: a peer creates a trunk, the host sees the entry and the box, also when
   the box row arrives after the entry; a peer puts an item in, the host sees it; a host reload keeps
   the link; the loaded weight matches on both.
10. **2i**: first its two general fixes, each its own commit (the peer's request ahead of the hook,
    with `session_lifecycle.md`; the carry's save step); then the eject rule. `car_level_change.lua`,
    with `vehicle_sync.md`'s GAMMA paragraph updated.
11. **Stage 3**, one effect per commit, 3d first (no seams). Each is checked for its `INSTALL FAILED`
   and missing-name paths solo, then host + 2 peers by eye: brake, reverse and tail lamps, doors and
   skid marks on another player's car, the lid, the radio (a playlist turned off goes quiet for
   everyone), and no brake lamp from a passenger's own keys once 3a is in. Solo, the local driver's
   lamps behave as the mod has them.

## Open

- Whether a wheel's bind-pose height is a good zero for every model's travel, the BTR included.
- `IsBraking()` on the driver's machine is false while S reverses, which is right for a lamp. Zone
  Cars' own rule also lights the brake when W and S are held together, which `b_breaks` does not.
- A script-controlled car on a peer (`bfAssignMovement`) also writes `brp` from kJUMP every frame,
  over the streamed value. Whether any copy runs script control is unchecked †.
- 2g's online race between the forced online and the host's teleport echo †.
- Two players opening one trunk (2g): unbuilt.
- The mod's own repair calls `StopDamageParticles` locally before 2b puts the old health back, and
  Lua cannot re-apply the effects. A refused or capped request leaves the copy's smoke off until the
  next damage. The put-back runs in the same call, so 1e's rise detection never sees it.
- A host `RequestContainerContents` for a box far from any avatar (2g) is not exercised by any
  existing flow †.
- `zonecars_suspension_limits` writes joint spring factors on every car, copies included; whether
  that wakes a parked copy is unchecked †.
- The host's row build cancels a door or lid animation. `refresh_for_row` (`sync/xrr_world_rows.cpp`)
  calls `net_Save` on every live car, which runs the script binder's `save`. `zonecars_doors` and
  `zonecars_trunks` both wrap `bind_car.car_binder.save` to close an animating door or lid before a
  real save, so a joiner arriving snaps them shut on the host. A fix needs the row build to be told
  apart from a save, e.g. a C++ predicate the patch reads in an outer `save` wrap; not designed yet.
- Use intent has no reply channel, so a refusal is only ever a timeout. Four places pay for it: a
  repair refund (2b), fuel poured for a can that is gone by the time the rise shows (2d), the
  trunk-creation wait (2g) and a purchase (2c). A reply would be a general use-intent change, not
  part of this work.
