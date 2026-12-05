# Rendering

Engine behaviour to know before you touch what an object looks like, in vanilla X-Ray and in xrRazom:
objects that are present but never drawn, how a visual change drops bone callbacks, how outfits and
attachments change a body, and how the first-person camera and HUD are built each frame. Each fact names
the file and function it describes, so you can re-check it against the tree. **Vanilla** marks engine or
base-script behaviour; **xrRazom** marks what this repo adds.

[alife-objects-ids.md](alife-objects-ids.md) covers spawning and the online switch;
[actor-and-avatar.md](actor-and-avatar.md) covers the peer avatar and [mirror-npcs.md](mirror-npcs.md) the mirror NPCs;
[animation.md](animation.md) covers torso clips, gestures and HUD hand animations;
[physics.md](physics.md) covers collision and ragdolls; [profiling.md](profiling.md) covers the frame
profiler; [threads-timing.md](threads-timing.md) covers which thread runs what in a frame. Where files live:
- A bare engine file is in `src/xrGame/`. `xr_object.cpp`, `xr_object_list.cpp` and `CameraManager.cpp` are
  in `src/xrEngine/`; `ISpatial.*` is in `src/xrCDB/`.
- `core/`, `net/`, `sync/`, `mirror/` and `player/` are under `src/xrGame/xrRazom/`.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua. Any other bare `*.script` is vanilla (base archive).

## Contents

