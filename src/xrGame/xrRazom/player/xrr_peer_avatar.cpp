#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_avatar.h"
#include "../core/xrr_engine_bridge.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../ai/xrr_ai_flags.h"
#include "Weapon.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include "WeaponKnife.h"
#include "WeaponBinoculars.h"
#include "Missile.h"
#include "HudItem.h"
#include "actor_anim_defs.h"
#include "../mirror/xrr_mirror_registry.h"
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

void xrr_on_avatar_footstep(CGameObject* avatar, pcstr material, float power)
{
    CActor* actor = smart_cast<CActor*>(avatar);
    if (!actor) return;
    ::luabind::functor<void> funct;
    if (ai().script_engine().functor("_G.xrr_avatar_on_footstep", funct))
        funct(avatar->lua_game_object(), material, power, actor->MovingState());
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
    net_update N;
    N.dwTimeStamp   = ts;
    N.p_pos         = (mask & AI_POS)      ? pos          : Position();
    N.o_model       = (mask & AI_YAW)      ? -body_yaw    : r_model_yaw;
    N.o_torso.yaw   = (mask & AI_AIM)      ? angle_normalize_signed(-torso_yaw) : unaffected_r_torso.yaw;
    N.o_torso.pitch = (mask & AI_AIM)      ? torso_pitch  : unaffected_r_torso.pitch;
    N.o_torso.roll  = (mask & PLAYER_LEAN) ? torso_roll   : unaffected_r_torso.roll;
    N.mstate        = (mask & AI_FLAGS)    ? mstate_bits : mstate_real;
    N.fHealth       = GetfHealth();
    if (have_vel)
    {
        N.p_velocity = vel;
        N.p_accel    = vel;
    }

    // As CActorMP::net_Import's remote branch: g_sv_Orientate and the torso-twist
    // bone callbacks read the peer's aim from these.
    unaffected_r_torso.yaw   = N.o_torso.yaw;
    unaffected_r_torso.pitch = N.o_torso.pitch;
    unaffected_r_torso.roll  = N.o_torso.roll;
    cam_Active()->yaw   = -N.o_torso.yaw;
    cam_Active()->pitch =  N.o_torso.pitch;
    // cam_Active is the look-at camera (cam_Set); g_fireParams reads the eye camera.
    cam_FirstEye()->yaw   = -N.o_torso.yaw;
    cam_FirstEye()->pitch =  N.o_torso.pitch;

    process_packet(N);

    // Vanilla refreshes NET_Last only in PH_B_CrPr, which the PHYS slice arms; the
    // PHYS-less join-seed packet would otherwise leave it stale (legs frozen).
    NET_Last = N;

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
        if (!want_strap && inventory().GetActiveSlot() != u16(active_slot))
            inventory().Activate(active_slot);

        // Direct write: CActor::set_safemode touches g_player_hud and fires
        // local-player Lua callbacks.
        m_bSafemode = (flags & FLAG_SAFE) != 0;

        m_xrr_strapped = want_strap;
        apply_strap_transition(want_strap);

        // Flag-only: OnZoomIn/OnZoomOut carry local-player DOF / NV / g_player_hud
        // side effects. Engine paths may clear it; the per-tick stream re-asserts.
        if (CWeapon* w = smart_cast<CWeapon*>(inventory().ActiveItem()))
            w->xrr_set_zoom_state((flags & FLAG_AIM) != 0);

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
    inherited::UpdateCL();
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

    update_strap_transition();

    if (m_xrr_prop_end_ms && Device.dwTimeGlobal > m_xrr_prop_end_ms)
    {
        m_xrr_prop_end_ms = 0;
        if (auto* mgr = XrrNetManager::get())
            mgr->mirrors().ensure_prop(ID(), nullptr, false);
    }

    // Released unconditionally: nothing else raises m_bAnimTorsoPlayed on an avatar,
    // and a "still our motion?" test strands the latch once anything else (a
    // full-body override, a ladder) writes m_current_torso.
    if (m_xrr_use_end_ms && Device.dwTimeGlobal > m_xrr_use_end_ms)
    {
        m_xrr_use_end_ms = 0;
        m_bAnimTorsoPlayed = FALSE;
        m_xrr_use_motion = MotionID();
    }

    if (m_xrr_full_body_end_ms && Device.dwTimeGlobal > m_xrr_full_body_end_ms)
    {
        m_xrr_full_body_end_ms = 0;
        m_xrr_full_body_motion = MotionID();
    }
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
    Fvector v = mc->GetVelocity();
    const float vm  = v.magnitude();
    const float cap = m_xrr_wire_speed * 1.25f + 0.5f;
    if (vm > cap)
    {
        v.mul(cap / vm);
        mc->SetVelocity(v);
    }
}

