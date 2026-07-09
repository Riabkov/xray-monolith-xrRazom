#include "stdafx.h"
#include "Actor.h"
#include "ActorAnimation.h"
#include "actor_anim_defs.h"
#include "weapon.h"
#include "inventory.h"
#include "missile.h"
#include "level.h"
#ifdef DEBUG
#include "PHDebug.h"
#include "ui_base.h"
#endif
#include "hit.h"
#include "PHDestroyable.h"
#include "Car.h"
#include "../Include/xrRender/Kinematics.h"
#include "ai_object_location.h"
#include "game_cl_base.h"
#include "../xrEngine/motion.h"
#include "artefact.h"
#include "IKLimbsController.h"
#include "player_hud.h"
#include "WeaponKnife.h"
#include "Pda.h"

// xrRazom: relaxed/lowered stance motions — the _1 siblings of the ready _0
// set (norm_idle_1, norm_torso_0_idle_1, ...). Adopted from the retired proxy
// animation driver so peer avatars and the local third-person body stand with
// lowered arms when unarmed instead of the weapon-ready pose.
// Lookups are ID_Cycle_Safe: a visual whose OMF lacks a clip silently keeps the
// vanilla _0 selection.
static MotionID xrr_relaxed_torso_motion(IKinematicsAnimated* ka, u32 slot, STorsoWpn::eMovingState idx)
{
	pcstr act = (idx == STorsoWpn::eRun)  ? "run_1"
	          : (idx == STorsoWpn::eWalk) ? "walk_1" : "idle_1";
	char nm[48];
	xr_sprintf(nm, sizeof(nm), "norm_torso_%u_%s", slot, act);
	return ka->ID_Cycle_Safe(nm);
}

static MotionID xrr_relaxed_legs_motion(IKinematicsAnimated* ka, u32 mstate, bool accelerated)
{
	pcstr dir = (mstate & mcFwd)     ? "fwd_1"
	          : (mstate & mcBack)    ? "back_1"
	          : (mstate & mcLStrafe) ? "ls_1"
	          : (mstate & mcRStrafe) ? "rs_1" : nullptr;
	if (!dir) return MotionID();
	char nm[48];
	xr_sprintf(nm, sizeof(nm), "norm_%s_%s", accelerated ? "run" : "walk", dir);
	return ka->ID_Cycle_Safe(nm);
}

static const float y_spin0_factor = 0.0f;
static const float y_spin1_factor = 0.4f;
static const float y_shoulder_factor = 0.4f;
static const float y_head_factor = 0.2f;
static const float p_spin0_factor = 0.0f;
static const float p_spin1_factor = 0.2f;
static const float p_shoulder_factor = 0.7f;
static const float p_head_factor = 0.1f;
static const float r_spin0_factor = 0.3f;
static const float r_spin1_factor = 0.3f;
static const float r_shoulder_factor = 0.2f;
static const float r_head_factor = 0.2f;

CBlend* PlayMotionByParts(IKinematicsAnimated* sa, MotionID motion_ID, BOOL bMixIn, PlayCallback Callback,
                          LPVOID CallbackParam);

void CActor::Spin0Callback(CBoneInstance* B)
{
	CActor* A = static_cast<CActor*>(B->callback_param());
	VERIFY(A);

	Fmatrix spin;
	float bone_yaw = angle_normalize_signed(A->r_torso.yaw - A->r_model_yaw - A->r_model_yaw_delta) * y_spin0_factor;
	float bone_pitch = angle_normalize_signed(A->r_torso.pitch) * p_spin0_factor;
	float bone_roll = angle_normalize_signed(A->r_torso.roll) * r_spin0_factor;
	Fvector c = B->mTransform.c;
	spin.setXYZ(-bone_pitch, bone_yaw, bone_roll);
	B->mTransform.mulA_43(spin);
	B->mTransform.c = c;
}

void CActor::Spin1Callback(CBoneInstance* B)
{
	CActor* A = static_cast<CActor*>(B->callback_param());
	VERIFY(A);

	Fmatrix spin;
	float bone_yaw = angle_normalize_signed(A->r_torso.yaw - A->r_model_yaw - A->r_model_yaw_delta) * y_spin1_factor;
	// xrRazom: proxy parity — see xrr_torso_pitch_active().
	float bone_pitch = A->xrr_torso_pitch_active() ? angle_normalize_signed(A->r_torso.pitch) * p_spin1_factor : 0.f;
	float bone_roll = angle_normalize_signed(A->r_torso.roll) * r_spin1_factor;
	Fvector c = B->mTransform.c;
	spin.setXYZ(-bone_pitch, bone_yaw, bone_roll);
	B->mTransform.mulA_43(spin);
	B->mTransform.c = c;
}

