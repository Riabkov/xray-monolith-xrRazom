#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../sync/xrr_sync_uid.h"   // xrr_uid_for_host_id (NPC_HIT_PEER attacker)
#include "../sync/xrr_join_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_send_to_peer.h"
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_relation_sync.h"
#include "Level.h"
#include "ai_space.h"
#include "game_graph.h"
#include "script_engine.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_time_manager.h"
#include "inventory_item.h"
#include "PhysicsShellHolder.h"
#include "ai_object_location.h"
#include "Actor.h"
#include <steam/isteamnetworkingsockets.h>
#include "eatable_item.h"
#include "WeaponAmmo.h"
#include "WeaponMagazinedWGrenade.h"

// ── Actor (player) per-shell fire flush (ACTOR_SHOTS) ─────────────────────────
// Drains the local actor's accumulated shells (note_actor_shot, fed by the
// CWeaponMagazined::OnShot hook) once per tick into a single reliable ACTOR_SHOTS.
// Routing mirrors PLAYER_STATE: host fans out to all peers, peer sends to host
// (which relays to the other peers). Reliable + coalesced = exact shell count on
// every proxy, no shot_delta sampling. No-op when nothing fired.
void XrrNetManager::flush_actor_shots()
{
    if (m_pending_actor_shots == 0) return;
    // Coalesced count clamps to u8 (a tick can't realistically fire >255 shells).
    const u8 shells = m_pending_actor_shots > 255u ? u8(255)
                                                   : static_cast<u8>(m_pending_actor_shots);
    m_pending_actor_shots = 0;

    XrrWriter w;
    w.w_u64(get_my_snetid());
    w.w_u8(shells);
    send_up_or_fanout(XrrMsgType::ACTOR_SHOTS, w.buf);
}

// Engine-bridge sender for the consolidated weapon-state edge. The caller
// (CWeapon::SwitchState) has already applied the ParentIsLocalActor + active-item
// + allowlist gate, so this just wraps the wire + routing. Reliable + ordered
// (send_up_or_fanout → the same reliable GNS channel PLAYER_EQUIPPED rides, so
// the equip that draws a weapon and a state edge for it can't reorder).
void xrr_send_local_weapon_state_edge(u8 S, u8 sub_state, u8 ammo_type,
                                      u8 ammo_elapsed, u8 set_next)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_u8(S);
    w.w_u8(sub_state);
    w.w_u8(ammo_type);
    w.w_u8(ammo_elapsed);
    w.w_u8(set_next);
    mgr->send_up_or_fanout(XrrMsgType::WPN_STATE_EDGE, w.buf);
}

// ── Internal send helpers ─────────────────────────────────────────────────────

void XrrNetManager::send_rpc_all(XrrMsgType type, const xr_vector<u8>& payload)
{
    if (m_players.peers().empty()) return;
    xr_vector<HSteamNetConnection> conns;
    conns.reserve(m_players.peers().size());
    for (const auto& p : m_players.peers())
        if (m_players.is_ready(p.netid))
            conns.push_back(p.conn);
    if (conns.empty()) return;
    m_rpc.broadcast_reliable(conns, type, payload);
}

void XrrNetManager::send_rpc_all_unreliable(XrrMsgType type, const xr_vector<u8>& payload)
{
    if (m_players.peers().empty()) return;
    xr_vector<HSteamNetConnection> conns;
    conns.reserve(m_players.peers().size());
    for (const auto& p : m_players.peers())
        if (m_players.is_ready(p.netid))
            conns.push_back(p.conn);
    if (conns.empty()) return;
    m_rpc.broadcast_unreliable(conns, type, payload);
}

void XrrNetManager::send_rpc_to(u64 netid, XrrMsgType type, const xr_vector<u8>& payload)
{
    for (const auto& p : m_players.peers())
    {
        if (p.netid == netid)
        {
            m_rpc.send_reliable(p.conn, type, payload);
            return;
        }
    }
}

void XrrNetManager::send_rpc_to_conn(HSteamNetConnection conn, XrrMsgType type, const xr_vector<u8>& payload)
{
    m_rpc.send_reliable(conn, type, payload);
}

void XrrNetManager::send_rpc_to_conn_unreliable(HSteamNetConnection conn, XrrMsgType type, const xr_vector<u8>& payload)
{
    m_rpc.send_unreliable(conn, type, payload);
}

// Reliable "up or fan out": host broadcasts to all peers, peer sends to host
// (which relays where a relay path exists). Canonical routing for symmetric
// any-originator events.
void XrrNetManager::send_up_or_fanout(XrrMsgType type, const xr_vector<u8>& payload)
{
    if (m_is_host)
        send_rpc_all(type, payload);
    else
        send_to_host_reliable(type, payload);
}

// Any↔any event routing: host re-broadcasts to every peer except the
// originator — locally-originated calls pass Invalid, which matches no peer
// and degenerates to send_rpc_all. A peer's only connection is the host, so
// the originator is irrelevant on that side.
void XrrNetManager::route_any_to_any(XrrMsgType type, const xr_vector<u8>& payload,
                                     HSteamNetConnection originator)
{
    if (m_is_host)
        send_rpc_all_except(originator, type, payload);
    else if (m_client.is_connected())
        m_rpc.send_reliable(m_client.connection(), type, payload);
}

// ── NPC_HIT_PEER: host relays NPC hit on player proxy → owning peer ──────────

void XrrNetManager::relay_npc_hit_to_peer(u32 attacker_host_id, u32 proxy_host_id,
                                           float power, Fvector dir,
                                           u16 bone_id, u8 hit_type, float impulse)
{
    u64 peer_netid = player_dummy_peer_netid(proxy_host_id);
    if (peer_netid == 0) return;

    XrrWriter w;
    w.w_u32(attacker_host_id ? xrr_uid_for_host_id(attacker_host_id) : 0u);   // never-recycled (0 = no/non-NPC attacker)
    w.w_f32(power);
    w.w_f32(dir.x); w.w_f32(dir.y); w.w_f32(dir.z);
    w.w_u16(bone_id);
    w.w_u8(hit_type);
    w.w_f32(impulse);
    send_rpc_to(peer_netid, XrrMsgType::NPC_HIT_PEER, w.buf);
}

// ── Outbound: game events ─────────────────────────────────────────────────────

void XrrNetManager::send_peer_anim(pcstr motion, u8 flags, float duration, pcstr sound, pcstr item_section)
{
    XrrWriter w;
    w.w_u64(get_my_snetid());
    w.w_str(motion);
    w.w_u8(flags);
    w.w_f32(duration);
    w.w_str(sound ? sound : "");
    w.w_str(item_section ? item_section : "");
    send_up_or_fanout(XrrMsgType::PEER_ANIM, w.buf);
}

void XrrNetManager::rpc_peer_anim(pcstr motion, float duration, pcstr sound)
{
    send_peer_anim(motion, 0x01u | 0x02u, duration, sound, "");
}

void XrrNetManager::rpc_peer_anim_item(pcstr motion, float duration, pcstr sound, pcstr item)
{
    send_peer_anim(motion, 0x01u | 0x02u, duration, sound, item);
}

void XrrNetManager::rpc_peer_anim_loop_item(pcstr motion, float duration, pcstr sound, pcstr item)
{
    send_peer_anim(motion, 0x01u | 0x02u | 0x04u, duration, sound, item);
}

void XrrNetManager::rpc_interact(u16 obj_id, u8 type, bool state)
{
    XrrWriter w;
    w.w_u32(obj_id);
    w.w_u8(type);
    w.w_bool(state);
    send_up_or_fanout(XrrMsgType::INTERACT, w.buf);
}

// Runtime door state — carries the active xr_logic section name (not a bool); the
// receiver re-runs switch_to_section so st.closed/active_section stay authoritative
// and the door physics never welds shut out-of-band. See DOOR_STATE in xrr_net_rpc.h.
void XrrNetManager::rpc_door_state(u16 obj_id, pcstr section)
{
    XrrWriter w;
    w.w_u32(obj_id);
    w.w_str(section ? section : "");
    send_up_or_fanout(XrrMsgType::DOOR_STATE, w.buf);
}

void XrrNetManager::rpc_get_task(pcstr task, u32 giver_id, u16 stage, u32 target_id)
{
    // Squad targets resolve to a mirrorable member (see resolve_task_marker_anchor);
    // a plain NPC / item target passes through unchanged.
    const u32 anchor = XrrJoinSync::resolve_task_marker_anchor(target_id);
    XrrWriter w;
    w.w_u64(get_my_snetid());
    w.w_str(task);
    w.w_u32(giver_id);
    w.w_u16(stage);
    w.w_u8(0);  // state=0 means "in progress / newly acquired"
    w.w_u32(anchor);  // peer-mirrorable anchor for host's current_target; 0 = no target
    XrrJoinSync::write_task_shadow_meta(w, anchor);
    send_rpc_all(XrrMsgType::TASK_UPDATE, w.buf);
}

