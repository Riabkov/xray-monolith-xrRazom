#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_engine_bridge.h"
#include "xrr_mirror_apply.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_movement_manager_smart_cover.h"
#include "stalker_animation_manager.h"
#include "sight_manager.h"
#include "Level.h"

// Walk/Run comes from the wire's vtier (apply_stalker_flags), which can lag a stop by a
// tick; this only ever downgrades to Stand, so it cannot add a turn stumble.
static void mirror_stalker_gait_stop(CAI_Stalker* stalker)
{
    if (stalker->NET.size() >= 2
        && stalker->movement().target_movement_type() != MonsterSpace::eMovementTypeStand)
    {
        const CCustomMonster::net_update& cur  = stalker->NET.back();
        const CCustomMonster::net_update& prev = stalker->NET[stalker->NET.size() - 2];
        const u32 dt_ms = (cur.dwTimeStamp > prev.dwTimeStamp)
                          ? cur.dwTimeStamp - prev.dwTimeStamp : 0u;
        const bool stale = Level().timeServer() > cur.dwTimeStamp + 350u;
        const float speed = (dt_ms > 0)
                            ? cur.p_pos.distance_to(prev.p_pos) * 1000.f / float(dt_ms)
                            : 0.f;
        const bool speed_stopped = speed < 0.2f;

        // One stopped sample pair (noise, a turn arc) must persist before Stand: the flip
        // restarts the walk cycle. A stale stream downgrades at once, or the mirror slides.
        static const u32 STOP_DEBOUNCE_MS = 150;
        if (speed_stopped)
        {
            if (stalker->m_xrr_stop_since == 0)
                stalker->m_xrr_stop_since = Device.dwTimeGlobal;
        }
        else
            stalker->m_xrr_stop_since = 0;
        const bool stop_held = stalker->m_xrr_stop_since != 0
            && Device.dwTimeGlobal - stalker->m_xrr_stop_since >= STOP_DEBOUNCE_MS;

        if (stale || stop_held)
        {
            stalker->movement().set_movement_type(MonsterSpace::eMovementTypeStand);
            stalker->m_xrr_stop_since = 0;   // consumed — the next walk starts clean
        }
    }
}

static void mirror_stalker_after_inherited(CAI_Stalker* stalker)
{
    stalker->movement().m_body.current.yaw   = stalker->NET_Last.o_model;
    stalker->movement().m_body.target.yaw    = stalker->NET_Last.o_model;
    stalker->movement().m_head.current.yaw   = stalker->NET_Last.o_torso.yaw;
    stalker->movement().m_head.target.yaw    = stalker->NET_Last.o_torso.yaw;
    stalker->movement().m_head.current.pitch = stalker->NET_Last.o_torso.pitch;
    stalker->movement().m_head.target.pitch  = stalker->NET_Last.o_torso.pitch;

    // The target's position is live on this machine, so the head tracks it every frame
    // between the host's angle samples; an unresolved id keeps the wire angles.
    if (stalker->m_xrr_aim_target_host_id != 0xFFFF)
    {
        if (CObject* target_obj = xrr_resolve_aim_target(stalker->m_xrr_aim_target_host_id))
        {
            Fvector look_pos;
            target_obj->Center(look_pos);
            float yaw = 0.f, pitch = 0.f;
            stalker->sight().SetPointLookAngles(look_pos, yaw, pitch,
                                                stalker->eye_matrix.c,
                                                smart_cast<CGameObject*>(target_obj));
            stalker->movement().m_head.current.yaw   = yaw;
            stalker->movement().m_head.target.yaw    = yaw;
            stalker->movement().m_head.current.pitch = pitch;
            stalker->movement().m_head.target.pitch  = pitch;
        }
    }

    stalker->movement().force_sync_anim_state();

    if (!Device.Paused())
        stalker->animation().update();

    // CCustomMonster::UpdateCL skips its translate_over while a walk/run cycle holds the
    // animation movement controller; without this the mesh drifts off the ODE body.
    stalker->XFORM().translate_over(stalker->NET_Last.p_pos);

    // The only eye_matrix writer, UpdatePositionAnimation, is skipped for
    // mirrors; g_fireParams fires from eye_matrix.
    stalker->eye_pp_s0();

    xrr_mirror_follow_capsule(stalker);
}

void xrr_mirror_stalker_update_cl(CAI_Stalker* stalker, bool after_inherited)
{
    if (after_inherited)
    {
        mirror_stalker_after_inherited(stalker);
        return;
    }

    // CCustomMonster::UpdateCL rotates XFORM from NET_Last only while this is set.
    stalker->m_update_rotation_on_frame = true;
    mirror_stalker_gait_stop(stalker);
}
