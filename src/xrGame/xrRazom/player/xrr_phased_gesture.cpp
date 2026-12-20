#include "stdafx.h"
#include "xrr_phased_gesture.h"
#include "../ai/xrr_ai_flags.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "actor_defs.h"

static pcstr phase_name(u8 phase)
{
    static pcstr names[] = { "none", "in", "idle", "out" };
    return names[phase];
}

void XrrPhasedGesture::reset()
{
    m_in.invalidate();
    m_idle.invalidate();
    m_out.invalidate();
    m_action.invalidate();
    m_action_out.invalidate();
    m_motion.invalidate();
    m_phase   = eNone;
    m_pending = eExitNone;
    m_seen    = false;
    m_armed   = false;
    m_ka      = nullptr;
}

bool XrrPhasedGesture::plays(pcstr base) const
{
    return active() && 0 == xr_strcmp(m_base.c_str(), base);
}

void XrrPhasedGesture::start(EPhase phase, const MotionID& motion)
{
    m_phase   = phase;
    m_motion  = motion;
    m_pending = eExitNone;
    m_seen    = false;
    Msg("[xrRazom][peer-anim] phased '%s' on %u -> %s", m_base.c_str(), m_owner_id,
        phase_name(phase));
}

void XrrPhasedGesture::start_out(EExit exit, u32 mstate)
{
    // A player still crouched stays low: no stand-up, only the action if there is one.
    if (mstate & mcCrouch)
    {
        if (exit == eExitAction && m_action.valid())
            start(eOut, m_action);
        else
            release("crouched");
        return;
    }

    const MotionID& motion = (exit == eExitAction && m_action_out.valid()) ? m_action_out : m_out;
    if (motion.valid())
        start(eOut, motion);
    else
        release("no out clip");
}

void XrrPhasedGesture::release(pcstr why)
{
    Msg("[xrRazom][peer-anim] phased '%s' on %u released from %s - %s", m_base.c_str(),
        m_owner_id, phase_name(m_phase), why);
    reset();
}

void XrrPhasedGesture::on_edge(IKinematicsAnimated* ka, u16 owner_id, pcstr base, u8 flags,
                               u32 mstate)
{
    const bool confirm = (flags & XRR_PEER_ANIM_CONFIRM) != 0;
    const bool exit    = (flags & XRR_PEER_ANIM_EXIT) != 0;

    if (!base || !base[0])
        return;

    if (confirm || exit)
    {
        // The edge closes a gesture another one has already replaced.
        if (!plays(base))
            return;
        const EExit want = confirm ? eExitAction : eExitOut;
        if (m_phase == eIdle)
            start_out(want, mstate);
        else if (want == eExitOut && (m_phase == eOut || m_pending == eExitOut))
            release("exit");
        else if (m_phase == eIn && (want == eExitAction || m_pending == eExitNone))
            m_pending = want;
        return;
    }

    // ENTER. In IN it cancels a pending exit, so a close followed by the next open keeps the kneel.
    if (plays(base) && m_phase == eIdle)
        return;
    if (plays(base) && m_phase == eIn)
    {
        m_pending = eExitNone;
        return;
    }

    if (!ka)
        return;

    string256 name;
    xr_sprintf(name, "%s_in", base);
    const MotionID in = ka->ID_Cycle_Safe(name);
    xr_sprintf(name, "%s_idle", base);
    const MotionID idle = ka->ID_Cycle_Safe(name);
    const MotionID single = idle.valid() ? MotionID() : ka->ID_Cycle_Safe(base);
    if (!idle.valid() && !single.valid())
    {
        Msg("![xrRazom][peer-anim] phased '%s' skipped on %u - no idle or single clip in its OMF set",
            base, owner_id);
        reset();
        return;
    }
    xr_sprintf(name, "%s_out", base);
    const MotionID out = ka->ID_Cycle_Safe(name);
    xr_sprintf(name, "%s_action", base);
    const MotionID action = ka->ID_Cycle_Safe(name);
    xr_sprintf(name, "%s_action_out", base);
    const MotionID action_out = ka->ID_Cycle_Safe(name);

    m_in         = in;
    m_idle       = idle;
    m_out        = out;
    m_action     = action;
    m_action_out = action_out;
    m_ka         = ka;
    m_base       = base;
    m_owner_id   = owner_id;
    m_armed      = false;

    // A single clip is nothing but its ending.
    if (single.valid())
        start(eOut, single);
    // The in clip starts standing: a crouched player goes straight to the kneel.
    else if (m_in.valid() && !(mstate & mcCrouch))
        start(eIn, m_in);
    else
        start(eIdle, m_idle);
}

MotionID XrrPhasedGesture::resolve(IKinematicsAnimated* ka, const MotionID& current_legs,
                                   u32 mstate)
{
    if (m_phase == eNone)
        return MotionID();

    if (ka != m_ka)
    {
        release("visual changed");
        return MotionID();
    }

    // M_full is taken ahead of the wounded-crawl seam, so a held kneel would hide the crawl.
    if (mstate & XRR_MSTATE_WOUNDED)
    {
        release("wounded");
        return MotionID();
    }

    // The looped idle wraps without a callback and never ends.
    if (m_phase != eIdle)
    {
        if (current_legs == m_motion)
            m_seen = true;
        else if (m_seen && !current_legs.valid())
        {
            if (m_phase == eOut)
            {
                release("out ended");
                return MotionID();
            }
            m_armed = true;
            if (m_pending != eExitNone)
                start_out(m_pending, mstate);
            else
                start(eIdle, m_idle);
            if (m_phase == eNone)
                return MotionID();
        }
    }

    // The sent word, not an avatar's mstate_real: local validation clears mcAnyMove
    // against a wall.
    if (!(mstate & mcAnyMove))
        m_armed = true;
    else if (m_armed)
    {
        release("moved");
        return MotionID();
    }

    return m_motion;
}
