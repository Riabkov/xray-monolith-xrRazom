#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_avatar.h"
#include "../core/xrr_engine_bridge.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_rpc_npc_hit.h"
#include "../ai/xrr_ai_flags.h"
#include "Weapon.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include "WeaponKnife.h"
#include "WeaponBinoculars.h"
#include "Missile.h"
#include "Torch.h"
#include "HudItem.h"
#include "actor_anim_defs.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../sync/xrr_disguise_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_voice.h"
#include "xrr_player_sync.h"
#include "../Include/xrRender/Kinematics.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "ai_object_location.h"
#include "Level.h"
#include "map_manager.h"
#include "xrMessages.h"
#include "actorcondition.h"
#include "Hit.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "holder_custom.h"
#include "Car.h"
#include "ai_space.h"
#include "script_engine.h"
#include "script_game_object.h"
#include "../../../xrEngine/CameraBase.h"
#include "../../../xrPhysics/iPHWorld.h"
#include "../../../xrPhysics/PhysicsCommon.h"

extern float g_cl_lvInterp;

BOOL CXrrPeerAvatar::net_Spawn(CSE_Abstract* DC)
{
    // Stripped before CActor::net_Spawn reads it: g_actor, Level().SetEntity and
    // the alife graph actor all key on this flag.
    DC->s_flags.set(M_SPAWN_OBJECT_ASPLAYER, FALSE);

    if (!inherited::net_Spawn(DC))
        return FALSE;

    // CActor::net_Spawn adds the local player's PDA spots to every actor.
    Level().MapManager().RemoveMapLocation("actor_location", ID());
    Level().MapManager().RemoveMapLocation("actor_location_p", ID());

    // The remote branch animates only after the first PLAYER_STATE; without this
    // kick the avatar shows the bind pose until then.
    g_SetAnimation(mstate_real);

    // Set here, not in the script binding: CGameObject::net_Spawn's reinit() clears
    // callbacks after the binding runs, and a Lua binder would cost a Lua update a frame.
    ::luabind::functor<void> fired;
    if (ai().script_engine().functor("xrr_callbacks.xrr_avatar_on_weapon_fired", fired))
        callback(GameObject::eOnWeaponFired).set(fired);

    return TRUE;
}

void CXrrPeerAvatar::cam_Set(EActorCameras /*style*/)
{
    // renderable_Render draws the full third-person body only when
    // cam_active != eacFirstEye, which CActorMP otherwise pins.
    CCameraBase* old_cam = cam_Active();
    cam_active = eacLookAt;
    old_cam->OnDeactivate();
    cam_Active()->OnActivate(old_cam);
}

// avatar_on_*: actor_on_* for a remote player's body; the originals stay local-player-only.

// Wider than any network reorder; a jump further back is the sender restarting its count.
static constexpr s16 XRR_STATE_SEQ_REORDER_WINDOW = 64;

// Strapped-weapon holster/draw gesture: animate, then sling, like vanilla
// CObjectActionStrapping. Raw SetState only picks the torso clip; the windows
// approximate the clip lengths.
static const u32 XRR_STRAP_HOLSTER_MS = 700;
static const u32 XRR_STRAP_DRAW_MS    = 600;

// Humanoid bone partitions: 0 = legs, 1 = torso, 2 = head.
static const u16 XRR_TORSO_PART = 1;
static const u16 XRR_HEAD_PART  = 2;

void xrr_on_avatar_footstep(CGameObject* avatar, pcstr material, float power)
{
    CActor* actor = smart_cast<CActor*>(avatar);
    if (!actor) return;
    ::luabind::functor<void> funct;
    if (ai().script_engine().functor("_G.xrr_avatar_on_footstep", funct))
        funct(avatar->lua_game_object(), material, power, actor->MovingState());
}

bool xrr_avatar_weapon_in_hands(const CActor* avatar)
{
    const auto* peer_avatar = smart_cast<const CXrrPeerAvatar*>(avatar);
    return peer_avatar && !peer_avatar->xrr_weapon_strapped() &&
           smart_cast<const CWeapon*>(peer_avatar->inventory().ActiveItem());
}

static void raise_avatar_jump(CXrrPeerAvatar* avatar)
{
    ::luabind::functor<void> funct;
    if (ai().script_engine().functor("_G.xrr_avatar_on_jump", funct))
        funct(avatar->lua_game_object());
}

static void raise_avatar_land(CXrrPeerAvatar* avatar, float speed)
{
    ::luabind::functor<void> funct;
    if (ai().script_engine().functor("_G.xrr_avatar_on_land", funct))
        funct(avatar->lua_game_object(), speed);
}

bool CXrrPeerAvatar::accept_state_seq(u16 seq)
{
    const s16 ahead = static_cast<s16>(static_cast<u16>(seq - m_xrr_state_seq));
    if (m_xrr_state_seq_known && ahead <= 0 && ahead >= -XRR_STATE_SEQ_REORDER_WINDOW)
        return false;
    m_xrr_state_seq       = seq;
    m_xrr_state_seq_known = true;
    return true;
}

