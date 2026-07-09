#include "stdafx.h"
#include "xrr_peer_avatar.h"
#include "../core/xrr_engine_bridge.h"
#include "../net/xrr_net_rpc.h"          // AiStateMask bits
#include "../net/xrr_net_manager.h"      // mirrors().ensure_weapon
#include "../ai/xrr_ai_flags.h"          // FLAG_SAFE / FLAG_AIM
#include "Weapon.h"                      // xrr_set_zoom_state (avatar zoom pose)
#include "WeaponMagazined.h"             // xrr_play_reload_sound (reload puppet)
#include "WeaponMagazinedWGrenade.h"     // SetGrenadeLauncherMode (GL mode sync)
#include "../mirror/xrr_mirror_registry.h"
#include "ai_object_location.h"          // ai_location() vertex ids (grenade enqueue)
#include "Level.h"
#include "map_manager.h"
#include "xrMessages.h"
#include "actorcondition.h"
#include "Hit.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "../../../xrEngine/CameraBase.h"
#include "../../../xrPhysics/iPHWorld.h"   // physics_world(): CalcNumSteps / StepsNum

BOOL CXrrPeerAvatar::net_Spawn(CSE_Abstract* DC)
{
    // Structural invariant: never THE player. Stripped before CActor::net_Spawn
    // reads the flags — g_actor, Level().SetEntity and the alife graph actor
    // all test M_SPAWN_OBJECT_ASPLAYER.
    DC->s_flags.set(M_SPAWN_OBJECT_ASPLAYER, FALSE);

    if (!inherited::net_Spawn(DC))
        return FALSE;

    // CActor::net_Spawn adds the "you are here" PDA spots for every actor
    // (IsGameTypeSingle is always true here). The avatar is not this client's
    // player — peer map presence is the squad-registry/map-spot channel's job.
    Level().MapManager().RemoveMapLocation("actor_location", ID());
    Level().MapManager().RemoveMapLocation("actor_location_p", ID());

    return TRUE;
}

void CXrrPeerAvatar::cam_Set(EActorCameras /*style*/)
{
    // Whatever the caller asks for (CActor::net_Spawn asks eacFirstEye), the
    // avatar always runs the look-at camera: renderable_Render picks the full
    // third-person body branch only when cam_active != eacFirstEye.
    CCameraBase* old_cam = cam_Active();
    cam_active = eacLookAt;
    old_cam->OnDeactivate();
    cam_Active()->OnActivate(old_cam);
}

// ── Stage 1: PLAYER_STATE → native remote-actor pipeline ────────────────────

