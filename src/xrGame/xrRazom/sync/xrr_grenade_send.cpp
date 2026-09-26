#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_physics_sync.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "ai/stalker/ai_stalker.h"

// Grenade throw send. An NPC throw goes host -> peers; a player throw goes
// peer -> host -> every peer, thrower included. The wire carries the host's
// missile id, which receivers adopt, so physics sync needs no id translation.

void xrr_send_player_grenade_throw(pcstr section, u32 grenade_id,
                                   float ox, float oy, float oz,
                                   float vx, float vy, float vz)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!section || !section[0]) return;

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_u32(grenade_id);
    w.w_str(section);
    w.w_f32(ox); w.w_f32(oy); w.w_f32(oz);
    w.w_f32(vx); w.w_f32(vy); w.w_f32(vz);
    if (mgr->is_host())
    {
        mgr->send_rpc_all(XrrMsgType::PLAYER_GRENADE_THROW, w.buf);
        if (grenade_id != 0)
            mgr->phys_broadcast().mark_interesting(u16(grenade_id));
    }
    else
    {
        // grenade_id is vestigial here: the peer's in-hand grenade is destroyed,
        // not launched; the host mints the real missile and relays its id back.
        mgr->send_to_host_reliable(XrrMsgType::PLAYER_GRENADE_THROW, w.buf);
    }
}

void xrr_send_grenade_throw(u32 thrower_id, u32 grenade_id, pcstr section)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->mirrors().is_mirror(u16(thrower_id))) return;
    CObject* obj = Level().Objects.net_Find(thrower_id);
    CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
    if (!st) return;
    const Fvector origin = st->computed_throw_position();
    const Fvector vel    = st->throw_velocity();

    XrrWriter w;
    w.w_u16(static_cast<u16>(thrower_id));
    w.w_u32(grenade_id);
    w.w_str(section);
    w.w_vec3(origin);
    w.w_vec3(vel);
    mgr->send_rpc_all(XrrMsgType::GRENADE_THROW, w.buf);

    // The 1 Hz proximity scan would miss most of a ~3.5 s flight.
    if (grenade_id != 0)
        mgr->phys_broadcast().mark_interesting(u16(grenade_id));
}

void xrr_on_missile_destroy(u16 local_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    mgr->phys_broadcast().on_object_destroyed(local_id);
}
