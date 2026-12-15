# NPC mirror sync: the live layer

How a mirror NPC moves, fires, takes hits, uses its abilities, talks and follows as a companion on a
peer once it exists, and how it goes away. [world_sync_creatures.md](world_sync_creatures.md) covers how a mirror is created and kept
passive; read it first. Engine behaviour lives in
[mirror-npcs.md](../engine/mirror-npcs.md) (mirror AI, interpolation, abilities),
[actor-and-avatar.md](../engine/actor-and-avatar.md) (hits) and
[networking.md](../engine/networking.md) (dispatch, the NPC stream rates); this guide links there
instead of repeating it. Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise.

**In short:** the host runs every NPC's AI and streams what a peer needs to draw it. Pose, aim and
flags go out per tick as an unreliable delta, one packet per peer, sent more often for what that peer
can see. Discrete events (weapon changes and states, invulnerability, planner and control-com edges,
shells fired) go out reliably to every peer. The peer feeds the stream into the engine's own interpolation and replays the events
through the engine's own weapon and control-com code. Every hit, in either direction, is judged on the
host: a peer's shot on a mirror is relayed and echoed back, and the host's NPCs hit a peer's avatar for
real. Monster attacks on a peer's avatar run on the host and reach that peer as effects. Talking to an
NPC is a lock the host grants. Companions are one host roster that every player orders. On teardown
the engine destroys the mirrors itself.

## Contents

