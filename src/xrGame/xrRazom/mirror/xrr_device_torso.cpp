#include "stdafx.h"
#include "xrr_device_torso.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "weapon.h"
#include "missile.h"
#include "ai_monster_space.h"

using namespace MonsterSpace;

XrrDeviceTorso::EType XrrDeviceTorso::classify(pcstr section)
{
    if (strstr(section, "binoc")) return eBinoculars;
    if (strstr(section, "pda"))   return ePDA;
    // Of the sections that reach this channel, only CFlashlight ones (hand
    // flashlight, glowsticks) carry a light_section; the head torch rides slot 9.
    if (pSettings->line_exist(section, "light_section")) return eHandLight;
    return eDetector;
}

MotionID XrrDeviceTorso::handheld_motion(IKinematicsAnimated* KA, pcstr action) const
{
    char buf[96];
    xr_sprintf(buf, sizeof(buf), "xrr_norm_torso_0_%s_%s_0", handheld_token(), action);
    return KA->ID_Cycle_Safe(buf);
}

MotionID XrrDeviceTorso::resolve_handheld(IKinematicsAnimated* KA, pcstr action, int variant, u32 anim_slot, bool crouched, bool cr_strict) const
{
    char buf[96];
    pcstr token  = handheld_token();
    pcstr prefix = (anim_slot == 1) ? "pistol" : (anim_slot == 5) ? "knife" : "6";
    pcstr cr_num  = (anim_slot == 1) ? "1"      : (anim_slot == 5) ? "5"     : "6";

    if (crouched)
    {
        xr_sprintf(buf, sizeof(buf), "xrr_cr_torso_%s_%s_%s_%d", cr_num, token, action, variant);
        MotionID motion = KA->ID_Cycle_Safe(buf);
        if (motion) return motion;
        // A standing norm_torso pose on a crouched skeleton breaks the rig.
        if (cr_strict) return MotionID();
    }

    xr_sprintf(buf, sizeof(buf), "xrr_norm_torso_%s_%s_%s_%d", prefix, token, action, variant);
    MotionID motion = KA->ID_Cycle_Safe(buf);
    if (motion) return motion;

    xr_sprintf(buf, sizeof(buf), "xrr_norm_torso_0_%s_%s_%d", token, action, variant);
    motion = KA->ID_Cycle_Safe(buf);
    if (motion) return motion;

    if (anim_slot == 1 || anim_slot == 5)
    {
        xr_sprintf(buf, sizeof(buf), "xrr_norm_torso_%s_%s_%s_%d", token, prefix, action, variant);
        motion = KA->ID_Cycle_Safe(buf);
        if (motion) return motion;
    }

    xr_sprintf(buf, sizeof(buf), "xrr_norm_torso_%s_%s_%d", token, action, variant);
    return KA->ID_Cycle_Safe(buf);
}

void XrrDeviceTorso::activate(EType device_type, IKinematicsAnimated* KA)
{
    type = device_type;

    MotionID draw_m;
    if (is_handheld())
        draw_m = handheld_motion(KA, "drawdevice");
    else
        draw_m = KA->ID_Cycle_Safe("norm_torso_pda_draw_0");

    if (draw_m)
    {
        phase        = eDrawing;
        phase_end_ms = Device.dwTimeGlobal + 650;
    }
    else
    {
        phase        = eActive;
        phase_end_ms = 0;
    }
}

void XrrDeviceTorso::deactivate(IKinematicsAnimated* KA)
{
    if (type == eNone)
        return;

    MotionID holster_m;
    if (is_handheld())
        holster_m = handheld_motion(KA, "holsterdevice");
    else
        holster_m = KA->ID_Cycle_Safe("norm_torso_pda_holster_0");

    if (holster_m)
    {
        phase        = eHolstering;
        phase_end_ms = Device.dwTimeGlobal + 550;
    }
    else
    {
        type = eNone;
    }
}

