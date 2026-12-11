# The actor and the peer avatar

Engine behaviour to know before you touch the player or another player's body, in vanilla X-Ray and in
xrRazom: how the actor's condition, movement and death work, what the peer avatar is and how vanilla
code and Lua see it, and how hits and before-hit callbacks run on both machines. Each fact names the
file and function it describes, so you can re-check it against the tree. **Vanilla** marks engine,
base-script or GAMMA-mod behaviour; **xrRazom** marks what this repo adds.

Terms used throughout:
- The **actor** is the local player's own `CActor`, id 0 on every machine.
- The **peer avatar** (or **avatar**) is another player's body on this machine: a `CXrrPeerAvatar`
  (`CActorMP` → `CActor`), spawned without `M_SPAWN_OBJECT_ASPLAYER`, so it is never the actor.
- A **mirror** is a peer's copy of one of the host's online creatures (`CCustomMonster` or `CAI_Crow`).
  On a peer every creature of those classes is the host's.

[alife-objects-ids.md](alife-objects-ids.md) covers ids, spawning, death as a queued event and
invulnerability; [networking.md](networking.md) covers the NPC stream and its send rates;
[lua-script-env.md](lua-script-env.md) covers the script layer;
[world_sync_creatures.md](../guides/world_sync_creatures.md) covers how mirrors are created and kept
passive. [mirror-npcs.md](mirror-npcs.md) covers what a mirror NPC still runs and how often an NPC's
state advances; [npcs-against-players.md](npcs-against-players.md) covers how host NPCs pick, see and
shoot players. Where files live:
- A bare engine file is in `src/xrGame/`. `xr_object.*` and `xrSheduler.cpp` are in `src/xrEngine/`;
  `PHSimpleCharacter.cpp` is in `src/xrPhysics/`.
- `core/`, `net/`, `sync/`, `mirror/`, `player/` and `ai/` are under `src/xrGame/xrRazom/`.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua. Repo-root `gamedata/scripts/` is the engine's companion
  Lua. Any other bare `*.script` is vanilla (base archive).
- A GAMMA mod's script is under `<Mo2>\mods\<mod>\gamedata\scripts\` (the `Mo2` root is in
  `build.local.ps1`).

## Contents