void CXrrPeerAvatar::apply_player_state(u16 mask,
                                        const Fvector& pos, float body_yaw,
                                        float torso_yaw, float torso_pitch, float torso_roll,
                                        float health, u32 mstate_bits, u8 flags, u8 active_slot,
                                        bool have_vel, const Fvector& vel,
                                        bool have_phys, const Fquaternion& phys_quat,
                                        const Fvector& phys_lin_vel, u32 lag_ms)
{
    // Local clock only: the sender's never enters the buffers.
    u32 ts = Level().timeServer();
    if (!NET.empty() && ts <= NET.back().dwTimeStamp)
        ts = NET.back().dwTimeStamp + 1;

    // Wire yaws are the negation of r_model_yaw / r_torso.yaw; pitch is not. torso_yaw
    // is the sender's never-wrapping camera accumulator and angle_lerp corrects only
    // one 2*PI wrap, so it is normalized into IStart's bounded domain.
    net_update update;
    update.dwTimeStamp   = ts;
    update.p_pos         = (mask & AI_POS)      ? pos          : Position();
    update.o_model       = (mask & AI_YAW)      ? -body_yaw    : r_model_yaw;
    update.o_torso.yaw   = (mask & AI_AIM)      ? angle_normalize_signed(-torso_yaw) : unaffected_r_torso.yaw;
    update.o_torso.pitch = (mask & AI_AIM)      ? torso_pitch  : unaffected_r_torso.pitch;
    update.o_torso.roll  = (mask & PLAYER_LEAN) ? torso_roll   : unaffected_r_torso.roll;
    update.mstate        = (mask & AI_FLAGS)    ? mstate_bits : mstate_real;
    update.fHealth       = GetfHealth();
    if (have_vel)
    {
        update.p_velocity = vel;
        update.p_accel    = vel;
    }

    // As CActorMP::net_Import's remote branch: g_sv_Orientate and the torso-twist
    // bone callbacks read the peer's aim from these.
    unaffected_r_torso.yaw   = update.o_torso.yaw;
    unaffected_r_torso.pitch = update.o_torso.pitch;
    unaffected_r_torso.roll  = update.o_torso.roll;
    cam_Active()->yaw   = -update.o_torso.yaw;
    cam_Active()->pitch =  update.o_torso.pitch;
    // cam_Active is the look-at camera (cam_Set); g_fireParams reads the eye camera.
    cam_FirstEye()->yaw   = -update.o_torso.yaw;
    cam_FirstEye()->pitch =  update.o_torso.pitch;

    process_packet(update);

    // Vanilla refreshes NET_Last only in PH_B_CrPr, which the PHYS slice arms; the
    // PHYS-less join-seed packet would otherwise leave it stale (legs frozen).
    NET_Last = update;

    if (mask & AI_FLAGS)
    {
        mstate_wishful = mstate_real = mstate_bits;

        // Sender-side ground contact clears mcJump|mcFall at once; mcLanding lasts
        // 0.1 s, too short for the stream to sample.
        const u32 airborne     = mcJump | mcFall;
        const u32 prev_mstate  = m_xrr_wire_mstate;
        m_xrr_wire_mstate      = mstate_bits;
        const bool jumped      = (mstate_bits & mcJump) && !(prev_mstate & mcJump);
        const bool landed      = (prev_mstate & airborne) && !(mstate_bits & airborne);

        const bool want_strap = (flags & FLAG_STRAPPED) != 0;

        // The active slot drives draw/holster, as in vanilla remote actors; 0 = NO_ACTIVE_SLOT.
        // Strapped also sends NO_ACTIVE_SLOT, but the weapon must stay active to sling on the back.
        // As for NPC mirrors: a pending PLAYER_EQUIPPED arm owns the slot until it lands.
        if (!want_strap && active_slot != inventory().GetActiveSlot()
            && active_slot != inventory().GetNextActiveSlot())
            if (auto* mgr = XrrNetManager::get())
                mgr->mirrors().reconcile_drawn_weapon(ID(), active_slot);

        // Direct write: CActor::set_safemode touches g_player_hud and fires
        // local-player Lua callbacks.
        m_bSafemode = (flags & FLAG_SAFE) != 0;

        m_xrr_strapped = want_strap;
        apply_strap_transition(want_strap);

        // Flag-only: OnZoomIn/OnZoomOut carry local-player DOF / NV / g_player_hud
        // side effects. Engine paths may clear it; the per-tick stream re-asserts.
        if (CWeapon* weapon = smart_cast<CWeapon*>(inventory().ActiveItem()))
            weapon->xrr_set_zoom_state((flags & FLAG_AIM) != 0);

        // Landing speed is not on the wire; m_xrr_wire_speed still holds the
        // previous packet's body speed here, i.e. the last airborne one.
        if (jumped)
            raise_avatar_jump(this);
        if (landed)
            raise_avatar_land(this, m_xrr_wire_speed);
    }

    // Death arrives only on the reliable PLAYER_DIED edge (apply_death).
    if ((mask & AI_HEALTH) && g_Alive())
        SetfHealth(_max(health, EPS));

    // Seated, the car glues the body to its seat and the character is destroyed. Seated
    // only on the sender, the seat would hard-place the live body inside the hull.
    if (Holder() || (mstate_bits & XRR_MSTATE_SEATED))
        return;

    if (have_phys && (mask & AI_POS))
    {
        net_update_A N_A;
        N_A.State.position          = pos;
        // set_State divides (pos - prev) by fixed_step: a stale wire prev would
        // inflate the tangent and sink the body into terrain.
        N_A.State.previous_position = pos;
        N_A.State.linear_vel        = phys_lin_vel;
        N_A.State.angular_vel.set(0.f, 0.f, 0.f);
        N_A.State.force.set(0.f, 0.f, 0.f);
        N_A.State.torque.set(0.f, 0.f, 0.f);
        N_A.State.quaternion          = phys_quat;
        N_A.State.previous_quaternion = phys_quat;
        N_A.State.enabled             = true;
        m_xrr_wire_speed = phys_lin_vel.magnitude();
        postprocess_packet(N_A);

        // Vanilla's M_CL_UPDATE handler does this: UpdateDeltaUpd is the only writer
        // of lvInterpSteps, and without it every network correction is a near-snap.
        Level().UpdateDeltaUpd(Level().timeServer());
        // Adaptive mode (net_cl_interpolation 0) measures one process-wide update
        // spacing, which interleaved avatars halve; pin the default fixed window.
        if (g_cl_lvInterp == 0.f)
            Level().SetInterpolationSteps(u32(iCeil(0.1f / fixed_step)));
        {
            static u32 s_logged_steps = u32(-1);
            const u32 steps = Level().GetInterpolationSteps();
            if (steps != s_logged_steps)
            {
                s_logged_steps = steps;
                Msg("[xrRazom][avatar-interp] lvInterpSteps=%u (fixed_step=%.0f ms, blend window ~%u ms)",
                    steps, fixed_step * 1000.f, u32((steps + 1) * fixed_step * 1000.f));
            }
        }

        // Also from M_CL_UPDATE: SetNumCrSteps is the only setter of m_bNeed_CrPr, so
        // without it CrPr never runs and the body freezes. At least one step, so the
        // ground-contact Y clamp runs before m_RecalculatedState is captured.
        u32 num_steps = physics_world()->CalcNumSteps(lag_ms);
        if (num_steps < 1) num_steps = 1;
        Level().SetNumCrSteps(num_steps);
        CrPr_SetActivated(false);
        if (physics_world()->StepsNum() >= num_steps)
            CrPr_SetActivationStep(u32(physics_world()->StepsNum()) - num_steps);
        else
            CrPr_SetActivationStep(0);
        // Also from M_CL_UPDATE: the pass rewinds by the largest count asked, and only this
        // list activates an actor that asked for fewer on its own step inside the pass.
        Level().AddActor_To_Actors4CrPr(this);
    }
    else if (mask & AI_POS)
    {
        // Join-seed packets carry no PLAYER_PHYS, and the spline runs only when
        // CrPr is fed: hard-place.
        character_physics_support()->movement()->SetPosition(pos);
        Position().set(pos);
    }
}

