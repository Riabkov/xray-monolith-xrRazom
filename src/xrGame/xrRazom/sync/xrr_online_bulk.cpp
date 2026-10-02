#include "stdafx.h"
#include "pch_script.h"
#include "xrr_online_bulk.h"
#include "../net/xrr_net_manager.h"
#include "xrr_pstor_serialize.h"
#include "../ai/xrr_ai_flags.h"
#include "../../xrEngine/xr_object.h"
#include "CustomMonster.h"
#include "movement_manager.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_movement_manager_smart_cover.h"
#include "stalker_animation_manager.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "../../xrEngine/SkeletonMotions.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "ai/monsters/control_animation_base.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai_object_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "Inventory.h"
#include "Weapon.h"
#include "InventoryOwner.h"
#include "xrServer_Objects_ALife_Monsters.h"

float xrr_spawn_body_yaw(CObject* o)
{
    // A monster's XFORM is stale until its first UpdateCL rotate; m_body.current.yaw
    // is seeded from o_torso at spawn.
    if (auto* mon = smart_cast<CCustomMonster*>(o))
        return mon->movement().m_body.current.yaw;
    // Actor / avatar / crow: o_Angle tracks o_torso, so the XFORM is right.
    float h, p, b;
    o->XFORM().getHPB(h, p, b);
    return -h;   // getHPB heading = -rotateY angle
}

static void derive_stalker_initial_state(CAI_Stalker* s, bool pose_observable,
                                         u8& body, u8& mental, u8& movement, u8& flags)
{
    flags = 0;
    if (auto* w = smart_cast<CWeapon*>(s->inventory().ActiveItem()))
    {
        if (w->strapped_mode()) flags |= FLAG_STRAPPED;
        if (w->IsWorking())     flags |= FLAG_FIRING;
    }

    // Keep the record's neutral defaults: an unobserved manager still holds its ctor
    // Stand/Stand/DANGER, and under a script anim body_state() is not the visual.
    if (!pose_observable || s->bfScriptAnimation())
        return;

    body     = static_cast<u8>(s->movement().body_state());
    mental   = static_cast<u8>(s->movement().mental_state());
    movement = static_cast<u8>(s->movement().movement_type());
}

// LL_MotionDefName_dbg is DEBUG-only; this is its reverse lookup over the cycle map
// ID_Cycle_Safe resolved the motion from, so the peer resolves the same name back.
static pcstr script_motion_name(IKinematicsAnimated* ka, const MotionID& m)
{
    if (!m.valid() || m.slot >= ka->LL_MotionsSlotCount()) return nullptr;
    // cycle() is a non-const read accessor; the slot itself is not const.
    accel_map* cycles = const_cast<shared_motions&>(ka->LL_MotionsSlot(m.slot)).cycle();
    for (const auto& kv : *cycles)
        if (kv.second == m.idx) return kv.first.c_str();
    return nullptr;
}

static void derive_stalker_script_anim(CAI_Stalker* s, xr_string& name, u8& flags)
{
    const auto& queue = s->animation().script_animations();
    if (queue.empty()) return;
    auto* ka = smart_cast<IKinematicsAnimated*>(s->Visual());
    if (!ka) return;

    const CStalkerAnimationScript& front = queue.front();
    pcstr anim = script_motion_name(ka, front.animation());
    if (!anim) return;

    name  = xrr_wire_str(anim);
    // The transform overload goes out as a plain add on the edge too.
    flags = 0x01u | (front.hand_usage() ? 0x02u : 0u)
          | (front.use_movement_controller() && !front.has_transform() ? 0x04u : 0u)
          | (ka->LL_GetMotionDef(front.animation())->StopAtEnd() ? 0u : XRR_SCRIPT_ANIM_LOOPED);
}

