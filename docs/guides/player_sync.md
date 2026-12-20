# Player sync: how another player's body is fed

This guide describes how each player's body reaches the other machines and is kept current:
- the messages that carry a player's movement, gear, weapon use, gestures and death;
- how a join seeds them, and how the receiving body applies them;
- the main hazard of the design: the body is a `CActor`, but it is not the player;
- how the host keeps a player's progress, faction and disguise;
- the wounded-and-rescue feature.

What the other players see on their HUD and map is in [coop_ui.md](coop_ui.md).

Engine facts about the body itself are in [actor-and-avatar.md](../engine/actor-and-avatar.md): what
`CXrrPeerAvatar` overrides, the real inventory it holds on the host, local-view landmines in `CActor`
code, weapon replay, torso animation, class tests and the identity swap. Clip, camera and attachment
traps are in [animation.md](../engine/animation.md) and [rendering.md](../engine/rendering.md). This guide links there
instead of repeating them. How the host's world reaches a peer is in
[world_sync_overview.md](world_sync_overview.md); players are not rows there.

Where files live:
- `core/`, `net/`, `sync/`, `mirror/`, `player/` and `ui/` are under `src/xrGame/xrRazom/`.
- A bare engine file (`Weapon.cpp`, `Missile.cpp`, `Actor_Network.cpp`) is in `src/xrGame/`.
- A `*.script` is in `xrRazom/gamedata/scripts/` unless it is named as vanilla.
- An OMF named without a path is in `xrRazom/gamedata/meshes/actors/modded_stalker_animations/`.

## Contents

