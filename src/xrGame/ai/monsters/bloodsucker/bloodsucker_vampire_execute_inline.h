#pragma once

#include "../../../../Include/xrRender/KinematicsAnimated.h"
#include "../../../actor.h"
#include "../../../../xrEngine/CameraBase.h"
#include "../../../HudManager.h"
#include "../../../xrRazom/core/xrr_engine_bridge.h"  // xrRazom

#define TEMPLATE_SPECIALIZATION template <\
	typename _Object\
>

#define CStateBloodsuckerVampireExecuteAbstract CStateBloodsuckerVampireExecute<_Object>

#define VAMPIRE_TIME_HOLD		4000
#define VAMPIRE_HIT_IMPULSE		40.f
#define VAMPIRE_MIN_DIST		0.5f
#define VAMPIRE_MAX_DIST		1.f

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::initialize()
{
	inherited::initialize();

	m_action = eActionPrepare;
	time_vampire_started = 0;

	object->set_visibility_state(CAI_Bloodsucker::full_visibility);
	object->xrr_ability = MA_BLOODSUCKER_VAMPIRE;

	object->m_hits_before_vampire = 0;
	object->m_sufficient_hits_before_vampire_random = -1 + (rand() % 3);

	if (object->xrr_vampire_proxy)
	{
		const CEntityAlive* enemy = object->EnemyMan.get_enemy();
		if (enemy)
			xrr_on_vampire_start(enemy->ID(), object->ID());
	}
	else
	{
		object->CControlledActor::install();
		look_head();

		HUD().SetRenderable(false);
		NET_Packet P;
		Actor()->u_EventGen(P, GEG_PLAYER_WEAPON_HIDE_STATE, Actor()->ID());
		P.w_u16(INV_STATE_BLOCK_ALL);
		P.w_u8(u8(true));
		Actor()->u_EventSend(P);

		Actor()->set_inventory_disabled(true);
	}

	m_effector_activated = false;
}

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::execute()
{
	if (!object->xrr_vampire_proxy)
	{
		if (!object->CControlledActor::is_turning() && !m_effector_activated)
		{
			object->ActivateVampireEffector();
			m_effector_activated = true;
		}

		look_head();
	}

	switch (m_action)
	{
	case eActionPrepare:
		execute_vampire_prepare();
		m_action = eActionContinue;
		break;

	case eActionContinue:
		execute_vampire_continue();
		break;

	case eActionFire:
		execute_vampire_hit();
		m_action = eActionWaitTripleEnd;
		break;

	case eActionWaitTripleEnd:
		if (!object->com_man().ta_is_active())
		{
			m_action = eActionCompleted;
		}

	case eActionCompleted:
		break;
	}

	object->dir().face_target(object->EnemyMan.get_enemy());

	Fvector const enemy_to_self = object->EnemyMan.get_enemy()->Position() - object->Position();
	float const dist_to_enemy = magnitude(enemy_to_self);
	float const vampire_dist = object->get_vampire_distance();

	if (angle_between_vectors(object->Direction(), enemy_to_self) < deg2rad(20.f) &&
		dist_to_enemy > vampire_dist)
	{
		object->set_action(ACT_RUN);
		object->anim().accel_activate(eAT_Aggressive);
		object->anim().accel_set_braking(false);

		u32 const target_vertex = object->EnemyMan.get_enemy()->ai_location().level_vertex_id();
		Fvector const target_pos = ai().level_graph().vertex_position(target_vertex);

		object->path().set_target_point(target_pos, target_vertex);
		object->path().set_rebuild_time(100);
		object->path().set_use_covers(false);
		object->path().set_distance_to_end(vampire_dist);
	}
	else
	{
		object->set_action(ACT_STAND_IDLE);
	}
}

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::show_hud()
{
	HUD().SetRenderable(true);
	NET_Packet P;

	Actor()->u_EventGen(P, GEG_PLAYER_WEAPON_HIDE_STATE, Actor()->ID());
	P.w_u16(INV_STATE_BLOCK_ALL);
	P.w_u8(u8(false));
	Actor()->u_EventSend(P);
}

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::cleanup()
{
	if (object->com_man().ta_is_active())
		object->com_man().ta_deactivate();

	if (object->xrr_vampire_proxy)
	{
		const CEntityAlive* enemy = object->EnemyMan.get_enemy();
		if (enemy)
			xrr_on_vampire_end(enemy->ID(), object->ID());
		object->EnemyMan.unforce_enemy();
	}
	else
	{
		Actor()->set_inventory_disabled(false);

		if (object->CControlledActor::is_controlling())
			object->CControlledActor::release();

		show_hud();
	}

	object->xrr_ability = MA_NONE;
	object->xrr_vampire_proxy = false;
}

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::finalize()
{
	inherited::finalize();
	cleanup();
}

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::critical_finalize()
{
	inherited::critical_finalize();
	cleanup();
}