void XrrNetManager::rpc_forced_task_state(pcstr task_id, u8 state)
{
    XrrWriter w;
    w.w_u64(get_my_snetid());
    w.w_str(task_id);
    w.w_u8(state);
    send_up_or_fanout(XrrMsgType::FORCED_TASK, w.buf);
}

// ── Quest sync sends ────────────────────────────────────────────────────────

void XrrNetManager::rpc_quest_list_request(u32 npc_host_id)
{
    XrrWriter w;
    w.w_u32(npc_host_id);
    send_to_host_reliable(XrrMsgType::QUEST_LIST_REQUEST, w.buf);
}

void XrrNetManager::rpc_quest_list_response(HSteamNetConnection conn, u32 npc_host_id,
                                            const char* blob, size_t blob_len)
{
    XrrWriter w;
    w.w_u32(npc_host_id);
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    send_rpc_to_conn(conn, XrrMsgType::QUEST_LIST_RESPONSE, w.buf);
}

void XrrNetManager::rpc_quest_accept(pcstr task_id, u32 npc_host_id, pcstr fetch_sec, u32 fetch_count)
{
    XrrWriter w;
    w.w_str(task_id);
    w.w_u32(npc_host_id);
    // Peer-chosen fetch item (lttz_ll_medical_supplies & any on_init=setup_fetch_task
    // task): the host adopts it so the shared journal agrees. Empty for non-fetch tasks.
    w.w_str(fetch_sec ? fetch_sec : "");
    w.w_u32(fetch_count);
    send_to_host_reliable(XrrMsgType::QUEST_ACCEPT, w.buf);
}

void XrrNetManager::rpc_quest_skip(u32 npc_host_id)
{
    XrrWriter w;
    w.w_u32(npc_host_id);
    send_to_host_reliable(XrrMsgType::QUEST_SKIP, w.buf);
}

void XrrNetManager::rpc_quest_reward(pcstr task_id, s32 money,
                                     pcstr items_blob, pcstr gw_blob)
{
    XrrWriter w;
    w.w_str(task_id);
    w.w_s32(money);
    w.w_str(items_blob);
    w.w_str(gw_blob);
    send_rpc_all(XrrMsgType::QUEST_REWARD, w.buf);

    // Host-authoritative: the reward goodwill the peers just applied to their
    // local actors must also land on their proxies (the canonical store), so a
    // later snapshot/restore carries it and RELATION_SYNC doesn't clobber it.
    xrr_proxy_apply_quest_goodwill(gw_blob);
}

void XrrNetManager::rpc_party_item_consume(u64 target_netid, pcstr section, u16 count)
{
    if (!is_host()) return;
    XrrWriter w;
    w.w_str(section ? section : "");
    w.w_u16(count);
    send_rpc_to(target_netid, XrrMsgType::PARTY_ITEM_CONSUME, w.buf);
}

// ── PDA statistics / rankings / NPC messages ────────────────────────────────

void XrrNetManager::rpc_stat_increment(u64 target_netid, pcstr key, u8 count,
                                       s16 rank_delta, s16 rep_delta)
{
    XrrWriter w;
    w.w_str(key);
    w.w_u8(count);
    w.w_i16(rank_delta);
    w.w_i16(rep_delta);
    if (target_netid == 0)
        send_rpc_all(XrrMsgType::STAT_INCREMENT, w.buf);
    else
        send_rpc_to(target_netid, XrrMsgType::STAT_INCREMENT, w.buf);
}

void XrrNetManager::rpc_stat_increment_all(pcstr key, u8 count,
                                           s16 rank_delta, s16 rep_delta)
{
    XrrWriter w;
    w.w_str(key);
    w.w_u8(count);
    w.w_i16(rank_delta);
    w.w_i16(rep_delta);
    send_rpc_all(XrrMsgType::STAT_INCREMENT, w.buf);
}

// PEER_PROGRESS — peer reports its current rank/rep to the host (persistence), or
// the host restores a peer's rank/rep onto the recreated actor on spawn. Both are
// absolute; direction disambiguates (host receives = store, peer receives = set).
void XrrNetManager::rpc_peer_progress_report(s32 rank, s32 rep)
{
    XrrWriter w;
    w.w_s32(rank);
    w.w_s32(rep);
    send_to_host_reliable(XrrMsgType::PEER_PROGRESS, w.buf);
}

void XrrNetManager::rpc_peer_progress_restore(u64 peer_netid, s32 rank, s32 rep)
{
    XrrWriter w;
    w.w_s32(rank);
    w.w_s32(rep);
    send_rpc_to(peer_netid, XrrMsgType::PEER_PROGRESS, w.buf);
}

// PEER_STATS — peer reports its PDA game_statistics counts blob to the host
// (persistence), or the host restores a peer's stored blob onto the recreated actor's
// game_statistics on spawn. Opaque string; the Lua collector/applier own the format.
void XrrNetManager::rpc_peer_stats_report(pcstr blob)
{
    XrrWriter w;
    w.w_str(blob);
    send_to_host_reliable(XrrMsgType::PEER_STATS, w.buf);
}

void XrrNetManager::rpc_peer_stats_restore(u64 peer_netid, pcstr blob)
{
    XrrWriter w;
    w.w_str(blob);
    send_rpc_to(peer_netid, XrrMsgType::PEER_STATS, w.buf);
}

// PEER_CONDITION — peer reports its survival-condition blob (satiety/thirst/sleep)
// to the host (persistence), or the host restores a peer's stored blob onto the
// recreated actor on spawn. Opaque string; the Lua collector/applier own the format.
void XrrNetManager::rpc_peer_condition_report(pcstr blob)
{
    XrrWriter w;
    w.w_str(blob);
    send_to_host_reliable(XrrMsgType::PEER_CONDITION, w.buf);
}

void XrrNetManager::rpc_peer_condition_restore(u64 peer_netid, pcstr blob)
{
    XrrWriter w;
    w.w_str(blob);
    send_rpc_to(peer_netid, XrrMsgType::PEER_CONDITION, w.buf);
}

// PEER_DISGUISE — peer reports a disguise community change to the host (which
// re-applies it to the peer's proxy). v1 is peer→host only: the host's own
// disguise affects its real NPCs natively, so there's nothing to send for it,
// and multi-peer mirror cosmetics are deferred to v2. No-op off a session so
// vanilla/solo behaviour is byte-for-byte unchanged.
void XrrNetManager::rpc_peer_disguise_report(pcstr community, bool is_disguised)
{
    if (is_host()) return;              // host disguise is native; v2 handles mirrors
    if (!m_client.is_connected()) return;

    XrrWriter w;
    w.w_u8(is_disguised ? 1 : 0);
    w.w_str(community ? community : "");
    send_to_host_reliable(XrrMsgType::PEER_DISGUISE, w.buf);
}