void CXrrPeerAvatar::UpdateCL()
{
    PROF_EVENT("xrr::avatar");
    inherited::UpdateCL();

    // Seated, the car glues XFORM to the seat: a driver in inherited::UpdateCL, a passenger in
    // the car's own visual update.
    if (!Holder())
    {
        // shedule_Update alone samples the spline at scheduler cadence: stepped motion.
        make_Interpolation();

        // PH_B_CrPr captures IStart from Position(), which vanilla refreshes only at
        // scheduler cadence; a stale one inflates make_Interpolation's velocity enough
        // to break props on contact.
        if (g_Alive())
        {
            Fvector body_pos;
            character_physics_support()->movement()->GetPosition(body_pos);
            Position().set(body_pos);
        }
    }

    update_strap_transition();
    update_worn_light();

    if (m_xrr_prop_end_ms && Device.dwTimeGlobal > m_xrr_prop_end_ms)
    {
        m_xrr_prop_end_ms = 0;
        ensure_prop(nullptr);
    }

    if (m_xrr_full_body_end_ms && Device.dwTimeGlobal > m_xrr_full_body_end_ms)
    {
        m_xrr_full_body_end_ms = 0;
        m_xrr_full_body_motion = MotionID();
    }

    if (!m_xrr_netid)
        if (XrrNetManager* mgr = XrrNetManager::get())
            m_xrr_netid = mgr->dummies().peer_netid(ID());

    // Seated, g_SetAnimation does not run, so the head is driven here. The passenger seat clip
    // covers every part, so a seat edge leaves m_current_head naming what the head no longer plays.
    if ((Holder() != nullptr) != m_xrr_was_seated)
    {
        m_xrr_was_seated = !m_xrr_was_seated;
        m_current_head.invalidate();
    }
    if (Holder())
    {
        CCar* car = Holder()->cast_car();
        const MotionID passenger_idle = car && car->SeatOf(this) > 0 ? m_vehicle_anims->passenger_idle : MotionID();
        const MotionID head = xrr_voice_talk_state(m_xrr_netid) != XRR_VTALK_NONE ? m_xrr_head_talk
                            : passenger_idle.valid()                              ? passenger_idle
                                                                                  : m_xrr_head_idle;
        if (head.valid() && head != m_current_head)
        {
            IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(Visual());
            if (head == passenger_idle)
                ka->PlayCycle(XRR_HEAD_PART, head, TRUE, 0, 0, 0, 1.f);
            else
                ka->PlayCycle(head);
            m_current_head = head;
        }
    }
}

void CXrrPeerAvatar::OnChangeVisual()
{
    inherited::OnChangeVisual();
    IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(Visual());
    if (!ka) return;
    m_xrr_head_talk = ka->ID_Cycle_Safe("head_talk_0");
    m_xrr_head_idle = ka->ID_Cycle_Safe("head_idle_0");
    static bool s_missing_logged = false;
    if (!m_xrr_head_talk.valid() && !s_missing_logged)
    {
        s_missing_logged = true;
        Msg("![xrRazom][voice] avatar visual '%s' has no head_talk_0: no mouth movement",
            cNameVisual().c_str());
    }
}

MotionID CXrrPeerAvatar::xrr_head_motion()
{
    if (xrr_voice_talk_state(m_xrr_netid) != XRR_VTALK_NONE)
        return m_xrr_head_talk;
    // The climb state has no head idle, so a stopped mouth would keep looping the talk clip.
    return m_xrr_head_talk.valid() && m_current_head == m_xrr_head_talk ? m_xrr_head_idle : MotionID();
}

void CXrrPeerAvatar::net_Destroy()
{
    if (m_holder)
    {
        // A non-driver must not clear the driver seat; its passenger seat may already be gone.
        CCar* car = m_holder->cast_car();
        if (car && car->SeatOf(this) != 0) car->detach_Passenger(this);
        else                               m_holder->detach_Actor();
        m_holder = nullptr;
    }
    m_xrr_worn_light.destroy();
    release_held_device(find_inventory_item(m_xrr_device_id));
    inherited::net_Destroy();
}

void CXrrPeerAvatar::leave_seat()
{
    use_HolderEx(nullptr, true);
}

