#include "stdafx.h"
#include "missile.h"
//.#include "WeaponHUD.h"
#include "../xrphysics/PhysicsShell.h"
#include "actor.h"
#include "../xrEngine/CameraBase.h"
#include "xrserver_objects_alife.h"
#include "ActorEffector.h"
#include "level.h"
#include "xr_level_controller.h"
#include "../Include/xrRender/Kinematics.h"
#include "ai_object_location.h"
#include "../xrphysics/ExtendedGeom.h"
#include "../xrphysics/MathUtils.h"
#include "characterphysicssupport.h"
#include "inventory.h"
#include "../xrEngine/IGame_Persistent.h"
#include "../xrServerEntities/ai_sounds.h"
#include "player_hud.h"
#ifdef DEBUG
#	include "phdebug.h"
#endif

#include "xrRazom/core/xrr_engine_bridge.h"

#define PLAYING_ANIM_TIME 10000

#include "ui/UIProgressShape.h"
#include "ui/UIXmlInit.h"
#include "physicsshellholder.h"

CUIProgressShape* g_MissileForceShape = NULL;

#ifdef SPAWN_ANTIFREEZE
xrCriticalSection force_progress_cs;
#endif
void create_force_progress()
{
#ifdef SPAWN_ANTIFREEZE
	xrCriticalSectionGuard g(force_progress_cs);
#endif

	VERIFY(!g_MissileForceShape);
	static CUIXml uiXml;
    static bool uiXmlLoaded = false;
    if (uiXmlLoaded)
        uiXml.SetLocalRoot(uiXml.GetRoot());
    else
    {
        uiXmlLoaded = true;
        uiXml.Load(CONFIG_PATH, UI_PATH, "grenade.xml");
    }

	CUIXmlInit xml_init;
	g_MissileForceShape = xr_new<CUIProgressShape>();
	xml_init.InitProgressShape(uiXml, "progress", 0, g_MissileForceShape);
}

CMissile::CMissile(void)
{
	m_dwStateTime = 0;
}

CMissile::~CMissile(void)
{
}

void CMissile::reinit()
{
	inherited::reinit();
	m_throw = false;
	m_constpower = false;
	m_fThrowForce = 0;
	m_dwDestroyTime = 0xffffffff;
	SetPending(FALSE);
	m_fake_missile = NULL;
	SetState(eHidden);
}

void CMissile::Load(LPCSTR section)
{
	inherited::Load(section);

	m_fMinForce = pSettings->r_float(section, "force_min");
	m_fConstForce = pSettings->r_float(section, "force_const");
	m_fMaxForce = pSettings->r_float(section, "force_max");
	m_fForceGrowSpeed = pSettings->r_float(section, "force_grow_speed");

	m_dwDestroyTimeMax = pSettings->r_u32(section, "destroy_time");

	m_vThrowPoint = pSettings->r_fvector3(section, "throw_point");
	m_vThrowDir = pSettings->r_fvector3(section, "throw_dir");

	m_ef_weapon_type = READ_IF_EXISTS(pSettings, r_u32, section, "ef_weapon_type", u32(-1));

	if (pSettings->line_exist(section, "snd_draw"))
		m_sounds.LoadSound(section, "snd_draw", "sndShow", false, SOUND_TYPE_ITEM_HIDING);

	if (pSettings->line_exist(section, "snd_holster"))
		m_sounds.LoadSound(section, "snd_holster", "sndHide", false, SOUND_TYPE_ITEM_HIDING);

	if (pSettings->line_exist(section, "snd_throw"))
		m_sounds.LoadSound(section, "snd_throw", "sndThrow", false, SOUND_TYPE_ITEM_HIDING);

	if (pSettings->line_exist(section, "snd_checkout"))
		m_sounds.LoadSound(section, "snd_checkout", "sndCheckout", false, SOUND_TYPE_WEAPON_RECHARGING);
}

BOOL CMissile::net_Spawn(CSE_Abstract* DC)
{
	BOOL l_res = inherited::net_Spawn(DC);

	dwXF_Frame = 0xffffffff;

	m_throw_direction.set(0.0f, 1.0f, 0.0f);
	m_throw_matrix.identity();

	return l_res;
}

