# Vehicle sync: cars, passengers and car guns

How a car is shared between machines: who sits where, who simulates it, how the other copies replay
it, how its damage and death reach everyone, how it rides a level change and a save, and how a
mounted gun (a car with a weapon) fires on every screen. How a car reaches a joiner at all is the
world rows' job: [world_sync_objects.md](world_sync_objects.md). The avatar that sits in the car is
[player_sync.md](player_sync.md). Which hooks run on which thread is in
[threads-timing.md](../engine/threads-timing.md).

Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise. Engine files are under
`src/xrGame/`. Lua scripts are in `xrRazom/gamedata/scripts/`.

**In short:** every machine seats its own actor through vanilla right away and reports it. The
host's `CCar` seats are the truth, and the host echoes every seat edge to every peer, which seats
the matching avatars with vanilla `use_HolderEx`. The machine whose actor holds the driver seat
simulates the car; the host simulates every car nobody drives. Every other copy is frozen and
replays a pose stream (`VEHICLE_STATE`). Health lives on the host and reaches peers as damage levels
(`VEHICLE_DAMAGE`) and, at death, as the explosion edge. A car's gun is fired by the car's driving
machine (or the host, for a scripted turret) and replayed elsewhere at 10 Hz
(`MOUNTED_GUN_STATE`), with only the authority's bullets dealing damage.

## Contents

