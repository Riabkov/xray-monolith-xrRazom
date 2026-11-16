# Mirror NPCs

Engine behaviour to know before you touch a mirror NPC, in vanilla X-Ray and in xrRazom: what a mirror
NPC still runs on a peer, how its monster abilities are replayed, and how often an NPC's state advances.
Each fact names the file and function it describes, so you can re-check it against the tree.
**Vanilla** marks engine, base-script or GAMMA-mod behaviour; **xrRazom** marks what this repo adds.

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
passive. [actor-and-avatar.md](actor-and-avatar.md) covers the actor, the peer avatar and hits;
[npcs-against-players.md](npcs-against-players.md) covers how host NPCs pick, see and shoot players.
Where files live:
- A bare engine file is in `src/xrGame/`. `xr_object.*` and `xrSheduler.cpp` are in `src/xrEngine/`;
  `PHSimpleCharacter.cpp` is in `src/xrPhysics/`.
- `core/`, `net/`, `sync/`, `mirror/`, `player/` and `ai/` are under `src/xrGame/xrRazom/`.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua. Repo-root `gamedata/scripts/` is the engine's companion
  Lua. Any other bare `*.script` is vanilla (base archive).
- A GAMMA mod's script is under `<Mo2>\mods\<mod>\gamedata\scripts\` (the `Mo2` root is in
  `build.local.ps1`).

## Contents

