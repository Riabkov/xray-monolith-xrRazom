#pragma once
#include "ai_monster_space.h"

class IKinematicsAnimated;
class CWeapon;
class CMissile;
struct MotionID;

struct XrrDeviceTorso
{
    enum EType  { eNone, eDetector, eHandLight, ePDA, eBinoculars };
    enum EPhase { eDrawing, eActive, eHolstering };

    EType  type         = eNone;
    EPhase phase        = eActive;
    u32    phase_end_ms = 0;

    static EType classify(pcstr section);

    bool is_active() const { return type != eNone; }

    void     activate  (EType device_type,IKinematicsAnimated* KA);
    void     deactivate(IKinematicsAnimated* KA);
    void     reset     () { type = eNone; phase = eActive; phase_end_ms = 0; }

    MotionID select(
        IKinematicsAnimated*              KA,
        MonsterSpace::EBodyState          body,
        MonsterSpace::EMovementType       move,
        MonsterSpace::EMentalState        mental,
        const CWeapon*                    weapon,
        const CMissile*                   missile,
        bool                              zoomed,
        u32                               anim_slot);

private:
    bool     is_handheld() const { return type == eDetector || type == eHandLight; }
    pcstr    handheld_token() const { return type == eHandLight ? "torchelo" : "detector"; }
    MotionID handheld_motion    (IKinematicsAnimated* KA, pcstr action) const;
    MotionID resolve_handheld   (IKinematicsAnimated* KA, pcstr action, int variant, u32 anim_slot, bool crouched = false, bool cr_strict = false) const;
    MotionID select_active      (IKinematicsAnimated* KA,
                                 MonsterSpace::EBodyState body, MonsterSpace::EMovementType move,
                                 MonsterSpace::EMentalState mental,
                                 const CWeapon* weapon, const CMissile* missile,
                                 bool zoomed, u32 anim_slot) const;
};