void CXrrPeerAvatar::make_Interpolation()
{
    inherited::make_Interpolation();

    // Only a spline sample writes SetVelocity; the END branch sets a sane one.
    if (!m_bInInterpolation)
        return;

    // Cap at the peer's reported body speed: a catch-up teleport's spline velocity
    // would fracture props on contact.
    CPHMovementControl* mc = character_physics_support()->movement();
    Fvector velocity = mc->GetVelocity();
    const float vm  = velocity.magnitude();
    const float cap = m_xrr_wire_speed * 1.25f + 0.5f;
    if (vm > cap)
    {
        velocity.mul(cap / vm);
        mc->SetVelocity(velocity);
    }
}

void CXrrPeerAvatar::apply_weapon_state(u8 weapon_state, u8 substate)
{
    CWeapon* weapon = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!weapon) return;

    // CWeapon narrows OnStateSwitch to protected; CHudItem's is public and
    // dispatches virtually.
    CHudItem* hi = static_cast<CHudItem*>(weapon);

    // Mid slot-switch, eReload would pin the outgoing weapon and stall the hide.
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot()) return;

    if (weapon_state == CWeapon::eReload)
    {
        const u32 old = weapon->GetState();

        // Before any OnStateSwitch, matching vanilla's m_sub_state-then-SwitchState order.
        weapon->SetReloadState(substate);

        if (old != CWeapon::eReload)
        {
            CWeaponMagazined* wm = smart_cast<CWeaponMagazined*>(weapon);
            if (wm && wm->IsTriStateReload())
            {
                // CWeaponShotgun::OnStateSwitch is an ammo-state machine the avatar
                // weapon can't feed, and fires a local-player no-ammo callback per
                // shell: puppet the raw state with one reload sound instead.
                wm->xrr_play_reload_sound();
                weapon->SetState(CWeapon::eReload);
            }
            else
            {
                // The safemode tail this reaches is ParentIsLocalActor-gated in Weapon.cpp.
                hi->OnStateSwitch(CWeapon::eReload, old);
            }

            // The avatar never runs the owner's ammo economy. Refill here, ahead of the
            // next ACTOR_SHOTS: a launcher's rocket attach is async, so a same-tick
            // refill at fire time is invisible to FireStart.
            if (auto* mgr = XrrNetManager::get())
                mgr->mirrors().refill_weapon(this, /*force=*/true);
        }
    }
    else if (weapon->GetState() == CWeapon::eReload)
    {
        // Through OnStateSwitch so switch2_Idle clears the pending flag. Only from
        // eReload: an ACTOR_SHOTS replay may already own eFire this tick.
        hi->OnStateSwitch(CWeapon::eIdle, CWeapon::eReload);
    }
}

void CXrrPeerAvatar::apply_weapon_edge(u8 weapon_state, u8 substate, u8 aux)
{
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot()) return;

    // Sentinel first: CMissile's eThrowStart/eThrow collide numerically with
    // CWeapon's states. The projectile spawns only from PLAYER_GRENADE_THROW.
    if (substate == XRR_WSE_SUB_MISSILE)
    {
        CMissile* mis = smart_cast<CMissile*>(inventory().ActiveItem());
        if (!mis) return;
        const u32 cur = mis->GetState();
        if (weapon_state == CMissile::eThrowStart)
        {
            if (cur != CMissile::eIdle)
                mis->OnStateSwitch(CMissile::eIdle, cur);
            mis->OnStateSwitch(CMissile::eThrowStart, CMissile::eIdle);
        }
        else if (weapon_state == CMissile::eThrow && cur != CMissile::eThrow)
        {
            mis->OnStateSwitch(CMissile::eThrow, cur);
        }
        return;
    }

    CWeapon* weapon = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!weapon) return;

    switch (weapon_state)
    {
    case CWeapon::eReload:
    case CWeapon::eIdle:
        apply_weapon_state(weapon_state, substate);
        break;

    case CWeapon::eSwitch:
        // aux = the sender's post-flip GL mode. SwitchMode's idle gate drops the flip
        // on a busy avatar weapon, so fall back to the silent absolute.
        if (auto* glw = smart_cast<CWeaponMagazinedWGrenade*>(weapon))
        {
            const bool want = (aux != 0);
            if (glw->GetGrenadeLauncherMode() == want) break;
            if (weapon->GetState() == CWeapon::eIdle && !weapon->IsPending())
                static_cast<CHudItem*>(weapon)->OnStateSwitch(CWeapon::eSwitch, weapon->GetState());
            if (glw->GetGrenadeLauncherMode() != want)
                glw->SetGrenadeLauncherMode(want);
        }
        break;

    case CWeapon::eBore:
        static_cast<CHudItem*>(weapon)->OnStateSwitch(CWeapon::eBore, weapon->GetState());
        break;

    case CWeapon::eFire:
    case CWeapon::eFire2:
        // Only the knife relays fire edges; the swing is damage-less here (SendHitAllowed).
        // A running swing is normalized first so switch2_Attacking's pending gate
        // can't swallow a back-to-back stab.
        if (smart_cast<CWeaponKnife*>(weapon))
        {
            CHudItem* hi = static_cast<CHudItem*>(weapon);
            const u32 cur = weapon->GetState();
            if (cur == CWeapon::eFire || cur == CWeapon::eFire2)
                hi->OnStateSwitch(CWeapon::eIdle, cur);
            hi->OnStateSwitch(weapon_state, weapon->GetState());
        }
        break;
    }
}