- [The model](#the-model)
- [The registry](#the-registry)
- [The channels](#the-channels)
- [Join seeding](#join-seeding)
- [How the avatar applies state](#how-the-avatar-applies-state) — movement and interpolation, flags and
  stance, equipment, weapons and throws, gestures, the outfit change, phased gestures and the loot kneel,
  emotes
- [A CActor is not the player](#a-cactor-is-not-the-player) — the guard idioms, literal player ids,
  a GAMMA triage rule
- [The player's record](#the-players-record) — PeerDb, health and vitals, rank and reputation, the
  PDA ranking, statistics
- [Faction, goodwill and disguise](#faction-goodwill-and-disguise)
- [Wounded and rescue](#wounded-and-rescue) — the flow, arming, the downed player, exit, rescue, the
  messages, the rescuer's view, the session rules
- [Decisions that stand](#decisions-that-stand)
- [Known gaps](#known-gaps)
- [Where the code lives](#where-the-code-lives)
- [Log lines](#log-lines)

## The model

**Each player is one `CXrrPeerAvatar` on every other machine.** The host spawns an avatar for each
peer. A peer holds an avatar for the host's actor and one for every other peer, never one for itself.
The avatar is a `CActorMP` → `CActor`, so the engine's own remote-actor path animates it
(`shedule_Update`'s non-control branch, `make_Interpolation`, `g_SetAnimation`). xrRazom feeds that
path; it does not copy it.

**The owner is the authority for its own player.** Each machine sends the state of its own actor.
The host relays a peer's state to the other peers. Health, death, wounded state, rank, reputation and
statistics are decided by the machine whose player it is. The host decides what its world decides:
NPC hostility, disguise exposure, faction relations, goodwill, and the missiles a player throws.

**The host keeps every peer's record.** PeerDb (`player/xrr_peer_db.*`) holds what a peer must get
back after a rejoin or a level change: gear, inventory, health, rank, reputation, money, statistics,
condition, faction, disguise. It is saved beside the host's save (`<save>.xrr_peers`). A peer has no
save of its own, so this record is the only memory of its player. How fresh PeerDb's pstor and m_data
copies are at a save or a rejoin is in [session_lifecycle.md](session_lifecycle.md#actor-pstor-and-m_data).

## The registry

**`XrrPlayerDummyRegistry` maps each player's netid to its avatar's id.** Every machine holds the
avatar at the host's id: `avatar_id(netid)` is the lookup, and `ids()` is the set of avatar ids. `XrrNetManager::register_player_dummy(peer_netid, id)` fills it;
code reads it through `mgr->dummies()`.
- On the host, the avatar is spawned at `CLIENT_READY` (Lua `OnClientReady` in `xrr_net_server.script`
  → `player/xrr_peer_proxy.cpp`) and registered at its spawn id.
- On a peer, the host's and the other peers' avatars arrive in the online bulk, and the drain
  registers them.
- The host's own actor is id 0, and id 0 reads as each receiver's own actor. So its avatar goes out
  under a minted wire id (`host_actor_wire_id`, `player/xrr_peer_proxy.cpp`).
- `dummies().avatar_id(netid)` returns `u16(-1)` for "no avatar". `xrr_proxy_host_avatar_host_id`
  turns that into 0 and Lua's `XrrPlayers():PeerAvatarId` into `-1`.
- The host dictates the class: the section travels in the spawn row, and every avatar uses
  `AVATAR_SECTION` (`[xrr_avatar]`, `player/xrr_peer_proxy.cpp`), whatever its faction.

From Lua, `XrrPlayers():IsPlayerDummy(id)` takes the local object id: pass `obj:id()`.

## The channels

All rows are in the "Player sync" section of `net/xrr_msg_table.h`. Most receivers are in
`net/xrr_rpc_player_sync.cpp`, which hands each message to `player/xrr_peer_avatar.cpp`. The senders
are spread out: `player/xrr_player_sync.cpp` (state, equipment, death, push),
`net/xrr_rpc_player_sync.cpp` (weapon edges, gestures), `XrrNetManager::take_actor_shots` (shots),
`sync/xrr_grenade_send.cpp` (throws), `net/xrr_rpc_npc_hit.cpp` (avatar hits, both ways) and
`net/xrr_item_intent_send.cpp` (item intents).

| Message | Lane | Route | Carries |
|---|---|---|---|
| `PLAYER_STATE` | unreliable | owner → host → others | Pose, health, flags, movement word, lean, radiation, physics slice, upstream lag |
| `PLAYER_EQUIPPED` | reliable | owner → host → others | Visual, armor, weapon, slot, addons, hand-device item id, fire mode, launcher mode, lights, helmet, item ids, worn-light item id |
| `WPN_STATE_EDGE` | reliable | owner → host → others | One state edge of the held item |
| `ACTOR_SHOTS` | reliable | owner → host → others | Exact shell count this tick, plus the fire ray |
| `PLAYER_GRENADE_THROW` | reliable | thrower → host → all | Launch origin and velocity; the host mints the missile |
| `PLAYER_DIED` | reliable | owner → host → others | The only death of an avatar |
| `PEER_ACTOR_HIT` | reliable | hitter → host → victim | A hit on an avatar, applied by its owner |
| `PEER_ANIM` | reliable | owner → host → others | Item use, instruments, gestures, phased edges, cancel |
| `PEER_PUSH` | reliable | pusher → host → target | A push on an idle avatar |
| `PLAYER_INVENTORY`, `REQUEST_INVENTORY`, `PLAYER_QUICKSLOTS` | reliable | peer ↔ host | Full inventory snapshot (recovery, on demand), quickslot assignments |
| `ITEM_INTENT` | reliable | mostly peer → host | Per-item reports and verbs, including drop (`XRR_INTENT_DROP`) and ground pickup (`XRR_INTENT_TAKE_GROUND`) |

**`PLAYER_STATE` is sequenced.** After the sender netid it carries a `u16` from
`XrrPlayerSyncState::state_seq`, counted over every one sent, the reliable `send_full` seed included.
`CXrrPeerAvatar::accept_state_seq` drops a sample not newer than the last one accepted, before it is
applied or relayed. This is vanilla `process_packet`'s older-stamp reject, which cannot fire here because
the avatar's buffers carry arrival times. A sample more than 64 behind is taken as the sender restarting
its count. The counter lives on the avatar, so a respawned avatar starts fresh. A stale `send_full`
seed still applies its weapon state, the only `AI_WEAPON_STATE` ever sent, and the dispatcher never
coalesces the seed away.

**`PLAYER_STATE` is a delta stream with a heartbeat.** The period is the cvar `xrr_player_sync_ms`
(default 60 ms). Every 8th tick is a heartbeat that carries the full mask
(`compute_player_delta_mask`). Between heartbeats:
- `AI_POS`, `AI_YAW`, `AI_AIM` and `PLAYER_PHYS` go every tick. The receiver arms its interpolation off
  `PLAYER_PHYS`, and that slice is coherent only beside `AI_POS`. A seated player sends no
  `PLAYER_PHYS`.
- `AI_FLAGS` also goes every tick (6 bytes), so a lost movement edge heals on the next packet. It holds
  the flag byte, slot, and a `u32` movement word whose high bits carry
  `XRR_MSTATE_WOUNDED` and `XRR_MSTATE_SEATED`. Both writers build the word with `derive_player_mstate`.
- `AI_HEALTH`, `PLAYER_RADIATION` and `PLAYER_LEAN` (torso roll) go when they pass a threshold.
- `PLAYER_VEL` goes while the actor moves and on the stop sample. It is `NET_SavedAccel`, an
  acceleration, not a speed ([local-view landmines](../engine/actor-and-avatar.md#local-view-landmines-in-cactor-code)).
- `AI_WEAPON_STATE` is sent only by `send_full` ([join seeding](#join-seeding)).

**`PLAYER_STATE` ends with its upstream lag.** The last field, after every masked slice, is a `u16` of
milliseconds the sample aged before its last hop. The owner writes 0 (`write_player_state`, both
writers). The host's relay of a peer's sample restates it in place (`relay_player_state`,
`net/xrr_rpc_player_sync.cpp`): the owner's one-way lag on the connection it came on plus its wait in
the host's queue (`xrr_msg_queue_wait_ms`), capped at `MAX_HOP_LAG_MS` (200 ms, the same cap
`gns_lag_ms` puts on one hop); the reader caps it again (`PlayerStateSample::read`). So a sample the host relays reaches a third player with the owner →
host leg counted, and one the host or a peer gets straight from its owner reads 0 †.

**`PLAYER_EQUIPPED` is polled.** The sender compares its gear every 250 ms and sends on change; a join
sends it from `send_full`. A failed send moves neither the baseline nor the force flag, so the next
poll resends, and the [outfit gesture](#the-outfit-change) follows only a sent report (`poll_equipped`) †. The device field is the id of whatever device is in the hand: detector,
binoculars or PDA. `XRR_WPN_MODE_UNSTATED` means "no fire mode". Item ids of `0xFFFF` mean an empty
slot. A packet shorter than expected is dropped whole, so it never reads as "naked". The host also
files each one into PeerDb (`capture_player_equipped`).

**`WPN_STATE_EDGE` carries what a sampled stream would miss.** Three engine sites send it, each for
the local actor's own held item:
1. `CWeapon::SwitchState` (`Weapon.cpp`, gated on `ParentIsLocalActor()` and the active item):
   `eReload`, `eBore`, `eIdle` when it leaves a reload, and knife `eFire` / `eFire2` (a knife never
   reaches `OnShot`);
2. `CMissile` (`Missile.cpp`): missile edges, with sub-state `XRR_WSE_SUB_MISSILE`;
3. the grenade-launcher flip in `CWeaponMagazinedWGrenade`: `eSwitch`, carrying the mode after the
   flip.

Gun fire never rides it (that is `ACTOR_SHOTS`), and nor does aiming (that is `FLAG_AIM`). The receiver
is `apply_weapon_edge`.

**`ACTOR_SHOTS` replays real shots.** The avatar stores the sender's ray (`set_shot_ray`), then
`fire_mirror_shells` refills the weapon and fires it through the real `kWPN_FIRE` path. The bullets do
no damage on the observer: `CShootingObject::SendHitAllowed` returns false for a remote-authored
shooter (`xrr_is_remote_authored_or_corpse`), because the damage is dealt where the shot was fired.

**Health is the owner's.** `CXrrPeerAvatar::Hit` never applies damage. It relays the hit to the owner
(`xrr_relay_npc_hit_to_peer` on the host, `xrr_send_peer_actor_hit` on a peer), and the owner's health
returns in `PLAYER_STATE`. `apply_player_state` keeps streamed health above zero, so only
`PLAYER_DIED` kills an avatar (`apply_death`). The host zeroes the peer's PeerDb health on that edge
(`handle_player_died`), because the sampled stream stops before the killing blow arrives. An edge whose
send failed is retried on each dead-actor tick until it goes (`on_local_death`); a host fan-out counts
as gone once any peer took it, so a peer whose copy failed, a closing one, gets no retry †. The `NPC_HIT_PEER` send and receive gates: [npc_mirror_sync.md](npc_mirror_sync.md#the-hosts-hits-on-a-peer).

**`PEER_PUSH` moves an idle player.**
1. **Pusher:** after 150 ms of contact with an avatar, it sends `PEER_PUSH` to that avatar's owner.
2. **Target:** it acts only if its own player has given no movement input for 30 s
   (`xrr_player_sync_is_afk`). It then applies the push as a walking force, so ordinary collision
   stops it at a wall.
3. **Everyone:** the target's own `PLAYER_STATE` carries the move.

## Join seeding

1. **Host:** right after spawning the joiner's avatar, it calls `xrr_player_sync_send_full(peer)`.
   This sends the host's own `PLAYER_STATE` and `PLAYER_EQUIPPED` to the joiner.
2. **Peer:** it answers with its own `send_full` on the first `PLAYER_STATE` that arrives with
   no restore pending (`pending_restore().has_pending()`), and again on each later one until both its
   reliable sends went (`sent_initial_full_to_host`) †. While a restore is pending its equipment
   is still empty, and empty equipment would wipe its PeerDb gear on the host.
3. **`send_full`** is reliable. It adds `AI_WEAPON_STATE`, so a joiner sees a player who is mid-reload.
   It leaves out `PLAYER_PHYS`, so the receiver hard-places the body instead of interpolating from
   nowhere.
4. **A `PLAYER_EQUIPPED` that arrives before its avatar exists** is parked by netid
   (`dummies().defer_player_equipped`). `CXrrPeerAvatar::on_mirror_setup` applies it in the setup drain.
   A live `PLAYER_EQUIPPED` clears the parked one, so the drain never replays an older snapshot over
   a newer one. The row's reach is `CONNECTED`, host and relay alike, so a change any player makes
   after the joiner's `LOAD_LEVEL` is parked the same way.

## How the avatar applies state

### Movement and interpolation

`apply_player_state` builds a vanilla net-update snapshot and hands it to `CActorMP::process_packet`
and `postprocess_packet`, which xrRazom made protected for this (`handle_player_state` drops a sample that ends short
before it applies or relays anything). It then does the four things vanilla's `M_CL_UPDATE` handler does, because the RPC path bypasses that handler (its call sites in
`Level_network_messages.cpp` are gated on `OnClient()`, which is false on every xrRazom machine;
[the game type stays single](../engine/networking.md#the-game-type-stays-single)):
1. **`Level().UpdateDeltaUpd`.** It is the only writer of `lvInterpSteps`. Without it the interpolation
   window is zero, and every correction is a near-snap (stutter and teleports at 100 ms ping).
2. **A pinned window.** Adaptive interpolation (`net_cl_interpolation 0`) measures one process-wide
   update spacing, and several interleaved avatar streams halve it. So when adaptive mode is on, the
   avatar pins the default fixed window (`Level().SetInterpolationSteps`). Vanilla declared
   `SetInterpolationSteps` but never defined it; xrRazom gave it a body. Do not remove the pin.
3. **`Level().SetNumCrSteps`.** It is the only setter of `m_bNeed_CrPr`. Without it client-side
   prediction never runs and the body freezes. The step count comes from the lag, at least 1: the
   one-way lag of the connection the packet arrived on (`gns_lag_ms`) plus the packet's upstream lag,
   which is non-zero only on a relayed sample. The host reads the owner's upstream field and ignores
   it: the owner's own link is the sample's only hop there. The count is level-wide:
   `CLevel::SetNumCrSteps` keeps the largest asked before the next `make_NetCorrectionPrediction`.
   That pass freezes the physics world and steps only the bodies it unfreezes, that many times, so
   the cost follows the unfrozen bodies, not the whole world. That is why each hop's share is
   capped.
4. **`Level().AddActor_To_Actors4CrPr`.** The pass rewinds by the largest count asked, and only this
   list activates an actor that asked for fewer on its own step inside the pass.

It also refreshes `NET_Last` on every packet (the join seed ships no physics slice) and normalizes
the wire torso yaw (the sender's camera yaw is unbounded). The movement word is applied as sent.
A seated avatar is never placed, because the car holds its body.

**The sender's body yaw is `-r_model_yaw`.** `derive_body_yaw` reads `CActor::xrr_model_yaw()`. It must
not read `Direction()`: that carries `g_Orientate`'s strafe lean, which the receiver's own
`g_Orientate` adds again, so a strafing player would turn twice as far.

**Testing under bad networks:** `xrr_net_sim <lag_ms> [loss_pct] [reorder_pct] [reorder_ms]`, or
`xrr_net_sim off` (`net/xrr_transport.cpp`). Run it on one machine only, because the effects stack.
Lag is per direction. Reorder is what causes jitter; constant lag alone does not reproduce stutter.
The command prints the values it reads back from the transport (-1 where the transport reports none)
and warns when a value is rejected; that line shows whether the Steam transport honours it. It is a
raw console command (`CCC_XrrNetSim`), never saved.

### Flags and stance

The avatar reads three bits of the `AI_FLAGS` byte; the others have no reader on it.
- **`FLAG_STRAPPED`:** a slung weapon (below).
- **`FLAG_SAFE`:** writes `m_bSafemode` directly. `set_safemode` would reach `g_player_hud` and Lua
  callbacks, which are the observer's own.
- **`FLAG_AIM`:** `CWeapon::xrr_set_zoom_state`. `OnZoomIn` would touch screen DOF, night vision and
  HUD globals; `OnZoomOut` and `UpdateZoomParams`, which the flag opens, skip them for a remote-authored parent
  ([landmines](../engine/actor-and-avatar.md#local-view-landmines-in-cactor-code)). It drives both the rifle aim pose and the detector's `aim_0`.

**A slung weapon stays the active item.** The sender reports `NO_ACTIVE_SLOT`, and
`apply_player_state` skips its slot activation while `FLAG_STRAPPED` is set. The flag
plays a timed holster or draw gesture (`apply_strap_transition`, 700 ms holster, 600 ms draw), then
sets `strapped_mode`, which poses the body empty-handed. `CXrrPeerAvatar::g_WeaponBones` returns the
weapon's `strap_bone0/1`, cached per weapon id, or the hand bones when the skeleton lacks them.

**An unarmed or lowered actor stands relaxed.** `xrr_relaxed` in `CActor::g_SetAnimation` picks relaxed
legs and a lowered-arm torso in the normal stance (not crouch or climb) with no active item, safe mode, a slung
weapon or binoculars not zoomed ([animation](../engine/actor-and-avatar.md#animation)). It runs on every
actor, solo included (see [Decisions that stand](#decisions-that-stand)).

### Equipment

`apply_equipped`:
1. `ChangeVisual` to the wire visual. `CCustomOutfit::ApplySkinModel` skips avatars, so the wire is the
   only source of the body model.
2. `reconcile_worn_gear` slots outfit, helmet and torch by id
   ([what the avatar carries](../engine/actor-and-avatar.md#what-the-avatar-carries)), and holds the
   hand device by id (below).
3. `MirrorRegistry::ensure_weapon` puts the weapon in the hand by id.
   `PLAYER_STATE`'s slot goes through `reconcile_drawn_weapon`, as an NPC mirror's does, so a pending
   arm keeps the slot until its weapon lands. An arm that timed out keeps its `m_weapons` entry for a
   late item but no longer owns the slot: the stream's slot applies.
4. The fire mode, and a silent `SetGrenadeLauncherMode`. That serves both as the join seed and as a
   backstop for a lost or refused `eSwitch` edge.

**A lit head torch comes back after a gear restore.** `PLAYER_EQUIPPED` carries
the torch-slot id and a lights mask (`XRR_LIGHT_HEAD_TORCH`, `player/xrr_player_sync.h`); the avatar
lights its torch from it. On the peer's own actor, `XrrPendingRestore` calls Lua
`xrr_restore_head_torch` (`xrr_callbacks.script`) once the restore settles, which goes through
`item_device.toggle_torch` so the device binder keeps it on.

**The hand device is the real item, attached to a bone.** `reconcile_held_device`
(`player/xrr_avatar_detector.cpp`) finds the item `PLAYER_EQUIPPED` names in the avatar's inventory and
attaches it through the engine's own `CAttachmentOwner`, the mechanism vanilla stalkers use for these
sections. `CXrrPeerAvatar::can_attach` admits that id, because the actor's `attachable_items` list
names torches only and the belt rule in `CAttachableItem::can_be_attached` refuses a slot item. It
admits it only once `hold_device` has chosen to attach it, never for binoculars or a missing bone:
vanilla's other `attach` callers (`CActor::OnItemDropUpdate` after any drop, `OnItemSlot`) would
attach those too, and release would never detach them.
- **Placement:** `attach_bone_name` (else `bip01_l_hand`), with `xrr_hand_offset_pos` / `_rot`
  (`mod_system_xrr_attachments.ltx`) over the item's `attach_*` rows, written through
  `CAttachableItem::xrr_set_attach`. A drop or release restores the item's own rows
  (`load_attach_position`), so an NPC that later attaches it gets its own placement. A section with
  no `attach_*` rows keeps the avatar's placement, which nothing reads: vanilla never attaches such
  an item. A bone the avatar's skeleton lacks is refused before the attach: the attachment callback
  indexes it unchecked.
- **A ruck move detaches it:** `CInventoryOwner::OnItemRuck` detaches and `CCustomDevice::OnMoveToRuck`
  puts the light out. The next reconcile (any `PLAYER_EQUIPPED` or item arrival) holds and lights it
  again; until then it is not shown. †
- **The device stays inert:** `CCustomDevice::UpdateCL` returns for any parent but the local player,
  and a device never switched on runs no detection.
- **Light:** a held `CFlashlight` (glowstick, hand flashlight) lights with its own lights: beam,
  omni fill, glow, colour animator and flicker. Its first-person path places them on the HUD fire
  point and puts them out off the HUD, so `CFlashlight::UpdateCL` takes a remote-authored parent
  through a gated branch that places them on the attached item's `XFORM`.
  `CFlashlight::xrr_switch_avatar_light`, driven by `XRR_LIGHT_HAND_LIGHT`, switches them. Lit, it
  clears the local player's volumetric scale (`set_is_playerlight`) and HUD mode, and keeps a shadow
  only on a spot; switched off, it restores what `net_Spawn` set.
- **Binoculars** are held, not attached: their model is the weapon channel's. The torso pose class
  (`XrrDeviceTorso::classify`) reads the real item's section.
- A late item holds from its `OnItemTake`. †

**A light worn outside every slot rides as an item id.** Some mods light an item the
actor wears with a first-person script light only: Wearable Devices takes a glowstick
on the bracer out of the detector slot. A mod patch states the lit item's id every
500 ms through `XrrPlayers():SetWornLight` (`xrr_patch_wearable_devices.script`, by
WD's own lit rule: mounted, charge at or above `power_critical`, no exoskeleton). The equip
poll ships it as `PLAYER_EQUIPPED`'s last field, `0xFFFF` for none. The item is a real
one in the avatar's inventory, like the worn slots' items: `reconcile_worn_light`
(`player/xrr_avatar_detector.cpp`) runs inside `reconcile_worn_gear`, so a late item
lights from its `OnItemTake`. It builds a shadowless point light from the item's
`light_section`, read like the hand device's, and `UpdateCL` keeps it on
`bip01_l_forearm`. No glowstick model is shown on the avatar's arm. The id is not filed
into PeerDb: the wearer's own m_data rider puts the glowstick back on after a rejoin,
and the next poll states it again. †

**The sender reports the weapon the avatar should show, not the raw active item.** An actor holsters
to fists, so `resolve_avatar_weapon` reports the last in-hand slot as slung, shows the incoming weapon
during a switch, and never treats a PDA or an animation item as held (`avatar_can_hold`). Every
channel that ships the weapon goes through `xrr_resolve_avatar_weapon_view`. `ActiveItem()` alone
diverges from what the avatar can show.

### Weapons and throws

Rocket attach, knife swings, misfires, the shared missile and weapon state enum, and launcher-mode
edges are in [replaying weapons on the avatar](../engine/actor-and-avatar.md#replaying-weapons-on-the-avatar).

**A reload edge runs the real reload where it can.** `CXrrPeerAvatar::apply_weapon_state` runs a
magazine weapon's own `OnStateSwitch(eReload)` (its safe-mode tail is `ParentIsLocalActor`-gated). A
tri-state weapon (`IsTriStateReload`) gets a raw `SetState(eReload)` and one
`CWeaponMagazined::xrr_play_reload_sound`: `CWeaponShotgun::OnStateSwitch` is an ammo machine the
avatar cannot feed, and it fires a no-ammo callback per shell. The edge is skipped mid slot switch.

**A thrown grenade is minted once, on the host.** `PLAYER_GRENADE_THROW` carries the launch origin and
velocity. The host spawns the missile and relays the throw to every ready peer, the thrower included. Each
machine re-launches it with `CMissile::peer_activate_throw` (`Missile.cpp`, from
`drain_pending_grenades`). The host's copy is authoritative; its flight reaches the others through the
physics stream.

**The re-launch exempts the thrower from contact.** The throw starts at head height, inside the
thrower's own capsule. `peer_activate_throw` takes the `initiator_id`, resolves it to a
`CPhysicsShellHolder` and passes it to `set_CallbackData`, as vanilla `activate_physic_shell` does.
Without the exemption the grenade is pushed out of the thrower's body at spawn, and every throw lands
slightly off.

**A thrown bolt flies like a grenade; the bolt in the hand is local.** `CBolt::Throw` on an avatar
plays the pose only (`Bolt.cpp`); the flying bolt comes from `PLAYER_GRENADE_THROW`. It has its own
`xrr_is_remote_authored` early-out, because its body (the fake-missile respawn, `m_thrown`) runs before
it chains to `CMissile::Throw`. The bolt held for the gesture is never replicated: each machine mints
its own (`mint_local_bolt`). `drive_throw_pose` is only a fallback swing for a throw with no edge.
The bolt items themselves are in [item_sync.md](item_sync.md#bolts).

### Gestures

**`PEER_ANIM` plays item use and instruments.** The owner sends it; the host fans the raw packet out to
everyone except the sender. Flags: `0x08` cancel, `0x10` a full-body clip played as a torso overlay
(`player/xrr_peer_avatar.h`); `0x40` a phased edge and `0x80` its confirm (`XRR_PEER_ANIM_*`,
`player/xrr_phased_gesture.h`). The senders also set `0x01|0x02` (and `0x04` for a loop), which no
receiver reads; full body or torso comes from the clip's bone part. The avatar plays it with `play_use_anim` and attaches a
hand prop with `ensure_prop`. Consumable use starts in C++ (`xrr_on_actor_item_use`, from
`CInventory::Eat`).

**A full-body clip is held for its wire duration plus 200 ms** (`m_xrr_full_body_end_ms`), through
`CXrrPeerAvatar::xrr_full_body_motion`, which `g_SetAnimation` consults before the wounded crawl. The
`0x08` cancel drops the prop, the torso overlay and the full-body override. The sibling hook
`CXrrPeerAvatar::xrr_head_motion` gives a talking avatar its mouth
([voice_chat.md](voice_chat.md#mouth-movement)) †.

**The use clip's torso latch is released at its deadline, unconditionally.** `m_bAnimTorsoPlayed` is
also released on cancel and when a full-body clip supersedes it (`play_use_anim`). Any override that
presets the torso motion (the wounded crawl, a ladder climb, a mounted gun) would otherwise strand the
latch and pin the torso for good.

**A gesturing body lowers its hands.** `CActor::m_xrr_gesture_playing`, set while a full-body gesture
or a torso overlay runs, turns off the spine and shoulder aim bend and hides the in-hand world model
unless it is a strapped weapon (render only;
[visuals and attachments](../engine/rendering.md#visuals-and-attachments)).

**The avatar's motions come from the OMFs in `modded_stalker_animations/`,** which load after the
stalker bank and shadow its clips ([full-body gestures](../engine/animation.md#full-body-gestures)).
xrRazom ships `xrr_proxy_player.omf` (the general set), `xrr_wounded.omf` (the crawl),
`xrr_leer_rescue_anims.omf` (the rescue kneel), `xrr_leer_search_anims.omf` (the loot kneel),
`xrr_leer_outfit_anims.omf` (the outfit change) and `xrr_leer_emote_anims.omf` (the emotes).
The hand-device torso machine is in
[animation](../engine/actor-and-avatar.md#animation).

**xrMPE's aim clips are fidgets under vanilla names.** xrMPE's `stalker_animation_new.omf` files a
401-frame idle fidget as `*_aim_0` / `aim_1`. Vanilla `STorsoWpn` plays `aim_1`–`aim_3` as the plain
unzoomed hold (`ActorAnimation.cpp`), so a held item would fidget. Our OMF overrides the bolt slot's
`norm_torso_6_aim_0`–`3` with GAMMA's calm hold. The same fidget also sits under the knife, artefact,
crouched-rifle and crouched-unarmed names, and the PDA's `norm_torso_pda_aim_0/1`. None of these is
visibly affected; the PDA pose comes from the device machine.

### The outfit change

**Changing outfit plays Leer's `xrr_leer_outfit` as a torso overlay.** The sender
(`poll_equipped` in `player/xrr_player_sync.cpp`) sends it with `xrr_player_send_anim_torso_item` (flag `0x10`, the
clip's duration) on an outfit change that is not a resync, while alive and not seated. The own body
plays it from `CCustomOutfit::OnMoveToSlot` / `OnMoveToRuck` → `xrr_on_outfit_worn_changed`, solo too,
unless a join restore is pending or the actor is seated or dead: it resets the local phased gesture and
calls `CActor::xrr_play_torso_overlay`. `g_SetAnimation` checks its deadline, and a visual change stops
it (`Actor_Network.cpp`).

### Phased gestures and the loot kneel

**A phased gesture is a clip family the receiver sequences.** The sender sends only edges; the body
runs every transition on the clip-end signal
([full-body gestures](../engine/animation.md#full-body-gestures)). A base with no `_idle` but a clip of
its own name is a single clip, played as an `OUT`. The loot kneel and the [emotes](#emotes) use it.
`xrr_leer_search_anims.omf` holds `xrr_leer_search_in`, `_idle` (looped), `_action`, `_out` and
`_action_out`, full-skeleton, at authored speed; a speed change goes in the OMF's `spd`. Its
`root_stalker` is at identity, as in vanilla clips, so a re-export must keep the armature unrotated.

**The wire** is `PEER_ANIM` with the base name as `motion`: `0x40` ENTER, `0x40|0x80` CONFIRM,
`0x40|0x08` EXIT (`xrr_phased_flags`); duration and item are unused, and an emote's ENTER
carries its sound. A lost EXIT leaves the body kneeling until its next move, death or gesture, never
locked.

**The receiver** (`XrrPhasedGesture`, `player/xrr_phased_gesture.*`) has phases `NONE`, `IN`, `IDLE`,
`OUT` and one pending exit:
1. ENTER from `NONE` or `OUT`, or for another base, resolves the clips (`ID_Cycle_Safe`; a base with
   neither `_idle` nor a single clip is skipped and logged) and starts `IN`, or `IDLE` when `_in` is
   missing or the wire word has `mcCrouch`; a single clip starts `OUT`. For the same base, ENTER during
   `IN` clears a pending exit and during `IDLE` is ignored.
2. CONFIRM or EXIT from `IDLE` starts `OUT`; during `IN` it is the pending exit (CONFIRM wins). `IN`
   ending starts the pending exit, or `IDLE`. EXIT during `OUT`, or a second one during `IN`,
   releases at once †. Either edge for a base that is not playing is ignored.
3. Standing, CONFIRM plays `_action_out` and EXIT `_out`. Crouched, CONFIRM plays `_action` and
   releases into the crouch; EXIT releases at once.
4. It releases when `OUT` ends, the visual changes (motion ids belong to the visual),
   `XRR_MSTATE_WOUNDED` arrives (the kneel would hide the crawl), or the wire word moves once armed
   (armed at the first still frame or at `IN` end). The wire word, because `g_cl_ValidateMState` clears
   the avatar's own `mstate_real` against a wall. `apply_death` and any non-phased `PEER_ANIM` reset it.

`play_use_anim` routes a phased edge ahead of its cancel branch, so `0x08` on a phased set is EXIT; while
active it stops the torso overlay and the deadline full-body override. The own body runs the same
machine: `XrrPlayers():SendPeerGesture(base, edge)` sends the edge and applies it to
`XrrPlayerSyncState::local_gesture`, which `CActor::xrr_full_body_motion` reads through
`xrr_local_full_body_motion`. It resets outside a session, when dead, or when the outfit-change overlay starts.

**The sender** is `xrr_loot_gesture.script`, in a session only:
- **Corpse or stash:** `GUI_on_show("UIInventory")` in loot mode sends ENTER for a box whose origin is
  at most 0.6 m above the feet (`MAX_KNEEL_BOX_HEIGHT`) or a dead `IsStalker`; a companion's inventory
  never kneels. Its own `ActorMenu_on_mode_changed` handler sends EXIT on close.
- **Mutant:** `monster_on_actor_use_callback` (past `bind_monster`'s knife gate) sends ENTER, and
  `GUI_on_show("UIMutantLoot")` again, since a peer's UI opens after the host round-trip. A wrap of
  `ui_mutant_loot.UIMutantLoot.Loot` sends ENTER if the UI is not shown (Redone's `auto_loot_all`),
  compares the summed `self.loot` counts around the call, and sends the terminal edge if the UI closed;
  `GUI_on_hide` outside `Loot` sends it on cancel. Terminal is CONFIRM if something was looted, else
  EXIT.
- ENTER is deduplicated within one frame, because a mutant use without a UI sends no terminal edge.

### Emotes

**An emote is a phased gesture the player picks from a wheel.** The `xrr_emote` bind (`kXRR_EMOTE`,
unbound by default) opens `UIEmoteWheel` (`xrr_emotes.script`) while held. A pick calls
`XrrPlayers():PlayEmote(base, sound)` → `xrr_emote_start` (`player/xrr_emote.cpp`), which applies ENTER to
the own body, sends it, and plays the sound. The clips are Leer's, in `xrr_leer_emote_anims.omf`: eight
single clips, and `xrr_leer_sit_squat` and `xrr_leer_fright` as families. It also holds
`xrr_leer_sit_in/_idle/_out` and `xrr_leer_pull_up`, which no wheel entry uses.

**The wheel opens** only in a session, alive, in first person, and not downed, rescuing, seated, talking,
on a ladder, in freelook or under a scripted camera (`can_start`). It also opens during an emote, and
another pick replaces the running one.

**The view is third person for as long as the gesture runs.** `enter_view` switches to `eacFreeLook`, so
the mouse orbits while the body keeps its heading, and the wheel zooms. `xrr_emote_frame` returns to first
person when the local gesture no longer plays the emote, whatever ended it; `leave_view` restores the
eye's yaw, because activating a camera copies the old one's, and plays the return effect. A downed or
dead actor keeps the camera that state chose. `xrr_on_emote_view` tells Lua, which hides the mask overlay.

**No input is locked.** Moving releases the gesture. Any other key is taken by `xrr_emote_takes_key`
(`CLevel::IR_OnKeyboardPress`, ahead of the script callbacks) and sends EXIT: a loop plays its `_out`, and
a single clip or a running `_out` stops. Movement, mouse look, chat, ping, voice, pause, console,
screenshot and quick save or load keep working. The held item is hidden by render only, as for the loot kneel.

## A CActor is not the player

Every `CActor` method, and every global the local player's actor touches, also runs for each avatar.
Vanilla and modded-exes code written for one `CActor` writes player-wide state without asking whose
actor it is. How the avatar meets the class objections (not the player, no binder, its own clsid,
third-person render, its own death) is in [the peer avatar](../engine/actor-and-avatar.md#the-peer-avatar).
What stays open is every site that tests "is a `CActor`" and means "is the player".

**The guard idioms in the tree:**

| Idiom | Use it where | Examples |
|---|---|---|
| `CHudItem::ParentIsLocalActor()` | An item's owner must be the local player | `ParentIsActor()` and the parent is not a player dummy (`HudItem.cpp`). About 30 sites: HUD attach, safe mode, sprint, second viewport, no-ammo callbacks, devices, PDA; the `WPN_STATE_EDGE` sender |
| `xrr_is_remote_actor(a)` (`a != g_actor`) | A `CActor` method's tail writes player globals | `CActor::UpdateCL` (Discord, the shader's `actor_data`, the HUD zone readout); `ActorCameras.cpp`'s function-static HUD sway |
| `xrr_is_player_dummy(ID())` | A Lua functor is raised from a movement path that also runs for avatars | `g_cl_ValidateMState`'s `_G.CActor_on_land` (`Actor_Movement.cpp`). `CActor_on_jump` is safe only because it sits in the control-only `g_cl_CheckControls` |
| Identity, `== Actor()` | The choice is "the local player or someone else" | Monster abilities (controller, burer, bloodsucker, gigant, psy-dog) choose the local effect or `xrr_send_monster_ability_effect`; `xrr_on_weapon_shot` (`ai/xrr_ai_broadcast.cpp`). Never `smart_cast<CActor*>`: a class test echoes replayed shots back as the observer's own |
| An avatar override | The base method keeps player-wide state | `UpdateArtefactsOnBeltAndOutfit` is empty; `TransferInfo` / `HasInfo` forward to the local actor; `g_fireParams` uses the sender's ray |
| Owner check on the item | An inventory bridge fires for avatars too | `CActor::OnItemTake` / `OnItemDrop` call `xrr_on_actor_item_take` / `_drop` for avatars; the bridge checks `H_Parent()`, or `xrr_actor_owned_item` for the mutation bridges (`net/xrr_item_intent_send.cpp`) |
| The Lua swaps | Lua tests the player by class or by `db.actor` | `XrrAvatarAwareCall`, `XrrPlayerIdentityCall`, the `character_community` fix, the `death_manager.decide_items_to_keep` guard (`xrr_patch_common.script`; see [class tests](../engine/actor-and-avatar.md#class-tests) and [the identity swap](../engine/actor-and-avatar.md#the-identity-swap)) |
| `XrrIsPlayerId(id)` | A Lua `id == 0` player test | `id == 0`, or in a session any player-dummy id (`xrr_patch_common.script`); in a mod body, through an `xrr_rewrites` row ([literal player ids](#literal-player-ids)) |

Vanilla's own correct guards are `IsFocused()` (`CurrentEntity() == this`) and `CurrentViewEntity()`.
The unguarded sites are mostly modded-exes additions. `Actor()`, the HUD, the cameras and the
inventory UI are singletons of the local player.

**Read an avatar's state through its client object, never its CSE.** The avatar's server entity is a
`CSE_ALifeCreatureActor`, but its Lua binding exposes no trader or creature methods: `se:alive()`,
`se:rank()` and `se:character_name()` are nil and crash. One factory row registers both the client
class `CXrrPeerAvatar` and the server class `CSE_ALifeCreatureActor` under one clsid
(`ADD(CXrrPeerAvatar, CSE_ALifeCreatureActor, …, "xrr_avatar")`), so `se_obj:clsid()` is also
`clsid.xrr_avatar`. The avatar has no Lua binder, so no binder puts it in `db.storage` or
`db.OnlineStalkers`. Its CSE is still in the a-life registry on both machines. On the host only,
`heli_sync_proxy_targets` (`xrr_callbacks.script`) puts each live avatar in `db.storage[id].object`
every 1.5 s, for heli targeting. GAMMA's corpse-danger rewrite (`xrr_gamma_ai.ltx` `[xr_danger]`) reads
that entry too, so a kill in the first 1.5 s resolves late. The class tests, site by site, are in
[actor-and-avatar.md](../engine/actor-and-avatar.md#class-tests).

**An avatar's community is `actor_<faction>`.** It follows a disguise, so an armour-less peer reads
`actor_stalker`. A mod that keys a table by plain faction names drops avatars even after an
`IsStalker` fix.

### Literal player ids

**A literal player test compares an id against 0** (`obj:id() == 0`, `killer_id ~= 0`,
`parent_id == 0`) instead of `AC_ID` or `db.actor`. Every process burns id 0 for its own actor, so a
peer passes its own literal tests; the class is host-side, about other players, whose avatars have
ordinary minted ids. The identity swap rebinds references (`db.actor`, `AC_ID`, `IsStalker`), never a
literal, and `obj:id()` is also the key scripts store and look up by, so no shim on `id()` can work.

**Two classes take two fixes:**
- **Identity sites** run inside a scoped surface (before-hit, danger). The literal is rewritten to
  `XrrIsPlayerId(...)`, and the surface's identity swap does the rest. The danger surface is the
  `xr_danger.evaluator_danger:evaluate` wrap, keyed on the danger's source
  ([the identity swap](../engine/actor-and-avatar.md#the-identity-swap)); the enemy surface is
  `xr_combat_ignore.is_enemy` for an avatar enemy
  ([the Lua enemy filter](../engine/npcs-against-players.md#the-lua-enemy-filter)).
- **"Any player" sites** have no acting player to swap to: polling loops, task conditions, companion
  updates, `npc_on_death_callback` readers (`tasks_*` `best_enemy():id() == 0`, `parent_id == 0`
  quest-item checks, `axr_task_manager` bounty credit, `axr_companions` assist). Each is fixed per task
  with `XrrIsPlayerId`, when reported.

The rewrite is the load-time exact-string rewriter (`core/xrr_script_rewrite.cpp`, rows in
`xrRazom/gamedata/configs/xrr_rewrites/`, one ltx per mod); its rules are in
[rewriting a script at load](../engine/lua-script-env.md#rewriting-a-script-at-load).

**Recipe for a new literal site:**
1. Confirm the body runs (`debug.getinfo(module.fn, "S")` at `apply()`; a grep is not evidence).
2. Wrap at the surface. `XrrPlayers():IsPlayerDummy(x:id())` on the actor-shaped argument is the only
   test; a non-dummy calls the original untouched.
3. Re-ask, do not re-implement. Replicate only a last gate of a line or two. A literal in a mod body
   becomes an `xrr_rewrites` row; a long prefix or body is deferred with its consequence recorded.
4. If the mod registered its function by value, unregister it and register the wrapper.
5. Log one install line and one `INSTALL FAILED` line.

### A GAMMA triage rule

**When a mod reacts to another player's action as if it were your own** (a screen shake when a peer
lands, a sound on a peer's jump), suspect a global Lua functor or a global write reachable from an
avatar before suspecting a sync relay. The effect relays are whitelisted and host-gated; the avatar's
`CActor`-ness is the open door. `actor_on_land` reached five GAMMA mods at once this way. The fix is an
owner guard at the engine site, not a patch per mod.

**Before routing an avatar through a vanilla method,** check that the method's side effects depend
only on synced state. A method that reads local bookkeeping the avatar does not mirror (ammo,
magazine and inventory counts, the local HUD), or writes a player global, misbehaves on it. Tri-state
shotgun reloads stay on a raw-state puppet for this reason.

## The player's record

**PeerDb is keyed by nickname and saved in the sidecar.** Each peer's row is a `PeerPlayerData`
(`player/xrr_peer_data.h`), saved by `player/xrr_peer_db.cpp`. New fields are appended last, so an
older sidecar reads as a strict prefix. A change to an existing field's shape needs a version bump
(`XRR_PEERS_VERSION`). The oldest sidecar still loaded is v12, the version v1.3 wrote
(`XRR_PEERS_VERSION_MIN`); an older one is skipped whole, and its peers start fresh while the host's
world loads normally.

**The peer reports; the host persists and restores.** `sync/xrr_peer_report.cpp` holds all of these:

| Message | Owner | What it carries | Restore |
|---|---|---|---|
| `PEER_PROGRESS` | peer, polled about every 0.5 s | `s32 rank, s32 rep, u32 money`; the direction tells report from restore | Sent at the avatar spawn |
| `PEER_PROGRESS_DELTA` | host, every 500 ms | `s32` rank and reputation drift the engine granted the avatar | — |
| `PEER_STATS` | peer, ~1 s and on level change | `game_statistics` counts, visited levels and visited smarts, as an opaque Lua blob | Sent at the avatar spawn, always, even empty |
| `PEER_CONDITION` | peer | The condition blob: satiety, thirst, sleep, radiation, wounds, boosters; never health | Sent at the avatar spawn |
| `PEER_VAR` | peer | A key → value store; an empty value deletes | Echoed back at the respawn |

**A reporter stays disarmed until its restore lands.** A reload or rejoin recreates the peer's actor
at default values (rank 15, empty statistics) before the host's restore arrives. A report sent then
would ship those defaults over PeerDb. So each reporter disarms when it sees a new `CActor`, and the
restore's seed re-arms it; either arrival order converges. The actor pointer is not enough on its own,
because the allocator can reuse the old address; the session end disarms too (the reporters are
session state, `PeerReportSessionState`). That is why the restore is sent even when empty: it is what arms a
first-time joiner.

**A clean session end sends each report's last window.** `XrrNetManager::send_final_peer_reports`
calls `xrr_peer_reports_final_flush` (`sync/xrr_peer_report.cpp`) before the link closes, only while
the peer's actor exists: the collectors read `db.actor`, and without one they would ship defaults. It
takes the blobs as the return values of the Lua collectors `xrr_collect_condition_blob` and
`xrr_collect_stats_blob`, passes them to the same change-gated setters the periodic push uses, and
flushes `PEER_PROGRESS`. At a level change, `xrr_condition_report_flush` and
`xrr_stats_report_flush` run from `on_level_changing`, and `handle_load_level`
(`net/xrr_rpc_join.cpp`) flushes `PEER_PROGRESS` (`xrr_peer_progress_flush`) before it tears the
world down, so the money and rank earned since the last poll reach the host ahead of the
`CLIENT_READY` whose restore would set the older ones †. A dropped link keeps the host's last periodic
report.

### Health and vitals

**Peer health is not in the condition blob.** It rides `PLAYER_STATE` into `PeerPlayerData::health`. On
a rejoin the host writes it into `WORLD_CREATE`, and `xrr_seed_join_health` puts it on the actor's CSE,
which `CEntity::net_Spawn` applies after `conditions().reinit()`. A peer that died rejoins alive at
0.01 and is killed once its world is live and it has reported itself alive once
(`tick_peer_world_entry`). The chain is in [session_lifecycle.md](session_lifecycle.md#join).

**The blob keeps what has no engine seam.** `xrr_collect_condition_blob` (`xrr_net_client.script`)
collects radiation, wounds, satiety, thirst, sleep and boosters. No spawn path applies radiation
(`CActor::net_Import`'s `SetfRadiation` is the dormant MP client path). `OnPeerConditionRestore`
re-applies satiety, radiation and wounds at 1 s and 3 s (the same `reinit()` race); thirst, sleep and
boosters are applied once.

### Rank, reputation and money

**Rank and reputation are peer-authored, recorded scalars.** The peer earns them from about a dozen
local `game_statistics` sources the host never sees; they are stored, never recomputed from statistics.

**The report** (`xrr_peer_progress_poll`) runs every 30 calls (frame-counted, about 0.5 s), only once
this world's progress restore has landed (`progress_reportable`: the latch
`XrrWorldEntry::progress_restored`, not the actor-address `PeerReporter` the stats and condition
reporters keep), and sends on any change. A pending gear restore does not hold it: the progress
restore drops the gear bundle's money, so money, rank and reputation are the player's own from the
latch on †. Money rides here and nowhere else: `PLAYER_INVENTORY` carries none, so a gear-restore
snapshot cannot set an older amount over the record †.

**On the host,** `xrr_handle_peer_progress` takes the sender's row from the connection. It writes rank,
reputation and money into PeerDb first, then forwards any drift not yet sent (the forward banks credit
on top of that write), then sets the avatar's values. The new baseline is those values minus any drift
whose forward failed, so that drift is still owed (`host_store_peer_progress`) †.

**`CLIENT_READY`'s rank and reputation seed only a new character's record.** `handle_client_ready`
(`net/xrr_rpc_join.cpp`) takes them, when non-zero, only while `PeerPlayerData::fresh_character` is
set (from character select until the first `PEER_LIVE` that finds the avatar online) or for a record with no
character yet; that is how a first join's record gets the chosen character's starting values †.
Every other `CLIENT_READY` comes from a fresh actor at its defaults (a rejoin, a save load, a menu
reconnect) or from a ChangeLevel, whose last window the level-change `PEER_PROGRESS` flush already
carried; taking it would replace a record the avatar drift may have moved.

**On the peer,** the restore sets rank, reputation and money, drops the gear bundle's older money
(`pending_restore().drop_money()`) and seeds the reporter. Lua `OnPeerProgressRestore` then re-runs
`game_statistics.create_relations_tables` and `check_for_rank_change(true)` /
`check_for_reputation_change(true)`: the peer never loads a save, so its notification baseline would
sit at new-game defaults and the first gain would pop a spurious rank-change news.

**Rank and reputation the engine grants the avatar are forwarded as drift.** On the host, the engine's
own cascades credit the avatar, not the peer: attack reputation per hit, kill rank and reputation,
fight-help reputation. Every rank and reputation write, Lua `game_statistics.increment_*` included,
funnels through the virtual `CInventoryOwner::SetRank` / `ChangeRank` / `SetReputation` /
`ChangeReputation`, so drift measured on the avatar catches every source. The **drift** is the avatar's
current rank and reputation minus a per-peer baseline.
1. **Host:** every 500 ms, `forward_progress_delta` computes the drift and sends it as
   `PEER_PROGRESS_DELTA`; only a sent delta is banked into PeerDb and moves the baseline, so an unsent
   one is re-derived on the next tick †. A new avatar's first look adopts the
   current value instead of forwarding it: before `InitSpecificCharacter` the CSE reads `NO_RANK`,
   which would ship as fake progress.
2. **Peer:** `xrr_handle_peer_progress_delta` applies it with `CInventoryOwner::ChangeRank` /
   `ChangeReputation`, the setters the solo cascade uses, never `game_statistics.increment_rank`.
3. **Peer:** its next `PEER_PROGRESS` reports the new totals (handled as above).
4. **On a disconnect,** `xrr_absorb_proxy_progress_drift` banks the last drift into PeerDb instead,
   a drift whose forward failed included †.

This makes the host a second writer of rank and reputation ([known gaps](#known-gaps)).

Two rules follow:
- Credit is measured as drift, not counted per event. A death is deferred to the victim's next
  update, and attack reputation comes per hit, so a hook on the hit or on the death misses part of it.
  Drift also credits grenade kills, bleed-outs after the last hit and fight-help reputation.
- On a peer, `CEntityAlive::Die` skips the KILL cascade for a mirror (`entity_alive.cpp`), because
  the host already ran it and forwards the drift. Credit is therefore given once.

### Host credits and the restore

**The peer is the only writer of its own money, rank, reputation and statistics; a host credit is a
message the peer applies after its restore** †. The PeerDb record only mirrors the peer's reports
(`PEER_PROGRESS`, `PEER_STATS`), plus a new character's `CLIENT_READY` rank and reputation and its
character-select money. At every `CLIENT_READY` the host's
restore SETs those values from the record, so a credit applied to the peer's actor ahead of it would
be overwritten. The one exception is the avatar drift above, which the host also moves in the record
([known gaps](#known-gaps)).

**Credits are parked until this world's restore** †. While `XrrWorldEntry::progress_restored` is unset,
`peer_parks_credit` (`net/xrr_net_rpc.cpp`) parks `MONEY_TRANSFER`, `QUEST_REWARD`, `STAT_INCREMENT`
and `ACHIEVEMENT_EARNED`, with `JOIN_ACHIEVEMENTS` in its wire place (its silent bit set would make a
replayed earn skip its reward). All are `jf=0`, so they reach the parking in wire order, and one
arriving while others are parked is parked behind them. One behind a held `LOAD_LEVEL` is held with
it instead, as the actor-state hold does.
- **Set:** by the `PEER_STATS` restore, the second of the restore's absolute sets.
- **Replay:** `XrrNetManager::replay_parked_credits` dispatches the parked messages right after that
  frame's `dispatch_pending`. The peer applies each once to its own actor, and its next report carries
  the total.
- **Clear:** `handle_load_level` clears the latch and keeps the list, since a redirect can deliver a
  second `LOAD_LEVEL` before the restore. A refused ChangeLevel puts the latch back. A save load drops
  the list, whose credits belong to the discarded timeline; a session end drops it too
  (`XrrWorldEntry::reset`).
- **The accepted loss:** a credit sent to a peer whose session ends before it applied it is lost; for
  a transfer the sender has paid.

`MONEY_TRANSFER`, `QUEST_REWARD` and `STAT_INCREMENT` are scoped `WORLD`, so a copy queued at the
peer's cross-level `LOAD_LEVEL` survives it and is parked.

**Money transfers** †. The sender pays only on a send that went (`host_send_money`, `peer_send_money`,
`net/xrr_rpc_player_sync.cpp`), and no site reads or writes a record:
- **The host as sender** deducts its actor only after the send to the target went.
- **A peer as sender** refuses before its world's progress restore, which would SET its money back
  while the target kept the credit, and deducts only after the send went. It reports `PEER_PROGRESS`
  at once, as a receiving peer does (`xrr_peer_progress_flush`): a link lost before the next poll would
  restore the paid money to a sender, or lose a target's credit. Between the two messages the window stays.
  Run by script for a payment and a refund (`money_reported_at_once.lua`), not for a received transfer †.
- **The host relaying** (`host_money_send`) forwards to the target. When the target has left or the
  relay fails, `refund_money_sender` sends the amount back to the sender as a `REFUND`; a refund
  whose own send fails is logged as lost. A transfer from a peer that a host save load detached never
  reaches it: the dispatcher drops every message of that peer until its `CLIENT_READY` for the loaded
  world ([the host's save load](session_lifecycle.md#the-hosts-save-load)), and that peer's restore
  rewinds the payment.
- **The host as target** credits its actor.
- **A peer as target** applies the transfer or refund once it is replayed.

`credit_local_actor_money` reads `Actor()`, not the current entity, which a vehicle seat can replace.
No actor cannot occur there: a peer dispatches credits only with its latch set and a host only in a
live world, so that case is one log line (`credit: no local actor — N lost`).

Paths checked by reading, none run †:
- A transfer to a live target is applied and reported.
- One queued behind a cross-level `LOAD_LEVEL`, which the join drain dispatches first, survives the
  drop, is parked, and is applied after the restore. The level-change flush and the restore do not
  include it.
- One sent while the target's `CLIENT_READY` is in flight or held, or between a redirect and the
  second `CLIENT_READY`, is parked and applied after the restore.
- A refund to a loading sender is parked the same way.
- A target that disconnects with it parked or in flight loses it: the accepted loss.

### The PDA ranking

**A peer's leaderboard comes from the host.** On a peer, `xrr_patch_pda.script` replaces
`pda.calculate_rankings` with a `RANKING_REQUEST` carrying the actor's rank (5 s cooldown, plus a
prefetch 3 s after `actor_on_first_update`). The first request usually leaves at first update
(modded-exes `actor_on_first_update_calculate_rankings`), before the `PEER_PROGRESS` rank restore;
`on_rank_restored` then drops the cooldown and asks again with the restored rank. The host's `on_ranking_request` builds the list and the
peer's place and answers `RANKING_RESPONSE`. On the host, vanilla's sweep filters on `IsStalker`, so
avatars are inserted afterwards by rank, read through their client objects (`avatar_entry_obj`). They
enter the list vanilla refilled in place, fetched once with `pda.get_coc_ranking_list()`. The host's
own row is named by `coc_rankings_set_name` for `AC_ID` rows: the natural place plus the avatars of
strictly higher rank, since vanilla's place is a local the insert cannot shift †. The response blob
carries no `is_actor` flag.

**The peer's place is counted over `db.offline_objects`, not the whole simulator.** That table holds
every `se_stalker` / `se_monster` id, the set the modded-exes `calculate_rankings`
(`aaaa_script_fixes_mp.script`) walks with the same filter; avatars come from the peer list. A
`1..65534` `sim:object` sweep cost the host ~43 ms per request on save `29`, about 2 ms this way.

**A row renders once, so a rising rank needs a forced refresh.** `CUIRankingsCoC::Update` calls
`set_name` / `set_description` only when a row enters the list. `coc_rankings_can_show` hides the
actor's forced slot until a reply arrives, then makes it false for one frame per response
(`_forced_dirty`), so the row re-renders. The stored rank is not the cause: `CInventoryOwner::SetRank` /
`SetReputation` write the trader CSE on every change; the row froze only because it renders once.
Rank titles come in wide bands (`game_relations.ltx`), so a rising rank can look
stuck.

### Statistics

**Kill counters are counted on the peer, as in solo.** `NPC_DIED` carries the host's killer, and the
killing peer gets its own actor as the killer (`send_npc_died` writes `XRR_ITEM_DEST_SELF`,
`sync/xrr_alife_send.cpp`), so its own death callbacks (`xr_motivator` → `game_statistics`,
`bind_monster`) count the kill. When the killer is an avatar, `patch_motivator_death_dispatch`
re-raises `npc_on_death_callback`, which vanilla gates on `IsStalker`, and
`game_relations.online_npc_on_death` runs under the `IsStalker` swap
(`patch_game_relations_avatar_killer`, `xrr_patch_common.script`). The
PDA counters are pure Lua state, so no C++ chokepoint can exist for them.

**`STAT_INCREMENT` carries what the peer cannot count.** Its users are `patch_heli_kill_attribution`
(`helicopters_downed`: the heli lives on the host, and a `CHelicopter` never reaches
`CEntityAlive::Die`), `xrr_patch_stealth_kill_detection.script`, and `xrr_on_stash_cleaned`
(`stashes_found`: the treasure table lives on the host, so the sender of `MAP_SPOT_STASH_REMOVE` is
credited). The peer applies it with `game_statistics.increment_statistic`.
`patch_box_smash_attribution` credits `boxes_smashed`: the host runs the box's death callback with the
avatar as `who`, and the peer's replayed destroy (`ForceDestroy`) has no `who`. The arena reward
handler (`patch_arena_reward_all`) credits `arena_battles` to the claiming peer and drops the host's
own count of it. `disg_count_watched_minute` (`sync/xrr_disguise_sync.cpp`) credits
`minutes_disguised` once per game minute in which a host NPC watches the disguised avatar, which
is vanilla's `increment_disguise_statistic`. These credits send rank and reputation 0, so the peer's own
`game_statistics` values apply (`OnStatIncrement` turns 0 into nil).

**A shared encyclopedia unlock does not count `notes` or `articles`.** Vanilla `unlock_note` and
`unlock_article` increment the stat, so `xrr_patch_encyclopedia.script` mutes `increment_statistic`
around every remote apply (`apply_muted`). Only the player who found the entry gets the count and its
rank. A single note applied mid-game keeps its notification; the notification mutes apply to articles
and to the join bulk †.

**`OnPeerStatsRestore` sets counts; it never increments them.** It writes `actor_statistics[k].count`
as `game_statistics.load_state` does (`xrr_net_client.script`). `increment_statistic` would award the
rank and reputation of every counted event again.

## Faction, goodwill and disguise

### Faction

**A peer's true faction is peer-reported and host-persisted.** `xrr_patch_disguise.script` polls
`get_actor_true_community()` on the peer and sends a permanent change as `PEER_FACTION_CHANGE`. The host
stores it in `PeerPlayerData::faction` and applies it to the avatar's community
(`sync/xrr_disguise_sync.cpp`).

**A faction change granted by a host quest is sent to its owner.** The DRX faction task
(`__drx_cf`) runs on the host. `xrr_patch_quest_drx.script` redirects its `drx_sl_change_factions` to
the peer who took the task, as `HOST_FACTION_SET`. The peer calls `gameplay_disguise.update_default`.
Two details:
- The task id is captured before the original give runs: vanilla `drx_sl_give_cf_task` clears
  `dialogs.last_task_id` after giving, and without the id there is no owner to redirect to.
- The peer applies only the community, not `set_actor_true_community`, which would recycle DRX
  questlines that live on the host.

### Goodwill and relations

**The avatar is the only source of truth for a peer's goodwill;** the peer's own actor is a display
copy that `RELATION_SYNC` sets.

**Every community-goodwill write is seen at the engine setter.** `RELATION_REGISTRY::SetCommunityGoodwill`
and `ChangeCommunityGoodwill` (`relation_registry.cpp`) call `xrr_on_community_goodwill_written`
(`sync/xrr_relation_sync.cpp`) after the write. `Change` holds `XrrCommunityGoodwillChangeScope`
across its inner `Set`, so a relative write travels once, as its delta (each player gains the same
increment, clamped on its own); an absolute write travels as its value. Depth counters stop double
reports: `s_change_depth` (the inner `Set` of a `Change`),
`s_own_depth` and `s_apply_depth` (`GoodwillApplyScope`, xrRazom's own writes). A write aimed at an
avatar id is neither shared nor forwarded, and outside an apply scope it logs a Lua traceback, so a
stray writer names itself.

**On the host, a write toward the host's actor is shared** with every connected peer unless it is in
an own-scope (`share_with_peers`): to its live avatar, then a `RELATION_SYNC` coalesced over 250 ms
(a sync whose send failed stays dirty and goes at the next window, `xrr_relation_sync_flush_tick` †);
otherwise to its PeerDb row (`write_saved_community_goodwill`), clamped per write, since clamping once
at restore would turn +3500 then −600 into 2900, not 2400. A disconnected peer's row is left alone: a
player not in the session gets no reward for a story it was not part of.

**On a peer, a write toward its own actor goes up as `PEER_GOODWILL`** (`u8 count`, then `u8
community`, `u8 kind`, `s32 value`; kind bits `GW_KIND_SET`, `GW_KIND_OWN`). Not forwarded: xrRazom's
own apply, and a condlist effect that ran on both machines (`in_condlist_replay` reads the global
`xrr_in_condlist_effects`, which the `xpcall` bracket in `xrr_patch_quest_story_effects.script`
always restores; a global read, not a call into Lua). `send_peer_goodwill` sends only once the world is live, which keeps out the Survival
start's −5000. The peer keeps its local write until the next `RELATION_SYNC`. The host
(`xrr_handle_peer_goodwill`) takes the sender from the connection: an own write goes to that peer
only; a shared one lands on the host's actor, whose hook shares it with everyone, the sender included.

**An own-scope keeps a write to one player,** on host and peer alike; an absolute set is not own by
itself (`game_relations.set_level_faction_community` stays shared). In C++, `XrrOwnGoodwillScope`
covers the hit and kill cascade in `RELATION_REGISTRY::Action`, so it penalises the attacker alone. In
Lua, `XrrWorld():BeginOwnGoodwill()` / `EndOwnGoodwill()` wrap as Begin, `pcall(orig, ...)`, End,
rethrow, or an error leaves the scope stuck. Users: `patch_reset_goodwill_own`
(`game_relations.reset_goodwill`), `xrr_patch_killing_friends.script` (GAMMA's
`relation_kill_check`, re-registered on `npc_on_death_callback`, which holds it by value) and
`xrr_patch_nta.script` (Skyfall's `blow_cover`, run on the shooter's machine); all are inert outside
a session.

**Goodwill is signed end to end** (snapshot, restore, sidecar, `RELATION_SYNC`; limits −3000..3000).
Nothing unregisters an avatar's `RELATION_DATA`, so `restore_peer_session_state` calls
`ClearRelations(proxy_id)` before the restore, or a reused id would inherit another avatar's entries.
It then sends `COMMUNITY_RELATIONS` and `RELATION_SYNC`, so a joining peer's first vector is restored.

**`RELATION_SYNC` carries goodwill only:** every community index (0 where the avatar has none; the
engine has no communities-only clear), then up to 128 NPC → avatar personal entries (the effective
`GetGoodwill`), applied on the peer as mirror → actor. Mirrors never run the hit cascade, so this is how
aggro reaches the peer. Rank and reputation come back through `xrr_send_peer_progress_restore`.

**Quest rewards carry no goodwill.** The host's real write reaches everyone through the hook, side
effects included ([quest_task_sync.md](quest_task_sync.md#rewards)); a dialog reward runs on the
machine that runs the dialog and spreads the same way.

**An avatar inherits the actor's personal goodwill, rebased.** A squad's `relationship = friend` is
written as a personal-goodwill offset toward actor id 0, and the offset is correct only against the
actor's own community overlay. `xrr_proxy_goodwill_fallback` (called from `relation_registry.cpp`)
gives the avatar the actor's entry, with the actor's community term swapped for the avatar's.
The community-to-community term is not compensated (see [Decisions that stand](#decisions-that-stand)).

**The community matrix and NPC communities are host-authored.** The matrix changes at runtime (quests,
goodwill thresholds), so a peer starting from the ltx defaults would disagree.
- `COMMUNITY_RELATIONS` sends the full matrix at the avatar spawn, then each change from the
  `SetCommunityRelation` hook.
- When an NPC changes community (`SetCharacterCommunity` → `xrr_on_npc_community_change`, stalkers
  only), `NPC_COMMUNITY_CHANGE` carries it. Mirror spawn payloads carry the live community too.
- An NPC that comes online gets its personal goodwill toward each avatar pushed
  (`xrr_send_npc_goodwill_on_online`).

The `[rel-dbg]` tracers stay, behind the console variable `xrr_debug_relations` (default off):
`xrr_debug_goodwill_write` (personal writes, host only, deduplicated) and `xrr_debug_log_npc_attitude`
(once per NPC and avatar per 30 s).

### Ceasefire (bribe)

Vanilla's trader ceasefire (`xr_bribe.script`) stores the purchase where the dialog runs and enforces
it only for `AC_ID` in `xr_combat_ignore.is_enemy`. That body runs for an avatar under the peer's
identity, where it would apply the host's purchase to the peer and break it on the peer's approach, so
`xrr_patch_bribe.script` returns false from `xr_bribe.at_peace` while `AC_ID ~= 0` and makes the
ceasefire per buyer:
- On a peer, `xr_bribe.set_bribe` and `cmd.bribes_reset` send `xrr_bribe_set` to the host instead of
  storing anything. Every caller is covered, including New Storylines' armistice. The money is taken
  on the peer by the dialog as usual.
- The host keeps the entries per peer netid, saved with its game (`m_data.xrr_peer_bribes`). Its
  `on_enemy_eval` hook runs vanilla's `at_peace` test against the avatar. Coming inside the radius or
  hitting that faction (`npc_on_before_hit`) breaks it, and a time event expires it.
- The host sends the peer the break, expiry and "too close" tips (`xrr_bribe_end`, `xrr_bribe_warn`).

**Gap:** vanilla's `remark@aim_bribe` switch (NPCs stop and aim as you approach) runs from
`npc_on_update` against `db.actor` and stays host-only. A peer gets no aiming, only the tip.

### Disguise

**Vanilla `gameplay_disguise` works in co-op, with the authority split.** A mirror NPC's binder never
ticks on a peer, so vanilla's suspicion in `npc_on_update` is dead there. Hostility is the host's
anyway. So:
1. **Peer:** a 1 Hz poll (`peer_report`, armed by the restore) reports a community change
   (`PEER_DISGUISE`) and, while disguised, its half of the suspicion formula (`PEER_DISGUISE_INPUT`):
   the item factor and the spike, from its own MCM weights. The spike also includes vanilla's
   equipment-slot-change spike (a scan of the actor's slots in the same poll, outside a disguise zone;
   the first scan only seeds) †.
2. **Host:** `xrr_disguise_host_tick` (`sync/xrr_disguise_sync.cpp`) runs vanilla's formula, ported
   to C++, at 4 Hz: awareness, distance, stay time, the best-enemy discount, and speed from the
   avatar's own movement. The weights come from Lua `refresh_host_config` (`xrr_patch_disguise.script`).
3. **Host:** at the break point it calls `XrrDisguiseExposePenalty` (through
   `disg_lua_expose_penalty`), which applies only the faction-relation hit under dynamic relations
   (`change_faction_relations`) and returns nothing (the goodwill and reputation lines of vanilla's
   `expose_actor` error and never apply, see the known gaps); an enemy catch, or one by the true
   faction, changes nothing. It reverts the
   avatar's community and sends `DISGUISE_EXPOSE` (a `u8` is-enemy flag and the catching community),
   which carries no reputation hit †.
4. **Peer:** `OnDisguiseExpose()` runs the local half: `set_comm(default)` and the banner †.
5. **Host → peer:** `DISGUISE_SUSPICION` feeds the vanilla suspicion bar. The peer overrides
   `gameplay_disguise.hud_update` only while `XrrIsConnected()`.
6. **Host → others:** `DISGUISE_MIRROR` puts a player's community on every other copy of its body.

Companions and the host's actor are left out of suspicion and pinned friendly toward a disguised
avatar (`ForceSetGoodwill`, `XRR_DISGUISE_ALLY_GW`); `disg_unpin_allies` resets those entries to 0
once the disguise cools or reverts.

**A disguise survives a rejoin.** A rejoining peer starts a fresh game from its true faction, and
vanilla disguise state is not restored on a peer. So:
- PeerDb keeps `disguise_faction` apart from `faction`, so a disguise never bakes in as the true one.
- The host sends `DISGUISE_RESTORE` at every avatar spawn, even when empty. The peer applies it with
  `gameplay_disguise.set_comm`. An empty restore still arms the peer's reporter, so a stale first report
  cannot wipe the restored disguise.
- The restore waits for the actor-update tick (`apply_pending_restore`), because vanilla seeds
  `default_comm` only at `actor_on_first_update`.
- The host does not judge a restored disguise until this avatar's first `PEER_DISGUISE_INPUT`
  (`disguise_input.seen`). The load-time item factor is 100, which would expose it at once.

**Both unreliable disguise streams drop a reordered packet †.** `PEER_DISGUISE_INPUT` (`u32` peer
stamp, `u8` item factor, `u8` spike) and `DISGUISE_SUSPICION` (`u32` host stamp, `u8` meter) carry
the sender's `Device.dwTimeGlobal`. The receiver keeps an `XrrStampGate` (`net/xrr_host_clock.h`):
per sender in `PeerPlayerData::disguise_input`, reset at each avatar incarnation in
`restore_peer_session_state` (`player/xrr_peer_proxy.cpp`), and the peer's session state for the
meter. The meter is sent only on a change, so a lost packet still leaves the bar stale until the
next change.

## Wounded and rescue

**A player who would die is downed instead, and another player can revive them.** Each machine owns
its own actor's wounded state and the rescue grant; everything remote is presentation. The state
machine and downed-input allowlist are in `sync/xrr_wounded.cpp`; news, closing open UIs, the `kUSE`
rescue intercept and the medkit consume are in `xrr_wounded.script`; the rescuer's first-person layer is `sync/xrr_wounded_view.cpp`; the hint, prompt
and ring are `ui/xrr_wounded_render.cpp`. The Lua surface is in [lua_api.md](lua_api.md#wounded--rescue).

### The flow

1. **Owner:** a lethal drop lands on a health floor, or health falls across the entry threshold, and
   the player enters the wounded state. It sends an `ENTER` edge on `WOUNDED_STATE` and sets
   `XRR_MSTATE_WOUNDED` in its `PLAYER_STATE` movement word.
2. **Everyone:** the movement bit is absolute on every packet and the heartbeat re-states it. The
   receiver assigns it rather than toggling it, so it cannot stick. The avatar crawls; the party
   panel tints that player's portrait and name red (`IsPeerWoundedAt`, `xrr_peer_hud.script`).
3. **Rescuer:** holds the use key (F) on the downed player, within 2.5 m. The hold arms and the
   kneeling gesture starts; any break cancels both. At 3 s it sends `RESCUE_REQUEST`, routed through the
   host to the wounded player's machine.
4. **Owner:** grants the request if it is still downed, and answers `RESCUE_RESULT`. A grant exits
   the wounded state, so a second rescuer's request is denied. The owner revives at a flat health and
   applies the medkit's effects (`CActorCondition::ApplyItemEffects(sect)`, the effects without the
   item).
5. **Rescuer:** consumes its medkit only on a grant, so a rescuer who lost a race keeps it.

### Arming and the numbers

**The feature is armed** (`armed()`) when `xrr_wounded_debug` is on, or in an active session with the
`xrr_rescue` rule on; the host also needs `xrr_has_active_peers()`, and a connected peer always has the
host. `armed()` has no Bar arena test, so the arena downs a player like anywhere else. The tunables are
in `sync/xrr_wounded.cpp`'s constants block:

| Constant | Value | Meaning |
|---|---|---|
| `XRR_WND_ENTER_T` / `XRR_WND_FLOOR_HP` | 0.10 / 0.10 | Entry threshold; where a lethal drop lands |
| `XRR_WND_EXIT_T` | 0.20 | Self-recovery exit (hysteresis) |
| `XRR_WND_REVIVE_HP` / `XRR_WND_REVIVE_RAD` | 0.30 / 0.30 | Health after a rescue; radiation ceiling after it |
| `XRR_WND_DMG_SCALE` | 0.12 | Damage and bleeding factor while wounded |
| `XRR_WND_INVUL_S` | 2.0 | Invulnerability on entry |
| `XRR_WND_BLEED_OUT_S` | 60 | Minimum real seconds a full bleed-out lasts |
| `XRR_WND_MOVE_SCALE` | 0.35 | Crawl speed factor |
| `XRR_RESCUE_HOLD_MS` / `XRR_RESCUE_DIST` | 3000 / 2.5 | Hold length; pick range in metres |
| `XRR_RESCUE_HOLD_SLACK` | 0.5 | Extra reach once a hold is armed |
| `XRR_RESCUE_PICK_GRACE_MS` | 400 | A pick miss tolerated before arming |
| `XRR_RESCUE_REPLY_TIMEOUT_MS` | 5000 | Wait for an answer before a new hold may start |

### Entry

**The lethal clamp is the engine's dormant last-chance mechanism.** `xrr_wounded_on_condition_update`
(around `inherited::UpdateCondition()` in `CActorCondition::UpdateCondition`) re-asserts
`CEntityCondition::xrr_set_last_chance(ENTER_T, FLOOR_HP, INVUL_S)` every tick while armed and not
wounded, and zeros while armed and wounded, so a wounded player can still die. On the first unarmed
tick it reloads vanilla's `actor_thd_<difficulty>` values (`restore_two_hits_death`, as
`CActor::OnDifficultyChanged` does) and writes nothing after, so solo keeps a mod's two-hits-death
settings. A falling edge across
`ENTER_T` also enters; the cause byte (`XRR_WCAUSE_LETHAL_CLAMP` or `XRR_WCAUSE_THRESHOLD`) only reaches
the log. Script health writes go through the wounded seam
([scripted health writes](../engine/actor-and-avatar.md#scripted-health-writes-and-death)).

**`enter_wounded`** sets `CActor::m_xrr_wounded`; ejects from a seat or mounted gun
(`use_HolderEx(nullptr, true)`) before the weapon block, so the block holsters what the exit restores
([vehicle_sync.md](vehicle_sync.md#seating)); switches to `eacLookAt`; arms the invulnerability; and
blocks the weapons (`SetWeaponHideState(INV_STATE_BLOCK_ALL, true)`) only when alive and the control
entity, recorded in `s_weapons_blocked`, because an unmatched unblock would wrap the slot refcount and
lock every slot. Then it adds its netid to `s_wounded_netids`, sends `ENTER` and calls
`xrr_wounded.on_wounded_enter`.

**A save made while downed loads downed.** `xrr_wounded_on_local_actor_spawn` sets
`s_entry_check_pending`; the first armed condition tick with health above 0 enters wounded if health is
at or below `ENTER_T`. The check is held while unarmed (peers reconnecting after a load) and dropped
once health is above `ENTER_T`. The state is not in PeerDb; it is re-derived from health this way.

### The downed player

- The camera is third person. `xrr_wounded_input_blocked` (`sync/xrr_wounded.cpp`, called from
  `CLevel::IR_OnKeyboardPress`, `IR_OnKeyboardHold`, `IR_OnKeyboardRelease` and `IR_OnMouseWheel`
  in `Level_input.cpp`) gates downed input on an allowlist ahead of `level_input`, `eKey*` and
  `eMouseWheel`, so unbound mod hotkeys and sibling `on_before_key_press` listeners cannot fire
  while downed: movement, mouse-look, crouch, torch, night vision, system keys (`kQUIT`/Esc,
  `kPAUSE`, `kCONSOLE`, `kSCREENSHOT`, `kQUICK_SAVE`, `kQUICK_LOAD`, plus `kEDITOR` above the gate)
  and co-op keys (`kXRR_VOICE_PTT`, `kXRR_CHAT`, `kXRR_TAG`) stay live, while blocked releases
  still reach engine key-ups so pre-down holds do not stick. `on_wounded_enter` calls
  `hide_hud_all()` (closing inventory, PDA and registered script UIs that expose `GUI:Close()`)
  and stops any dialogue.
- On `m_xrr_wounded`, `CActor::g_cl_CheckControls` scales the accel by `XRR_WND_MOVE_SCALE` and skips
  the crouch factors, and `CanAccelerate` and `CanJump` return false. Crouch on top of the crawl scale
  would put the crawl under `g_cl_ValidateMState`'s 0.2 m/s still-gate, which clears `mcAnyMove`, so
  the body (and the movement word every avatar copy reads) would idle while it moves. The own screen
  shows `st_xrr_wounded_hint`.
- `xrr_wounded_scale_staged_hit` (in `CActorCondition::ConditionHit`) scales the staged
  `m_fDeltaHealth` increment by `DMG_SCALE`; never a heal, never the shared `m_fHealthHitPart`.
  `xrr_wounded_clamp_bleed` (in `CEntityCondition::UpdateHealth`) scales bleeding by the same factor,
  then caps it at `FLOOR_HP / BLEED_OUT_S` per real second (it divides out `GetGameTimeFactor`).
- The crawl comes from `xrr_wounded.omf` (`xrr_wounded_idle`, `_walk_fwd`, `_walk_back`, `_walk_l`,
  `_walk_r`), picked by `xrr_wounded_full_body_clip` from the move direction. `g_SetAnimation` applies
  it only when `xrr_full_body_motion()` gave nothing, with `ID_Cycle_Safe`, so a visual lacking the
  clips keeps vanilla. The local actor reads its own state; any other actor reads the movement bit.

### Exit

**Exit reasons** (`XrrWoundedReason`): `RESCUED`; `SELF`, health reached `EXIT_T` from boosters or
outfit regeneration; `DIED` (`xrr_wounded_notify_death`), which leaves camera and weapon to the death
flow; `GATE`, the feature is no longer armed (fewer than two players, the rule off, the session ended),
at current health. The exit zeroes the clamp, restores `eacFirstEye`, and undoes the weapon block only
if `enter_wounded` issued it. `RESCUED` and `SELF` raise `xrr_on_actor_revived(reason, medkit_section[, rescuer_name])`
for mods with their own health model (`xrr_patch_bhs.script`, `xrr_patch_arszi_psy.script`).

**A recreated local actor** forgets the state instead of undoing it (no unblock, no news edge,
`on_wounded_exit(GATE)`), and the entry check re-derives it. A peer that leaves is dropped from the set
(`xrr_wounded_on_peer_left`).

### Rescue

**The target pick** (`pick_rescue_target`) uses `HUD().GetPick()`: within 2.5 m, a local avatar whose
netid is in `s_wounded_netids`, alive, with a 400 ms grace for a momentary miss. On `kUSE`,
`XrrPlayers():RescueKeyDown()` swallows F for a valid target, medkit or not, so `ActorUse` does not
search the body under the teammate. The medkit is `cheapest_medkit()`, the cheapest `cost` among
`medkit`, `medkit_army` and `medkit_scientic`, re-picked each frame until the hold arms. `begin_hold`
latches it (`s_hold_medkit`): the injector skin shows it, the request sends it, and the hold breaks if
it leaves the inventory. The prompt shows
`st_xrr_rescue_hold` with the bound key, or `st_xrr_rescue_need_medkit`. The hold prompt itself, the
line over a ring that fills with the hold and stays round off 4:3, is the engine's `CHoldProgress`
(`HoldProgress.cpp`), which scripts also drive with `level.show_hold_progress`. `xrr_render_wounded`
runs just before the engine draws it: it shows the rescue prompt over any script prompt that frame,
and hides the prompt under the wounded hint and the need-medkit line.

**One owner says a hold is running: `s_hold_was_valid`,** written only by `begin_hold`, `end_hold` and
`forget_hold`. `stop_rescue_gesture` is the `PEER_ANIM` cancel plus `end_hold`; completion is
`end_hold` (the remote copy runs out its own deadline, the hold plus the receiver's 200 ms pad); an actor respawn is
`forget_hold`, which undoes nothing on the new actor. `RescueKeyUp()` only clears the held flag. Any
break (key up, no target, no medkit, a request pending, the rescuer downed) resets the progress and
cancels the gesture.
- **Arming waits for free hands:** in first person `xrr_wounded_view_can_start()` is
  `g_player_hud->allow_script_anim()`, so a reload, a switch or FDDA eating delays it while F is held.
- **Once armed, distance keeps the hold, not the crosshair:** the latched target must exist, be alive,
  be downed and stay within 3.0 m feet to feet (`hold_target_in_reach`, the pick range plus the
  slack, since feet distance runs longer than the eye-to-body pick).
- **The hold locks the actor beside the talking gate:** `xrr_wounded_rescue_locks_input` is read in
  `CActor::CanMove` and in `IR_OnKeyboardPress`, `IR_OnKeyboardHold`, `IR_OnMouseMove` and
  `IR_OnMouseWheel` (`ActorInput.cpp`). Key release stays open, so no key sticks; UI keys, Esc, the
  console and pause stay live, as in a dialogue. It applies in first and third person.
- **At 3 s** it sends `RESCUE_REQUEST` and waits up to 5 s for the answer; one request per hold.

**The owner grants** (`owner_grants_rescue`) if it is wounded and `!AlreadyDie()` (not
`g_Alive()`: a mod's absolute write can leave health below zero until the next tick). Once the answer
is sent it (`owner_apply_rescue_answer`) raises health
to `REVIVE_HP` if lower, clears wounds (else the bleed eats the revive), caps radiation at
`REVIVE_RAD`, calls `ApplyItemEffects(sect)` when the section is not empty, and exits with `RESCUED`.
The rescuer (`rescuer_handle_result`) accepts a result only from the target it last asked
(`s_request_target`, kept past the 5 s reply timeout so a late grant still pays; a new request to
someone else drops it, and that late grant is then free). It pays the section it asked with
(`s_request_medkit`), not the one the reply names. For a grant with a section, `medkit_to_consume`
picks that section if still carried, else the first carried entry of `XRR_RESCUE_MEDKITS`, and logs
if none is left; `xrr_wounded.on_rescue_granted(sect)` then removes the section it is given.

### The messages

**`WOUNDED_STATE`** is one reliable row with a leading sub byte (`XrrWoundedSub`, `sync/xrr_wounded.h`):

| Sub | Payload | Route |
|---|---|---|
| `ENTER` | `u64 snetid, u8 cause` | owner → host → everyone else |
| `EXIT` | `u64 snetid, u8 reason, u64 rescuer` (0 = none), optional `str rescuer_name` for a scripted rescue | owner → host → everyone else |
| `RESCUE_REQUEST` | `u64 rescuer, u64 target, str medkit_section` | rescuer → host → target |
| `RESCUE_RESULT` | `u64 target, u64 rescuer, u8 granted, str medkit_section` | target → host → rescuer |
| `SCRIPT_RESCUE` | `str rescuer_name` | host → casualty only |

Only the host can send `SCRIPT_RESCUE`. If rescue is enabled and the casualty
is still down and alive, their machine runs the normal rescue path, clears wounds,
applies the health floor and radiation cap, and fires
`xrr_on_actor_revived(0, "", rescuer_name)`. The first grant exits wounded
synchronously. An add-on cancels pending aid on the reliable exit event.
If a player gets up and goes down again while a request is already in transit,
the owner evaluates it against the current downing.

The host forwards a request or a result to the addressee's netid unless it is the addressee itself
(`xrr_wounded_handle_msg`). It first refuses one whose sender field (the request's rescuer, the
result's target) is not the sending connection's netid (`xrr_sent_by`), so a peer can only speak for
itself. A reliable remote `ENTER` or `EXIT` raises the same
`xrr_on_player_wounded_changed` callback as a local transition. Own echoes
are ignored. Other players see a toast (`st_xrr_news_down`, `st_xrr_news_rescued`
or `st_xrr_news_recovered`). Death uses the usual death news.
Remote wounded membership comes from `PLAYER_STATE`; when a
remote avatar exists and is dead, `IsPeerWoundedAt` reports false even if
the last sample still carries the wounded bit.

### What the rescuer sees

**At arm, everyone else sees the kneel.** `begin_hold` sends
`xrr_player_send_anim_item(mgr, "xrr_leer_rescue_3rd", 3.0, "xrr_rescue\\xrr_rescue", "xrr_rescue_injector")`:
the avatar plays the full-body kneel (`xrr_leer_rescue_anims.omf`, cut at the 3 s hold plus the 200 ms pad) with the
injector prop and the sound. The rescuer's own third-person body gets the clip from
`xrr_wounded_full_body_clip` and the prop from `xrr_attach_prop(g_actor, …)`. No message of its
own: it is an ordinary `PEER_ANIM` with clip, sound and item.

**In first person** (`active_cam() == eacFirstEye` at arm), `xrr_wounded_view_start` hides the detector
if shown and remembers it, plays the left-hand clip (`script_anim_play(1, hud_section, "anm_rescue",
…)`), plays the sound in 2D, and adds the camera shake (`CAnimatorCamEffector` 7788,
`xrr_leer_rescue_cam.anm`) and then the zoom (`CXrrRescueZoom` 7789, unless one is alive), so the
push-fronted zoom runs first. The HUD section follows the medkit (`rescue_hud_section`): `medkit` →
`xrr_rescue_hud`, `medkit_army` → `xrr_rescue_hud_army`, `medkit_scientic` →
`xrr_rescue_hud_scientific`, none → `xrr_rescue_hud`.
- **The zoom tracks the downed body.** `pick_rescue_target` stores the crosshair hit in the target's
  own frame (the inverse of its `XFORM`), and `begin_hold` hands it to the view with the target's
  local id. Each frame `CXrrRescueZoom` re-projects that anchor through the target's `XFORM`, turns
  the view toward it, moves the camera along the turned view by `clamp(distance − gap, 0, max_dist)`
  and pitches it up, all scaled by the phase. The mouse is locked during a hold, so this is what keeps
  a crawling body in frame; the ease-out turns back to the player's own view by the same phase. A
  target that disappears leaves its last anchor, so the ease-out still runs. It reads the avatar's
  interpolated `XFORM`, not a bone: no lock against `CalculateBonesThread` and no crawl-cycle wobble.
- **The zoom** eases in and out with smoothstep `t²(3−2t)`, so a reversal does not snap. It is relative
  to the current camera, so it composes with bobbing, hits and the `.anm`. Its state is in module
  statics, cleared by its destructor and by `xrr_wounded_view_forget` on actor respawn
  ([first-person camera](../engine/rendering.md#first-person-camera-and-hud)).
- **The zoom tunables** are keys of the HUD section, read at each arm (the army and scientific
  sections inherit them):

  | Key | Default | Meaning |
  |---|---|---|
  | `rescue_zoom_max_dist` | 3.0 | Furthest the camera moves, metres |
  | `rescue_zoom_gap` | 0.6 | Distance kept to the anchor, metres |
  | `rescue_zoom_pitch` | 25 | Upward tilt when fully in, degrees |
  | `rescue_zoom_in_time` / `rescue_zoom_out_time` | 1.0 / 0.5 | Ease-in / ease-out, seconds |
- **The HUD FOV** blends toward the section's `hud_fov` (0.5) by the same phase
  (`xrr_wounded_rescue_hud_fov`, last in `CActor::cam_Update`'s HUD-FOV block); the user's `hud_fov` is
  never written.
- **`xrr_wounded_view_stop`** stops the clip and sound and removes the shake; the zoom eases out by
  itself. Only then, since `allow_activation` refuses a device during a script anim, it shows the
  detector again, if it hid it and the rescuer is alive, leaving a death mid-hold to the death flow.

**The rescue assets** are Leer's hands and item clips
(`meshes/anomaly_weapons/hud_hands_animation/xrr_hoc_medkit_hud_hand.omf`,
`meshes/dynamics/hoc_medical/hoc_medkit/xrr_hoc_medkit_hud.omf`), three HUD models and a world model under `meshes/dynamics/hoc_medical/`,
three skins, `sounds/xrr_rescue/xrr_rescue.ogg` and `anims/camera_effects/xrr_leer_rescue_cam.anm`, with
their sections in `configs/mod_system_xrr_rescue.ltx`. The HUD models' motion refs list
`dynamics\hoc_medical\hoc_medkit\hoc_medkit_hud` and `…\xrr_hoc_medkit_hud`, both shipped beside the
model; a missing ref is fatal at `script_anim_play`, so a re-export must reference only OMFs the repo
ships. The prop helper `xrr_attach_prop` (`player/xrr_prop.h`) puts a prop
in any body's single `script_attachment` slot, offsets in degrees (`xrr_hand_offset_pos/rot`); in first
person the rescuer's own prop, a world-type attachment, shows at most in the body's shadow
([visuals and attachments](../engine/rendering.md#visuals-and-attachments)).

### The session rules

**Two session rules, host-authored:** `xrr_rescue` (the feature, `XRR_SET_RESCUE`, bit 13) and
`xrr_rescue_medkit` (whether a rescue spends and applies a medkit, `XRR_SET_RESCUE_MEDKIT`, bit 14),
both default on (`core/xrr_settings.h`). The host's `push_session_rules()`
(`xrr_travel_settings_authority.script`) publishes them on the MCM authority overlay; no message of
their own. How a peer's options panel shows them locked is in
[locked option panels](coop_ui.md#locked-option-panels); it reads `XrrPlayers():RescueEnabled()` /
`RescueNeedsMedkit()`, the same resolver.

**Every machine reads the host's value,** because the downed player's machine decides wound or kill
and the rescuer's machine whether a hold may start. `session_rule` reads the overlay on a connected
peer when the host authored the key, and the local flag otherwise. `xrr_rescue` is cached in
`s_rule_rescue`, refreshed once per in-session frame, because `armed()` runs every condition tick.
Until a session's first frame refreshes it, `armed()` reads the last cached value (`true` at process
start); a peer whose overlay has not arrived yet reads its local flag.
- **`xrr_rescue` off:** `armed()` is false, a lethal hit kills, and a player already down exits with
  `GATE` at current health. `xrr_wounded_debug` still overrides.
- **`xrr_rescue_medkit` off:** the hold runs with `""`, so the need-medkit prompt stays hidden; the
  owner skips `ApplyItemEffects`, and the rescuer skips the consume, whose fallback would spend a
  medkit nobody committed. `xrr_on_actor_revived(0, "")` can fire.

**Debug:** `xrr_wounded_debug <on|off|enter|exit>` (`CCC_XrrWoundedDebug`) arms the feature solo and
forces entry or exit.

## Decisions that stand

These are the project owner's decisions. Do not reverse them unprompted.

Avatar:
- **The "proxy" vocabulary stays.** Renaming the post-`CProxyStalker` names is not worth it. The
  blocker is the Lua-visible binding names (`IsProxySafemode`, `IsProxyWeaponStrapped`), which fail
  silently at runtime if a call site is missed.
- **No custom server entity and no Lua binder.** The avatar is a stock `CSE_ALifeCreatureActor`,
  paired in the factory like vanilla's actor row.
- **No global `IsStalker` flip.** Many vanilla gates must keep excluding the avatar, so the swap is
  per site ([class tests](../engine/actor-and-avatar.md#class-tests)).
- **No per-item body rig.** The outfit visual replaces the whole body.
- **No faction-ID card for avatars.** The mod's card does not render when driven from outside its own
  flow; revisit only on a complaint.
- **The relaxed stance and the outfit-change gesture are deliberately not session-gated.** Both show
  on the local player's own third-person body and shadow in solo too, an accepted exception to
  "vanilla unchanged when inactive"; do not gate them. Accepted with it: no crouched relaxed idle; it ignores the device torso
  (legs stay ready with a PDA, relax with a detector and empty hands); knife, grenade and artefact keep
  the ready stance in safe mode.
- **The calm bolt hold is for the bolt only.** Do not extend it to the other slots that file the same
  fidget clip.
- **Ladder facing rides the receiver.** Since the body yaw is `-r_model_yaw`, the wire carries camera
  yaw on a ladder, and the receiver's own `g_LadderOrient()` restores the facing. Tested, accepted.
- **`xrr_net_sim` is never saved.** Fake lag that survived a restart would be worse.

Literal player ids:
- **No engine-side id or relation lie.** Returning 0 from `CScriptGameObject::ID` corrupts every table
  keyed by it; making a neutral peer read as a friend through `RELATION_REGISTRY` flips `is_enemy`, the
  crosshair, meet, dialogs and companion targeting, unscoped. `xrr_proxy_goodwill_fallback` is real
  quest-goodwill inheritance, not a precedent.
- **No Lua `game_object.id` shim.** One accessor is both a comparison and a key, ids leak into stored
  fields, and `:id()` is the hottest call in the VM.
- **A literal in a mod body is rewritten, never replicated** around a long prefix: a replica of Useful
  Idiots' last five gates would skip its safe-zone and story gates.
- **The danger swap sits at `evaluate`, not `is_danger`.** `eval_danger` evaluates its inertion
  condlist against `db.actor` before calling `is_danger`, so a swap there alone would let a peer's shot
  through and hold NPCs in danger far longer (GAMMA's `ai_tweaks\xr_danger.ltx`: 3000 ms for a
  non-enemy actor, 45000 ms otherwise).
- **"Any player" sites are fixed per task when reported,** not swept.

Record and goodwill:
- **The peer owns rank and reputation; the host persists them.** An avatar cannot see the peer's local
  earnings, so making it the accumulator is futile.
- **Engine cascade credit is applied with the C++ setters, never `game_statistics.increment_*`,** so a
  mod scaling Lua gains (GAMMA quarters `increment_rank`) does not scale engine credit.
- **Health uses the engine's seam; the condition blob keeps only fields with none.**
- **Never hand world-create a dead actor.** A CSE spawn at 0 or below hangs the load screen, and
  `m_level_death_time` makes `AlreadyDie()` true so `Die()` never runs. Spawn at 0.01, kill at
  world-live, and only after `last_alive`: `PLAYER_DIED` is an edge off it, so an earlier kill sends
  nothing and freezes the stream.
- **Goodwill is captured at the engine setter, not in Lua.** `inc_faction_goodwill_to_actor`'s side
  changes are random, so the host's roll cannot be recomputed, and a measure around wrapped Lua effects
  misses scripts that call `change_factions_community_num` directly. A pending list drained per tick
  loses writes across an avatar release and a host load.
- **Shared by default, own only inside a scope.** Over-sharing is fixed at its source with a scope,
  never with a filter.
- **Negative goodwill is legal and kept.** A positive-only filter discards every legitimate negative.
- **Shared side effects can push a peer negative** (vanilla's `> 0` guards are evaluated on the host's
  actor); accepted. Restrictor penalties (the mercs' theft penalty in `cit_killers_smart_logic.ltx`)
  stay shared.
- **Warfare and Azazel faction-goodwill sets are not supported in co-op.**
  `set_community_goodwill_for_faction` writes the host's faction toward id 0, which is wrong for a peer
  of another faction.
- **The cross-faction community term is not compensated** in the goodwill fallback: a peer of another
  faction keeps its own faction's standing.
- **The disguise "exposed" news tip is not needed.**
- **The exposure's goodwill hit stays dead.** Making it work would turn it into a shared, party-wide
  goodwill write.

Wounded and rescue:
- **Rescue rules:** no give-up action; no one-shot deaths; the feature needs at least 2 connected
  players and exits at current health when the session drops below that; vanilla NPC targeting of a
  downed player; rescue on held F; a flat revive health, not scaled by medkit tier; fully disarmed
  while wounded; no special PvP or friendly-fire rules; the only failure clock is the bleed-out.
- **The engine clamp, not a hand-rolled death veto.** Entry drives `killing_hit_treshold`,
  `last_chance_health` and `invulnerable_time` (vanilla's two-hits-death, all 0 in Anomaly's
  `actor.ltx`); disarming reloads the difficulty's own values. Damage is staged and applied on the condition tick, so that one seam sees the lethal
  delta before it commits.
- **Wounded is state, not an event.** It rides the movement word that picks the crawl, so state and
  pose arrive in one packet. Do not add a join seed or an edge-driven wounded set.
- **The owner grants, first request wins; the rescuer spends only on a grant.** No lock state to leak
  on a disconnect, no double burn.
- **The bleed-out cap is in real seconds:** the window is a teammate's run, which `time_factor` must not
  shrink.
- **Torch, night vision and crouch are deliberately not blocked while wounded;** crouch shows nothing,
  since the crawl overrides the pose, and changes nothing, since the crawl ignores its speed factors.
- **"Disable rescue" means no wounded state at all;** a crawl without a rescue would only delay death.
- **A rule flipped mid-hold is not re-validated;** a free revive or a spent medkit are both harmless.
- **Both rules are phrased positively and default on,** so an old install behaves as before and no
  checkbox is a double negative.
- **A one-clip gesture gets no sequencer.** The NPC `cr_medical_*` bookends exist because an AI enters
  from any state; a fixed-length player gesture is one clip on the deadline channel. A clip family (the
  loot kneel) gets one, on the machine that renders it. A single-clip [emote](#emotes) runs on the same
  machine, because the own body must play it too and movement must end it on every body at once.
- **One owner of "a hold is running,"** with no second deadline guarding it: a stuck lock is the worst
  failure this feature can have, and a second owner is how you get one.
- **The hold lock is the talking gate** (`CActor::CanMove`), not "everything but F".
  `CActorInputHandler` is rejected: a single slot the Controller owns, and
  `set_input_external_handler` zeroes `mstate_wishful`, which would stand a crouched rescuer up.
- **The hold is kept by latched target and distance,** because the zoom moves the HUD pick off the body
  and a pick-kept hold would break and re-arm in a loop.
- **The 5.77 s kneel clip is cut at the 3 s hold (plus the receiver's 200 ms pad),** or the avatar would kneel on after the rescuer can
  walk and slide. A 3 s re-cut from Leer is still the better fix.
- **Leer's rescue script is not ported.** It was a second owner of the hold, wrote `m_FPCam` through
  `set_cam_custom_position_direction`, blocked every bind in Lua (Esc, console and pause too), wrote
  `hud_fov` through the console, and read the local `xrr_rescue_medkit`. Each has a C++ replacement.
- **Accepted cosmetic gaps:** with the medkit rule off the hands still show an injection; one world
  model, so third person always shows the general skin; a broken hold's remote sound plays out, since
  `PEER_ANIM`'s cancel stops prop, overlay and full-body only; the first-person skin is fixed at arm
  but the medkit spent is picked at completion, so they can differ if the inventory changes mid-hold.

Loot kneel:
- **The sender sends only edges; the avatar owns every transition** on the clip-end signal. A
  wall-clock timer is one frame late, which is a visible frame-0 pop.
- **No watch on the after-loot input lock** (`g_bDisableAllInput`): vanilla starts it one update late
  and lam2 toggles it per action. An edge at UI close gives the same picture without grace constants.
- **No per-mod code:** vanilla callbacks and one `Loot` wrap cover vanilla, FDDA and Redone.
- **The held item is hidden by render only,** not holstered.
- **Not bugs:** eating mid-loot cannot happen; slight overlaps with another gesture are accepted;
  `xrr_leer_loot_creature` and the ledge-branch clips are out.

## Known gaps

Behaviour:
- **A joiner does not see a running gesture.** `send_full` carries no phased state, so a player who is
  sitting or kneeling stands on the joiner's screen until their next gesture.
- **A standing turn's legs step.** `make_Interpolation` never lerps `o_model` (the `r_model_yaw` lerp is
  commented out in `Actor_Network.cpp`), so the legs turn at packet cadence: about 22° per packet at
  60 ms, since a standing turn runs at 360°/s. A higher send rate does not fix it. The fix is a
  per-frame orientation smoother in `CXrrPeerAvatar::UpdateCL` that writes `NET_Last.o_model`, and
  `unaffected_r_torso` only when `!m_bInInterpolation`.
- **After a packet gap, the body may need more than one correction.** The prediction step count comes
  from lag only; it should add the time since the previous packet.
- **A relayed sample's lag is built, not run in-game †.** With three or more players the upstream lag
  field carries the owner → host leg; no run has read the step count a third player gets.
- **The starter items can fire before the avatar's gear is materialised †.** `xrr_on_peer_new_character`
  runs at the first `PEER_LIVE` that finds the avatar online (`fire_peer_new_character`), which does
  not wait for the peer's gear. A grant postponed because the avatar was not online yet is lost on a
  host save load: `fresh_character` is never saved.
- **A start from standing slides a little.** An immediate send on the `mcAnyMove` edge would remove it.
- **An edge can reach the avatar before the equip that gives it the weapon.** `PLAYER_EQUIPPED` is a
  250 ms poll; edges go at once. It converges on the next equip.
- **Belt and backpack placement do not follow** on the avatar; only weapon, outfit, helmet and torch
  reconcile by id.
- **Night vision is not restored** after a gear restore: the lights mask has no night-vision bit.
- **A later joiner misses an earlier peer's hand device and worn light** until that peer changes
  them. The host relays `PLAYER_EQUIPPED` live and never replays one to a new joiner, and neither
  field reaches it any other way (a head torch's light rides its own CSE state). †
- **The first launcher shot after a fresh equip can be a dud** (the asynchronous rocket attach).
- **The avatar drift is a second writer of rank and reputation** †. `forward_progress_delta` moves the
  record as it sends `PEER_PROGRESS_DELTA`, and `xrr_absorb_proxy_progress_drift` moves it at a
  release, while the peer's reports write the same fields. A report written before the peer applied
  a delta sets the record back until the peer's next report. The delta is scoped `LEVEL`, so one in
  flight at a `LOAD_LEVEL` is dropped on the peer while the record keeps it, and the restore then
  pays it. An absorbed drift is replaced by the peer's next report, which does not hold it.
- **A credit is lost with its target's session** †: a transfer, refund, reward or statistic parked or
  in flight when the target's session ends ([host credits](#host-credits-and-the-restore)). For a
  transfer the sender has paid.
- **PeerDb may drift from the peer's real inventory** †. `XrrPeerDb::store_inventory` replaces the
  record, while `on_item_add` / `on_item_remove` patch it in between without a log, and a save bakes in
  whatever drift there is. No item loss is proven. To settle it, log section and id on add and remove,
  and the id-level diff in `store_inventory`.
- **Literal player ids:** `fighting_with_actor_npcs` is written only for `AC_ID`, on purpose: its
  empty-table readers (fast travel, sleep, combat music) mean "the host is in combat". An avatar's fights
  go to `xrr_patch_common`'s `fighting_players`, which `npc_on_fighting_actor` and
  `is_enemy_fighting_actor` see; the companion stealth test inside `xr_combat_ignore.is_enemy` and
  `sim_squad_scripted`'s `can_help_actor` still miss NPCs fighting a peer. `ignore_enemy_by_overrides`
  outside `is_enemy` (`heli_combat`, `ph_minigun`) still never ignores an avatar. The "any player" sites (tasks, bounty credit, companion assist, heli flags) are not fixed.
- **Vitals:** a host save and load after a peer died returns that peer alive at 1 % (the sidecar's 0.01
  floor; a fix needs a persisted died flag). A dropped connection loses the last report window of the
  condition blob, the stats blob and `PEER_PROGRESS` (5 s, 1 s, 0.5 s); a clean quit flushes them. A
  peer that left near death comes back with its wounds at full size and can bleed out in seconds.
- **Statistics:**
  - **Surrender:** `enemies_surrendered` and `killed_prisoners` are never counted for a peer, because
    the surrender mechanic itself does not reach peers. `xrs_kill_wounded`'s `npc_on_update` judges
    only the host actor, and the surrender dialog needs a `victim_surrender` that mirrors never get.
  - **Artefact list:** `game_statistics.actor_artefacts`, the dedupe list for `artefacts_found`, is not
    in the stats blob. After a fresh boot, an artefact the peer owned but was not carrying counts again
    when picked up.
  - **Ironman and difficulty flags:** the ironman, difficulty-change and debug flags behind Murky
    Spirit and Invictus are machine-local info portions, so they reset on a rejoin.
  - **Restore order:** a `STAT_INCREMENT` that lands before the `PEER_STATS` restore is overwritten by
    the restore's SET.
  - **Artefacts detected:** `artefacts_detected` misses an artefact whose zone link had not reached the
    peer yet.
- **Goodwill:** a peer-side writer
  outside a condlist that the host also runs would apply twice; none is known (watch for doubled
  `forwarded shared` lines).
- **An exposure costs no goodwill or reputation, as solo.** Vanilla `expose_actor` passes a faction
  name to `change_factions_community_num`, whose `change_community_goodwill` binding takes an int, so
  it errors before its goodwill and reputation hits; only the relation hit lands.
  `XrrDisguiseExposePenalty` applies that one hit and returns nothing, and `DISGUISE_EXPOSE` carries no
  reputation field †.
- **Disguise:** the peer's re-disguise block after an exposure checks `anybody_see` (what mirrors
  perceive), not the host's `anybody_remember`, so the host can expose it again at once. Per-NPC
  suspicion memory resets on save and load, which errs in the player's favour. Another player's
  disguise community on a copy resets to the true faction across a level change until that player's
  next disguise change.
- **Faction change:** a peer joining a new faction gets the membership (reactions, relations, disguise
  base, persistence) but not the new faction's DRX storyline or the old one's cleanup. Those scripts
  are host-delegated and blind to the peer's a-life.
- **Peer-side Lua can still write its own community matrix** mid-session. A live writer is
  `game_relations.online_npc_on_death`, which stays registered on a peer and, with
  `alife/general/dynamic_relations` on, changes the matrix for a mirror's death through
  `change_faction_relations`, with the peer's own war, alliance and cease-fire news and its own
  `reset_goodwill`; a pegged value is re-rolled at random on each machine †. No gate refuses it
  ([network architecture §7](../designs/architecture/xrr_network_architecture.md#7-rejected-alternatives)).
  A refusal in `SetCommunityRelation` would refuse the host's own snapshot and deltas, which pass
  the same setter with no apply marker. A refusal at `relation_registry.set_community_relation`
  would leave `change_faction_relations` seeing no change, so the peer would get no news and no
  `reset_goodwill`, which the host's delta, applied in C++, does not replay. The host's delta comes
  only when its own cell changes; the full snapshot at every `CLIENT_READY`
  (`xrr_send_community_relations_snapshot`) replaces the peer's matrix.
- **Personal goodwill reaches a peer only on a sync trigger** †. A host script write
  (`set_goodwill`, `force_set_goodwill`, `set_relation`) has no hook; it reaches the peer with the
  next `RELATION_SYNC` (the avatar spawn, a peer's hit, a community-goodwill apply onto the avatar)
  or the one-entry send at an NPC's online or community change. `host_send_relation_sync` skips
  zero entries, so a value returned to 0 reaches the peer only through that one-entry send. A
  peer's own write (a non-delegated dialog action such as `dialogs.set_enemy`, or the condlist
  effect `lttz_set_squad_enemy_to_actor`) lands on its mirror only, and the host never learns.
- **Wounded polish is not built:** transition clips, a heartbeat or vignette, the rescuer's progress
  echoed on the downed player's screen, a world marker over downed players, MCM sliders for the tunables.
- **Loot kneel:** a tall box whose origin is at floor level still kneels. Whether Momopate's Loot
  Stabilizer and Immersive Skinning keep `self.loot` shrinking synchronously and `IsShown()` final when
  `UIMutantLoot.Loot` returns is unverified.
- **Shipping blocker:** Leer has not confirmed that the Heart of Chernobyl injector models and three
  texture sets may be redistributed, nor the credit.

Code:
- `FLAG_FIRING`, `FLAG_RELOAD`, `FLAG_MENTAL_LO` and `FLAG_CROUCH` are set by `derive_player_flags`
  but nothing on the avatar reads them; crouch reaches it through the movement word.
- On the host, `finish_player_state` builds a nickname string and does a string-keyed `XrrPeerDb::find`
  for every inbound `PLAYER_STATE`. PeerDb has no netid-keyed lookup.
- The 60 ms send period has not been re-derived for the restored interpolation window.
- Deferred: remove the 14 STogether detector motions from the OMF merge (the XRMPE set covers them).

## Where the code lives

| Module | What it does |
|---|---|
| `player/xrr_player_sync.*` | `PLAYER_STATE` mask and tick, `send_full`, the equip poll and outfit gesture, the weapon view, flags, `PEER_PUSH`, `PLAYER_DIED`, the local phased gesture |
| `player/xrr_emote.*` + `xrr_emotes.script` | Emotes: the start rules, the third-person view, the keys that end one; the wheel |
| `net/xrr_rpc_player_sync.cpp` | Most receivers, the host relay, `finish_player_state`; the `WPN_STATE_EDGE` and `PEER_ANIM` senders |
| `net/xrr_rpc_npc_hit.cpp`, `sync/xrr_grenade_send.cpp`, `net/xrr_item_intent_send.cpp` | Avatar hits, grenade throws, item intents |
| `player/xrr_peer_avatar.*` | `CXrrPeerAvatar`: `apply_player_state`, `apply_equipped`, `apply_weapon_edge`, `apply_weapon_state`, `play_use_anim`, `Hit`, `Die` |
| `player/xrr_player_dummy_registry.*` | netid ↔ avatar ids, the parked `PLAYER_EQUIPPED` |
| `player/xrr_peer_proxy.cpp` | The host's avatar spawn and the restores sent with it; the host actor's wire id |
| `player/xrr_peer_db.*`, `player/xrr_peer_data.h` | PeerDb and its sidecar |
| `sync/xrr_peer_report.*`, `xrr_patch_pda.script` | Rank, reputation, money, statistics, condition and vars; the PDA ranking |
| `sync/xrr_relation_sync.*` | Goodwill sharing and forwarding, the fallback, the community matrix, NPC communities |
| `sync/xrr_disguise_sync.*` + `xrr_patch_disguise.script` | Disguise and true faction |
| `core/xrr_script_rewrite.cpp`, `configs/xrr_rewrites/` | The load-time rewrite of literal player tests |
| `sync/xrr_wounded.*` + `xrr_wounded.script` | Wounded state, the session rules, rescue |
| `sync/xrr_wounded_view.*`, `ui/xrr_wounded_render.cpp`, `player/xrr_prop.h` + `xrr_avatar_prop.cpp` | The rescuer's first-person layer; hint, prompt and ring; hand props |
| `mirror/xrr_device_torso.*`, `player/xrr_phased_gesture.*`, `xrr_loot_gesture.script` | Hand-device torso, phased gestures, the loot kneel's sender |

## Log lines

- `[xrRazom][player-sync] send_full to peer=…` (host) and `send_full to host (reliable)` (peer): the
  join seed was sent; a seed whose send failed prints no `send_full` line †.
- `[xrRazom][avatar-interp] lvInterpSteps=N (fixed_step=…, blend window ~… ms)`: logged when the window
  changes. N is 10 when healthy; 0 means the interpolation window is gone. The dedupe is a
  process-lifetime static, so a same-process rejoin with the same window logs nothing.
- `[xrRazom][rewrite] <section>: N site(s) registered from <file>`, `… N site(s) rewritten`,
  `[xrRazom][rewrite] INSTALL FAILED: …`: a literal-id rewrite installed or not.
- `[xrRazom][progress] fwd peer=… rank+… rep+…` (host): drift forwarded. `absorb id=…`: drift banked on
  a disconnect. `restore rank=… rep=… money=…` and `delta rank… rep… -> actor …` (peer): a restore or a
  drift applied.
- `[xrRazom][progress] CLIENT_READY rank=… rep=… taken (new character)` or `… ignored -> record
  rank=… rep=…` (host): whether `CLIENT_READY` wrote the record.
- `[xrRazom][money] sent N to peer … (host sender)`, `sent N to … (via host)`, `relayed N: A -> B`,
  `received N from …`, `refunded N (target … unreachable)`; failures: `send of N … failed — nothing
  deducted`, `send of N refused: this world's progress restore has not landed` (peer), `target …
  unreachable — refunded N to …`, `refund of N to … failed — the money is lost`, `credit: no local
  actor — N lost`.
- `[xrRazom][PeerDb] store_inventory nick=… items=… stored=…` carries no money.
- `[xrRazom][progress] record peer=<netid> money=… rank=… rep=…` (host): a `PEER_PROGRESS` report
  changed the record.
- `[xrRazom][credit] parked <TYPE> until this world's restore (N parked)`, `progress latch set
  (PEER_STATS restore)` / `cleared (LOAD_LEVEL)`, `replayed N parked credits after the restore`,
  `! [xrRazom][credit] dropped N parked credits (<reason>)` (peer).
- `[xrRazom][goodwill] … -> host actor, shared|own`, `shared: N avatar(s), M saved row(s)`: a goodwill
  write and where it went. `PEER_GOODWILL from '<nick>': …` (host): a peer's write and its outcome.
  `… -> avatar …` with a traceback: a stray write aimed at an avatar. `world not live, not forwarded`
  (peer): a gated write.
- `[xrRazom][disguise] restored disguise as …` (peer): the restore applied.
- `[xrRazom][wounded] ENTER cause=… hp=… rad=…`, `EXIT reason=…`, `RESCUE_REQUEST -> …`,
  `RESCUE_REQUEST from … -> granted|denied`, `REVIVE hp=… rad … -> …`, `RESCUE_RESULT …`,
  `peer … is DOWN`, `peer … is UP (reason=…)`. `local actor recreated — …`: an actor respawn forgot
  the state; `rescue granted but no medkit left to consume` (rescuer): a grant with nothing to spend.
- `PLAYER_STATE: no avatar` while a join bulk applies is noise: the host's avatar spawns a few seconds
  after the peer's world is ready. It logs once per sender and message until that avatar resolves.