void CXrrPeerAvatar::apply_weapon_state(u8 weapon_state, u8 substate)
{
    CWeapon* w = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!w) return;

    // CWeapon narrows OnStateSwitch to protected; CHudItem's is public and
    // dispatches virtually.
    CHudItem* hi = static_cast<CHudItem*>(w);

    // Mid slot-switch, eReload would pin the outgoing weapon and stall the hide.
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot()) return;

    if (weapon_state == CWeapon::eReload)
    {
        const u32 old = w->GetState();

        // Before any OnStateSwitch, matching vanilla's m_sub_state-then-SwitchState order.
        w->SetReloadState(substate);

        if (old != CWeapon::eReload)
        {
            CWeaponMagazined* wm = smart_cast<CWeaponMagazined*>(w);
            if (wm && wm->IsTriStateReload())
            {
                // CWeaponShotgun::OnStateSwitch is an ammo-state machine the avatar
                // weapon can't feed, and fires a local-player no-ammo callback per
                // shell: puppet the raw state with one reload sound instead.
                wm->xrr_play_reload_sound();
                w->SetState(CWeapon::eReload);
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
    else if (w->GetState() == CWeapon::eReload)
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

    CWeapon* w = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!w) return;

    switch (weapon_state)
    {
    case CWeapon::eReload:
    case CWeapon::eIdle:
        apply_weapon_state(weapon_state, substate);
        break;

    case CWeapon::eSwitch:
        // aux = the sender's post-flip GL mode. SwitchMode's idle gate drops the flip
        // on a busy avatar weapon, so fall back to the silent absolute.
        if (auto* glw = smart_cast<CWeaponMagazinedWGrenade*>(w))
        {
            const bool want = (aux != 0);
            if (glw->GetGrenadeLauncherMode() == want) break;
            if (w->GetState() == CWeapon::eIdle && !w->IsPending())
                static_cast<CHudItem*>(w)->OnStateSwitch(CWeapon::eSwitch, w->GetState());
            if (glw->GetGrenadeLauncherMode() != want)
                glw->SetGrenadeLauncherMode(want);
        }
        break;

    case CWeapon::eBore:
        static_cast<CHudItem*>(w)->OnStateSwitch(CWeapon::eBore, w->GetState());
        break;

    case CWeapon::eFire:
    case CWeapon::eFire2:
        // Only the knife relays fire edges; the swing is damage-less here (SendHitAllowed).
        // A running swing is normalized first so switch2_Attacking's pending gate
        // can't swallow a back-to-back stab.
        if (smart_cast<CWeaponKnife*>(w))
        {
            CHudItem* hi = static_cast<CHudItem*>(w);
            const u32 cur = w->GetState();
            if (cur == CWeapon::eFire || cur == CWeapon::eFire2)
                hi->OnStateSwitch(CWeapon::eIdle, cur);
            hi->OnStateSwitch(weapon_state, w->GetState());
        }
        break;
    }
}

void CXrrPeerAvatar::apply_equipped(pcstr visual, pcstr weapon, u8 active_slot, u8 addon_state,
                                    u8 fire_mode, u8 gl_mode, pcstr detector,
                                    pcstr torch_sec, u8 lights, u16 weapon_item_id,
                                    u16 outfit_item_id, u16 helmet_item_id)
{
    // The wire visual is the only source: CCustomOutfit::ApplySkinModel skips avatars.
    if (visual && visual[0] && xr_strcmp(cNameVisual().c_str(), visual) != 0)
        ChangeVisual(visual);

    m_xrr_gear_known     = true;
    m_xrr_want_outfit_id = outfit_item_id;
    m_xrr_want_helmet_id = helmet_item_id;
    reconcile_worn_gear();

    if (auto* mgr = XrrNetManager::get())
        mgr->mirrors().ensure_weapon(ID(), active_slot, weapon ? weapon : "", addon_state,
                                     weapon_item_id);

    if (auto* mgr = XrrNetManager::get())
        mgr->mirrors().ensure_detector(ID(), detector ? detector : "",
                                       (lights & XRR_LIGHT_HAND_LIGHT) != 0);

    note_detector_section(detector);

    if (auto* mgr = XrrNetManager::get())
        mgr->mirrors().ensure_torch(ID(), torch_sec ? torch_sec : "",
                                    (lights & XRR_LIGHT_HEAD_TORCH) != 0);

    // Mid slot-switch this may hit the outgoing weapon; the sender re-ships
    // PLAYER_EQUIPPED on any mode change, so it converges.
    if (CWeaponMagazined* w = smart_cast<CWeaponMagazined*>(inventory().ActiveItem()))
    {
        w->SetFireMode(static_cast<int>(fire_mode));
        if (auto* glw = smart_cast<CWeaponMagazinedWGrenade*>(w))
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

void CXrrPeerAvatar::reconcile_worn_gear()
{
    if (!m_xrr_gear_known) return;
    // Outfit first: slotting it rucks a helmet the outfit does not allow.
    reconcile_worn_slot(OUTFIT_SLOT, m_xrr_want_outfit_id);
    reconcile_worn_slot(HELMET_SLOT, m_xrr_want_helmet_id);
}

void CXrrPeerAvatar::reconcile_worn_slot(u16 slot, u16 want_id)
{
    PIItem current = inventory().ItemFromSlot(slot);
    if ((current ? current->object().ID() : u16(-1)) == want_id) return;

    PIItem wanted = nullptr;
    if (want_id != u16(-1))
    {
        for (PIItem item : inventory().m_all)
        {
            if (item && item->object().ID() == want_id)
            {
                wanted = item;
                break;
            }
        }
        if (!wanted) return;   // not arrived yet — OnItemTake retries when it does
    }

    // A strict Slot() overwrites m_slots without moving the occupant, which would
    // leave it in no container at all.
    if (current)
        inventory().Ruck(current);
    if (wanted)
        inventory().Slot(slot, wanted, /*bNotActivate*/true, /*strict_placement*/true);
}

void CXrrPeerAvatar::note_detector_section(pcstr detector)
{
    xr_string new_sec = detector ? detector : "";
    if (new_sec == m_xrr_detector_sec) return;
    m_xrr_detector_sec = new_sec;

    IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(Visual());
    if (!ka) { m_xrr_device_torso.reset(); return; }

    XrrDeviceTorso::EType t = new_sec.empty() ? XrrDeviceTorso::eNone
                                              : XrrDeviceTorso::classify(new_sec.c_str());
    // Binoculars arrive as a real CWeapon with the native binocular pose.
    if (t == XrrDeviceTorso::eNone || t == XrrDeviceTorso::eBinoculars)
    {
        m_xrr_device_torso.deactivate(ka);
        return;
    }
    m_xrr_device_torso.activate(t, ka);
}

MotionID CXrrPeerAvatar::xrr_device_torso_motion(u32 mstate_rl, u32 moving_idx)
{
    if (!m_xrr_device_torso.is_active()) return MotionID();

    IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(Visual());
    if (!ka) return MotionID();

    // Native actor state mapped onto the selector's stalker-shaped inputs.
    CWeapon*  w  = smart_cast<CWeapon*>(inventory().ActiveItem());
    CMissile* ms = smart_cast<CMissile*>(inventory().ActiveItem());

    using namespace MonsterSpace;
    EBodyState body = (mstate_rl & mcCrouch) ? eBodyStateCrouch : eBodyStateStand;
    EMovementType move =
          (moving_idx == u32(STorsoWpn::eIdle)) ? eMovementTypeStand
        : (moving_idx == u32(STorsoWpn::eWalk)) ? eMovementTypeWalk
                                                : eMovementTypeRun;
    EMentalState mental = ((w || ms) && !m_bSafemode) ? eMentalStateDanger
                                                      : eMentalStateFree;
    const bool zoomed = w && w->IsZoomed();

    u32 anim_slot = 0;   // 0 = empty hands
    if (CHudItem* hi = smart_cast<CHudItem*>(inventory().ActiveItem()))
        anim_slot = hi->animation_slot();

    return m_xrr_device_torso.select(ka, body, move, mental, w, ms, zoomed, anim_slot);
}

bool CXrrPeerAvatar::xrr_torso_pitch_active()
{
    if (!inherited::xrr_torso_pitch_active())
        return false;
    // A slung weapon stays the ActiveItem but isn't aimed.
    CInventoryItem* active = inventory().ActiveItem();
    CWeapon*        w      = smart_cast<CWeapon*>(active);
    if (w && w->strapped_mode())
        return false;
    // Lowered binoculars pose as non-combat (g_SetAnimation's xrr_binoc_lowered gate).
    if (w && !w->IsZoomed() && smart_cast<CWeaponBinoculars*>(w))
        return false;
    return (w || smart_cast<CMissile*>(active)) && !m_bSafemode;
}

void CXrrPeerAvatar::g_WeaponBones(int& L, int& R1, int& R2)
{
    // CActor has no strap branch; this is CObjectHandler::weapon_bones' back-sling
    // mapping (b0/b1 → R1/R2, b2 == b1 → L).
    CWeapon* w = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (w && w->strapped_mode())
    {
        if (IKinematics* K = smart_cast<IKinematics*>(Visual()))
        {
            if (w->ID() != m_xrr_strap_object_id)
            {
                m_xrr_strap_bone0     = K->LL_BoneID(w->strap_bone0());
                m_xrr_strap_bone1     = K->LL_BoneID(w->strap_bone1());
                m_xrr_strap_object_id = w->ID();
            }

            // Unlike stalker rigs, a custom avatar skeleton may lack the strap bones:
            // fall back to the hands rather than parent the weapon to BI_NONE.
            if (m_xrr_strap_bone0 != BI_NONE && m_xrr_strap_bone1 != BI_NONE)
            {
                R1 = m_xrr_strap_bone0;
                R2 = m_xrr_strap_bone1;
                L  = m_xrr_strap_bone1;
                return;
            }
        }
    }

    inherited::g_WeaponBones(L, R1, R2);
}

void CXrrPeerAvatar::g_fireParams(const CHudItem* pHudItem, Fvector& P, Fvector& D)
{
    // CActor's version reads the local player's HUD pick. Every avatar gun shot is an
    // ACTOR_SHOTS replay, so it takes the ray that message carried.
    const CWeapon* gun = smart_cast<const CWeapon*>(pHudItem);
    if (m_xrr_has_shot_ray && gun && !smart_cast<const CWeaponKnife*>(gun))
    {
        P = m_xrr_shot_pos;
        D = m_xrr_shot_dir;
        return;
    }

    // Knife swings ride WPN_STATE_EDGE, not ACTOR_SHOTS: CActor's pre-HUD-pick form,
    // the sender's eye ray rebuilt by cam_Update from the synced camera angles.
    const CCameraBase* eye = cam_FirstEye();
    P = eye->Position();
    D = eye->Direction();
}

// Strapped-weapon holster/draw gesture: animate, then sling, like vanilla
// CObjectActionStrapping. Raw SetState only picks the torso clip; the windows
// approximate the clip lengths.
static const u32 XRR_STRAP_HOLSTER_MS = 700;
static const u32 XRR_STRAP_DRAW_MS    = 600;

void CXrrPeerAvatar::apply_strap_transition(bool want_strapped)
{
    CWeapon* w = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!w)
    {
        m_strap_anim_kind = 0;
        return;
    }

    // Mid slot-switch a gesture would re-pin the outgoing weapon and stall the
    // switch; the next PLAYER_STATE re-evaluates.
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot())
        return;

    // Slinging a non-strappable weapon would THROW3 in weapon_bones.
    if (want_strapped && !w->can_be_strapped())
    {
        if (w->strapped_mode()) w->strapped_mode(false);
        m_strap_anim_kind = 0;
        return;
    }

    const bool is_strapped = w->strapped_mode();

    if (want_strapped && !is_strapped && m_strap_anim_kind != 1)
    {
        w->SetState(CWeapon::eHiding);
        m_strap_anim_kind     = 1;
        m_strap_anim_until_ms = Device.dwTimeGlobal + XRR_STRAP_HOLSTER_MS;
    }
    else if (!want_strapped && (is_strapped || m_strap_anim_kind == 1))
    {
        if (is_strapped)
        {
            w->strapped_mode(false);
            w->SetState(CWeapon::eShowing);
            m_strap_anim_kind     = 2;
            m_strap_anim_until_ms = Device.dwTimeGlobal + XRR_STRAP_DRAW_MS;
        }
        else
        {
            // Holster cancelled before it slung.
            if (w->GetState() == CWeapon::eHiding) w->SetState(CWeapon::eIdle);
            m_strap_anim_kind = 0;
        }
    }
}

void CXrrPeerAvatar::update_strap_transition()
{
    if (m_strap_anim_kind == 0) return;

    CWeapon* w = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!w)
    {
        m_strap_anim_kind = 0;
        return;
    }

    // The engine owns a slot switch's hide/show: release once and stand down.
    // Re-asserting the gesture every tick wedges the switch.
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot())
    {
        if (w->GetState() == CWeapon::eHiding || w->GetState() == CWeapon::eShowing)
            w->SetState(CWeapon::eIdle);
        m_strap_anim_kind = 0;
        return;
    }

    if (Device.dwTimeGlobal >= m_strap_anim_until_ms)
    {
        if (m_strap_anim_kind == 1)
            w->strapped_mode(true);
        w->SetState(CWeapon::eIdle);
        m_strap_anim_kind = 0;
        return;
    }

    // The weapon's UpdateCL may reset a raw state.
    const u32 desired = (m_strap_anim_kind == 1) ? u32(CWeapon::eHiding) : u32(CWeapon::eShowing);
    if (w->GetState() != desired)
        w->SetState(desired);
}