void CActor::ShoulderCallback(CBoneInstance* B)
{
	CActor* A = static_cast<CActor*>(B->callback_param());
	VERIFY(A);
	Fmatrix spin;
	float bone_yaw = angle_normalize_signed(A->r_torso.yaw - A->r_model_yaw - A->r_model_yaw_delta) * y_shoulder_factor;
	// xrRazom: proxy parity — see xrr_torso_pitch_active().
	float bone_pitch = A->xrr_torso_pitch_active() ? angle_normalize_signed(A->r_torso.pitch) * p_shoulder_factor : 0.f;
	float bone_roll = angle_normalize_signed(A->r_torso.roll) * r_shoulder_factor;
	Fvector c = B->mTransform.c;
	spin.setXYZ(-bone_pitch, bone_yaw, bone_roll);
	B->mTransform.mulA_43(spin);
	B->mTransform.c = c;
}

#include "../xrEngine/CameraBase.h"

void CActor::HeadCallback(CBoneInstance* B)
{
	CActor* A = static_cast<CActor*>(B->callback_param());
	VERIFY(A);
	Fmatrix spin;
	float bone_yaw;

	if (A->cam_freelook != eflDisabled)
		bone_yaw = angle_normalize_signed(-A->cam_FirstEye()->yaw - A->r_model_yaw - A->r_model_yaw_delta) * .35f;
	else
		bone_yaw = angle_normalize_signed(A->r_torso.yaw - A->r_model_yaw - A->r_model_yaw_delta) * y_head_factor;

	float bone_pitch = angle_normalize_signed(A->r_torso.pitch) * p_head_factor;
	float bone_roll = angle_normalize_signed(A->r_torso.roll) * r_head_factor;
	Fvector c = B->mTransform.c;
	spin.setXYZ(-bone_pitch, bone_yaw, bone_roll);
	B->mTransform.mulA_43(spin);
	B->mTransform.c = c;
}

void CActor::VehicleHeadCallback(CBoneInstance* B)
{
	CActor* A = static_cast<CActor*>(B->callback_param());
	VERIFY(A);
	Fmatrix spin;
	float bone_yaw = angle_normalize_signed(A->r_torso.yaw) * 0.75f;
	float bone_pitch = angle_normalize_signed(A->r_torso.pitch) * 0.75f;
	float bone_roll = angle_normalize_signed(A->r_torso.roll) * r_head_factor;
	Fvector c = B->mTransform.c;
	spin.setHPB(bone_yaw, bone_pitch, -bone_roll);
	B->mTransform.mulA_43(spin);
	B->mTransform.c = c;
}

void STorsoWpn::Create(IKinematicsAnimated* K, LPCSTR base0, LPCSTR base1)
{
	char buf[128];
	moving[eIdle] = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_aim_1"));
	moving[eWalk] = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_aim_2"));
	moving[eRun] = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_aim_3"));
	moving[eSprint] = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_escape_0"));
	zoom = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_aim_0"));
	holster = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_holster_0"));
	draw = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_draw_0"));
	reload = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_reload_0"));
	reload_1 = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_reload_1"));
	reload_2 = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_reload_2"));
	drop = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_drop_0"));
	attack = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_attack_1"));
	attack_zoom = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_attack_0"));
	fire_idle = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_attack_1"));
	fire_end = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_attack_2"));
	all_attack_0 = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_all", base1, "_attack_0"));
	all_attack_1 = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_all", base1, "_attack_1"));
	all_attack_2 = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_all", base1, "_attack_2"));
	safemode = K->ID_Cycle_Safe(strconcat(sizeof(buf), buf, base0, "_torso", base1, "_idle_1"));
}

void SAnimState::Create(IKinematicsAnimated* K, LPCSTR base0, LPCSTR base1)
{
	char buf[128];
	legs_fwd = K->ID_Cycle(strconcat(sizeof(buf), buf, base0, base1, "_fwd_0"));
	legs_back = K->ID_Cycle(strconcat(sizeof(buf), buf, base0, base1, "_back_0"));
	legs_ls = K->ID_Cycle(strconcat(sizeof(buf), buf, base0, base1, "_ls_0"));
	legs_rs = K->ID_Cycle(strconcat(sizeof(buf), buf, base0, base1, "_rs_0"));
}