void CXrrPeerAvatar::apply_player_state(u16 mask,
                                        const Fvector& pos, float body_yaw,
                                        float torso_yaw, float torso_pitch, float torso_roll,
                                        float health, u32 mstate_bits, u8 flags, u8 active_slot,
                                        bool have_vel, const Fvector& vel,
                                        bool have_phys, const Fquaternion& phys_quat,
                                        const Fvector& phys_lin_vel, u32 lag_ms)
{
    // Monotonic LOCAL timestamp — same policy as the proxy path: the sender's
    // clock never enters the buffers.
    u32 ts = Level().timeServer();
    if (!NET.empty() && ts <= NET.back().dwTimeStamp)
        ts = NET.back().dwTimeStamp + 1;

    // Wire yaw conventions (xrr_player_sync.cpp sender): body_yaw =
    // atan2(Direction().x, .z) and torso_yaw = the camera's raw `yaw` member —
    // both are the NEGATION of the actor-native r_model_yaw / r_torso.yaw
    // (GetWorldYaw() returns -yaw; XFORM is built with rotateY(-r_model_yaw)).
    // The proxy consumed heading-convention angles directly; the native path
    // needs r_* convention. Pitch ships in r_torso convention already
    // (GetWorldPitch() returns +pitch).
    net_update N;
    N.dwTimeStamp   = ts;
    N.p_pos         = (mask & AI_POS)      ? pos          : Position();
    N.o_model       = (mask & AI_YAW)      ? -body_yaw    : r_model_yaw;
    N.o_torso.yaw   = (mask & AI_AIM)      ? -torso_yaw   : unaffected_r_torso.yaw;
    N.o_torso.pitch = (mask & AI_AIM)      ? torso_pitch  : unaffected_r_torso.pitch;
    N.o_torso.roll  = (mask & PLAYER_LEAN) ? torso_roll   : unaffected_r_torso.roll;
    N.mstate        = (mask & AI_FLAGS)    ? mstate_bits : mstate_real;
    N.fHealth       = GetfHealth();
    if (have_vel)
    {
        N.p_velocity = vel;
        N.p_accel    = vel;
    }

    // Mirror CActorMP::net_Import's remote-branch torso block: keep camera +
    // unaffected torso in lockstep so g_sv_Orientate and the torso-twist bone
    // callbacks read the peer's aim.
    unaffected_r_torso.yaw   = N.o_torso.yaw;
    unaffected_r_torso.pitch = N.o_torso.pitch;
    unaffected_r_torso.roll  = N.o_torso.roll;
    cam_Active()->yaw   = -N.o_torso.yaw;
    cam_Active()->pitch =  N.o_torso.pitch;

    process_packet(N);

    // Refresh NET_Last immediately. Vanilla only refreshes it inside the CrPr
    // pass (PH_B_CrPr: NET_Last = NET.back()), which arms exclusively off the
    // PLAYER_PHYS slice — and the sender pairs PHYS with AI_POS, which a
    // STATIONARY actor never ships. Without this, a standing turn streams
    // fresh AI_YAW packets while g_sv_Orientate keeps reading a stale
    // NET_Last.o_model: the torso tracks (written directly above), the LEGS
    // freeze, and the next PHYS slice snaps them by the accumulated angle.
    // N is built with current-value fallbacks for absent fields, so this is
    // exactly what PH_B_CrPr would assign — just at delta cadence.
    NET_Last = N;

    // Immediate mstate so shedule_Update's g_SetAnimation selects the right
    // clips even before the first CrPr pass copies NET_Last.mstate over.
    if (mask & AI_FLAGS)
    {
        mstate_wishful = mstate_real = mstate_bits;

        // Vanilla remote-actor contract (CActor::net_Import_Base:372-385): the
        // active slot rides every state update — THIS drives draw/holster/
        // switch; PLAYER_EQUIPPED's ensure_weapon only guarantees the item
        // exists in the inventory. Wire slot 0 == NO_ACTIVE_SLOT (holstered).
        // Deviation from vanilla MP: Activate() for the holster too (animated
        // hide via CInventory::Update's deactivate handshake) instead of the
        // instant SetActiveSlot pop — cosmetic; the state machine is the same.
        if (inventory().GetActiveSlot() != u16(active_slot))
            inventory().Activate(active_slot);

        // Safemode (weapon lowered, B key) — g_SetAnimation reads m_bSafemode
        // to pick TW->safemode over the ready pose. Direct member write:
        // CActor::set_safemode reaches the global g_player_hud and fires the
        // eOnWeaponLowered/Raised Lua callbacks — local-player-only machinery.
        m_bSafemode = (flags & FLAG_SAFE) != 0;

        // Zoom / ADS (RMB) — g_SetAnimation reads ActiveItem's IsZoomed() to
        // pick TW->zoom (and the zoomed attack pose while firing). Flag-only
        // write: OnZoomIn/OnZoomOut carry screen-DOF / NV-effector /
        // g_player_hud side effects. Engine paths (holster's OnZoomOut) may
        // clear it — the per-tick STATE stream re-asserts. The sender never
        // sets FLAG_AIM together with FLAG_SAFE (safemode wins there).
        if (CWeapon* w = smart_cast<CWeapon*>(inventory().ActiveItem()))
            w->xrr_set_zoom_state((flags & FLAG_AIM) != 0);
    }

    // Owner-authoritative health; clamp above zero — death arrives exclusively
    // on the reliable PLAYER_DIED edge (apply_death), same as the proxy.
    if ((mask & AI_HEALTH) && g_Alive())
        SetfHealth(_max(health, EPS));

    if (have_phys && (mask & AI_POS))
    {
        net_update_A N_A;
        N_A.State.position          = pos;
        // Collapse previous to current on receive (PHYS_STATE_BULK invariant):
        // set_State divides (pos - prev) by fixed_step, so the ~60ms-old wire
        // prev would inflate the tangent and sink the body into terrain.
        N_A.State.previous_position = pos;
        N_A.State.linear_vel        = phys_lin_vel;
        N_A.State.angular_vel.set(0.f, 0.f, 0.f);
        N_A.State.force.set(0.f, 0.f, 0.f);
        N_A.State.torque.set(0.f, 0.f, 0.f);
        N_A.State.quaternion          = phys_quat;
        N_A.State.previous_quaternion = phys_quat;
        N_A.State.enabled             = true;
        // NET_A push + m_bInterpolate + Objects4CrPr registration — from here
        // PH_B/I/A_CrPr and make_Interpolation drive position natively.
        postprocess_packet(N_A);

        // The missing link postprocess_packet does NOT provide: in vanilla MP
        // the M_CL_UPDATE handler (Level_network_messages.cpp) calls
        // SetNumCrSteps — the ONLY setter of m_bNeed_CrPr. Without it,
        // CLevel::OnFrame never runs make_NetCorrectionPrediction, PH_B/I/A_CrPr
        // never fire, and NET_Last / m_bInInterpolation starve (frozen body).
        // Same arming CRemotePhysSync::on_net_physic does for the proxy,
        // including the floor of 1 on sub-ms LAN (one ODE step lets the ground
        // contact clamp Y velocity before m_RecalculatedState capture).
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
        // Phys-less packet (join-seed full state ships AI_POS without
        // PLAYER_PHYS): the spline path only runs when CrPr is fed — hard-place.
        character_physics_support()->movement()->SetPosition(pos);
        Position().set(pos);
    }
}