- [Code and engine hooks](#code-and-engine-hooks)
- [Seating](#seating)
- [The avatar in a seat](#the-avatar-in-a-seat)
- [Passengers](#passengers)
- [Driving: authority and replay](#driving-authority-and-replay)
- [The motion stream](#the-motion-stream)
- [Damage and destruction](#damage-and-destruction)
- [Car guns and mounted guns](#car-guns-and-mounted-guns)
- [Join](#join)
- [Level change while seated](#level-change-while-seated)
- [Saves](#saves)
- [Teardown and departures](#teardown-and-departures)
- [Decisions that stand](#decisions-that-stand)
- [Known gaps](#known-gaps)

## Code and engine hooks

`sync/xrr_vehicle_sync.{h,cpp}` owns car occupancy, motion and damage; `sync/xrr_mounted_gun_sync.{h,cpp}`
owns car guns. Both keep their messages in the `// Vehicles` and `// Mounted guns` sections of
`net/xrr_msg_table.h`, with readers in `net/xrr_net_rpc.cpp`.

`xrr_vehicle_host_tick` / `xrr_vehicle_peer_tick` runs once per live frame from the manager's tick list
for that role, after `dispatch_pending` and `drain_mirror_queues`: seats first (`host_seat_tick` /
`peer_seat_tick`), then motion (`host_motion_tick` / `peer_motion_tick`). Neither runs with no
session. `xrr_mounted_gun_replay_tick` runs right after it.

Per-car state is a `VehicleNet` entry in `s_cars`, created by `xrr_vehicle_on_car_spawned` and erased
by `xrr_vehicle_on_car_destroyed`. A joiner may hold an entry for a car that has not spawned yet
(see [Join](#join)).

Engine hooks, declared in `bridge/xrr_bridge_vehicles.h` (`xrr_is_peer_kinematic_prop` in
`bridge/xrr_bridge_world.h`):

| Engine site | Hook | Notes |
|---|---|---|
| `CCar::net_Spawn` | `xrr_vehicle_on_car_spawned` (at the end), `xrr_on_car_weapon_spawn` (where the `CCarWeapon` is created) | every car, session or not; the vehicle hook resets the entry and returns with no session |
| start of `CCar::net_Destroy` | `xrr_on_car_destroyed`: `xrr_on_car_weapon_destroy` for a car with a weapon, then `xrr_vehicle_on_car_destroyed` | runs before the occupant eject, so the detach hook finds no live entry; also forgets pending seat wants for the id |
| `CCar::ApplyDamage`, `CCar::SWheel::ApplyDamage`, `CCar::SDoor::ApplyDamage` | `xrr_vehicle_on_car_damage` | host only; marks an existing entry dirty |
| end of `CActor::on_vehicle_attached` / `CActor::detach_Vehicle` | `xrr_on_vehicle_attached` / `xrr_on_vehicle_detached` | filtered to `cast_car()`, so stationary guns are untouched |
| `CCar::PhDataUpdate` | `xrr_vehicle_is_kinematic` | skips `UpdatePower` and the stall check on a frozen copy, whose still wheels would floor the rpm and shift down |
| `CPHCollisionDamageReceiver::CollisionHit` | `xrr_is_peer_kinematic_prop` (true for a kinematic car, `sync/xrr_physics_sync.cpp`) | a replay copy takes no collision damage of its own |
| `CCarWeapon::OnShot` | `xrr_car_gun_authority`, `xrr_car_gun_shooter` | see [Car guns](#car-guns-and-mounted-guns) |

`CCar` gained accessors for the module (`Car.h`): `xrr_explode`, `xrr_engine_to_replay` /
`xrr_engine_from_replay`, lights, the wheel/door/steering maps, `xrr_steer`, the rpm share, gear
get/set and `xrr_damage_apply`.

Cars are not physics props: `is_physics_prop` (`sync/xrr_physics_sync.cpp`) rejects anything that
casts to `CEntity`, and `CCar` is one.

## Seating

**Attach first, report after.** The local attach goes through vanilla untouched; the hook then
reports it. A peer's own attach or detach sends `VEHICLE_SEAT(car, my_netid or 0, seat)` to the
host. On the host every attach and detach, of its own actor or of an avatar it seated, is broadcast.
A peer never reports a remote avatar's edge.

`VEHICLE_SEAT` (`host_seat_send`, `peer_seat_send`): `u16 car`, `u64 occupant` (0 = vacant, `u64(-1)` =
refused), `u8 seat` (0 = driver). Reliable. Peer → host for a claim or an exit; host → all for an
edge; host → one connection for a refusal or a join.

**Host on a claim** (`host_on_seat`):
- A claim naming anyone but the sender is ignored.
- A car that is absent but on the host's level (`car_on_this_level`) parks the claim in `wanted`
  until it spawns.
- An absent or destroyed car, or a seat number past `PassengerSeatCount()`, is refused
  (`refuse_seat`).
- A seat held by someone else answers with that holder's netid to the claimant only, or a refusal
  when no netid resolves.
- Otherwise `wanted[netid] = {car, seat}`, and `reconcile` seats the avatar.

**Peer on an edge** (`peer_on_seat`):
- A refusal ejects the local actor only if it holds that car and seat, and remembers it in
  `must_leave` so the eject retries. Nothing else changes.
- Every other edge first clears that seat's wants (`forget_seat`). For a vacancy that is the whole
  effect: the avatar that sat there is no longer wanted, and `reconcile` takes it out. A vacancy
  never ejects the local actor, because a stale one can trail its own re-entry. An edge naming the
  local player stops here too.
- An edge naming another player marks that player's avatar wanted in the seat; this is how a peer
  seats every remote avatar. If the local actor holds that seat it lost the entry race and is
  ejected first.

**`reconcile`** runs every tick for every avatar (`reconcile_avatars`, from both seat ticks): a dead avatar wants nothing; a held
seat that differs from the want is left (`CXrrPeerAvatar::leave_seat`); a free wanted seat is taken
with `use_HolderEx(car, true, seat)`. The forced flag skips `EnterLocked`, the door and `Use`. This
absorbs an avatar spawning after its edge and a failed entry, which simply retries next tick.
`leave_lost_car` runs first and keeps ejecting the local actor while `must_leave` or a remote want
names its own car and seat. The seat tick does nothing when nothing is wanted, seated or pending eject.

Once a seat is held, a second entry is refused by vanilla on every machine: `CCar::attach_Actor`
refuses when `Owner()` is set or the car is destroyed, and the F-use path in `Actor_Events.cpp`
checks `Engaged()` and for a free passenger seat.

A downed player cannot attach, scripted attach included (`CActor::attach_Vehicle` returns false on
`m_xrr_wounded`). Nothing seats NPCs in a car, so mirrors need no vehicle handling.

## The avatar in a seat

**Never hidden.** `CCar::attach_Actor` changes the camera only for `g_actor`; for anyone else it
only sets `active_camera` when it is null. A car without `driver_place` hides only `g_actor`, and
`CCar::OnCameraChange` hides or shows only the local viewer. Seating an avatar needs no visibility
fix-up.

**Glue is vanilla.** `CCar::VisualUpdate` puts the driver's `XFORM` on the seat while the shell is
enabled; passengers are glued by `CCar::UpdatePassengers` (see [Passengers](#passengers)).

**The position feed stops while seated.**
- Receiver: `CXrrPeerAvatar::apply_player_state` returns before the position block when the avatar
  has a `Holder()` or the sender set `XRR_MSTATE_SEATED`. `UpdateCL` skips interpolation and the body
  re-anchor while `Holder()`, and `PH_B_CrPr` does nothing then.
- Sender: `derive_player_mstate` (`player/xrr_player_sync.cpp`) sets `XRR_MSTATE_SEATED`
  (`ai/xrr_ai_flags.h`) while seated in a car; push detection is skipped and `PLAYER_PHYS` is
  stripped. `PEER_PUSH` is ignored while the local actor holds anything
  (`net/xrr_rpc_player_sync.cpp`).

**Pose.** Seated actors play vanilla's unused unarmed partitioned set, `steering_legs_idle` on the
legs and `steering_torso_idle` / `_ls` / `_rs` on the torso, through `CActor::play_seated_idle`
(`ActorAnimation.cpp`). On a copy, a steer-bit change calls `steer_Vehicle(±1/0)` on the seat-0
occupant (`apply_flags`); the attach hook zeroes `applied_steer` because `use_HolderEx` just started
the idle. `CXrrPeerAvatar::restore_seated_pose` replays the idle and the steer clip after a visual
change (called from `apply_equipped`). The pose set is ungated: solo play uses it too. In a car's chase or free camera the local seated
body is drawn: the first-eye no-body branch in `Actor.cpp` requires `!m_holder ||
m_holder->HUDView()`.

**Script callbacks.** An avatar's attach and detach raise `_G.xrr_avatar_on_attach_vehicle` /
`_G.xrr_avatar_on_detach_vehicle(avatar, car, seat)` on every machine (`raise_avatar_vehicle`),
forwarded by `xrr_callbacks.script` as `avatar_on_attach_vehicle` / `avatar_on_detach_vehicle`.
Vanilla's `actor_on_*_vehicle` stay local-actor only. `xrr_patch_oleh_misc_sounds.script` uses them
to play Oleh's door clips at the avatar when `vehicle_attach_sounds` is loaded.

## Passengers

Passenger mode is an engine feature and is **ungated**: in solo too, F-use or a scripted
`attach_vehicle` on a driven car seats a passenger.

**The seat table.** `CCar::ParseSeats()`, called at the end of `CCar::Init`, fills `CCar::m_seats`
(passenger seat k = `m_seats[k-1]`) from the bones named in `car_definition: passenger_places`,
default `seat_right,seat_back`, skipping missing bones. Seats are found by bone name because model
userdata is out of DLTX reach and mod packs ship models whole. The table is empty for a car without
`driver_place`, a `remote_control` car and a drone.

A seat's matrix is the driver bone's rotation at the passenger bone's origin, computed at attach;
`cam_offset` is the seat origin minus the driver origin (`CCar::attach_Passenger`). So a model whose
passenger bone is turned still faces forward.

**Queries:** `SeatOf(actor)` (−1 not in the car, 0 driver, k passenger), `SeatOccupant(k)` (0 =
`OwnerActor()`), `PassengerSeatCount()`, `HasOccupant()` (any seat), `FreePassengerSeat(pos)`
(nearest free seat by bone position).

**`Owner()` still means the driver seat.** Driving authority, the car gun, crash credit and the
handbrake key on seat 0; passengers are a separate table. `attach_Actor` refuses an actor already in
a passenger seat.

**Entry.** `CActor::attach_Vehicle(object, bForce, seat = -1)`: seat −1 means the driver seat, or
the nearest free passenger seat when the driver seat is taken. A passenger entry checks
`EnterLocked` and `UsePassengerDoor` unless forced, then calls `attach_Passenger`, which enables the
shell and processing and glues the body for the current frame. It does not release the handbrake or
add the obstacle callback; those are the driver's. A passenger shares the driver's actor state in
`on_vehicle_attached`: `m_holder` / `m_holderID`, character destroyed, weapons hidden, look callbacks
reset, the seated idle, the attach/detach callbacks. `detach_Passenger` shows the actor again,
frees the seat and deactivates processing. A vanilla quirk is kept: `attach_Actor` pushes onto
`m_sits_transforms` on every attach and nothing pops it; only `[0]` is read, and passengers never
touch it.

**Every frame**, `CCar::UpdatePassengers` (from `VisualUpdate`) glues each passenger to its seat
while the shell is enabled and runs the seat camera for the local one. It cannot run from the
passenger's own `UpdateCL`: update order would leave `XFORM()` a frame stale, and the shell
interpolation cannot run twice a frame. A passenger's `CActor::UpdateCL` skips `m_holder->UpdateEx`.

**Camera and input.** The car's camera set serves whichever seat the local actor holds; first-eye is
the driver camera plus the seat's `cam_offset` (`CarCameras.cpp`). Scope stays driver-only. A
passenger forwards only `kCAM_1..3` presses to the car, swallows every key release, and sends mouse
look to `cam_MouseMove` (`ActorInput.cpp`); `steer_Vehicle` does nothing for a passenger. Passengers
play Leer's `xrr_leer_steering_idle_passenger` (from
`xrRazom/gamedata/meshes/actors/modded_stalker_animations/xrr_leer_car_anims.omf`), falling back to
the driver's idle when the clip is missing.

**Exit.** `CActor::detach_Vehicle` lists exit spots with `CCar::SeatExitPositions` (each door's exit
point pushed off the hull, or both sides of the box for a doorless car, nearest the actor first),
box-tests each and keeps the first that fits. A normal exit with none fitting is refused. An avatar
or a downed player skips the box test and takes the nearest spot, so a forced exit always
completes. The exit velocity is `SeatExitVelocity(seat)`: the seat bone's point velocity for a
passenger, vanilla `ExitVelocity` for the driver. Passengers leave through `detach_Passenger`,
drivers through `detach_Actor`.

**Sync deltas.** `wanted` holds `{car, seat}`; the host checks each seat with `SeatOccupant` and
refuses one the car lacks; a peer forgets or self-ejects per seat, not per car. Driver-only (seat 0):
the driven car in the motion ticks, the `VEHICLE_STATE` sender check, `xrr_vehicle_sender_drives`, the
authority hand-over, the steer pose, `xrr_local_actor_mans`, the gun sender, and
`restore_seated_pose`'s steer clip. Any seat: the position-feed suppression and `XRR_MSTATE_SEATED`,
the push skip, the teleport exception for a held car, the host's refusal to teleport an occupied
car, the parked-copy skip and `xrr_vehicle_held_by`.

## Driving: authority and replay

**Who simulates.** On a peer, every car is a replay copy except the one its local actor drives. On
the host, only a car whose driver seat holds someone else (`Engaged()`) is a copy. Authority follows
the driver seat alone; passengers change nothing (`host_motion_tick`, `peer_motion_tick`).

**Freeze** (`freeze`): the scripted-freeze recipe, `Fix()` on every active element with each body's
own mass put back over `Fix()`'s 1e8 kg, the `cbNCStatic` collide bit and `BlockBreaking()`, applied
only if no script froze the car first (`we_froze`). It
records each part's transform in the chassis frame (`take_parts`) and hands a running engine to the
replay (`CCar::xrr_engine_to_replay`: exhausts off, `b_engine_on = false`), so fuel, stalls and drive
forces stay inert on a copy.

**Playback** (`play_back`), each frame:
1. Sample the prop ring (`xrr_kin_sample`) on the shared host clock; a peer without a valid clock
   holds the last snap.
2. Apply a whole-shell `SetGlTransformDynamic`; `hold_parts` puts every other part fixed at freeze
   back at its recorded chassis pose.
3. Write the segment speed, clamped to 60 m/s, onto the fixed bodies (`set_fixed_shell_vel`).
4. `turn_wheels`: steer the front wheels toward the steer stop, then roll every wheel about its
   axle by `(up × v)/r`.
5. `InterpolateGlobalTransform` into `XFORM`.

A parked copy with no occupant, no speed, no wheel turning, an unchanged pose and a body still at
that pose (`shell_at`) skips the apply, so the shell can sleep; a contact that moved it gets it
re-posed. Closed doors have no body and are skipped (`body_of`); a door that breaks open
after the freeze swings free, since `hold_parts` only moves parts fixed at freeze.

**Release** (`release`): undo the fixes and the collide bit, unblock breaking on the host only (peers
never split a car on their own, `PHSkeleton.cpp`), enable, set the carried-over velocity, take the stream's gear
silently and, if the copy showed a running engine, restart it with `xrr_engine_from_replay` (no
starter crank) at the stream's rpm. It runs when the local actor takes the driver seat of a frozen
copy, and when a missed take-over is noticed.

**Hand-over.**
- A peer driver leaving: before the vacancy, on the same reliable channel, the peer freezes its copy
  and sends a final `VEHICLE_STATE` flagged `SETTLED | EDGE`, with the engine state read before the
  freeze. On the host the avatar's detach runs `host_take_over`: put the shell at the newest snap,
  derive the last speed, release, stream the settle.
- A peer driver arriving: the host freezes its copy where it stands until the driver's stream
  arrives.

**Crash damage on a peer-driven car.** A peer's `CCar::Hit` is not applied locally, but when the
hitter is the car itself (a collision strike) and the local actor drives it,
`xrr_send_peer_destroyable_hit` forwards it as `PEER_DESTROYABLE_HIT`
(`sync/xrr_destroyable_sync.cpp`). The host applies it with the driver's avatar as the attacker. The
hit's push stays local on the driving machine only.

## The motion stream

`VEHICLE_STATE` (`write_state`), 29 B: `u16 car`, `u32 stamp` (the sender's `Device.dwTimeGlobal`),
`u8 flags`, `vec3 pos`, `quat_q16`, `u8 rpm` (share of `m_max_rpm` × 255), `u8 gear`.

| Flag | Meaning |
|---|---|
| `0x01` | engine on |
| `0x02` | headlights |
| `0x04` / `0x08` | steering left / right (only while occupied) |
| `0x10` | settled: a keep-alive or final pose, never an interval sample |
| `0x20` | edge: sent and relayed reliably |

**Reliability and reach** (`send_state`): unreliable, or reliable when flagged edge. A peer sends to
the host only; the host sends to all peers.

**Rate** (`stream`). "Driven" means the driver seat is held; a car carrying only passengers streams
by the undriven rule, without steer bits. Every car asks the shared motion gate (`XrrMotionGate`,
`sync/xrr_physics_sync.h`, also used by props): at 10 Hz it checks whether the pose moved more than
the peer's re-apply epsilon (2 mm, ~0.7°) since the previous check; the car is *in motion* while
that happened within the last 3 s.
- Fast: every 33 ms once 3 cm or a 0.9998 quaternion dot has accrued since the last send, or while
  the gear changes or the rpm moves ≥ 6/255.
- In motion but under that: an unsettled pose every 100 ms (`SLOW_PERIOD_MS`), so a slow crawl or a
  scripted hover keeps a cadence the ring can learn (at most 150 ms, `INTERVAL_SAMPLE_MAX_MS`).
- Out of motion, driven: a settled keep-alive every 500 ms.
- Out of motion, undriven (host only): three settled poses 500 ms apart, then silent.
- An engine or lights change goes out at once as an edge.

**Who streams:** the host, for its own driven car and every undriven car (`!Engaged()`), only with active peers
(`may_send`); a peer, only for the car it drives.

**Both sides on receipt** drop a non-edge state that waited more than 1 s in the queue
(`xrr_msg_queue_wait_ms`) and ignore a state for the car the local actor drives.

**Host on receipt.** Accepts a state only from the player whose avatar holds the car's driver seat,
so a lost entry race's stream ends there. It maps the driver's stamp onto the host clock per car
(`driver_clock`), patches the stamp in the relayed copy in place (`relay_state`), relays the raw
message to Ready peers, the row's reach (`xrr_relay` for edges, else `xrr_relay_unreliable`), and feeds
its own ring. A joiner gets each car from the join seed (`send_join_states`) instead.

**Peer on receipt.** Opens an entry for a car not spawned yet only for an edge.

**Ordering** (`take_state`): every state enters the ring; flags, rpm and gear are taken only from a
stamp newer than the last one taken, since stream and reliable edges are unordered. The first state
a copy hears changes no gear, so it makes no gear sound.

**Copy-side effects** (`apply_flags`): the engine flag starts or stops `SCarSound` directly; lights
through `xrr_set_lights`; the rpm is written into `m_current_rpm` every frame for the engine pitch; a
gear change plays `TransmissionSwitch` (not `Transmission`, which flares the rpm); a steer change
turns the copy's steer joints (`xrr_steer`) and the driver avatar's clip. A destroyed copy only gets
its replayed engine sound stopped (`silence`), because `CarExplode` stops only an engine that
`b_engine_on` says is running.

There are no velocities on the wire; playback derives speed from the ring. Doors and exhaust
particles are not replicated. A drone or `remote_control` car rides the same stream as a pose; no
code path treats them specially.

## Damage and destruction

**Health lives on the host.** A hit on a peer's copy returns at the top of `CCar::Hit`, before the
wheel and door hits and the condition and kill path: `xrr_send_peer_destroyable_hit` answers
"handled" for every hit in a peer session and forwards only the local actor's own hits (and its
driven car's crash strike) as `PEER_DESTROYABLE_HIT`. This also drops the peer's before-hit
callbacks and its local collision strikes.

**Damage levels.** The host marks a car dirty on any car, wheel or door `ApplyDamage`, and when the
car comes online (its own `RestoreEffect` ran before the entry existed). Each tick it sends one
`VEHICLE_DAMAGE` per dirty car when it may send, and clears the mark only when that send went (a
failed one retries next tick †); the mark is cleared without sending for a dead or
exploded car, or with no active peers.

`VEHICLE_DAMAGE` (`host_send_damage`): `u16 car`, `f32 health`, `u8 n` + `f32` per wheel (in
`m_wheels_map` order), `u8 n` + `f32` per door (`m_doors` order). Reliable. Edges go to
world-subscribed peers (`xrr_send`, the row's `WORLD` reach; its scope is `WORLD` too, so a queued edge survives a cross-level `LOAD_LEVEL`); a join copy
goes to the joiner only. Peers never send it.

**Peer apply** (`apply_damage` → `CCar::xrr_damage_apply`): set the healths and run `HitEffect` on
the car, wheels and doors, so only newly reached levels play their effects; never `RestoreEffect`.
A zero health, or a dead or destroyed car, is skipped: death belongs to the explode edge, and a zero
would run scripts' destroyed-car paths. Wheels and doors apply only when their count matches the car's;
a mismatched group is skipped and logged once per session. A message for a car not spawned yet waits in its entry and applies at spawn.

**The level-2 fuse is host-only.** `CCar::ApplyDamage` arms the `CDelayedActionFuse` only when
`!xrr_is_peer_session()`, so a peer's copy dies only by the host's explode edge.

**Death.** `xrr_on_explosive_exploded` (`sync/xrr_destroyable_sync.cpp`) accepts a `CCar` beside
explosive items, records the id for late joiners and sends `EXPLOSIVE_EXPLODE` to world-subscribed
peers. The peer replays it inside the peer-explosion flag (`replay_explosion`): `CCar::xrr_explode()`
runs `CarExplode` (gun off, lights off, occupants ejected, `CPHDestroyable::Destroy`), then the
synchronous force explode, so `CarExplode`'s queued explode event meets `flExploding` instead of
landing as a second blast. A peer explosion sends no frag hits (`Explosive.cpp`).

**Wreck.** On a peer, `CPHDestroyable::Destroy` spawns no debris and, when debris visuals exist,
drops the hull with `PhysicallyRemoveSelf`. The host mints the debris and it reaches peers on
`WORLD_OBJECT_SPAWN`. The host's destroy of the car sends `WORLD_OBJECT_REMOVE`
(`xrr_on_world_object_destroy`, `sync/xrr_world_objects.cpp`); by then the peer's copy has already
removed itself at the end of its replayed explosion, so the remove finds nothing. A host offline
switch of a rows-carried car sends nothing.

A joiner arriving during an explosion gets it replayed rather than hidden
(`xrr_handle_join_destroyed_objects`, which treats a car as intact on `!b_exploded`).

## Car guns and mounted guns

A mounted gun is a `CCar` whose model has `mounted_weapon_definition`; `CCar::net_Spawn` then
creates its `CCarWeapon`. Lua drives it with `Action(eWpnActivate)`, `SetParam(eWpnDesiredDir)` and
`Action(eWpnFire)`. The only scripted driver alive in the game is `ph_minigun`. `ph_car` can drive a
weapon, but its only users, five scripted BTRs, are released at new game by
`new_game_setup.ltx [remove_objects]`. Without sync a peer's turret would sit idle: its `ph_minigun`
logic never leaves `ph_idle@idle_no_owner` (the peer's smart terrains never fill
`npc_by_job_section`), its target would be a mirror's `enemy_id`, which nothing sets, and
`CCar::net_Export` is empty.

**Registry.** `s_guns` holds the id of every online car with a weapon, kept by
`xrr_on_car_weapon_spawn` / `xrr_on_car_weapon_destroy`. It is never reset; every destroy path runs
`net_Destroy`.

**Authority.**
- `xrr_local_actor_mans(holder)`: the current entity is an actor whose `Holder()` is that car and
  who sits in its driver seat. Passengers never man the gun. It does not use `Engaged()`, because
  avatars are actors too.
- `xrr_car_gun_authority(holder)`: true with no session; true when the local actor mans it; on the
  host, also true when nobody drives the car. So the host owns every unmanned gun and its own driven
  car's; a peer owns only the gun of the car it drives.

**Damage and shooter.** `CCarWeapon::OnShot` sends a hit only when `SendHitAllowed` and
`xrr_car_gun_authority` both hold, so a replayed gun's bullets are visual only and damage is dealt
once. Without it a peer's `SendHitAllowed` is true for a car, so the peer would be hit twice and its
bullets would hit mirrors. In a session the shooter is `xrr_car_gun_shooter`, which is
`CCar::Initiator()`: the seated driver (actor or avatar) while the car is alive, else the car. A peer driver's hits are credited to that peer.
Outside a session vanilla's shooter stays. A visual bullet still leaves its decal and tracer.

**`MOUNTED_GUN_STATE`.** Unreliable, 10 Hz. Payload: `u32 stamp` (the author's
`Device.dwTimeGlobal`), `u8 count`, then per gun `u16 id`, `u8 flags` (bit 0 firing), `f32 heading`,
`f32 pitch`, 11 B per gun (`write_gun`). Heading and pitch are
`DestEnemyDir().getHP()` in world space (`CCar::xrr_weapon_state`, `CarInput.cpp`).
- Host stream (`xrr_mounted_gun_host_tick`, from `run_host_broadcasts`, only with peers): every active gun in `s_guns` the host has authority over, up to 255, to
  all peers; nothing when none qualifies.
- Peer driver stream (`xrr_mounted_gun_peer_tick`, from `run_peer_physics`): the gun of the car the
  local actor drives, if active, to the host.
- Host on a peer's snapshot: stops at an entry naming a missing car or one the sender's avatar does
  not drive (`xrr_vehicle_sender_drives`) and relays nothing; entries before it are already
  applied. A peer only ever sends one entry. Otherwise it applies the entries it has no authority
  over, records them in `replayed`, and relays the raw message to every other ready peer.
- Any receiver drops a snapshot that waited more than 1 s in the queue, so one queued through a load
  starts no phantom burst. Per gun it drops an entry no newer than the newest it took, however late
  (an `XrrStampGate`, erased at the gun's destroy) †. The host's gate is per gun and per driver
  (`HostMountedGunLevelState::heard`), on that driver's clock: it is reset when another player's
  snapshot arrives for the gun, and dropped in `xrr_mounted_gun_replay_tick` when the driver leaves,
  since the next driver may be the same player on a relaunched clock. The host checks before the
  relay, so a stale driver snapshot is neither applied nor relayed, and it restamps what it relays
  with its own strictly ascending stamp (`next_send_stamp`), the one its own snapshots carry. A
  peer's gate (`MountedGunLevelState::heard`) therefore sees the host's clock alone †. Per entry it skips a missing car and a gun it has authority over; otherwise
  it activates the gun, sets the direction and the fire state. A firing entry stamps
  `firing[id]`. Re-applying every snapshot is safe: `FireStart` sets `bWorking`, `FireEnd` clears
  it.

The copy's own `CCarWeapon::UpdateCL` makes everything else: barrel inertia, shot cadence, muzzle
particles, light, tracers and sound.

**Silence and hand-back** (`xrr_mounted_gun_replay_tick`, both sides, every live frame):
- Host: a gun in `replayed` the host now has authority over (the peer driver left, or the host
  took the seat) is deactivated and dropped, so the host's stream never carries the driver's last
  word.
- Both: a replayed firing gun with no firing snapshot for 1 s, or one this machine now owns, gets
  one cease-fire and is forgotten. A replayed gun is never deactivated on a peer, so the barrel
  finishes turning to the last direction. This one rule covers a lost packet, a destroyed or offline
  host copy and a host that left; a late joiner is correct after one snapshot.
- `xrr_mounted_gun_end_level` deactivates every replayed gun and cease-fires every firing one, at
  level transition and session end; both sets are `XrrPerLevel` state and reset after it.

A scheme activates its gun the first time a gunner mans it and never deactivates it, so a turret
manned once streams 11 B at 10 Hz for as long as it is online. The base game has seven such
`ph_minigun` objects.

**An avatar as the turret's target.** `ph_minigun`'s `action_mgun:fast_update` aims at chest height
only when the target is `AC_ID`; an avatar would fall into the stalker branch (`target_body_state`
errors, aim at the feet). `patch_minigun_avatar_target` (`xrr_patch_common.script`) swaps `_G.AC_ID`
to the avatar's id around the call when the target is a player and peers exist. The condlists keep
reading the host's `db.actor`. GAMMA 0.9.5.1's AI Rework `ph_minigun` picks the target itself, by an
`IsStalker` / `IsMonster` scan of `db.storage`, so the same patch runs that scan, `action_mgun:update`'s
`find_valid_target` upvalue, under the `IsStalker` class swap: an avatar (in the host's `db.storage` through `heli_sync_proxy_targets`) is a
candidate, and one within 8 m makes the gunner leave the gun †.

## Join

**The car itself** reaches a joiner in the world rows ([world_sync_objects.md](world_sync_objects.md)):
every saveable parentless object is a row (`xrr_rows_carry_root`), and an online one is first
refreshed with vanilla's save step (`refresh_for_row`), which carries `CSE_ALifeCar`'s doors, wheels
and health; the host's own server object is restored afterwards. This covers all.spawn and runtime
cars alike, since the root filter skips only the actor, creatures, squads and break debris.

**Then the live state.** In phase B, `xrr_vehicle_send_join(conn)` (from
`player/xrr_player_manager.cpp`, after player items, before destroyed objects) sends per spawned,
intact car a reliable `VEHICLE_STATE` flagged `SETTLED | EDGE` (a frozen copy's wire state, else its
own) and, if alive, a `VEHICLE_DAMAGE` to the joiner only. Then one `VEHICLE_SEAT` for the host
actor's seat and one per seated avatar; `reconcile` seats each avatar once it spawns.

**Pending entries.** A state edge or damage for an unspawned car opens an entry that the car's spawn
adopts if it arrives within 10 s (`PENDING_MS`); after that it is dropped, so a recycled id never
inherits it. A peer's copy is frozen as soon as it spawns and takes its pending damage.

## Level change while seated

**Landing slots.** Before the first `LOAD_LEVEL`, `XrrNetManager::on_host_level_change`
(`net/xrr_net_level_change.cpp`) gives each carried car a side slot, 4.5 m apart and alternating
sides of the changer exit; walkers keep the middle fan. The host's own car comes first, then each
seated peer's. A car takes one slot however many sit in it, and every occupant's `LOAD_LEVEL` names
it (`xrr_vehicle_held_by`).

**Moving the car.** Each carried car moves through `xrr_alife_teleport_host` → `ALIFE_TELEPORT` to
every peer, joining ones included (`sync/xrr_alife_teleport.cpp`); `engine_move` shifts the car's
saved bones with its origin, so doors and wheels restore with their damage. The host itself still
lands at the exit: `xrr_alife_teleport_keep_holder` makes the engine's holder stamp in
`change_level` (`alife_update_manager.cpp`) keep the car at its slot, and the forced reattach seats
the host wherever the car spawns. In a session without the keep flag the stamp still shifts the
saved bones with the car; with no session it is vanilla. A host waiting on a loading peer refuses
the change before the Lua hook runs (`xrr_level_change_refused`).

**On a peer**, inside its own change hook, fixture moves are dropped except the car the local actor
sits in during a host-directed transition, which it moves itself (`xrr_alife_teleport_routed`). An
incoming host move never touches the car the local actor sits in. The host refuses a peer's request
to teleport an occupied car, any seat.

**After the load** each occupant reattaches through the actor's saved `m_holderID`
(`CActor::on_requested_spawn`, see [Saves](#saves)); a host claim on a car not yet online is parked
until it spawns. The transition resets the module (`clear_level_sync_state`), as does session end:
`xrr_vehicle_end_level` releases every frozen copy, so a solo game goes on with live cars, and
drops pending entries, keeping the saved seat note; the seat wants and flags are `XrrPerLevel`
state and reset after it.

**GAMMA.** Darkasleif's Cars Fixes and YACS eject the player in `on_before_level_changing`, raised
only on the accepting machine. `xrr_patch_level_change_cars.script` wraps
`_G.CALifeUpdateManager__on_before_change_level` when either is loaded, so in a session every
machine leaves its car (the host also its avatars) before the transition. No car is carried on
GAMMA.

## Saves

**The engine save is unchanged.** The actor saves `m_holderID` and reattaches on load, driver or
passenger. A host saved in a car loads seated, and a joiner sees it through the join seat send.

**The passenger seat** lives outside the engine save:
- Every save notes the local actor's passenger seat (`xrr_on_alife_save` →
  `xrr_vehicle_note_saved_seat`) on host and peers. `xrr_saved_vehicle_seat` answers from that note
  for the local actor in a session or when about to host. A transition reloads the save it just made,
  so the note alone reseats a host or peer passenger there. The note survives the module reset.
- The host writes it to the `.xrr_peers` sidecar as a tagged trailer after the peer records: `u32
  'SEAT'` (`0x54414553`), `u16 car`, `u8 seat` (`player/xrr_peer_db.cpp`), even with no peer
  characters. The loader reads it only if at least 7 bytes remain and the tag matches. On a host save
  load, the sidecar is read in `CALifeStorageManager::load`, before any client object spawns, and a
  non-transition load replaces the note with the loaded seat.
- Peers have no sidecar, so a peer rejoins standing.

**Reattach.** `CActor::on_requested_spawn` asks `xrr_saved_vehicle_seat` for the seat. If a
passenger-seat attach fails, or any attach of a downed actor, it retries with seat −1 (driver, then
the nearest free passenger seat), and failing that rebuilds the character at `ExitPosition()`. A
failed driver-seat reattach of a standing actor has no fallback.

## Teardown and departures

- **A peer leaves:** `xrr_vehicle_on_peer_departed` drops its wants and unseats its avatar before
  `xrr_proxy_release`, so the detach hook broadcasts the vacancy and the car falls to the host
  through `host_take_over`.
- **An avatar is destroyed:** `CXrrPeerAvatar::net_Destroy` detaches its holder first (passenger
  through `detach_Passenger`, driver through `detach_Actor`), closing the dangling-`Owner()` path
  vanilla `CActor::net_Destroy` leaves.
- **An avatar dies:** `CXrrPeerAvatar::Die` leaves the seat first, as `CActor::Die` does.
- `CXrrPeerAvatar::leave_seat()` is plain `use_HolderEx(nullptr, true)`; it always completes because
  avatars skip the exit box test.
- **The held car is relcased:** in a session `CActor::net_Relcase` runs the full
  `use_HolderEx(nullptr, true)` before vanilla's raw detach, giving the detach edge and
  `CreateCharacter`. `CCar::net_Relcase` drops a removed occupant from the passenger seats and
  `Owner()` (ungated).
- **The car is destroyed under its occupants:** `CCar::net_Destroy` and `CarExplode` eject the
  driver and every passenger (`EjectPassengers`).

## Decisions that stand

- **The driver's machine simulates the car.** Host simulation with forwarded input would put 100 ms
  or more on the steering; the avatar is already simulated by its own machine, and a driven car
  extends the driver's body. Vanilla MP has the same shape.
- **Attach first, the host echoes; no seat grant.** A grant would need a hook inside
  `attach_Vehicle`'s condition, a re-entry flag, a request timeout, a "granted but the local attach
  failed" path and a round trip before sitting, all to close a race the optimistic attach closes with
  one self-eject.
- **Avatars sit with vanilla `use_HolderEx(car, true, seat)`**, not a hand-made pose: it brings the
  seat glue, the steering clips, the eject on explosion and the `Owner()` / `Engaged()` lock.
- **Own messages, not `CCar::net_Export` / `UPDATE_Write`.** Those are empty stubs, no `M_UPDATE`
  pump runs between our machines, and their layout would break writer/reader symmetry. Heli sync and
  the car gun made the same call.
- **Copies are frozen and replayed, never co-simulated.** Two ODE worlds pushing the same body do not
  converge ([physics_push_sync_journey.md](../journeys/physics_push_sync_journey.md)). Freezing by
  `set_State(enabled=false)` would stop the seat glue; `CPHShell::SetTransform` collapses every
  element onto one matrix.
- **A frozen copy blocks breaking:** the per-frame pose writes strain its joints and would shed
  parts the driver's car keeps. The cost: no part ever breaks off a peer-driven car on any machine, since
  the driver's copy stays blocked (peers never unblock) and the host's copy is frozen.
- **A copy weighs what the car weighs.** `Fix()` pins by mass (`FixBody`, 1e8 kg). With a written
  speed, that mass is what a character's collision damage (`CPHSimpleCharacter::UpdateDynamicDamage`)
  and every contact read: a light touch from another player's car downed the victim and wrecked their
  armour, and it is the likely reason host debris touched by a peer-driven car was flung. So freeze
  keeps `Fix()`'s flag and gravity-off but puts each body's own mass back. A copy is then pushable,
  with no gravity or ground to stop it, so the parked skip also checks the body against its pose.
  The alternative, pinned at rest and real mass only while moving, stays open if this shakes.
  Car-vs-actor contact beyond the damage fix is open for later.
- **Wheels on a frozen copy steer, then roll:** one combined rate tilts the axle off the steer axis
  for good.
- **No velocities on the wire:** speed comes from the ring, as for props.
- **Motion is housekeep displacement, not velocity, over a trailing 3 s window.** A velocity floor
  would keep a body jittering awake in place streaming forever; keying the cadence to the instant
  would stop and restart the stream at every turnaround of a bob, each restart a gap the ring has not
  learned. A pure bob slower than ~3 cm/s peak still settles at its turnarounds (accepted).
- **An occupied car out of motion keeps the 500 ms settled keep-alive**, not the 100 ms cadence: a
  parked car with a seated player costs what it did.
- **Health is the host's; the fuse runs on the host only; peers apply levels with `HitEffect`, never
  `RestoreEffect`,** which replays every level's particles. Zero health is never applied from
  `VEHICLE_DAMAGE`. A car's death rides `EXPLOSIVE_EXPLODE`, not `DESTROYABLE_DESTROY`, whose
  handler takes destroyable physics objects, breakables and lamps. The fuse gate is `!xrr_is_peer_session()`, not `xrr_is_host_session()`, because
  that is false in single-player.
- **Doors and fuel are not replicated.** Doors are cosmetic and the forced attach bypasses `Use`. The
  engine never saves fuel (`m_fuel = m_fuel_tank` at every definition load), so a peer driver's burn
  has nothing to write back to.
- **Driver-local view state stays local:** the visual camera's turret bones, scope and zoom,
  `viewport_near`.
- **The seat number never goes in the engine save.** The actor's client data is followed by the
  script binder's data in the same chunk, so a trailing byte cannot be detected and old builds would
  misread new saves. The sidecar takes a tagged trailer instead of a version bump, because an older
  loader rejects a newer version's whole file but stops cleanly after `count` records.
- **A host passenger stays a passenger across transitions.**
- **Passenger mode, the exit spots and the seated pose set are a deliberate single-player change.**
  They are ungated: solo players get passenger seats, the multi-spot exit and the unarmed seated
  clips. Vanilla's full-body `steering_idle_<type>_*` clips hold a pistol;
  `animpoint_sit_normal_idle_1` was tried as the passenger clip and sits too high.
- **No passenger weapons:** hidden weapons, bullets hitting one's own car and recoil on the wrong
  camera make it an engine project of its own.
- **The gun streams every active gun at 10 Hz, unconditionally.** A change-driven stream saves about
  110 B/s per gun and costs a second set of rules.
- **Stream the gun's inputs, let each copy's `CCarWeapon` make the outputs:** firing flag and
  desired direction, as vanilla MP exports for a stationary gun, plus activation. `ph_minigun` never
  sets `m_bAutoFire`, so three inputs are enough.
- **Silence only stops fire, never deactivates:** one rule for every loss case.
- **No BTR handling:** the scripted BTRs are released at new game in vanilla and GAMMA. Do not re-add
  it.
- **The damage gate lives in `CCarWeapon::OnShot`, not `SendHitAllowed`:** the holder is in scope
  there and the rule is car-specific.

## Known gaps

**Not built**
- **Fuel** is neither replicated nor persisted.
- **Repair:** a script raising a car's health fires no `ApplyDamage`, so peers never see it; a copy
  never un-applies a damage level (neither does vanilla).
- **Stationary guns** (`CWeaponStatMgun`) are not replicated; they would fit `MOUNTED_GUN_STATE`.
- **Shooting from a seat, switching seats, moving a race loser to a free seat, picking a seat by its
  door** (`FreePassengerSeat` picks by bone distance).
- **A mod that brings back a scripted armed car** (`ph_car`, `target = actor`) would have the peer's
  script fight the stream; the fix then is to refuse `CCar::Action` / `SetParam` from script on a
  peer.
- **Exact shot counts** are not replicated; each copy fires at its own cadence (accepted).
- **The seated idle sets no head part** (eyes, jaw) at attach.

**Defects and risks**
- `CActor::net_Relcase`'s raw branch keeps `m_holderID`. Vanilla bug, visible in single-player, not
  fixed.
- A peer that plays on solo after a session holds level-2 cars with no fuse until the next hit.
- A joiner likely never receives the host's wreck debris: rows exclude debris and
  `WORLD_OBJECT_SPAWN` fires on the host's online edge only. Unconfirmed.
- A broken-off part: a joiner never receives an unsaved split copy, and an all.spawn source reaches
  it with the part attached. A split copy is dropped when its source is not live yet, and a ghost
  copy remains when the source is gone. Unconfirmed; this is the physics split path.
- A frozen copy has gravity off, so its wheels may sit a few centimetres in the ground.
- A copy at real mass has live joints on a body with no gravity or ground: its suspension may
  relax between pose writes, a little shake that `hold_parts` undoes each frame, worse at a low
  frame rate, and a parked copy whose springs keep moving it is re-posed every frame and never
  sleeps. Its steer motors also turn the front wheels alongside `turn_wheels`. A contact shoves it
  for a frame before the next pose. A copy spawned on a peer before its first state has no pose to
  return to. None of this showed in the first in-game test; not looked for specifically.
- On the driving peer, debris is a host-replayed prop placed by `set_State` every frame, through
  the car if it stands there; a copy's real mass does not touch that half of the debris launches. †
- A bones-thread race on an active car gun: `CCarWeapon::UpdateCL` runs `CalculateBones(TRUE)` on
  the main thread while the bones thread may calculate the same model. Sync makes guns active on
  peers that were inactive. Reported by review, unconfirmed.
- Model risks: seat heights and facing per model, camera clipping in the BTR, replay jitter felt by
  a passenger, a car holding only passengers whose shell sleeps. The UAZ back seat was tested.
- `remote_control` and drone cars get no special handling, and no config in the repo uses them.
- A reliable `VF_EDGE` `VEHICLE_STATE` moves `sent_flags` even when its send fails (`stream`,
  `send_state` returns nothing), so that edge is never resent as an edge †.
