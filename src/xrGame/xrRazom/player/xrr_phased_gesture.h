#pragma once
#include "../Include/xrRender/animation_motion.h"

class IKinematicsAnimated;

// PEER_ANIM flag bits of a phased set. The cancel bit 0x08 means EXIT on one.
static const u8 XRR_PEER_ANIM_PHASED  = 0x40;
static const u8 XRR_PEER_ANIM_CONFIRM = 0x80;
static const u8 XRR_PEER_ANIM_EXIT    = 0x08;

enum class XrrGestureEdge : u8 { Enter, Confirm, Exit };

inline u8 xrr_phased_flags(XrrGestureEdge edge)
{
    if (edge == XrrGestureEdge::Confirm) return XRR_PEER_ANIM_PHASED | XRR_PEER_ANIM_CONFIRM;
    if (edge == XrrGestureEdge::Exit)    return XRR_PEER_ANIM_PHASED | XRR_PEER_ANIM_EXIT;
    return XRR_PEER_ANIM_PHASED;
}

// A full-body clip family <base>_in / _idle / _out / _action / _action_out, or one
// clip named <base>, which plays as an OUT. The sender sends only edges; phases hand
// off here, on the clip-end signal, because a handoff that lands after a stop-at-end
// clip ends replays it from frame 0.
class XrrPhasedGesture
{
public:
    bool active() const { return m_phase != eNone; }
    bool plays(pcstr base) const;
    void reset();

    // EXIT during OUT, or a second one during IN, cuts it short; an EXIT or CONFIRM for
    // another base is ignored.
    void on_edge(IKinematicsAnimated* ka, u16 owner_id, pcstr base, u8 flags, u32 mstate);

    // Once per g_SetAnimation, before the legs are chosen: advances the phase and
    // applies the release rules. mstate is the owner's movement word as sent on the
    // wire. Invalid = no override.
    MotionID resolve(IKinematicsAnimated* ka, const MotionID& current_legs, u32 mstate);

private:
    enum EPhase : u8 { eNone, eIn, eIdle, eOut };
    enum EExit  : u8 { eExitNone, eExitOut, eExitAction };

    void start(EPhase phase, const MotionID& motion);
    void start_out(EExit exit, u32 mstate);
    void release(pcstr why);

    MotionID m_in, m_idle, m_out, m_action, m_action_out;
    MotionID m_motion;
    EPhase   m_phase{ eNone };
    EExit    m_pending{ eExitNone };

    // m_current_legs was seen holding this phase's one-shot; its going invalid is the clip end.
    bool m_seen{ false };
    // The ENTER can land while the player still walks in; movement releases only once armed.
    bool m_armed{ false };

    // The MotionIDs belong to this visual; a swap releases the gesture.
    IKinematicsAnimated* m_ka{ nullptr };
    shared_str           m_base;
    u16                  m_owner_id{ u16(-1) };
};