void CMissile::net_Destroy()
{
	// xrRazom: scrub any mirror-map entry for this flying missile so a stale
	// host_id → local_id mapping doesn't outlive the entity (a future grenade
	// could inherit the same local id and get misrouted).
	xrr_on_missile_destroy(ID());

	inherited::net_Destroy();
	m_fake_missile = 0;
	m_dwStateTime = 0;
}

void CMissile::PH_A_CrPr()
{
	if (m_just_after_spawn)
	{
		CPhysicsShellHolder& obj = CInventoryItem::object();
		VERIFY(obj.Visual());
		IKinematics* K = obj.Visual()->dcast_PKinematics();
		VERIFY(K);
		if (!obj.PPhysicsShell())
		{
			Msg("! ERROR: PhysicsShell is NULL, object [%s][%d]", obj.cName().c_str(), obj.ID());
			return;
		}
		if (!obj.PPhysicsShell()->isFullActive())
		{
			K->CalculateBones_Invalidate();
			K->CalculateBones(TRUE);
		}
		obj.PPhysicsShell()->GetGlobalTransformDynamic(&obj.XFORM());
		K->CalculateBones_Invalidate();
		K->CalculateBones(TRUE);
		obj.spatial_move();
		m_just_after_spawn = false;
	}
}

void CMissile::OnActiveItem()
{
	SwitchState(eShowing);
	inherited::OnActiveItem();
	SetState(eIdle);
	SetNextState(eIdle);
}

void CMissile::OnHiddenItem()
{
	//. -Hide
	if (IsGameTypeSingle())
		SwitchState(eHiding);
	else
		SwitchState(eHidden);
	//-

	inherited::OnHiddenItem();
	SetState(eHidden);
	SetNextState(eHidden);
}


void CMissile::spawn_fake_missile()
{
	if (OnClient()) return;

	// xrRazom: peer player proxies are mirror NPCs. The proxy's slot-3 grenade
	// goes through the missile state machine purely to drive the stalker torso
	// throw animation — we already spawned the world grenade from
	// PLAYER_GRENADE_THROW. Without this guard, OnAnimationEnd(eThrowStart)
	// (only fired when the windup completes — i.e. long RMB charge holds)
	// would create a fake missile child of the held grenade, and the alife
	// cleanup at the end of the throw cycle would pull the proxy's slot-3
	// entry along with it, breaking subsequent throws.
	if (H_Parent() && xrr_is_mirror_npc(H_Parent()->ID()))
		return;

	if (!getDestroy())
	{
		CSE_Abstract* object = Level().spawn_item(
			*cNameSect(),
			Position(),
			(g_dedicated_server) ? u32(-1) : ai_location().level_vertex_id(),
			ID(),
			true
		);

		CSE_ALifeObject* alife_object = smart_cast<CSE_ALifeObject*>(object);
		VERIFY(alife_object);
		alife_object->m_flags.set(CSE_ALifeObject::flCanSave,FALSE);

		NET_Packet P;
		object->Spawn_Write(P,TRUE);
		Level().Send(P, net_flags(TRUE));
		F_entity_Destroy(object);
	}
}

void CMissile::OnH_A_Chield()
{
	inherited::OnH_A_Chield();

	//	if(!m_fake_missile && !smart_cast<CMissile*>(H_Parent()))
	//		spawn_fake_missile	();
}


void CMissile::OnH_B_Independent(bool just_before_destroy)
{
	inherited::OnH_B_Independent(just_before_destroy);

	if (!just_before_destroy)
	{
		VERIFY(PPhysicsShell());
		PPhysicsShell()->SetAirResistance(0.f, 0.f);
		PPhysicsShell()->set_DynamicScales(1.f, 1.f);

		if (GetState() == eThrow)
		{
			Msg("Throw on reject");
			Throw();
		}
	}

	if (!m_dwDestroyTime && Local())
	{
		DestroyObject();
		return;
	}
}

extern u32 hud_adj_mode;