TEMPLATE_SPECIALIZATION
bool CStateBloodsuckerVampireExecuteAbstract::check_start_conditions()
{
	const CEntityAlive* enemy = object->EnemyMan.get_enemy();

	if (!object->done_enough_hits_before_vampire())
		return false;

	if (!object->WantVampire())
		return false;

	if (object->CControlledActor::is_controlling())
		return false;

	// xrRazom: identity, not type — a peer avatar is a CActor subtype too, and it
	// must take the proxy path (xrr_on_vampire_start to its owner), never the
	// local-actor path, whose initialize()/cleanup() hijack the HOST's own
	// input/HUD/inventory.
	bool is_actor = (enemy == Actor());
	bool is_proxy = !is_actor && xrr_is_player_dummy(enemy->ID());

	if (is_actor)
	{
		float actor_dist = object->Position().distance_to(enemy->Position());
		CEntityAlive* proxy = xrr_find_nearest_proxy(object->Position(), actor_dist);
		if (proxy)
		{
			object->EnemyMan.force_enemy(proxy);
			enemy = proxy;
			is_actor = false;
			is_proxy = true;
		}
	}

	if (!is_actor && !is_proxy)
		return false;

	u32 const vertex_id = ai().level_graph().check_position_in_direction(object->ai_location().level_vertex_id(),
	                                                                     object->Position(),
	                                                                     enemy->Position());
	if (!ai().level_graph().valid_vertex_id(vertex_id))
		return false;

	if (!object->MeleeChecker.can_start_melee(enemy))
		return false;

	if (!object->control().direction().is_face_target(enemy, PI_DIV_2))
		return false;

	if (is_actor)
	{
		const CActor* actor = smart_cast<const CActor*>(enemy);
		if (actor->input_external_handler_installed())
			return false;
	}

	object->xrr_vampire_proxy = is_proxy;

	return true;
}

TEMPLATE_SPECIALIZATION
bool CStateBloodsuckerVampireExecuteAbstract::check_completion()
{
	return (m_action == eActionCompleted);
}

//////////////////////////////////////////////////////////////////////////

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::execute_vampire_prepare()
{
	object->com_man().ta_activate(object->anim_triple_vampire);
	time_vampire_started = Device.dwTimeGlobal;

	object->sound().play(CAI_Bloodsucker::eVampireGrasp);
}

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::execute_vampire_continue()
{
	const CEntityAlive* enemy = object->EnemyMan.get_enemy();

	//if (object->Position().distance_to(Actor()->Position()) > 2.f) {
	if (!object->MeleeChecker.can_start_melee(enemy))
	{
		object->com_man().ta_deactivate();
		m_action = eActionCompleted;
		return;
	}

	object->sound().play(CAI_Bloodsucker::eVampireSucking);

	// проверить на грави удар
	if (time_vampire_started + VAMPIRE_TIME_HOLD < Device.dwTimeGlobal)
	{
		m_action = eActionFire;
	}
}

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::execute_vampire_hit()
{
	object->com_man().ta_pointbreak();
	object->sound().play(CAI_Bloodsucker::eVampireHit);
	object->SatisfyVampire();
}

//////////////////////////////////////////////////////////////////////////

TEMPLATE_SPECIALIZATION
void CStateBloodsuckerVampireExecuteAbstract::look_head()
{
	IKinematics* pK = smart_cast<IKinematics*>(object->Visual());
	Fmatrix bone_transform;
	bone_transform = pK->LL_GetTransform(pK->LL_BoneID("bip01_head"));

	Fmatrix global_transform;
	global_transform.mul_43(object->XFORM(), bone_transform);

	object->CControlledActor::look_point(global_transform.c);
}

#undef TEMPLATE_SPECIALIZATION
#undef CStateBloodsuckerVampireExecuteAbstract