void SActorState::CreateClimb(IKinematicsAnimated* K)
{
	string128 buf, buf1;
	string16 base;

	//climb anims
	xr_strcpy(base, "cl");
	legs_idle = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_idle_1"));
	m_torso_idle = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_torso_0_aim_0"));
	m_walk.Create(K, base, "_run");
	m_run.Create(K, base, "_run");

	//norm anims
	xr_strcpy(base, "norm");
	legs_turn = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_turn"));
	death = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_death_0"));
	m_torso[0].Create(K, base, "_1");
	m_torso[1].Create(K, base, "_2");
	m_torso[2].Create(K, base, "_3");
	m_torso[3].Create(K, base, "_4");
	m_torso[4].Create(K, base, "_5");
	m_torso[5].Create(K, base, "_6");
	m_torso[6].Create(K, base, "_7");
	m_torso[7].Create(K, base, "_8");
	m_torso[8].Create(K, base, "_9");
	m_torso[9].Create(K, base, "_10");
	m_torso[10].Create(K, base, "_11");
	m_torso[11].Create(K, base, "_12");
	m_torso[12].Create(K, base, "_13");


	m_head_idle.invalidate(); ///K->ID_Cycle("head_idle_0");
	jump_begin = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_jump_begin"));
	jump_idle = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_jump_idle"));
	landing[0] = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_jump_end"));
	landing[1] = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_jump_end_1"));

	for (int k = 0; k < 12; ++k)
		m_damage[k] = K->ID_FX(strconcat(sizeof(buf), buf, base, "_damage_", itoa(k, buf1, 10)));
}


void SActorState::Create(IKinematicsAnimated* K, LPCSTR base)
{
	string128 buf, buf1;
	legs_turn = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_turn"));
	legs_idle = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_idle_0"));
	death = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_death_0"));

	m_walk.Create(K, base, "_walk");
	m_run.Create(K, base, "_run");

	m_torso[0].Create(K, base, "_1");
	m_torso[1].Create(K, base, "_2");
	m_torso[2].Create(K, base, "_3");
	m_torso[3].Create(K, base, "_4");
	m_torso[4].Create(K, base, "_5");
	m_torso[5].Create(K, base, "_6");
	m_torso[6].Create(K, base, "_7");
	m_torso[7].Create(K, base, "_8");
	m_torso[8].Create(K, base, "_9");
	m_torso[9].Create(K, base, "_10");
	m_torso[10].Create(K, base, "_11");
	m_torso[11].Create(K, base, "_12");
	m_torso[12].Create(K, base, "_13");

	m_torso_idle = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_torso_0_aim_0"));
	m_head_idle = K->ID_Cycle("head_idle_0");
	jump_begin = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_jump_begin"));
	jump_idle = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_jump_idle"));
	landing[0] = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_jump_end"));
	landing[1] = K->ID_Cycle(strconcat(sizeof(buf), buf, base, "_jump_end_1"));

	for (int k = 0; k < 12; ++k)
		m_damage[k] = K->ID_FX(strconcat(sizeof(buf), buf, base, "_damage_", itoa(k, buf1, 10)));
}

void SActorSprintState::Create(IKinematicsAnimated* K)
{
	//leg anims
	legs_fwd = K->ID_Cycle("norm_escape_00");
	legs_ls = K->ID_Cycle("norm_escape_ls_00");
	legs_rs = K->ID_Cycle("norm_escape_rs_00");

	legs_jump_fwd = K->ID_Cycle("norm_escape_jump_00");
	legs_jump_ls = K->ID_Cycle("norm_escape_ls_jump_00");
	legs_jump_rs = K->ID_Cycle("norm_escape_rs_jump_00");
}

void SActorMotions::Create(IKinematicsAnimated* V)
{
	m_dead_stop = V->ID_Cycle("norm_dead_stop_0");

	m_normal.Create(V, "norm");
	m_crouch.Create(V, "cr");
	//m_climb.Create	(V,"cr");
	m_climb.CreateClimb(V);
	m_sprint.Create(V);
}

SActorVehicleAnims::SActorVehicleAnims()
{
}

void SActorVehicleAnims::Create(IKinematicsAnimated* V)
{
	for (u16 i = 0; TYPES_NUMBER > i; ++i) m_vehicles_type_collections[i].Create(V, i);
}

SVehicleAnimCollection::SVehicleAnimCollection()
{
	for (u16 i = 0; MAX_IDLES > i; ++i) idles[i].invalidate();
	idles_num = 0;
	steer_left.invalidate();
	steer_right.invalidate();
}

void SVehicleAnimCollection::Create(IKinematicsAnimated* V, u16 num)
{
	string128 buf, buff1, buff2;
	strconcat(sizeof(buff1), buff1, itoa(num, buf, 10), "_");
	steer_left = V->ID_Cycle(strconcat(sizeof(buf), buf, "steering_idle_", buff1, "ls"));
	steer_right = V->ID_Cycle(strconcat(sizeof(buf), buf, "steering_idle_", buff1, "rs"));

	for (int i = 0; MAX_IDLES > i; ++i)
	{
		idles[i] = V->ID_Cycle_Safe(strconcat(sizeof(buf), buf, "steering_idle_", buff1, itoa(i, buff2, 10)));
		if (idles[i]) idles_num++;
		else break;
	}
}