// A new skeleton comes up standing, with the spine look callbacks that attach_Vehicle
// removed; an avatar seated before its outfit arrived gets attach_Vehicle's pose back.
void CXrrPeerAvatar::restore_seated_pose()
{
    CCar* car = Holder() ? Holder()->cast_car() : nullptr;
    if (!car || car->IsRemoteControl()) return;

    IKinematics* kinematics = smart_cast<IKinematics*>(Visual());
    kinematics->LL_GetBoneInstance(kinematics->LL_BoneID("bip01_spine")).reset_callback();
    kinematics->LL_GetBoneInstance(kinematics->LL_BoneID("bip01_spine1")).reset_callback();
    kinematics->LL_GetBoneInstance(kinematics->LL_BoneID("bip01_spine2")).reset_callback();
    const bool passenger = car->SeatOf(this) > 0;
    play_seated_idle(passenger);
    m_current_head.invalidate();
    if (!passenger && car->e_state_steer != CCar::idle)
        steer_Vehicle(car->e_state_steer == CCar::right ? 1.f : -1.f);
}

void CXrrPeerAvatar::apply_equipped(pcstr visual, pcstr weapon, u8 active_slot, u8 addon_state,
                                    u8 fire_mode, u8 gl_mode, u16 device_id,
                                    u8 lights, u16 weapon_item_id,
                                    u16 outfit_item_id, u16 helmet_item_id, u16 torch_item_id,
                                    u16 worn_light_id)
{
    // The wire visual is the only source: CCustomOutfit::ApplySkinModel skips avatars.
    if (visual && visual[0] && xr_strcmp(cNameVisual().c_str(), visual) != 0)
    {
        ChangeVisual(visual);
        restore_seated_pose();
    }

    m_xrr_gear_known     = true;
    m_xrr_want_outfit_id = outfit_item_id;
    m_xrr_want_helmet_id = helmet_item_id;
    m_xrr_want_torch_id  = torch_item_id;
    m_xrr_want_torch_lit = (lights & XRR_LIGHT_HEAD_TORCH) != 0;
    m_xrr_want_worn_light_id = worn_light_id;
    m_xrr_want_device_id  = device_id;
    m_xrr_want_device_lit = (lights & XRR_LIGHT_HAND_LIGHT) != 0;
    reconcile_worn_gear();

    if (auto* mgr = XrrNetManager::get())
        mgr->mirrors().ensure_weapon(ID(), active_slot, weapon ? weapon : "", addon_state,
                                     weapon_item_id);

    // Mid slot-switch this may hit the outgoing weapon; the sender re-ships
    // PLAYER_EQUIPPED on any mode change, so it converges.
    if (CWeaponMagazined* active_weapon = smart_cast<CWeaponMagazined*>(inventory().ActiveItem()))
    {
        // SetFireMode would clamp an unstated mode to 0.
        if (fire_mode != XRR_WPN_MODE_UNSTATED)
            active_weapon->SetFireMode(static_cast<int>(fire_mode));
        if (auto* glw = smart_cast<CWeaponMagazinedWGrenade*>(active_weapon))
        {
            // Silent: the join seed, and a backstop for an eSwitch edge dropped on a
            // busy weapon. Live toggles and their sound ride WPN_STATE_EDGE.
            glw->SetGrenadeLauncherMode(gl_mode != 0);
        }
    }
}

void CXrrPeerAvatar::OnItemTake(CInventoryItem* inventory_item)
{
    inherited::OnItemTake(inventory_item);
    reconcile_worn_gear();
}

void CXrrPeerAvatar::OnItemDrop(CInventoryItem* inventory_item, bool just_before_destroy)
{
    if (inventory_item && inventory_item->object().ID() == m_xrr_device_id)
        release_held_device(inventory_item);
    inherited::OnItemDrop(inventory_item, just_before_destroy);
}

bool CXrrPeerAvatar::can_attach(const CInventoryItem* inventory_item) const
{
    if (inventory_item && m_xrr_device_attached && inventory_item->object().ID() == m_xrr_device_id)
        return true;
    return inherited::can_attach(inventory_item);
}

void CXrrPeerAvatar::reconcile_worn_gear()
{
    if (m_xrr_gear_known)
    {
        // Outfit first: slotting it rucks a helmet the outfit does not allow.
        reconcile_worn_slot(OUTFIT_SLOT, m_xrr_want_outfit_id);
        reconcile_worn_slot(HELMET_SLOT, m_xrr_want_helmet_id);
        // Vanilla attaches a torch entering the slot and puts it out leaving it.
        reconcile_worn_slot(TORCH_SLOT, m_xrr_want_torch_id);
    }
    reconcile_worn_light();
    reconcile_held_device();

    CTorch* torch = smart_cast<CTorch*>(inventory().ItemFromSlot(TORCH_SLOT));
    if (!torch) return;
    // A torch spawns, and re-parents, with enabled() false, which skips the detach
    // in CTorch::net_Destroy. Only an attached one: enable(true) also shows it.
    if (!torch->enabled() && attached(torch))
        torch->enable(true);
    // An occupant still waiting on the wanted torch to arrive stays dark.
    const bool lit = m_xrr_gear_known && m_xrr_want_torch_lit
                  && torch->ID() == m_xrr_want_torch_id;
    if (torch->torch_active() != lit)
        torch->Switch(lit);
}

void CXrrPeerAvatar::reconcile_worn_slot(u16 slot, u16 want_id)
{
    PIItem current = inventory().ItemFromSlot(slot);
    if ((current ? current->object().ID() : u16(-1)) == want_id) return;

    PIItem wanted = find_inventory_item(want_id);
    if (want_id != u16(-1) && !wanted) return;   // not arrived yet — OnItemTake retries when it does

    // A strict Slot() overwrites m_slots without moving the occupant, which would
    // leave it in no container at all.
    if (current)
        inventory().Ruck(current);
    if (wanted)
        inventory().Slot(slot, wanted, /*bNotActivate*/true, /*strict_placement*/true);
}

CInventoryItem* CXrrPeerAvatar::find_inventory_item(u16 id)
{
    if (id == u16(-1)) return nullptr;
    for (PIItem item : inventory().m_all)
        if (item && item->object().ID() == id)
            return item;
    return nullptr;
}

