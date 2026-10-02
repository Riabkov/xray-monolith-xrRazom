//////////////////////////////////////////////////////////////////////
// ExplosiveItem.cpp:	класс для вещи которая взрывается под 
//						действием различных хитов (канистры,
//						балоны с газом и т.д.)
////////////////////////////////////////////////////////////////////////////
//	Modified by Axel DominatoR
//	Last updated: 13/08/2015
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "../../script_game_object.h"
#include "ExplosiveItem.h"
#include "xrRazom/core/xrr_engine_bridge.h"  // xrRazom


CExplosiveItem::CExplosiveItem(void)
{
}

CExplosiveItem::~CExplosiveItem(void)
{
}

void CExplosiveItem::Load(LPCSTR section)
{
	inherited::Load(section);
	CExplosive::Load(section);

	// Added by Axel, to enable optional condition use on any item
	m_flags.set(FUsingCondition, READ_IF_EXISTS(pSettings, r_bool, section, "use_condition", TRUE));

	CDelayedActionFuse::Initialize(pSettings->r_float(section, "time_to_explode"),
	                               pSettings->r_float(section, "condition_to_explode"));
	VERIFY(pSettings->line_exist (section,"set_timer_particles"));
}

void CExplosiveItem::net_Destroy()
{
	inherited::net_Destroy();
	CExplosive::net_Destroy();
}

//void CExplosiveItem::Hit(float P, Fvector &dir,	CObject* who, s16 element,
//						Fvector position_in_object_space, float impulse, 
//						ALife::EHitType hit_type)
void CExplosiveItem::Hit(SHit* pHDS)
{
	//	inherited::Hit(P,dir,who,element,position_in_object_space,impulse,hit_type);
	if (CDelayedActionFuse::isActive())pHDS->power = 0.f;

	// xrRazom: peer suppresses condition damage, forwards hit to host.
	// Condition stays at 1.0 so CDelayedActionFuse never triggers on peer.
	if (xrr_send_peer_destroyable_hit(ID(), *pHDS))
		return;

	inherited::Hit(pHDS);
	VERIFY(pHDS->who);
	if (!CDelayedActionFuse::isActive() &&
		CDelayedActionFuse::CheckCondition(GetCondition()) &&
			pHDS->who/*&&CExplosive::Initiator()==u16(-1)*/)
	{
		//запомнить того, кто взорвал вещь
		SetInitiator(pHDS->who->ID());
	}
}

void CExplosiveItem::StartTimerEffects()
{
	CParticlesPlayer::StartParticles(pSettings->r_string(*cNameSect(), "set_timer_particles"), Fvector().set(0, 1, 0),
	                                 ID());
}

void CExplosiveItem::OnEvent(NET_Packet& P, u16 type)
{
	CExplosive::OnEvent(P, type);
	inherited::OnEvent(P, type);
}

void CExplosiveItem::UpdateCL()
{
	CExplosive::UpdateCL();
	inherited::UpdateCL();
}

void CExplosiveItem::shedule_Update(u32 dt)
{
	inherited::shedule_Update(dt);
	if (CDelayedActionFuse::isActive() && CDelayedActionFuse::Update(GetCondition()))
	{
		Fvector normal;
		FindNormal(normal);
		CExplosive::GenExplodeEvent(Position(), normal);
		CParticlesPlayer::StopParticles(ID(), BI_NONE, true);
		::luabind::functor<void> funct;
		if (ai().script_engine().functor("_G.CExplosiveItem__OnExplode", funct))
		{
			funct(this->lua_game_object());
		}
	}
}

bool CExplosiveItem::shedule_Needed()
{
	//.	return true;

	return (inherited::shedule_Needed() || CDelayedActionFuse::isActive());
}

void CExplosiveItem::renderable_Render(IDSGraphManager* DM)
{
	inherited::renderable_Render(DM);
}

void CExplosiveItem::net_Relcase(CObject* O)
{
	CExplosive::net_Relcase(O);
	inherited::net_Relcase(O);
}

void CExplosiveItem::ActivateExplosionBox(const Fvector& size, Fvector& in_out_pos)
{
	//PKinematics(Visual())->CalculateBones();
}

void CExplosiveItem::GetRayExplosionSourcePos(Fvector& pos)
{
	random_point_in_object_box(pos, this);
}

bool xrr_is_explosive_item(CObject* obj)
{
	return smart_cast<CExplosiveItem*>(obj) != nullptr;
}

bool xrr_force_explode_object(CObject* obj, u16 initiator_id,
                              const Fvector& pos, const Fvector& normal)
{
	CExplosive* explosive = smart_cast<CExplosive*>(obj);
	if (!explosive) return false;
	// The vanilla event body: its flExploding guard and duration reset come with it.
	NET_Packet P;
	P.write_start();
	P.read_start();
	P.w_u16(initiator_id);
	P.w_vec3(pos);
	P.w_vec3(normal);
	explosive->CExplosive::OnEvent(P, GE_GRENADE_EXPLODE);
	return true;
}

bool xrr_hide_explosive_object(CObject* obj)
{
	CExplosiveItem* ei = smart_cast<CExplosiveItem*>(obj);
	if (!ei) return false;
	ei->setVisible(FALSE);
	ei->setEnabled(FALSE);
	return true;
}
