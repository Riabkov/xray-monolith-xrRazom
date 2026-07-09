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

// IDs whose spine callbacks are already attached. Hot RPC paths consult
// this before doing the smart_cast + LL_BoneID work. Invalidated by lifecycle
// hooks (mirror remove, player-dummy release) and visual-swap sites.
static std::unordered_set<u16> s_installed_ids;

// Roll (Q/E lean) factors mirror the actor's r_*_factor in ActorAnimation.cpp.
static const float r_spin0_factor    = 0.3f;
static const float r_spin1_factor    = 0.3f;
static const float r_shoulder_factor = 0.2f;

// NPC-mirror spine lean (roll, Q/E lean data from NET_Last.o_torso.roll).
// The retired player-proxy also bent PITCH here to aim with the weapon
// (CProxyStalker::body_should_aim(), gated on a smart_cast that could only
// ever succeed for the proxy) — the avatar gets that spine-bend natively via
// the real r_torso bone chain (wire torso_pitch), so the pitch branch was
// pure dead weight for it and was dropped at the Stage-4 unhook (along with
// this file's move from player/ to mirror/ — it's NPC-mirror-only now). The
// CProxyStalker cast could never succeed for a real NPC mirror either
// (CAI_Stalker-derived, not CProxyStalker), so pitch was already always 0
// here — removing it was a no-op for mirrors.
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

// mon: an NPC mirror (CCustomMonster-derived); harmless no-op for anything
// else.
void xrr_install_mirror_lean(CObject* mon)
{
    if (!mon) return;

    // Hot-path short-circuit: skip the smart_cast + LL_BoneID work when we
    // know the callbacks are already attached for this entity. Invalidated
    // by xrr_invalidate_mirror_lean on visual swap / destruction.
    if (s_installed_ids.count(mon->ID())) return;

    CCustomMonster* M = smart_cast<CCustomMonster*>(mon);
    if (!M) return;

    // Visual may not be loaded yet — the mirror spawn returns before the
    // alife brings it online, so the first install hits a null Visual() and
    // silently bails. The NPC state-bulk apply retries every packet until
    // the kinematics is ready.
    IKinematics* K = smart_cast<IKinematics*>(mon->Visual());
    if (!K) return;

    const u16 spine0   = K->LL_BoneID("bip01_spine");
    const u16 spine1   = K->LL_BoneID("bip01_spine1");
    const u16 shoulder = K->LL_BoneID("bip01_spine2");
    if (spine0 == BI_NONE || spine1 == BI_NONE || shoulder == BI_NONE) return;

    // Safety net: even when the static set is bypassed (e.g. a missed
    // invalidate after an unexpected kinematics rebuild), the callback
    // pointer compare keeps the call idempotent.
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
