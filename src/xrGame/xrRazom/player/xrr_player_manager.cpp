#include "stdafx.h"
#include "pch_script.h"
#include "xrr_player_manager.h"
#include "../sync/xrr_join_sync.h"
#include "../sync/xrr_world_mdata.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_map_mark_sync.h"
#include "xrr_player_roster.h"
#include "../sync/xrr_wounded.h"
#include "../sync/xrr_vehicle_sync.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_roles.h"
#include "xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "space_restrictor.h"
#include "../../xrEngine/xr_object_list.h"
#include <algorithm>

// Peer registry

void XrrPlayerManager::add_peer(u64 netid, HSteamNetConnection conn, pcstr nickname)
{
    m_peers.push_back({ netid, conn, nickname ? nickname : "" });
}

void XrrPlayerManager::remove_peer(u64 netid)
{
    auto it = std::find_if(m_peers.begin(), m_peers.end(),
                           [netid](const PeerInfo& p) { return p.netid == netid; });
    if (it != m_peers.end())
        m_peers.erase(it);

    clear_ready(netid);
    clear_world(netid);
    u32 dropped = 0;
    end_report_discard(netid, dropped);
}

void XrrPlayerManager::rename_peer(u64 netid, pcstr new_nickname)
{
    if (!new_nickname || !new_nickname[0]) return;
    for (auto& p : m_peers)
        if (p.netid == netid) { p.nickname = new_nickname; return; }
}

const xr_string& XrrPlayerManager::peer_nickname(u64 netid) const
{
    static const xr_string none;
    for (const auto& p : m_peers)
        if (p.netid == netid) return p.nickname;
    return none;
}

xr_string XrrPlayerManager::peer_nickname_by_conn(HSteamNetConnection conn) const
{
    for (const auto& p : m_peers)
        if (p.conn == conn) return p.nickname;
    return {};
}

u64 XrrPlayerManager::netid_by_conn(HSteamNetConnection conn) const
{
    for (const auto& p : m_peers)
        if (p.conn == conn) return p.netid;
    return 0;
}

bool XrrPlayerManager::sent_by(HSteamNetConnection conn, u64 claimed, pcstr what) const
{
    const u64 actual = netid_by_conn(conn);
    if (actual && actual == claimed) return true;
    Msg("![xrRazom] %s refused: names %llu, sent by %llu", what, claimed, actual);
    return false;
}

HSteamNetConnection XrrPlayerManager::conn_by_netid(u64 netid) const
{
    for (const auto& p : m_peers)
        if (p.netid == netid) return p.conn;
    return k_HSteamNetConnection_Invalid;
}

// Join-time sync

bool XrrPlayerManager::sync_join_all(u64 netid, lua_State* L)
{
    for (u64 id : m_ready_peers)
        if (id == netid) return false;

    m_ready_peers.push_back(netid);

    HSteamNetConnection conn = conn_by_netid(netid);
    if (conn == k_HSteamNetConnection_Invalid) return true;

    // Phase A, drained ahead of the peer's dispatch gate. Actor-scoped state is
    // not here: it must land before the peer's first update, which Phase A doesn't.
    XrrJoinSync::tasks        (conn, netid, L);
    // Sent in Phase A but dispatched only after the peer's first update, so it
    // lands on the m_data the level load leaves behind.
    xrr_world_mdata_send_join(conn, L);
    XrrJoinSync::role_markers (conn, netid);

    // Gate-open sentinel: ends Phase A.
    Msg("[xrRazom] HOST: sending JOIN_PRE_COMPLETE to peer %llu", netid);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_PRE_COMPLETE, xr_vector<u8>{});

    // Phase B.
    XrrJoinSync::difficulty    (conn, netid, L);
    XrrJoinSync::time_sync    (conn, netid);
    XrrJoinSync::weather_sync (conn, netid);
    // After time_sync: emission() reconstructs inited_time = now − elapsed.
    XrrJoinSync::emission     (conn, netid, L);
    XrrJoinSync::stash_spots  (conn, netid);
    XrrSquadSync::emit_join_bulk(conn, netid);
    xrr_map_mark_send_snapshot(XrrNetManager::get(), conn);
    xrr_player_roster_on_join(XrrNetManager::get(), netid);
    xrr_map_focus_send_join(XrrNetManager::get(), conn);
    XrrJoinSync::interactables  (conn, netid, L);
    XrrJoinSync::zone_states    (conn, netid);
    // After zone_states: enabling a torrid zone restarts its animator.
    XrrJoinSync::torrid_zones   (conn, netid);
    XrrJoinSync::player_items      (conn, netid);
    xrr_vehicle_send_join(conn);
    XrrJoinSync::artifact_paths    (conn, netid, L);
    XrrJoinSync::destroyed_objects  (conn, netid);
    XrrJoinSync::telekinesis_objects(conn, netid);
    XrrJoinSync::achievements       (conn, netid, L);
    XrrJoinSync::routes             (conn, netid, L);
    XrrJoinSync::encyclopedia       (conn, netid, L);
    return true;
}