void CMissile::UpdateCL()
{
	m_dwStateTime += Device.dwTimeDelta;

	inherited::UpdateCL();

	CActor* pActor = smart_cast<CActor*>(H_Parent());
	if (pActor && !pActor->AnyMove() && this == pActor->inventory().ActiveItem())
	{
		if (hud_adj_mode == 0 && g_player_hud->script_anim_part == u8(-1) && GetState() == eIdle && (Device.dwTimeGlobal - m_dw_curr_substate_time > 20000))
		{
			if (!pActor->is_safemode())
				SwitchState(eBore);

			ResetSubStateTime();
		}
	}


	if (GetState() == eReady)
	{
		if (m_throw)
		{
			SwitchState(eThrow);
		}
		else
		{
			CActor* actor = smart_cast<CActor*>(H_Parent());
			if (actor)
			{
				m_fThrowForce += (m_fForceGrowSpeed * Device.dwTimeDelta) * .001f;
				clamp(m_fThrowForce, m_fMinForce, m_fMaxForce);
			}
		}
	}

	if (Device.dwFrame == dwUpdateSounds_Frame)
		return;

	dwUpdateSounds_Frame = Device.dwFrame;

	Fvector P;
	Center(P);

	m_sounds.UpdateAllSoundsPositions(P);
	if (m_sounds.FindSoundItem("sndThrow", false) && m_fake_missile)
		m_sounds.SetPosition("sndThrow", m_fake_missile->Position());
}

void CMissile::shedule_Update(u32 dt)
{
	inherited::shedule_Update(dt);
	if (!H_Parent() && getVisible() && m_pPhysicsShell)
	{
		if (m_dwDestroyTime <= Level().timeServer())
		{
			m_dwDestroyTime = 0xffffffff;
			VERIFY(!m_pInventory);
			Destroy();
			return;
		}
	}
}

void CMissile::State(u32 state, u32 old_state)
{
	switch (state)
	{
	case eShowing:
		{
			if (ParentIsLocalActor()) g_player_hud->attach_item(this);  // xrRazom: not for peer avatars
			SetPending(TRUE);
			PlayHUDMotion("anm_show", FALSE, this, GetState(), 1.f, 0.f, false);

			if (m_sounds.FindSoundItem("sndShow", false))
				m_sounds.PlaySound("sndShow", H_Root()->Position(), H_Root(), !!GetHUDmode());
		}
		break;
	case eIdle:
		{
			SetPending(FALSE);
			PlayAnimIdle();
		}
		break;
	case eHiding:
		{
			if (H_Parent())
			{
				if (old_state != eHiding)
				{
					SetPending(TRUE);
					PlayHUDMotion("anm_hide", TRUE, this, GetState());

					if (m_sounds.FindSoundItem("sndHide", false))
						m_sounds.PlaySound("sndHide", H_Root()->Position(), H_Root(), !!GetHUDmode());
				}
			}
		}
		break;
	case eHidden:
		{
			if (1 /*GetHUD()*/)
			{
				StopCurrentAnimWithoutCallback();
			};

			if (H_Parent())
			{
				setVisible(FALSE);
				setEnabled(FALSE);
			};
			SetPending(FALSE);
		}
		break;
	case eThrowStart:
		{
			SetPending(TRUE);
			m_fThrowForce = m_fMinForce;
			PlayHUDMotion("anm_throw_begin", TRUE, this, GetState());

			if (m_sounds.FindSoundItem("sndCheckout", false))
			{
				Fvector C;
				Center(C);
				PlaySound("sndCheckout", C);
			}
		}
		break;
	case eReady:
		{
			PlayHUDMotion("anm_throw_idle", TRUE, this, GetState());
		}
		break;
	case eThrow:
		{
			SetPending(TRUE);
			m_throw = false;
			PlayHUDMotion("anm_throw", TRUE, this, GetState());

			if (m_sounds.FindSoundItem("sndThrow", false))
			{
				Fvector C;
				Center(C);
				PlaySound("sndThrow", C);
			}
		}
		break;
	case eThrowEnd:
		{
			SwitchState(eShowing);
		}
		break;
		/*	case eBore:
				{
					PlaySound			(sndPlaying,Position());
					PlayHUDMotion		("anm_bore", TRUE, this, GetState());
				} break;
		*/
	}
}