void CXrrPeerAvatar::apply_grenade_throw(pcstr section, u32 host_grenade_id,
                                         const Fvector& origin, const Fvector& velocity)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr) return;

    PendingPeerGrenade e;
    e.section         = section;
    e.pos             = origin;
    e.vel             = velocity;
    e.lvid            = ai_location().level_vertex_id();
    e.gvid            = ai_location().game_vertex_id();
    e.entity_id       = 0;
    e.initiator_id    = ID();
    e.host_grenade_id = host_grenade_id;
    e.deadline_ms     = 0;
    mgr->mirrors().enqueue_grenade(std::move(e));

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

// Humanoid bone partitions: 0 = legs, 1 = torso, 2 = head.
static const u16 XRR_TORSO_PART = 1;

void CXrrPeerAvatar::play_use_anim(pcstr motion, u8 flags, float duration_sec,
                                   pcstr item_section)
{
    auto* mgr = XrrNetManager::get();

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
            m_bAnimTorsoPlayed = FALSE;
            m_xrr_use_end_ms = 0;
            m_xrr_use_motion = MotionID();
            m_xrr_full_body_end_ms = 0;
            m_xrr_full_body_motion = MotionID();
        }
        return;
    }
    m_phased.reset();

    if (flags & 0x08)
    {
        if (mgr && m_xrr_prop_end_ms)
            mgr->mirrors().ensure_prop(ID(), nullptr, false);
        m_xrr_prop_end_ms = 0;
        m_bAnimTorsoPlayed = FALSE;
        m_xrr_use_end_ms = 0;
        m_xrr_use_motion = MotionID();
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

    MotionID m = ka->ID_Cycle_Safe(motion);
    if (!m.valid())
    {
        Msg("![xrRazom][peer-anim] apply '%s' skipped on avatar %u - clip not in its OMF set",
            motion, ID());
        return;
    }

    // Full-skeleton clips need the full-body override, or the legs keep locomoting
    // through them; flag 0x10 asks for exactly that on a full-body-authored clip.
    const bool force_torso = (flags & 0x10) != 0;
    bool full_body = true;
    if (CMotionDef* md = ka->LL_GetMotionDef(m))
        full_body = (md->bone_or_part != XRR_TORSO_PART);
    if (force_torso)
        full_body = false;

    if (full_body)
    {
        // Clear a live torso overlay first: this override writes m_current_torso,
        // which would leave the latch with no owner to clear it.
        m_bAnimTorsoPlayed = FALSE;
        m_xrr_use_end_ms = 0;
        m_xrr_use_motion = MotionID();

        m_xrr_full_body_motion = m;
        m_xrr_full_body_end_ms = Device.dwTimeGlobal + u32(duration_sec * 1000.f) + 200u;
    }
    else
    {
        // xrr_full_body_motion() is consulted before the torso selection, so a
        // stale override would block this overlay.
        m_xrr_full_body_end_ms = 0;
        m_xrr_full_body_motion = MotionID();

        m_bAnimTorsoPlayed    = TRUE;
        m_current_torso       = m;
        m_current_torso_blend = force_torso
            // Explicit speed 1.f: this overload's default 0 multiplies the def
            // speed, freezing the clip on frame 0.
            ? ka->PlayCycle(XRR_TORSO_PART, m, TRUE, AnimTorsoPlayCallBack, this, 0, 1.f)
            : ka->PlayCycle(m, TRUE, AnimTorsoPlayCallBack, this);

        // Padded so a stop-at-end clip's own callback wins.
        m_xrr_use_motion = m;
        m_xrr_use_end_ms = Device.dwTimeGlobal + u32(duration_sec * 1000.f) + 200u;
    }

    if (mgr && item_section && item_section[0])
    {
        mgr->mirrors().ensure_prop(ID(), item_section, true);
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
    // CEntityAlive::Die still runs the death callback, GE_ASSIGN_KILLER and the ragdoll.
    conditions().SetHealth(0.f);
    CEntityAlive::Die(who);
    mstate_wishful &= ~mcAnyMove;
    mstate_real    &= ~mcAnyMove;
}
