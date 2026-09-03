#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_physics_sync.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "ai/stalker/ai_stalker.h"

// ── Grenade throw send ────────────────────────────────────────────────────────
// NPC path: host → all peers (mirror grenade attached to mirror stalker).
// Player path: peer → host → all peers INCLUDING the thrower; the host fires
// immediately on its own throw without a round-trip.
//
// Wire carries the host's flying-missile id, which every receiver adopts at
// mint, so the missile is the same number everywhere: physics-sync
// (PHYS_STATE_BULK) and host-authoritative trajectories — telekinesis lift and
// release included — replicate through the standard kinematic-prop pipeline
// with no translation anywhere.

// Engine-bridge free function — called from CMissile::Throw.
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
        // Host's own actor-throw: grenade_id is already canonical and the
        // missile is already flying locally.  Peers adopt it from this payload.
        mgr->send_rpc_all(XrrMsgType::PLAYER_GRENADE_THROW, w.buf);
        if (grenade_id != 0)
            mgr->phys_broadcast().mark_interesting(u16(grenade_id));
    }
    else
    {
        // Peer's own throw: an announcement, not a fact.  The in-hand fake this
        // grenade_id names is being destroyed rather than launched (see
        // CMissile::Throw), so the field is vestigial — the host mints the one
        // missile and relays its id back here like it does to everyone else.
        mgr->send_to_host_reliable(XrrMsgType::PLAYER_GRENADE_THROW, w.buf);
    }
}

// Engine-bridge free function — called from CMissile::Throw via xrr_engine_bridge.h
void xrr_send_grenade_throw(u32 thrower_id, u32 grenade_id, pcstr section)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;  // session gate — no solo work
    if (mgr->mirrors().is_mirror(u16(thrower_id))) return;  // skip mirrors
    CObject* obj = Level().Objects.net_Find(thrower_id);
    CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
    if (!st) return;
    // Computed origin + velocity are already valid from the host AI throw
    // decision. Peer uses them directly; no recompute on the mirror stalker.
    const Fvector origin = st->computed_throw_position();
    const Fvector vel    = st->throw_velocity();

    XrrWriter w;
    w.w_u16(static_cast<u16>(thrower_id));   // throwing mirror
    w.w_u32(grenade_id);                     // grenade entity id (item-map, unchanged)
    w.w_str(section);
    w.w_f32(origin.x); w.w_f32(origin.y); w.w_f32(origin.z);
    w.w_f32(vel.x);    w.w_f32(vel.y);    w.w_f32(vel.z);
    mgr->send_rpc_all(XrrMsgType::GRENADE_THROW, w.buf);

    // Kick PHYS_STATE_BULK immediately — without this the 1 Hz proximity scan
    // would miss the entire ~3.5 s grenade flight on the broadcast side.
    if (grenade_id != 0)
        mgr->phys_broadcast().mark_interesting(u16(grenade_id));
}

// Engine-bridge free function — called from CMissile::net_Destroy.  Drops
// phys_broadcast tracking entries so the broadcast loop stops trying to read
// the now-destroyed object's SPHNetState.
void xrr_on_missile_destroy(u16 local_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    mgr->phys_broadcast().on_object_destroyed(local_id);
}
