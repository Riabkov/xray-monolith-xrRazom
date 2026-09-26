#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_lean.h"
#include "CustomMonster.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_movement_manager_smart_cover.h"
#include "ai_monster_space.h"
#include "../Include/xrRender/Kinematics.h"
#include "../xrEngine/bone.h"
#include <unordered_set>

static std::unordered_set<u16> s_installed_ids;

// Match the actor's r_*_factor in ActorAnimation.cpp.
static const float r_spin0_factor    = 0.3f;
static const float r_spin1_factor    = 0.3f;
static const float r_shoulder_factor = 0.2f;

static void _BCL XrrMirrorLeanBoneCallback(CBoneInstance* B, float r_factor)
{
    CCustomMonster* M = static_cast<CCustomMonster*>(B->callback_param());
    if (!M) return;

    const float roll = angle_normalize_signed(M->NET_Last.o_torso.roll) * r_factor;
    if (fis_zero(roll)) return;

    Fmatrix spin;
    spin.setXYZ(0.f, 0.f, roll);
    Fvector c = B->mTransform.c;
    B->mTransform.mulA_43(spin);
    B->mTransform.c = c;
}

static void _BCL Spin0Cb   (CBoneInstance* B) { XrrMirrorLeanBoneCallback(B, r_spin0_factor);    }
static void _BCL Spin1Cb   (CBoneInstance* B) { XrrMirrorLeanBoneCallback(B, r_spin1_factor);    }
static void _BCL ShoulderCb(CBoneInstance* B) { XrrMirrorLeanBoneCallback(B, r_shoulder_factor); }

void xrr_install_mirror_lean(CObject* mon)
{
    if (!mon) return;

    if (s_installed_ids.count(mon->ID())) return;

    CCustomMonster* M = smart_cast<CCustomMonster*>(mon);
    if (!M) return;

    // Null until the mirror comes online; the caller retries every state bulk.
    IKinematics* K = smart_cast<IKinematics*>(mon->Visual());
    if (!K) return;

    const u16 spine0   = K->LL_BoneID("bip01_spine");
    const u16 spine1   = K->LL_BoneID("bip01_spine1");
    const u16 shoulder = K->LL_BoneID("bip01_spine2");
    if (spine0 == BI_NONE || spine1 == BI_NONE || shoulder == BI_NONE) return;

    if (K->LL_GetBoneInstance(spine0).callback() == Spin0Cb)
    {
        s_installed_ids.insert(mon->ID());
        return;
    }

    K->LL_GetBoneInstance(spine0  ).set_callback(bctCustom, Spin0Cb,    M);
    K->LL_GetBoneInstance(spine1  ).set_callback(bctCustom, Spin1Cb,    M);
    K->LL_GetBoneInstance(shoulder).set_callback(bctCustom, ShoulderCb, M);

    s_installed_ids.insert(mon->ID());
}

void xrr_invalidate_mirror_lean(u16 id)
{
    s_installed_ids.erase(id);
}