// xrRazom: fan the LOCAL player's throw edges (wind-up begin / swing begin) out
// to remote avatars on the reliable, ordered WPN_STATE_EDGE channel — the same
// consolidation CWeapon::SwitchState applies for reload/GL/bore. CWeapon
// overrides SwitchState wholesale, so this override sees only missile-family
// items (grenades, bolts). The receiving avatar replays its own native machine
// (CXrrPeerAvatar::apply_weapon_edge) so wind-up and swing start when the
// sender's do — not when PLAYER_GRENADE_THROW lands (that message fires at the
// release motion-mark, mid-swing, and stays the projectile-spawn authority).
// eReady is NOT relayed: the avatar's own OnAnimationEnd(eThrowStart) advances
// to the hold, mirroring the sender's timeline. sub_state carries the
// XRR_WSE_SUB_MISSILE sentinel: CMissile and CWeapon extend the same base state
// enum (eThrowStart/eThrow == eFire/eReload numerically), so an edge racing an
// in-flight item switch must be droppable, never misread as a reload.
// ParentIsLocalActor excludes avatars/mirrors (they are receivers); the bridge
// send no-ops outside a session — solo behavior is unchanged.
void CMissile::SwitchState(u32 S)
{
	if ((S == eThrowStart || S == eThrow) && ParentIsLocalActor())
	{
		CActor* actor = smart_cast<CActor*>(H_Parent());
		if (actor && actor->inventory().ActiveItem() == this)
			xrr_send_local_weapon_state_edge(u8(S), XRR_WSE_SUB_MISSILE, 0, 0, 0);
	}
	inherited::SwitchState(S);
}

void CMissile::OnStateSwitch(u32 S, u32 oldState)
{
	m_dwStateTime = 0;
	inherited::OnStateSwitch(S, oldState);
	State(S, oldState);
}


void CMissile::OnAnimationEnd(u32 state)
{
	switch (state)
	{
	case eHiding:
		{
			setVisible(FALSE);
			SwitchState(eHidden);
		}
		break;
	case eShowing:
		{
			setVisible(TRUE);
			SwitchState(eIdle);
		}
		break;
	case eThrowStart:
		{
			if (!m_fake_missile && !smart_cast<CMissile*>(H_Parent()))
				spawn_fake_missile();

			if (m_throw)
				SwitchState(eThrow);
			else
				SwitchState(eReady);
		}
		break;
	case eThrow:
		{
			SwitchState(eThrowEnd);
		}
		break;
	case eThrowEnd:
		{
			SwitchState(eShowing);
		}
		break;
	default:
		inherited::OnAnimationEnd(state);
	}
}


void CMissile::UpdatePosition(const Fmatrix& trans)
{
	XFORM().mul(trans, offset());
}

void CMissile::UpdateXForm()
{
	if (Device.dwFrame != dwXF_Frame)
	{
		dwXF_Frame = Device.dwFrame;

		if (0 == H_Parent()) return;

		// Get access to entity and its visual
		CEntityAlive* E = smart_cast<CEntityAlive*>(H_Parent());

		if (!E) return;

		const CInventoryOwner* parent = smart_cast<const CInventoryOwner*>(E);
		if (parent && parent->use_simplified_visual())
			return;

		if (parent->attached(this))
			return;

		VERIFY(E);
		IKinematics* V = smart_cast<IKinematics*>(E->Visual());
		VERIFY(V);

		// Get matrices
		int boneL = -1, boneR = -1, boneR2 = -1;
		E->g_WeaponBones(boneL, boneR, boneR2);
		if (boneR == -1) return;


		boneL = boneR2;

		V->CalculateBones();
		Fmatrix& mL = V->LL_GetTransform(u16(boneL));
		Fmatrix& mR = V->LL_GetTransform(u16(boneR));

		// Calculate
		Fmatrix mRes;
		Fvector R, D,N;
		D.sub(mL.c, mR.c);
		D.normalize_safe();
		R.crossproduct(mR.j, D);
		R.normalize_safe();
		N.crossproduct(D, R);
		N.normalize_safe();
		mRes.set(R,N, D, mR.c);
		mRes.mulA_43(E->XFORM());
		UpdatePosition(mRes);
	}
}

