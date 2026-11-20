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
                           [netid](const PeerInfo& info) { return info.netid == netid; });
    if (it != m_peers.end())
        m_peers.erase(it);
}

XrrPlayerManager::PeerInfo* XrrPlayerManager::find(u64 netid)
{
    for (PeerInfo& info : m_peers)
        if (info.netid == netid) return &info;
    return nullptr;
}

const XrrPlayerManager::PeerInfo* XrrPlayerManager::find(u64 netid) const
{
    return const_cast<XrrPlayerManager*>(this)->find(netid);
}

static bool stage_ready(XrrPeerStage stage) { return stage == XrrPeerStage::Ready || stage == XrrPeerStage::Live; }
static bool stage_live (XrrPeerStage stage) { return stage == XrrPeerStage::LiveUnready || stage == XrrPeerStage::Live; }

void XrrPlayerManager::enter(PeerInfo& info, XrrPeerStage next, pcstr why)
{
    using Stage = XrrPeerStage;
    static constexpr pcstr names[] = { "Joining", "Ready", "LiveUnready", "Live" };
    static constexpr struct { Stage from, to; } legal_edges[] = {
        { Stage::Joining,     Stage::Ready       },
        { Stage::LiveUnready, Stage::Live        },
        { Stage::Joining,     Stage::LiveUnready },
        { Stage::Ready,       Stage::Live        },
        { Stage::Ready,       Stage::Joining     },
        { Stage::LiveUnready, Stage::Joining     },
        { Stage::Live,        Stage::Joining     },
    };
    bool legal = false;
    for (const auto& entry : legal_edges)
        legal |= entry.from == info.stage && entry.to == next;
    string64 machine;
    xr_sprintf(machine, "peer %llu", info.netid);
    xrr_phase_log(machine, names[(u8)info.stage], names[(u8)next], why, legal);
    info.stage = next;
}

void XrrPlayerManager::rename_peer(u64 netid, pcstr new_nickname)
{
    if (!new_nickname || !new_nickname[0]) return;
    for (auto& info : m_peers)
        if (info.netid == netid) { info.nickname = new_nickname; return; }
}

const xr_string& XrrPlayerManager::peer_nickname(u64 netid) const
{
    static const xr_string none;
    for (const auto& info : m_peers)
        if (info.netid == netid) return info.nickname;
    return none;
}

xr_string XrrPlayerManager::peer_nickname_by_conn(HSteamNetConnection conn) const
{
    for (const auto& info : m_peers)
        if (info.conn == conn) return info.nickname;
    return {};
}

u64 XrrPlayerManager::netid_by_conn(HSteamNetConnection conn) const
{
    for (const auto& info : m_peers)
        if (info.conn == conn) return info.netid;
    return 0;
}

HSteamNetConnection XrrPlayerManager::conn_by_netid(u64 netid) const
{
    for (const auto& info : m_peers)
        if (info.netid == netid) return info.conn;
    return k_HSteamNetConnection_Invalid;
}

// Join-time sync

bool XrrPlayerManager::sync_join_all(u64 netid, lua_State* L)
{
    PeerInfo* info = find(netid);
    if (!info) return true;
    if (stage_ready(info->stage)) return false;

    enter(*info, info->stage == XrrPeerStage::LiveUnready ? XrrPeerStage::Live : XrrPeerStage::Ready,
          "CLIENT_READY");

    const HSteamNetConnection conn = info->conn;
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
    const PeerInfo* info = find(netid);
    return info && stage_ready(info->stage);
}

void XrrPlayerManager::mark_departing(u64 netid)
{
    for (PeerInfo& info : m_peers)
        if (info.netid == netid) info.departing = true;
}

void XrrPlayerManager::clear_ready(u64 netid, pcstr why)
{
    PeerInfo* info = find(netid);
    if (info && info->stage != XrrPeerStage::Joining)
        enter(*info, XrrPeerStage::Joining, why);
}