- [Objects spawned during load](#objects-spawned-during-load) — present but never drawn, why a
  no-op move does not heal it, the gates xrRazom uses.
- [The DX11 distance cut](#the-dx11-distance-cut) — dynamic objects past half the far plane are not drawn.
- [Visuals and attachments](#visuals-and-attachments) — an outfit replaces the whole body visual,
  attachments ride a bone, a visual change drops bone callbacks, script attachments draw with their
  owner.
- [First-person camera and HUD](#first-person-camera-and-hud) — effector order and the deferred
  list, the shared `m_FPCam`, the pick follows the camera, HUD FOV, movement bob, `hud_adjust` scope,
  `custom_ui_func`, input order.

## Objects spawned during load

**Vanilla: an object created during precache is present but never drawn.**
[alife-objects-ids.md](alife-objects-ids.md#online-and-offline) states the rule and the two engine
facts that make the window hard to avoid. In short:
- A static `CObject` created while `Device.dwPrecacheFrame > 0` is never drawn, though `net_Find`
  returns it, it is flagged visible, and it has a visual and a correct position.
- Engine lights born in that window stay dark even across `turn_off` / `turn_on`.
- The switch manager runs uncapped during precache, so an entity in switch range is onlined inside the
  window anyway.

**Vanilla: only a real move heals it.** A moving entity (an NPC, a monster, a falling prop) heals on
its first real move, because `ISpatial::Move` (`ISpatial.cpp`) removes the object from the spatial
tree and inserts it again. A call without movement does not heal it:
- `CObject::spatial_update` (`xr_object.cpp`) skips `spatial_move` when the centre and radius are
  unchanged;
- `ISpatial::Move` returns early while the object is still inside its node.

Taking the object offline and back online at run time heals it, because that creates a new `CObject`.

**xrRazom: hold every peer-side online until precache is over.** The peer creates the server object at
once, so condition, ammo, upgrades and `se_object` data land on it. Only the client `CObject` waits
until precache ends. The gates in the tree:
- mirror spawns: `MirrorRegistry::drain_pending_mirror_spawns` (`mirror/xrr_mirror_spawn.cpp`) returns
  while `dwPrecacheFrame > 0`;
- creation rows (world items and other created objects): `world_ready()` in
  `sync/xrr_creation_rows.cpp`;
- world-seed rows other than items: a post-precache settle counter (`XRR_SEED_SETTLE_FRAMES`,
  `sync/xrr_world_seed.cpp`), so a lamp is not born dark.

`Device.dwPrecacheFrame` is still 0 while the world is being built, so at the world-create seam a test
for `> 0` passes too early. A gate there counts frames after precache instead.

The symptom to recognise: the thing is there (it can be picked up, or an anomaly still damages) but
it is not drawn. An anomaly zone heals only after an offline/online cycle, for example walking out of
switch range and back.

## The DX11 distance cut

**Vanilla (MT engine): distant dynamic objects and lights are not drawn on DX11.** `R4FullDetailRejectSpatial`
(`Layers/xrRender/r__dsgraph_render.cpp`), called from `r_dsgraph_capture_dynamic` and
`_capture_lights`, skips a spatial farther from the camera than
`max(100, far_plane × r4_full_detail_distance_scale)` plus its radius. The variable defaults to 0.5 (1 turns
the cut off) and has no options row. There is no field-of-view term, so a scope does not help; only HUD-mode
lights are exempt. A weather `far_plane` of 710 cuts at about 355 m. Avatars, mirrors and worn lights past it are not
drawn †, although the host still runs their bones for scopes ([mirror-npcs.md](mirror-npcs.md#bones-on-the-host)).

## Visuals and attachments

**Vanilla: an outfit replaces the whole body visual.** `CCustomOutfit::ApplySkinModel`
(`CustomOutfit.cpp`) calls `CActor::ChangeVisual` with one complete body model:
- In multiplayer it reads the team section's entry for the outfit's section and builds
  `mp_skins_path:skin_path` + that name + `.ogf`. Each team and outfit pair is its own full-body model.
- Otherwise, or when the team has no entry, it uses the outfit's `actor_visual` (`m_ActorVisual`).

Undressing goes back to the default visual. The multiplayer server picks the base skin the same way
(`game_sv_Deathmatch::SetSkin`, `game_sv_deathmatch.cpp`). This is the vanilla `CActorMP` machinery
the X-Ray Multiplayer Extension mod builds its player bodies on.

**Vanilla: attachments are separate models on a bone.** An object's `attachable_items` line lists
sections (`CAttachmentOwner`, `attachment_owner.cpp`). Each such section names its bone with
`attach_bone_name` plus an offset (`CAttachableItem`, `attachable_item.cpp`). Helmets in multiplayer
mods are attached this way, not baked into the body. Four traps:
- `CAttachableItem::enable(true)` attaches only on a false → true edge. An item whose section has no
  `attach_*` rows starts *enabled*, with an empty bone name, so `enable(true)` does nothing for it.
- `enable(true)` makes the item visible even when `owner->attach` refuses it, and `UpdateXForm` then
  places that unattached item at the weapon bones.
- `CAttachmentOwner::attach` resolves the bone name without a `BI_NONE` check, and
  `AttachmentCallback` indexes the bone instance unchecked, so a bone the owner's skeleton lacks
  crashes on the next bone update.
- `CInventoryOwner::OnItemRuck` and `OnItemDrop` call `detach`. `CAttachmentOwner::net_Destroy`
  `R_ASSERT`s that nothing is still attached.

**xrRazom: an avatar's hand device is attached this way.** `CXrrPeerAvatar::reconcile_held_device`
(`player/xrr_avatar_detector.cpp`) attaches the real item by id ([player_sync.md](../guides/player_sync.md#equipment)).
It checks the bone first, flips `enable` off and on, and drops the attach if `attached()` stays false.

**Vanilla: a held `CFlashlight` lights only in the local player's hand.** `CCustomDevice::UpdateCL`
returns for any parent but the local player, so nothing switches it on. `CFlashlight::UpdateCL` puts
it out when it is not on the HUD (`IsAttachedToHUD`) and places it from `HudItemData()`, which only the
HUD item has. `net_Spawn` marks its beam a player light (a 0.2 volumetric scale in
`r4_rendertarget_accum_spot.cpp`) with a shadow whatever its type.

**xrRazom: an avatar's `CFlashlight` lights in place.** For a remote-authored parent `CFlashlight::UpdateCL`
places the lights on the item's `XFORM` instead, and `xrr_switch_avatar_light` switches them, an
observer's light: no player-light scale, no HUD mode, a shadow only on a spot.

**xrRazom: the avatar's body is the sender's own visual.** `ApplySkinModel` returns at once for a
player avatar (`xrr_is_player_dummy`). `CXrrPeerAvatar::apply_equipped` (`player/xrr_peer_avatar.cpp`)
sets the visual named in `PLAYER_EQUIPPED` with `ChangeVisual`. On the host the avatar still carries
a real outfit item; only the model switch is skipped.

**Vanilla: a visual change drops every bone callback.** A bone callback
(`CBoneInstance::set_callback(bctCustom, cb, param)`) lives on the `IKinematics` instance. `ChangeVisual`
calls `CObject::cNameVisual_set` (`xr_object.cpp`), which builds a new model with
`Render->model_Create`. The new model has no callbacks, and nothing reports their loss. Live creatures
do change visual: a bloodsucker swaps to and from its predator model (`bloodsucker.cpp`), and Lua's
`set_visual_name` reaches `CAI_Stalker::ChangeVisual`. So an install must be idempotent (check
`callback() == cb` first) and retried from a per-update site, with no cache in front of that check.

**Vanilla: a world-type script attachment draws with its owner.** `CGameObject::RenderAttachments` draws
`eSA_World` (the default type) from the owner's `renderable_Render`. So on the local actor in first person it shows
only in the body's shadow, or directly with `show_actor_body` 1 or 2, and not even in the shadow when the legs
model is drawn (`g_legs 1`) or `AllowActorShadow` is false (a lit `CFlashlight`). `eSA_HUD`
(`attachable_hud_item::render`, `player_hud.cpp`) and `eSA_CamAttached` (`CActor::RenderCamAttached`) are the
types drawn in first person. xrRazom's hand props (`xrr_attach_prop`, `player/xrr_prop.h`) are script
attachments, parented to their bone with `script_attachment::SetParentBone`, not a bone callback
(`player/xrr_avatar_prop.cpp`).

**xrRazom: a gesturing actor's held item is not drawn.** While `CActor::m_xrr_gesture_playing` is set (a
full-body gesture or a torso overlay), `CHudItem::renderable_Render` skips the owner's in-hand world
model unless it is a strapped weapon. Render only: the item stays in the hand.

**Vanilla (MT engine): a Lua shader swap is not deferred past the draw.** Draw-list items hold a raw
`ShaderElement*` from capture to draw (`R_dsgraph::DSGraphItem::pSE`, `Layers/xrRender/r__dsgraph_types.h`).
`CModelPool::Delete` defers a model while `g_bRendering`, and the pool's own shader reset in
`CModelPool::DeleteInternal` sits behind that (unordered) test. Lua `set_shader` / `reset_shader`, on a game
object or a script attachment, reach `dxRender_Visual::SetShaderTexture` / `ResetShaderTexture`, which
replace the shader at once, mid-render included: upstream row U31 in
[known_defects.md](../mt/upstream/known_defects.md).

## First-person camera and HUD

**Vanilla: camera effectors are added on the next update, and relative ones run newest first.**
`CCameraManager::AddCamEffector` only queues; `UpdateDeffered` (`xrEngine/CameraManager.cpp`)
removes any live effector of the same type, then `push_front`s a relative effector and `push_back`s
an absolute one. Three traps follow:
- `GetCamEffector(type)` searches the live list only, so it misses an effector added this frame;
- `~CCameraManager` frees the live list only, so an effector still queued when the actor goes is
  leaked, destructor not run;
- a released effector is `xr_delete`d (`OnEffectorReleased`), so never keep a pointer to one.

So share an effector's state through module statics that its destructor clears, never through a
lookup, and clear them yourself when the actor is recreated. The rescue zoom does both
(`CXrrRescueZoom`, `xrr_wounded_view_forget`, `sync/xrr_wounded_view.cpp`).

**Vanilla: `m_FPCam` is First Person Death's camera.** `CActor::initFPCam` creates one
`CFPCamEffector`, which `CActor::Die` reuses for the death view. Lua's
`level.set_cam_custom_position_direction` writes the same object, and `remove_cam_custom_position_direction`
deletes it from the live list. Set and removed before the next `UpdateDeffered`, it is still queued, and then
overrides the camera with no owner until another `eCEUser` effector replaces it †. It overwrites the camera's position and axes outright instead of adding to them, and it
also gates HUD drawing (`CActor::OnHUDDraw`).

**Vanilla: the HUD pick follows the rendered camera.** `CHUDManager::OnFrame` builds it with
`PP.CameraPick()` after the effectors ran, so an effector that moves or turns the camera also moves
what `HUD().GetPick()` (the crosshair target) reports.

**Vanilla: the live HUD FOV is rebuilt every frame, except in a vehicle.** `CActor::cam_Update`
(`ActorCameras.cpp`) returns first while `m_holder` is set; otherwise it sets `psHUD_FOV` from the active weapon's and the detector's own `GetHudFov()`. The console `hud_fov`
(`psHUD_FOV_def`) is used only when neither is on the HUD, or as the base of a section with no
`hud_fov` line. Writing `hud_fov` therefore changes the hands with some weapons only, and changes the
user's saved option: `destroyConsole` runs `cfg_save` on shutdown.
**xrRazom:** `xrr_wounded_rescue_hud_fov` overrides the live value at the end of that block during a
rescue hold, and leaves `hud_fov` alone.

**Vanilla: HUD movement bob is global, not per weapon.** `[hud_movement_layers] movement_layer_0..5`
(`defines.ltx`) are read once in `player_hud`'s constructor (`player_hud.cpp`).

**Vanilla: `hud_adjust` is one global switch.** Lua's `hud_adjust.enabled` / `set_value`
(`hud_adj_state`, `hud_adj_value` in `level_script.cpp`) set `g_player_hud->m_adjust_mode` and
`m_adjust_zoom_factor[]`, meant for the HUD editor's weapon. Vanilla `CWeapon::UpdateZoomParams`
read the switch for every weapon it rebuilt, so a weapon rebuilt while a mod held it (3DSS
magnifiers hold it for as long as the weapon is drawn) took the in-hand weapon's scope factor as its
own, until the next rebuild. **Engine fix (unguarded):** `CWeapon::HudAdjustTargetsThis` limits the
override in `UpdateZoomParams`, `UpdateUIScope` and `Load` to the weapon `g_player_hud` has attached.

**Vanilla: `custom_ui_func` is first-person only.** `CHudItem::Load` reads it, and the HUD paths that
use it are gated by `GetHUDmode` (`HudItem.cpp`). Other players see the item's world model.

**Vanilla: a factor-driven post-process effector pulls its strength every frame.** `AddEffector(...,
GET_KOEFF_FUNC)` (`ActorEffector.cpp`) installs a `CPostprocessAnimatorLerp`, whose `Process`
(`PostprocessAnimator.cpp`) re-reads the factor delegate each frame until stopped. Writing the value the
delegate returns is enough; the poltergeist's detection tint (`get_post_process_factor`) relies on it.

**Vanilla: Lua's key callbacks run before Esc.** `CLevel::IR_OnKeyboardPress` calls
`level_input.on_key_press` (`on_before_key_press`) before it handles `kQUIT`, `kCONSOLE` and
`kPAUSE` (`Level_input.cpp`), so blocking every bind there blocks Esc and the console too. (Not while
an edit box has the keyboard: see [ui.md](ui.md#script-windows).) A lock
placed beside `IsTalking()` in `CActor::IR_OnKeyboardPress`/`Hold` stops only the actor's keys.