void CMissile::setup_throw_params()
{
	CEntity* entity = smart_cast<CEntity*>(H_Parent());
	VERIFY(entity);
	CInventoryOwner* inventory_owner = smart_cast<CInventoryOwner*>(H_Parent());
	VERIFY(inventory_owner);
	Fmatrix trans;
	trans.identity();
	Fvector FirePos, FireDir;
	if (this == inventory_owner->inventory().ActiveItem())
	{
		CInventoryOwner* io = smart_cast<CInventoryOwner*>(H_Parent());
		if (NULL == io->inventory().ActiveItem())
		{
			Log("current_state", GetState());
			Log("next_state", GetNextState());
			Log("state_time", m_dwStateTime);
			Log("item_sect", cNameSect().c_str());
			Log("H_Parent", H_Parent()->cNameSect().c_str());
		}

		entity->g_fireParams(this, FirePos, FireDir);
	}
	else
	{
		FirePos = XFORM().c;
		FireDir = XFORM().k;
	}
	trans.k.set(FireDir);
	Fvector::generate_orthonormal_basis(trans.k, trans.j, trans.i);
	trans.c.set(FirePos);
	m_throw_matrix.set(trans);
	m_throw_direction.set(trans.k);
}

void CMissile::OnMotionMark(u32 state, const motion_marks& M)
{
	inherited::OnMotionMark(state, M);
	if (state == eThrow && !m_throw)
	{
		if (H_Parent())
			Throw();
	}
}


void CMissile::Throw()
{
	// xrRazom: peer player proxies are mirror NPCs. They run through eThrow only
	// to drive the stalker torso throw animation — the actual grenade was already
	// spawned by the receiver via PLAYER_GRENADE_THROW. Skip launch entirely so
	// no fake missile is spawned, no GE_OWNERSHIP_REJECT fires, no second grenade
	// flies. The animation pipeline still advances through OnAnimationEnd.
	if (H_Parent() && xrr_is_mirror_npc(H_Parent()->ID()))
		return;

#ifndef MASTER_GOLD
	Msg("throw [%d]", Device.dwFrame);
#endif // #ifndef MASTER_GOLD
	VERIFY(smart_cast<CEntity*>(H_Parent()));
	setup_throw_params();

	m_fake_missile->m_throw_direction = m_throw_direction;
	m_fake_missile->m_throw_matrix = m_throw_matrix;
	//.	m_fake_missile->m_throw				= true;
	//.	Msg("fm %d",m_fake_missile->ID());

	// xrRazom: hook NPC grenade throws here — H_Parent() is the stalker at this point
	// (after setup_throw_params so throw_target() and update_throw_params() are computed).
	// Must NOT use activate_physic_shell(): by then H_Parent is null (GE_OWNERSHIP_REJECT).
	// m_fake_missile->ID() is the flying CGrenade entity host's ODE will simulate —
	// peers register it in xrr_mirror_map so PHYS_STATE_BULK / TELE_GRAB land correctly.
	const bool parent_is_actor = smart_cast<CActor*>(H_Parent()) != nullptr;
	if (!parent_is_actor && m_fake_missile)
		xrr_send_grenade_throw(H_Parent()->ID(), m_fake_missile->ID(), cNameSect().c_str());

	CInventoryOwner* inventory_owner = smart_cast<CInventoryOwner*>(H_Parent());
	VERIFY(inventory_owner);
	if (inventory_owner->use_default_throw_force())
		m_fake_missile->m_fThrowForce = m_constpower ? m_fConstForce : m_fThrowForce;
	else
		m_fake_missile->m_fThrowForce = inventory_owner->missile_throw_force();

	// xrRazom: actor (player) throw — broadcast origin + velocity matching the
	// math activate_physic_shell uses on m_fake_missile so the mirror grenade
	// follows the same arc as the local one.
	if (parent_is_actor)
	{
		Fvector vel;
		vel.set(m_throw_direction);
		vel.normalize_safe();
		vel.mul(m_fake_missile->m_fThrowForce);
		if (CEntityAlive* ea = smart_cast<CEntityAlive*>(H_Root()))
		{
			if (ea->character_physics_support())
			{
				Fvector parent_vel;
				ea->character_physics_support()->movement()->GetCharacterVelocity(parent_vel);
				vel.add(parent_vel);
			}
		}
		const Fvector& origin = m_throw_matrix.c;
		const u32 grenade_id = m_fake_missile ? u32(m_fake_missile->ID()) : 0;
		xrr_send_player_grenade_throw(cNameSect().c_str(), grenade_id,
			origin.x, origin.y, origin.z,
			vel.x, vel.y, vel.z);
	}

	m_fThrowForce = m_fMinForce;

	if (Local() && H_Parent())
	{
		NET_Packet P;
		u_EventGen(P, GE_OWNERSHIP_REJECT, ID());
		P.w_u16(u16(m_fake_missile->ID()));
		u_EventSend(P);
	}
}