// PEER_FACTION_CHANGE — peer reports a permanent TRUE-faction change to the host,
// which persists it (PeerPlayerData::faction) and re-applies it to the proxy. Peer
// only: the host's own faction change affects its real NPCs natively. Reliable —
// a faction change must not be lost. No-op off a session (vanilla/solo unchanged).
void XrrNetManager::rpc_peer_faction_change(pcstr community)
{
    if (is_host()) return;
    if (!m_client.is_connected()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    send_to_host_reliable(XrrMsgType::PEER_FACTION_CHANGE, w.buf);
}

// HOST_FACTION_SET — host commands one peer (by conn) to change its TRUE faction
// locally. Used by the DRX cf-task redirect: the host suppresses its own faction
// change and tells the owning peer to apply it instead. Host-only; reliable.
void XrrNetManager::rpc_host_faction_set(HSteamNetConnection conn, pcstr community)
{
    if (!is_host()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    send_rpc_to_conn(conn, XrrMsgType::HOST_FACTION_SET, w.buf);
}

// PEER_DISGUISE_INPUT — peer reports the actor-owned half of the suspicion formula
// (item_factor + spike) while disguised, so the host can evaluate suspicion against
// the proxy. Unreliable: dropping one ~2 Hz sample only delays suspicion a tick.
void XrrNetManager::rpc_peer_disguise_input(u8 item_factor, u8 spike)
{
    if (is_host()) return;
    if (!m_client.is_connected()) return;

    XrrWriter w;
    w.w_u8(item_factor);
    w.w_u8(spike);
    send_to_host_unreliable(XrrMsgType::PEER_DISGUISE_INPUT, w.buf);
}

// DISGUISE_EXPOSE — host tells the owning peer its disguise was seen through. The
// host has already reverted the proxy community + applied the faction-matrix hits;
// the peer runs the LOCAL half of vanilla expose_actor (revert actor community,
// reputation hit, banner). Reliable — a missed exposure would desync the peer's
// disguise state from the host's.
void XrrNetManager::rpc_disguise_expose(u64 peer_netid, u8 is_enem, s32 rep_hit,
                                        pcstr npc_community)
{
    if (!is_host()) return;

    XrrWriter w;
    w.w_u8(is_enem);
    w.w_s32(rep_hit);
    w.w_str(npc_community ? npc_community : "");
    send_rpc_to(peer_netid, XrrMsgType::DISGUISE_EXPOSE, w.buf);
}

// DISGUISE_SUSPICION — host pushes the proxy's suspicion meter to the owning peer for
// its vanilla disguise bar. Unreliable + sent only on change: a dropped sample just
// delays one bar step (the bar slides toward the target anyway).
void XrrNetManager::rpc_disguise_suspicion(u64 peer_netid, u8 suspicion)
{
    if (!is_host()) return;
    for (const auto& p : m_players.peers())
    {
        if (p.netid == peer_netid)
        {
            XrrWriter w;
            w.w_u8(suspicion);
            m_rpc.send_unreliable(p.conn, XrrMsgType::DISGUISE_SUSPICION, w.buf);
            return;
        }
    }
}

// DISGUISE_MIRROR — broadcast a player's current disguise community to every OTHER peer
// so their local copy of that player shows the same faction. Reliable + on-change only
// (a dropped one would leave a stale faction colour). Excludes player_netid: a client
// never mirrors its own disguise (its actor community is swapped locally by vanilla).
void XrrNetManager::rpc_disguise_mirror(u64 player_netid, pcstr community)
{
    if (!is_host()) return;

    XrrWriter w;
    w.w_u64(player_netid);
    w.w_str(community ? community : "");
    for (const auto& p : m_players.peers())
    {
        if (p.netid == player_netid) continue;
        m_rpc.send_reliable(p.conn, XrrMsgType::DISGUISE_MIRROR, w.buf);
    }
}

void XrrNetManager::rpc_broadcast_my_disguise(pcstr community)
{
    if (!is_host()) return;
    rpc_disguise_mirror(get_my_snetid(), community);
}

void XrrNetManager::rpc_ranking_request(u32 actor_rank)
{
    XrrWriter w;
    w.w_u32(actor_rank);
    send_to_host_reliable(XrrMsgType::RANKING_REQUEST, w.buf);
}

void XrrNetManager::rpc_ranking_response(HSteamNetConnection conn,
                                         const char* blob, size_t blob_len)
{
    XrrWriter w;
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    send_rpc_to_conn(conn, XrrMsgType::RANKING_RESPONSE, w.buf);
}

void XrrNetManager::rpc_pda_info(const char* blob, size_t blob_len)
{
    XrrWriter w;
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    send_rpc_all(XrrMsgType::PDA_INFO, w.buf);
}

void XrrNetManager::rpc_pda_action(u32 host_item_id, u8 msg_index, u8 action_type)
{
    XrrWriter w;
    w.w_u32(host_item_id);
    w.w_u8(msg_index);
    w.w_u8(action_type);
    send_to_host_reliable(XrrMsgType::PDA_ACTION, w.buf);
}

// host → all peers: opaque RF-receiver frequency-table blob (see RF_BIND).
void XrrNetManager::rpc_rf_bind(const char* blob, size_t blob_len)
{
    XrrWriter w;
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    send_rpc_all(XrrMsgType::RF_BIND, w.buf);
}

void XrrNetManager::rpc_emission_psy(bool is_psy, bool active, u32 y, u32 mo, u32 d, u32 h, u32 mi, u32 s)
{
    // Trailing inited_time anchor: the peer set()s it verbatim and lets its own
    // update loop resume the surge at the host's phase. Components only (no clock
    // arithmetic) — generate_time() can't take a negative second offset.
    XrrWriter w;
    w.w_bool(is_psy);
    w.w_bool(active);
    w.w_u16(static_cast<u16>(y));
    w.w_u8(static_cast<u8>(mo));
    w.w_u8(static_cast<u8>(d));
    w.w_u8(static_cast<u8>(h));
    w.w_u8(static_cast<u8>(mi));
    w.w_u8(static_cast<u8>(s));
    send_rpc_all(XrrMsgType::EMISSION, w.buf);
}

void XrrNetManager::rpc_anomaly_zones_sync()
{
    if (!m_is_host || !m_L || m_players.peers().empty()) return;

    if (!xrr_lua_collect_table(m_L, "xrr_collect_anomaly_zone_states",
                               "rpc_anomaly_zones_sync: xrr_collect_anomaly_zone_states()"))
        return;

    int idx = 1;

    lua_rawgeti(m_L, -1, idx++);
    const u16 zone_count = static_cast<u16>(lua_tointeger(m_L, -1));
    lua_pop(m_L, 1);

    XrrWriter w;
    w.w_u16(zone_count);

    for (u16 i = 0; i < zone_count; ++i)
    {
        lua_rawgeti(m_L, -1, idx++);
        w.w_u16(static_cast<u16>(lua_tointeger(m_L, -1)));
        lua_pop(m_L, 1);

        lua_rawgeti(m_L, -1, idx++);
        w.w_u8(static_cast<u8>(lua_tointeger(m_L, -1)));
        lua_pop(m_L, 1);
    }

    lua_rawgeti(m_L, -1, idx++);
    const u16 dyn_count = static_cast<u16>(lua_tointeger(m_L, -1));
    lua_pop(m_L, 1);

    w.w_u16(dyn_count);

    for (u16 i = 0; i < dyn_count; ++i)
    {
        lua_rawgeti(m_L, -1, idx++);
        const char* sec = lua_tostring(m_L, -1);
        w.w_str(sec ? sec : "");
        lua_pop(m_L, 1);

        lua_rawgeti(m_L, -1, idx++); w.w_f32(static_cast<float>(lua_tonumber(m_L, -1))); lua_pop(m_L, 1);
        lua_rawgeti(m_L, -1, idx++); w.w_f32(static_cast<float>(lua_tonumber(m_L, -1))); lua_pop(m_L, 1);
        lua_rawgeti(m_L, -1, idx++); w.w_f32(static_cast<float>(lua_tonumber(m_L, -1))); lua_pop(m_L, 1);
        lua_rawgeti(m_L, -1, idx++); w.w_u32(static_cast<u32>(lua_tointeger(m_L, -1))); lua_pop(m_L, 1);
        lua_rawgeti(m_L, -1, idx++); w.w_u16(static_cast<u16>(lua_tointeger(m_L, -1))); lua_pop(m_L, 1);
        lua_rawgeti(m_L, -1, idx++); w.w_u8(static_cast<u8>(lua_tointeger(m_L, -1)));   lua_pop(m_L, 1);
    }

    lua_pop(m_L, 1);  // result table

    send_rpc_all(XrrMsgType::ANOMALY_ZONES_SYNC, w.buf);
    Msg("[xrRazom] AnomalyZonesSync broadcast: %d zones, %d dyn", zone_count, dyn_count);
}

void XrrNetManager::rpc_artifact_paths_sync()
{
    if (!m_is_host || !m_L || m_players.peers().empty()) return;

    if (!xrr_lua_collect_table(m_L, "xrr_collect_artifact_paths",
                               "rpc_artifact_paths_sync: xrr_collect_artifact_paths()"))
        return;

    int idx = 1;

    lua_rawgeti(m_L, -1, idx++);
    const u16 count = static_cast<u16>(lua_tointeger(m_L, -1));
    lua_pop(m_L, 1);

    XrrWriter w;
    w.w_u16(count);

    for (u16 i = 0; i < count; ++i)
    {
        lua_rawgeti(m_L, -1, idx++);
        w.w_u32(static_cast<u32>(lua_tointeger(m_L, -1)));
        lua_pop(m_L, 1);

        lua_rawgeti(m_L, -1, idx++);
        const char* path = lua_tostring(m_L, -1);
        w.w_str(path ? path : "");
        lua_pop(m_L, 1);

        lua_rawgeti(m_L, -1, idx++);
        w.w_u16(static_cast<u16>(lua_tointeger(m_L, -1)));
        lua_pop(m_L, 1);

        lua_rawgeti(m_L, -1, idx++);
        w.w_f32(static_cast<float>(lua_tonumber(m_L, -1)));
        lua_pop(m_L, 1);

        lua_rawgeti(m_L, -1, idx++);
        w.w_f32(static_cast<float>(lua_tonumber(m_L, -1)));
        lua_pop(m_L, 1);
    }

    lua_pop(m_L, 1);  // result table

    send_rpc_all(XrrMsgType::JOIN_ARTIFACT_PATHS, w.buf);
}

void XrrNetManager::rpc_custom_sound(pcstr name, const Fvector& pos, u16 se_id)
{
    XrrWriter w;
    w.w_str(name);
    w.w_f32(pos.x);
    w.w_f32(pos.y);
    w.w_f32(pos.z);
    w.w_u32(se_id);
    send_rpc_all(XrrMsgType::SOUND, w.buf);
}

void XrrNetManager::rpc_time_changed()
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    XrrWriter w;
    w.w_u64(alife->time_manager().game_time());
    w.w_f32(alife->time_manager().time_factor());
    send_rpc_all(XrrMsgType::TIME_SYNC, w.buf);
}

void XrrNetManager::rpc_weather_changed(bool changed)
{
    LPCSTR weather_name = *g_pGamePersistent->Environment().GetWeather();
    XrrWriter w;
    w.w_bool(changed);
    w.w_str(weather_name ? weather_name : "");
    send_rpc_all(XrrMsgType::WEATHER_SYNC, w.buf);
}

// Transient "UI window open/closed" info portions the engine fires on every
// PDA/talk/inventory/trade/car-body open+close. Vanilla reserves the entire
// "ui_" info-portion namespace for these (configs/gameplay/info_portions.xml),
// so the prefix is a safe, complete and future-proof discriminator. They are
// local UI state — never synced (would close peers' trade/container windows).
bool XrrNetManager::is_ui_state_info_portion(pcstr name)
{
    return name && name[0] == 'u' && name[1] == 'i' && name[2] == '_';
}

// True when the PEER is applying a condlist section that runs a host-only spawn
// effect (create_squad, …) whose section also sets a self-latch +info. The
// story-effects layer raises _G.xrr_suppress_condlist_info_sync the moment such an
// effect fires inside pick_section (with save/restore for re-entrancy); the info
// sync runs synchronously from within give_info_portion, so the flag is current
// here.
//
// Such a latch info (e.g. +rogue_respawn) is the re-fire guard for a host-only
// effect the HOST re-derives and runs itself (its gating condition — e.g.
// +pri_a18_rogue_inside — is info-gated, set by the host's own rogue brain). If the
// peer synced the latch back, its near-actor (fast) restrictor would close the
// host's `-info` gate before the host's distance-throttled restrictor spawned —
// which is exactly why War Within's rogue never respawned (pri_a16_sr_light
// on_info6). Suppressing ONLY these sections' infos leaves every other peer
// condlist info syncing normally: that peer→host sync is the backdoor that carries
// peer-only-reachable world state to host restrictors that are NOT peer-aware, so
// we must not drop it wholesale. Peer-only — the host always propagates its own
// condlist infos to peers (host→peer authority), hence the is_host() gate.
static bool xrr_peer_suppress_condlist_info()
{
    lua_State* L = ai().script_engine().lua();
    if (!L) return false;
    lua_getglobal(L, "xrr_suppress_condlist_info_sync");
    const bool v = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return v;
}

void XrrNetManager::rpc_info_portion(pcstr name, HSteamNetConnection originator)
{
    if (m_applying_remote_info_portion) return;  // reflexive guard
    if (!name || !*name) return;
    if (is_ui_state_info_portion(name)) return;  // local UI state, never sync
    if (is_blocked_info_portion(name)) return;
    if (!is_host() && xrr_peer_suppress_condlist_info()) return;  // host re-derives + sets this latch itself
    XrrWriter w;
    w.w_u16(1);
    w.w_str(name);
    route_any_to_any(XrrMsgType::JOIN_INFO_PORTIONS, w.buf, originator);
}

void XrrNetManager::rpc_info_portion_disabled(pcstr name, HSteamNetConnection originator)
{
    if (m_applying_remote_info_portion) return;
    if (!name || !*name) return;
    if (is_ui_state_info_portion(name)) return;  // local UI state, never sync
    if (is_blocked_info_portion(name)) return;
    if (!is_host() && xrr_peer_suppress_condlist_info()) return;  // host re-derives + sets this latch itself
    XrrWriter w;
    w.w_u16(1);
    w.w_str(name);
    route_any_to_any(XrrMsgType::INFO_PORTION_DISABLE, w.buf, originator);
}

void xrr_on_actor_info_portion(const char* info_id)
{
    if (auto* mgr = XrrNetManager::get())
        mgr->rpc_info_portion(info_id);
}

void xrr_on_actor_info_portion_disabled(const char* info_id)
{
    if (auto* mgr = XrrNetManager::get())
        mgr->rpc_info_portion_disabled(info_id);
}

void XrrNetManager::rpc_achievement_earned(pcstr name, HSteamNetConnection originator)
{
    if (m_applying_remote_achievement) return;  // reflexive guard
    if (!name || !*name) return;
    XrrWriter w;
    w.w_u16(1);
    w.w_str(name);
    route_any_to_any(XrrMsgType::ACHIEVEMENT_EARNED, w.buf, originator);
}

void XrrNetManager::rpc_route_opened(pcstr map1, pcstr map2, HSteamNetConnection originator)
{
    if (!map1 || !*map1 || !map2 || !*map2) return;
    XrrWriter w;
    w.w_u16(1);          // count
    w.w_str(map1);
    w.w_str(map2);
    route_any_to_any(XrrMsgType::ROUTE_OPENED, w.buf, originator);
}

void XrrNetManager::rpc_encyclopedia_unlocked(pcstr section, HSteamNetConnection originator)
{
    if (!section || !*section) return;
    XrrWriter w;
    w.w_u16(1);          // count
    w.w_str(section);
    route_any_to_any(XrrMsgType::ENCYCLOPEDIA_UNLOCKED, w.buf, originator);
}

void XrrNetManager::rpc_pulse_anomaly(pcstr level, float x, float y, float z,
                                       HSteamNetConnection originator)
{
    if (!level || !*level) return;
    XrrWriter w;
    w.w_str(level);
    w.w_f32(x);
    w.w_f32(y);
    w.w_f32(z);
    route_any_to_any(XrrMsgType::PULSE_ANOMALY, w.buf, originator);
}

void XrrNetManager::rpc_player_tag(const xr_vector<u8>& payload,
                                   HSteamNetConnection originator)
{
    if (payload.empty()) return;
    route_any_to_any(XrrMsgType::PLAYER_TAG, payload, originator);
}

void XrrNetManager::rpc_player_chat(const xr_vector<u8>& payload,
                                    HSteamNetConnection originator)
{
    if (payload.empty()) return;
    route_any_to_any(XrrMsgType::PLAYER_CHAT, payload, originator);
}

void XrrNetManager::rpc_player_item_drop(pcstr section, float x, float y, float z,
                                          u32 lvid, u16 gvid, float condition,
                                          u32 peer_local_id)
{
    XrrWriter w;
    w.w_str(section);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(lvid);
    w.w_u16(gvid);
    w.w_f32(condition);
    w.w_u32(peer_local_id);
    // Per-item Lua se_object data (parts/PDA-info/…) of the dropped item, so the
    // host's materialised world copy keeps it and re-broadcasts it to peers.
    xrr_write_item_se_data(w, static_cast<u16>(peer_local_id));
    send_up_or_fanout(XrrMsgType::PLAYER_ITEM_DROP, w.buf);
}

void XrrNetManager::rpc_player_item_pickup(pcstr section, float x, float y, float z,
                                            u32 host_item_id)
{
    XrrWriter w;
    w.w_str(section);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(host_item_id);
    send_up_or_fanout(XrrMsgType::PLAYER_ITEM_PICKUP, w.buf);
}

void XrrNetManager::request_entity_despawn(u16 se_id)
{
    XrrWriter w;
    w.w_u32(se_id);
    if (!m_is_host && m_client.is_connected())
        m_rpc.send_reliable(m_client.connection(), XrrMsgType::DESPAWN_REQUEST, w.buf);
}

// ── Delta-inventory senders (peer → host, INV_ITEM_OP = 0x69) ────────────────
// Each method is a no-op on host (host's own inventory is the authority) and
// when no session is active.  Wire layout matches handle_inv_item_op in
// xrr_rpc_player_sync.cpp.

static bool xrr_inv_send_ready(XrrNetManager* mgr)
{
    return mgr && mgr->is_session_active() && !mgr->is_host();
}

// Shared MUTATE prologue: gate on the peer-side send guard, then write the
// fixed header { op=2, peer_item_id, field mask }. Returns false when the
// caller should bail (host / no session). Field payload order must follow
// ascending mask-bit order — see handle_inv_item_op.
static bool xrr_begin_inv_mutate(XrrNetManager* mgr, XrrWriter& w, u32 peer_item_id, u16 mask)
{
    if (!xrr_inv_send_ready(mgr)) return false;
    w.w_u8(2);                  // op = MUTATE
    w.w_u32(peer_item_id);
    w.w_u16(mask);
    return true;
}

void XrrNetManager::rpc_inv_item_add(u32 peer_item_id, const XrrItemSnapshot& snap,
                                     u8 slot, u8 place)
{
    if (!xrr_inv_send_ready(this)) return;
    XrrWriter w;
    w.w_u8(0);                  // op = ADD
    w.w_u32(peer_item_id);
    snap.write(w);
    w.w_u8(slot);
    w.w_u8(place);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_remove(u32 peer_item_id)
{
    if (!xrr_inv_send_ready(this)) return;
    XrrWriter w;
    w.w_u8(1);                  // op = REMOVE
    w.w_u32(peer_item_id);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_condition(u32 peer_item_id, float condition)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_CONDITION)) return;
    w.w_f32(condition);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_count(u32 peer_item_id, u16 count)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_COUNT)) return;
    w.w_u16(count);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_ammo(u32 peer_item_id, u16 ammo_elapsed, u8 ammo_type)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE)) return;
    // Ascending mask-bit order: AMMO_ELAPSED (0x04) then AMMO_TYPE (0x100).
    w.w_u16(ammo_elapsed);
    w.w_u8(ammo_type);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_gl(u32 peer_item_id, u8 gl_grenades)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_GL_GRENADES)) return;
    w.w_u8(gl_grenades);        // underbarrel GL packed byte (type<<6 | count)
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_addon_state(u32 peer_item_id, u8 addon_state)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_ADDON_STATE)) return;
    w.w_u8(addon_state);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_slot_place(u32 peer_item_id, u8 slot, u8 place)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_SLOT | INV_F_PLACE)) return;
    w.w_u8(slot);
    w.w_u8(place);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_remaining_uses(u32 peer_item_id, u8 remaining_uses)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_REMAINING_USES)) return;
    w.w_u8(remaining_uses);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_upgrades(u32 peer_item_id,
                                                 const xr_vector<xr_string>& upgrades)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_UPGRADES)) return;
    const u8 n = upgrades.size() < 255 ? static_cast<u8>(upgrades.size()) : u8(255);
    w.w_u8(n);
    for (u8 i = 0; i < n; ++i)
        w.w_str(upgrades[i].c_str());
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_se(u32 peer_item_id, const xr_vector<u8>& se_blob)
{
    XrrWriter w;
    // se_object blob only — read LAST in handle_inv_item_op.
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_SE_DATA)) return;
    xrr_write_se_blob_field(w, se_blob);
    send_to_host_reliable(XrrMsgType::INV_ITEM_OP, w.buf);
}