static void derive_monster_initial_flags(CBaseMonster* m, u8& flags)
{
    flags = 0;
    if (m->anim().is_attacking())
        flags |= FLAG_MONSTER_MELEE;

    if (auto* bs = smart_cast<CAI_Bloodsucker*>(m))
    {
        auto vis = bs->get_visibility_state();
        if (vis == CAI_Bloodsucker::partial_visibility)
            flags |= FLAG_MONSTER_VIS_PARTIAL;
        else if (vis == CAI_Bloodsucker::no_visibility)
            flags |= FLAG_MONSTER_VIS_NONE;
    }
}

void xrr_fill_creature_record(PendingMirrorSpawn& e, CCustomMonster* mon, bool pose_observable)
{
    const u16 host_id = mon->ID();
    e.host_id       = host_id;
    e.section       = xrr_wire_str(mon->cNameSect().c_str());
    e.pos           = mon->Position();
    e.yaw           = xrr_spawn_body_yaw(mon);
    e.gvid          = mon->ai_location().game_vertex_id();
    e.lvid          = mon->ai_location().level_vertex_id();
    e.alive         = mon->g_Alive() ? 1 : 0;
    e.planner_state = XRR_PLANNER_NPC;
    e.invulnerable  = mon->invulnerable() ? 1 : 0;

    if (CAI_Stalker* st = smart_cast<CAI_Stalker*>(mon))
    {
        // Null while stowed (scripted idle/sit/talk): the mirror spawns weaponless too.
        if (PIItem item = st->inventory().ActiveItem())
            e.weap_sec = xrr_wire_str(item->object().cNameSect().c_str());
        e.weap_slot = static_cast<u8>(st->inventory().GetActiveSlot());
        e.visual    = xrr_wire_str(mon->cNameVisual().c_str());
        // Live community, not the profile's: a story faction swap must reach the mirror.
        e.community = xrr_wire_str(*st->CharacterInfo().Community().id());

        if (const CALifeSimulator* alife = ai().get_alife())
        {
            CSE_Abstract* se = alife->objects().object(host_id, true);
            // The raw name key, not the translated name: each peer translates it
            // in its own locale.
            if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                e.char_name = xrr_wire_str(trader->m_character_name_str.c_str());
        }

        derive_stalker_initial_state(st, pose_observable, e.body_state,
                                     e.mental_state, e.movement_type, e.flags);

        if (e.alive)
            derive_stalker_script_anim(st, e.script_anim, e.script_anim_flags);
    }
    else if (auto* bm = smart_cast<CBaseMonster*>(mon))
    {
        derive_monster_initial_flags(bm, e.flags);
    }
}

void OnlineBulkAccumulator::begin(u64 target_netid)
{
    m_writer = XrrWriter{};
    m_writer.w_u16(0);                         // count, patched on send
    m_writer.w_u64(m_mgr.get_my_snetid());     // keys the host's player dummy on the peer
    m_target_netid = target_netid;
    m_count        = 0;
}

void OnlineBulkAccumulator::add_entity(const PendingMirrorSpawn& e)
{
    e.write(m_writer);
    ++m_count;

    if (m_count >= CHUNK_ENTITIES)
    {
        pstor_patch_u16(m_writer.buf, 0, m_count);
        m_mgr.send_rpc_to(m_target_netid, XrrMsgType::ALIFE_ONLINE_BULK, m_writer.buf);
        Msg("[xrRazom] AlifeOnlineBulk mid-flush: %u entities → peer %llu", m_count, m_target_netid);
        m_writer = XrrWriter{};
        m_writer.w_u16(0);
        m_writer.w_u64(m_mgr.get_my_snetid());
        m_count = 0;
    }
}

void OnlineBulkAccumulator::flush()
{
    if (m_count == 0) return;

    pstor_patch_u16(m_writer.buf, 0, m_count);
    m_mgr.send_rpc_to(m_target_netid, XrrMsgType::ALIFE_ONLINE_BULK, m_writer.buf);
    Msg("[xrRazom] AlifeOnlineBulk: %u entities → peer %llu", m_count, m_target_netid);
}

void OnlineBulkAccumulator::reset()
{
    m_writer.buf.clear();
    m_count          = 0;
    m_target_netid   = 0;
    m_inbound_source = 0;
}