void CXrrPeerAvatar::UpdateCL()
{
    inherited::UpdateCL();
    // Sample the interpolation spline per render frame — shedule_Update alone
    // runs it at scheduler cadence, which reads as stepped motion.
    make_Interpolation();
}

void CXrrPeerAvatar::apply_weapon_state(u8 weapon_state, u8 substate)
{
    CWeapon* w = smart_cast<CWeapon*>(inventory().ActiveItem());
    if (!w) return;

    // Don't raw-SetState the active item while a slot switch is in flight —
    // eReload would pin the outgoing weapon and stall the hide (same wedge
    // the proxy guards against).
    if (inventory().GetActiveSlot() != inventory().GetNextActiveSlot()) return;

    if (weapon_state == CWeapon::eReload)
    {
        // Begin edge only (substate deltas re-enter here): one reload sound
        // per reload, positional at the weapon (GetHUDmode false → 3D).
        if (w->GetState() != CWeapon::eReload)
            if (auto* wm = smart_cast<CWeaponMagazined*>(w))
                wm->xrr_play_reload_sound();
        w->SetState(CWeapon::eReload);
        w->SetReloadState(substate);
    }
    else if (w->GetState() == CWeapon::eReload)
    {
        // Sender left the reload (delta ships the state change) — release the
        // puppet. Only from eReload: an ACTOR_SHOTS replay may already own
        // eFire this tick.
        w->SetState(CWeapon::eIdle);
    }
}

void CXrrPeerAvatar::apply_equipped(pcstr visual, pcstr weapon, u8 active_slot, u8 addon_state,
                                    u8 fire_mode, u8 gl_mode)
{
    // Visual: full-body swap — the vanilla remote-player way (xrMPE's
    // ApplySkinModel is the same call; it re-kicks g_SetAnimation internally).
    if (visual && visual[0] && xr_strcmp(cNameVisual().c_str(), visual) != 0)
        ChangeVisual(visual);

    // Weapon: the class-agnostic mirror weapon channel spawns or re-activates
    // the item in this avatar's inventory and applies the addon state.
    if (auto* mgr = XrrNetManager::get())
        mgr->mirrors().ensure_weapon(ID(), active_slot, weapon ? weapon : "", addon_state);

    // Fire mode + underbarrel GL mode on the active weapon (proxy parity).
    // Mid slot-switch the ActiveItem may still be the outgoing weapon — the
    // sender re-ships PLAYER_EQUIPPED on any mode change, so this converges.
    // GL mode is what makes the ACTOR_SHOTS replay's Action(kWPN_FIRE) resolve
    // to a real local LaunchGrenade instead of the rifle barrel
    // (PerformSwitchGL also attaches the underbarrel rocket).
    if (CWeaponMagazined* w = smart_cast<CWeaponMagazined*>(inventory().ActiveItem()))
    {
        w->SetFireMode(static_cast<int>(fire_mode));
        if (auto* glw = smart_cast<CWeaponMagazinedWGrenade*>(w))
            glw->SetGrenadeLauncherMode(gl_mode != 0);
    }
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
}

void CXrrPeerAvatar::Hit(SHit* pHDS)
{
    // Same relay pair as CProxyStalker::Hit, then swallow — no inherited call.
    xrr_relay_npc_hit_to_peer(ID(), *pHDS);
    xrr_send_peer_actor_hit(ID(), *pHDS);
}

void CXrrPeerAvatar::apply_death()
{
    if (!g_Alive()) return;
    Die(this);
}

void CXrrPeerAvatar::Die(CObject* who)
{
    // Skip CActorMP::Die → CActor::Die: that path is written for THE player
    // (death camera, HideShownDialogs, start_tutorial("game_over") — all under
    // IsGameTypeSingle, which is always true here). CEntityAlive::Die still
    // runs the shared chain: death callback, GE_ASSIGN_KILLER, and the ragdoll
    // via character_physics_support()->in_Die().
    conditions().SetHealth(0.f);
    CEntityAlive::Die(who);
    mstate_wishful &= ~mcAnyMove;
    mstate_real    &= ~mcAnyMove;
}