// ── Engine-bridge: item drop/pickup ──────────────────────────────────────────

void xrr_on_actor_item_drop(CInventoryItem* item)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Host: world item hooks (Process_event_reject) handle broadcast.
    if (mgr->is_host()) return;

    CObject* actor = Level().CurrentEntity();
    if (!actor) return;

    // xrRazom: PeerDb tracks ONLY the local player's inventory. CActor::OnItemDrop
    // fires for a peer avatar too (CXrrPeerAvatar is a CActor, no override), so an
    // avatar drop would mis-attribute an INV_ITEM_OP REMOVE to the peer's PeerDb
    // (unknown-pid drift-recovery storm). Skip only a KNOWN non-actor owner — at
    // drop time H_Parent may already be cleared, and a null owner must still fall
    // through so a legit local drop is never suppressed.
    if (CObject* parent = item->object().H_Parent())
        if (Actor() && parent->ID() != Actor()->ID()) return;

    pcstr section = item->object().cNameSect().c_str();
    if (!section || !section[0]) return;

    const u16 obj_id       = item->object().ID();
    const u32 peer_item_id = static_cast<u32>(obj_id);

    // Consumed eatable (medkit, food, drink) — the engine ejects the empty
    // husk via SetDropManual.  Skip the world-spawn message (no lootable
    // ghost on host), but still emit INV_ITEM_OP REMOVE so host's PeerDb
    // drops the now-gone item without waiting for snapshot heartbeat.
    if (CEatableItem* eat = item->cast_eatable_item())
    {
        if (eat->Empty())
        {
            mgr->rpc_inv_item_remove(peer_item_id);
            return;
        }
    }

    // Emptied ammo box (drained by a reload / ammo-type switch) — like the
    // eatable husk above, the engine ejects the spent box via SetDropManual.
    // This is inventory churn, not a real ground drop: routing it through the
    // world-spawn channel made the host materialise a phantom (full, default
    // box_size) ammo box under the peer that the peer never sees, and the next
    // switch's OnItemTake fuzzy-pickup then destroyed it — the "box keeps
    // respawning under the peer on every ammo switch" bug. Skip the world-spawn
    // channel; just drop the spent box from PeerDb.
    if (CWeaponAmmo* ammo = smart_cast<CWeaponAmmo*>(&item->object()))
    {
        if (ammo->m_boxCurr == 0)
        {
            mgr->rpc_inv_item_remove(peer_item_id);
            return;
        }
    }

    // Trade transfer (actor → live NPC) or container transfer (actor → box /
    // corpse): the item moved to another owner, not onto the ground.
    // xrr_notify_trade_transfer / xrr_suppress_if_container marked it just
    // before TransferItem fired the GE_TRADE_SELL event that triggers this
    // OnItemDrop, and the trade / CONTAINER_DELTA channel already carries it to
    // the host. Skip the world-spawn channel, but still emit INV_ITEM_OP REMOVE
    // so host's PeerDb drops the item — otherwise it lingers in PeerDb and is
    // duplicated on the peer's next rejoin (the item ends up both in the
    // container AND restored to the actor's inventory).
    if (xrr_is_trade_transfer(obj_id) || xrr_is_container_transfer(obj_id))
    {
        mgr->rpc_inv_item_remove(peer_item_id);
        return;
    }

    // Peer-to-peer gift (RMB "Send To" submenu): send_peer_give_item marked
    // this item just before destroying it locally.  Skip the world-spawn
    // channel — the item is materialising in the recipient's inventory, not
    // dropping to the ground.  INV_ITEM_OP REMOVE still fires from the
    // alife-release bridge so host's PeerDb drops the entry.
    if (xrr_is_send_to_peer_transfer(obj_id))
    {
        mgr->rpc_inv_item_remove(peer_item_id);
        return;
    }

    const Fvector& pos = actor->Position();
    CGameObject* go = smart_cast<CGameObject*>(actor);
    u32 lvid = go ? go->ai_location().level_vertex_id() : 0;
    u16 gvid = go ? go->ai_location().game_vertex_id() : 0;
    float condition = item->GetCondition();

    // World-item channel: host materializes the alife item so other peers see it.
    // Passing peer_item_id lets host echo WORLD_ITEM_LINK_LOCAL so this peer can
    // record host_id ↔ peer_local_id and resolve later WORLD_ITEM_REMOVE for it.
    mgr->rpc_player_item_drop(section, pos.x, pos.y, pos.z, lvid, gvid, condition,
                              peer_item_id);

    // Delta-inventory channel: host updates PeerDb entry for this peer.
    mgr->rpc_inv_item_remove(peer_item_id);
}

