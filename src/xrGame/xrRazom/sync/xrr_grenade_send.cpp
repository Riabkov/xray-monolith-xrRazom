#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "xrr_grenade_send.h"
#include "../sync/xrr_physics_sync.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "ai/stalker/ai_stalker.h"
#include "Missile.h"
#include "CharacterPhysicsSupport.h"

// Grenade throw send. An NPC throw goes host -> peers; a player throw goes
// peer -> host -> every peer, thrower included. The wire carries the host's
// missile id, which receivers adopt.

void xrr_send_player_grenade_throw(pcstr section, u32 grenade_id,
                                   float ox, float oy, float oz,
                                   float vx, float vy, float vz)
{
    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;
    if (!section || !section[0]) return;

    XrrWriter writer;
    writer.w_u64(host ? host->net.get_my_snetid() : peer->net.get_my_snetid());
    writer.w_u32(grenade_id);
    writer.w_str(section);
    writer.w_f32(ox); writer.w_f32(oy); writer.w_f32(oz);
    writer.w_f32(vx); writer.w_f32(vy); writer.w_f32(vz);
    if (host)
    {
        host->net.send_rpc_all(XrrMsgType::PLAYER_GRENADE_THROW, writer.buf);
        if (grenade_id != 0)
            host->net.phys_broadcast().mark_interesting(u16(grenade_id));
    }
    else
    {
        // grenade_id is vestigial here: the peer's in-hand grenade is destroyed,
        // not launched; the host mints the real missile and relays its id back.
        peer->net.send_to_host_reliable(XrrMsgType::PLAYER_GRENADE_THROW, writer.buf);
    }
}

// actor throw — the origin/velocity below repeat what
// activate_physic_shell computes, so every machine flies the same arc.
bool xrr_missile_relay_actor_throw(CMissile* missile)
{
    Fvector vel;
    vel.set(missile->m_throw_direction);
    vel.normalize_safe();
    vel.mul(missile->m_fake_missile->m_fThrowForce);
    if (CEntityAlive* ea = smart_cast<CEntityAlive*>(missile->H_Root()))
    {
        if (ea->character_physics_support())
        {
            Fvector parent_vel;
            ea->character_physics_support()->movement()->GetCharacterVelocity(parent_vel);
            vel.add(parent_vel);
        }
    }
    const Fvector& origin = missile->m_throw_matrix.c;
    const u32 grenade_id = missile->m_fake_missile ? u32(missile->m_fake_missile->ID()) : 0;
    xrr_send_player_grenade_throw(missile->cNameSect().c_str(), grenade_id,
        origin.x, origin.y, origin.z,
        vel.x, vel.y, vel.z);

    // the host mints the real missile off this message, so a peer destroys its fake.
    // Not nulled: CGrenade::Throw dereferences it after this returns, and the round-tripped
    // GE_OWNERSHIP_REJECT nulls it as in a vanilla throw.
    if (missile->m_fake_missile && xrr_is_peer_session())
    {
        missile->m_fake_missile->DestroyObject();
        missile->m_fThrowForce = missile->m_fMinForce;
        return true;
    }
    return false;
}

void xrr_send_grenade_throw(u32 thrower_id, u32 grenade_id, pcstr section)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    CObject* obj = Level().Objects.net_Find(thrower_id);
    CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
    if (!st) return;
    const Fvector origin = st->computed_throw_position();
    const Fvector vel    = st->throw_velocity();

    XrrWriter writer;
    writer.w_u16(static_cast<u16>(thrower_id));
    writer.w_u32(grenade_id);
    writer.w_str(section);
    writer.w_vec3(origin);
    writer.w_vec3(vel);
    host->net.send_rpc_all(XrrMsgType::GRENADE_THROW, writer.buf);

    // The 1 Hz proximity scan would miss most of a ~3.5 s flight.
    if (grenade_id != 0)
        host->net.phys_broadcast().mark_interesting(u16(grenade_id));
}

void xrr_on_missile_destroy(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    mgr->phys_broadcast().on_object_destroyed(id);
}