MotionID XrrDeviceTorso::select_active(IKinematicsAnimated* KA,
    EBodyState body, EMovementType move, EMentalState mental,
    const CWeapon* weapon, const CMissile* missile,
    bool zoomed, u32 anim_slot) const
{
    if (is_handheld())
    {
        bool crouched = (body == eBodyStateCrouch);

        if (weapon)
        {
            if (weapon->IsShowing())
            {
                MotionID motion =resolve_handheld(KA, "draw", 0, anim_slot, crouched);
                if (motion) return motion;
            }
            else if (weapon->IsHiding())
            {
                MotionID motion =resolve_handheld(KA, "holster", 0, anim_slot, crouched);
                if (motion) return motion;
            }
        }

        if (weapon)
        {
            u32 ws = weapon->GetState();
            if (ws == CWeapon::eFire || ws == CWeapon::eFire2)
            {
                // Pistol has no crouched attack anim; stay in crouched aim.
                if (!crouched || anim_slot != 1)
                {
                    int variant = (mental == eMentalStateDanger && anim_slot == 1) ? 1 : 0;
                    MotionID motion =resolve_handheld(KA, "attack", variant, anim_slot, crouched, crouched);
                    if (motion) return motion;
                }
            }
            if (ws == CWeapon::eReload && anim_slot == 1)
            {
                MotionID motion =resolve_handheld(KA, "reload", 0, anim_slot, crouched);
                if (motion) return motion;
            }
        }

        if (missile)
        {
            u32 ms = missile->GetState();
            if (ms == CMissile::eThrowStart)
            {
                MotionID motion =resolve_handheld(KA, "attack", 0, anim_slot, crouched, crouched);
                if (motion) return motion;
            }
            else if (ms == CMissile::eReady)
            {
                MotionID motion =resolve_handheld(KA, "attack", 1, anim_slot, crouched, crouched);
                if (motion) return motion;
            }
            else if (ms == CMissile::eThrow || ms == CMissile::eThrowEnd)
            {
                MotionID motion =resolve_handheld(KA, "attack", 2, anim_slot, crouched, crouched);
                if (motion) return motion;
            }
        }

        if (mental == eMentalStatePanic)
        {
            MotionID motion =resolve_handheld(KA, "escape", 0, anim_slot, crouched);
            if (motion) return motion;
        }

        if (mental == eMentalStateDanger)
        {
            if (move == eMovementTypeRun || move == eMovementTypeWalk)
            {
                int variant = (move == eMovementTypeRun) ? 3 : 2;
                MotionID motion =resolve_handheld(KA, "aim", variant, anim_slot, crouched);
                if (motion) return motion;
            }
            else if (zoomed)
            {
                MotionID motion =resolve_handheld(KA, "aim", 0, anim_slot, crouched, crouched);
                if (motion) return motion;
                motion = resolve_handheld(KA, "aim", 1, anim_slot, crouched);
                if (motion) return motion;
            }
            else
            {
                MotionID motion =resolve_handheld(KA, "aim", 1, anim_slot, crouched);
                if (motion) return motion;
            }
        }

        pcstr action = (move == eMovementTypeRun)  ? "run"  :
                       (move == eMovementTypeWalk) ? "walk" : "idle";
        return resolve_handheld(KA, action, 1, anim_slot, crouched);
    }

    char buf[80];

    if (mental == eMentalStatePanic)
    {
        MotionID motion =KA->ID_Cycle_Safe("norm_torso_pda_escape_0");
        if (motion) return motion;
    }

    pcstr action = (move == eMovementTypeRun)  ? "run_1"  :
                   (move == eMovementTypeWalk) ? "walk_1" : "idle_1";

    pcstr stance = (body == eBodyStateCrouch) ? "cr_torso" : "norm_torso";
    xr_sprintf(buf, sizeof(buf), "%s_pda_%s", stance, action);
    MotionID motion =KA->ID_Cycle_Safe(buf);
    if (motion) return motion;

    xr_sprintf(buf, sizeof(buf), "norm_torso_pda_%s", action);
    return KA->ID_Cycle_Safe(buf);
}

MotionID XrrDeviceTorso::select(IKinematicsAnimated* KA,
    EBodyState body, EMovementType move, EMentalState mental,
    const CWeapon* weapon, const CMissile* missile, bool zoomed, u32 anim_slot)
{
    if (phase == eHolstering)
    {
        if (Device.dwTimeGlobal < phase_end_ms)
        {
            if (is_handheld())
            {
                if (weapon && weapon->IsHiding())
                {
                    MotionID motion =resolve_handheld(KA, "holsterall", 0, anim_slot, body == eBodyStateCrouch);
                    if (motion) return motion;
                }
                return handheld_motion(KA, "holsterdevice");
            }
            return KA->ID_Cycle_Safe("norm_torso_pda_holster_0");
        }
        type = eNone;
        return MotionID();
    }

    if (phase == eDrawing)
    {
        if (Device.dwTimeGlobal >= phase_end_ms)
            phase = eActive;
        else
        {
            if (is_handheld())
            {
                if (weapon && weapon->IsShowing())
                {
                    MotionID motion =resolve_handheld(KA, "drawall", 0, anim_slot, body == eBodyStateCrouch);
                    if (motion) return motion;
                }
                return handheld_motion(KA, "drawdevice");
            }
            return KA->ID_Cycle_Safe("norm_torso_pda_draw_0");
        }
    }

    return select_active(KA, body, move, mental, weapon, missile, zoomed, anim_slot);
}
