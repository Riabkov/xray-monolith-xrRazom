#include "stdafx.h"
#include "pch_script.h"
#include "xrr_zone_state_sync.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../../CustomZone.h"
#include "Level.h"
#include "../../../xrEngine/xr_object_list.h"
#include "xrMessages.h"
#include <cstring>

namespace
{

struct PendingState
{
    u8  state;
    u32 crc;
};

// Last writer wins: the reliable stream keeps the host's order. No TTL; the
// spawn, release or level change retires every entry.
xr_map<u16, PendingState> s_pending;

// The vanilla MP client door, so subclass virtuals run too. Re-applying the
// same state is harmless: Enable/Disable check IsEnabled().
void apply_state(CCustomZone* zone, u8 state)
{
    NET_Packet P;
    P.write_start();
    P.read_start();
    P.w_u8(state);
    zone->OnEvent(P, GE_ZONE_STATE_CHANGE);
}

}   // namespace

u32 XrrZoneStateSync::section_crc(pcstr section)
{
    if (!section || !*section) return 0;
    return crc32(section, static_cast<u32>(std::strlen(section)));
}

void XrrZoneStateSync::handle(XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (mgr->is_host())
    {
        Msg("![xrRazom][zonestate] ZONE_STATE reached a host — dropped");
        return;
    }
    if (!g_pGameLevel) return;

    const u16 n = rd.r_u16();
    for (u16 i = 0; i < n && rd.good(); ++i)
    {
        const u16 id    = rd.r_u16();
        const u8  state = rd.r_u8();
        const u32 crc   = rd.r_u32();
        if (!rd.good()) break;

        CCustomZone* zone = smart_cast<CCustomZone*>(Level().Objects.net_Find(id));
        if (!zone)
        {
            s_pending[id] = { state, crc };
            Msg("[xrRazom][zonestate] queued id=%u state=%u (offline)", u32(id), u32(state));
            continue;
        }
        if (section_crc(zone->cNameSect().c_str()) != crc)
        {
            // Not the zone the host meant; ours may still arrive behind a release.
            s_pending[id] = { state, crc };
            Msg("![xrRazom][zonestate] id=%u section crc mismatch (local=%s) — queued",
                u32(id), zone->cNameSect().c_str());
            continue;
        }

        apply_state(zone, state);
    }
}

void XrrZoneStateSync::apply_pending(CGameObject* obj)
{
    if (s_pending.empty() || !obj) return;

    const u16 id = obj->ID();
    auto it = s_pending.find(id);
    if (it == s_pending.end()) return;

    // One shot either way: re-minting this id goes through a release, which
    // forgets the entry, so a state that doesn't fit this object never will.
    const PendingState entry = it->second;
    s_pending.erase(it);

    CCustomZone* zone = smart_cast<CCustomZone*>(obj);
    if (!zone || section_crc(obj->cNameSect().c_str()) != entry.crc)
    {
        Msg("![xrRazom][zonestate] id=%u section crc mismatch (spawned as %s) — skipped",
            u32(id), obj->cNameSect().c_str());
        return;
    }

    apply_state(zone, entry.state);
    Msg("[xrRazom][zonestate] apply id=%u state=%u (on spawn)", u32(id), u32(entry.state));
}

void XrrZoneStateSync::forget(u16 id)
{
    s_pending.erase(id);
}

void XrrZoneStateSync::reset()
{
    s_pending.clear();
}

// Engine bridge

bool xrr_zone_state_is_remote()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && !mgr->is_host() && mgr->is_session_active();
}

void xrr_on_zone_state_switch(CGameObject* zone, u8 old_state, u8 new_state)
{
    if (old_state == new_state) return;
    if (!zone) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr)                     return;
    if (!mgr->is_host())          return;
    if (!mgr->has_active_peers()) return;

    XrrWriter w;
    w.w_u16(1);
    w.w_u16(zone->ID());
    w.w_u8(new_state);
    w.w_u32(XrrZoneStateSync::section_crc(zone->cNameSect().c_str()));
    mgr->send_rpc_all(XrrMsgType::ZONE_STATE, w.buf);
}