bool XrrPlayerManager::is_ready(u64 netid) const
{
    for (u64 id : m_ready_peers)
        if (id == netid) return true;
    return false;
}

void XrrPlayerManager::mark_departing(u64 netid)
{
    for (PeerInfo& p : m_peers)
        if (p.netid == netid) p.departing = true;
}

void XrrPlayerManager::clear_ready(u64 netid)
{
    auto it = std::find(m_ready_peers.begin(), m_ready_peers.end(), netid);
    if (it != m_ready_peers.end())
        m_ready_peers.erase(it);
    auto lit = std::find(m_live_peers.begin(), m_live_peers.end(), netid);
    if (lit != m_live_peers.end())
        m_live_peers.erase(lit);
}

bool XrrPlayerManager::mark_ever_ready(u64 netid)
{
    for (auto& p : m_peers)
        if (p.netid == netid)
        {
            const bool first = !p.ever_ready;
            p.ever_ready = true;
            return first;
        }
    return false;
}

bool XrrPlayerManager::was_ever_ready(u64 netid) const
{
    for (const auto& p : m_peers)
        if (p.netid == netid) return p.ever_ready;
    return false;
}

void XrrPlayerManager::subscribe_world(u64 netid)
{
    if (std::find(m_world_peers.begin(), m_world_peers.end(), netid) == m_world_peers.end())
        m_world_peers.push_back(netid);
}

void XrrPlayerManager::clear_world(u64 netid)
{
    auto it = std::find(m_world_peers.begin(), m_world_peers.end(), netid);
    if (it != m_world_peers.end())
        m_world_peers.erase(it);
}

bool XrrPlayerManager::is_world_reachable(u64 netid) const
{
    if (is_ready(netid)) return true;
    for (u64 id : m_world_peers)
        if (id == netid) return true;
    return false;
}

void XrrPlayerManager::mark_live(u64 netid)
{
    if (!is_live(netid)) m_live_peers.push_back(netid);
}

bool XrrPlayerManager::is_live(u64 netid) const
{
    for (u64 id : m_live_peers)
        if (id == netid) return true;
    return false;
}

void XrrPlayerManager::begin_report_discard(u64 netid)
{
    if (!discards_reports(netid))
        m_report_discard.push_back({ netid, 0 });
}

bool XrrPlayerManager::discards_reports(u64 netid) const
{
    for (const ReportDiscard& d : m_report_discard)
        if (d.netid == netid) return true;
    return false;
}

bool XrrPlayerManager::drop_report(u64 netid)
{
    for (ReportDiscard& d : m_report_discard)
        if (d.netid == netid) { ++d.dropped; return true; }
    return false;
}