- [The actor](#the-actor) — `AddControlVel` pushes, the condition step on a clock jump, the sleep rate,
  scripted health writes and the wounded seam, lethal scripted deaths, GAMMA's health writers, refused
  health writes on remote-authored entities.
- [The peer avatar](#the-peer-avatar) — what the class overrides, the real inventory it carries on the
  host, info-portion forwarding, local-view landmines, weapon replay, torso animation and use clips.
- [How vanilla code and Lua see the avatar](#how-vanilla-code-and-lua-see-the-avatar) — `IsStalker`
  and `character_community`, actor-anchored sites, the identity swap, meet and conditions, helicopters,
  anomalies.
- [Hits](#hits) — `weaponID`, before-hit listeners on both machines, GAMMA damage and vetoes inside
  before-hit, invulnerability on a relayed hit, hit and death order.

## The actor

### Movement

**Vanilla: `AddControlVel` is mostly a direction.** `CPHSimpleCharacter::ApplyAcceleration`
normalises the control acceleration and applies `mass × pull_force` along it, so the magnitude passed to
`AddControlVel` does not scale that force (with `b_lose_control` the acceleration is not normalised). The
magnitude is also applied once as a plain force (`ApplyForce(vExternalImpulse)` in
`CPHMovementControl::Calculate`, `PHMovementControl.cpp`), small beside the control force. `Calculate` also caps the body's speed
with `SetMaximumVelocity(mAccel / 10)`. A shove from outside therefore needs two things:
1. a re-feed every tick, because one call moves the body about one frame of walking;
2. a large enough magnitude to lift the speed cap above the pusher's own speed.

**xrRazom: the player push re-feeds its direction every tick, at a magnitude that lifts the cap.**
The receiver stores the direction for `PUSH_RESIDUAL_MS` (`net/xrr_rpc_player_sync.cpp`).
`player_sync_tick` re-applies it each tick at `PUSH_VEL_CAP` = 150, which lifts the cap to about
15 m/s (`player/xrr_player_sync.cpp`).

### Condition and clock jumps

**Vanilla: a world-clock jump becomes one uncapped condition step.** `CEntityCondition::UpdateConditionTime`
(`EntityCondition.cpp`) takes the game time elapsed since its last call, in seconds, with no cap. A clock
jump therefore lands as one giant step of satiety (and through it health), power, radiation, psy,
bleeding and boosters. Thirst and sleepiness are Lua and step-based, so they barely move on a jump.

**xrRazom: the condition baseline is reset only on the join's `TIME_SYNC`.**
`XrrResetConditionTimeBaseline()` (`EntityCondition.h`) clears `m_bTimeValid`. The next step is then
zero, and the accumulated deltas are dropped. xrRazom calls it only on the join's `TIME_SYNC` (see
[networking.md](networking.md#the-world-clock)), so the vanilla drain after a sleep is kept.

**Vanilla: the sleep rate applies only while `actor_is_sleeping` is held.**
`CActorCondition::IsSleeping` is `HasInfo("actor_is_sleeping")`. It picks the sleep rates for
satiety (`satiety_v_sleep` 0.000006 against `satiety_v` 0.00002 in `actor.ltx`, 3.3× slower), power,
alcohol and regeneration. A clock jump is consumed by the next condition tick, so a jump applied after
the flag clears is billed at the awake rate. xrRazom holds the flag until the jump has been consumed
(`xrRazom/gamedata/scripts/xrr_patch_weather.script`).

### Scripted health writes and death

**xrRazom: in a session, a script health write at or below the wounded threshold downs the local
player instead of killing.** `CActorCondition::UpdateCondition` (`ActorCondition.cpp`) first calls
`xrr_wounded_on_external_health` (`sync/xrr_wounded.cpp`), the **wounded seam**. The seam catches
health that a script wrote bypassing the hit pipeline:
- It acts only for the local actor and only while the wounded feature is armed (`armed()`): on a peer,
  or on a host with active peers, and only while the host's rescue session rule is on
  (`xrr_wounded_rule_rescue`).
- A write at or below `XRR_WND_ENTER_T` is clamped to `XRR_WND_FLOOR_HP`, and the actor enters the
  wounded state.
- While the actor is already wounded, a drop with a hit behind it lands as damage scaled by
  `XRR_WND_DMG_SCALE`, the same factor a wounded player's ordinary hits take
  (`xrr_wounded_scale_staged_hit`). A drop without a hit (a script re-asserting -1 or 0 every tick) is
  refused.

So in co-op, a mod's "you did it wrong, reload" kill with `db.actor:set_health_ex(0)` produces a
rescuable downed player. Anything the mod expected the reload to reset stays set.

**Vanilla: `db.actor:kill(db.actor)` is the lethal scripted death.** The emission
(`surge_manager.script`), psy death (`arszi_psy.script`), thirst (`actor_status_thirst.script`) and the
`kill_actor` effect (`xr_effects.script`) use it. The chain:
1. `CEntity::KillEntity` (`Entity.cpp`) without the bypass flag only raises `eActorBeforeDeath` and
   returns.
2. `bind_stalker_ext.actor_on_before_death` sends `actor_on_before_death`; unless a listener vetoes, it
   calls `db.actor:kill(db.actor, true)`.
3. That kill latches `AlreadyDie()`, and the wounded seam returns on `AlreadyDie()`.

So when a mod's scripted death must stay a death, the mod's patch swaps its health write for `kill` in
a session. Do not add a general bypass to the wounded feature: GAMMA's damage mods apply ordinary
damage with `set_health_ex` too, so the write alone cannot tell a death from damage.

**xrRazom: never rely on a death and reload to reset a mod's file-local state.** Two co-op facts break
that assumption:
- GAMMA's Soulslike mode (`soulslike.script`) vetoes `actor_on_before_death` and respawns the player:
  no death, no reload, no VM rebuild.
- A dead peer's "load last save" asks the host to load its own last save, which rewinds the whole
  party (`PEER_LOAD_LAST_SAVE_REQUEST`, `handle_peer_load_last_save_request` in `net/xrr_net_rpc.cpp`).
  With `xrr_allow_peer_save_load` off the host refuses, and the peer stays dead: rejoining does not
  resurrect a peer at zero health.

Clear such file-local state from the mod's patch instead.

**Vanilla: `g_Alive()` is a health sample, not the death event.** `CEntity::g_Alive()` is
`GetfHealth() > 0`. A script write below zero is visible for a frame or more before the wounded seam
restores it. So a one-shot death edge must ride `Die()`, never a `g_Alive()` poll. xrRazom sends the
local player's `PLAYER_DIED` from two places:
- `xrr_on_entity_die` (`sync/xrr_alife_send.cpp`, called from `CEntityAlive::Die`);
- `player_sync_tick`, once `AlreadyDie()` latches (`xrr_player_sync_on_local_death`,
  `player/xrr_player_sync.cpp`).

Death itself is a queued event; see [alife-objects-ids.md](alife-objects-ids.md#ownership-and-events).

**Vanilla (GAMMA): several mods write the actor's health directly.** None of them touches
`m_fDeltaHealth`, so engine logic that watches health deltas misses all of them. Two such consumers:
- The **last-chance clamp**: vanilla `CEntityCondition::UpdateCondition` lands a staged hit that would
  take health from above `m_fKillHitTreshold` to below zero at `m_fLastChanceHealth`
  (`last_chance_health`) instead.
- The wounded entry on a hit (`xrr_wounded_on_condition_update`).

The wounded seam above exists for these writes.
- Actor Damage Balancer (`grok_actor_damage_balancer.script`, `actor_on_before_hit`) zeroes
  `shit.power` and writes `actor:set_health_ex(actor.health - damage)` itself.
- Radiation Effects Overhaul (`grok_progressive_rad_damages.script`) drains health from
  `actor_on_update` with `set_health_ex`. That bypasses god mode: `CActor::Hit` returns before the
  before-hit callback in god mode, but this drain is no hit.
- Body Health System's winning `zzz_player_injuries.script` (shipped by Voiced Actor Refined) writes
  `db.actor.health = -1` on every update while head or torso health is 0. Only its
  `actor_on_before_death` resets that.
- Psy rework (`arszi_psy.script`) calls `set_health_ex(0)` every tick while `actor_psy_health <= 0.001`,
  with no lower clamp and no reset on death.

The last two are **latches**: they keep re-applying the kill, so without help a rescued player is
downed again on the next tick. xrRazom's `xrr_patch_bhs.script` and `xrr_patch_arszi_psy.script` lift
them on `xrr_on_actor_revived`. A one-shot `set_health_ex(0)` and the radiation drain are not latches.
A save made while downed loads downed, on purpose: the first armed condition tick after the actor
spawns re-enters the wounded state at low health (`xrr_wounded_on_local_actor_spawn`), so a quicksave
is no way out of being downed.

**xrRazom: a script cannot write the health of a remote-authored entity or a corpse.**
`CScriptGameObject::SetHealth` (`script_game_object.cpp`) and `SetHealthEx` (`script_game_object4.cpp`)
return early when `xrr_script_health_write_refused(id)` (`sync/xrr_entity_release.cpp`) is true.
It is true for an avatar on any machine, and for a mirror (alive or dead) on a peer. The refusal is
logged at most once a second. The reason: the owner streams that health, and a positive write would
revive a corpse.

## The peer avatar

**xrRazom: the avatar is an actor-class entity that is never the player.** `CXrrPeerAvatar`
(`player/xrr_peer_avatar.*`) derives from `CActorMP` → `CActor`; its section is `[xrr_avatar]` and its
clsid `XRRAVATR`. The host spawns one per peer. A peer holds a local avatar for every other player:
one for the host's own actor and one for each other peer, never one for itself
(`bulk_add_peer_avatar`, `player/xrr_peer_proxy.cpp`). The spawn strips `M_SPAWN_OBJECT_ASPLAYER` (see
[alife-objects-ids.md](alife-objects-ids.md#ids)). The engine's own remote-actor branch of
`shedule_Update` animates the avatar once its `NET` / `NET_A` queues are fed. Overrides worth knowing:
- `Hit` never applies damage locally, because avatar health is owner-authoritative. It relays the hit
  to the player the avatar stands for (`xrr_relay_npc_hit_to_peer` on the host,
  `xrr_send_peer_actor_hit` on a peer).
- `Die` bypasses `CActor::Die`, which is written for the player (death camera, game-over tutorial), and
  calls `CEntityAlive::Die` directly, then plays `CActor::Die`'s death cry (`sndDie`) itself.
  `apply_death`, on the owner's `PLAYER_DIED`, is the only way an avatar dies; `apply_player_state`
  keeps streamed health above zero.
- `CActor::Load` builds the death sounds' path from the object name (`cName()`), not from a key, so
  for an avatar (`xrr_is_remote_authored`) it uses `actor` instead: `[xrr_avatar]` ships none.
- `net_Export` / `net_Import`, `net_Relevant` and `OnEvent` skip `CActorMP`'s vanilla-MP versions.
- `UpdateArtefactsOnBeltAndOutfit` is empty: `CActor`'s version keys its interval on a function-local
  static shared by every `CActor`, so an avatar running it would starve the local player's update.
- `cam_Set` pins `cam_active = eacLookAt`. `renderable_Render` draws the full third-person body only
  when the camera is not `eacFirstEye`, which `CActorMP::cam_Set` would pin.
- `net_Spawn` removes the two local-player PDA spots `CActor::net_Spawn` adds to every actor
  (`actor_location`, `actor_location_p`), and kicks `g_SetAnimation(mstate_real)`, so the body is not
  in bind pose until its first `PLAYER_STATE`.

**xrRazom: the avatar has a deliberate no-op binder and is never saved.** `[xrr_avatar] script_binding
= xrr_core.bind_avatar` (`mod_system_xrr_proxy.ltx`) names an empty function: an empty
`script_binding` makes `CScriptBinder` fail a functor lookup on every spawn, and `bind_stalker` would
clobber `db.actor`. `CSE_ALifeCreatureActor::can_save()` (`xrServer_Objects_ALife_Monsters.cpp`) defers to
`flCanSave` for `CLSID_XRR_PEER_AVATAR` only; the real actor keeps vanilla's hard `true`, so no flag
in spawn or save data can stop it saving. The host clears `flCanSave` on the avatar's CSE after `switch_online` (`pin_proxy_online`,
`player/xrr_peer_proxy.cpp`), as `sync/xrr_possession.cpp` does on its items.

### What the avatar carries

**xrRazom: on the host, the avatar holds the peer's real, full inventory.**
`host_materialize_avatar_inventory` (`sync/xrr_possession.cpp`) runs once the avatar is online after
`CLIENT_READY` (queued by `handle_client_ready`, `net/xrr_rpc_join.cpp`). It reads PeerDb, xrRazom's
persistent per-peer data:
- It creates one entity per PeerDb `inventory` entry, at the id PeerDb records, with no slot filtering.
- It clears `flCanSave` on each, because the avatar is never saved.
- An id the loaded world already owns stays PeerDb-only and is logged.

So on the host, `get_total_weight()`, `item_in_slot(...)` and `active_item()` on the avatar answer with
the peer's gear. A mod function that reads `db.actor:<inventory thing>` for a peer needs no new sync.
Run it under the **identity swap**, which points `db.actor` at the avatar (`XrrPlayerIdentityCall`, see
[the identity swap](#the-identity-swap)), and its reads land on the peer's real items.
`XrrAlife():PartyItemCount` (`net/xrr_net_script.cpp`) counts from PeerDb instead. That is a separate
model, not evidence that the avatar is empty.

**xrRazom: worn slots follow by id; belt and backpack placement does not.** `PLAYER_EQUIPPED` carries
the sender's outfit, helmet and torch ids. `CXrrPeerAvatar::reconcile_worn_gear` slots each wanted item
from the avatar's real inventory:
- The outfit goes first, because slotting it moves a helmet the outfit does not allow into the
  backpack.
- When an item arrives late, `reconcile_worn_gear` retries from `OnItemTake`.

Known gap: belt and backpack placement keep their join-time state.

**xrRazom: some player state is not inventory; each has its own reach.**
- Stance (`mcCrouch` and the rest) lives in `mstate_real`. It arrives through `AI_FLAGS` and
  `PLAYER_STATE`'s trailing movement word (`m_xrr_wire_mstate`), readable as
  `XrrPlayers():AvatarMoveState(id)`. `IsMoveState(...)` (`_g.script`) reads
  `level.actor_moving_state()`, the local player's state; the identity swap redirects it to the avatar.
- "Recently fired" arrives as `ACTOR_SHOTS`; the avatar's weapon then raises `eOnWeaponFired`, which
  `CXrrPeerAvatar::net_Spawn` routes to the `avatar_on_weapon_fired(avatar, wpn, ammo_elapsed)` callback.
  It is set there, not in `bind_avatar`: `CGameObject::net_Spawn` runs the script binding before
  `reinit()`, which clears every callback. †
- `XrrPlayers()` also exposes `IsProxySafemode` and `IsProxyWeaponStrapped`.

### Info portions

**xrRazom: the avatar has no info portions of its own.** `CXrrPeerAvatar::TransferInfo` and `HasInfo`
forward to the local actor (`g_actor`). The reason: vanilla `give_info(x)` is
`db.actor:give_info_portion(x)`, and `CInventoryOwner::TransferInfo` writes the calling object's own
registry. Under the identity swap `db.actor` is the avatar. Without the forward, a mod inside a
before-hit listener would write a given info portion into the avatar's registry, so the host's actor
would never have it; a test would read the avatar's empty registry.

Two narrower shapes do not work:
- Binding the avatar's registry to id 0 still runs `CActor::OnReceiveInfo` (`actor_communication.cpp`) on
  the avatar. That raises `eInventoryInfo` on the avatar, whose binder (`bind_avatar`, `xrr_core.script`)
  registers none, so the host's `actor_on_info_callback` listeners miss the give.
- Forwarding `TransferInfo` alone leaves `HasInfo` reading the avatar's own registry, so `has_info` under
  the swap reads empty.

### Local-view landmines in `CActor` code

**xrRazom: `CActor` methods that read local-view globals misbehave on the avatar.** `g_player_hud`,
`HUD().GetPick()`, `Actor()` and the cameras all describe the local player. When avatar behaviour looks
relative to the observer, grep the `CActor` method for those globals first. Known instances:
- `CActor::g_fireParams` (`Actor_Weapon.cpp`) builds the fire ray from the local HUD pick, so a replayed
  avatar shot would fire along the observer's own view. `CXrrPeerAvatar::g_fireParams` uses the
  sender's ray carried by `ACTOR_SHOTS` (`set_shot_ray`). Launchers take it too:
  `CWeaponMagazinedWGrenade::LaunchGrenade`, `CWeaponRG6` and `CWeaponRPG7` call `E->g_fireParams`. A
  knife swing, which has no `ACTOR_SHOTS`, uses the avatar's first-eye camera, rebuilt from the synced
  camera angles.
- Sight state is global: `scope_radius`, `scope_2dtexactive`, `sens_multiple`. `CWeapon::UpdateZoomParams`
  (while `IsZoomed()`) and `CWeapon::OnZoomOut` (`Weapon.cpp`) write it for any weapon, and `FLAG_AIM` makes
  an avatar's weapon `IsZoomed()`. Both skip those writes for a remote-authored parent, as `UpdateUIScope` and
  `CWeaponMagazined::InitAddons` skip theirs of `scope_2dtexactive`. GAMMA's Shader Driven Scopes (`fakelens.script`)
  polls that variable in `actor_on_update` and resets the lens and mouse sensitivity on a 0. Left as vanilla: a
  weapon's own spawn clears it with no parent set, and `ZoomTexture` clears it for a launcher in use. The local
  `render_item_ui` sets it back later in the same frame.
- `CWeapon::OnH_B_Chield` calls `OnZoomOut` before the parent is set, so no parent test can see the new holder.
  `OnZoomOut` returns unless the weapon `IsZoomed()`, which covers the knife, the one weapon class without its own
  guard.
- `CWeapon::SetZoomType` (`Weapon.cpp`) raises `actor_on_weapon_zoom_type_changed` for any weapon, and mods take
  it for the local player's. It raises nothing for a remote-authored parent.
- `CActor::net_Destroy` (`Actor_Network.cpp`) disarms crash saving for the local actor only
  ([Saves](../guides/session_lifecycle.md#saves)).
- The wire `vel` of `PLAYER_STATE` is not a speed. The sender fills it from `GetMovementSpeed()`, which
  is `NET_SavedAccel`, the commanded acceleration (about 10× the speed). Never cap or seed from it; use
  the `PLAYER_PHYS` slice's `phys_lin_vel`, kept as `m_xrr_wire_speed`.
- `make_Interpolation` needs `Position()` re-anchored to the physics body every frame.
  `PH_B_CrPr` takes its start point from `Position()` (`Actor_Network.cpp`), which vanilla refreshes only
  at scheduler rate. A stale start point inflates the spline velocity until props break on contact.
  `CXrrPeerAvatar::UpdateCL` re-anchors it, and `make_Interpolation` caps the spline velocity at
  `m_xrr_wire_speed × 1.25 + 0.5`.

### Replaying weapons on the avatar

**Vanilla: a rocket launcher attaches its rocket asynchronously.** `CRocketLauncher::SpawnRocket`
only queues an `M_SPAWN` through `Level().Send`. The fake rocket attaches later, through
`GE_OWNERSHIP_TAKE` (`CWeaponRG6::OnEvent` → `AttachRocket`), at least a frame on. So when a refill
and a `FireStart` land in the same tick, `FireStart`'s `getRocketCount()` gate fails, and the shot is
silently skipped.

**xrRazom: a replayed launcher is re-chambered ahead of the next shot, not in its tick.**
- After a replayed launch, `CWeaponRG6`'s fire path spawns the next fake rocket at once, for a magazine
  that holds more than one (`firer_is_mirror && iAmmoElapsed > 1`, `WeaponRG6.cpp`). Despite its
  name, `firer_is_mirror` is `xrr_is_remote_authored(E)`, so it is true for an avatar too.
- A single-shot launcher is refilled on the reload edge (`CXrrPeerAvatar::apply_weapon_state` →
  `refill_weapon`).

Known gap: the first shot after a fresh equip can be a dud.

**xrRazom: a replayed weapon never misfires.** `CWeapon::CheckForMisfire` (`Weapon.cpp`) returns false
when `xrr_is_remote_authored(H_Parent())`; misfire is decided on the owning machine.

**Vanilla: a knife swing never reaches `OnShot`.** `CWeaponKnife::FireStart` only calls
`SwitchState(eFire)` and never reaches `CShootingObject::FireStart`, so no `OnShot` and no
`ACTOR_SHOTS` fire for a knife.

**xrRazom: knife swings travel as weapon-state edges.** The sender relays them as `eFire` / `eFire2`
edges on `WPN_STATE_EDGE` (from `CWeapon::SwitchState`, `Weapon.cpp`), and
`CXrrPeerAvatar::apply_weapon_edge` replays them. The sender also sets the `FLAG_FIRING` bit for a
knife, but nothing on the avatar reads it: the avatar reads only `FLAG_STRAPPED`, `FLAG_SAFE` and
`FLAG_AIM` from `AI_FLAGS`.

**Vanilla: missile and weapon states share one enum.** `CMissile` and `CWeapon` both extend `CHudItem`'s
state enum, so `eThrowStart == eFire` and `eThrow == eReload` numerically.

**xrRazom: a missile edge carries a sentinel so it never reads as a weapon state.** Its sub-state is
`XRR_WSE_SUB_MISSILE` (0xFF) (`Missile.cpp`), and `apply_weapon_edge` tests that first. Without the
sentinel, a racing edge would read as a reload. The projectile itself spawns only from
`PLAYER_GRENADE_THROW`.

**Vanilla: `CWeapon::SwitchState` only queues the state.** It calls `SetNextState` and sends
`GE_WPN_STATE_CHANGE` to the weapon's own id (`Weapon.cpp`); `OnStateSwitch` and `SetState` run when
that event is dispatched, so a state sampled inside `SwitchState` can be stale by then.

**xrRazom: relay a toggle at the point it flips, as an absolute state.** The grenade-launcher mode is
sent from `CWeaponMagazinedWGrenade::OnStateSwitch(eSwitch)` after `SwitchMode()` succeeds, carrying
the post-flip mode, not the intent sampled in `CWeapon::SwitchState`. The receiver converges on the
value instead of tracking toggle parity, and falls back to a silent `SetGrenadeLauncherMode` when the
avatar's weapon is busy.

### Animation

**xrRazom: one hand-device channel drives the avatar's torso.** Detector, PDA and hand light (a
`CFlashlight` section, one with `light_section`) are mutually exclusive in the hand, so one
`PLAYER_EQUIPPED` device id carries all of them. Once the avatar holds that item,
`CXrrPeerAvatar::note_detector_section` classifies its section (`XrrDeviceTorso::classify`,
`mirror/xrr_device_torso.cpp`) and runs the device torso state machine. `CActor`'s animation selection consults the machine through
`xrr_device_torso_motion` (`ActorAnimation.cpp`). Binoculars arrive through the weapon channel as a real
`CWeapon` with the actor's native pose, so both the torso machine and the visual attachment skip them.

**xrRazom: a crouched skeleton never gets a standing torso pose.** `XrrDeviceTorso::resolve_handheld`
with `cr_strict` returns no motion when an `xrr_cr_torso_*` clip is missing, rather than fall back to a
`norm_torso` one. A standing pose on a crouched rig breaks the rig.

**xrRazom: zoom and safe mode are player-only flag bits.** `FLAG_AIM` and `FLAG_SAFE`
(`ai/xrr_ai_flags.h`) are set only by the player encoder; the NPC encoder leaves those two bits clear.

**xrRazom: consumable use clips start in C++.** `CInventory::Eat` (`Inventory.cpp`) calls
`xrr_on_actor_item_use` with the eaten section, which sends the use gesture to the other machines.

**xrRazom: a full-body gesture presets the whole body.** `CActor::xrr_full_body_motion()` (virtual,
`Actor.h`; invalid outside a session) is consulted before the per-part selection in `CActor::g_SetAnimation`
(`ActorAnimation.cpp`). A valid motion presets legs, torso and head to one clip, as vanilla does for the
`all_attack_*` throw states, and the per-part selection is skipped. The avatar returns its `PEER_ANIM`
full-body clip until `m_xrr_full_body_end_ms` (wire duration + 200 ms, `play_use_anim`), or its phased
gesture; the local actor returns its own phased gesture (`xrr_local_full_body_motion`). The wounded
crawl (`xrr_wounded_full_body_clip`) applies only when this gave nothing.

**xrRazom: a talking avatar's head plays the talk clip.** `CActor::xrr_head_motion()` (virtual,
`Actor.h`; invalid for the real player) is consulted in `CActor::g_SetAnimation` when no full-body
motion or earlier selection set the head, before the `m_head_idle` fallback. `CXrrPeerAvatar` returns
`head_talk_0` while `xrr_voice_talk_state(netid)` is not `XRR_VTALK_NONE`
([voice_chat.md](../guides/voice_chat.md#mouth-movement)) †. Seated, `CActor::shedule_Update` returns
early and `g_SetAnimation` never runs, so `CXrrPeerAvatar::UpdateCL` plays the head clip itself.

**Vanilla: only stalkers play a head talk clip.** The actor never plays one: its head part is
`m_head_idle` unless a full-body state presets it. `CStalkerAnimationManager::assign_head_animation`
(`stalker_animation_head.cpp`) picks the talk clip for NPCs. Every OMF that carries `head_idle_0` also
carries `head_talk_0`: the base game, xAGNA and the GAMMA packs checked.

**xrRazom: the spine and shoulder aim bend can be switched off.** `CActor::xrr_torso_pitch_active()`
(virtual, `Actor.h`) gates the pitch bend in `Spin1Callback` / `ShoulderCallback` (`ActorAnimation.cpp`).
It is off while a gesture plays (`m_xrr_gesture_playing`); the avatar also turns it off for a strapped
weapon and lowered binoculars (`CXrrPeerAvatar::xrr_torso_pitch_active`).

**xrRazom: the relaxed stance applies to every actor, solo included.** `xrr_relaxed` in
`CActor::g_SetAnimation` holds in the normal stance (not crouch or climb) with no active item,
`m_bSafemode`, an active weapon in `strapped_mode()`, or binoculars not zoomed. It picks relaxed walk and
run legs (`xrr_relaxed_legs_motion`; not on a landing, turn, fall, jump or sprint) and a lowered-arm torso (`xrr_relaxed_torso_motion`, resolved with
`ID_Cycle_Safe`, falling back to vanilla's ready pose when a clip is missing). Crouch and climb keep the
vanilla sets. It is not session-gated, so the local player's third-person body and shadow show it too.
`strapped_mode()` makes `g_SetAnimation` pose empty-handed; only stalkers, mirrors and avatars set it.

## How vanilla code and Lua see the avatar

### Class tests

**Vanilla: `IsStalker` and `character_community` reject the avatar.** `IsStalker` (`_g.script`)
admits only `clsid.script_stalker`, `script_actor`, `stalker` and `actor`. The avatar's clsid,
`XRRAVATR`, is none of them. One registration backs both the object and its server entity
(`ADD(CXrrPeerAvatar, CSE_ALifeCreatureActor, CLSID_XRR_PEER_AVATAR, "xrr_avatar")`,
`src/xrServerEntities/object_factory_register.cpp`), so `se_obj:clsid()` is `clsid.xrr_avatar` too,
and every `IsStalker(nil, se_obj:clsid())` alife sweep (vanilla `pda.calculate_rankings`, the repo-root
`aaaa_script_fixes_mp.script` override of it) also rejects the avatar. `character_community` answers
`"monster"` for anything `IsStalker` rejects, so without a patch the avatar reads as an enemy to every
faction. `IsStalker` is the only `Is*` helper in `_g.script` that names actor clsids; the base scripts'
direct `clsid.actor` checks (e.g. `utils_obj.is_actor`) are real actor-identity tests.

xrRazom fixes the two differently (`xrRazom/gamedata/scripts/xrr_patch_common.script`):
- `character_community` is patched globally (`patch_character_community_avatar`): for the avatar's
  clsid it returns the object's own `character_community()` when that is non-empty, else falls back to
  vanilla (`"monster"`). The avatar carries `actor_<faction>`, tracking its disguise outfit
  (`actor_stalker` without armour), as vanilla's raw return does for the real actor. So a mod that keys
  a table by plain faction names drops avatars even after an `IsStalker` fix; strip the prefix, as
  `player_faction` does ([Meet, talk and conditions](#meet-talk-and-conditions)).
- `IsStalker` is not patched globally but swapped per site, because many vanilla gates must keep
  excluding the avatar (below). `XrrAvatarAwareCall` (the local `call_with_proxy_isstalker`) installs
  an `IsStalker` that also admits the avatar. It calls the wrapped function under `pcall`, then
  restores the global synchronously; the swap is depth-counted. A mod that saved `IsStalker` mid-swap
  and restored it afterwards leaves the proxy installed. The swap guards against that: it never
  captures its own proxy as the original, which would recurse.

**xrRazom: read avatar state through the client object, never its server entity.** The avatar's CSE
serves none of the trader or creature luabind methods (`alive`, `rank` and `character_name` resolve
nil), so a Lua `se:` call on it errors; C++ `smart_cast` is unaffected. That was seen in a run once and
not re-checked. `avatar_entry_obj` (`xrr_patch_pda.script`) reads through the client object. So never
let a swap admit an avatar into code that then calls CSE methods on it: `xrr_patch_kill_tracker.script`
wraps only `ish_kill_tracker.safename`, not `new_kill`, whose `kse_obj:character_name()` branch errors on
the avatar CSE.

**xrRazom: where an avatar meets an `IsStalker` gate.** Its binder is empty and its CSE is never saved
([The peer avatar](#the-peer-avatar)), so it is never in `db.OnlineStalkers` or the natural
`db.storage` (the host's helicopter registration, `heli_sync_proxy_targets`, is the exception). Its CSE
is in the live alife registry on both machines, so `alife():object(i)` sweeps meet it, as do
`level.object_by_id`, a death or hit `who` and a zone's `obj`. On a peer only the other players are
avatars; mirrors keep their real clsid, so `IsStalker` is right for them. AI-side streams run only on
the host, so the patched gates below are host-side.

Some vanilla `IsStalker` gates are correct as they stand: they decline an avatar, and need no guard.
- `game_statistics.increment_npc_statistic`: a peer's action never credits the host's stats there.
- `bind_monster`'s killer branch (`IsStalker(who) and who:alive()`, repo-root
  `gamedata/scripts/bind_monster.script`).
- The `xr_corpse_detection` corpse scan (`IsStalker(obj) or IsMonster(obj)` on dead objects): admitting
  an avatar would queue a downed player's body and end in `corpse:transfer_item`, an NPC stripping the
  player.
- The `s_kill_count` gate (`IsStalker(who) and who:alive()`) in
  `xr_motivator.motivator_binder:death_callback`: inert in vanilla, since it loads, clamps and saves the
  count without incrementing it.
- The `bind_heli.heli_binder` and `bind_physic_object` killer branches; a peer's heli kill is credited
  by `patch_heli_kill_attribution` (`xrr_patch_common.script`).
- `xrs_facer` (and the repo-root `aaaa_script_fixes_mp.script` copy): `xrs_facer.check_enemy` refuses an
  avatar regardless of `IsStalker`.

Other gates are patched because they must see a peer. Each engages only when
`XrrPlayers():IsPlayerDummy` holds for the killer or target (the `is_enemy` /
`ignore_enemy_by_overrides` wraps also need `XrrPeerCount > 0`); all are in `xrr_patch_common.script` unless
named:
- `patch_motivator_death_dispatch`: after the original `xr_motivator.motivator_binder.death_callback`
  runs, it re-raises `npc_on_death_callback` for an avatar killer and stamps `death_by_id` and
  `death_time` (`game.get_game_time()`). Vanilla's own dispatch stays gated out, so a listener sees the
  death once.
- `patch_game_relations_avatar_killer`: wraps `game_relations.online_npc_on_death` in the swap and
  re-registers it on `npc_on_death_callback`, because vanilla registers it by function value.
- `patch_dynamic_news_avatar`: class patches of `DynamicNewsManager:monster_on_death_callback` and
  `:RadioInHeli`. The manager registers `self`, so a class patch covers the GAMMA override too. On a peer
  both are stubbed out (`xrr_patch_client.script`).
- `patch_combat_ignore_proxy_bypass` on `xr_combat_ignore.is_enemy`: for an avatar it dispatches
  `on_enemy_eval` under the class swap and honours `flags.override`, then runs the vanilla body under
  the peer's identity with that body's own dispatch skipped
  ([the Lua enemy filter](npcs-against-players.md#the-lua-enemy-filter)). Without its own dispatch, every mod hooking it (truce
  zones, alliances, companion protection; e.g. `xrr_patch_rostok_peace_zone`, `xrr_patch_pba`) is inert
  for peers. On a peer the wrapper never runs ([What a mirror still runs](mirror-npcs.md#what-a-mirror-still-runs)).
- `patch_minigun_avatar_target`: AI Rework's `ph_minigun` target scan (`find_valid_target`, an
  upvalue of `action_mgun:update`) runs in the swap, and `fast_update` aims at an avatar as at `AC_ID`
  ([vehicle_sync.md](../guides/vehicle_sync.md)) †.
- PDA rankings (`xrr_patch_pda.script`): vanilla `calculate_rankings` runs untouched; the
  `on_game_start` wrapper then inserts each live avatar into the visible slice by `character_rank()`,
  and `on_ranking_request` builds avatar rows through `avatar_entry_obj` and counts the avatars above
  the peer from the peer list.
  Avatars are kept out of the vanilla CSE sweep on purpose: routed through it, `on_ranking_request`
  fails at `se:alive()` and the peer's board stays empty.
- GAMMA target-ID mods are one class, handled with `XrrAvatarAwareCall`, one patch file per mod, each a
  no-op without its mod: `xrr_patch_kill_tracker.script` (`ish_kill_tracker.safename`) †, and
  `xrr_patch_stealth.script` (`visual_memory_manager.get_visible_value`, gated on `stealth_mcm`; the
  engine looks the functor up by name per call, so it needs no re-registration).
- `patch_rank_name_avatar`: `ranks.get_obj_rank_name` picks the stalker rank table only for
  `IsStalker` / `IsTrader` clsids, so for the avatar's clsid it runs under `call_with_proxy_isstalker`;
  every caller, the PDA rankings included, gets a stalker rank name.

Known gaps:
- Low-confidence AI sites reject a peer and stay unfixed until a tester reports the behaviour:
  `xr_camper`'s `action_patrol:process_danger` (the urgent-danger test on `best_danger_object`),
  `mob_camp:select_state` (its `h.who` gate), and `npc_on_hear_callback` (in the table below).
- GAMMA's `factionID_hud_mcm` shows no faction-ID card on a teammate; it is deliberately left
  unhandled.

**xrRazom: C++ type checks see the avatar as an actor; Lua clsid checks do not.** The avatar is a
`CActor`, so every `smart_cast<CActor*>` site treats it as an actor automatically. Two examples are the
dog-pack attack (`CStateGroupAttack::execute`, `group_state_attack_inline.h`) and the NPC gaze point
(`CSightAction::execute_object`, `sight_action.cpp`). Such a site inherits every `CActor` branch,
including the ones keyed on `IsFocused()` or `HUDview()` that are meant for the local player, so check
those branches. The avatar's script clsid is its own, so Lua type tests (`IsStalker`,
`clsid.script_actor`) still reject it and need the class-test handling above.

Two other kinds of **actor-anchored site** (code that assumes a single actor) are not fixed by the
avatar's class:
- **Camera-anchored** sites (`Device.vCameraPosition`, Lua `device().cam_pos`): a peer is still not the
  host's camera. Fix with the nearest of {host camera, every peer}, using `xrr_nearest_peer_dist_sq`
  (-1 outside a hosted session). `CStepManager::update` (`step_manager.cpp`) does this for footstep
  sounds, `CScriptZone::shedule_Scale` (`script_zone.cpp`) for restrictor tick rate and
  `CCustomZone::shedule_Scale` (`CustomZone.cpp`) for anomaly tick rate. A pass that
  needs the peer's facing takes `xrr_peer_anchors`, as `CalculateBonesThread` does
  ([NPC refresh](mirror-npcs.md#npc-refresh-and-interpolation)).
- **Actor-singleton** sites (`Actor()`, `Level().CurrentEntity()`, `db.actor`, `AC_ID`,
  `alife():actor()`): they still resolve to the one local actor. Fix each one:
  - in Lua, with `xrr_patch_common.nearest_player_dist_sqr` or `XrrAnyPlayerWithin` when the site
    reads only distance;
  - with `XrrPlayerIdentityCall` when it reads more of the player (outfit, relation, `see`);
  - with `XrrIsPlayerId(id)` for an `id == AC_ID` test.

  `xrr_patch_restrictor_logic.script` does this on the host for every `on_actor_*` switch condition of
  `xr_logic.try_switch_to_another_section`, and for `xr_conditions.dist_to_actor_le`,
  `dist_to_actor_ge` and `actor_see_npc`. The other `actor_*` condlist conditions still read the host.

**xrRazom: an actor-singleton site needs no conversion when it runs on every machine and serves only
that machine's player.** Each machine then evaluates it against its own `Actor()`. Examples:
- A stalker mirror runs vision, memory and the `CNPCBeforeLookAtActor` functor in
  `CAI_Stalker::shedule_Update` before its `xrr_peer_world()` return. Its head-tracking bone callback
  `CAI_Stalker::LookAtActor` runs at render. So on a peer's screen, an NPC should turn to that peer.
  That is read from the code; nobody has seen it in-game.
- `CAI_Trader::LookAtActor` works the same way.
- So does the pseudogiant's stomp quake: `CPseudoGigant::event_on_step`, raised from `CStepManager::update`
  in `UpdateCL`.
- Monster aura damage is pulled by the victim.
  `CActorCondition::AffectDamage_InjuriousMaterialAndMonstersInfluence` sums the auras in the victim's
  own `feel_touch`. The host never ticks an avatar's condition: `CEntityAlive::shedule_Update` returns
  first for `xrr_is_remote_authored`.

An `Actor()` read after the mirror's `xrr_peer_world()` return runs only on the host, and is a real
gap.

**Actor-anchored sites still open.** Each measures only the host's camera or actor. Unmarked files
are base-game scripts. "repo-root" means the engine's companion `gamedata/scripts/`.

| Site | Kind | Fix shape |
| --- | --- | --- |
| `CAI_Stalker::shedule_Update` (`CNPCBeforeLookAtActor`, `NPCsLookAtActorMinDistance`) and `CAI_Stalker::LookAtActor` (`ai/stalker/ai_stalker.cpp`) on the host: as the host sees it, an NPC turns its head only to the host actor | singleton | measure the nearest player |
| `anomaly_restrictor_update` (repo-root `aaaa_script_fixes_mp.script`): dynamic anomaly evasion | camera | min with `nearest_player_dist_sqr` in both filters |
| `script_action_danger_corpse` (`xr_danger.script`): a witness turns hostile to the killer | singleton | `XrrIsPlayerId(killer:id())` for `== AC_ID` |
| `npc_on_hear_callback` (`xr_danger.script`): scripted danger from hits and shots; `IsStalker(who)` rejects a peer outright | type test, singleton | `IsStalker` swap and `XrrIsPlayerId(who_id)` |
| `trans_outfit.transparent_gg` (repo-root `aaaa_script_fixes_mp.script`): outfit-blindness vision range | singleton | per NPC, the nearest player's distance and outfit |
| `se_smart_terrain:update` → `try_respawn` (`smart_terrain.script`): no respawn near the player | singleton | nearest-player `dist_to_actor` on the host |
| `sim_squad_scripted:check_online_status` (repo-root `sim_squad_scripted.script`): online-exclusion bubble | singleton | `XrrAnyPlayerWithin(squad, excl_dist)` |
| `sim_squad_scripted:update` (repo-root `sim_squad_scripted.script`): `dist_to_actor`, Survival help target | singleton | nearest-player distance |
| actor target in `simulation_objects.script`: squads never target a peer | type test, singleton | the avatar as a sim target; needs a design |
| `eva_kill_wounded` (`xrs_kill_wounded.script`): the wounded never surrender to a peer | singleton | nearest player for distance and relation |
| `evaluator_dont_shoot:check_all_in_los` (`rx_ff.script`): NPCs fire through a peer | singleton, type test | test every alive player in the line of fire |
| panic target loop (`axr_stalker_panic.script`): panic focus on the player | type test | an avatar-aware clsid test |
| `action_beh` (`axr_beh.script`) outside companions: cover and look target | singleton | identity swap to the nearest player |
| `unstuck` (`axr_companions.script`): companion catch-up teleport | singleton | measure to the companion's leader |
| warfare escort smart pick (`axr_companions.script`) | singleton | follows `smart_terrain`'s `dist_to_actor` |
| `npc_on_update_force_trader_update` (repo-root `aaaa_script_fixes_mp.script`): restock within 30 m | singleton | `XrrAnyPlayerWithin(npc, 30)` |
| `near_actor` (`xr_gather_items.script`): NPCs leave loot at the player's feet | singleton | `XrrAnyPlayerWithin`; cosmetic |
| spawn-point pick (`sr_crow_spawner.script`): crows spawn out of the player's sight | singleton | nearest-player distance; cosmetic |
| `CBaseMonster::set_state_sound` (`base_monster.cpp`): distant idle-sound variant | singleton | `xrr_nearest_peer_dist_sq`; cosmetic |

### The identity swap

**xrRazom: `XrrPlayerIdentityCall` runs a function as if the avatar were the player.**
`call_with_player_identity(avatar, fn, ...)` (`xrr_patch_common.script`) sets `db.actor` and `AC_ID` to
the avatar, points `level.actor_moving_state` at the avatar's movement word (so `IsMoveState` answers
with the peer's stance), and runs `fn` inside the `IsStalker` swap. The first three are needed: `AC_ID` alone misses every
`db.actor:id()` gate and leaves code that passes its gate reading the host's `db.actor`; `db.actor`
alone misses the `AC_ID` tests; without `IsStalker` the stand-in fails a test the real actor passes. It
saves the values it finds rather than vanilla's, so it nests. It takes the swap's `(ok, result)` pair
directly, restores both globals, then raises `error(result)` on failure; a second `pcall` layer would
turn a handler error into a silently discarded hit.
Users:
- `patch_before_hit_identity_swap` wraps `CAI_Stalker__BeforeHitCallback` and
  `CBaseMonster__BeforeHitCallback`. A hit whose draftsman (the hit's attacker, see [Hits](#hits)) is
  an avatar runs under that peer's identity, because mods identify the player as
  `shit.draftsman:id() == AC_ID`. Details below.
- `xr_danger.evaluator_danger:evaluate` runs under the identity of the peer behind a danger
  (`patch_combat_ignore_proxy_bypass`). The source is `dependent_object() or object()`, except that a
  grenade danger takes `object()`, the thrower, first. Any other source keeps only the `IsStalker`
  class swap, because `is_danger`'s corpse branch tests `IsStalker(killer)`. With no peers it calls the
  original under `pcall` only.
- Per-mod patches run one mod function for one peer, e.g. `xrr_patch_companions.script`.

**Vanilla: the engine looks the before-hit dispatcher up by name on every hit.** `CAI_Stalker::Hit`
(`ai/stalker/ai_stalker_fire.cpp`) and `CBaseMonster::Hit` (`ai/monsters/basemonster/base_monster.cpp`)
fetch `_G.CAI_Stalker__BeforeHitCallback` / `_G.CBaseMonster__BeforeHitCallback` through
`ai().script_engine().functor` each time (unless `lua_use_functor_cache` is on:
[lua-script-env.md](lua-script-env.md#callbacks-and-registries)), and discard the hit when it returns
false or nil (`if (!funct(...)) return;`).

**xrRazom: the before-hit wrap runs at the dispatcher, for avatar-attributed hits on the host.**
- `patch_before_hit_identity_swap` is installed from `xrr_patch_common.apply()`, which
  `xrr_callbacks.script`'s `on_game_start` calls after every mod script has loaded. A mod that replaces
  either global at file scope is therefore captured as the original and runs under the wrap. The wrap
  returns the dispatcher's result unchanged.
- It tests `XrrPlayers():IsPlayerDummy(shit.draftsman:id())` and nothing else. That is false in solo and
  for a peer's own (id 0) draftsman, so it engages only on the host, for any hit whose `who` is an
  avatar: relayed through `xrr_handle_peer_npc_hit` or native to the host. Unlike most
  `xrr_patch_common` wraps it is not gated on `XrrPeerCount > 0`. `draftsman` stays the avatar, so a
  handler can still recognise the peer and decline.
- It sits at the dispatcher rather than in `xrr_handle_peer_npc_hit` so it covers native host-side hits
  too; setting Lua globals from C++ around `Hit()` would be a DLL→Lua→DLL round-trip.
- Only those two dispatchers are wrapped. `CActor__BeforeHitCallback` (`CActor::Hit`, `Actor.cpp`) is
  left out on purpose: a hit on an avatar never reaches it on the host, because `CXrrPeerAvatar::Hit`
  relays instead of calling the inherited `Hit`, and a PvP hit is applied on the victim's machine with
  the victim as attacker (`xrr_handle_peer_actor_hit_up` / `_down`), so a swap there would turn an external hit into
  a self-hit. `CPseudoGigant__BeforeHitCallback` (`CPseudoGigant::on_threaten_execute`,
  `pseudo_gigant.cpp`) has the gigant as attacker by construction.
- The install logs `[xrRazom][common] before-hit dispatch: peer hits judged as player hits`, or
  `INSTALL FAILED: _G.<name> missing` when a global is absent.

**xrRazom: the swap is blanket, with enumerated declines.** Most before-hit handlers are world-facing
and become correct under it, so a future mod in the idiom defaults to correct. The swap fixes gates,
not where effects land: a player-personal handler (skill XP, belt perks, tutorial flags, a crime bit)
would write the host's state, so `xrr_patch_skills`, `xrr_patch_pba`, `xrr_patch_npe_tutorial`,
`xrr_patch_rostok_peace_zone` and `xrr_patch_nta` decline on the host, and the peer applies its own
through `raise_before_hit` (mechanism in
[npc_mirror_sync.md](../guides/npc_mirror_sync.md#player-owned-hit-perks)). Re-audit the before-hit subscribers when the GAMMA
profile changes.

Known gaps:
- The post-hit binder dispatch (`npc_on_hit_callback` / `monster_on_hit_callback`) is not swapped;
  PBA, for one, gates it on `who:id() ~= AC_ID`.
- No scoped swap reaches a handler that stores the draftsman's id at hit time and classifies it later:
  GAMMA's Soulslike records `draftsman_id` at the hit and reads it at death, so a peer kill reads as
  `Other`.

**xrRazom: `XrrIsPlayerId(id)` is the co-op reading of a script's `id == 0` test.** It needs no swap:
it is true for id 0 and, in a session, for any avatar id (`xrr_patch_common.script`). `AC_ID` is the
constant 0 (`_g.script`), so a mod that writes `draftsman:id() == 0` instead of `== AC_ID` is out of the
swap's reach; such a site takes `XrrIsPlayerId` through a rewrite or a per-mod patch, as
`xrr_silent_kills.ltx` does.

### Meet, talk and conditions

**Vanilla: `xr_meet`'s manager is hardwired to `db.actor`.** `Cmeet_manager` takes distance, `see` and
the look target from `db.actor`. xrRazom extends greet and bye, `threat_na`, gtfo, commander threats and
the peer talk gate to avatars on the host (`xrRazom/gamedata/scripts/xrr_patch_meet.script`).

**Vanilla: a condlist evaluated with an avatar treats it as "the actor", with two exceptions.**
`xr_logic.pick_section_from_condlist(obj, npc, condlist)` passes `obj` to every `xr_conditions` function,
so `actor_*` conditions work on the avatar. Two do not look at their argument:
- `actor_is_safemode` returns `game.actor_weapon_lowered()`, the local player's;
- `actor_has_weapon` tests `active_item()`, and a strapped weapon stays the active item.

xrRazom patches both for avatars on the host (`patched_actor_is_safemode`, `patched_actor_has_weapon`),
reading `XrrPlayers():IsProxySafemode` and `IsProxyWeaponStrapped`. Info-portion clauses in the same
condlist still read `db.actor`.

**xrRazom: the talk gate judges a peer by its own faction.** `xr_meet.init_meet` bakes the enemy or
neutral profile once, against the host's community. `xrr_patch_meet.script` re-derives the two fields
talking depends on, `use` and `snd_on_use`, per player. `player_faction` reads the avatar's own
`character_community()` and strips an `actor_` prefix; it never calls the `character_community` global.
Known gaps:
- Greeting and animation keep the profile baked against the host.
- While the host has peers (`meet_sync_active()`), `eva_evaluate` (`xrr_patch_meet.script`) calls the
  captured `xr_meet.evaluator_contact.evaluate` first, so a mod's veto in it is honoured: GAMMA
  Perk-Based Artefacts' Phantom Pacifist (`af_star_phantom` / `af_moh_invisibility`) applies per NPC, and
  so also suppresses the NPC's reaction to peers. Only when the original reached `update()` does the
  wrap add vanilla's remaining gates (the `gtfo` and commander-threat checks) per peer †. The
  `process_npc_usability` wrap calls the original first as well.

### Helicopters

**Vanilla: heli AI finds targets only through `db.storage[id].object` and `db.heli_enemies`.**
`heli_combat` scans `db.heli_enemies` (filled by `db.add_enemy`) and resolves each id through
`db.storage`. The avatar's binder, `bind_avatar` (`xrRazom/gamedata/scripts/xrr_core.script`), is
empty, so the avatar is in neither table. On the host, xrRazom registers every live avatar in both
tables every 1.5 s, and drops stale ones on disconnect (`heli_sync_proxy_targets`,
`heli_purge_proxy_targets`, `xrRazom/gamedata/scripts/xrr_callbacks.script`). GAMMA's corpse-danger path
also reads `db.storage[id].object`, so the registration stays even if helicopters stop needing it.

**Vanilla: a heli never targets a same-community non-actor.** `heli_combat:is_enemy` rejects anything
`IsStalker` / `IsMonster` refuse, so xrRazom runs it inside the `IsStalker` swap for an avatar
(`patch_combat_ignore_proxy_bypass`). The avatar then takes the non-actor branch:
- a same-community target returns false;
- any other target must carry `db.storage[id].heli_enemy_flag`, which `bind_heli.heli_binder:on_hit`
  sets on whoever hits the heli.

Only `AC_ID` reaches the actor branch, and that branch refuses a same-community actor too. So a peer of
the heli's own faction never draws its fire, exactly as the local player would not.

**Vanilla: `actor_always_enemy` is read in the actor branch alone.** A heli section with it (vanilla's
two Monolith helis, New Tasks' Skyfall heli) fires on the actor on sight; anyone else must have hit it
first. **xrRazom:** for such a heli the wrapper runs `is_enemy` under the avatar's full identity
(`XrrPlayerIdentityCall`), so the avatar takes the actor branch and gets the player's verdict. Other
helis keep the `IsStalker` swap, because the actor branch reads the pstor `heli_enemy_flag`, while
`heli_binder:on_hit` flags an avatar in `db.storage`. Tested on the Skyfall heli; the Monolith helis
not run. †

### Anomalies

**Vanilla: an anomaly activates only for stalkers, monsters and bolts.**
`_G.CCustomZone_BeforeActivateCallback` (`_g.script`), called by `CCustomZone::shedule_Update` for every
living object in its zone every tick, sends `anomaly_on_before_activate`; a `false` marks that object
`zone_ignore`, and a zone whose every object is ignored never wakes. `bind_anomaly_field.anomaly_on_before_activate`
sets `ret_value = false` for anything that is not `IsStalker`, `IsMonster` or `clsid.obj_bolt`, and for a
dead stalker or monster. The avatar feels zones the way the player does, so it reaches this gate.

**Vanilla: listeners that add NPC rules tell the player by id.** The companion
`aaaa_script_fixes_mp.anomaly_on_before_activate_pathfinding` exempts `AC_ID` and vetoes a live stalker
or monster until it is 1.1 m inside the zone's radius. NPC Die in Anomalies
(`zz_priler_nda_main.on_anomaly_before_activate`, not in GAMMA) exempts id 0 and vetoes a stalker its
combat-only, standing/walking, kill-cap or rank immunity covers. An object that passes `IsStalker` with
any other id takes these NPC rules.

**xrRazom: an avatar gets the player's verdict.** xrRazom wraps the callback
(`patch_anomaly_before_activate_proxy_bypass`): for an avatar it returns `alive()` without sending the
callback. Zone state is the host's ([anomaly zones](../guides/world_sync_objects.md#anomaly-zones)), so
a veto there would keep the zone idle for that peer on both machines. Zone damage is local, so on the
peer every listener still judges the peer's own actor.

Two further gates, `CAI_Stalker::feel_touch_contact` and `feel_touch_on_contact`
(`ai/stalker/ai_stalker_feel.cpp`), apply only to `CAI_Stalker`s; see
[anomaly gates for AI stalkers](mirror-npcs.md#anomaly-gates-for-ai-stalkers).

**Vanilla: finding zones near a point.** `CObjectSpace::GetNearest(list, point, range, ignore)`
(`xrCDB/xr_area.cpp`) queries the spatial tree for `STYPE_COLLIDEABLE` objects in a box of half-size
`range` and keeps those whose bounding sphere intersects the query sphere, so a large field is found
from anywhere inside it, however far its centre is. `Feel::Touch` and so the HUD's zone list use the
same call. `CObject::cast_custom_zone()` picks the zones out of the result.
`CCustomZone::CalcDistanceTo(P, dist, radius)` (`CustomZone.cpp`) gives the distance to the nearest
shape's centre and that shape's radius (R_ASSERTs a shape collision form); `Power(dist, radius)` is
`max_start_power × (1 − attenuation × (dist / (radius × effective_radius))²)`, zero outside the
effective radius. A radiation field's power is per second of exposure: `CRadioactiveZone::Affect`
hits with a tenth of it every 0.1 s. The kind of zone is its `hit_type` (`GetHitType`); vanilla's
`shock` zones are the electric mines, `fireball_electric_zone`, `generator_electra`,
`generator_dust_static` and `zone_no_gravity`.

**Vanilla: radioactive ground is a material.** `CActorCondition::GetInjuriousMaterialDamage` reads
the `fInjuriousSpeed` of the material under the actor's movement character
(`CPHMovementControl::injurious_material_idx`); the HUD divides it by `radio_zone_max_power`
(`actor.ltx`, 0.055) for its radiation bar, while zone power goes into that bar undivided (the
division is commented out in `CUIHudStatesWnd::UpdateZones`). Getting into a vehicle destroys that character
(`DestroyCharacter`, from `CActor::use_HolderEx` and `on_vehicle_attached`) without deleting it, so the index
keeps its last value while the actor is seated.

## Hits

The **draftsman** is the hit's attacker as Lua sees it (`shit.draftsman`; `SHit::who` in C++).

**Vanilla: the `SHit` constructors zero `weaponID`.** Both constructors in `Hit.cpp` set
`weaponID = 0`, and id 0 is the actor (`AC_ID`, `_g.script`), so `level.object_by_id(shit.weapon_id)`
on such a hit is the actor, not a weapon: a handler that reads the weapon takes the actor for one. For
example, GAMMA's `grok_actor_damage_balancer.actor_on_before_hit` reads the weapon of a `fire_wound`
this way. A relayed bullet whose id does not resolve to a weapon lands as raw main-health damage, and
Body Health System's limb damage never runs.

**xrRazom: every hit relay carries the sender's real `weaponID`**, in `XrrHitWire`
(`core/xrr_hit_wire.h`; `to_shit` sets `h.weaponID`).

### Before-hit callbacks run on both machines

**xrRazom: a peer's hit on an NPC raises before-hit listeners on both machines.** The steps:
1. On the peer, a mirror's `CAI_Stalker::Hit` (`ai/stalker/ai_stalker_fire.cpp`) or `CBaseMonster::Hit`
   (`ai/monsters/basemonster/base_monster.cpp`) calls `xrr_on_mirror_hit` (`net/xrr_rpc_npc_hit.cpp`)
   and returns. This happens before the mirror's invulnerability gate, and for corpses too (the host
   shoves the real ragdoll).
2. `xrr_on_mirror_hit` runs only for a hit whose `who` is the local actor. It calls `raise_before_hit`,
   which fires `_G.CAI_Stalker__BeforeHitCallback` or `_G.CBaseMonster__BeforeHitCallback` on the mirror
   with a `CScriptHit` of the hit. That is the hitter's half: impact FX, perks, XP.
3. The peer then discards the `CScriptHit`. The original hit goes on the wire, with the damage scales the
   peer's listeners declared (`HitScales`), which the host applies around its `Hit()`. Every other
   mutation and every veto is the host's.
4. The peer sends `PEER_NPC_HIT` to the host.
5. On the host, `xrr_handle_peer_npc_hit` rebuilds the hit with the peer's avatar as `who` and calls
   `target->Hit()`. The host's before-hit listeners then run under the peer's identity
   (`patch_before_hit_identity_swap`, see [the identity swap](#the-identity-swap)).
6. If the hit applied, the host answers `PEER_NPC_HIT_ECHO`. The peer lowers the mirror's health (never
   to zero) and raises `eHit` on it (`xrr_handle_peer_npc_hit_echo`).

**xrRazom: on the peer, before-hit runs with the peer's own actor as draftsman.** The draftsman is
id 0 on that process, so every literal `id() == 0` player test passes there. A stalker mirror also runs
its own vision and memory (see [Mirror NPCs](mirror-npcs.md#mirror-npcs)), so `see()` and `best_enemy()` give a real
local verdict, independent of the host's. A victim-side decision with side effects therefore leaks
through the peer's `raise_before_hit` seam. For any before-hit consumer, trace both machines: the host
under the identity swap, and the peer through `raise_before_hit`.

Example: base-game silent kills would credit a kill on a mirror the host never killed, so
`xrr_patch_silent_kills.script` turns `gameplay_silent_kills` off on a peer. The accepted misses of the
peer-side seam are listed in
[npc_mirror_sync.md](../guides/npc_mirror_sync.md#known-gaps).

**Vanilla (GAMMA): Ballistics Overhaul (GBO) applies a player's damage to an NPC inside before-hit.**
`grok_bo.script`'s `npc_on_before_hit` writes `npc:set_health_ex(...)` and then sets
`shit.power = 0.0001`. (In the GAMMA profile the winning copy is the one Close Quarter Combat ships;
both copies do this.) So never relay a hit after a before-hit listener has mutated it: the host would
apply the damage twice. On the peer, the same listener's `set_health_ex` on a mirror is refused
([scripted health writes](#scripted-health-writes-and-death)). When the write kills, GBO calls its
`PBA_odc` perk dispatch in the same Lua frame, ahead of the engine's queued death (see
[alife-objects-ids.md](alife-objects-ids.md#ownership-and-events)).

**Vanilla (GAMMA): Close Quarter Combat's multihit fix vetoes a player's hit on an NPC.**
`momo_multihit_fix.script` wraps the GBO and damage-balancer before-hit functions and sets
`flags.ret_value = false` for the second bone one bullet hits. It is the only enabled GAMMA mod known to
veto such a hit (not re-verified across the whole mod list).

### Invulnerability and relayed hits

Vanilla's per-creature `invulnerable` flag and xrRazom's ownership of it on the peer are in
[alife-objects-ids.md](alife-objects-ids.md#ownership-and-events).

**xrRazom: the host judges a relayed hit's invulnerability against the hitting peer.** The flag encodes
`actor_true_enemy` against the host's actor only. So in `xrr_handle_peer_npc_hit`:
- When the target is invulnerable and `is_relation_enemy(avatar)` holds, the host lifts the flag with
  `set_invulnerable_direct(false)` for that one `Hit()`, and restores it if the target survives.
- When the target is invulnerable and the avatar is no enemy, a monster's hit is dropped on arrival. A
  stalker's still goes through `Hit()`, because a stalker runs its before-hit listeners ahead of its
  invulnerability gate.

Only the relation clause of `actor_true_enemy` is replicated this way, not its `death.killer` clause.

### Hit and death order

**Vanilla: death is a queued event.** `Hit()` applies health and calls `KillEntity`, and `Die()` runs
later ([alife-objects-ids.md](alife-objects-ids.md#ownership-and-events)). Consequences for a relayed
hit:
- The host can test lethality right after `target->Hit()` returns, with `!g_Alive()`.
- `xrr_handle_peer_npc_hit` sends the echo before `xrr_on_entity_die` sends `NPC_DIED`. So the peer's
  echo handler parks a lethal hit's health at `EPS`, because `NPC_DIED` calls `Die()` only on a mirror
  still alive. The last echo a peer gets for a stalker is its lethal hit.