void xrr_on_actor_item_take(CInventoryItem* item)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Host: world item hooks (Process_event_ownership) handle broadcast.
    if (mgr->is_host()) return;

    CObject* actor = Level().CurrentEntity();
    if (!actor) return;

    pcstr section = item->object().cNameSect().c_str();
    if (!section || !section[0]) return;

    // xrRazom: PeerDb tracks ONLY the local player's inventory. CXrrPeerAvatar is
    // a CActor and does NOT override OnItemTake, so CActor::OnItemTake fires for a
    // peer avatar too — without this owner check the avatar's fallback-spawned
    // weapon/detector is mis-attributed here as the local peer's item, poisoning
    // PeerDb and duplicating the host's gear into the peer's inventory on every
    // rejoin. Same owner guard the mutation bridges use (xrr_actor_owned_item).
    CObject* parent = item->object().H_Parent();
    if (!parent || !Actor() || parent->ID() != Actor()->ID()) return;

    const u16 obj_id       = item->object().ID();
    const u32 peer_item_id = static_cast<u32>(obj_id);

    // Trader transfer (live NPC → actor), container transfer (box / corpse →
    // actor), or "Send To" gift (peer spawned the item straight into inventory):
    // see comment in the drop bridge. Skip the world-item-release channel (no real
    // ground item to destroy — the trade / CONTAINER_DELTA / PEER_GIVE_ITEM channel
    // handled the source side), but emit INV_ITEM_OP ADD so host's PeerDb gains the
    // entry — otherwise items looted from a box/corpse or gifted never reach PeerDb
    // and vanish on the peer's next rejoin. The gift item is baked on spawn
    // (xrr_spawn_item_with_snapshot), so from_item here reads its full real state.
    if (xrr_is_trade_transfer(obj_id) || xrr_is_container_transfer(obj_id)
        || xrr_is_send_to_peer_transfer(obj_id))
    {
        const XrrItemSnapshot snap = XrrItemSnapshot::from_item(item);
        const u8 slot  = static_cast<u8>(std::min(item->CurrSlot(), u16(0xFE)));
        const u8 place = static_cast<u8>(item->CurrPlace());
        mgr->rpc_inv_item_add(peer_item_id, snap, slot, place);
        return;
    }

    const Fvector& pos = item->object().Position();
    u32 host_id = xrr_local_to_host_item_id(obj_id);

    // World-item channel: host destroys the alife item the peer just picked up.
    mgr->rpc_player_item_pickup(section, pos.x, pos.y, pos.z, host_id);

    // Delta-inventory channel: host adds the item to PeerDb with full per-item
    // state (condition, magazine, addons, upgrades, uses) plus slot/place.
    const XrrItemSnapshot snap = XrrItemSnapshot::from_item(item);
    const u8 slot  = static_cast<u8>(std::min(item->CurrSlot(), u16(0xFE)));
    const u8 place = static_cast<u8>(item->CurrPlace());
    mgr->rpc_inv_item_add(peer_item_id, snap, slot, place);
}