void CXrrPeerAvatar::mint_local_bolt(pcstr section)
{
    XrrNetManager* mgr = XrrNetManager::get();
    // Every stalker mints its own bolt in spawn_supplies, so it never rides the
    // join facts. Peer only: on the host the avatar inventory is real.
    if (xrr_section_is_bolt(section) && mgr && !mgr->is_host())
    {
        // The server child list is the duplicate latch: spawn_item parents
        // inline, before the CObject exists for an inventory check.
        if (CSE_Abstract* ase = xrr_server_entity(ID()))
            for (u16 child : ase->children)
                if (CSE_Abstract* child_se = xrr_server_entity(child))
                    if (0 == xr_strcmp(section, child_se->s_name.c_str()))
                        return;

        Level().spawn_item(section, Position(), ai_location().level_vertex_id(), ID());
        Msg("[xrRazom][possess] avatar %u minted a local %s (machine-local prop — "
            "the player's own bolt is never replicated)", ID(), section);
        return;
    }

    Msg("![xrRazom][possess] weapon arm for avatar %u (%s) found no inventory item — "
        "NOT minting one; the avatar's real inventory is the only source", ID(), section);
}

void CXrrPeerAvatar::on_mirror_setup(u64 netid, u8 weap_slot, pcstr weap_sec)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Fresher than the spawn record: when present it supplies the equip.
    if (const DeferredPlayerEquipped* deferred = netid ? mgr->dummies().deferred_equipped(netid) : nullptr)
    {
        const DeferredPlayerEquipped equipped = *deferred;
        mgr->dummies().clear_deferred_equipped(netid);
        apply_equipped(equipped.visual.c_str(), equipped.weapon_sec.c_str(), equipped.active_slot, equipped.addon_state,
                       equipped.fire_mode, equipped.gl_mode, equipped.device_id, equipped.lights,
                       equipped.weapon_item_id, equipped.outfit_item_id, equipped.helmet_item_id, equipped.torch_item_id,
                       equipped.worn_light_id);
    }
    else if (weap_sec && weap_sec[0] && weap_slot > 0)
        mgr->mirrors().ensure_weapon(ID(), weap_slot, weap_sec);

    // DISGUISE_MIRROR usually lands before the avatar exists, so only the
    // netid-keyed copy was set.
    if (netid)
    {
        const xr_string comm = mgr->dummies().community(netid);
        if (!comm.empty())
            xrr_apply_disguise_community(ID(), comm.c_str());
    }
}

void CXrrPeerAvatar::note_detector_section(pcstr detector)
{
    xr_string new_sec = detector ? detector : "";
    if (new_sec == m_xrr_detector_sec) return;
    m_xrr_detector_sec = new_sec;

    IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(Visual());
    if (!ka) { m_xrr_device_torso.reset(); return; }

    XrrDeviceTorso::EType type = new_sec.empty() ? XrrDeviceTorso::eNone
                                              : XrrDeviceTorso::classify(new_sec.c_str());
    // Binoculars arrive as a real CWeapon with the native binocular pose.
    if (type == XrrDeviceTorso::eNone || type == XrrDeviceTorso::eBinoculars)
    {
        m_xrr_device_torso.deactivate(ka);
        return;
    }
    m_xrr_device_torso.activate(type, ka);
}

MotionID CXrrPeerAvatar::xrr_device_torso_motion(u32 mstate_rl, u32 moving_idx)
{
    if (!m_xrr_device_torso.is_active()) return MotionID();

    IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(Visual());
    if (!ka) return MotionID();

    // Native actor state mapped onto the selector's stalker-shaped inputs.
    CWeapon*  weapon  = smart_cast<CWeapon*>(inventory().ActiveItem());
    CMissile* ms = smart_cast<CMissile*>(inventory().ActiveItem());

    using namespace MonsterSpace;
    EBodyState body = (mstate_rl & mcCrouch) ? eBodyStateCrouch : eBodyStateStand;
    EMovementType move =
          (moving_idx == u32(STorsoWpn::eIdle)) ? eMovementTypeStand
        : (moving_idx == u32(STorsoWpn::eWalk)) ? eMovementTypeWalk
                                                : eMovementTypeRun;
    EMentalState mental = ((weapon || ms) && !m_bSafemode) ? eMentalStateDanger
                                                      : eMentalStateFree;
    const bool zoomed = weapon && weapon->IsZoomed();

    u32 anim_slot = 0;   // 0 = empty hands
    if (CHudItem* hi = smart_cast<CHudItem*>(inventory().ActiveItem()))
        anim_slot = hi->animation_slot();

    return m_xrr_device_torso.select(ka, body, move, mental, weapon, ms, zoomed, anim_slot);
}

bool CXrrPeerAvatar::xrr_torso_pitch_active()
{
    if (!inherited::xrr_torso_pitch_active())
        return false;
    // A slung weapon stays the ActiveItem but isn't aimed.
    CInventoryItem* active = inventory().ActiveItem();
    CWeapon*        weapon      = smart_cast<CWeapon*>(active);
    if (weapon && weapon->strapped_mode())
        return false;
    // Lowered binoculars pose as non-combat (g_SetAnimation's xrr_binoc_lowered gate).
    if (weapon && !weapon->IsZoomed() && smart_cast<CWeaponBinoculars*>(weapon))
        return false;
    return (weapon || smart_cast<CMissile*>(active)) && !m_bSafemode;
}

