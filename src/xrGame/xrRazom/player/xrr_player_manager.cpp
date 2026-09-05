#include "stdafx.h"
#include "pch_script.h"
#include "xrr_player_manager.h"
#include "../sync/xrr_join_sync.h"
#include "../sync/xrr_world_mdata.h"
#include "../sync/xrr_squad_sync.h"
#include "../sync/xrr_wounded.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "xrr_peer_data.h"
#include <algorithm>

// ── Peer registry ─────────────────────────────────────────────────────────────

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

    auto rit = std::find(m_ready_peers.begin(), m_ready_peers.end(), netid);
    if (rit != m_ready_peers.end())
        m_ready_peers.erase(rit);
}

void XrrPlayerManager::rename_peer(u64 netid, pcstr new_nickname)
{
    if (!new_nickname || !new_nickname[0]) return;
    for (auto& p : m_peers)
        if (p.netid == netid) { p.nickname = new_nickname; return; }
}

xr_string XrrPlayerManager::peer_nickname(u64 netid) const
{
    for (const auto& p : m_peers)
        if (p.netid == netid) return p.nickname;
    return {};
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

// The debt lives on PeerInfo, so remove_peer and reset() drop it with the entry.
void XrrPlayerManager::mark_snapshot_owed(u64 netid)
{
    for (auto& p : m_peers)
        if (p.netid == netid) { p.snapshot_owed = true; return; }
}

bool XrrPlayerManager::take_snapshot_owed(u64 netid)
{
    for (auto& p : m_peers)
        if (p.netid == netid)
        {
            const bool owed = p.snapshot_owed;
            p.snapshot_owed = false;
            return owed;
        }
    return false;
}

// ── Targeted in-session sync ──────────────────────────────────────────────────

static HSteamNetConnection find_conn(const xr_vector<XrrPlayerManager::PeerInfo>& peers, u64 netid)
{
    for (const auto& p : peers)
        if (p.netid == netid) return p.conn;
    return k_HSteamNetConnection_Invalid;
}

void XrrPlayerManager::sync_task_with(u64 netid, pcstr task, u32 giver_id, u16 stage)
{
    HSteamNetConnection conn = find_conn(m_peers, netid);
    if (conn == k_HSteamNetConnection_Invalid) return;
    XrrWriter w;
    w.w_u64(netid);
    w.w_str(task);
    w.w_u32(giver_id);
    w.w_u16(stage);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::TASK_SYNC_WITH, w.buf);
}

// ── Join-time sync ────────────────────────────────────────────────────────────

bool XrrPlayerManager::sync_join_all(u64 netid, lua_State* L)
{
    for (u64 id : m_ready_peers)
        if (id == netid) return false;

    m_ready_peers.push_back(netid);

    HSteamNetConnection conn = find_conn(m_peers, netid);
    if (conn == k_HSteamNetConnection_Invalid) return true;

    // Phase A — map spots and task state, drained ahead of the peer's dispatch
    // gate. The actor-scoped snapshot is NOT here: it rides behind LOAD_LEVEL
    // (xrr_net_send_level.cpp) or, when the host had no actor at that send, is
    // paid just above by handle_client_ready — either way ahead of this, and
    // ahead of the peer's first update, which Phase A never was
    // (docs/plans/xrr_actor_state_before_first_update.md).
    XrrJoinSync::tasks        (conn, netid, L);
    // The host's own world m_data goes the other way — on the wire in Phase A,
    // but dispatched only after the peer's first update, so it lands on the
    // m_data the level load leaves behind (see is_join_flow_candidate).
    xrr_world_mdata_send_join(conn, L);
    XrrJoinSync::role_markers (conn, netid, L);

    // Gate-open sentinel: empty payload, marks end of Phase A.
    Msg("[xrRazom] HOST: sending JOIN_PRE_COMPLETE to peer %llu", netid);
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_PRE_COMPLETE, xr_vector<u8>{});

    // Phase B — streams into a running world after the peer's first-update
    // gate has opened. These touch global tables and alife objects but do not
    // feed first_update.
    // Dead-statics reconcile first: frees the ghost-static ids before the
    // sweeps below try to adopt into them (same reliable stream → processed
    // in order; the handler releases synchronously).
    XrrJoinSync::static_live_set(conn, netid);
    XrrJoinSync::difficulty    (conn, netid, L);
    XrrJoinSync::time_sync    (conn, netid);
    XrrJoinSync::weather_sync (conn, netid);
    // After time_sync: the peer's clock is fast-forwarded, so emission() can
    // reconstruct inited_time = now − elapsed and resume a mid-surge in phase.
    XrrJoinSync::emission     (conn, netid, L);
    XrrJoinSync::stash_spots    (conn, netid, L);
    // Squad registry: full snapshot on first join, delta-only catch-up on a
    // level-transition re-join (Phase B — peer-local state, doesn't feed the
    // first-update gate).
    XrrSquadSync::emit_join_bulk(conn, netid);
    XrrJoinSync::interactables  (conn, netid, L);
    XrrJoinSync::anomaly_zones  (conn, netid, L);
    XrrJoinSync::torrid_zones   (conn, netid);
    XrrJoinSync::zone_states    (conn, netid);
    XrrJoinSync::containers     (conn, netid);
    XrrJoinSync::traders        (conn, netid);
    XrrJoinSync::world_items       (conn, netid);
    XrrJoinSync::explosives_auth   (conn, netid);
    XrrJoinSync::helis             (conn, netid);
    XrrJoinSync::artifact_paths    (conn, netid, L);
    XrrJoinSync::destroyed_objects  (conn, netid);
    XrrJoinSync::physics_objects    (conn, netid);
    XrrJoinSync::telekinesis_objects(conn, netid);
    XrrJoinSync::achievements       (conn, netid, L);
    XrrJoinSync::routes             (conn, netid, L);
    XrrJoinSync::encyclopedia       (conn, netid, L);
    // No wounded seed: it rides every player's PLAYER_STATE as an absolute bit,
    // so a joiner converges on the first delta without one.
    return true;
}

bool XrrPlayerManager::is_ready(u64 netid) const
{
    for (u64 id : m_ready_peers)
        if (id == netid) return true;
    return false;
}

void XrrPlayerManager::clear_ready(u64 netid)
{
    auto it = std::find(m_ready_peers.begin(), m_ready_peers.end(), netid);
    if (it != m_ready_peers.end())
        m_ready_peers.erase(it);
}

void XrrPlayerManager::reset()
{
    m_peers.clear();
    m_ready_peers.clear();
}

PeerPlayerData* xrr_peer_data_for_conn(XrrNetManager* mgr, HSteamNetConnection conn, u64* out_netid)
{
    if (out_netid) *out_netid = 0;
    if (!mgr) return nullptr;
    const u64 netid = mgr->get_player_manager()->netid_by_conn(conn);
    if (netid == 0) return nullptr;
    if (out_netid) *out_netid = netid;
    const xr_string nick = mgr->get_player_manager()->peer_nickname(netid);
    return mgr->peer_db().find(nick.c_str());
}

PeerPlayerData* xrr_peer_data_for_proxy(u32 proxy_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return nullptr;
    const u64 netid = mgr->dummies().peer_netid(proxy_id);
    if (netid == 0) return nullptr;
    const xr_string nick = mgr->get_player_manager()->peer_nickname(netid);
    return mgr->peer_db().find(nick.c_str());
}