// ── Inventory-mutation bridge guard ─────────────────────────────────────────
// True when item_id refers to a CInventoryItem currently parented to the
// local actor. Mutation seams (addon/upgrade/uses/condition/...) fire from
// engine functions called for any inventory owner — actor, NPC, even
// proxy-stalker mirrors. PeerDb only tracks the local actor's inventory,
// so emitting MUTATE for an NPC item would either no-op host-side (wasted
// bandwidth) or trip the unknown-pid drift-recovery path (REQUEST_INVENTORY
// storm). Returns NULL'able CInventoryItem* so upgrade bridge can re-use
// the lookup it already needs.
static CInventoryItem* xrr_actor_owned_item(u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    if (!obj) return nullptr;
    CInventoryItem* itm = smart_cast<CInventoryItem*>(obj);
    if (!itm) return nullptr;
    CObject* parent = itm->object().H_Parent();
    if (!parent || !Actor() || parent->ID() != Actor()->ID()) return nullptr;
    return itm;
}

// ── Engine-bridge: inventory slot/place change ──────────────────────────────
// Fires from CInventory::Slot/Belt/Ruck after m_ItemCurrPlace updates.
// Carries the new slot + place atomically (one MUTATE with both bits set
// via rpc_inv_item_mutate_slot_place).

void xrr_on_actor_item_place_changed(CInventoryItem* item)
{
    if (!item) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;

    const u16 item_id = item->object().ID();
    if (!xrr_actor_owned_item(item_id)) return;

    const u8 slot  = static_cast<u8>(std::min(item->CurrSlot(), u16(0xFE)));
    const u8 place = static_cast<u8>(item->CurrPlace());
    mgr->rpc_inv_item_mutate_slot_place(static_cast<u32>(item_id), slot, place);
}

// ── Engine-bridge: weapon reload (magazine fill + ammo box consumption) ─────

void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    if (!xrr_actor_owned_item(weapon_id)) return;

    // A reload commits a pending ammo-type switch (m_set_next_ammoType_on_reload),
    // so the loaded type can change here too — sync count + type together.
    //
    // GL weapons: reloading in grenade mode fills the underbarrel via the same
    // ReloadMagazine path, but PerformSwitchGL's swap means the new_ammo_elapsed/
    // ammo_type the engine passed are actually the GL magazine, not the primary.
    // Recompute both from the live weapon so host PeerDb tracks the true primary
    // AND the loaded GL grenade — otherwise a "load GL, then transition" loses it.
    if (CObject* o = Level().Objects.net_Find(weapon_id))
    {
        if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(o))
        {
            u16 pc; u8 pt, gc, gt;
            glw->GetCanonicalMagazines(pc, pt, gc, gt);
            mgr->rpc_inv_item_mutate_ammo(static_cast<u32>(weapon_id), pc, pt);
            mgr->rpc_inv_item_mutate_gl(static_cast<u32>(weapon_id),
                static_cast<u8>(((gt & 0x3) << 6) | (gc & 0x3F)));
            if (box_id != 0 && box_count > 0)
                mgr->rpc_inv_item_mutate_count(static_cast<u32>(box_id), box_count);
            return;
        }
    }

    mgr->rpc_inv_item_mutate_ammo(static_cast<u32>(weapon_id), new_ammo_elapsed, ammo_type);

    // Box still in inventory after reload — sync remaining count.
    // Depleted boxes are dropped via SetDropManual → CActor::OnItemDrop
    // → Commit 4 drop bridge emits REMOVE for the empty husk.
    if (box_id != 0 && box_count > 0)
        mgr->rpc_inv_item_mutate_count(static_cast<u32>(box_id), box_count);
}

// ── Engine-bridge: underbarrel GL grenade count change (load OR fire) ────────
// The reload seam above covers loading; this covers firing (LaunchGrenade), which
// bypasses ReloadMagazine. Either way, report the live canonical GL so host PeerDb
// tracks an emptied launcher and doesn't restore a phantom round on rejoin.

void xrr_on_gl_grenade_change(u16 weapon_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    if (!xrr_actor_owned_item(weapon_id)) return;

    CObject* o = Level().Objects.net_Find(weapon_id);
    CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(o);
    if (!glw) return;

    u16 pc; u8 pt, gc, gt;
    glw->GetCanonicalMagazines(pc, pt, gc, gt);
    mgr->rpc_inv_item_mutate_gl(static_cast<u32>(weapon_id),
        static_cast<u8>(((gt & 0x3) << 6) | (gc & 0x3F)));
}

// ── Engine-bridge: weapon addon (scope / silencer / GL) change ──────────────

void xrr_on_weapon_addon_change(u16 weapon_id, u8 new_state)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    if (!xrr_actor_owned_item(weapon_id)) return;
    mgr->rpc_inv_item_mutate_addon_state(static_cast<u32>(weapon_id), new_state);
}

// ── Engine-bridge: weapon addon attached (CWeaponMagazined::Attach) ─────────
// SP attach chokepoint — the addon item is DestroyObject'd from the actor's
// inventory and absorbed into the weapon's addon_state bitfield.  Both deltas
// need to reach host atomically: addon_state mutation on the weapon and
// removal of the consumed item.

void xrr_on_weapon_addon_attached(u16 weapon_id, u8 new_addon_state,
                                   u16 consumed_item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    if (!xrr_actor_owned_item(weapon_id)) return;
    mgr->rpc_inv_item_mutate_addon_state(static_cast<u32>(weapon_id), new_addon_state);
    mgr->rpc_inv_item_remove(static_cast<u32>(consumed_item_id));
}

// ── Engine-bridge: item upgrade installed (mechanic) ────────────────────────

void xrr_on_item_upgrade_installed(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;

    CInventoryItem* itm = xrr_actor_owned_item(item_id);
    if (!itm) return;

    const CInventoryItem::Upgrades_type& upgs = itm->upgardes();
    xr_vector<xr_string> upgrades;
    upgrades.reserve(upgs.size());
    for (const auto& upg : upgs)
        upgrades.emplace_back(upg.c_str());

    mgr->rpc_inv_item_mutate_upgrades(static_cast<u32>(item_id), upgrades);
}

// ── Engine-bridge: CEatableItem remaining uses changed ──────────────────────
// Shared by CEatableItem::UseBy (engine consume path) and
// CScriptGameObject::SetRemainingUses (Lua toolkit / ingredient discharge).
// NPCs eat food + use medkits in their schemes — must filter to actor-owned.

void xrr_on_remaining_uses_changed(u16 item_id, u8 new_uses)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    if (!xrr_actor_owned_item(item_id)) return;
    mgr->rpc_inv_item_mutate_remaining_uses(static_cast<u32>(item_id), new_uses);
}

// ── Deferred per-item parts (se_object) resync ──────────────────────────────
// A discrete condition write (workshop / field repair) can also rewrite the
// item's per-part condition table via item_parts.set_parts_con — state the
// engine condition float doesn't carry, and which a plain condition MUTATE
// leaves stale in the host's PeerDb until the next full snapshot. The workshop
// calls set_condition BEFORE set_parts_con on the same frame, so we can't
// capture the new table at the condition seam — defer the capture a frame, then
// ship it as an INV_F_SE_DATA-only MUTATE. Combat wear never touches parts, so
// only discrete writes enqueue here (see xrr_on_item_condition_set).
struct XrrPendingPartsResync { u16 item_id; u32 ready_at_ms; };
static xr_vector<XrrPendingPartsResync> s_pending_parts_resync;

static void xrr_enqueue_parts_resync(u16 item_id)
{
    const u32 ready = Device.dwTimeGlobal + 100;   // a later frame, after set_parts_con
    for (auto& e : s_pending_parts_resync)
        if (e.item_id == item_id) { e.ready_at_ms = ready; return; }   // coalesce bursts
    s_pending_parts_resync.push_back({ item_id, ready });
}