void CXrrPeerAvatar::g_WeaponBones(int& left_bone, int& R1, int& R2)
{
    // CActor has no strap branch; this is CObjectHandler::weapon_bones' back-sling
    // mapping (b0/b1 → R1/R2, b2 == b1 → left_bone).
    CWeapon* weapon = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (weapon && weapon->strapped_mode())
    {
        if (IKinematics* kinematics = smart_cast<IKinematics*>(Visual()))
        {
            if (weapon->ID() != m_xrr_strap_object_id)
            {
                m_xrr_strap_bone0     = kinematics->LL_BoneID(weapon->strap_bone0());
                m_xrr_strap_bone1     = kinematics->LL_BoneID(weapon->strap_bone1());
                m_xrr_strap_object_id = weapon->ID();
            }

            // Unlike stalker rigs, a custom avatar skeleton may lack the strap bones:
            // fall back to the hands rather than parent the weapon to BI_NONE.
            if (m_xrr_strap_bone0 != BI_NONE && m_xrr_strap_bone1 != BI_NONE)
            {
                R1 = m_xrr_strap_bone0;
                R2 = m_xrr_strap_bone1;
                left_bone  = m_xrr_strap_bone1;
                return;
            }
        }
    }

    inherited::g_WeaponBones(left_bone, R1, R2);
}

void CXrrPeerAvatar::g_fireParams(const CHudItem* pHudItem, Fvector& fire_pos, Fvector& fire_dir)
{
    // CActor's version reads the local player's HUD pick. Every avatar gun shot is an
    // ACTOR_SHOTS replay, so it takes the ray that message carried.
    const CWeapon* gun = smart_cast<const CWeapon*>(pHudItem);
    if (m_xrr_has_shot_ray && gun && !smart_cast<const CWeaponKnife*>(gun))
    {
        fire_pos = m_xrr_shot_pos;
        fire_dir = m_xrr_shot_dir;
        return;
    }

    // Knife swings ride WPN_STATE_EDGE, not ACTOR_SHOTS: CActor's pre-HUD-pick form,
    // the sender's eye ray rebuilt by cam_Update from the synced camera angles.
    const CCameraBase* eye = cam_FirstEye();
    fire_pos = eye->Position();
    fire_dir = eye->Direction();
}

void CXrrPeerAvatar::apply_strap_transition(bool want_strapped)
{
    CWeapon* weapon = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!weapon)
    {
        m_strap_anim_kind = 0;
        return;
    }

    // Mid slot-switch a gesture would re-pin the outgoing weapon and stall the
    // switch; the next PLAYER_STATE re-evaluates.
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot())
        return;

    // Slinging a non-strappable weapon would THROW3 in weapon_bones.
    if (want_strapped && !weapon->can_be_strapped())
    {
        if (weapon->strapped_mode()) weapon->strapped_mode(false);
        m_strap_anim_kind = 0;
        return;
    }

    const bool is_strapped = weapon->strapped_mode();

    if (want_strapped && !is_strapped && m_strap_anim_kind != 1)
    {
        weapon->SetState(CWeapon::eHiding);
        m_strap_anim_kind     = 1;
        m_strap_anim_until_ms = Device.dwTimeGlobal + XRR_STRAP_HOLSTER_MS;
    }
    else if (!want_strapped && (is_strapped || m_strap_anim_kind == 1))
    {
        if (is_strapped)
        {
            weapon->strapped_mode(false);
            weapon->SetState(CWeapon::eShowing);
            m_strap_anim_kind     = 2;
            m_strap_anim_until_ms = Device.dwTimeGlobal + XRR_STRAP_DRAW_MS;
        }
        else
        {
            // Holster cancelled before it slung.
            if (weapon->GetState() == CWeapon::eHiding) weapon->SetState(CWeapon::eIdle);
            m_strap_anim_kind = 0;
        }
    }
}

void CXrrPeerAvatar::update_strap_transition()
{
    if (m_strap_anim_kind == 0) return;

    CWeapon* weapon = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!weapon)
    {
        m_strap_anim_kind = 0;
        return;
    }

    // The engine owns a slot switch's hide/show: release once and stand down.
    // Re-asserting the gesture every tick wedges the switch.
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot())
    {
        if (weapon->GetState() == CWeapon::eHiding || weapon->GetState() == CWeapon::eShowing)
            weapon->SetState(CWeapon::eIdle);
        m_strap_anim_kind = 0;
        return;
    }

    if (Device.dwTimeGlobal >= m_strap_anim_until_ms)
    {
        if (m_strap_anim_kind == 1)
            weapon->strapped_mode(true);
        weapon->SetState(CWeapon::eIdle);
        m_strap_anim_kind = 0;
        return;
    }

    // The weapon's UpdateCL may reset a raw state.
    const u32 desired = (m_strap_anim_kind == 1) ? u32(CWeapon::eHiding) : u32(CWeapon::eShowing);
    if (weapon->GetState() != desired)
        weapon->SetState(desired);
}

void CXrrPeerAvatar::apply_grenade_throw(pcstr section, u32 host_grenade_id,
                                         const Fvector& origin, const Fvector& velocity)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    PendingPeerGrenade grenade;
    grenade.section         = section;
    grenade.pos             = origin;
    grenade.vel             = velocity;
    grenade.lvid            = ai_location().level_vertex_id();
    grenade.gvid            = ai_location().game_vertex_id();
    grenade.entity_id       = 0;
    grenade.initiator_id    = ID();
    grenade.host_grenade_id = host_grenade_id;
    mgr->mirrors().enqueue_grenade(std::move(grenade));

    drive_throw_pose(section);
}

void CXrrPeerAvatar::drive_throw_pose(pcstr section)
{
    // The eThrow mark's Throw() early-outs for mirror-registry members, so no
    // second projectile spawns.
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot()) return;

    CMissile* mis = smart_cast<CMissile*>(inventory().ActiveItem());
    if (!mis) return;
    pcstr held_sec = mis->cNameSect().c_str();
    if (!held_sec || !section || 0 != xr_strcmp(held_sec, section)) return;

    const u32 cur = mis->GetState();
    switch (cur)
    {
    case CMissile::eThrow:
    case CMissile::eThrowEnd:
    case CMissile::eShowing:
        // The edge relay already runs this swing; restarting it would chop it.
        return;
    case CMissile::eThrowStart:
    case CMissile::eReady:
        // The eThrow edge hasn't landed yet; the projectile spawns this tick.
        mis->OnStateSwitch(CMissile::eThrow, cur);
        return;
    default:
        // No edge ran (slot-switch guard, or a late missile equip).
        if (cur != CMissile::eIdle)
            mis->OnStateSwitch(CMissile::eIdle, cur);
        mis->OnStateSwitch(CMissile::eThrow, CMissile::eIdle);
    }
}

