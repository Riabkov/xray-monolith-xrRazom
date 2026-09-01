#include "stdafx.h"
#include "pch_script.h"
#include "xrr_online_bulk.h"
#include "../net/xrr_net_manager.h"
#include "xrr_pstor_serialize.h"  // pstor_patch_u16
#include "xrr_npc_lock.h"         // xrr_npc_flags_get (NPC_FLAGS initial value)
#include "../../xrEngine/xr_object.h"
#include "CustomMonster.h"
#include "movement_manager.h"

float xrr_spawn_body_yaw(CObject* o)
{
    // Prefer the movement manager's heading over the XFORM: the XFORM is stale
    // between net_Spawn (setXYZ(o_Angle) — the STATE angle, which the engine
    // never refreshes during play) and the object's first UpdateCL rotate. That
    // window is LIVE on a host save-load — CLIENT_READY is processed with no
    // settle delay, so the join snapshot read pre-first-frame XFORMs and every
    // mirror spawned facing the save's stale o_Angle; a mirror that then went
    // anim-controlled (scripted base NPCs) never takes wire rotation and stuck
    // that way. m_body.current.yaw is seeded from the save's o_torso in
    // CCustomMonster::net_Spawn, so it is correct from the very first frame,
    // and equals the XFORM heading once settled (stalker UpdateCL rotateY and
    // monster CControlDirection both derive the XFORM from it). It also stays
    // correct for host NPCs that are online but never processed (dormant),
    // whose XFORM no settle window would ever fix.
    if (auto* mon = smart_cast<CCustomMonster*>(o))
        return mon->movement().m_body.current.yaw;
    // Actor / avatar / crow: XFORM heading (the actor's o_Angle is kept in
    // sync with o_torso by the engine, so its spawn XFORM is already right).
    float h, p, b;
    o->XFORM().getHPB(h, p, b);
    return -h;   // getHPB heading = -rotateY angle (see header note)
}

void OnlineBulkAccumulator::begin(u64 target_netid)
{
    m_writer = XrrWriter{};
    m_writer.w_u16(0);                         // count placeholder — patched in flush
    m_writer.w_u64(m_mgr.get_my_snetid());     // host identity — read by peer to key player dummy
    m_target_netid = target_netid;
    m_count        = 0;
}

void OnlineBulkAccumulator::add_entity(u32 host_id, pcstr section,
                                       float x, float y, float z, float yaw, u16 gvid, u32 lvid, u8 alive,
                                       pcstr weapon_section, u8 active_slot,
                                       pcstr visual_name, pcstr character_name,
                                       u8 body_state, u8 mental_state, u8 movement_type,
                                       u8 flags, u8 planner_state, u8 invulnerable,
                                       u64 owner_netid, pcstr community)
{
    m_writer.w_u32(host_id);
    m_writer.w_str(section);
    m_writer.w_f32(x);
    m_writer.w_f32(y);
    m_writer.w_f32(z);
    m_writer.w_f32(yaw);   // body yaw, rotateY convention (same as the AI bulk's AI_YAW)
    m_writer.w_u16(gvid);
    m_writer.w_u32(lvid);
    m_writer.w_u8(alive);
    m_writer.w_str(weapon_section);
    m_writer.w_u8(active_slot);
    m_writer.w_str(visual_name);
    m_writer.w_str(character_name);
    // Initial AI state for spawn-time animation sync
    m_writer.w_u8(body_state);
    m_writer.w_u8(mental_state);
    m_writer.w_u8(movement_type);
    m_writer.w_u8(flags);
    m_writer.w_u8(planner_state);
    m_writer.w_u8(invulnerable);
    // Owner netid — non-zero only for player-dummy entries (planner_state == 254).
    // Used by drain_pending_mirror_spawns to register the dummy under the right peer.
    m_writer.w_u64(owner_netid);
    // Live community for stalker NPCs ("" elsewhere): the section profile goes
    // stale the moment the host changes an NPC's faction (agent-rescue join).
    m_writer.w_str(community);
    // Current capability flags (talkable / trader); flips after this ride
    // NPC_FLAGS edges.
    m_writer.w_u8(xrr_npc_flags_get(static_cast<u16>(host_id)));
    ++m_count;

    // Mid-accumulation flush when chunk threshold reached
    if (m_count >= CHUNK_ENTITIES)
    {
        pstor_patch_u16(m_writer.buf, 0, m_count);
        m_mgr.send_rpc_to(m_target_netid, XrrMsgType::ALIFE_ONLINE_BULK, m_writer.buf);
        Msg("[xrRazom] AlifeOnlineBulk mid-flush: %u entities → peer %llu", m_count, m_target_netid);
        m_writer = XrrWriter{};
        m_writer.w_u16(0);                         // count placeholder for next chunk
        m_writer.w_u64(m_mgr.get_my_snetid());     // host identity repeated for each chunk
        m_count = 0;
    }
}

void OnlineBulkAccumulator::flush()
{
    // Guard: mid-accumulation flush may have already drained the last chunk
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