bool XrrPlayerManager::end_report_discard(u64 netid, u32& dropped)
{
    auto it = std::find_if(m_report_discard.begin(), m_report_discard.end(),
                           [netid](const ReportDiscard& d) { return d.netid == netid; });
    if (it == m_report_discard.end()) return false;
    dropped = it->dropped;
    m_report_discard.erase(it);
    return true;
}

void XrrPlayerManager::reset()
{
    m_peers.clear();
    m_ready_peers.clear();
    m_world_peers.clear();
    m_live_peers.clear();
    m_report_discard.clear();
}

PeerPlayerData* xrr_peer_data_for_conn(XrrNetManager* mgr, HSteamNetConnection conn, u64* out_netid)
{
    if (out_netid) *out_netid = 0;
    if (!mgr) return nullptr;
    const u64 netid = mgr->get_player_manager()->netid_by_conn(conn);
    if (netid == 0) return nullptr;
    if (mgr->get_player_manager()->drop_report(netid)) return nullptr;
    if (out_netid) *out_netid = netid;
    const xr_string nick = mgr->get_player_manager()->peer_nickname(netid);
    return mgr->peer_db().find(nick.c_str());
}

PeerPlayerData* xrr_peer_data_for_proxy(u32 proxy_id)
{
    XrrHost* const host = xrr_host();
    if (!host) return nullptr;
    const u64 netid = host->net.dummies().peer_netid(proxy_id);
    if (netid == 0) return nullptr;
    const xr_string nick = host->net.get_player_manager()->peer_nickname(netid);
    return host->net.peer_db().find(nick.c_str());
}

// Player positions

static XrrHost* hosting_in_level()
{
    return g_pGameLevel ? xrr_host() : nullptr;
}

// visit(pos) returns false to stop; the result is false when it stopped.
template <class Visit>
static bool visit_alive_players(const XrrNetManager* mgr, Visit visit)
{
    CActor* actor = Actor();
    if (actor && actor->g_Alive() && !visit(actor->Position()))
        return false;

    for (u32 host_id : mgr->dummies().ids())
    {
        CEntityAlive* ea = smart_cast<CEntityAlive*>(Level().Objects.net_Find(static_cast<u16>(host_id)));
        if (ea && ea->g_Alive() && !visit(ea->Position()))
            return false;
    }
    return true;
}

static const CSpaceRestrictor* find_zone(u16 zone_id)
{
    return smart_cast<CSpaceRestrictor*>(Level().Objects.net_Find(zone_id));
}

static bool zone_contains(const CSpaceRestrictor* zone, const Fvector& pos)
{
    Fsphere s;
    s.P = pos;
    s.R = EPS_L;
    return zone->inside(s);
}

bool xrr_players_any_inside(u16 zone_id)
{
    const XrrHost* host = hosting_in_level();
    if (!host) return false;
    const CSpaceRestrictor* zone = find_zone(zone_id);
    if (!zone) return false;

    return !visit_alive_players(&host->net, [zone](const Fvector& p) { return !zone_contains(zone, p); });
}

bool xrr_players_all_inside(u16 zone_id)
{
    const XrrHost* host = hosting_in_level();
    if (!host) return false;
    const CSpaceRestrictor* zone = find_zone(zone_id);
    if (!zone) return false;

    u32 alive = 0;
    const bool none_outside = visit_alive_players(&host->net,[zone, &alive](const Fvector& p) {
        ++alive;
        return zone_contains(zone, p);
    });
    return none_outside && alive > 0;
}

float xrr_players_nearest_dist_sq(const Fvector& pos)
{
    float best = flt_max;
    if (!g_pGameLevel) return best;
    const XrrNetManager* mgr = XrrNetManager::instance();

    visit_alive_players(mgr, [&pos, &best](const Fvector& p) {
        const float d = pos.distance_to_sqr(p);
        if (d < best) best = d;
        return true;
    });
    return best;
}