void CMissile::OnEvent(NET_Packet& P, u16 type)
{
	inherited::OnEvent(P, type);
	u16 id;
	switch (type)
	{
	case GE_OWNERSHIP_TAKE:
		{
			P.r_u16(id);
			CMissile* missile = smart_cast<CMissile*>(Level().Objects.net_Find(id));
			m_fake_missile = missile;
			missile->H_SetParent(this);
			missile->Position().set(Position());
			break;
		}
	case GE_OWNERSHIP_REJECT:
		{
			P.r_u16(id);
			bool IsFakeMissile = false;
			if (m_fake_missile && (id == m_fake_missile->ID()))
			{
				m_fake_missile = NULL;
				IsFakeMissile = true;
			}

			CMissile* missile = smart_cast<CMissile*>(Level().Objects.net_Find(id));
			if (!missile)
			{
				break;
			}
			missile->H_SetParent(0, !P.r_eof() && P.r_u8());
			if (IsFakeMissile && OnClient())
				missile->set_destroy_time(m_dwDestroyTimeMax);
			break;
		}
	}
}

void CMissile::Destroy()
{
	if (Local()) DestroyObject();
}

bool CMissile::Action(u16 cmd, u32 flags)
{
	if (inherited::Action(cmd, flags)) return true;

	switch (cmd)
	{
	case kWPN_FIRE:
		{
			m_constpower = true;
			if (flags & CMD_START)
			{
				if (GetState() == eIdle)
				{
					m_throw = true;
					SwitchState(eThrowStart);
				}
			}
			return true;
		}
		break;

	case kWPN_ZOOM:
		{
            if (!g_MissileForceShape)
                create_force_progress();

			m_constpower = false;
			if (flags & CMD_START)
			{
				m_throw = false;
				if (GetState() == eIdle)
					SwitchState(eThrowStart);
				else if (GetState() == eReady)
				{
					m_throw = true;
				}
			}
			else if (GetState() == eReady || GetState() == eThrowStart || GetState() == eIdle)
			{
				m_throw = true;
				if (GetState() == eReady)
					SwitchState(eThrow);
			}
			return true;
		}
		break;
	}
	return false;
}

void CMissile::UpdateFireDependencies_internal()
{
	if (0 == H_Parent()) return;

	if (Device.dwFrame != dwFP_Frame)
	{
		dwFP_Frame = Device.dwFrame;

		UpdateXForm();

		if (GetHUDmode() && !IsHidden())
		{
			R_ASSERT(0); //implement this!!!
			/*
						// 1st person view - skeletoned
						CKinematics* V			= smart_cast<CKinematics*>(GetHUD()->Visual());
						VERIFY					(V);
						V->CalculateBones		();

						// fire point&direction
						Fmatrix& parent			= GetHUD()->Transform	();
						m_throw_direction.set	(parent.k);
			*/
		}
		else
		{
			// 3rd person
			Fmatrix& parent = H_Parent()->XFORM();
			m_throw_direction.set(m_vThrowDir);
			parent.transform_dir(m_throw_direction);
		}
	}
}