- [Mirror NPCs](#mirror-npcs) — what a mirror still runs, which predicate a site asks, the grenade
  initiator latch, callbacks past the binder gate, the best-item
  cache, script animations, torches, sounds, anomaly gates, facing, wounded dialogs.
- [Monster abilities on mirrors](#monster-abilities-on-mirrors) — control coms replayed from edges,
  jumps, the ability byte and one-shot effects, the fake-death join gap.
- [NPC refresh and interpolation](#npc-refresh-and-interpolation) — crows, the schedule interval, the
  50 ms buffer, the far-NPC crawl, underruns on a mirror, the host's bubbles around peers, bones on the
  host, NPC perception.

## Mirror NPCs

How a mirror is created, and the engine and Lua gates that keep its world state passive, are in
[world_sync_creatures.md](../guides/world_sync_creatures.md#what-keeps-a-mirror-passive). This section
covers its AI, callbacks and presentation.

### What a mirror still runs

**xrRazom: a live mirror's AI is cut in C++, at three places.** The predicates are in
`core/xrr_engine_bridge.h`; creature-class code uses `xrr_peer_world()` or `xrr_peer_world_live(this)`,
generic code `xrr_is_npc_mirror` / `xrr_is_remote_authored`.
1. `CCustomMonster::shedule_Update` (`CustomMonster.cpp`) returns for `xrr_peer_world_live(this)` right
   after trimming the `NET` queue. `CBaseMonster::shedule_Update` calls that version first, then
   updates only the auras and physics support for a live mirror. So a monster mirror runs no vision,
   memory or brain.
2. `CAI_Stalker::shedule_Update` (`ai/stalker/ai_stalker.cpp`) skips `CCustomMonster`'s version and
   returns at `xrr_peer_world()` before its AI call. Before returning, a live stalker mirror updates
   only its inventory owner. `CAI_Stalker::UpdateCL` skips the object handler (the action planner) and
   the sight manager.
3. `CGameObject::shedule_Update` (`GameObject.cpp`) skips `CScriptBinder::shedule_Update` (the binder's
   `update`) for `xrr_is_remote_authored(this)`, and for an object whose server entity is gone. So no
   `xr_logic` scheme, evaluator or `xr_meet.process_npc_usability` ticks on a live mirror or an avatar.

What still runs:
- A stalker mirror runs `process_sound_callbacks`, `Exec_Visibility`, `process_enemies`,
  `memory().update` and the `NPCsLookAtActor` callback, because they sit before its gate in
  `CAI_Stalker::shedule_Update`. A monster mirror runs none of them.
- `CCustomMonster::UpdateCL` runs for every mirror: it interpolates the `NET` queue and places the body
  (see [refresh and interpolation](#npc-refresh-and-interpolation)).
- A corpse's binder ticks. `xrr_is_remote_authored` is false for a dead mirror, so its binder can
  install the loot callback.

**Vanilla: two stalker animation reads assume the planner runs.**
- `CObjectHandler::weapon_strapped(weapon)` (`object_handler.cpp`) calls `actualize_strap_mode`, which
  rewrites the weapon's `strapped_mode` from the planner's `eWorldPropertyStrapped` on every query, so
  a stalker whose planner never runs reads that property's default.
- `CStalkerAnimationPair::play` (`stalker_animation_pair.cpp`) carries the clip phase across a legs
  swap but forces it to 0.5 while `CStalkerAnimationManager::standing()`, so a walk → stand → walk
  through the idle clip restarts the walk cycle.

**xrRazom: on top of the C++ cut, the peer replaces vanilla AI Lua with no-ops.**
`xrRazom/gamedata/scripts/xrr_patch_client.script` makes dozens of `xr_*` / `axr_*` / `state_mgr_*`
evaluators return false, empties `state_manager:update` and `move_mgr:update`, and turns the strafe
helpers into plain moves. It sets `xr_combat_ignore.is_enemy` to a relation-only test (both alive and
`obj:relation(enemy) >= game_object.enemy`), with no `on_enemy_eval` dispatch and no overrides. That
assignment does not chain: `xrr_callbacks.script`'s `on_game_start` runs `xrr_patch_common.apply()`
first, so the avatar wrapper of `is_enemy` (`patch_combat_ignore_proxy_bypass`) is overwritten on a
peer and runs only on the host. The patch is peer-wide, because on a peer every creature is the host's.
Some of the no-ops are still reached:
- a stalker mirror runs `memory().update`, whose enemy manager asks the Lua enemy callback
  (`CEnemyManager::useful`, `enemy_manager.cpp`);
- a corpse's binder ticks.

Do not add per-evaluator Lua gates for a single symptom: if a live mirror runs local AI, fix the C++
cut.

The binder gate (3) and the `CCustomMonster` gate (1) are both live-only and move together: cutting either
on a corpse breaks peer mutant looting, because `bind_monster`'s dead branch installs the `use_object`
loot callback.

### Which predicate a site asks

**Vanilla: `Local()` / `Remote()` is one bit, set on everything here, and five kinds of code read it.**
`CObject::Local()` (`xrEngine/xr_object.h`) returns `net_Local`, and `Remote()` its negation.
`CGameObject::net_Spawn` copies the bit from the spawn packet's `M_SPAWN_OBJECT_LOCAL`, and
`CLevel::cl_Process_Spawn` (`Level_network_spawn.cpp`) forces that flag on every spawn in a process
that is a server. Every xrRazom machine runs its own server, so every object on every machine is
`Local()`, mirrors, avatars and items included, and reading the bit tells nothing apart.

About a hundred engine sites test it, and they ask five different questions:

| Question | Sites |
|---|---|
| Who thinks, and who plays back the `NET` queue | `CCustomMonster::UpdateCL` |
| Who exports, and who imports | `net_Export` asserts `Local()` and `net_Import` asserts `Remote()` in `CCustomMonster`, `CAI_Stalker` and `CBaseMonster`; `CGameObject::net_Relevant` returns the bit, and `CLevel::ClientSend` exports the control entity only when it is relevant |
| Who may die or destroy itself | `CEntity::Hit` and `CEntityAlive::shedule_Update` call `KillEntity` only when local; `CExplosive::OnAfterExplosion`, `CMissile::Destroy`, `CBreakableObject::SendDestroy`, `CPHDestroyable::SheduleUpdate`, `CPHSkeleton::Update` and `CEatableItem::OnH_A_Independent` call `DestroyObject()` only when local |
| Whose input and HUD | `CActor::IR_OnKeyboardPress`, `IR_OnKeyboardRelease`, `IR_OnKeyboardHold` and `IR_OnMouseMove` return on `Remote()`; `CHudItem::OnStateSwitch`; `CActorCondition::UpdateCondition`; the zoom in `CWeapon::net_Import` |
| Vanilla MP game modes | `CCustomZone::shedule_Update` (`!IsGameTypeSingle() && Local()`) |

**xrRazom: the bit is never cleared, and each question gets its own predicate.** A mirror needs
"remote" for the first question and "local" for the third: its death is applied on the peer by the
`NPC_DIED` case of `xrr_dispatch_alife_msg` (`net/xrr_rpc_alife.cpp`) calling `Die()`, and the items it
carries are registered in the peer's own a-life. One bit cannot say both, so clearing it would put a
mirror on the import side of the asserts and stop it destroying what it owns †.

Where an upstream branch on `Local()` already does what a mirror needs, the predicate is appended to
that branch and the mirror takes vanilla's path: `CCustomMonster::UpdateCL` reads
`Local() && !xrr_peer_world_live(this)` and `Local() && !xrr_peer_world() && g_Alive()`, so a live
mirror interpolates the queue as a vanilla remote creature would. The `!obj->Local()` filters in
`ai/xrr_ai_broadcast.cpp` (`XrrAiBroadcast::backfill_alive_npcs` and the host tick) filter nothing.

**xrRazom.** The predicates themselves are defined in
[world_sync_creatures.md](../guides/world_sync_creatures.md#mirrorregistry). The rule: inside a creature
class, the peer-world flag; in generic code, the remote-authored family; liveness only where a corpse must
still run.

| Predicate | Sites |
|---|---|
| `xrr_peer_world()` (creature class, corpses included) | the `CAI_Stalker::Hit` / `CBaseMonster::Hit` relay; `CAI_Stalker::shedule_Update`; the planner skip in `OnItemTake` / `OnItemDrop` (`ai_stalker_fire.cpp`); the refused `invulnerable` setter (`CustomMonster_inline.h`); `CObjectHandler::weapon_bones` trusting the synced `strapped_mode` (`object_handler.cpp`); the poltergeist's `update_schedule`; the zombie's fake death; the psy-dog phantom's `net_Spawn` and `Hit`; `CAI_Stalker::Die` (below) |
| `xrr_peer_world_live(this)` (live only) | `CCustomMonster::shedule_Update` and its `NET` queue handling (`CCustomMonster::UpdateCL`); `CBaseMonster::shedule_Update` (auras only) and `UpdateCL`; `GetCurrentEnemy` (`base_monster_script.cpp`; Lua `get_enemy()`, which the peer's phantom spawner reads); the poltergeist's `m_pp_factor`; the monster sound callback (`base_monster_feel.cpp`); the stalker animation manager |
| `xrr_is_remote_authored(o)` (live mirror or avatar) | `CGameObject::shedule_Update` (binder); `CEntityAlive::shedule_Update` (condition); the five `CInventoryOwner` Lua item callbacks; `CBolt::Throw`; `CWeapon::CheckForMisfire`; `firer_is_mirror` in `WeaponRG6.cpp` and `WeaponMagazinedWGrenade.cpp` |
| `xrr_is_remote_authored_or_corpse(o)` / `_se` / `_at` | `CEntityAlive::Die` (skips the relation `KILL`); `CMissile::spawn_fake_missile` and `CMissile::Throw`; `CShootingObject::SendHitAllowed`; `CExplosive` (below); `alife_trader_abstract.cpp` keeps a `!can_save` child for `_or_corpse_se`; `xrr_script_health_write_refused` |
| `xrr_is_npc_mirror(H_Parent())` | `CWeaponSSRS::UpdateCL` skips `SyncRockets` |

`CEntityAlive::shedule_Update` skips the condition update for a live mirror, which relies on a mirror's
health never reaching zero locally: the hit echo parks at `EPS`, the bulk never streams a dead creature, and
scripted health writes are refused.

**xrRazom: a grenade remembers who threw it.** `CExplosive::SetInitiator` sets `m_xrr_remote_initiator` when
`xrr_is_remote_authored_or_corpse_at(id)` holds while the initiator still resolves; `xrr_remote_initiator()`
is the latch or a live lookup. The frag `SendHits` gate in `CExplosive::Explode` and the blast-to-actor
gate (`CExplosive::ExplodeWaveProcessObject`) read it. That gate also sends no blast to a non-actor on a
peer: a peer's own explosive has a host copy (the minted grenade, the avatar's replayed round), whose
blast is the one that counts there. The latch is needed because `CExplosive::net_Relcase` resets the
initiator to the explosive once the thrower's object is destroyed (offline or released). Callers: `Grenade.cpp`, `WeaponRG6.cpp`,
`WeaponRPG7.cpp`, `WeaponMagazinedWGrenade.cpp`, and the grenade replay drain (`mirror/xrr_mirror_spawn.cpp`);
`HelicopterWeapon.cpp` sets its own id and marks the rocket through `xrr_mark_remote_initiator` when the heli
is a mirror (`xrr_is_peer_session()`: on a peer every heli is one), which the creature predicates do not cover. A thrower's own relayed throw names
the local actor and is never marked. `xrr_send_grenade_throw` (`sync/xrr_grenade_send.cpp`) runs only on the
host.

**xrRazom: a mirror's death destroys none of its ammo.** `CAI_Stalker::Die` (`ai/stalker/ai_stalker.cpp`)
returns after `SetSlotsUseful(false)` in a peer world. Its own pass would follow the mirror's active slot and
send `GE_DESTROY` straight to the local server, past every Lua release guard; the host destroys the
corpse's ammo, and peers get `ITEM_REMOVE`. Until that arrives the peer's corpse still shows the ammo.

### Callbacks past the binder gate

**xrRazom: the binder gate stops the tick, not callbacks.** A mirror's `net_Spawn` still runs
`xr_logic` setup, so `db.storage[mirror_id]` holds the section's logic. Every callback the binder
registered with `set_callback` still runs its Lua on the peer: death, hit, patrol, and sound on a
stalker mirror (the one class that still runs `process_sound_callbacks`). Examples:
- `CEntityAlive::Die` (`entity_alive.cpp`) raises `eDeath` on a mirror when the host's `NPC_DIED`
  arrives (`net/xrr_rpc_alife.cpp`). In `bind_monster.script`, the death callback issues `mob_death`,
  whose handler calls `xr_logic.try_switch_to_another_section`. On a peer that switch refuses stalkers
  and monsters, so the host's `[death]` section switch does not replay (see
  [world_sync_creatures.md](../guides/world_sync_creatures.md#what-keeps-a-mirror-passive)).
- `eHit` is raised on a mirror on purpose, by the hit echo ([Hits](actor-and-avatar.md#hits)).

So when a peer runs an NPC's scheme logic unexpectedly, look for a callback path first, and read the
peer's log before writing a guard. `SendScriptCallback`-based hooks are a separate path, and the
binder gate does not affect them.

**xrRazom: a task's status functor never runs on a peer, callback or not.** Its only caller is
`CGeneralTask:check_task` (`task_objects.script`). On a peer, xrRazom's wrap of `check_task`
(`xrRazom/gamedata/scripts/xrr_patch_quests.script`) clears `status_functor` for the call, and the
condlists of every task that is not peer-local, because the host decides task completion.

### Weapons and the best-item cache

**Vanilla: a stalker caches pointers to the items it evaluates.** `CAI_Stalker::m_best_item_to_kill`,
`m_best_ammo`, `m_best_found_item_to_kill` and `m_best_found_ammo` hold items. `update_best_item_info_impl`
(`ai/stalker/ai_stalker_fire.cpp`) `smart_cast`s the stale `m_best_item_to_kill` (to feed
`_g.update_best_weapon`) before recomputing it, so a freed item crashes the update, typically from
`CAI_Stalker::Hit`. Vanilla never frees an item under a live owner; NPCs drop items.

**xrRazom: `CAI_Stalker::OnItemDrop` clears those four slots when they hold the leaving item.** The
clear runs unconditionally, for real NPCs and mirrors alike. `OnItemDrop` fires on a destroy too:
1. `GE_DESTROY` of an owned item makes the server send `GE_OWNERSHIP_REJECT`.
2. The client's `CInventory::DropItem` (`just_before_destroy = true`) calls the owner's `OnItemDrop`, in
   the same processing that frees the item.

The avatar needs no such site: it is a `CActor` and has no best-item cache. Why peers never mint
NPC weapons is in [alife-objects-ids.md](alife-objects-ids.md#release-and-destroy).

### Script animations

**Vanilla: a non-empty stalker script-animation queue hides all locomotion.**
`CStalkerAnimationManager::update_impl` (`stalker_animation_manager_update.cpp`) returns right after
`play_script()` while the queue holds anything. The queue pops only when a clip ends and fires its blend
callback (`script_play_callback`, `stalker_animation_script.cpp`); a looped idle never does. So a stale
entry slides the NPC along without leg animation.

**xrRazom: `clear_script_animations()` is the one seam that broadcasts a clear.** The planner's action
`initialize` / `finalize` (`stalker_base_action.cpp`) and `attach_Holder` clear the queue in C++,
bypassing Lua's `clear_animations`. So `CStalkerAnimationManager::clear_script_animations` sends
`ALIFE_NPC_SCRIPT_ANIM`'s clear (flags 0xFF) itself when the queue was not empty, and
`add_script_animation` sends each add. On the peer, `xrr_mirror_add_script_anim`
(`mirror/xrr_mirror_apply.cpp`) clears before adding when the mirror is **dormant**, that is when
`processing_enabled()` is false and the engine runs no updates for it. A dormant mirror never pops, so
appending would build a backlog.

### Torch

**Vanilla: an NPC torch that was never enabled does not attach.** NPCs carry no default torch;
`sr_light.script` creates a `device_torch` in the NPC at night. `CAttachmentOwner::can_attach`
(`attachment_owner.cpp`) requires `item->enabled()`, so a torch spawned into an inventory and never
`enable(true)`'d does not bind to the bone: it reports lit but projects no cone.

**xrRazom: a mirror's torch attach follows the host's attach state.** `ITEM_STATE`'s `INV_F_ATTACHED`
is applied by `xrr_apply_mirror_item_attached` (`sync/xrr_item_snapshot.cpp`) through `enable()`.
`MirrorRegistry::apply_npc_torch` (`mirror/xrr_mirror_torch.cpp`) only switches the light. An avatar's
torch follows its torch slot instead (`reconcile_worn_gear`).

### Sounds

**Vanilla: a sound's owner object is AI-hearing attribution.** `CActor::feel_sound_new`
(`Actor_Feel.cpp`) raises `m_snd_noise`, the HUD noise meter, for sounds the actor owns. So replaying a
remote NPC's sound anchored to `db.actor` spikes the local noise meter.

**xrRazom: a replayed NPC sound is never anchored to the local actor.** `xrr_world_play_sound_at`
(`xrRazom/net/xrr_rpc_world.cpp`), the `SOUND` path for a sound no mirror can play (no mirror, or `play_replicated` refused it) and the
`PEER_ANIM` sound, anchors it to the object, or to nil (an anonymous world sound). It plays through
`CScriptSound::PlayNoFeedback`, so the `COnBeforePlayScriptSound` hook still sees it.

### Anomaly gates for AI stalkers

**Vanilla: two engine flags keep AI stalkers out of anomalies.** With `g_ai_die_in_anomaly` 0:
1. `CAI_Stalker::feel_touch_contact` drops a zone contact unless `m_enable_anomalies_pathfinding` is
   set, so the zone never calls `feel_touch_on_contact`.
2. `CAI_Stalker::feel_touch_on_contact` refuses a zone unless `m_enable_anomalies_damage` is set, so the
   stalker never enters the zone's `m_ObjectInfoMap`.

Both flags have script setters (`script_game_object3.cpp`), and xrRazom sets neither: a mirror keeps
vanilla's behaviour, and on a peer the host owns zone state anyway
([alife-objects-ids.md](alife-objects-ids.md#ownership-and-events)). The script-side gate that matters
for the avatar is in [Anomalies](actor-and-avatar.md#anomalies).

### Facing

Where a creature's live heading is stored, and how a spawn seeds it, is in
[alife-objects-ids.md](alife-objects-ids.md#create-spawn-register).

**xrRazom: a mirror's heading must be right at spawn.** `spawn_item` zeroes the angle, so the mirror
spawn writes the host's yaw into the CSE, negated (`mirror/xrr_mirror_spawn.cpp`). After that, a wire
yaw reaches the body in one of two ways:
- `CCustomMonster::UpdateCL` rotates it from `NET_Last`;
- for a dormant mirror, or one whose `UpdateCL` has stalled, the bulk apply
  (`mirror/xrr_mirror_apply.cpp`) rotates the `XFORM` directly.

Neither runs while `animation_movement_controlled()`, that is while a script clip with
`use_movement_controller` plays. Such a mirror (a sitting or guarding NPC) keeps its spawn heading.

**Vanilla: `CCustomMonster::UpdateCL` applies `NET_Last` only partly.** The yaw and torso-pitch rotation
needs `m_update_rotation_on_frame`, and both it and `translate_over(NET_Last.p_pos)` are skipped while
`animation_movement_controlled()`, which a stalker's walk or run cycle also turns on. So a stalker mirror
sets the flag before `inherited::UpdateCL` and moves its `XFORM` itself afterwards
(`xrr_mirror_stalker_update_cl`, `mirror/xrr_mirror_stalker.cpp`).

**Known defect: a monster's streamed heading comes from its `XFORM`.** The host's bulk encoder takes a
monster's yaw from `XFORM().getHPB` (`ai/xrr_ai_broadcast.cpp`), not from `m_body.current.yaw`. So a
host monster that is online but has not yet run `UpdateCL` after a save load streams a stale heading.

### Wounded NPCs and dialogs

**Vanilla: wounded dialogs need a live wounded-scheme instance.** `dialog_manager` gates them on
`xr_wounded.is_wounded(npc)`, which reads `db.storage[id].wounded`. A mirror never builds that scheme
instance.

**xrRazom: on a peer, wounded state comes from the host's pstor.** Before a peer talks to or trades
with an NPC, it claims the NPC exclusively with `NPC_LOCK`. The host's grant carries the NPC's pstor
(`write_npc_pstor_blob`, `net/xrr_rpc_npc_trade.cpp`), so dialog preconditions read host state. `xrr_patch_client.script` replaces `xr_wounded.is_wounded` and `is_heavy_wounded_by_id` on the
peer to read `pstor.wounded_state`. On a peer, dialogs and UI are the only consumers of an NPC's pstor.
The grant also carries the NPC's start dialog, the first entry `CAI_PhraseDialogManager::UpdateAvailableDialogs`
offers ahead of `hello_dialog`; vanilla sets it only from `xr_meet`'s update, which a mirror never runs.
Lua cannot read it: `CScriptGameObject::GetStartDialog` (`script_game_object2.cpp`) returns `void`, so
`npc:get_start_dialog()` is always nil.
Known gaps:
- the trade button may stay enabled on a wounded mirror;
- `is_psy_wounded_by_id` is not patched;
- surrendering to a peer in combat is untested.

## Monster abilities on mirrors

A **control com** is one of a monster's control components (`CControlJump`, `CControlRotationJump`,
`CControlThreaten`, the controller's psy hit, …, under `ai/monsters/`). The control manager lets one
com at a time capture a control such as `eControlAnimation`, and that com drives the monster until it
ends.

**xrRazom: a mutant mirror replays a move by running the vanilla control com, fed edges only.** The host
sends each control-state edge as one `MONSTER_CONTROL_EDGE` with a `MonsterControlEdge` sub-action
(`net/xrr_net_rpc.h`):
- jump begin, ground and end;
- rotation jump begin and end;
- psy hit begin and end;
- threaten begin and end;
- zombie fake death begin and end.

On the peer, `xrr_handle_monster_control_edge` (`mirror/xrr_mirror_apply.cpp`) starts the com through
`CControlManagerCustom::mirror_jump`, `mirror_rotation_jump` or `mirror_threaten`
(`ai/monsters/control_manager_custom.cpp`). These bypass the com's start conditions. Each falling edge
first checks that its com still owns `eControlAnimation`, so a late or duplicate edge cannot end a com
that a newer begin edge started.

**Vanilla: a com that no longer captures a control reads null data.** `CControl_Manager::data(who, type)`
(`control_manager.cpp`) returns null unless `who` is that control's current capturer, and the
`VERIFY(ctrl_data)` after it in `CControlJump::select_next_anim_state`, `CControllerPsyHit::play_anim`
and `CControlRotationJump::on_release` is debug-only. A queued `eventAnimationEnd` that reaches a com
after its capture was released writes through null in a shipping build.

**Vanilla: a psy-dog phantom ignores hits until its parent id is set.**
`CPsyDogPhantom::is_wait_to_destroy_object()` (`psy_dog.h`) is `m_parent_id == 0xffff`, and `Think` and
`Hit` return at once while it holds. `m_parent_id` comes from the server entity's `m_spec_object_id`,
which only `CPsyDog::spawn_phantom` (`psy_dog.cpp`) writes.

**Vanilla: a jump can end without grounding.** `CControlJump` can terminate by a velocity bounce or at
the path's end without ever calling `grounding()`. A mirror fed only the ground edge would park in the
glide loop, so the host sends both `MCE_JUMP_GROUND` and `MCE_JUMP_END`.

**xrRazom: a jump's entry state is sampled before `select_next_anim_state`.** `CControlJump::start_jump`
(`ai/monsters/control_jump.cpp`) caches `m_xrr_entry_cur` / `m_xrr_entry_prev` before that call,
because the call advances the state past the first phase. Sampled after it, a snork's wind-up would be
skipped on the mirror.

**xrRazom: never `PlayCycle` an ability on a mirror while a control com holds `eControlAnimation`.** The
next frame's `SelectAnimation` overwrites the clip. Replay the com instead, as above.

**xrRazom: a sticky ability byte and one-shot effects ride separately.**
- `MonsterAbility` (`core/xrr_engine_bridge.h`) is a per-mutant byte carried in the `AI_FLAGS` `slot`
  field, which monsters do not otherwise use. It holds one ability at a time (burer shield and
  telekinesis, poltergeist flame, attack on the run, …).
- One-shot effects on the peer's actor ride `MONSTER_ABILITY_EFFECT` with an `effect_type` sub-action
  (`MonsterEffectType`, `core/xrr_engine_bridge.h`): gravi prepare start and end, hit, and wave (`ME_GRAVI_WAVE` goes to every peer); psy start and
  end; vampire start and end; stomp FX (`ME_STOMP_FX`, to every peer) and hit; poltergeist flame, death and detect; the controller's psy
  shock replayed on the victim peer (`ME_CONTROL_HIT`, from `CController::control_hit`, with
  `xrr_control_hit_effector` / `xrr_control_hit_sound`); its power hit (`ME_CONTROL_POWER_HIT`,
  param1 = the stamina hit); and the anti-aim hit (`ME_ANTI_AIM_HIT`, the mirror's effector and
  callback, so the burer's weapon pull).

**xrRazom: some monster branches also treat an avatar as a player target.** Beside the identity
re-gates (`== Actor()` for the local effect, `xrr_is_player_dummy(id)` for the forward), the burer's
shield tests `xrr_dummy_is_reloading_weapon` (`burer.cpp`, used in `burer_state_attack_shield_inline.h`),
`anti_aim_ability::target` (burer, psy dog) aims with an avatar's eye camera, the dog's `can_use_agressive_jump` (`dog.cpp`) and the poltergeist's `Hit` and telekinesis trace
(`poltergeist.cpp`, `CPolterTele::trace_object`) accept an avatar.

**Where an ability chooses or weighs a player itself.** Most abilities act on `EnemyMan.get_enemy()` and
treat an avatar like the host. Vanilla wrote seven sites against `Actor()` alone (audited `Actor()` /
`g_actor` / `CurrentEntity()` across `ai/monsters/`). xrRazom makes each ask about every player through
two bridge helpers in `mirror/xrr_mirror_registry.cpp`:
- `xrr_any_player_sees(obj)`: the local actor or, on the host, any avatar sees `obj`;
- `xrr_pick_player_target(current_enemy, from, qualifies, ctx)`: the current enemy if it is a standing
  player that passes the site's own vanilla test, else the nearest standing player that passes, else a
  downed one.

Both return the vanilla answer in solo, where the candidate list is the actor alone. On a peer the list
is the local actor only, so a mirror never picks the host's avatar.

| Site | Now |
|---|---|
| `CControllerPsyHit::check_start_conditions` (`controller/controller_psy_hit.cpp`) | the tube targets `xrr_pick_player_target` over vanilla's test (seen now, ≥ 3.5 m, no psy-hit effector already on the local actor); it used to take the host first |
| `CPolterFlame::update_schedule` (`poltergeist/poltergeist_flame_thrower.cpp`) | one flame block with `xrr_pick_player_target` over vanilla's test (inside `flame_aura_radius`, accessible); the old avatar block shared the delay the host's flame had just reset |
| `CPolterTele::update_schedule` (`poltergeist/poltergeist_telekinesis.cpp`) | one target from `xrr_pick_player_target` over vanilla's test (within `Tele_Distance`), passed to the find, raise and fire steps. Before, it threw at `EnemyMan.get_enemy()`: at an NPC it fought, and not at all with no enemy, in solo too |
| `CMonsterEnemyMemory::update` (`monster_enemy_memory.cpp`) | an avatar joins memory under the actor's rule, when *it* sees the monster within `feel_enemy_max_distance` (50 m, `defines.ltx`); dangerous sounds count while `xrr_any_player_sees` the monster. Before, an avatar joined only when the monster saw it, and sounds only while the host did |
| `CStateBloodsuckerVampireExecute::check_start_conditions` (`bloodsucker/bloodsucker_vampire_execute_inline.h`) | with a player as the current enemy, the grab takes `xrr_pick_player_target` over vanilla's per-target tests, and forces `EnemyMan` only once all have passed (`xrr_vampire_forced`, unforced in `cleanup`). Before, it forced a closer avatar ahead of the tests, so a failed test left the bloodsucker locked on that peer |
| `CStateMonsterAttack::check_run_away_state` (`states/monster_state_attack_inline.h`) | a despondent monster flees from no player; vanilla's `!= Actor()` exempted the host only |
| `CStateBloodsuckerPredator::check_start_conditions` (`bloodsucker/bloodsucker_predator_inline.h`) | predator stalking starts only while `xrr_any_player_sees` nothing; before, only the host's sight counted |

All seven are †. Not targeting: `CControlPathBuilder::can_use_distributed_computations` reads only the
host's sight, for path-search scheduling. Per-machine effects, symmetric by construction:
`monster_aura`, `CPsyDogAura`, the poltergeist's detection (host plus the nearest peer). Not audited: the
bloodsucker's script-driven alien control, which installs `CControlledActor` on `Actor()` only.

**xrRazom: confirm a control com fires on the host before porting it to a mirror.** For example, in
vanilla
`CControlRunAttack` almost never starts; the attack animations players see come from the state
machine's `set_override_animation` (not re-verified).

**Known gap: a peer that joins during a zombie's fake death sees it standing.** The fake death replays
only from its `MCE_FAKE_DEATH_BEGIN` / `END` edges, and the down window lasts about 5 s.

## NPC refresh and interpolation

**Vanilla: three mechanisms set how often an NPC advances on its own machine.** They measure from the
camera, and none has a field-of-view, zoom or scope term. Which thread runs each part is in
[threads-timing.md](threads-timing.md#threads-and-what-runs-where).
1. **The crow flag → per-frame `UpdateCL`.** A crow is an object `CObjectList::Update` updates this
   frame. An object becomes one in any of these places:
   - in `CObject::UpdateCL` (`xr_object.cpp`): within `CROW_RADIUS` (30 m) of the camera in any
     direction; between 30 m and `CROW_RADIUS2` (60 m) only if it was rendered last frame
     (`hom_frame + 2 > dwFrame`); always when `AlwaysTheCrow()` is true or its parent is the view
     entity;
   - in `CObject::renderable_Render`, whenever a render pass submits it, at any distance;
   - in `CObject::shedule_Update`, on every schedule tick, which makes the schedule rate the floor.

   "Rendered" means submitted to the renderer (sector, HOM and frustum tests), not visible on screen,
   so the tests over-include objects behind walls that are not occluders. An NPC that is off-screen and
   beyond 30 m updates at schedule rate. On the host, crowing costs far less than NPC think does.
2. **`shedule_Scale` → the AI-think and locomotion interval**, the floor for `UpdateCL` when not crowed.
   The base is `distance / 200` (`xr_object.h`). The scheduler (`xrSheduler.cpp`) turns it into an
   interval between `max(30, t_min)` and `(1000 + t_max) / 2`. For a `CCustomMonster` (`t_min` 100,
   `t_max` 250) that is 100–625 ms: about 10 Hz at 0 m, 2.8 Hz at 100 m and 1.6 Hz from 200 m on.
3. **The `NET` interpolation buffer, `NET_Latency` = 50 ms** (`xrServer.h`).
   `CCustomMonster::UpdateCL` renders at `timeServer() - NET_Latency`, between the two samples that
   bracket that time. `shedule_Update` trims the queue against the same 50 ms. A mirror's stamps carry
   xrRazom's allowance on top (below). When the render time outruns the newest sample, vanilla
   extrapolates. It has no velocity guess, so extrapolating means
   freezing at the last sample.

**Vanilla: a non-crowed NPC far from the camera crawls rather than walks slowly.**
`CCustomMonster::UpdateCL` clamps the time since its last update to 100 ms, and path movement advances
by that clamped delta. A `CCustomMonster` schedule interval is never below 100 ms, so an NPC updated
only at schedule rate loses the rest of each interval from its movement: about 44 % of real time at
30 m, 84 % from 200 m. Aim runs on every `UpdateCL`, but it follows the memorised enemy position, which
`Exec_Visibility` and `memory().update` refresh only in `shedule_Update`, at think rate. A stalker's
think interval is the same 100–625 ms; under `sniper_update_rate`, `CAI_Stalker::shedule_Scale` returns 0.
`CAI_Stalker::shedule_Update` calls `inherited::inherited::shedule_Update`, so it skips
`CCustomMonster::shedule_Update`: a probe placed there never sees stalkers.

**xrRazom: a mirror is smooth only if samples arrive faster than the buffer.** Vanilla looks smooth at
distance despite sparse simulation, because `UpdateCL` interpolates every frame between samples. On a
peer, the samples are the host's sends, so the send interval must stay under the 50 ms window (about
20 Hz). At a slower rate the buffer underruns, and the mirror glides, freezes, then jumps.
Magnification makes sub-degree steps glaring. That is why the host's extra rate is scope-aware rather
than blanket (see [networking.md](networking.md#the-hosts-npc-stream-rates)).

**xrRazom: a brief underrun holds the mirror's pose; a stalled stream snaps.** In
`CCustomMonster::UpdateCL`, a live mirror keeps its last interpolated pose while the render time is
less than 150 ms past the newest sample, then snaps to that sample. A render time behind the whole
queue starts from the oldest sample, so a fresh mirror is never pinned to the origin.

**xrRazom: the host simulates finely near every player, not only near its camera.** Host-side
overrides extend vanilla's bubbles to the peers:
- `CCustomMonster::shedule_Scale` (`CustomMonster.cpp`) uses the nearest of {host camera, every peer
  avatar}. It is omnidirectional. `CWeapon::shedule_Scale` (`Weapon.cpp`, measured from the owner),
  `CScriptZone::shedule_Scale` (`script_zone.cpp`) and `CCustomZone::shedule_Scale` (`CustomZone.cpp`)
  do the same. `CStepManager` (`step_manager.cpp`)
  plays step sounds, which AI hears, near a peer as it does near the camera.
- `CCustomMonster::AlwaysTheCrow` and `CAI_Stalker::AlwaysTheCrow` (a stalker has its own override)
  force-crow an NPC that `xrr_peer_wants_crow_id` names. The set is built by `crow_classify`
  (`mirror/xrr_mirror_registry.cpp`) from three regions: a 25 m sphere around each peer, a wedge of
  about 140° out to 200 m in front of its body (the send cone's reach, `XRR_TX_RADIUS_SQ`), and the
  scope wedge (see [networking.md](networking.md#the-hosts-npc-stream-rates)). With the facing unknown
  it falls back to a 100 m sphere (`XRR_PEER_CROW_SPHERE_RADIUS_SQ`). Player avatars are always in the
  set.
- `CWeapon::AlwaysTheCrow` (`Weapon.cpp`) crows an NPC's held weapon while its owner is in such a
  bubble, because a weapon fires at most one shot per `UpdateCL`.
- `CalculateBonesThread` adds a bones bubble around each peer (see
  [Bones on the host](#bones-on-the-host)).

The set and the peer views it is built from are refreshed on the main thread and read by workers (see
[threads-timing.md](threads-timing.md#xrrazom-code-on-worker-threads)). `[xrr-stats]` prints the crow
counters (`crow_forced`, `crow_core`, `crow_wedge`, `crow_scope`, `crow_dummy`) and `sched_bubble_hits`.

A faster send rate is useless past these bubbles: an NPC the host integrates at schedule rate carries
nothing new. Crow extension applies only to objects whose peer-visible behaviour depends on the host
object's update rate. A target-streamed object, such as the helicopter (pose streamed by `HELI_STATE`),
does not need it.

**xrRazom: do not change `NET_Latency` or the engine's interpolation; deepen the mirror buffer on the
bulk timeline instead.** `NET_Latency` and `CCustomMonster::UpdateCL`'s interpolation are global: they
serve the host's export and every avatar as well as mirrors. A mirror's depth is set where its samples
are stamped. `xrr_apply_npc_state_bulk` (`mirror/xrr_mirror_apply.cpp`) stamps each at
`host_ms + offset + J`, so a mirror renders `NET_Latency + J` behind the host:
- `J` is the arrival lateness seen lately plus a margin of one host frame, 16 ms. The lateness term
  is a maximum of how much later than the fastest arrival a packet came, decaying 10 ms per 100 ms so
  one spike does not hold `J` at its cap;
- it is clamped to 16–60 ms: `apply_net_update`'s rebase puts the queue's base at stamp − 110 ms, and
  that must stay behind the render time;
- it moves at most 1 ms per 100 ms, because each step changes the dt between stamps that the stalker's
  speed estimate and the ODE velocity read.

What `+J` does to each consumer of a mirror's `NET` queue †:
- the `shedule_Update` trim and the 150 ms hold in `CCustomMonster::UpdateCL`, and the stalker's 350 ms
  stale test, all act `J` later; the queue holds `J` ms more of samples, within `NET_DEQUE_MAX`;
- the gap and rebase tests in `apply_net_update` compare stamp with stamp and are unchanged;
- a non-stalker past its live window pushes `timeServer()` itself, which can land behind the last bulk
  stamp, so that push is held one millisecond past the newest (`xrr_net_push_stamp`, `CustomMonster.cpp`);
- everything applied on arrival rather than through the queue (flags, weapon state, health,
  `NPC_EDGE_BATCH`, `NPC_SHOTS`) now leads the drawn pose by `NET_Latency + J` instead of `NET_Latency`.

The peer's `[xrr-stats]` prints `mir_j=` and `underrun=`: samples that arrived after the render time
had passed the mirror's newest one although their spacing fitted the buffer (`NET_Latency + J`), so
the slow tiers, whose spacing is wider by design, do not count.

### Bones on the host

**Vanilla: NPC bones are computed by one worker pass around the camera.** `CalculateBonesThread`
(`EngineThreading.cpp`) runs once per frame, alongside the render. It queries the spatial database
around the saved camera position, out to the weather's `fog_distance`. It keeps objects in the frustum
and off-screen objects within 250 m, then calls `CalculateBones(TRUE)` on every kinematics visual it
kept, nearest first, with no budget. An object outside that set gets no bone update from this pass.
How the pass shares bones with other threads is in
[threads-timing.md](threads-timing.md#threads-and-what-runs-where).

**Vanilla: AI vision depends on that pass.** `CCustomMonster::eye_pp_s0` (`CustomMonster.cpp`) builds
the eye matrix from the eye bone at the end of `UpdateCL` and no longer computes bones itself. So an
NPC the pass skips sees, aims and plays IK root motion on stale bones. The camera LOD inside
`CKinematics::CalculateBones` is compiled out (`OPTIMIZE_CALCULATE_BONES` is commented out in
`device.h`).

**xrRazom: on the host, the pass also runs around every peer.** `CalculateBonesThread` asks
`xrr_peer_anchors` for up to 8 peers. For each peer it:
- admits every renderable kinematics visual within `XRR_PEER_BONES_RADIUS` (100 m), in any
  direction, with no frustum or distance cull;
- while its facing is known, also admits objects in the crow wedge's shape, ~140° out to
  `XRR_PEER_BONES_WEDGE_RADIUS` (200 m), with no fog cap;
- while that peer is scoped and its facing is known, also admits objects in a ~30° wedge out to
  `min(XRR_PEER_SCOPE_BONES_RADIUS, fog_distance)` (600 m).

An object is admitted once, by the host camera or by the first peer that admits it, and sorts by its
distance to that viewer. The sphere and the wedge cover the crow bubble, so every NPC forced to
per-frame `UpdateCL` for a peer also gets per-frame bones. Past 100 m the bubble is a wedge because a
200 m sphere would be four times the 100 m sphere's area, in every direction. Two seams †:
- the bones test uses the visual's bounding-sphere centre and crow uses `Position()`, so an NPC exactly
  on the wedge's edge can be crowed for a few frames without bones;
- the wedge admits every kinematics visual, corpses and skeletal props included, not only crowed NPCs,
  so the bones cost grows faster than `crowpk=` shows.

In fog shorter than 600 m, the scope wedge falls short of the crow scope tier. The radii are constants,
not the `ik_calc_dist` console variable. With no peers
the block does nothing. A peer needs none of this: it computes its mirrors' bones in its own pass.

### NPC perception

**Vanilla: vision alternates a frustum query and a ray trace, and the trace is asynchronous.**
`CCustomMonster::Exec_Visibility` (`CustomMonster.cpp`) runs `eye_pp_s1` on one think tick (the view
range and `feel_vision_query`) and `eye_pp_s2` on the next, which forks `feel_vision_update` into
`Device.secondary_tasks`. `memory().update` runs right after it without waiting, so it usually reads
the previous trace, or whatever the running trace has written so far. `Feel::Vision`
(`Feel_Vision.cpp`) guards its lists with SRW locks and holds `ISpatialShared` references. Nothing waits
for an in-flight trace before a destroy, which is safe only because objects are freed after the frame's
join. `vision_client` (`vision_client.cpp`, actor and car memory) works the same way.

**Vanilla: NPC view range is capped by the a-life online distance.** `CCustomMonster::update_range_fov`
uses `ai().alife().online_distance()` (`switch_distance * (1 - switch_factor)`) as the far plane when
a-life exists, instead of the weather's `far_plane`; fog density still shortens it. The value is global,
so an NPC near a far peer sees as far as one next to the host. Changing the switch distance (from Lua,
`alife():set_switch_distance`) changes how far every NPC sees. `ai_vision_speed_boost` multiplies how
fast visibility accrues. With `ai_enhanced_vision` (default 0), `Feel::Vision::feel_vision_get_vispoint`
(`Feel_Vision.h`) also returns a target whose visibility has not yet risen above zero.

**Vanilla: the Lua enemy check is cached per target.** `CEnemyManager::useful` (`enemy_manager.cpp`)
keeps the result of the Lua `useful` callback for `g_enemy_manager_useful_cache_time` ms (200, jittered
by target id; -1 disables). A change in what the callback returns reaches the NPC up to that late.