void CActor::steer_Vehicle(float angle)
{
	if (!m_holder) return;
	//Alundaio: Re-enable Car
#ifdef	ENABLE_CAR
	CCar* car = smart_cast<CCar*>(m_holder);
	if (!car)
		return;

	u16 anim_type = car->DriverAnimationType();
	SVehicleAnimCollection& anims = m_vehicle_anims->m_vehicles_type_collections[anim_type];
	if (angle == 0.f) smart_cast<IKinematicsAnimated*>(Visual())->PlayCycle(anims.idles[0]);
	else if (angle > 0.f) smart_cast<IKinematicsAnimated*>(Visual())->PlayCycle(anims.steer_right);
	else smart_cast<IKinematicsAnimated*>(Visual())->PlayCycle(anims.steer_left);
#endif
	//-Alundaio
}

void legs_play_callback(CBlend* blend)
{
	CActor* object = (CActor*)blend->CallbackParam;
	VERIFY(object);
	object->m_current_legs.invalidate();
}

void CActor::g_SetSprintAnimation(u32 mstate_rl, MotionID& head, MotionID& torso, MotionID& legs)
{
	SActorSprintState& sprint = m_anims->m_sprint;

	bool jump = (mstate_rl & mcFall) ||
		(mstate_rl & mcLanding) ||
		//(mstate_rl&mcLanding)	||
		(mstate_rl & mcLanding2) ||
		(mstate_rl & mcJump);

	if (mstate_rl & mcFwd) legs = (!jump) ? sprint.legs_fwd : sprint.legs_jump_fwd;
	else if (mstate_rl & mcLStrafe) legs = (!jump) ? sprint.legs_ls : sprint.legs_jump_ls;
	else if (mstate_rl & mcRStrafe) legs = (!jump) ? sprint.legs_rs : sprint.legs_jump_rs;
}

CMotion* FindMotionKeys(MotionID motion_ID, IRenderVisual* V)
{
	IKinematicsAnimated* VA = smart_cast<IKinematicsAnimated*>(V);
	return (VA && motion_ID.valid()) ? VA->LL_GetRootMotion(motion_ID) : 0;
}

#ifdef DEBUG
BOOL	g_ShowAnimationInfo = TRUE;
#endif // DEBUG
char* mov_state[] = {
	"idle",
	"walk",
	"run",
	"sprint",
};