void CXrrPeerAvatar::play_use_anim(pcstr motion, u8 flags, float duration_sec,
                                   pcstr item_section)
{
    // Ahead of the cancel branch: 0x08 on a phased set is its EXIT edge.
    if (flags & XRR_PEER_ANIM_PHASED)
    {
        Msg("[xrRazom][peer-anim] apply phased '%s' flags=0x%02X on avatar %u", motion,
            (u32)flags, ID());
        m_phased.on_edge(smart_cast<IKinematicsAnimated*>(Visual()), ID(), motion, flags,
                         m_xrr_wire_mstate);
        if (m_phased.active())
        {
            // The phased override writes m_current_torso, which would strand a torso overlay's latch.
            xrr_stop_torso_overlay();
            m_xrr_full_body_end_ms = 0;
            m_xrr_full_body_motion = MotionID();
        }
        return;
    }
    m_phased.reset();

    if (flags & 0x08)
    {
        if (m_xrr_prop_end_ms)
            ensure_prop(nullptr);
        m_xrr_prop_end_ms = 0;
        xrr_stop_torso_overlay();
        m_xrr_full_body_end_ms = 0;
        m_xrr_full_body_motion = MotionID();
        Msg("[xrRazom][peer-anim] apply cancel on avatar %u", ID());
        return;
    }

    if (!motion || !motion[0] || !g_Alive())
    {
        Msg("![xrRazom][peer-anim] apply skipped on avatar %u - %s", ID(),
            (motion && motion[0]) ? "dead" : "empty motion");
        return;
    }

    IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(Visual());
    if (!ka)
    {
        Msg("![xrRazom][peer-anim] apply '%s' skipped on avatar %u - no animated visual",
            motion, ID());
        return;
    }

    MotionID clip = ka->ID_Cycle_Safe(motion);
    if (!clip.valid())
    {
        Msg("![xrRazom][peer-anim] apply '%s' skipped on avatar %u - clip not in its OMF set",
            motion, ID());
        return;
    }

    // Full-skeleton clips need the full-body override, or the legs keep locomoting
    // through them; flag 0x10 asks for exactly that on a full-body-authored clip.
    const bool force_torso = (flags & 0x10) != 0;
    bool full_body = true;
    if (CMotionDef* md = ka->LL_GetMotionDef(clip))
        full_body = (md->bone_or_part != XRR_TORSO_PART);
    if (force_torso)
        full_body = false;

    if (full_body)
    {
        // Clear a live torso overlay first: this override writes m_current_torso,
        // which would leave the latch with no owner to clear it.
        xrr_stop_torso_overlay();

        m_xrr_full_body_motion = clip;
        m_xrr_full_body_end_ms = Device.dwTimeGlobal + u32(duration_sec * 1000.f) + 200u;
    }
    else
    {
        // xrr_full_body_motion() is consulted before the torso selection, so a
        // stale override would block this overlay.
        m_xrr_full_body_end_ms = 0;
        m_xrr_full_body_motion = MotionID();

        xrr_play_torso_overlay(clip, force_torso, duration_sec);
    }

    if (item_section && item_section[0])
    {
        ensure_prop(item_section);
        m_xrr_prop_end_ms = Device.dwTimeGlobal + u32(duration_sec * 1000.f) + 250u;
    }

    Msg("[xrRazom][peer-anim] apply '%s' on avatar %u -> %s dur=%.2f item='%s'",
        motion, ID(), full_body ? "full-body" : "torso", duration_sec,
        item_section ? item_section : "");
}

MotionID CXrrPeerAvatar::xrr_full_body_motion()
{
    if (m_phased.active())
        return m_phased.resolve(smart_cast<IKinematicsAnimated*>(Visual()), m_current_legs,
                                m_xrr_wire_mstate);
    return m_xrr_full_body_end_ms ? m_xrr_full_body_motion : MotionID();
}

void CXrrPeerAvatar::Hit(SHit* pHDS)
{
    xrr_relay_npc_hit_to_peer(ID(), *pHDS);
    xrr_send_peer_actor_hit(ID(), *pHDS);
}

void CXrrPeerAvatar::TransferInfo(shared_str info_id, bool add_info) const
{
    if (const CActor* actor = g_actor)
        actor->TransferInfo(info_id, add_info);
}

bool CXrrPeerAvatar::HasInfo(shared_str info_id) const
{
    const CActor* actor = g_actor;
    return actor && actor->HasInfo(info_id);
}

void CXrrPeerAvatar::apply_death()
{
    if (!g_Alive()) return;
    m_phased.reset();
    Die(this);
}

void CXrrPeerAvatar::Die(CObject* who)
{
    // CActor::Die's vehicle eject is bypassed with the rest of it.
    leave_seat();

    // CEntityAlive::Die still runs the death callback, GE_ASSIGN_KILLER and the ragdoll.
    conditions().SetHealth(0.f);
    CEntityAlive::Die(who);
    // CActor::Die's death cry, replayed here.
    ::Sound->play_at_pos(sndDie[Random.randI(SND_DIE_COUNT)], this, Position());
    m_HeavyBreathSnd.stop();
    m_BloodSnd.stop();
    m_DangerSnd.stop();
    mstate_wishful &= ~mcAnyMove;
    mstate_real    &= ~mcAnyMove;
}