void CMissile::activate_physic_shell()
{
	if (!smart_cast<CMissile*>(H_Parent()))
	{
		inherited::activate_physic_shell();
		if (m_pPhysicsShell && m_pPhysicsShell->isActive() && !IsGameTypeSingle())
		{
			m_pPhysicsShell->add_ObjectContactCallback(ExitContactCallback);
			m_pPhysicsShell->set_CallbackData(smart_cast<CPhysicsShellHolder*>(H_Root()));
		}
		return;
	}

	Fvector l_vel;
	l_vel.set(m_throw_direction);
	l_vel.normalize_safe();
	l_vel.mul(m_fThrowForce);

	Fvector a_vel;
	CInventoryOwner* inventory_owner = smart_cast<CInventoryOwner*>(H_Root());
	if (inventory_owner && inventory_owner->use_throw_randomness())
	{
		float fi, teta, r;
		fi = ::Random.randF(0.f, 2.f * M_PI);
		teta = ::Random.randF(0.f,M_PI);
		r = ::Random.randF(2.f * M_PI, 3.f * M_PI);
		float rxy = r * _sin(teta);
		a_vel.set(rxy * _cos(fi), rxy * _sin(fi), r * _cos(teta));
	}
	else
		a_vel.set(0.f, 0.f, 0.f);

	XFORM().set(m_throw_matrix);

	CEntityAlive* entity_alive = smart_cast<CEntityAlive*>(H_Root());
	if (entity_alive && entity_alive->character_physics_support())
	{
		Fvector parent_vel;
		entity_alive->character_physics_support()->movement()->GetCharacterVelocity(parent_vel);
		l_vel.add(parent_vel);
	}


	R_ASSERT(!m_pPhysicsShell);
	create_physic_shell();
	m_pPhysicsShell->Activate(m_throw_matrix, l_vel, a_vel);
	//	m_pPhysicsShell->AddTracedGeom		();
	m_pPhysicsShell->SetAllGeomTraced();
	m_pPhysicsShell->add_ObjectContactCallback(ExitContactCallback);
	m_pPhysicsShell->set_CallbackData(smart_cast<CPhysicsShellHolder*>(entity_alive));
	//	m_pPhysicsShell->remove_ObjectContactCallback	(ExitContactCallback);
	m_pPhysicsShell->SetAirResistance(0.f, 0.f);
	m_pPhysicsShell->set_DynamicScales(1.f, 1.f);

	IKinematics* kinematics = smart_cast<IKinematics*>(Visual());
	VERIFY(kinematics);
	kinematics->CalculateBones_Invalidate();
	kinematics->CalculateBones(TRUE);
}

// xrRazom: peer-side grenade activation — bypasses animation state machine
// Called from XrrNetManager::drain_pending_grenades after spawn completes.
void CMissile::peer_activate_throw(const Fvector& pos, const Fvector& vel)
{
	// CPhysicItem::net_Spawn calls setup_physic_shell() for world items (ID_Parent=0xffff),
	// which creates a zero-velocity shell before we can activate with throw velocity.
	// Destroy it so we can create the throw shell below.
	if (m_pPhysicsShell)
		deactivate_physics_shell();

	Fmatrix xform;
	xform.identity();
	xform.c = pos;
	if (vel.magnitude() > EPS)
	{
		xform.k = vel;
		xform.k.normalize();
		Fvector::generate_orthonormal_basis(xform.k, xform.j, xform.i);
	}
	XFORM().set(xform);
	setVisible(TRUE);
	create_physic_shell();
	m_pPhysicsShell->Activate(xform, vel, Fvector{0,0,0});
	m_pPhysicsShell->SetAllGeomTraced();
	m_pPhysicsShell->add_ObjectContactCallback(ExitContactCallback);
	m_pPhysicsShell->set_CallbackData(nullptr);
	m_pPhysicsShell->SetAirResistance(0.f, 0.f);
	m_pPhysicsShell->set_DynamicScales(1.f, 1.f);

	IKinematics* kinematics = smart_cast<IKinematics*>(Visual());
	VERIFY(kinematics);
	kinematics->CalculateBones_Invalidate();
	kinematics->CalculateBones(TRUE);

	// Start fuse timer and schedule updates — mirrors CGrenade::Throw() lines 196+201.
	// Without these the physics shell runs but shedule_Update never fires and the grenade never detonates.
	set_destroy_time(m_dwDestroyTimeMax);
	processing_activate();
}