bool XrrPlayerManager::mark_ever_ready(u64 netid)
{
    for (auto& info : m_peers)
        if (info.netid == netid)
        {
            const bool first = !info.ever_ready;
            info.ever_ready = true;
            return first;
        }
    return false;
}

bool XrrPlayerManager::was_ever_ready(u64 netid) const
{
    for (const auto& info : m_peers)
        if (info.netid == netid) return info.ever_ready;
    return false;
}

void XrrPlayerManager::subscribe_world(u64 netid)
{
    if (PeerInfo* info = find(netid)) info->world = true;
}

void XrrPlayerManager::clear_world(u64 netid)
{
    if (PeerInfo* info = find(netid)) info->world = false;
}

bool XrrPlayerManager::is_world_reachable(u64 netid) const
{
    const PeerInfo* info = find(netid);
    return info && (stage_ready(info->stage) || info->world);
}

void XrrPlayerManager::mark_live(u64 netid)
{
    PeerInfo* info = find(netid);
    if (!info || stage_live(info->stage)) return;
    if (info->stage == XrrPeerStage::Ready)
        enter(*info, XrrPeerStage::Live, "PEER_LIVE");
    else
        enter(*info, XrrPeerStage::LiveUnready, "PEER_LIVE before CLIENT_READY");
}

bool XrrPlayerManager::is_live(u64 netid) const
{
    const PeerInfo* info = find(netid);
    return info && stage_live(info->stage);
}

void XrrPlayerManager::begin_report_discard(u64 netid)
{
    PeerInfo* info = find(netid);
    if (!info || info->discarding) return;
    info->discarding      = true;
    info->discard_dropped = 0;
}

bool XrrPlayerManager::discards_reports(u64 netid) const
{
    const PeerInfo* info = find(netid);
    return info && info->discarding;
}

bool XrrPlayerManager::drop_report(u64 netid)
{
    PeerInfo* info = find(netid);
    if (!info || !info->discarding) return false;
    ++info->discard_dropped;
    return true;
}

bool XrrPlayerManager::end_report_discard(u64 netid, u32& dropped)
{
    PeerInfo* info = find(netid);
    if (!info || !info->discarding) return false;
    dropped       = info->discard_dropped;
    info->discarding = false;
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

bool xrr_sent_by(const XrrUp& up, u64 claimed, pcstr what)
{
    if (up.sender == claimed) return true;
    Msg("![xrRazom] %s refused: names %llu, sent by %llu", what, claimed, up.sender);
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
    Fsphere sphere;
    sphere.P = pos;
    sphere.R = EPS_L;
    return zone->inside(sphere);
}

bool xrr_players_any_inside(u16 zone_id)
{
    const XrrHost* host = hosting_in_level();
    if (!host) return false;
    const CSpaceRestrictor* zone = find_zone(zone_id);
    if (!zone) return false;

    return !visit_alive_players(&host->net, [zone](const Fvector& player_pos) { return !zone_contains(zone, player_pos); });
}

bool xrr_players_all_inside(u16 zone_id)
{
    const XrrHost* host = hosting_in_level();
    if (!host) return false;
    const CSpaceRestrictor* zone = find_zone(zone_id);
    if (!zone) return false;

    u32 alive = 0;
    const bool none_outside = visit_alive_players(&host->net,[zone, &alive](const Fvector& player_pos) {
        ++alive;
        return zone_contains(zone, player_pos);
    });
    return none_outside && alive > 0;
}

float xrr_players_nearest_dist_sq(const Fvector& pos)
{
    float best = flt_max;
    if (!g_pGameLevel) return best;
    const XrrNetManager* mgr = XrrNetManager::instance();

    visit_alive_players(mgr, [&pos, &best](const Fvector& player_pos) {
        const float dist_sq = pos.distance_to_sqr(player_pos);
        if (dist_sq < best) best = dist_sq;
        return true;
    });
    return best;
}