void xrr_tick_pending_parts_resync()
{
    if (s_pending_parts_resync.empty()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host())
    {
        s_pending_parts_resync.clear();   // peer-only channel — drop if state changed
        return;
    }

    const u32 now = Device.dwTimeGlobal;
    auto write = s_pending_parts_resync.begin();
    for (auto read = s_pending_parts_resync.begin(); read != s_pending_parts_resync.end(); ++read)
    {
        if (now < read->ready_at_ms)
        {
            if (write != read) *write = *read;   // not ready — keep
            ++write;
            continue;
        }
        // Still in the actor's inventory? If it was dropped / traded / destroyed in
        // the defer window, skip — a MUTATE for a gone pid trips host drift-recovery.
        if (xrr_actor_owned_item(read->item_id))
            mgr->rpc_inv_item_mutate_se(static_cast<u32>(read->item_id),
                                        xrr_capture_item_se_blob(read->item_id));
        // ready entries are processed (or dropped) — not carried forward
    }
    s_pending_parts_resync.erase(write, s_pending_parts_resync.end());
}

// ── Engine-bridge: CInventoryItem condition set ─────────────────────────────
// Both the Lua chokepoint (discrete=true: workshop / field repair / degrade) and
// per-shot CInventoryItem::ChangeCondition (discrete=false) funnel here. Anomaly's
// periodic Lua tickers (item_device battery drain, item_artefact degradation) also
// hit the discrete path every few seconds. Apply a per-item rate-cap so only
// meaningful jumps (>= 1%) reach the wire — workshop / degrade writes propagate,
// battery drift catches up gradually. A discrete write that clears the cap also
// schedules a deferred parts resync (the only path that can rewrite the per-part
// table); the 1% gate keeps sub-threshold battery drain from enqueuing every tick.

void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    if (!xrr_actor_owned_item(item_id)) return;

    auto& last_sent = mgr->m_item_condition_sent;   // session-scoped, cleared in end_session
    const float CONDITION_DELTA_THRESHOLD = 0.01f;

    auto it = last_sent.find(item_id);
    if (it != last_sent.end())
    {
        float delta = new_condition - it->second;
        if (delta < 0.f) delta = -delta;
        if (delta < CONDITION_DELTA_THRESHOLD) return;
    }
    last_sent[item_id] = new_condition;

    mgr->rpc_inv_item_mutate_condition(static_cast<u32>(item_id), new_condition);

    // Workshop/field repair may also have rewritten the per-part table — resync it
    // a frame later, once item_parts.set_parts_con has run.
    if (discrete)
        xrr_enqueue_parts_resync(item_id);
}

// ── Engine-bridge: alife release for an actor-owned item ────────────────────
// Walks the alife parent chain so attached scopes (parent = weapon, weapon's
// parent = actor) still resolve through their carrier. Catches workshop
// ingredient consumption, depleted toolkits, attached addons, degrade-to-zero
// — all server-side destructions that bypass CActor::OnItemDrop.

void xrr_on_alife_actor_item_release(u16 item_id, u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host()) return;
    // Read g_actor directly: Actor() asserts on Level().game which is NULL
    // during xrServer::Connect → CALifeStorageManager::load, where stale-entity
    // purges still drive this hook before the actor (or game object) exists.
    extern CActor* g_actor;
    if (!g_actor || !ai().get_alife()) return;

    const u16 actor_id = g_actor->ID();
    if (parent_id == u16(-1)) return;     // unparented (ground item, etc.)
    if (item_id   == actor_id) return;    // actor's own release — children handle themselves

    // Walk up the alife parent chain (bounded to avoid pathological loops)
    // so attached scopes / nested containers still resolve to the actor.
    u16 cur = parent_id;
    for (int hops = 0; hops < 8 && cur != u16(-1); ++hops)
    {
        if (cur == actor_id)
        {
            mgr->rpc_inv_item_remove(static_cast<u32>(item_id));
            return;
        }
        CSE_Abstract* p = ai().alife().objects().object(cur, true);
        if (!p) return;
        cur = p->ID_Parent;
    }
}

// ── PDA notification broadcast ───────────────────────────────────────────────

void XrrNetManager::rpc_game_news(pcstr caption, pcstr text, pcstr texture,
                                  u32 delay, u32 show_time, u8 type,
                                  pcstr sound)
{
    XrrWriter w;
    w.w_str(caption);
    w.w_str(text);
    w.w_str(texture);
    w.w_u32(delay);
    w.w_u32(show_time);
    w.w_u8(type);
    w.w_str(sound ? sound : "");
    send_rpc_all(XrrMsgType::GAME_NEWS, w.buf);
}

void XrrNetManager::rpc_hud_timer(u8 action, pcstr timer_id, pcstr string_id,
                                  u8 type, u32 value_ms)
{
    if (!is_host()) return;
    XrrWriter w;
    w.w_u8(action);
    w.w_str(timer_id ? timer_id : "");
    w.w_str(string_id ? string_id : "");
    w.w_u8(type);
    w.w_u32(value_ms);
    send_rpc_all(XrrMsgType::WORLD_HUD_TIMER, w.buf);
}

void XrrNetManager::rpc_world_effector(u8 kind, pcstr name, u16 id, u8 loop, float param)
{
    if (!is_host()) return;
    XrrWriter w;
    w.w_u8(kind);
    w.w_str(name ? name : "");
    w.w_u16(id);
    w.w_u8(loop);
    w.w_f32(param);
    send_rpc_all(XrrMsgType::WORLD_EFFECTOR, w.buf);
}

// ── Mines sync (txr_mines.plant_bomb forwarding + per-mine metadata broadcast) ──

void XrrNetManager::rpc_peer_mine_plant(pcstr section, u8 mode, u8 delay,
                                        float x, float y, float z, u32 lvid, u16 gvid)
{
    if (is_host()) return;   // peer-only forward to the host authority
    XrrWriter w;
    w.w_str(section ? section : "");
    w.w_u8(mode);
    w.w_u8(delay);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(lvid);
    w.w_u16(gvid);
    send_to_host_reliable(XrrMsgType::PEER_MINE_PLANT, w.buf);
}

void XrrNetManager::rpc_mine_sync(u32 server_id, float exp_time, u8 mode)
{
    if (!is_host()) return;
    XrrWriter w;
    w.w_u32(server_id);
    w.w_f32(exp_time);
    w.w_u8(mode);
    send_rpc_all(XrrMsgType::MINE_SYNC, w.buf);
}

void XrrNetManager::rpc_mine_sync_to(u64 netid, u32 server_id, float exp_time, u8 mode)
{
    if (!is_host()) return;
    XrrWriter w;
    w.w_u32(server_id);
    w.w_f32(exp_time);
    w.w_u8(mode);
    send_rpc_to(netid, XrrMsgType::MINE_SYNC, w.buf);
}

// ── Sleep coordination (5m proximity gate + host-authoritative time skip) ──

void XrrNetManager::rpc_sleep_request(u8 hours)
{
    if (is_host()) return;   // peer-only request to the host authority
    XrrWriter w;
    w.w_u8(hours);
    send_to_host_reliable(XrrMsgType::SLEEP_REQUEST, w.buf);
}

void XrrNetManager::rpc_sleep_begin(u8 hours)
{
    if (!is_host()) return;
    XrrWriter w;
    w.w_u8(hours);
    send_rpc_all(XrrMsgType::SLEEP_BEGIN, w.buf);
}

void XrrNetManager::rpc_warfare_tip(u64 target_netid, pcstr text)
{
    if (!is_host()) return;
    XrrWriter w;
    w.w_str(text ? text : "");
    send_rpc_to(target_netid, XrrMsgType::WARFARE_TIP, w.buf);
}

// ── Peer-delegated save/load ────────────────────────────────────────────────

static constexpr u32 PEER_SAVE_LOAD_COOLDOWN_MS = 3000;

bool XrrNetManager::check_peer_save_load_cooldown()
{
    const u32 now = Device.dwTimeGlobal;
    if (m_peer_save_load_cooldown_ms != 0 &&
        (now - m_peer_save_load_cooldown_ms) < PEER_SAVE_LOAD_COOLDOWN_MS)
        return false;
    m_peer_save_load_cooldown_ms = now;
    return true;
}

void XrrNetManager::send_character_select(pcstr faction, u32 money,
                                          const xr_vector<PeerInventoryItem>& items)
{
    XrrWriter w;
    w.w_u64(get_my_snetid());            // host resolves this peer's nickname → PeerDb
    w.w_str(faction ? faction : "stalker");
    w.w_u32(money);
    w.w_u16(static_cast<u16>(items.size()));
    for (const auto& it : items)
    {
        w.w_str(it.section.c_str());
        w.w_u16(it.count);
    }
    send_to_host_reliable(XrrMsgType::PEER_CHARACTER_SELECT, w.buf);
    Msg("[xrRazom] Sent PEER_CHARACTER_SELECT: faction=%s money=%u items=%u",
        faction ? faction : "stalker", money, (u32)items.size());
}

void XrrNetManager::send_peer_quicksave_request()
{
    send_to_host_reliable(XrrMsgType::PEER_QUICKSAVE_REQUEST, xr_vector<u8>{});
}

