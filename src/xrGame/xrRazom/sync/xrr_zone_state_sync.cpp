#include "stdafx.h"
#include "pch_script.h"
#include "xrr_zone_state_sync.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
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

struct PeerZoneStateObjectsState
{
    // Last writer wins: the reliable stream keeps the host's order. No TTL; the
    // spawn, release or level unload retires every entry.
    xr_map<u16, PendingState> pending;
};
XrrPerObjects<PeerZoneStateObjectsState> s_peer_objects;

// The vanilla MP client door, so subclass virtuals run too. Re-applying the
// same state is harmless: Enable/Disable check IsEnabled().
void apply_state(CCustomZone* zone, u8 state)
{
    NET_Packet packet;
    packet.write_start();
    packet.read_start();
    packet.w_u8(state);
    zone->OnEvent(packet, GE_ZONE_STATE_CHANGE);
}

}   // namespace

u32 XrrZoneStateSync::section_crc(pcstr section)
{
    if (!section || !*section) return 0;
    return crc32(section, static_cast<u32>(std::strlen(section)));
}

void XrrZoneStateSync::handle(XrrReader& rd)
{
    if (!g_pGameLevel) return;

    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const u16 id    = rd.r_u16();
        const u8  state = rd.r_u8();
        const u32 crc   = rd.r_u32();
        if (!rd.good()) break;

        CCustomZone* zone = smart_cast<CCustomZone*>(Level().Objects.net_Find(id));
        if (!zone)
        {
            s_peer_objects->pending[id] = { state, crc };
            Msg("[xrRazom][zonestate] queued id=%u state=%u (offline)", u32(id), u32(state));
            continue;
        }
        if (section_crc(zone->cNameSect().c_str()) != crc)
        {
            // Not the zone the host meant; ours may still arrive behind a release.
            s_peer_objects->pending[id] = { state, crc };
            Msg("![xrRazom][zonestate] id=%u section crc mismatch (local=%s) — queued",
                u32(id), zone->cNameSect().c_str());
            continue;
        }

        apply_state(zone, state);
    }
}

void XrrZoneStateSync::apply_pending(CGameObject* obj)
{
    xr_map<u16, PendingState>& pending = s_peer_objects->pending;
    if (pending.empty() || !obj) return;

    const u16 id = obj->ID();
    auto it = pending.find(id);
    if (it == pending.end()) return;

    // One shot either way: re-minting this id goes through a release, which
    // forgets the entry, so a state that doesn't fit this object never will.
    const PendingState entry = it->second;
    pending.erase(it);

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
    s_peer_objects->pending.erase(id);
}

// Engine bridge

void xrr_on_zone_state_switch(CGameObject* zone, u8 old_state, u8 new_state)
{
    if (old_state == new_state) return;
    if (!zone) return;

    XrrHost* host = xrr_host();
    if (!host)                         return;
    if (!host->net.has_active_peers()) return;

    XrrWriter writer;
    writer.w_u16(1);
    writer.w_u16(zone->ID());
    writer.w_u8(new_state);
    writer.w_u32(XrrZoneStateSync::section_crc(zone->cNameSect().c_str()));
    host->net.send_rpc_all(XrrMsgType::ZONE_STATE, writer.buf);
}
