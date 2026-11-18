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
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_phase.h"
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
}

XrrPlayerManager::PeerInfo* XrrPlayerManager::find(u64 netid)
{
    for (PeerInfo& p : m_peers)
        if (p.netid == netid) return &p;
    return nullptr;
}

const XrrPlayerManager::PeerInfo* XrrPlayerManager::find(u64 netid) const
{
    return const_cast<XrrPlayerManager*>(this)->find(netid);
}

static bool stage_ready(XrrPeerStage s) { return s == XrrPeerStage::Ready || s == XrrPeerStage::Live; }
static bool stage_live (XrrPeerStage s) { return s == XrrPeerStage::LiveUnready || s == XrrPeerStage::Live; }

void XrrPlayerManager::enter(PeerInfo& p, XrrPeerStage next, pcstr why)
{
    using S = XrrPeerStage;
    static constexpr pcstr names[] = { "Joining", "Ready", "LiveUnready", "Live" };
    static constexpr struct { S from, to; } legal_edges[] = {
        { S::Joining,     S::Ready       },
        { S::LiveUnready, S::Live        },
        { S::Joining,     S::LiveUnready },
        { S::Ready,       S::Live        },
        { S::Ready,       S::Joining     },
        { S::LiveUnready, S::Joining     },
        { S::Live,        S::Joining     },
    };
    bool legal = false;
    for (const auto& e : legal_edges)
        legal |= e.from == p.stage && e.to == next;
    string64 machine;
    xr_sprintf(machine, "peer %llu", p.netid);
    xrr_phase_log(machine, names[(u8)p.stage], names[(u8)next], why, legal);
    p.stage = next;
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

HSteamNetConnection XrrPlayerManager::conn_by_netid(u64 netid) const
{
    for (const auto& p : m_peers)
        if (p.netid == netid) return p.conn;
    return k_HSteamNetConnection_Invalid;
}

// Join-time sync

bool XrrPlayerManager::sync_join_all(u64 netid, lua_State* L)
{
    PeerInfo* p = find(netid);
    if (!p) return true;
    if (stage_ready(p->stage)) return false;

    enter(*p, p->stage == XrrPeerStage::LiveUnready ? XrrPeerStage::Live : XrrPeerStage::Ready,
          "CLIENT_READY");

    const HSteamNetConnection conn = p->conn;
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
    const PeerInfo* p = find(netid);
    return p && stage_ready(p->stage);
}

void XrrPlayerManager::mark_departing(u64 netid)
{
    for (PeerInfo& p : m_peers)
        if (p.netid == netid) p.departing = true;
}

void XrrPlayerManager::clear_ready(u64 netid, pcstr why)
{
    PeerInfo* p = find(netid);
    if (p && p->stage != XrrPeerStage::Joining)
        enter(*p, XrrPeerStage::Joining, why);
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
    if (PeerInfo* p = find(netid)) p->world = true;
}

void XrrPlayerManager::clear_world(u64 netid)
{
    if (PeerInfo* p = find(netid)) p->world = false;
}

bool XrrPlayerManager::is_world_reachable(u64 netid) const
{
    const PeerInfo* p = find(netid);
    return p && (stage_ready(p->stage) || p->world);
}

void XrrPlayerManager::mark_live(u64 netid)
{
    PeerInfo* p = find(netid);
    if (!p || stage_live(p->stage)) return;
    if (p->stage == XrrPeerStage::Ready)
        enter(*p, XrrPeerStage::Live, "PEER_LIVE");
    else
        enter(*p, XrrPeerStage::LiveUnready, "PEER_LIVE before CLIENT_READY");
}

bool XrrPlayerManager::is_live(u64 netid) const
{
    const PeerInfo* p = find(netid);
    return p && stage_live(p->stage);
}

void XrrPlayerManager::begin_report_discard(u64 netid)
{
    PeerInfo* p = find(netid);
    if (!p || p->discarding) return;
    p->discarding      = true;
    p->discard_dropped = 0;
}

bool XrrPlayerManager::discards_reports(u64 netid) const
{
    const PeerInfo* p = find(netid);
    return p && p->discarding;
}

bool XrrPlayerManager::drop_report(u64 netid)
{
    PeerInfo* p = find(netid);
    if (!p || !p->discarding) return false;
    ++p->discard_dropped;
    return true;
}

bool XrrPlayerManager::end_report_discard(u64 netid, u32& dropped)
{
    PeerInfo* p = find(netid);
    if (!p || !p->discarding) return false;
    dropped       = p->discard_dropped;
    p->discarding = false;
    return true;
}

void XrrPlayerManager::reset()
{
    m_peers.clear();
}

PeerPlayerData* xrr_peer_data_for(XrrHost& host, u64 sender, u64* out_netid)
{
    if (out_netid) *out_netid = 0;
    if (host.net.get_player_manager()->drop_report(sender)) return nullptr;
    if (out_netid) *out_netid = sender;
    const xr_string nick = host.net.get_player_manager()->peer_nickname(sender);
    return host.net.peer_db().find(nick.c_str());
}

bool xrr_sent_by(const XrrUp& c, u64 claimed, pcstr what)
{
    if (c.sender == claimed) return true;
    Msg("![xrRazom] %s refused: names %llu, sent by %llu", what, claimed, c.sender);
    return false;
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