void XrrNetManager::send_peer_load_last_save_request()
{
    send_to_host_reliable(XrrMsgType::PEER_LOAD_LAST_SAVE_REQUEST, xr_vector<u8>{});
}

void XrrNetManager::broadcast_game_saved(pcstr save_name)
{
    if (!m_is_host) return;
    XrrWriter w;
    w.w_str(save_name);
    send_rpc_all(XrrMsgType::HOST_GAME_SAVED, w.buf);
}

// ── Peer-to-peer item gift (PEER_GIVE_ITEM = 0x6E) ──────────────────────────
// Inventory RMB "Send To" submenu calls this on the source side.  Mirrors
// container_release_item's destruction path (xrr_container_sync.cpp:362-385).

void XrrNetManager::send_peer_give_item(u64 target_netid, u16 item_id)
{
    if (!is_session_active())                return;
    if (!g_pGameLevel)                       return;

    CObject* obj = Level().Objects.net_Find(item_id);
    if (!obj)
    {
        Msg("![xrRazom][send-to] item %u not found locally", item_id);
        return;
    }
    CInventoryItem* item = smart_cast<CInventoryItem*>(obj);
    if (!item)
    {
        Msg("![xrRazom][send-to] obj %u is not a CInventoryItem", item_id);
        return;
    }

    // Verify the item is in our actor's inventory (not a corpse, container,
    // or NPC we're trading with) — guards against UI race conditions.
    CObject* actor_obj = Level().CurrentEntity();
    if (!actor_obj) return;
    if (obj->H_Parent() != actor_obj)
    {
        Msg("![xrRazom][send-to] item %u parent is not the local actor", item_id);
        return;
    }

    const XrrItemSnapshot snap = XrrItemSnapshot::from_item(item);
    if (snap.section.empty()) return;

    // Build wire payload BEFORE destroying the item (the snapshot already
    // captured everything, but we keep the order obvious).
    const u64 sender_netid = m_is_host ? u64(0) : get_my_snetid();

    XrrWriter w;
    w.w_u64(sender_netid);
    w.w_u64(target_netid);
    w.w_str(get_nickname());   // recipient shows "<nick> sent you an item!"
    snap.write(w);   // snapshot carries the per-item se_object blob (from_item)

    // Mark in-flight, then destroy locally.  The alife-release bridge
    // (xrr_engine_bridge.h:169-179) fires INV_ITEM_OP REMOVE so host's
    // PeerDb drops the entry.  The OnItemDrop bridge — if it fires during
    // GE_DESTROY processing — checks xrr_is_send_to_peer_transfer and
    // skips PLAYER_ITEM_DROP so no ground ghost spawns under the sender.
    xrr_mark_send_to_peer_transfer(item_id);

    // online → GE_DESTROY (engine destroys the CObject + frees the id), offline
    // → release. A raw release on an online item would orphan the live CObject.
    if (const CALifeSimulator* alife_const = ai().get_alife())
    {
        if (alife_const->objects().object(item_id, true))
            xrr_release_entity(item_id);
    }

    // Send.  Peer caller routes through host (host either consumes or
    // forwards).  Host caller routes directly to target.
    if (m_is_host)
    {
        // Self-targeting can't happen via the UI (host's own actor isn't in
        // its own dummy registry), but guard defensively against both 0 and
        // own snetid sentinels — the host is never a valid target on the
        // host's own send path.
        if (target_netid == 0 || target_netid == get_my_snetid())
        {
            Msg("![xrRazom][send-to] host send-to-self ignored");
            return;
        }
        send_rpc_to(target_netid, XrrMsgType::PEER_GIVE_ITEM, w.buf);
    }
    else
    {
        send_to_host_reliable(XrrMsgType::PEER_GIVE_ITEM, w.buf);
    }

    Msg("[xrRazom][send-to] sent target=%llu sec=%s item=%u",
        target_netid, snap.section.c_str(), item_id);
}

// ── Intra-level teleport sync (PEER_TELEPORT_REQUEST / TELEPORT_ALL) ─────────
// See the XrrMsgType comments. The patched xr_effects.teleport_actor resolves
// its destination locally (deterministic patrol path) and routes the move
// through the host; the local actor is moved ONLY by apply_teleport_filtered,
// so every machine teleports as one authoritative, radius-gated, deduped step.

static constexpr u32   TELEPORT_DEDUP_MS   = 1500;  // ignore repeat applies to ~same dest
static constexpr float TELEPORT_DEDUP_DIST = 2.0f;  // metres

static void xrr_write_teleport_payload(XrrWriter& w, const Fvector& dest, float heading,
                                       bool has_dir, const Fvector& origin, u16 gvid, float radius)
{
    w.w_f32(dest.x); w.w_f32(dest.y); w.w_f32(dest.z);
    w.w_f32(heading);
    w.w_u8(has_dir ? 1 : 0);
    w.w_f32(origin.x); w.w_f32(origin.y); w.w_f32(origin.z);
    w.w_u16(gvid);
    w.w_f32(radius);
}

void XrrNetManager::apply_teleport_filtered(const Fvector& dest, float heading, bool has_dir,
                                            const Fvector& origin, u16 gvid, float radius)
{
    CActor* actor = Actor();
    if (!actor) return;

    // Same-level guard: dest gvid's level must match the local actor's level.
    const GameGraph::_GRAPH_ID n        = ai().game_graph().header().vertex_count();
    const u16                  my_gvid  = actor->ai_location().game_vertex_id();
    if (gvid >= n || my_gvid >= n) return;
    if (ai().game_graph().vertex(gvid)->level_id() !=
        ai().game_graph().vertex(my_gvid)->level_id())
        return;

    // Radius guard (0 = whole level → always in range).
    if (radius > 0.f && actor->Position().distance_to(origin) > radius)
        return;

    // Dedup: absorb info-portion-driven re-fires of the same teleport so a
    // player isn't yanked twice (host + own logic both reaching the effect).
    const u32 now = Device.dwTimeGlobal;
    if (m_last_tp_ms != 0 && (now - m_last_tp_ms) < TELEPORT_DEDUP_MS &&
        m_last_tp_dest.distance_to(dest) < TELEPORT_DEDUP_DIST)
        return;
    m_last_tp_ms   = now;
    m_last_tp_dest = dest;

    lua_State* L = ai().script_engine().lua();
    if (!L) return;
    lua_pushnumber(L, dest.x);
    lua_pushnumber(L, dest.y);
    lua_pushnumber(L, dest.z);
    lua_pushnumber(L, heading);
    lua_pushboolean(L, has_dir ? 1 : 0);
    xrr_lua_call_safe(L, "OnTeleportApply", 5);
}

void XrrNetManager::send_teleport_all(const Fvector& dest, float heading, bool has_dir,
                                      const Fvector& origin, u16 gvid)
{
    if (!m_is_host) return;
    // Host sits at `origin` (its own pre-teleport pos) → applies to itself.
    apply_teleport_filtered(dest, heading, has_dir, origin, gvid, m_teleport_radius);
    if (m_players.peers().empty()) return;
    XrrWriter w;
    xrr_write_teleport_payload(w, dest, heading, has_dir, origin, gvid, m_teleport_radius);
    send_rpc_all(XrrMsgType::TELEPORT_ALL, w.buf);
    Msg("[xrRazom][tp] host TELEPORT_ALL dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, m_teleport_radius);
}

void XrrNetManager::send_teleport_request(const Fvector& dest, float heading, bool has_dir,
                                          const Fvector& origin, u16 gvid)
{
    if (m_is_host) return;  // host path is send_teleport_all
    XrrWriter w;
    xrr_write_teleport_payload(w, dest, heading, has_dir, origin, gvid, m_teleport_radius);
    send_to_host_reliable(XrrMsgType::PEER_TELEPORT_REQUEST, w.buf);
    Msg("[xrRazom][tp] peer PEER_TELEPORT_REQUEST dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, m_teleport_radius);
}

void XrrNetManager::handle_teleport_request(XrrReader& rd)
{
    if (!m_is_host) return;
    Fvector dest, origin;
    dest.x   = rd.r_f32(); dest.y   = rd.r_f32(); dest.z   = rd.r_f32();
    const float heading  = rd.r_f32();
    const bool  has_dir  = rd.r_u8() != 0;
    origin.x = rd.r_f32(); origin.y = rd.r_f32(); origin.z = rd.r_f32();
    const u16   gvid     = rd.r_u16();
    const float radius   = rd.r_f32();

    // Apply to host-self using the originator's radius (carried in the wire).
    apply_teleport_filtered(dest, heading, has_dir, origin, gvid, radius);

    // Re-broadcast verbatim to all peers, incl. originator (it suppressed its
    // local move and relies on this echo; dest dist 0 ≤ radius → it applies).
    XrrWriter w;
    xrr_write_teleport_payload(w, dest, heading, has_dir, origin, gvid, radius);
    send_rpc_all(XrrMsgType::TELEPORT_ALL, w.buf);
}