void CMissile::net_Relcase(CObject* O)
{
	CHudItem::net_Relcase(O);
	if (PPhysicsShell() && PPhysicsShell()->isActive())
	{
		if (O == smart_cast<CObject*>((CPhysicsShellHolder*)PPhysicsShell()->get_CallbackData()))
		{
			PPhysicsShell()->remove_ObjectContactCallback(ExitContactCallback);
			PPhysicsShell()->set_CallbackData(NULL);
		}
	}
}

void CMissile::create_physic_shell()
{
	//create_box2sphere_physic_shell();
	CInventoryItemObject::CreatePhysicsShell();
}

void CMissile::setup_physic_shell()
{
	R_ASSERT(!m_pPhysicsShell);
	create_physic_shell();
	m_pPhysicsShell->Activate(XFORM(), 0, XFORM()); //,true
	IKinematics* kinematics = smart_cast<IKinematics*>(Visual());
	R_ASSERT(kinematics);
	kinematics->CalculateBones_Invalidate();
	kinematics->CalculateBones(TRUE);
}

u32 CMissile::ef_weapon_type() const
{
	VERIFY(m_ef_weapon_type != u32(-1));
	return (m_ef_weapon_type);
}


bool CMissile::render_item_ui_query()
{
	bool b_is_active_item = m_pInventory->ActiveItem() == this;
	return b_is_active_item && (GetState() == eReady) && !m_throw && smart_cast<CActor*>(H_Parent());
}

void CMissile::render_item_ui()
{
	CActor* actor = smart_cast<CActor*>(H_Parent());
	R_ASSERT(actor);

	if (!g_MissileForceShape)
		create_force_progress();
	float k = (m_fThrowForce - m_fMinForce) / (m_fMaxForce - m_fMinForce);
	g_MissileForceShape->SetPos(k);
	g_MissileForceShape->Draw();
}

void CMissile::ExitContactCallback(bool& do_colide, bool bo1, dContact& c, SGameMtl* /*material_1*/,
                                   SGameMtl* /*material_2*/)
{
	dxGeomUserData *gd1 = NULL, *gd2 = NULL;
	if (bo1)
	{
		gd1 = PHRetrieveGeomUserData(c.geom.g1);
		gd2 = PHRetrieveGeomUserData(c.geom.g2);
	}
	else
	{
		gd2 = PHRetrieveGeomUserData(c.geom.g1);
		gd1 = PHRetrieveGeomUserData(c.geom.g2);
	}
	if (gd1 && gd2 && (CPhysicsShellHolder*)gd1->callback_data == gd2->ph_ref_object)
		do_colide = false;
}

bool CMissile::GetBriefInfo(II_BriefInfo& info)
{
	info.clear();
	info.name._set(m_nameShort);
	return true;
}

Fmatrix CMissile::RayTransform()
{
	Fmatrix matrix = Device.mInvView;
	matrix.mulB_43(Fmatrix().translate(m_vThrowPoint));
	float h, p;
	m_vThrowDir.getHP(h, p);
	matrix.mulB_43(Fmatrix().setHPB(h, p, 0));
	return matrix;
}

void CMissile::g_fireParams(SPickParam& pp)
{
	Fmatrix matrix = RayTransform();
	Device.hud_to_world(matrix);
	pp.defs.start = matrix.c;
	pp.defs.dir = matrix.k;
}
#include "pch_script.h"

using namespace luabind;

#pragma optimize("s",on)
void CMissile::script_register(lua_State *L)
{
	module(L)
	[
		class_<CMissile, CGameObject>("CMissile")
		.enum_("EMissileStates")
		[
			value("eThrowStart", int(CMissile::eThrowStart)),
			value("eReady", int(CMissile::eReady)),
			value("eThrow", int(CMissile::eThrow)),
			value("eThrowEnd", int(CMissile::eThrowEnd))
		]
		.def("GetMinForce", &CMissile::GetMinForce)
		.def("GetMaxForce", &CMissile::GetMaxForce)
		.def("GetThrowForce", &CMissile::GetThrowForce)
		.def("GetConstForce", &CMissile::GetConstForce)
		.def("IsConstPower", &CMissile::IsConstPower)
		.def("GetThrowPoint", &CMissile::GetThrowPoint)
		.def("GetThrowDir", &CMissile::GetThrowDir)

		.def(constructor<>())
	];
}