- [The NPC stream](#the-npc-stream)
- [The sim bubble and the scope tier](#the-sim-bubble-and-the-scope-tier)
- [Weapon fire and reload](#weapon-fire-and-reload)
- [Hits](#hits)
- [Player-owned hit perks](#player-owned-hit-perks)
- [Monster abilities](#monster-abilities)
- [Telekinesis](#telekinesis)
- [Helicopters](#helicopters)
- [Meet, talk and the wounded dialog](#meet-talk-and-the-wounded-dialog)
- [Companions](#companions)
- [Teardown](#teardown)
- [Log lines](#log-lines)
- [Decisions that stand](#decisions-that-stand)
- [Known gaps](#known-gaps)

## The NPC stream

A far mirror moves smoothly only when three limits are lifted together, and each one alone keeps it
stepping and snapping:
- **the host must have new state:** the crow wedge reaches the 200 m send cone
  ([the sim bubble](#the-sim-bubble-and-the-scope-tier));
- **the tick must have room to send it:** sends are budgeted by bytes and ordered by lateness
  ([host: one tick](#host-one-tick));
- **the peer's buffer must outlast the send interval:** samples are stamped `J` deeper on the mirror's
  timeline ([peer: applying a sample](#peer-applying-a-sample)).

Run in the scripted pump-station test (`tools/xrr_test/tests/npc_stream_budget.lua`) and judged by eye
on base Anomaly with one peer on the host's machine; GAMMA has run scripted with two peers under light
load only.

### Host: one tick

`XrrAiBroadcast::on_host_tick` (`ai/xrr_ai_broadcast.cpp`) runs on the host's main thread from
`XrrNetManager::run_host_broadcasts`, once per frame, while the host has peers and is not settling
after a transition. It ticks when 16 ms have elapsed (`XRR_TICK_PERIOD_MS`), at most once per frame.
Below 62.5 FPS the tick is the frame, so every interval below stretches with it. The carried remainder
(`m_accum`) is capped at one period, so a long slow stretch leaves no backlog that would tick every
frame afterwards. The Hz figures below assume a host at 62.5 FPS or more.

1. **One transmit entry per ready peer** (`PeerTx`). It holds the peer's avatar position, the avatar's
   body facing flattened to the horizontal plane (the stand-in for its camera), and whether the peer is
   scoped. The host's own actor is not a receiver: the host draws the real NPCs.
2. **The eligibility sweep.** For each tracked NPC that is alive and has a `NET` queue, and for each
   peer, `relevance_skip` gives the interval at which this peer wants it. The NPC is due for a peer when
   that many ticks have passed since its last check for that peer. An NPC due for no peer is skipped.
   The sweep also takes each pair's lateness, the ticks since its last check divided by that interval.
   A peer with no baseline for the NPC yet counts as infinitely late.
3. **Latest first.** The due list is sorted: NPCs with an infinitely late peer first, then by their
   largest finite lateness. Lateness is relative to each NPC's own interval, so with one peer, overload
   slows every tier by the same factor, and an NPC left out grows later every tick until it wins. One
   order serves every peer, keyed on an NPC's latest peer, so with several peers a packet does not fill
   in that peer's own order: an NPC 1.0 late for peer A and 5.0 for peer B takes A's room ahead of one
   4.0 late for A alone. It corrects itself, as the skipped NPC grows later each tick †. When a peer
   joins, every NPC is new to it, and the finite part keeps the other peers' latest NPCs first. Part-way
   through, the NPCs still new to the joiner sort ahead of every other NPC, however late: about 9 ticks
   at 234 NPCs.
4. **Extract once per NPC** (`extract_and_dispatch_global`), at most `XRR_EXTRACT_CEIL` (64) per tick,
   a CPU bound. An NPC is extracted only if one of its due peers' packets has room for another entry;
   one due only for full peers is skipped untouched and stays due. Extraction reads the NPC's state and
   detects its reliable edges against the entity-wide baseline (below), so a peer skipped for room
   does not miss an edge another peer received. An NPC not extracted sends its edges later, to every
   peer, and an edge that rises and falls between two extractions is not seen at all.
5. **One delta per due peer with room.** The state is compared with what that peer last received, and
   the changed fields (`AiStateMask`) are appended to that peer's packet. The room test comes before the
   peer's baseline is created, so a skip never leaves an empty baseline behind.
6. **Flush:** one `ALIFE_NPC_STATE_BULK` per peer, through `xrr_send_to_conn_unreliable` with NoNagle,
   so it is not held back to coalesce with later messages. It still goes out behind whatever was queued
   earlier in the frame (see [the packet](#the-packet)).

The NPCs it tracks (`m_alive_npcs`) are seeded from the object list on the first tick, then added as
they come online. An id whose object is gone is pruned, with all its baselines, so a reused id never
looks like a known NPC. Avatars are never tracked.

### Relevance

`relevance_skip` decides how often each peer gets each NPC. The constants are in
`ai/xrr_ai_broadcast.h`.

| Where the NPC is, seen from the peer | Interval |
|---|---|
| 0–50 m | every tick (~60 Hz) |
| 50–100 m | every 3rd tick (~20 Hz) |
| 100–200 m | every 3rd (~20 Hz) |
| past 200 m | every 8th (~7.5 Hz), but only inside the cone-leave grace: nothing past 200 m is in the cone, so in practice every 12th (~5 Hz) |
| outside the view cone | every 12th or slower (≤ 5 Hz) |
| inside a scoped peer's sightline | every 3rd or faster (≥ 20 Hz) |

- **The view cone** is a 30 m sphere in any direction, plus a wedge of about 140° in front of the
  avatar out to 200 m. An avatar whose facing is unknown counts everything as in the cone.
- **Out of the cone** an NPC is throttled, never frozen. A frozen NPC would leave the peer's mirror
  stuck, and would leave that peer's delta baseline describing a state the peer no longer has.
- **Leaving the cone** keeps the in-cone rate for 18 more ticks, so a turn of the head does not
  throttle an NPC that is about to come back into view.
- **The scope tier** applies while the peer looks through a scope or binoculars: a 30° sightline out to
  600 m is sent every 3rd tick or faster. See [the sim bubble](#the-sim-bubble-and-the-scope-tier) for why
  a faster send rate needs a matching host-side change.

### Two baselines

- **`AiSentState`, per NPC:** the stalker planner state, the held weapon's section and the torch
  scan. Edges are detected against it, so each edge fires exactly once,
  whatever the number of peers.
- **`PeerSentState`, per NPC and per peer:** what that peer last received (pose, yaw, aim, health,
  flags with slot and velocity tier, torch, aim target), plus its tick and cone stamps. Deltas are computed against it.

A per-peer entry is created the first time the NPC is due for that peer, and then sends the full mask.
`prune_peer` drops a peer's entries at its disconnect, because a rejoin can reuse its netid.

**What every packet carries regardless of the delta:**
- A heartbeat: after 150 ticks without a send to a peer, the pose, yaw, aim, health and flags go out in
  full.
- The torch bit for a stalker and the aim target for a monster, on every send. They change as edges,
  and an edge lost with an unreliable packet would otherwise never be re-sent.

**Aim targets are rewritten per receiver.** An NPC aiming at the host's actor (id 0 on the host) is
sent as aiming at `XRR_PARENT_HOST_ACTOR`. An NPC aiming at the receiving peer's own avatar is sent as
`XRR_AIM_TARGET_SELF` (0xFFFE), because a peer has no mirror of its own avatar: its own actor is the
target.

**The aim target is a monster's only.** A stalker mirror's head takes the host's own head angles from
the stream (`mirror_stalker_after_inherited`, `mirror/xrr_mirror_stalker.cpp`) and never angles
recomputed from the host's sight target: the host's NPC can hold a target while facing away from it,
walking backwards with its torso turned from it, and a mirror that tracked the target itself turned
towards it and snapped on every target change.

### The packet

`ALIFE_NPC_STATE_BULK` is `u32 tick, u32 host_ms, u16 count`, then the entries. `host_ms` is the
host's `timeServer()`, the sender's timeline for every sample in the packet. One packet per peer per
tick must fit 1100 bytes, a single UDP datagram, because an unreliable message that fragments is lost
whole when one fragment drops. An entry is written only while `XRR_MAX_ENTRY_BYTES` (the worst-case
entry, rounded up) still fits, which holds the limit by construction. A second chunk per tick is not
used: the peer's receive thinning (the last 4 bulks per sender per frame, see
[networking.md](../engine/networking.md#the-inbound-queue-and-the-dispatch-pumps)) would have to keep
both. Whether GNS can still split a NoNagle bulk with data queued before it has not been checked †.

**What a full packet costs.** Up to 1,100 B × ~62 ticks ≈ 69 KB/s per peer. A dropped full packet loses
more deltas, which the next change or the heartbeat repairs. Under pressure `last_sent_tick` ages, so heartbeat resends grow
exactly when bytes are short.

### Reliable edges

The host queues these (`queue_edge`) into one `NPC_EDGE_BATCH` per frame:
- `STALKER_PLANNER_EDGE`: the stalker planner's state, which drives the mirror's torso override;
- `ALIFE_NPC_WEAPON_CHANGE`: the held weapon's section. The baseline starts empty, so the first
  extraction of an NPC arms its mirror;
- `NPC_STATE_EDGE`, sub-action first (`NpcStateEdge`, `ai/xrr_ai_flags.h`):
  - `NSE_WEAPON_STATE`: a live stalker's held weapon entering, stepping through or leaving a reload,
    as the state it enters, its reload sub-state and the weapon's id;
  - `NSE_INVULNERABLE`: a stalker's or a monster's invulnerability;
- `MONSTER_CONTROL_EDGE`: a monster's control-com edges.

The planner and weapon-change edges are detected during extraction. The others are queued by the
engine code that makes the change:
- the control-com edges, by the com itself (`xrr_send_monster_*` in `mirror/xrr_mirror_apply.cpp`):
  each begin from the host branch of its `activate()` (the jump's from `CControlJump::start_jump`,
  where its entry state is set), before anything there can end the com, so the com's own end edge
  always follows it in the batch; the end from the com's end path; the jump's grounding edge from
  `grounding`; the zombie's fake death from `zombie.cpp`;
- the weapon state: `CWeapon::SwitchState` → `xrr_on_weapon_state_switch` →
  `xrr_send_npc_weapon_state_edge` (`mirror/xrr_mirror_apply.cpp`), for a `SwitchState` of the held
  weapon into `eReload` or out of it. No other state is sent: shots ride `NPC_SHOTS`, a knife swing
  `FLAG_FIRING`, and a swap or holster `ALIFE_NPC_WEAPON_CHANGE`;
- invulnerability: the `CCustomMonster::invulnerable` setter, only on a change →
  `xrr_on_npc_invulnerable_set`. The host's own temporary writes around a relayed hit
  (`set_invulnerable_direct`, `net/xrr_rpc_npc_hit.cpp`) send nothing.

**A mirror that spawns later** takes its invulnerability from its online entry
(`PendingMirrorSpawn::invulnerable`, filled by `xrr_fill_creature_record`) at setup
(`drain_pending_mirror_setups`). An edge that arrives while the mirror's spawn or setup is still
queued writes into the queued entry (`MirrorRegistry::note_invulnerable`), so the setup never
applies an older value over it. The weapon state has no seed: the mirror spawns idle, and a reload
already running is not shown ([known gaps](#known-gaps)).

`XrrNetManager::flush_host_npc_edges` sends the batch to every ready peer (`xrr_send`, the row's `READY`), edges
first, then [`NPC_SHOTS`](#weapon-fire-and-reload): a weapon drawn and fired in one frame must arrive in
that order.

An edge detected during extraction is seen at the NPC's send rate. Once queued, every edge goes to
every peer, in view or not.

### Peer: applying a sample

`xrr_apply_npc_state_bulk` (`mirror/xrr_mirror_apply.cpp`) maps `host_ms` onto the peer's clock with
an offset plus an allowance `J`, and pushes each sample into the mirror's `NET` queue
(`apply_net_update`). The offset follows the fastest arrival; `J` (16–60 ms) covers how much later a
typical packet comes, so the mirror renders `NET_Latency + J` behind the host and a late sample still
arrives before the render time passes the previous one. How `J` is built and what it shifts:
[NPC refresh and interpolation](../engine/mirror-npcs.md#npc-refresh-and-interpolation).
`CCustomMonster::UpdateCL` then interpolates the queue, as for any vanilla network object; the rules of
that buffer are in [NPC refresh and interpolation](../engine/mirror-npcs.md#npc-refresh-and-interpolation).

- **A clock step heals the timeline.** A sample stamped more than 3000 ms behind the queue's newest
  (`TIMELINE_RESET_MS`) rebases the whole queue. A smaller backward step is nudged to one millisecond
  after the newest. Without the rebase, a clock re-sync after a level load leaves the queue's stamps in
  the future, every later sample chains onto them, and the mirror sits at the origin.
- **The apply writes `XFORM` directly only when nothing else will.** It writes the pose (yaw first,
  then position) only when all three hold:
  1. the mirror is alive;
  2. no animation drives its movement (`!animation_movement_controlled()`);
  3. it is dormant (`!processing_enabled()`), or stale: its `UpdateCL` has not run for 500 ms, or its
     clock is ahead.

  A mirror spawned by a level transition can carry the processing flag without being updated, so the
  stale test is needed beside the flag.
- **Why only then:** a mirror that `UpdateCL` drives takes its pose from the interpolation, so a raw
  write to it is overwritten before the frame draws: the dispatch pump runs in `CLevel::OnFrame`, ahead
  of the object update pass ([networking.md](../engine/networking.md#the-inbound-queue-and-the-dispatch-pumps)) †.
  The raw write matters only where no `UpdateCL` will move the mirror.
- **The capsule follows the drawn pose.** Launcher rounds, props and the actor hit a creature's capsule,
  which only the AI path step a mirror skips would move
  ([physics.md](../engine/physics.md#physics)); without a follow it stays where
  the mirror spawned. `xrr_mirror_follow_capsule` (`mirror/xrr_mirror_apply.cpp`) runs from the
  live-mirror branch of `CAI_Stalker::UpdateCL` and `CBaseMonster::UpdateCL`: it feeds the stream's XZ
  velocity, keeps the body enabled and `SetPosition`s it to `Position()`. A dormant or stale mirror,
  posed by the apply above, keeps its old capsule †.

**The torch.** `ITEM_STATE`'s `INV_F_ATTACHED` owns the torch's attach; the stream's torch bit only
switches the light, and only while the mirror is alive. `MirrorRegistry::apply_npc_torch`
(`mirror/xrr_mirror_torch.cpp`) finds the first `device_torch` in the mirror's own inventory, caches
its id and state, and re-checks the cache (same id, still on this stalker, same state) before acting.
`on_mirror_died` puts the light out (`put_out_npc_torch`).

**Stalker gait.** On a mirror, position comes from the wire while the walk cycle runs on its own, so
two mirror-only patches keep the legs steady:
- `CAI_Stalker::UpdateCL` holds the moving gait through a stop shorter than 150 ms
  (`STOP_DEBOUNCE_MS`), so a stream hiccup does not play a stop-start;
- `CStalkerAnimationManager::mirror_gait_continuity` carries the gait phase across a legs clip change,
  for up to 1 s, so the mirror does not restart on the same leg.

## The sim bubble and the scope tier

A faster send rate helps only if the host has something new to send. Vanilla simulates finely only
near the host's camera, so the host extends each of its distance throttles to the nearest player:

| Host mechanism | Vanilla measures from | xrRazom adds | Where |
|---|---|---|---|
| A-life online / offline | the host actor | the nearest avatar | `xrr_nearest_actor_distance`, [alife-objects-ids.md](../engine/alife-objects-ids.md#online-and-offline) |
| AI think rate (`shedule_Scale`) | the host camera | the nearest avatar, in any direction | `CCustomMonster::shedule_Scale` |
| Per-frame `UpdateCL` (crow) | the host camera | 25 m around each avatar, a ~140° wedge to 200 m (100 m sphere if its facing is unknown), and the scope sightline | `crow_classify`, `net/xrr_sched_views.cpp` |
| The NPC's held weapon | its owner's crow | the same, so it can fire more than once per think | `CWeapon::AlwaysTheCrow` |
| Bone computation (MT) | the host camera's frustum | a 100 m sphere around each avatar, the crow wedge to 200 m, and the scope sightline capped at fog distance | `CalculateBonesThread`, `xrEngine/EngineThreading.cpp` |

The engine facts behind each row are in
[NPC refresh and interpolation](../engine/mirror-npcs.md#npc-refresh-and-interpolation).

- **Bones matter for AI, not only for drawing.** On the MT engine, eye and aim bones come only from
  `CalculateBonesThread`. Without the peer bubble, an NPC far from the host but near a peer gets no eye
  or aim bones: it cannot see the peer, and its walk does not match its movement.
- **The think rate stays omnidirectional; only crowing is a wedge.** Decisions are cheap, and an NPC
  behind a peer still has to react to it. Per-frame updates are the expensive part.
- **The scope sightline is one rule in three copies** (send rate, crow, bones), which must change
  together ([networking.md](../engine/networking.md#the-hosts-npc-stream-rates)). The scoped signal is
  the `FLAG_AIM` bit the avatar already streams.
- **Only objects whose peer-visible motion depends on the host's update rate need a bubble.** A
  helicopter streams its pose and fires from the peer's own copy, so it needs none.

**Dials, if the scope tier regresses.** They are compile-time constants, so the host build changes.
1. Targets step under x10: lower `XRR_SCOPE_SKIP` to 2 or 1 (send rate only).
2. Targets clip out of a fast swing: lower `XRR_SCOPE_TX_COS2` to widen the sightline, in all three
   copies.
3. The reach is too short: raise the radius, in all three copies.

## Weapon fire and reload

### Shells

The host counts real shells, and the peer replays the count through the mirror's own weapon. Tracers,
muzzle flash and sound then come from engine code.

1. **Host:** `CWeaponMagazined::OnShot` (and the grenade launcher's) calls `xrr_on_weapon_shot`
   (`ai/xrr_ai_broadcast.cpp`). For a host NPC that is a stalker, it counts the shell
   (`note_npc_shot`).
2. **Host:** `flush_npc_shots` sends `NPC_SHOTS` on any frame with shells pending, to every ready peer:
   `u16 count`, then per NPC `u16 id, u8 shells`. It does not depend on the view-gated bulk.
3. **Peer:** `xrr_apply_npc_shots` (`mirror/xrr_mirror_apply.cpp`) calls `fire_mirror_shells` for each
   NPC.

`fire_mirror_shells` is shared with the avatar's `ACTOR_SHOTS`
([replaying weapons on the avatar](../engine/actor-and-avatar.md#replaying-weapons-on-the-avatar)).
It must respect how the vanilla weapon fires:
- **A burst accumulates.** `state_Fire` fires as its rate-of-fire timer allows, over several frames.
  So when the weapon is already firing, the replay extends the queue (`SetQueueSize(GetQueueSize() +
  shells)`). Only an idle weapon restarts: stop, ready, queue size, start. Restarting a firing weapon
  would drop the shells it has queued but not yet fired.
- **The magazine is refilled before each replay** (`MirrorRegistry::refill_weapon` →
  `CWeaponMagazined::RefillMagazineForMirror`). A mirror's GOAP top-up never runs, because its
  `UpdateCL` skips the object handler, and `state_Fire` stops on an empty magazine. Mirror ammo is
  cosmetic.
- **A puppeted reload is cleared first.** `FireStart` returns while the state is `eReload`, so the
  replay sets `eIdle` before a fresh burst.

Damage never rides the replay. A mirror's shots hit nothing that counts (`CShootingObject::SendHitAllowed`
is false for a remote-authored shooter); the host's real shots hit the peer's avatar, and the hit
reaches the peer as `NPC_HIT_PEER` ([the host's hits on a peer](#the-hosts-hits-on-a-peer)).

`xrr_on_weapon_shot` is also where the local actor's shot is recorded for `ACTOR_SHOTS`. `NPC_SHOTS`
carries at most 255 shells per NPC per frame.

### Reload

Reload reaches the mirror on one path, the reliable `NSE_WEAPON_STATE` edge
([reliable edges](#reliable-edges)), applied by `apply_weapon_state_sync`
(`mirror/xrr_mirror_apply.cpp`) †. The edge names its weapon, as vanilla's `GE_WPN_STATE_CHANGE`
does. The weapon swap reaches the mirror on another path (`ALIFE_NPC_WEAPON_CHANGE`) with no order
against this edge, so the mirror applies it only when the named weapon is its active item and no
slot switch is running, the same refusal as the player avatar's `CXrrPeerAvatar::apply_weapon_state`;
otherwise the edge is dropped and the reload animation is lost, instead of `eReload` pinning the hide
of a weapon being put away †. An `eReload` edge refills the magazine when it starts the reload,
then writes `SetState(eReload)` and the host's own reload sub-state. Any other state is the host's
weapon leaving its reload, and ends a puppeted one.
`FLAG_RELOAD` in an NPC's `AI_FLAGS` is never set; the bit belongs to the player stream.

The reload uses raw `SetState`, not `SwitchState`. Through `SwitchState`, the weapon's own reload
machine would finish at once on the force-filled magazine.

The raw state is not the weapon's own, so the weapon's machine can overwrite it: a burst that
finished a frame earlier has an idle switch still queued, and a shot animation that ends with no
burst running switches to idle too. The mirror therefore remembers which weapon the host is
reloading (`CAI_Stalker::m_xrr_reload_weapon`, set by the entering edge, cleared by the leaving one
or when that weapon is no longer held) and `hold_mirror_reload` (`mirror/xrr_mirror_stalker.cpp`)
puts `eReload` back each frame while no burst is being replayed.

The raw write also skips what leaving `eFire` normally does. The host can reload in the frame of its last
shot, while the mirror is still firing the shells it queued, so `IsWorking()` stays set through the
reload. During the reload that is wanted: the burst's last `NPC_SHOTS` can arrive after the reload
edge, and with `IsWorking()` set the replay only lengthens the queue; with it clear the replay would
restart the weapon and cut the reload at once. The edge that ends the reload then clears it
(`CWeaponMagazined::FireEnd`), or each later replay would keep lengthening the queue of a weapon
that is no longer in `eFire` and the mirror would never fire again. Shells queued across the reload
are dropped.

## Hits

Every hit is judged on the host. The engine half is in [Hits](../engine/actor-and-avatar.md#hits): the
draftsman, the real `weaponID` on the wire, the six steps of a peer's hit, invulnerability against the
hitting peer, and the hit-then-death order. This section is what xrRazom adds around it, all in
`net/xrr_rpc_npc_hit.cpp` unless stated otherwise.

### A peer's hit on a mirror

**Peer, send.**
- `CAI_Stalker::Hit` and `CBaseMonster::Hit` call `xrr_on_mirror_hit` and return when `xrr_peer_world()`.
  It is the first thing in `Hit`, ahead of the invulnerability gate, for live and dead victims alike.
- `xrr_on_mirror_hit` acts only on a peer with a session, for `xrr_is_npc_mirror(victim)`, and only
  when `hit.who` is the local actor (`Level().CurrentEntity()`). A hit by anything else on a mirror (an
  NPC, a zone, an explosion) is dropped: nothing is relayed and nothing is applied.
- `raise_before_hit` runs the before-hit chain on a live `CCustomMonster` whose `who` is a
  `CGameObject`. It runs at the relayed power, with no invulnerability or smart-cover gate. A corpse
  gets no raise.
- The `CScriptHit` the chain mutated is discarded. `PEER_NPC_HIT` carries the original hit: `u64` sender
  netid, `u16` victim id, `XrrHitWire`, then the [hit-scale trailer](#player-owned-hit-perks). It goes
  reliably to the host.

**Host, apply** (`xrr_handle_peer_npc_hit`).
- The attacker is the sender's avatar (`dummies().avatar_id(netid)`). With no avatar yet the hit is
  logged and dropped.
- A dead target whose physics shell is active gets a zero-damage `applyHit` impulse, the ragdoll shove,
  and nothing else: no damage, no echo.
- A live target goes through `Hit()` with the avatar as `who`, under the invulnerability rule in
  [invulnerability and relayed hits](../engine/actor-and-avatar.md#invulnerability-and-relayed-hits).
  The host's before-hit listeners run under the peer's identity (`patch_before_hit_identity_swap`,
  `xrr_patch_common.script`).
- **The echo goes only for an applied hit.** Applied means the hit was not refused as invulnerable, and
  the target's health dropped or, for a stalker, its hit memory's `last_hit_time()` changed. The host
  then sends `PEER_NPC_HIT_ECHO` reliably to the shooter only: `u16` id, `f32` health after, `f32`
  health lost, `XrrHitWire` (the original hit).
- A live target's hit ends with `xrr_request_relation_sync` for the avatar, applied or not. The request
  is coalesced. The corpse shove and an invulnerable monster's dropped hit return before it.

**Peer, echo** (`xrr_handle_peer_npc_hit_echo`).
- It acts only on a live `CCustomMonster` that is an NPC mirror.
- Health is lowered to the echoed value, never below `EPS`, and only when that is lower than the
  mirror's own. The stream may already be newer, and `NPC_DIED` delivers the death.
- `eHit` is raised with the local actor as `who`:
  - For a monster it is skipped on a boneless or lethal hit. The amount is the health lost, and the
    direction is turned into the victim's frame and inverted, as `CEntity::Hit` does.
  - For a stalker it is raised on those too, because a vanilla stalker raises from hit memory before
    `inherited::Hit`. The amount is `100 × power`, and the direction is in world space.

**Script health writes on a remote-authored object are refused.** This covers mirrors, their corpses
and avatars. The check is `xrr_script_health_write_refused` (`sync/xrr_entity_release.cpp`), used by
`CScriptGameObject::SetHealth`, `ChangeHealth` and `SetHealthEx`. It is the one guard that stops a hit
listener (GBO's `set_health_ex`, a bleeding mod) from changing a mirror's health on the peer.

### The host's hits on a peer

- **Host, send.** `CXrrPeerAvatar::Hit` relays through `xrr_relay_npc_hit_to_peer`, on a host with a
  session, for a local dummy.
  - It skips a `CCustomZone` attacker: the peer runs the synced anomaly itself.
  - The host actor's own hit goes only with `xrr_friendly_fire()`.
  - `NPC_HIT_PEER` is `u16` attacker id (0 = none), then `XrrHitWire`, sent to that peer (`xrr_send_to`).
- **Peer, apply** (`xrr_handle_npc_hit_peer`). The hit goes to the peer's own actor if it is alive. The
  attacker is the mirror, corpse or avatar at that id (`MirrorRegistry::resolve_obj`) or, if none
  resolves, the actor itself: the damage applies, with no cascade. The host player's own hit (friendly
  fire) also arrives as id 0, since the host actor's id is 0.
  - For a Wound hit from a `CBaseMonster` attacker that is its own weapon, `xrr_apply_monster_hit_fx`
    adds the monster hit feedback. That is exactly vanilla's `CBaseMonster::HitEntity` with hit marks on;
    the burer's gravi (`Strike`, marks off) gets none:
    - the `monster_claws` HUD marks;
    - an `<actor_hit_effect>_<0..7>` camera effector from the mirror's section, chosen by angle,
      skipped while `effBigMonsterHit` runs;
    - `lock_accel_from_monster_hit(power)`.

How damage lands on the peer's actor (owner-applied health) is in [health and vitals](player_sync.md#health-and-vitals).

### GAMMA before-hit consumers

As of the 2026-10 `G.A.M.M.A` profile. Each listener splits into two halves. The half that changes the
world runs on the host. The half that observes the hit runs on the hitter's machine, through
`raise_before_hit`.

| Consumer (winning copy) | What it does in before-hit | How co-op handles it |
|---|---|---|
| `grok_bo` (Close Quarter Combat copy) | `set_health_ex` on the NPC, `PBA_*` dispatch, then `power = 0.0001` | Host applies it; the peer's write is refused |
| Perk-Based Artefacts (Artefacts Reinvention) | belt perks scale damage; death perks | [Player-owned hit perks](#player-owned-hit-perks) |
| `haru_skills` | the hitter's skill multiplier | [Player-owned hit perks](#player-owned-hit-perks) |
| Living Fire (`tasks_the_living_fire`, New Tasks) | on Prometheus: `power = 0`, `set_health_ex(1)`; a player's first hit kills that player (the revenge); in the finale a gauss head shot releases him | `xrr_patch_nta`: the revenge runs on the hitter's own machine (the host skips it for a peer's hit), the finale only on the host (the peer skips it, and the host needs the peer's weapon to resolve). Prometheus is an invulnerable stalker, so the relayed hit still reaches his listeners ([invulnerability and relayed hits](../engine/actor-and-avatar.md#invulnerability-and-relayed-hits)) |
| `grok_killing_friends_reduces_goodwill` | tests `draftsman:id() == 0` or a companion | The peer's own raise records the aggression; `xrr_patch_killing_friends` runs `relation_kill_check` in the own-goodwill scope on both sides |
| `gameplay_silent_kills`, Catspaw's `stealth_kill_detection` | credit a silent kill | Rewrite `configs/xrr_rewrites/xrr_silent_kills.ltx` (`XrrIsPlayerId`); `xrr_patch_silent_kills` turns it off on a peer, so only the host judges, and `xrr_patch_stealth_kill_detection` credits the peer |
| Arszi's Mutants Bleeding | — | Off in GAMMA: the enabled fixes mod ships an empty `arszi_mutant_bleeding.script` |
| New Tasks kill tasks (`tasks_brain_game`, `tasks_gambling_with_life`) | void a kill: a controller head hit; a bloodsucker hit by anything but the player's knife (`draftsman:id() ~= AC_ID`, `nta_utils.is_strike`, `is_axe`) | The host judges a peer's hit under the identity swap, so `AC_ID` and `is_axe`'s `db.actor` are the avatar; bone and hit type ride `XrrHitWire`. The death-time credit is the rewrite `configs/xrr_rewrites/xrr_nta.ltx` ([mod notes](../gamma/mods/new_tasks_itheon.md#kill-tasks)) |
| Mystery of the Swamps (New Tasks) | particles at the hit bone on its Baba Yaga controller | Cosmetic: the host plays them on the applied hit, the peer through its raise |

The host-side declines that drop the player-owned half are `xrr_patch_skills`, `xrr_patch_pba`,
`xrr_patch_npe_tutorial`, `xrr_patch_rostok_peace_zone` and `xrr_patch_nta`. The profile's other
before-hit consumers were not re-read: `xcv_phantoms`, Stealth Overhaul, Hit Effects, Voiced Actor, Body
Health System, AI Rework, `half_damage`, `hxf_tough_important_npcs`,
`grok_additional_storyline_npc_invincible`, `grok_no_npc_friendly_fire`, `npe_gamma_tutorial_ammo_mcm`,
`visual_memory_manager`, `grok_sin_allied_to_mutants`, `gameplay_peace_zone`, `drx_da_main` and
`momo_multihit_fix`. Re-run
the sweep when the GAMMA profile changes.

## Player-owned hit perks

Some before-hit consumers change damage from state that only the hitter has: its belt, its skill
levels, its dice. That change happens on the peer, against the copy the peer then discards. The
host-side decline drops it again, so without help it lands nowhere. The hit-scale trailer carries it as
a factor per consumer.

### The trailer

- **Wire.** `PEER_NPC_HIT` ends with `HitScales`: `u8 n`, then `n × {u32 key, f32 factor}`. The key is
  the `crc32` of the consumer's string key (`scale_key`), computed in C++ on both sides. The trailer is
  not part of `XrrHitWire`, which other messages share. The echo re-serialises the original hit without
  it.
- **Peer.** `xrr_on_mirror_hit` makes a stack-local `HitScales` current only across `raise_before_hit`
  (the previous one is restored), then writes it after the hit.
  - `xrr_hit_scale_declare(key, factor)` does nothing when no buffer is current.
  - A repeated key multiplies into its entry.
  - A fifth distinct key is dropped with `![xrRazom] hit scale '<key>' dropped: 4 consumers already
    declared`.
- **Host.** `xrr_handle_peer_npc_hit` reads the trailer with the hit, before any early return.
  `HitScales::read` silently drops non-finite or negative factors and entries past 4. A factor of 0 is
  kept. The buffer is current only across `target->Hit()`. `xrr_hit_scale_relayed(key)` returns the
  factor, or 1.0 when no buffer is current or the key is absent. There is no upper cap: Dragon's Eye
  sets power to 1000.
- **Lua.** `XrrPlayers():DeclareHitScale(key, factor)` and `XrrPlayers():RelayedHitScale(key)`
  (`net/xrr_net_script.cpp`).

**A consumer follows one rule.**
- Its peer branch measures `power` before and after its own body, and declares `after / before` when
  `before > 0` and the power changed.
- Its host branch, where the draftsman or `db.actor` is a player dummy, multiplies `power` by
  `RelayedHitScale(key)` at the same call site instead of running the body.
- A consumer that declares nothing keeps the old behaviour: its change lands nowhere.

### Consumers today

Both are in `xrRazom/gamedata/scripts/`.

**`xrr_patch_skills`** (key `"haru_skills"`).
- It wraps `haru_skills.creature_on_before_hit` and re-registers it on `npc_on_before_hit` and
  `monster_on_before_hit`.
- Drafted by a player dummy (only on the host): it scales the power and returns without running the body.
- Peer (`XrrPeering`): it runs the body and declares the ratio.
- Otherwise it runs vanilla.
- Verb `skills:scavenge`: the peer runs `scavanger_effect` with scavenging skill 0 (XP only) and,
  when its skill is above 0, forwards it. The host, for a dead NPC, runs the roll with the skill clamped to 0..100.
  `death_manager.create_release_item` is wrapped to remove the `haruka_scavenger` time event while
  `xrr_looting_for_peer`.

**`xrr_patch_pba`** (key `"pba"`). The live script is the G.A.M.M.A. Artefacts Reinvention copy;
`grok_bo` dispatches PBA's stalker perks itself, so `perk_based_artefacts.process_artefacts` is the one
chokepoint (mod note: [perk_based_artefacts.md](../gamma/mods/perk_based_artefacts.md)).
`route_perk_dispatch` wraps it:
- **Host, under a peer's identity** (`XrrPeerCount > 0` and `db.actor` is a player dummy). The two
  creature before-hit tables scale `s_hit.power` by `RelayedHitScale("pba")`. Every table returns
  without running its perks.
- **Peer**, once `install_peer_half` succeeded:
  - the before-hit tables go to `peer_before_hit`, which measures, declares and records the hit;
  - the NPC and monster death tables go to `peer_death`.
- **Otherwise** it runs the original.
- `install_peer_half` expects the perk tables it replaces (Miser's Skull, Lucifer, Thistle `af_repei`,
  Sandstone, Dragon's Eye `on_death`, Claw `af_kogot.on_death`). If one is missing it logs `perk tables
  not as expected …` and leaves the peer half off.

**The death half.**
- **The peer keeps one record per victim** (`records[id]`): `seen_at`, `hit_type`, `hit_bone`, the
  Dragon's Eye and Claw rolls as values, and `kill_bone`.
  - A record lives 30 s (`RECORD_TTL_MS`). It is cleared at death and at cleanup.
  - `note_kill_bone` runs on `npc_on_hit_callback` (`who:id() == AC_ID`, numeric bone only). On a mirror
    that callback comes only from the host's echo, so the last one is the lethal hit.
    `npc_on_hit_callback` is a stalker callback (`xr_motivator`), so a monster's record never gets a
    `kill_bone`.
  - The motivator's synthetic hit callback (bone `"from_death_callback"`) is ignored.
- **The trigger.** A stalker's death raises `artefact_on_npc_death_functions` from
  `npc_on_death_callback` (`raise_stalker_death`, `who:id() == AC_ID`). It is registered only when
  `grok_bo.PBA_odc` exists; without GBO, PBA's own handler is live. A monster's death runs PBA's own
  `monster_on_death_callback`.
- **Inside `peer_death`, the replaced bodies run.** These are Miser's Skull's death function, Dragon's
  Eye's and Claw's `on_death`. They read the record, keep their local FX, sound and Lucifer changes, and
  append to one pending request. After every perk has run, one `pba:corpse` request goes out:
  - `obj_id` is the victim;
  - `state` is `F_EXPLODE` (1) + `F_RELEASE` (2);
  - `args` is `sec|sec|…`.

  Nothing is sent when there are no sections and no flags.
- **Host, `host_corpse`.**
  - The creature must be a stalker or monster, with an id that is not the actor's and below 65535.
  - It refuses (`[xrRazom][pba] corpse request on … refused: not that peer's fresh kill`) unless the
    creature is dead, `db.storage[id].death_by_id` is the requester's avatar, and `xrr_pba_served` is not
    yet set. Then it sets `xrr_pba_served`.
  - It spawns at most 25 sections (`MAX_SECTIONS`), and only sections in `money_items` or among
    `monster_to_meat`'s values.
  - On `EXPLODE` it runs `explode_corpse`: it spawns `ied_new_blow`; once that is online, it releases the
    corpse (`xrr_release_entity`) and calls `ied:explode(0)`. On `RELEASE` alone it releases the corpse.
- **Thistle.**
  - `forward_thistle_bleed` wraps `momopate_pba_tweaks.s_event` so that, inside Thistle's
    `on_before_hit` on a peer, the timed bleed is swallowed instead of scheduled. It then sends
    `pba:bleed` with `args = amount|effect_time`, only when the swallow fired and `amount < 0`. Without momopate it logs `momopate_pba_tweaks missing …` and keeps Thistle out of the
    factor.
  - The host's `host_bleed` refuses, with a log line, on bad args, a missing creature or avatar, or an
    invulnerable victim whose `relation(avatar)` is not enemy. It clamps the amount to ≥ −1 and the
    duration to ≤ 10 s (`MAX_BLEED_S`), then runs a 10 Hz timed effect that re-resolves the NPC each
    cycle and applies `change_health(amount)` while it is alive.
  - In a session, `guard_thistle_hud` re-resolves the victim by id on each cycle of Thistle's `on_hit`
    HUD refresh. The mod holds a game object for 3.5 s, and a released mirror invalidates it.
- `keep_out_of_factor(props.af_sandstone)` applies when base Sandstone has an `on_before_hit`.
- The verbs are registered by `install_peer_half` and dispatch on the host only.

## Monster abilities

Three channels, each for a different shape of event.

| Channel | Carries | Reliable | Reaches |
|---|---|---|---|
| `MONSTER_CONTROL_EDGE` | begin and end of a control com (jump, with its grounding; rotation jump, psy hit, threaten, zombie fake death) | yes, in `NPC_EDGE_BATCH` | every peer |
| The ability byte | one sticky ability at a time, in the `AI_FLAGS` `slot` field | no, in the bulk | per the stream |
| `MONSTER_ABILITY_EFFECT` | a one-shot effect, mostly on a peer's actor | yes | the targeted peer, or every peer |

How a mirror replays a control com is in
[monster abilities on mirrors](../engine/mirror-npcs.md#monster-abilities-on-mirrors).

### The ability byte

`MonsterAbility` (`bridge/xrr_bridge_creatures.h`). On the host, `derive_monster_ability`
(`ai/xrr_ai_broadcast.cpp`) takes `CBaseMonster::xrr_ability` when an ability's own code set it, and
otherwise polls the monster. On the peer, `apply_monster_ability` (`mirror/xrr_mirror_apply.cpp`)
re-asserts the matching override animation on every sample that carries the ability.

| Value | Source on the host | On the peer |
|---|---|---|
| `MA_BURER_SHIELD` | polled | shield animation + particle |
| `MA_BURER_GRAVI_PREP`, `_FIRE` | set in `burer.cpp` | override animation |
| `MA_CONTROLLER_PSY_0`..`_3` | set in `controller_psy_hit.cpp` | none: the control edge replays the attack (the byte only keeps the override from being cleared) |
| `MA_THREATEN_ANIM` | polled: `cur_anim == eAnimThreaten` (bloodsucker, dogs, flesh) | override animation |
| `MA_BLOODSUCKER_VAMPIRE` | set in the vampire execute | override animation |
| `MA_BURER_ANTIAIM`, `MA_BURER_TELE` | polled | override animation |
| `MA_POLTER_TELE` | polled | nothing (the poltergeist is invisible) |
| `MA_ATTACK_ON_RUN_L`, `_R` | polled from the state machine's override animation | override animation |

0x0B–0x0F are unassigned. Before porting a vanilla control com to a mirror, log its `activate()` on
the host and confirm it actually starts. Most attack animations players see come from the state
machine's `set_override_animation`, which this byte already carries.

### Effects on the peer's actor

`MONSTER_ABILITY_EFFECT` is `XrrMonsterAbilityWire` (`net/xrr_rpc_monster_ability.cpp`): the source
monster, an `effect_type` sub-action (`MonsterEffectType`, `bridge/xrr_bridge_creatures.h`), one float and
one vector whose meaning depends on the sub-action. The peer reads per-monster parameters (particles,
sounds, durations) from the mirror's own section, not from the wire.

- **Targeted** (`xrr_send_monster_ability_effect`, to the peer whose avatar is the target): gravi
  prepare, hit and end; psy start and end; vampire start and end; stomp hit; poltergeist detect;
  control hit and power hit.
- **To every peer** (`xrr_broadcast_monster_ability_effect`): the gravi wave, the stomp's sound, grass
  and dust, poltergeist flame and poltergeist death, which everyone should see.

Damage never rides an effect, except the stomp's. The host's attack hits the avatar, and the hit reaches
the peer as `NPC_HIT_PEER`. On the peer, `xrr_handle_npc_hit_peer` (`net/xrr_rpc_npc_hit.cpp`) adds the
monster hit feedback (claw marks, a camera effector, a movement lock) for a monster's melee
([the host's hits on a peer](#the-hosts-hits-on-a-peer)).

### Attacking a peer's avatar

Vanilla monster abilities target `Actor()`. On the host each one also considers avatars:
- **Controller psy hit** (`controller_psy_hit.cpp`): prefers the actor, then the first live avatar it
  sees beyond the minimum range (`m_target`, `m_target_is_proxy`). Against an avatar it skips the local
  actor's effects and sends psy start and end.
- **Bloodsucker vampire:** `xrr_find_nearest_proxy` (`player/xrr_player_targeting.cpp`) picks the avatar
  and sets `xrr_vampire_proxy`.
- **Burer gravi:** the prepare and hit stages send their effects to an avatar enemy; the wave is
  broadcast.
- **Anti-aim (burer weapon pull, psy dog camera shake):** `anti_aim_ability::target`
  (`ai/monsters/anti_aim_ability.cpp`) takes an avatar enemy holding an unslung weapon
  (`xrr_avatar_weapon_in_hands`); its aim is the avatar's `cam_FirstEye()` direction, rebuilt from the
  streamed view angles. At the hit tick the host sends `ME_ANTI_AIM_HIT` instead of a local effector,
  and the peer runs the mirror's `xrr_hit_local_actor`: the camera effector and the monster's own
  callback against its actor. For the burer that is `CBurer::StaminaHit` unchanged, so the peer's own
  stamina and weapon weight decide the drop, `CBurer_BeforeWeaponDropCallback` still runs, and the
  drop is an ordinary peer drop. The throw velocity (`SetActivationSpeedOverride`) is peer-local; the
  host does not receive it (†).
- **Poltergeist flame:** `update_schedule` targets the nearest avatar in its aura radius;
  `create_flame` broadcasts every flame. On a peer, `CPoltergeist::shedule_Update` skips
  `update_schedule`, so a mirror never makes flames of its own.
- **Pseudogiant stomp:** `on_threaten_execute` skips avatars in its own blast loop, then calls
  `xrr_on_pseudogiant_stomp`. That broadcasts `ME_STOMP_FX`, on which every peer plays the mirror's
  `play_stomp_fx` (sound, grass benders, dust), then sends the stomp hit to every avatar in range and to
  the stomp's target. The peer runs the player's stomp block locally (`stomp_player` on the mirror).
  The FX goes first on the same reliable channel, so a player in the air still hears the stomp.

The peer's timed particles and effectors are dropped at level teardown: the effectors by
`xrr_monster_ability_end_objects`, the waves and particles as `PeerMonsterAbilityObjectsState`.

## Telekinesis

Burer and poltergeist telekinesis is signalling only. The prop's motion is the host's real physics,
replicated like any pushed prop.

1. **Host:** the burer's tele state (`burer_state_attack_tele_inline.h`) and the poltergeist
   (`poltergeist_telekinesis.cpp`) call `xrr_tele_on_activate`, `xrr_tele_on_fire_t` and
   `xrr_tele_on_deactivate` through the bridge.
2. **Host:** `sync/xrr_telekinesis_sync.*` sends `TELE_GRAB`, then `TELE_RELEASE` (`u16 object_id,
   u8 fire_mode`). While a prop is grabbed, the physics sync keeps it out of the settled check and the
   distance cull (`xrr_tele_is_grabbed`, `sync/xrr_physics_sync.cpp`) and re-marks it every second. A
   stale grab is dropped by `xrr_tele_host_tick`, and a joiner gets the current grabs.
3. **Physics:** lift, hover, throw and fall reach the peer through `PHYS_STATE_BULK`
   (`push_kinematic_snapshot` / `apply_kinematic_interp`).
4. **Peer:** a burer grab starts its particles, and a release stops them. A throw installs a collision
   callback on the prop (`PeerBurerCollisionCallback`, `PeerPoltergeistCollisionCallback`) that
   attributes its first impact to the monster; the poltergeist's also sets the damage fraction.

**Never write a body from the telekinesis handlers on the peer.** An enabled shell on the peer would
fight the kinematic playback, audible as overlapping collision sounds. The physics sync is the only
writer. Its journey is
[physics_push_sync_journey.md](../journeys/physics_push_sync_journey.md).

## Helicopters

How a heli reaches a peer (rows, release, the binder mute) is in
[classes with their own rules](world_sync_objects.md#classes-with-their-own-rules); how heli AI targets
an avatar is in [helicopters](../engine/actor-and-avatar.md#helicopters). This section is the live
part, in `sync/xrr_heli_sync.*` and `Helicopter.cpp` / `Helicopter2.cpp`.

A `CHelicopter` is kinematic while alive: its shell is disabled, and `MoveStep` writes `XFORM`. The
host is authoritative. On a peer every heli is a mirror, so the gate is
`xrr_is_peer_session()`.

1. **Host:** `xrr_heli_host_tick` sends `HELI_STATE` every 55 ms (~18 Hz), unreliable, to every ready
   peer: `u32` host time, `u16 count`, then per heli `u16 id`, position, quaternion, `u8 flags` (bit 0
   has enemy, bit 1 flaming), then the enemy's position when bit 0 is set. The peer drops a message
   whose host time is not newer than the last one it accepted.
2. **Peer:** the mirror branch of `CHelicopter::UpdateCL` interpolates the pose 100 ms in the past
   (lerp and slerp), holding at the newest snapshot rather than extrapolating.
3. **Peer, combat:** the mirror sets the streamed enemy position as its `m_enemy` and runs its own
   `UpdateWeapons()`. The machine gun and rockets fire from engine code, for the visuals only, like a
   mirror NPC's replayed shots:
   - its bullets send no hits (`CHelicopter::OnShot`, `HelicopterWeapon.cpp`, passes `send_hit`
     false for a mirror);
   - each rocket is marked remote-initiated at launch (`startRocket` →
     `CExplosive::xrr_mark_remote_initiator`), so it throws no fragment hits and its blast skips players.

   The peer's damage is the host's: the host heli's hits on the avatar arrive as `NPC_HIT_PEER`.
   `shedule_Update` keeps refilling the mirror's rockets.
4. **Peer, damage smoke:** the flaming bit calls `StartFlame()` once.
5. **Host → peer, death and explosion:** both ride the reliable `HELI_LIFECYCLE` (`u16 id`, `u8` event),
   so they arrive in the host's order. `DieHelicopter` sends the death edge (`xrr_on_heli_die`),
   `ExplodeHelicopter` the explosion edge (`xrr_on_heli_explode`). The peer keeps them as a mask per
   heli until the mirror's next `UpdateCL`, which plays the death first (`MirrorVisualDeath`, without
   enabling physics), then the explosion: it sets `m_mirror_explode`, so its own guarded call runs
   once. An edge that arrives before the mirror spawns waits for it; only the id's release
   (`xrr_heli_forget`) drops it.
6. **Joiner:** at `CLIENT_READY` the host sends the joiner the death edge of every heli already dead
   (`xrr_heli_send_join`). The death edges are not run in-game †.
7. **Peer → host, hits:** a hit by the peer's actor on a mirror heli is forwarded as `PEER_HELI_HIT`.
   The host applies it with the sender's avatar as attacker. `CHelicopter::Hit` raises
   `eHelicopterOnHit` for a `CActor` attacker, so the heli's brain turns on the peer.

On a peer, these `CHelicopter` methods return early (`xrr_is_peer_session()`), so neither a local brain
nor a script moves the mirror: `Hit` (after forwarding the hit), `DieHelicopter`, `ExplodeHelicopter`
(unless `m_mirror_explode` is set), `SetEnemy`, `SetDestPosition`, `goByRoundPath`,
`goPatrolByPatrolPath` and `LookAtPoint`.

**Kill credit.**
- Vanilla `heli_binder:on_hit` credits "Down to Earth" only to the actor or an NPC.
- `patch_heli_kill_attribution` (`xrr_patch_common.script`) wraps it. On a lethal hit by an avatar, it
  sends the killing peer `helicopters_downed`, plus `helicopters_downed2` when the avatar's active item
  is a launcher (`XrrPda():SendStatIncrement`), once per heli.
- It runs only on the host, because a mirror's `Hit` returns before the callback.

**Classes are reached through their module.** From outside its script, an Anomaly class is
`<module>.<class>`. Wrapping `bind_heli.heli_binder.on_hit` works; wrapping `bind_heli.on_hit` installs
nothing and raises no error.

## Meet, talk and the wounded dialog

### Meet reactions

Vanilla `xr_meet` reacts only to `db.actor`. On the host, `xrr_patch_meet.script` (installed in its
`on_game_start`) extends greet and bye, "lower your weapon", gtfo and commander threats to avatars.
Unless `XrrHosting and XrrPeerCount > 0`, each replacement just calls vanilla. With peers, it calls
vanilla and then extends the result to avatars.

- It replaces `Cmeet_manager.update`, `update_state` and `set_start_distance`,
  `evaluator_contact.evaluate`, `action_meet_wait.execute` and `xr_meet.process_npc_usability`.
- Hello and bye are tracked per player (`self.xrr_flags[pid]`).
- The focus is the nearest player in meet range, stored as an id (`self.xrr_focus_id`) and resolved at
  each use, because an avatar can be released between ticks.
- Condlists are evaluated with the avatar as "the actor"; the two conditions that ignore their argument
  are patched ([meet, talk and conditions](../engine/actor-and-avatar.md#meet-talk-and-conditions)).
  They read the avatar's safe mode (`CActor::m_bSafemode`, set from `FLAG_SAFE`) and strapped state
  (`CXrrPeerAvatar::m_xrr_strapped`, from `FLAG_STRAPPED`) through `XrrPlayers():IsProxySafemode` and
  `IsProxyWeaponStrapped`.

No message is added: the reactions ride existing channels. A meet voice line plays through
`CSoundPlayer::play`, whose hook (`sync/xrr_sound_send.cpp`) relays it. The `threat_na` pose rides the
bulk. The sim bubble keeps the evaluator ticking near a peer.

### Talking

A peer talks to or trades with an NPC by claiming it with `NPC_LOCK`; the host grants or refuses.
- **The talk gate** is `can_peer_talk_eval` (`xrr_patch_meet.script`). It judges the peer by its own
  faction ([meet, talk and conditions](../engine/actor-and-avatar.md#meet-talk-and-conditions)), and the
  avatar's community is fixed globally ([class tests](../engine/actor-and-avatar.md#class-tests)).
- **The NPC's live state wins over its baked profile.** When `mm.use == "false"` but
  `npc:is_talk_enabled()` is true, the gate allows talk.
  - Vanilla never produces that pair, so it means a mod enabled talk (GAMMA's Modular Tweaks enables it
    for everyone). The gate follows the mod without knowing its name.
  - There is deliberately no rule for the opposite case, a stricter mod. Nothing needs it, and
    xrRazom's own `NPC_LOCK` `DisableTalk` would look the same.
- **A talk lock sets `after_first_meet`.** In `host_npc_lock` (`net/xrr_rpc_npc_trade.cpp`), a grant
  calls `_G.xrr_on_peer_npc_talk` and a refusal calls `_G.xrr_on_peer_npc_talk_refused`; both set the
  flag. Without it an armed neutral peer would get the threat reaction forever after talking. A trade
  lock does not set it.
- **A refusal is logged on the host** with the reason ([log lines](#log-lines)).
- **A grant carries the host NPC's start dialog.** Vanilla `xr_meet` picks it from the profile's
  `meet_dialog` condlist and sets it with `set_start_dialog`, which a mirror never runs. The grant
  sends the host NPC's current `CAI_PhraseDialogManager::GetStartDialog` after the pstor
  (`write_npc_start_dialog`), and the peer sets it on the mirror before the window opens
  (`apply_npc_start_dialog`, `net/xrr_rpc_npc_trade.cpp`). It is the dialog picked for the host's
  actor: a `meet_dialog` that depends on who is talking (the surrender dialog, `victim_surrender ==
  db.actor`) answers for the host. Only the opening reaches the peer: each dialog's actions still run
  on the talker's machine and need their own check.
  - **Vanilla `meet_dialog` users** (`configs/scripts/`): companions (`beh_companion.ltx`: the wounded
    medkit dialog and the ecolog / bandit / hostage companion tasks); the pump station commander;
    Zaton (`zat_b7` raider, victim, illicit dealer and Sultan; `zat_b5` commander; `zat_b14`,
    `zat_b29`, `zat_b52`, `zat_b53`, the `zat_b106` lairs); Jupiter (`jup_a12` prisoner and merc,
    `jup_b220` trapper); Pripyat (`pri_a25` medic, `pri_b35` military, `pri_b301` Zulus); Dark Valley
    Sultan; Warlab (`osoznanie`, the invisible poltergeist stalker); Sabaoth (`kat_greh_sabaoth`,
    `gen_greh_sabaoth`). All.spawn story NPCs carrying `meet_dialog` in their `ini_string` were not
    enumerated.
  - **GAMMA:** New Storylines' Hidden Threat NPCs (11 dialogs,
    [new_storylines.md](../gamma/mods/new_storylines.md)); AI Rework and Increased Companions Distance
    ship the vanilla companion and `pri_b35` files. Mugging Squads (disabled in every GAMMA profile)
    calls `set_start_dialog("muggingDialogGiveMeYourShit")` and does not restore it, so a peer
    talking to that mugger afterwards would get the mugging dialog.
  - `xr_wounded`'s `help_start_dialog` also sets a start dialog; no vanilla or GAMMA config sets it.

### The wounded dialog

The grant carries the NPC's pstor, so wounded and surrender preconditions read host state; the
mechanism is in [wounded NPCs and dialogs](../engine/mirror-npcs.md#wounded-npcs-and-dialogs).
The help actions run on the host (`xrr_patch_wounded.script`):
1. The peer's `transfer_medkit` and `transfer_medkit_to_hip` forward `"__help_wounded"`, and
   `transfer_bandage` forwards `"__help_wounded_bandage"`, through `SendQuestAccept`.
2. The host's handler runs vanilla's help without consuming anything: it unlocks the wound manager
   (medkit only) and gives the NPC the medkit or bandage. It aims the relation change at the acting
   peer's avatar (`XrrPlayers():GetPeerLocalIdByConn`).
3. `transfer_medkit` also counts `wounded_helped` on the peer.

## Companions

There is one companion roster. The host owns it and every player shares it: vanilla's
`axr_companions.companion_squads`, whose squads follow the story id `"actor"`. Co-op adds a **leader**
per companion, the player it follows. Scripts are in `xrRazom/gamedata/scripts/`: `xrr_patch_companions`
(the core), `xrr_patch_useful_idiots` and `xrr_patch_individually_recruitable_companions` (IRC); the C++
is `sync/xrr_npc_info_sync.cpp`.

**Install.**
- `xrr_callbacks.script` `on_game_start` calls `xrr_patch_companions.apply()`, then
  `xrr_patch_useful_idiots.apply()`, which registers its ops on the former.
- Each installs its host half only when `XrrOwnsWorld and XrrWillHost()`, so solo changes no
  behaviour (the quest-accept handlers are registered but never called).
- At `on_game_start` the core installs the host half, the quest-accept handlers, the peer's recruit,
  dismiss, special-dialog and paid forwarders, and the `tasks_guide` stubs.
- The peer's order wrappers (`install_peer_orders`) and both Useful Idiots halves wait for
  `actor_on_first_update`, after every mod's `on_game_start`. Voiced Actor Refined redefines the setters,
  and `z_idiots_patches` installs Useful Idiots late.
- IRC installs from its own `on_game_start`.

### Who is a companion: `NPC_INFO_PORTION`

Companionship is the `npcx_is_companion` info on the NPC. `NPC_INFO_PORTION` replicates `npcx_*` infos
(`is_npcx`), host → peers: `u16 n`, then per entry `u16 id, u8 add, str name`. Deltas and the snapshot
share one shape.

- **Host.** `CInventoryOwner::TransferInfo` (`inventory_owner_info.cpp`) calls `xrr_on_info_changed`
  when an NPC's info actually changes (`had_info != add_info`), and that calls `xrr_on_npc_info_portion`
  when the owner is not a `CActor`. It sends
  only with active peers, to joining ones too (`xrr_send`; the row's reach is `CONNECTED`).
- **Join snapshot.** `XrrNpcInfoSync::send_snapshot` is called from `xrr_send_actor_snapshot`, right
  behind `WORLD_CREATE` on the same reliable stream (`xrr_level_send_world_create`). It is chunked, and
  its first entry is the clear-all sentinel (id `0xFFFF`). It then lists every `npcx_` info in the host's
  `CInfoPortionRegistry` whose id resolves to a live `CSE_ALifeCreatureAbstract` that is also a
  `CSE_ALifeTraderAbstract`. Released ids (the registry keeps infos on a recycled id) and dead companions
  are skipped.
- **Peer.** `XrrNpcInfoSync::handle` keeps a per-id set (`PeerNpcInfoSessionState::infos`). If the mirror is online, it
  applies through `TransferInfo` at once, skipping an info the mirror already has or lacks. A mirror that
  arrives later gets its set on spawn (`on_mirror_net_spawn`, from `xrr_on_object_net_spawn`). After
  each apply, `refresh_talk_with` refreshes the peer's open talk window when that NPC is the partner.
- **A remove with no object.** An object's infos live in the peer's a-life `CInfoPortionRegistry`
  entry for its id, which outlives the object, and the spawn apply only adds. So a remove for a
  registered host creature with no client object (a mirror offline here, or one whose `AL_ENT_ONL`
  has not spawned it yet) erases that one name from the entry (`remove_from_registry`).
  It does not use `alife():disable_info` (`AlifeRemoveInfo`), which erases every info after the
  match too. An id with no record here, or no entry, only loses the name from the session set †.
- **The host owns these infos.** `xrr_npc_info_write_blocked`, checked first in `TransferInfo`, drops a
  peer's local `npcx_` write to a host creature unless the sync itself is applying. That also drops
  vanilla `xr_motivator`'s `npcx_is_companion` strip at `net_spawn`. A script's write to an avatar
  never reaches the gate: `CXrrPeerAvatar::TransferInfo` forwards to the local actor (the sync's own
  apply on an avatar id does too, a known gap below).
- **Other NPC infos are not replicated.** A corpse's body-search flags (`[logic] known_info`, read
  by `UIInventory:LMode_TransferInfo`) are derived on the peer: the dead branch of
  `motivator_binder:net_spawn` runs `setup_known_info` from the spawn ini, because a mirror's binder
  never loads (creature rows strip `client_data`) †.
- **Forget.** `ENTITY_RELEASED` calls `XrrNpcInfoSync::forget(id)` (via `xrr_teardown_mirror`). The sets
  and the roster are session state (`PeerNpcInfoSessionState`), reset at the end of `end_session`.

### The peer's roster

- C++ readers: `XrrMirrors():CompanionCount()`, `CompanionIdAt(i)` (0-based, 65535 out of range) and
  `CompanionKnownCount()` (`net/xrr_net_script.cpp`).
  - `CompanionCount` rebuilds a snapshot of the flagged ids whose mirror is online and
    `xrr_peer_world_live`.
  - `CompanionKnownCount` counts flagged ids online or not, but not a registered host creature that is
    dead.
- `peer_roster()` holds the live online companion objects, cached for 500 ms (`ROSTER_MS`). A
  member's `npc_on_net_destroy` expires the cache, so no reader gets a destroyed object after the
  host offlines that companion †.
- `install_peer_orders` replaces three vanilla readers:
  - `list_actor_squad_by_id` with the roster ids;
  - `get_companion_count` with `CompanionKnownCount()`;
  - `get_nearby_companion`: the target object if it is flagged and within 8 m, else whether the roster
    is non-empty.
- Useful Idiots' `NPC.getCompanions` filters `peer_roster()` through `NPC.isCompanion`. It is rebuilt
  only when the roster changes.

### Orders: the `xrr_comp` verb

Every order from a peer goes to the host as the use-intent verb `xrr_comp`
([use-intent verbs](peer_world_actions.md#use-intent-verbs)). `obj_id` is the NPC, or 65535 (`ALL`) for
every companion, and `args` is `op|field|…`.

**Host, `on_order`.** It checks, in order:
1. An unknown op is dropped with a `printe`.
2. A specific id must be online, alive and have `npcx_is_companion`; otherwise it is logged and dropped.
3. `ALL` with an op that needs an NPC returns silently.
4. The requester must have a live avatar (`xrr_use_intent.requester_avatar`); otherwise it is logged and
   dropped.

It then mutes `actor_menu.set_msg`, sets `applying` and `issuer` (the sender's lowercase nick), runs
the op in a `pcall`, and restores all three.

**Ops** (`register_op(name, fn, needs_npc)`, public for mod patches):

| Op | Runs on the host |
|---|---|
| `set\|<name>` | `utils_obj.execute_script_on_squad(npc, fn)`. `is_setter` accepts only an `axr_companions` function named `set_companion_to_*`, `switch_companion_*`, `set_companion_combat_type_*` or `set_companion_hide_in_cover`; anything else is refused. Follow also assigns the leader |
| `squad\|<kind>\|<mode>` | `set_companion_squad_<kind>_mode` (move, combat, stealth, loot, distance) |
| `cycle\|<kind>\|<state>` | `cycle_companions_<kind>_mode(state, true)` |
| `move\|<lvid>` | `move_all_to`: vanilla's `move_to_point` loop |
| `wp_add`, `wp_clear` | `companion_add_waypoints` under the avatar's identity (`XrrPlayerIdentityCall`); the clear runs plainly |
| `idiots\|group\|action\|0/1`, `idiots_move`, `idiots_look`, `idiots_away`, `idiots_reload`, `idiots_reset`, `idiots_unstick` | Useful Idiots' state, move, look, move-away (identity call), reload modes, reset to the host's `GLOBAL_STATE`, and unstick (saves the states, `teleport_object` in place) |

**Peer wrappers** (`install_peer_orders`, once, flag `axr_companions._xrr_orders_forwarded`).
- Every setter becomes a tagged forwarder (`set|<name>`).
- The five `set_companion_squad_*_mode` forward `squad|…`.
- `get_companion_<kind>_mode(nil)` reads the first roster companion, or with none the state this peer
  last cycled to. `cycle_companions_<kind>_mode` computes the next state from it, shows the message
  locally, and forwards `cycle` with `ALL`.
- `move_to_point` forwards `move|lvid` from the camera ray, but only when Useful Idiots is not loaded.
- `companion_add_waypoints` and `companion_remove_waypoints` forward.
- `utils_obj.execute_script_on_squad` is wrapped: a tagged forwarder is called once with the original
  NPC, and any other function takes vanilla's member walk.

**Useful Idiots on the peer** (`install_peer`).
- `NPC.setState` forwards `idiots|…`. A no-op for a specific NPC is not sent, except for movement and
  follow. With `npc == nil`, the peer's local `GLOBAL_STATE` is updated before forwarding.
- `NPC.setStates(npc, GLOBAL_STATE)` forwards `idiots_reset`. Other `setStates` calls run locally.
- `moveToPoint`, `lookAtPoint`, `moveOutOfTheWay`, `setReloadModes` and the wheel's "unstick" forward.

### Recruit, dismiss and special dialogs

These ride `SendQuestAccept` pseudo-ids. The NPC comes from the peer's talk lock
(`xrr_pending_npc_lock_host_id()`). With no lock, the forward is logged and dropped.

- **Recruit and dismiss.** On the peer, `dialogs_axr_companion.become_actor_companion` forwards
  `__companion_add`, and `remove_companions_from_squad` forwards `__companion_remove`.
  `add_to_actor_squad` and `remove_from_actor_squad` are aliased to them.
  - The host's `__companion_add` runs `host_recruit`. It reads the squad's member ids **before**
    `become_actor_companion`, because Useful Idiots splits the squad, and makes the sender each member's
    leader.
  - `__companion_remove` runs `remove_companions_from_squad(db.actor, npc)`.
  - Both handlers log and return if the NPC is not online on the host.
- **Special dialogs** (`SPECIAL_DIALOGS`). The peer forwards `__companion_dlg:<module>.<fn>`, and the
  host runs `module[fn](db.actor, npc)`. Only rows whose function exists are installed:
  - `dialogs_lostzone`: living legend, dismiss, Degtyarev's taskforce;
  - `dialogs_agr_u.set_speaker_as_companion`;
  - `dialogs_escape.set_esc_2_12_stalker_fanat_as_companion`;
  - `dialogs.rescue_hostage`.
- **Paid escort** (`txr_paid_companions`, if loaded).
  - On the peer, `take_guard_money_1/2` is wrapped to remember the days, and `register_paid_companion`
    forwards `__paid_companion:<days>` once. The dialog takes the money on the peer.
  - The host's `host_register_contract` runs vanilla `register_paid_companion(db.actor, npc)`, then sets
    the squad contract's `guard_period` to that many days (in seconds).
- **IRC** (needs `individually_recruitable_companions` and `stalker_cloning_utility`).
  - The peer forwards `__irc_recruit` or `__irc_recruit_paid:<days>`.
  - The host's `recruit_on_host` clones the NPC and `alife_release`s the original. A time event
    (`xrr_irc`) waits for the clone to come online, then calls `host_recruit` (and the contract). The
    mod's dialog reopen never runs on the host, and on the peer the dialog closes with the released
    original.
- On the peer, `tasks_guide.is_guider_companion` is always false and `is_not_guider_companion` always
  true. A guide squad is the host's task.

### The leader

- **Storage.** `leaders[npc_id]` holds the leader's lowercase nick, the PeerDb key; no entry means the
  host. It is saved under `m_data.xrr_companion_leaders`, pruned at save to ids that still have
  `npcx_is_companion`.
- **The swap.** `install_leader_swap` wraps `axr_beh.action_beh.execute`. When the NPC's leader resolves
  to a live avatar, `db.actor` and `story_objects.object_id_by_story_id["actor"]` point at the avatar
  for the call, then are restored, and an error is rethrown.
  - Avatar ids per nick are rebuilt at most once a second and re-validated by section.
  - If `axr_beh.action_beh.execute` is missing, it logs a `printe` and installs nothing.
  - Condlists under the swap read infos through the avatar, which forwards `HasInfo` to the host actor
    ([info portions](../engine/actor-and-avatar.md#info-portions)).
- **After the recruit, the leader changes only on an order** (`install_follow_tracking`). The orders that set it are:
  - `set_companion_squad_move_mode(2, npc)`;
  - a `cycle_companions_move_mode` that results in mode 2 (not while recruiting);
  - the dialog's `set_companion_to_follow_state`;
  - the `set` op with follow;
  - Useful Idiots' host `NPC.setState(movement, follow, true)`, inside a keybind or wheel click, or a
    forwarded order.

  The leader is the `issuer` (nil means the host player). `remove_from_actor_squad` clears it. A rename
  re-keys it on the host (`OnNameChanged` → `rename_leader`).

### Map spot, defence and inventory

- **Map spot.** `ui_pda2_companion_location` is in `xrr_pda_role.cpp`'s replicated role-spot list, so
  it rides `MAP_SPOT_DELTA`.
- **Defence.** `xrr_patch_common.script` wraps `xr_combat_ignore.action_process_enemy.enemy_callback`.
  With peers and an avatar enemy, it raises `npc_on_fighting_actor` once per NPC per fight
  (`fighting_players`, cleared on a false result, at death and at unregister).
  `xr_conditions.is_enemy_fighting_actor` also reads `fighting_players`, so an ignore-combat companion
  (`beh_companion.ltx` `combat_ignore_cond`) still engages whoever fights a peer.
  `fighting_with_actor_npcs` stays the host actor's alone: fast travel, sleep and combat music read
  it as "the host is in combat".
- **Goodwill †.** A companion is forced to ally toward an avatar only while that peer is disguised
  (`disg_eval_proxy`, `sync/xrr_disguise_sync.cpp`). Whether a companion stays friendly to an
  undisguised peer of a hostile faction is untested.
- **Inventory, host** (`install_host_inventory`).
  - The item se var `xrr_companion_item` holds the companion's id. `publish_assignment` sets or clears it
    from vanilla's `is_assigned_item`. It is written in three places:
    - `_G.xrr_companion_item_moved`, called by `xrr_host_process_buy` and `xrr_host_process_sell`
      (`sync/xrr_trade_sync.cpp`) after a transfer;
    - `ActorMenu_on_item_after_move` in loot mode;
    - the wrapped `axr_companions.transfer_item`.
  - `xrr_host_process_buy` asks `_G.xrr_companion_item_take_allowed` before a transfer. A companion's
    unassigned item is refused, except a weapon with the se var `strapped_item`. The refusal is logged
    (`trade-buy: … is not assigned … — refused`), and nothing is sent back.
  - `host_voices_item` (`net/xrr_item_intent_send.cpp`) covers a companion's items in any place
    (`xrr_companion_held_item`), beside any live NPC's ruck (`xrr_npc_ruck_item`). So the parts resync
    broadcasts their se data.
- **Inventory, peer** (`install_peer_inventory`).
  - `is_assigned_item` reads the marker, then falls through to the earlier Useful Idiots wrap.
    `is_assigned_companion` and `is_overweight` read the marker too. The cap is 30 kg (`MAX_CARRY_KG`).
  - `transfer_item` just calls `npc_from:transfer_item`, and the engine routes it.
  - An `ActorMenu_on_item_before_move` callback refuses a loot-mode move from the actor's bag to an
    overweight companion.

## Teardown

**Quit, transition and save load: the engine destroys the mirrors.** xrRazom runs no teardown of its
own; the engine's unload is the only destroy.
1. `CLevel::remove_objects` destroys every client object, mirrors and avatars included. A same-level
   quick load reaches it without `net_Stop`.
2. It then calls `xrr_on_level_objects_removed`.
3. `XrrNetManager::end_objects` (`net/xrr_net_level_change.cpp`) clears the mirror and
   dummy registries and ends the peer-world flag.
4. It also resets zone state, possession settles and ability effects.

The two-phase order (queues first, membership and flag only once no object is left) is in
[world teardown and load](../engine/alife-objects-ids.md#world-teardown-and-load).

**Saves never hold a mirror.**
- Every host-owned record on the peer has `flCanSave = FALSE`, and the save walk skips a whole subtree
  under such a root ([saving](../engine/alife-objects-ids.md#saving)). That is what makes the peer's own
  cross-level autosave safe to reload.
- `sync/xrr_possession.cpp` toggles the flag for items moving into and out of an avatar.
- On the peer, `xrr_on_object_net_spawn` (`sync/xrr_alife_send.cpp`) sets the client's cached copy of
  the flag back to true on inventory items, because `CGrenade::Useful` reads it. Saves read the record,
  so this changes nothing saved.

**Mid-level: a host release.** With the level up, the peer tears a mirror down through
`xrr_teardown_mirror` (`net/xrr_rpc_alife.cpp`) → `MirrorRegistry::teardown_registered`, which releases
the record's children first, then the record, both through `xrr_release_entity`
([release and destroy](../engine/alife-objects-ids.md#release-and-destroy)). An avatar id goes through
`release_player_dummy` instead.

**A corpse's weapon outlives its geoms safely.** A peer corpse keeps its active weapon's collision boxes
in its ragdoll, because a mirror's weapon never takes vanilla's drop path. When xrRazom destroys that
weapon (a corpse reconcile, an orphan destroy), `CEntityAlive::net_Relcase` strips the boxes first
(`ForgetActiveWeaponCollision`, `CharacterPhysicsSupport.cpp`); the engine fact is in
[release and destroy](../engine/alife-objects-ids.md#release-and-destroy).

## Log lines

The stream is quiet by design. What there is:
- `[xrRazom][ai-bcast] backfill seeded N alive NPCs`: the host's first tick with a peer.
- `[xrr-stats]`, every 10 s: on the host `bcast=`, `scan_us=`, `extract_us=`, `late=` and `bulk_max=`
  ([networking.md](../engine/networking.md#the-hosts-npc-stream-rates)); on the peer `mir_j=` and
  `underrun=` ([NPC refresh and interpolation](../engine/mirror-npcs.md#npc-refresh-and-interpolation)).
  `late=` near 1.0 and `underrun=` near zero mean the stream keeps up.
- `[xrRazom][RPC-out]`, every 5 s, counts outgoing messages by their short name from
  `net/xrr_msg_table.h` (`AI_STATE_B`, `NPC_EDGE_B`, `NPC_SHOTS`, `MONST_ABIL`, `HELI_ST`, `TELE_GRAB`,
  …), so a silent channel shows as a missing name. A reliable send prints `NAME:count(bytesB)`, an
  unreliable one `NAME/u:count(bytesB)` (`XrrRpcOutStats`, `net/xrr_net_rpc.cpp`), so the unreliable
  NPC bulk reads `AI_STATE_B/u` †.
- Host: `[xrRazom] peer talk refused: <section> id=<id> - <reason>`, and from C++ `handle_npc_lock
  HOST: talk REFUSED`. The reason lists `use`, `meet`, `enemy_prof`, distance, `talk_enabled` and the
  rest of the gate's inputs.
- Host: `[xrRazom][wounded] __help_wounded HOST npc=… proxy=…` per medkit given.
- Warnings: `PEER_HELI_HIT: no proxy for peer …`, `PEER_HELI_HIT: proxy … not online — hit dropped`,
  `NPC_EDGE_BATCH: … exceeds remaining bytes`, `PEER_NPC_HIT: no proxy for peer … (pre-CLIENT_READY?)`,
  `hit scale '<key>' dropped: 4 consumers already declared`.
- `mirror weapon NOT minted for NPC <id> (<section>) — empty-handed until the host's item lands`
  (`MirrorRegistry::spawn_weapon_entity`): an NPC mirror never gets a local weapon; only an avatar's
  bolt is minted locally.
- `[xrRazom] script health write on <id> refused: …` (at most once a second): a mod wrote a mirror's
  or avatar's health.
- `[xrRazom][common] INSTALL FAILED: _G.<name> missing`: the before-hit identity swap found no functor.
- `[xrRazom][pba] corpse request on … refused: not that peer's fresh kill`; `perk tables not as expected
  …` (the PBA peer half stayed off); `momopate_pba_tweaks missing …`.
- `[xrRazom][companion] npcx snapshot: N infos (M chunks) -> peer …` at a join with companions;
  `[xrRazom][companion] trade-buy: … is not assigned … — refused`.

To see what an install was running with, read the `xrr_` console-variable block near the top of its
log: a reset `user.ltx` (for example `xrr_host_session off`) shows there before it shows as a join
timeout.

## Decisions that stand

**The NPC stream.**
- **Ordered by lateness, not by distance.** Near-first starves far mirrors, and a capped near share
  needs a split constant and starves whatever shares the remainder. Lateness divides by each NPC's own
  interval, so overload slows every tier alike and a new tier needs no rule of its own
  ([networking.md](../engine/networking.md#the-hosts-npc-stream-rates)).
- **One packet per peer per tick; the limits are its bytes and an extraction ceiling.** A second chunk
  would have to survive the peer's receive thinning and doubles the fragment-loss surface.
- **The bubble past 100 m is a wedge, not a sphere,** for crow and bones alike: a 200 m sphere is four
  times the area in every direction.
- **Buffer depth is set on the mirror's bulk timeline, never through `NET_Latency`** or the engine's
  interpolation, which also serve the host's export and every avatar
  ([NPC refresh and interpolation](../engine/mirror-npcs.md#npc-refresh-and-interpolation)).
- **No looser teleport threshold and no longer hold.** They hide a sparse source instead of fixing it.

**Hits.**
- **The peer's `eHit` comes from the host's echo, not a local raise.** Vanilla never applies a bullet
  on the shooter: the server applies it and clients raise `eHit` on receipt. A local raise showed every
  enemy health bar one shot behind. It also read the host's invulnerability verdict, which was judged
  against the host's player.
- **The echo goes to the shooter only.** No mirror raises `eHit` for the host's own hits either.
  Widening both is open ([known gaps](#known-gaps)).
- **Before-hit runs at fire time on the peer, `eHit` on the echo**: vanilla's order.
- **The peer runs the whole before-hit chain on a copy, discards it, and relays the original hit.**
  Relaying the mutated hit would double every world mutation on the host (GBO's `set_health_ex`,
  invincibility mods). Fused mods split into a mutation half on the host and an observation half on the
  hitter, and the host-side declines drop the player-owned half.
- **The peer's raise has no invulnerability gate**, because the mirror's flag is the host's verdict
  against its own player. **There is no corpse raise**, because a corpse hit is a ragdoll shove. **The
  power is the relayed one**, not scaled by rank or armour. **There is no smart-cover gate**: the peer
  cannot see the host's cover state, and the over-grant is accepted.
- **The mirror health guard is structural.** One guard covers every mod that writes victim health from
  a hit listener, never a per-mod patch.
- **Helicopters raise no peer `eHelicopterOnHit`.** `HELI_STATE` carries no health, so a bar would never
  move.

**Hit perks.**
- **One factor per consumer, re-applied at the consumer's own chain position.** GBO recomputes a
  stalker's damage from weapon stats and applies it itself. A single combined factor is wrong for one
  pipeline or the other, and two consumers applying it would double it.
- **Measured inside the consumer, not around `raise_before_hit`**: GBO ends the chain at
  `power = 0.0001`.
- **Rejected alternatives.**
  - A combined factor pre-multiplied into the wire power: lost on a GBO stalker.
  - Sending the peer's belt and skills for the host to evaluate: perks keep rolls, stacks and cooldowns
    in module singletons, which would mix players.
  - Redirecting `alife_create_item` to a verb during the death dispatch: the bodies poll the returned
    id.
  - Death intents in the hit trailer: the hitter half must run on the peer anyway.
  - The lethal bone on `NPC_DIED`: the echo already gives it. This one is held in reserve.
- **Rolls are recorded as values, not as a pass/fail latch.** Dragon's Eye's death gate has no pellet
  divisor.
- **`pba:corpse` checks the killer, serves once, and spawns only whitelisted sections.** The verb can
  mint nothing else.
- **`pba:bleed` applies the relayed-hit invulnerability rule and otherwise takes the requester's word.**
  A peer can bleed any NPC it could also have shot.
- **The verbs keep the `pba:` prefix**; rename them if a second mod wants them.

**Companions.**
- **One shared host roster, not one per player.** Per-player rosters would need an owner dimension in
  `companion_squads`, `non_task_companions`, `_current_states`, Useful Idiots' `companionStates` and the
  squad cap.
- **The leader is implicit in "follow".** The last order wins, and there is no new UI. It is keyed per
  NPC, because Useful Idiots splits squads into singles.
- **One `db.actor` swap around `action_beh.execute`**, instead of patching each follow, cover and look
  reader.
- **Setter names on the wire are pattern-checked**, never called blind.
- **The host does not re-check the squad cap.** Story recruits (`lazarus_join_companion`) skip it on
  purpose, and the handler cannot tell which dialog sent the recruit.
- **A per-mod roster patch over mirror squad identity.**
- **Every player loses reputation when a shared companion dies.** Each player's mirror death callback
  counts `killed_companions` (vanilla's −75).

## Known gaps

- **A mirror that spawns mid-reload shows no reload.** The online entry carries no weapon state, and
  the edge went out before the mirror existed; the mirror stands idle until the host's next edge.
- **Weapon-state and invulnerability edges are not run in-game** †: the lost-packet case is scripted
  for a monster's invulnerability only (`tools/xrr_test/tests/npc_state_edges.lua`; a stalker's
  motivator rewrites a scripted flag from its logic), never for a reload.
- **A mirror that comes online during a control action plays none of it.** The begin edge went out
  before the mirror existed, and the end edge finds no com of its own to end. The hook-raised begin
  edges are not run in-game †.
- **A heli hit on a peer is judged on the host.** The tracers the peer sees come from its mirror and
  follow the streamed target, so they can miss where the host's shot hit, or the reverse.
- **The stomp's prop impulse is the host's alone.** `ME_STOMP_FX` carries the sound, grass and dust;
  the impulse on nearby physics props runs only in the host's `on_threaten_execute`.
- **A peer never feels the psy-dog aura.** `CPsyDogAura` runs from `CPsyDog::Think`, which a mirror
  never reaches, and on the host it tests only the host's own actor.
- **A corpse may show a lit torch** †. Setup puts the light out only if the torch is already in the
  corpse's inventory. A torch that lands later spawns with its own on state, and the alive-only torch
  apply never switches it off.
- **Script-set monster melee and aura are host-only.** `set_monster_melee_strike` and
  `set_monster_aura_params` have no xrRazom hook, so a mirror plays its generic melee and default aura.
  No GAMMA mod calls either today.
- **`npc_dont_drop_weapons_on_death` is not mirrored.** The death planner that reads it never runs on
  a mirror, so a peer's corpse may still show the weapon in hand †.
- **Locomotion is tuned for the near band only.** Mid and far bands are untuned.
- **Foot-skate remains.** Position is wire-driven and the walk cycle runs open-loop. A possible polish
  is scaling the legs' blend rate by wire speed over config speed.
- **Overload stretches every NPC's interval by the same factor** once a packet is full or
  `XRR_EXTRACT_CEIL` is reached ([host: one tick](#host-one-tick)); `late=` in `[xrr-stats]` shows it.
  With several peers only roughly: one order serves all of them, keyed on each NPC's latest peer.
- **The stream budget is not checked on GAMMA under load or by eye** †, nor with more than one peer on
  base Anomaly.
- **The bones wedge's frame cost on GAMMA is not measured** †. The wedge admits every kinematics visual,
  corpses and skeletal props included, so it can cost more than `crowpk=` suggests
  ([bones on the host](../engine/mirror-npcs.md#bones-on-the-host)); base Anomaly showed no change in
  host frame time.
- **A slow uplink is not checked** †. A full stream is up to ~69 KB/s per peer, and what GNS does with
  unreliable sends past the uplink has not been tried. A per-peer bytes-per-second budget is the next
  dial if it matters.
- **The scope tier is coarse.** The scoped bit is binary (no zoom factor), and the sightline is
  horizontal (pitch ignored). A peer scoping a crowded distant area force-crows a 30° × 600 m wedge on
  the host; watch host CPU there.
- **The crow wedge is centred on the avatar's body**, which lags a fast camera turn. Narrowing it below
  140° needs it re-centred on the synced aim yaw first.
- **A monster's streamed heading comes from its `XFORM`**, stale until its first `UpdateCL` after a save
  load ([facing](../engine/mirror-npcs.md#facing)).
- **The join sync runs as soon as the host's level is live**, after a transition or a save load alike
  (the transition case †). A creature's join entry samples its live object, which may not have drawn its
  weapon yet; the AI stream's first extraction ships the held weapon, and the peer defers it until the
  mirror exists. If a mid-placement artefact is ever seen, do not add a wall-clock settle (it expires at
  the "press any key" prompt): arm from `CGamePersistent::game_loaded` or count unpaused frames.
- **Why a transition-spawned mirror keeps its processing flag without being updated is not known.** The
  stale test in the apply path covers it.
- **Untested:** `ENTITY_OFFLINE` with several peers; the per-peer stream's benefit with several peers
  (one peer cannot exercise per-peer divergence); meet reactions toward avatars in-game; peer talk on
  GAMMA; surrendering to a peer; the corpse weapon geom strip (a hard-to-reproduce crash).
- **Meet keeps the host's baked profile** for greeting and animation, and the dialog, trade, use and
  tip-text branches stay actor-only. The dialog override and abuse system are untouched.

**Hits.**
- **The echo has accepted misses.** Vanilla raises `eHit` in both of these cases; the echo does not:
  - a second stalker hit within one tick whose loss the armour absorbs (the hit-memory stamp is
    `dwTimeGlobal`);
  - a monster with `can_be_harmed = false`, whose health never moves.
- **A before-hit veto or zeroed power on the host sends no echo**, so the peer shows no bar. This is
  intended.
- **The peer's raise over-grants before-hit procs** to a stalker in a smart cover.
- **Only the shooter gets the echo.** No mirror raises `eHit` for the host's hits or another peer's.
- **A peer's non-actor hit on a mirror is dropped.** `xrr_on_mirror_hit` relays only hits whose `who`
  is the local actor. A peer's own launcher round is not such a hit: `LaunchGrenade` sets the actor as
  the initiator, so its fragments are relayed. Its blast never reaches a mirror; see the next entry.
- **A peer's explosive splits its damage by target.** A peer's thrown grenade and launcher round each
  explode on two machines: the peer's copy names the peer's actor as initiator, the host's copy names the
  avatar. Fragments come from the peer's copy (the host copy's are off, `CExplosive::Explode`). Blast on
  a player comes from the peer's copy; blast on anything else (creatures, breakables, barrels, lamps,
  cars, props) only from the host's (`CExplosive::ExplodeWaveProcessObject`). So a launcher shot the
  avatar fails to replay (a [dud](../engine/actor-and-avatar.md#replaying-weapons-on-the-avatar)) deals
  its fragments but no blast to the world, and a mod's Lua `explode` run on a peer blasts no one but
  players †.
- **An echo-raised `eHit` reaches the mirror's set-up scheme handlers.** A mirror's `net_spawn` sets up
  `xr_logic` ([callbacks past the binder gate](../engine/mirror-npcs.md#callbacks-past-the-binder-gate)),
  so the hit reaches `st.hit` and `st.combat_ignore` on the peer. Section switches are refused there.
  Any other side effect of a scheme's hit handler has not been checked.
- **Undeclared player-owned changes land nowhere.** Factors are multiplicative, so a consumer that adds
  a flat amount is approximated. A player-owned veto is not carried. A host consumer that issues a
  second avatar-drafted hit inside the relayed `Hit()` reads the same factor again; none is known.
- **A mirror helicopter shows no health bar.** It would need a health float in `HELI_STATE`.
- **`momo_multihit_fix` may zero relayed hits** †. It zeroes a `fire_wound` hit whose victim already
  holds the current `hit_id`, which only `bullet_on_impact` stamps, and a relayed hit raises none. So
  consecutive relayed single-bullet hits on one victim, with no host bullet impact between them, may be
  zeroed after the first. The check skips buckshot, but it reads the `buck_shot` of whichever bullet
  impacted last, so a stale value can switch it on or off. Whether the host's replayed avatar shots
  raise `bullet_on_impact` decides it.

**Hit perks (PBA).**
- The rolls are those of the peer's last hit on that victim, not necessarily the lethal one.
- A mutant's record has no lethal bone; no mutant death perk reads one.
- An offline or queued mirror at `NPC_DIED` raises no death perks.
- haru's melee multiplier on a stalker stays worth nothing, as in single player: GBO leaves 0.0001.
- A poltergeist released in its own death callback has no `death_by_id`, so its corpse request is
  refused.
- Claw's Lucifer proc plays PBA's gibs, not momopate's.
- Gibs and kill sounds play only on the killer's machine.
- A shotgun relays one hit per pellet, each with its own factor.
- The `af_moh` krovosos-meat invisibility works for the host player only. Its `on_enemy_eval` callback
  tests `enemy:id() == AC_ID` on the machine that ate it, and enemy evaluation runs only on the host.
- A Thistle bleed kill is credited as `change_health` credits it on the host, as in single player.
- `host_bleed` judges invulnerability with Lua `relation(avatar)`, while the C++ relayed-hit rule uses
  `is_relation_enemy`. They may not be the same predicate.

**Companions.**
- **A companion mirror without its squad.** Since squad rows, a peer holds a squad whenever it holds a
  member, so a mirror lacks its squad only while the row is parked, or after it was refused or dropped
  ([squads](world_sync_creatures.md#squads)). In that window, a mod dialog precondition that indexes
  `get_object_squad(npc)` unguarded, past `is_actor_companion`, crashes the peer. `tasks_guide`'s two
  such checks are patched.
- **The snapshot's clear-all does not strip flags** already applied to a mirror that stays online
  across it, for example over a same-level save load.
- **The NPC-info apply accepts an avatar id.** `online_mirror` and `remote_owned`
  (`sync/xrr_npc_info_sync.cpp`) accept a player dummy, so `apply()` on an avatar id reaches
  `CXrrPeerAvatar::TransferInfo` and the local actor's `TransferInfo` while `s_applying` is set,
  which fires the actor's info callback and forwards the info as the peer's own. A delta never
  carries an avatar id; a snapshot can, since avatars pass its filter and the registry keeps names
  at recycled ids †.
- **The `npcx_` gate logs nothing** (`xrr_npc_info_write_blocked`), unlike the other gates. Four
  paths write an NPC's infos past it: `CInfoDocument::OnH_A_Chield`, `alife():give_info` and
  `alife():disable_info` with an NPC id, and `CUIActorMenu::InitDeadBodySearchMode`
  (`ui/UIActorMenuDeadBodySearch.cpp`), which transfers and clears a corpse's whole registry and is
  unreachable while `ui_inventory` cancels the engine's actor menu †.
- **A refused companion take gets no feedback** and no correction back to the peer.
- **Two peers recruiting at once can both pass the cap.**
- **Useful Idiots.**
  - A peer's `GLOBAL_STATE` display does not follow the host's global orders.
  - `LOOT_SHARED_ITEMS` is host-only, and a peer's sell over the cap is checked on the peer only.
  - `follow_sprint` and `follow_crouch` read the host's keys.
  - Combat positioning near the actor, and gather-items' `near_actor`, use the host.
  - The kill credit tests `who:id() == 0` or a companion.
- **A `BUY` from a live non-companion NPC is not checked on the host.**
- **Voiced Actor plays the voice line for a peer's order on the host.**
- **Untested:** an undisguised peer of a hostile faction (see goodwill above).