void CActor::g_SetAnimation(u32 mstate_rl)
{
	if (!g_Alive())
	{
		if (m_current_legs || m_current_torso)
		{
			SActorState* ST = 0;
			if (mstate_rl & mcCrouch) ST = &m_anims->m_crouch;
			else ST = &m_anims->m_normal;
			mstate_real = 0;
			m_current_legs.invalidate();
			m_current_torso.invalidate();

			//smart_cast<IKinematicsAnimated*>(Visual())->PlayCycle(m_anims->m_dead_stop);
		}

		return;
	}
	STorsoWpn::eMovingState moving_idx = STorsoWpn::eIdle;
	SActorState* ST = 0;
	SAnimState* AS = 0;

	if (mstate_rl & mcCrouch)
		ST = &m_anims->m_crouch;
	else if (mstate_rl & mcClimb)
		ST = &m_anims->m_climb;
	else
		ST = &m_anims->m_normal;

	// xrRazom: a peer avatar with its weapon slung on the back keeps the weapon
	// as the active inventory item (so CWeapon::UpdateXForm renders it at the
	// strap bones — see CXrrPeerAvatar::g_WeaponBones), but the BODY must pose as
	// empty-handed, not weapon-ready. The weapon's own strapped_mode() flag is the
	// signal: only stalkers / mirrors / peer avatars ever set it — never a real
	// local-player CActor — so this is inert for the actual player (vanilla path).
	CWeapon* xrr_active_wpn = smart_cast<CWeapon*>(inventory().ActiveItem());
	const bool xrr_strapped = xrr_active_wpn && xrr_active_wpn->strapped_mode();

	// xrRazom: relaxed posture (lowered arms / feet-together idle) for any
	// actor with empty hands OR a lowered weapon (safemode) OR a slung weapon
	// (strapped) — peer avatars and the local player's body (third person /
	// shadow) alike, in and out of session (user decision 2026-07-09: not
	// session-guarded). Normal standing stance only: crouch/climb keep their
	// vanilla sets. Missing clips fall back to the vanilla ready pose via
	// ID_Cycle_Safe.
	const bool xrr_relaxed = (ST == &m_anims->m_normal) &&
		(!inventory().ActiveItem() || m_bSafemode || xrr_strapped);

	bool bAccelerated = isActorAccelerated(mstate_rl, IsZoomAimingMode());
	if (bAccelerated)
	{
		AS = &ST->m_run;
	}
	else
	{
		AS = &ST->m_walk;
	}
	if (mstate_rl & mcAnyMove)
	{
		if (bAccelerated)
			moving_idx = STorsoWpn::eRun;
		else
			moving_idx = STorsoWpn::eWalk;
	}
	// анимации
	MotionID M_legs;
	MotionID M_torso;
	MotionID M_head;

	// xrRazom: full-body scripted gesture override (peer avatars only — the
	// base hook returns invalid everywhere else). Presets all three parts so
	// every per-part selection below (guarded on !M_legs / !M_torso) is
	// skipped and the PlayCycle diff/callback bookkeeping runs unchanged —
	// the identical mechanism vanilla uses for all_attack_X triples.
	MotionID M_full = xrr_full_body_motion();
	if (M_full.valid())
		M_legs = M_torso = M_head = M_full;

	//если мы просто стоим на месте
	bool is_standing = false;

	// Legs
	if (!M_legs)
	{
		if (mstate_rl & mcLanding) M_legs = ST->landing[0];
		else if (mstate_rl & mcLanding2) M_legs = ST->landing[1];
		else if ((mstate_rl & mcTurn) &&
			!(mstate_rl & mcClimb))
			M_legs = ST->legs_turn;
		else if (mstate_rl & mcFall) M_legs = ST->jump_idle;
		else if (mstate_rl & mcJump) M_legs = ST->jump_begin;
		else if (mstate_rl & mcFwd) M_legs = AS->legs_fwd;
		else if (mstate_rl & mcBack) M_legs = AS->legs_back;
		else if (mstate_rl & mcLStrafe) M_legs = AS->legs_ls;
		else if (mstate_rl & mcRStrafe) M_legs = AS->legs_rs;
		else is_standing = true;
	}
	if (g_player_hud && is_standing && IsFocused() && m_legs_controller.is_active()) {
		is_standing = false;
	}

	// xrRazom: relaxed gait — swap the ready _0 walk/run legs for their _1
	// siblings when the OMF has them (flat-ground locomotion only; landing/
	// turn/fall/jump selections above stay untouched). Skipped while a
	// full-body gesture is overriding all three parts.
	if (!M_full.valid() && xrr_relaxed && (mstate_rl & mcAnyMove) &&
		!(mstate_rl & (mcLanding | mcLanding2 | mcTurn | mcFall | mcJump | mcSprint)))
	{
		MotionID rl = xrr_relaxed_legs_motion(
			smart_cast<IKinematicsAnimated*>(Visual()), mstate_rl, bAccelerated);
		if (rl.valid())
			M_legs = rl;
	}

	if (!M_full.valid() && (mstate_rl & mcSprint))
	{
		g_SetSprintAnimation(mstate_rl, M_head, M_torso, M_legs);
		moving_idx = STorsoWpn::eSprint;
	}

	if (this == Level().CurrentViewEntity())
	{
		if (mstate_rl & mcAnyMove)
		{
			if ((mstate_rl & mcSprint) != (mstate_old & mcSprint))
			{
				g_player_hud->OnMovementChanged(mcSprint);
			}
			else if ((mstate_rl & mcCrouch) != (mstate_old & mcCrouch))
			{
				g_player_hud->OnMovementChanged(mcCrouch);
			}
			else if ((mstate_rl & mcAccel) != (mstate_old & mcAccel) && !Actor()->IsZoomAimingMode())
			{
				g_player_hud->OnMovementChanged(mcAccel);
			}
		}

		if (!(mstate_old & mcAnyMove) && (mstate_rl & mcAnyMove) || (mstate_old & mcAnyMove) && !(mstate_rl & mcAnyMove))
			g_player_hud->OnMovementChanged(mcAnyMove);
	};

	//-----------------------------------------------------------------------
	// Torso
	if (!M_torso && (mstate_rl & mcClimb))
	{
		if (mstate_rl & mcFwd) M_torso = AS->legs_fwd;
		else if (mstate_rl & mcBack) M_torso = AS->legs_back;
		else if (mstate_rl & mcLStrafe) M_torso = AS->legs_ls;
		else if (mstate_rl & mcRStrafe) M_torso = AS->legs_rs;
	}

	if (!M_torso)
	{
		// xrRazom: strapped (slung) weapon → pose as empty-handed. The weapon
		// stays the real ActiveItem (it renders on the back), but the torso must
		// take the unarmed relaxed path below (H == null branch), not the
		// weapon-ready selection. Weapon rendering reads inventory().ActiveItem()
		// directly and is unaffected by this local view.
		CInventoryItem* _i = xrr_strapped ? nullptr : inventory().ActiveItem();
		CHudItem* H = smart_cast<CHudItem*>(_i);

		if (H)
		{
			VERIFY(H->animation_slot() <= _total_anim_slots_);
			STorsoWpn* TW = &ST->m_torso[H->animation_slot() - 1];
			if (!b_DropActivated && !fis_zero(f_DropPower))
			{
				M_torso = TW->drop;
				if (!M_torso)
				{
					Msg("! drop animation for %s", *(H->object().cName()));
					M_torso = ST->m_torso_idle;
				};
				m_bAnimTorsoPlayed = TRUE;
			}
			else
			{
				if (!m_bAnimTorsoPlayed)
				{
					CWeapon* W = smart_cast<CWeapon*>(_i);
					CPda* P = smart_cast<CPda*>(_i);
					CMissile* M = smart_cast<CMissile*>(_i);
					CArtefact* A = smart_cast<CArtefact*>(_i);

					if (W)
					{
						bool R3 = W->IsTriStateReload();

						if (smart_cast<CWeaponKnife*>(W))
						{
							switch (W->GetState())
							{
							case CWeapon::eIdle: M_torso = TW->moving[moving_idx];
								break;

							case CWeapon::eFire:
								if (is_standing)
									M_torso = M_legs = M_head = TW->all_attack_0;
								else
									M_torso = TW->attack_zoom;
								break;

							case CWeapon::eFire2:
								if (is_standing)
									M_torso = M_legs = M_head = TW->all_attack_1;
								else
									M_torso = TW->fire_idle;
								break;

							case CWeapon::eReload: M_torso = TW->reload;
								break;
							case CWeapon::eShowing: M_torso = TW->draw;
								break;
							case CWeapon::eHiding: M_torso = TW->holster;
								break;
							default: M_torso = TW->moving[moving_idx];
								break;
							}
						}
						else
						{
							switch (W->GetState())
							{
							case CWeapon::eIdle:
								M_torso = W->IsZoomed() ? TW->zoom : (m_bSafemode && moving_idx != STorsoWpn::eSprint) ? TW->safemode : TW->moving[moving_idx];
								// xrRazom: relaxed safemode — lowered-arms _1 overlay for the
								// weapon's anim slot (norm_torso_<N>_{idle,walk,run}_1) over the
								// relaxed legs, matching the retired proxy driver. Falls back to
								// the plain TW->safemode clip when the OMF lacks the overlay.
								// Standing normal stance only (no crouch overlay set exists).
								if (m_bSafemode && !W->IsZoomed() && moving_idx != STorsoWpn::eSprint &&
									!(mstate_rl & mcCrouch))
								{
									MotionID m = xrr_relaxed_torso_motion(
										smart_cast<IKinematicsAnimated*>(Visual()),
										W->animation_slot(), moving_idx);
									if (m.valid())
										M_torso = m;
								}
								break;
							case CWeapon::eFire: M_torso = W->IsZoomed() ? TW->attack_zoom : TW->attack;
								break;
							case CWeapon::eFire2: M_torso = W->IsZoomed() ? TW->attack_zoom : TW->attack;
								break;
							case CWeapon::eReload:
								if (!R3)
									M_torso = TW->reload;
								else
								{
									CWeapon::EWeaponSubStates sub_st = W->GetReloadState();
									switch (sub_st)
									{
									case CWeapon::eSubstateReloadBegin: M_torso = TW->reload;
										break;
									case CWeapon::eSubstateReloadInProcess: M_torso = TW->reload_1;
										break;
									case CWeapon::eSubstateReloadEnd: M_torso = TW->reload_2;
										break;
									default: M_torso = TW->reload;
										break;
									}
								}
								break;

							case CWeapon::eShowing: M_torso = TW->draw;
								break;
							case CWeapon::eHiding: M_torso = TW->holster;
								break;
							default: M_torso = TW->moving[moving_idx];
								break;
							}
						}
						if (!M_torso)
							M_torso = ST->m_torso[4].moving[moving_idx]; //Alundaio: Fix torso animations for binoc
					}
					else if (M)
					{
						if (is_standing)
						{
							switch (M->GetState())
							{
							case CMissile::eShowing: M_torso = TW->draw;
								break;
							case CMissile::eHiding: M_torso = TW->holster;
								break;
							case CMissile::eIdle: M_torso = TW->moving[moving_idx];
								break;
							case CMissile::eThrowStart: M_torso = M_legs = M_head = TW->all_attack_0;
								break;
							case CMissile::eReady: M_torso = M_legs = M_head = TW->all_attack_1;
								break;
							case CMissile::eThrow: M_torso = M_legs = M_head = TW->all_attack_2;
								break;
							case CMissile::eThrowEnd: M_torso = M_legs = M_head = TW->all_attack_2;
								break;
							default: M_torso = TW->draw;
								break;
							}
						}
						else
						{
							switch (M->GetState())
							{
							case CMissile::eShowing: M_torso = TW->draw;
								break;
							case CMissile::eHiding: M_torso = TW->holster;
								break;
							case CMissile::eIdle: M_torso = TW->moving[moving_idx];
								break;
							case CMissile::eThrowStart: M_torso = TW->attack_zoom;
								break;
							case CMissile::eReady: M_torso = TW->fire_idle;
								break;
							case CMissile::eThrow: M_torso = TW->fire_end;
								break;
							case CMissile::eThrowEnd: M_torso = TW->fire_end;
								break;
							default: M_torso = TW->draw;
								break;
							}
						}
					}
					else if (A)
					{
						switch (A->GetState())
						{
						case CArtefact::eIdle: M_torso = TW->moving[moving_idx];
							break;
						case CArtefact::eShowing: M_torso = TW->draw;
							break;
						case CArtefact::eHiding: M_torso = TW->holster;
							break;
						case CArtefact::eActivating: M_torso = TW->zoom;
							break;
						default: M_torso = TW->moving[moving_idx];
						}
					}
					else if (P)
					{
						switch (P->GetState())
						{
						case CPda::eIdle: M_torso = P->m_bZoomed ? TW->zoom : (moving_idx == STorsoWpn::eSprint ? ST->m_torso[0].moving[moving_idx] : ST->m_torso[4].moving[moving_idx]);
							break;
						case CPda::eShowing: M_torso = TW->draw;
							break;
						case CPda::eHiding: M_torso = TW->holster;
							break;
						default: M_torso = ST->m_torso[4].moving[moving_idx];
							break;
						}
					}
				}
			}
		}
		else if (!m_bAnimTorsoPlayed)
		{
			if (moving_idx == STorsoWpn::eSprint)
				M_torso = ST->m_torso[0].moving[moving_idx];
			else
			{
				M_torso = ST->m_torso[4].moving[moving_idx]; //Alundaio: Fix torso animations for no weapon
				// xrRazom: relaxed unarmed torso — lowered-arms overlay instead of
				// the binocular-ready pose. THIS branch is the live unarmed path
				// (H == null); the fallback below only catches invalid tables.
				if (xrr_relaxed)
				{
					MotionID m = xrr_relaxed_torso_motion(
						smart_cast<IKinematicsAnimated*>(Visual()), 0, moving_idx);
					if (m.valid())
						M_torso = m;
				}
			}
		}
	}
	// xrRazom: device-in-hands torso override (peer avatars only — the base
	// hook returns invalid). Replaces the selection above with the
	// detector/PDA overlay clip (norm_torso_<slot>+detector_* /
	// norm_torso_pda_*) exactly like the stalker torso driver lets
	// XrrDeviceTorso win over its weapon selection. One-shot torso anims
	// (drop / use-item) keep priority; a missing clip falls back to the
	// vanilla selection untouched. The full-body gesture override (above)
	// always wins — a detector pose mid-guitar-strum would be worse than
	// letting the gesture finish.
	if (!M_full.valid() && !m_bAnimTorsoPlayed && !(mstate_rl & mcClimb))
	{
		MotionID dm = xrr_device_torso_motion(mstate_rl, u32(moving_idx));
		if (dm.valid())
			M_torso = dm;
	}

	MotionID mid = smart_cast<IKinematicsAnimated*>(Visual())->ID_Cycle("norm_idle_0");

	if (!M_legs)
	{
		if ((mstate_rl & mcCrouch) && !isActorAccelerated(mstate_rl, IsZoomAimingMode())) //!(mstate_rl&mcAccel))
		{
			M_legs = smart_cast<IKinematicsAnimated*>(Visual())->ID_Cycle("cr_idle_1");
		}
		else
		{
			M_legs = ST->legs_idle;
			// xrRazom: relaxed standing idle (feet together) when unarmed.
			if (xrr_relaxed)
			{
				MotionID m = smart_cast<IKinematicsAnimated*>(Visual())->ID_Cycle_Safe("norm_idle_1");
				if (m.valid())
					M_legs = m;
			}
		}
	}
	if (!M_head)
		M_head = ST->m_head_idle;

	if (!M_torso)
	{
		if (m_bAnimTorsoPlayed)
			M_torso = m_current_torso;
		else
		{
			M_torso = ST->m_torso_idle;
			// xrRazom: relaxed unarmed torso — lowered-arms overlay
			// (norm_torso_0_{idle,walk,run}_1) instead of the weapon-ready pose.
			if (xrr_relaxed)
			{
				MotionID m = xrr_relaxed_torso_motion(
					smart_cast<IKinematicsAnimated*>(Visual()), 0, moving_idx);
				if (m.valid())
					M_torso = m;
			}
		}
	}

	// есть анимация для всего - запустим / иначе запустим анимацию по частям
	if (m_current_torso != M_torso)
	{
		if (m_bAnimTorsoPlayed)
			m_current_torso_blend = smart_cast<IKinematicsAnimated*>(Visual())->PlayCycle(
				M_torso,TRUE, AnimTorsoPlayCallBack, this);
		else
			m_current_torso_blend = smart_cast<IKinematicsAnimated*>(Visual())->PlayCycle(M_torso);

		m_current_torso = M_torso;
	}

	if (m_current_head != M_head)
	{
		if (M_head)
			smart_cast<IKinematicsAnimated*>(Visual())->PlayCycle(M_head);

		m_current_head = M_head;
	}

	if (m_current_legs != M_legs)
	{
		float pos = 0.f;
		VERIFY(!m_current_legs_blend || !fis_zero(m_current_legs_blend->timeTotal));
		if ((mstate_real & mcAnyMove) && (mstate_old & mcAnyMove) && m_current_legs_blend)
			pos = fmod(m_current_legs_blend->timeCurrent, m_current_legs_blend->timeTotal) / m_current_legs_blend->
				timeTotal;


		IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(Visual());
		m_current_legs_blend = PlayMotionByParts(ka, M_legs, TRUE, legs_play_callback, this);
		//		m_current_legs_blend		= smart_cast<IKinematicsAnimated*>(Visual())->PlayCycle(M_legs,TRUE,legs_play_callback,this);


		if ((!(mstate_old & mcAnyMove)) && (mstate_real & mcAnyMove))
		{
			pos = 0.5f; //0.5f*Random.randI(2);
		}
		if (m_current_legs_blend)
			m_current_legs_blend->timeCurrent = m_current_legs_blend->timeTotal * pos;

		m_current_legs = M_legs;

		CStepManager::on_animation_start(M_legs, m_current_legs_blend);
	}


#ifdef DEBUG
	if(bDebug && g_ShowAnimationInfo)
	{
		UI().Font().pFontStat->OutSetI	(0,0);
		UI().Font().pFontStat->OutNext("[%s]",mov_state[moving_idx]);
		IKinematicsAnimated* KA = smart_cast<IKinematicsAnimated*>(Visual());
		if(M_torso)
			UI().Font().pFontStat->OutNext("torso [%s]",KA->LL_MotionDefName_dbg(M_torso).first);
		if(M_head)
			UI().Font().pFontStat->OutNext("head [%s]",KA->LL_MotionDefName_dbg(M_head).first);
		if(M_legs)
			UI().Font().pFontStat->OutNext("legs [%s]",KA->LL_MotionDefName_dbg(M_legs).first);
	}
#endif

#ifdef DEBUG
	if ((Level().CurrentControlEntity() == this) && g_ShowAnimationInfo) {
		string128 buf;
		xr_strcpy(buf,"");
		if (isActorAccelerated(mstate_rl, IsZoomAimingMode()))		xr_strcat(buf,"Accel ");
		if (mstate_rl&mcCrouch)		xr_strcat(buf,"Crouch ");
		if (mstate_rl&mcFwd)		xr_strcat(buf,"Fwd ");
		if (mstate_rl&mcBack)		xr_strcat(buf,"Back ");
		if (mstate_rl&mcLStrafe)	xr_strcat(buf,"LStrafe ");
		if (mstate_rl&mcRStrafe)	xr_strcat(buf,"RStrafe ");
		if (mstate_rl&mcJump)		xr_strcat(buf,"Jump ");
		if (mstate_rl&mcFall)		xr_strcat(buf,"Fall ");
		if (mstate_rl&mcTurn)		xr_strcat(buf,"Turn ");
		if (mstate_rl&mcLanding)	xr_strcat(buf,"Landing ");
		if (mstate_rl&mcLLookout)	xr_strcat(buf,"LLookout ");
		if (mstate_rl&mcRLookout)	xr_strcat(buf,"RLookout ");
		if (m_bJumpKeyPressed)		xr_strcat(buf,"+Jumping ");
		UI().Font().pFontStat->OutNext	("MSTATE:     [%s]",buf);
/*
		switch (m_PhysicMovementControl->Environment())
		{
		case CPHMovementControl::peOnGround:	xr_strcpy(buf,"ground");			break;
		case CPHMovementControl::peInAir:		xr_strcpy(buf,"air");				break;
		case CPHMovementControl::peAtWall:		xr_strcpy(buf,"wall");				break;
		}
		UI().Font().pFontStat->OutNext	(buf);
		UI().Font().pFontStat->OutNext	("Accel     [%3.2f, %3.2f, %3.2f]",VPUSH(NET_SavedAccel));
		UI().Font().pFontStat->OutNext	("V         [%3.2f, %3.2f, %3.2f]",VPUSH(m_PhysicMovementControl->GetVelocity()));
		UI().Font().pFontStat->OutNext	("vertex ID   %d",ai_location().level_vertex_id());
		
		Game().m_WeaponUsageStatistic->Draw();
		*/
	};
#endif

	if (!m_current_torso_blend)
		return;

	IKinematicsAnimated* skeleton_animated = smart_cast<IKinematicsAnimated*>(Visual());

	CMotionDef* motion0 = skeleton_animated->LL_GetMotionDef(m_current_torso);
	VERIFY(motion0);
	if (!(motion0->flags & esmSyncPart))
		return;

	if (!m_current_legs_blend)
		return;

	CMotionDef* motion1 = skeleton_animated->LL_GetMotionDef(m_current_legs);
	VERIFY(motion1);
	if (!(motion1->flags & esmSyncPart))
		return;


	m_current_torso_blend->timeCurrent = m_current_legs_blend->timeCurrent / m_current_legs_blend->timeTotal *
		m_current_torso_blend->timeTotal;
}
