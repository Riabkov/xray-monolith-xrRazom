#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_info_filter.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../sync/xrr_join_sync.h"
#include "../sync/xrr_container_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_trade_sync.h"
#include "../sync/xrr_send_to_peer.h"
#include "../sync/xrr_possession.h"   // xrr_transfer_item (host-as-giver gift)
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_relation_sync.h"
#include "../sync/xrr_news_i18n.h"
#include "../sync/xrr_pstor_serialize.h"
#include "../sync/xrr_pstor_types.h"
#include "Level.h"
#include "ai_space.h"
#include "game_graph.h"
#include "script_engine.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_time_manager.h"
#include "xrServer_Objects_ALife.h"  // CSE_ALifeObject::flCanSave (ground-drop save exclusion)
#include "xrServer_Objects_ALife_Items.h"  // CSE_ALifeItemPDA::m_original_owner (own system PDA)
#include "inventory_item.h"
#include "PhysicsShellHolder.h"
#include "ai_object_location.h"
#include "Actor.h"
#include "UIGameSP.h"        // xrr_infoportion_diag_event: talk-menu-shown check
#include "ui/UITalkWnd.h"    // xrr_infoportion_diag_event: talk-menu-shown check
#include <steam/isteamnetworkingsockets.h>
#include "eatable_item.h"
#include "WeaponAmmo.h"
#include "WeaponMagazinedWGrenade.h"
#include "InventoryBox.h"     // xrr_host_container_held_item (in-container addon facts)
#include "entity_alive.h"     // xrr_host_container_held_item (corpse check)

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

// ── Difficulty re-push (mid-game host settings change) ───────────────────────
// Gameplay/economy difficulty is a session rule: the peer's options sections are
// blocked by xrr_patch_difficulty, so the host's values are the only source.
// Re-sends the JOIN_DIFFICULTY blob (whole diff_game/diff_eco tables + trader
// condition override) to every ready peer — the peer applies it through the
// same OnJoinDifficulty handler the join bulk uses.
void XrrNetManager::resync_difficulty()
{
    if (!m_is_host || !is_session_active() || !m_L) return;
    for (const auto& p : m_players.peers())
        if (m_players.is_ready(p.netid))
            XrrJoinSync::difficulty(p.conn, p.netid, m_L);
}

// ── Internal send helpers ─────────────────────────────────────────────────────

const xr_vector<HSteamNetConnection>& XrrNetManager::ready_conns(
    HSteamNetConnection exclude, bool include_joining)
{
    static xr_vector<HSteamNetConnection> conns;   // see the header on lifetime
    conns.clear();
    for (const auto& p : m_players.peers())
    {
        // An invalid `exclude` means "no exclusion" — an invalid peer conn is
        // still listed, so the fan-out reports it as the failed send it is.
        if (exclude != k_HSteamNetConnection_Invalid && p.conn == exclude) continue;
        if (!include_joining && !m_players.is_ready(p.netid)) continue;
        conns.push_back(p.conn);
    }
    return conns;
}

void XrrNetManager::send_rpc_all(XrrMsgType type, const xr_vector<u8>& payload)
{
    const auto& conns = ready_conns();
    if (conns.empty()) return;
    m_rpc.broadcast_reliable(conns, type, payload);
}

bool XrrNetManager::send_rpc_all_incl_joining(XrrMsgType type, const xr_vector<u8>& payload)
{
    const auto& conns = ready_conns(k_HSteamNetConnection_Invalid, /*include_joining=*/true);
    if (conns.empty()) return true;   // nobody to be out of sync with
    return m_rpc.broadcast_reliable(conns, type, payload);
}

void XrrNetManager::send_rpc_all_unreliable(XrrMsgType type, const xr_vector<u8>& payload)
{
    const auto& conns = ready_conns();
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
    // Unknown netid = the message is DROPPED. Silently, until now — which makes
    // a genuinely lost payload indistinguishable from a delivered one. It is a
    // real possibility for anything sent across a peer's own level teardown
    // (the save-load gear bundle is sent ~3 s after its detach notice), so say
    // so rather than leaving the next investigation to infer it from absence.
    Msg("![xrRazom] send_rpc_to: no connected peer %llu — msg 0x%02X dropped (%u bytes)",
        netid, (u32)static_cast<u8>(type), (u32)payload.size());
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
    w.w_u16(static_cast<u16>(attacker_host_id));   // 0 = no / non-NPC attacker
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

    // One-way channel with no ack: without this line a gesture that never shows
    // up on the other machine cannot be told from one that was never sent.
    const char* drop = m_is_host
        ? (ready_conns().empty()   ? " [DROPPED: no ready peer]" : "")
        : (m_client.is_connected() ? "" : " [DROPPED: not connected]");
    Msg("%s[xrRazom][peer-anim] send '%s' flags=0x%02X dur=%.2f item='%s' snd='%s'%s",
        drop[0] ? "!" : "", motion ? motion : "", (u32)flags, duration,
        item_section ? item_section : "", sound ? sound : "", drop);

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

// Flag 0x10: the clip is authored full-body but must play as a torso-only
// overlay (play_use_anim would otherwise route it to the full-body override,
// freezing the legs). For stock stalker_animation.omf consumable clips —
// currently the stoya_kurit_in2 smoking drag.
void XrrNetManager::rpc_peer_anim_torso_item(pcstr motion, float duration, pcstr sound, pcstr item)
{
    send_peer_anim(motion, 0x01u | 0x02u | 0x10u, duration, sound, item);
}

void XrrNetManager::rpc_peer_anim_loop_item(pcstr motion, float duration, pcstr sound, pcstr item)
{
    send_peer_anim(motion, 0x01u | 0x02u | 0x04u, duration, sound, item);
}

// Flag 0x08: abort whatever gesture this player's avatar is holding and drop
// its prop, ahead of the deadline. For gestures that end on an event rather
// than a timer — a rescue hold the player breaks early.
void XrrNetManager::rpc_peer_anim_cancel()
{
    send_peer_anim("", 0x08u, 0.f, "", "");
}

void XrrNetManager::rpc_interact(u16 obj_id, u8 type, bool state)
{
    XrrWriter w;
    w.w_u32(obj_id);
    w.w_u8(type);
    w.w_bool(state);
    send_up_or_fanout(XrrMsgType::INTERACT, w.buf);
}

// WORLD_USE_INTENT — peer → host use-verb envelope; the verb string routes
// through the host-side registry in xrr_use_intent.script (see xrr_net_rpc.h).
void XrrNetManager::rpc_use_intent(pcstr verb, u16 obj_id, u8 state, pcstr args)
{
    XrrWriter w;
    w.w_str(verb ? verb : "");
    w.w_u32(obj_id);
    w.w_u8(state);
    w.w_str(args ? args : "");
    Msg("[xrRazom][use] → verb=%s obj=%u state=%u", verb ? verb : "", obj_id, state);
    send_to_host_reliable(XrrMsgType::WORLD_USE_INTENT, w.buf);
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

// Zone FM channel clock — one transition (see RADIO_CHANNEL_STATE).
void XrrNetManager::rpc_radio_channel_state(u8 channel, u8 kind, pcstr name)
{
    if (!name || !*name) return;
    XrrWriter w;
    w.w_u8(channel);
    w.w_u8(kind);
    w.w_str(name);
    send_rpc_all(XrrMsgType::RADIO_CHANNEL_STATE, w.buf);
}

// Dynamic tasks keep their generated parameters (radio frequency, target map, item
// sections) in the actor pstor under the task_id key — written host-side by the
// task's on_init effect while the offer is built. The peer's give_task replays the
// task but never runs that effect, so its title/description functors
// (task_functor.general_fate_name & friends) find no var and render an EMPTY name.
// Ship the host's entry with the task; this is the same data JOIN_ACTOR_PSTOR
// carries, which is why a rejoin used to be the only cure.
static void write_task_pstor_var(XrrWriter& w, pcstr task_id)
{
    lua_State* L = task_id ? ai().script_engine().lua() : nullptr;
    if (!L || !xrr_lua_collect_table(L, "xrr_get_actor_pstor", nullptr))
    {
        w.w_u8(PSTOR_NIL);
        return;
    }
    lua_getfield(L, -1, task_id);
    pstor_write_value(w, L, -1, 3);
    lua_pop(L, 2);              // value, pstor table
}

void XrrNetManager::rpc_get_task(pcstr task, u32 giver_id, u16 stage, u32 target_id,
                                 pcstr title, pcstr descr)
{
    // A personal task never goes on the wire, in either direction — guarded here
    // rather than at the callers so the give, the check_task rebroadcast and the
    // target-drift rebroadcast are all covered at once.
    if (XrrJoinSync::xrr_task_is_local(task)) return;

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
    // The host's already-resolved text. Without it the peer re-runs the task's
    // title/descr functors against its own machine-local state — wrong for any
    // functor that reads what only the giving machine has, and nil for some,
    // which reaches CGameTask::SetTitle_script as a NULL pcstr. "" means the
    // host had none either; the peer's functor wrap floors it.
    w.w_str(title ? title : "");
    w.w_str(descr ? descr : "");
    write_task_pstor_var(w, task);
    send_rpc_all(XrrMsgType::TASK_UPDATE, w.buf);
}

// Assault-task "Unknown enemy" red spot (see TASK_ENEMY_SPOT in xrr_net_rpc.h).
// squad_srv_id is the enemy squad's srv id; resolved to a mirrorable member
// (commander) exactly like task targets so the peer anchor chain applies.
void XrrNetManager::rpc_task_enemy_spot(pcstr task_id, bool show, u32 squad_srv_id)
{
    XrrWriter w;
    w.w_u8(show ? 1 : 0);
    w.w_str(task_id ? task_id : "");
    if (show)
    {
        const u32 anchor = XrrJoinSync::resolve_task_marker_anchor(squad_srv_id);
        w.w_u32(anchor);
        XrrJoinSync::write_task_shadow_meta(w, anchor);
    }
    send_rpc_all(XrrMsgType::TASK_ENEMY_SPOT, w.buf);
}

void XrrNetManager::rpc_forced_task_state(pcstr task_id, u8 state)
{
    if (XrrJoinSync::xrr_task_is_local(task_id)) return;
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
    // Peer → host: a peer's own personal task is never asked for either. Pseudo-ids
    // (__barrier_*, __companion_*) are never in the registry and pass through.
    if (XrrJoinSync::xrr_task_is_local(task_id)) return;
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

// PEER_VAR — same shape both directions (str key, str value); empty value
// deletes. Peer set → host persists in PeerDb; host push → peer mirror.
void XrrNetManager::rpc_peer_var_set(pcstr key, pcstr value)
{
    XrrWriter w;
    w.w_str(key);
    w.w_str(value ? value : "");
    send_to_host_reliable(XrrMsgType::PEER_VAR, w.buf);
}

void XrrNetManager::rpc_peer_var_push(u64 peer_netid, pcstr key, pcstr value)
{
    XrrWriter w;
    w.w_str(key);
    w.w_str(value ? value : "");
    send_rpc_to(peer_netid, XrrMsgType::PEER_VAR, w.buf);
}

void XrrNetManager::local_peer_var_store(pcstr key, pcstr value)
{
    if (!key || !key[0]) return;
    if (!value || !value[0])
        m_local_peer_vars.erase(key);
    else
        m_local_peer_vars[key] = value;
}

pcstr XrrNetManager::local_peer_var(pcstr key) const
{
    if (!key || !key[0]) return "";
    auto it = m_local_peer_vars.find(key);
    return (it != m_local_peer_vars.end()) ? it->second.c_str() : "";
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

// ── PLAYER_NAME_CHANGE — mid-session host-validated rename ───────────────────
// Reader + validation/apply logic live in xrr_rename_sync.cpp.

// Peer asks the host to validate + apply a rename. The host applies its own
// rename directly (xrr_request_name_change routes it), never through this.
void XrrNetManager::rpc_request_name_change(pcstr new_name)
{
    if (is_host() || !m_client.is_connected()) return;

    XrrWriter w;
    w.w_u8(XRR_NAME_REQUEST);
    w.w_str(new_name ? new_name : "");
    send_to_host_reliable(XrrMsgType::PLAYER_NAME_CHANGE, w.buf);
}

// Host broadcasts an accepted rename to every ready peer — including the renamed
// one, which applies set_nickname + persists xrr_player_name off its own NOTIFY.
// Not-yet-ready peers are skipped safely: their join bulk / avatar spawn is built
// from the already re-keyed PeerDb + PeerInfo and carries the new name.
void XrrNetManager::rpc_broadcast_name_change(u64 netid, pcstr old_name, pcstr new_name)
{
    if (!is_host()) return;

    XrrWriter w;
    w.w_u8(XRR_NAME_NOTIFY);
    w.w_u64(netid);
    w.w_str(old_name ? old_name : "");
    w.w_str(new_name ? new_name : "");
    send_rpc_all(XrrMsgType::PLAYER_NAME_CHANGE, w.buf);
}

// Host rejects the requester's rename — targeted, carries the attempted name for
// the localized notice (reason codes: XrrNameChangeReason).
void XrrNetManager::rpc_send_name_change_reject(HSteamNetConnection conn, u8 reason,
                                                pcstr attempted)
{
    if (!is_host()) return;

    XrrWriter w;
    w.w_u8(XRR_NAME_REJECT);
    w.w_u8(reason);
    w.w_str(attempted ? attempted : "");
    send_rpc_to_conn(conn, XrrMsgType::PLAYER_NAME_CHANGE, w.buf);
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

// Targeted variant — one peer, same wire shape. Join-time seed (emit_join_sync_to):
// the joiner's avatar mirrors spawn from the neutral xrr_avatar section and the
// broadcast mirror only fires on change, so without this a joiner never learns the
// current community of the players already in the session (white party-HUD marker).
void XrrNetManager::rpc_disguise_mirror_to(u64 to_netid, u64 player_netid, pcstr community)
{
    if (!is_host()) return;
    if (!community || !community[0]) return;

    XrrWriter w;
    w.w_u64(player_netid);
    w.w_str(community);
    send_rpc_to(to_netid, XrrMsgType::DISGUISE_MIRROR, w.buf);
}

void XrrNetManager::rpc_broadcast_my_disguise(pcstr community)
{
    if (!is_host()) return;
    rpc_disguise_mirror(get_my_snetid(), community);
}

// DISGUISE_RESTORE — seed/arm the owning peer's disguise state at (re)spawn. Always
// sent (empty = not disguised): the peer's PEER_DISGUISE reporter stays DISARMED
// until this arrives, so its first report can't race ahead with the stale
// "true faction, undisguised" state and wipe a restored disguise off the proxy.
void XrrNetManager::rpc_disguise_restore(u64 peer_netid, pcstr community)
{
    if (!is_host()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    send_rpc_to(peer_netid, XrrMsgType::DISGUISE_RESTORE, w.buf);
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

// peer → host: a looted NPC PDA revealed stash `box_id` (static all.spawn
// invbox — identity id on both machines). Host assigns the authoritative
// content and places its own map spot, which the stash channel then
// broadcasts to every peer.
void XrrNetManager::rpc_pda_stash_reveal(u32 box_id, pcstr spot_type, pcstr hint)
{
    XrrWriter w;
    w.w_u32(box_id);
    w.w_str(spot_type ? spot_type : "");
    w.w_str(hint ? hint : "");
    send_to_host_reliable(XrrMsgType::PDA_STASH_REVEAL, w.buf);
}

// ── MUTANT_LOOT — host-authoritative mutant-corpse loot (xrr_net_rpc.h) ──────

// peer → host: take the open-lock on a dead mutant mirror and get the host's
// rolled loot table back (STATE). Returns false when the corpse is not one of
// ours (crow / peer-local corpse) — the caller falls back to the untouched
// vanilla local path.
bool XrrNetManager::rpc_mutant_loot_request(u16 local_corpse_id)
{
    if (m_is_host || !is_session_active()) return false;
    if (!m_mirrors.is_mirror_or_corpse(local_corpse_id)) return false;
    XrrWriter w;
    w.w_u8(XRR_MLOOT_REQUEST);
    w.w_u16(local_corpse_id);
    send_to_host_reliable(XrrMsgType::MUTANT_LOOT, w.buf);
    return true;
}

// peer → host: UI closed — write the remaining table back and release the
// lock. The table is staged Lua-side (xrr_get_mutant_close_table returns and
// clears it) because the wire shape is a pstor blob serialized off the stack.
void XrrNetManager::rpc_mutant_loot_close(u16 local_corpse_id, bool more_loot)
{
    if (m_is_host || !is_session_active()) return;
    if (!m_mirrors.is_mirror_or_corpse(local_corpse_id)) return;
    lua_State* L = ai().script_engine().lua();
    if (!L) return;

    XrrWriter w;
    w.w_u8(XRR_MLOOT_CLOSE);
    w.w_u16(local_corpse_id);
    w.w_u8(more_loot ? 1 : 0);

    lua_getglobal(L, "xrr_get_mutant_close_table");
    if (lua_isfunction(L, -1) && lua_pcall(L, 0, 1, 0) == 0)
    {
        pstor_write_value(w, L, -1, 3);
        lua_pop(L, 1);
    }
    else
    {
        lua_pop(L, 1);          // non-function or pcall error string
        w.w_u8(PSTOR_NIL);
    }
    send_to_host_reliable(XrrMsgType::MUTANT_LOOT, w.buf);
}

// host → all peers: the corpse's looted flag changed outside a peer's own UI
// session (host player / host NPC looted it, or a close/disconnect released
// the lock with loot remaining) — peers mirror the flag locally.
void XrrNetManager::rpc_mutant_looted_edge(u16 host_corpse_id, bool looted)
{
    if (!m_is_host || !is_session_active()) return;
    XrrWriter w;
    w.w_u8(XRR_MLOOT_LOOTED);
    w.w_u16(host_corpse_id);
    w.w_u8(looted ? 1 : 0);
    send_rpc_all(XrrMsgType::MUTANT_LOOT, w.buf);
}

// host → all peers: opaque RF-receiver frequency-table blob (see RF_BIND).
void XrrNetManager::rpc_rf_bind(const char* blob, size_t blob_len)
{
    XrrWriter w;
    const auto* b = reinterpret_cast<const u8*>(blob);
    w.buf.insert(w.buf.end(), b, b + blob_len);
    send_rpc_all(XrrMsgType::RF_BIND, w.buf);
}

void XrrNetManager::rpc_emission_psy(bool is_psy, bool active, u32 y, u32 mo, u32 d, u32 h, u32 mi, u32 s,
                                     u32 delta, u32 ay, u32 amo, u32 ad, u32 ah, u32 ami, u32 as)
{
    // Two independent halves. The inited_time anchor (y..s) resumes a running
    // emission at the host's phase; the schedule (delta + the last_*_time anchor
    // ay..as) is the countdown to the next one and ships even at rest — ay == 0
    // means "no schedule". Components only (no clock arithmetic) — generate_time()
    // can't take a negative second offset.
    XrrWriter w;
    w.w_bool(is_psy);
    w.w_bool(active);
    w.w_u16(static_cast<u16>(y));
    w.w_u8(static_cast<u8>(mo));
    w.w_u8(static_cast<u8>(d));
    w.w_u8(static_cast<u8>(h));
    w.w_u8(static_cast<u8>(mi));
    w.w_u8(static_cast<u8>(s));
    w.w_u32(delta);
    w.w_u16(static_cast<u16>(ay));
    w.w_u8(static_cast<u8>(amo));
    w.w_u8(static_cast<u8>(ad));
    w.w_u8(static_cast<u8>(ah));
    w.w_u8(static_cast<u8>(ami));
    w.w_u8(static_cast<u8>(as));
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

    lua_pop(m_L, 1);  // result table

    send_rpc_all(XrrMsgType::ANOMALY_ZONES_SYNC, w.buf);
    Msg("[xrRazom] AnomalyZonesSync broadcast: %d zones", zone_count);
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

// ── Info-portion channel diagnostics (see decl in xrr_net_manager.h) ─────────
// Bounded output by construction: per-name 10s logging window (3 lines, 10 when
// the talk window is open — those arrivals are the click-breaking ones), excess
// collapsed into one summary line on the next event after rollover; oscillation
// warning at >=4 events per name in 5s, muted 60s per name after firing.
namespace
{
    struct InfoPDiagRec
    {
        u32 win_start      = 0;  // 10s logging window
        u16 win_events     = 0;
        u16 win_logged     = 0;
        u32 osc_start      = 0;  // 5s oscillation window
        u16 osc_events     = 0;
        u32 osc_mute_until = 0;
    };

    bool infop_talk_menu_shown()
    {
        CUIGameSP* ui = smart_cast<CUIGameSP*>(CurrentGameUI());
        return ui && ui->TalkMenu && ui->TalkMenu->IsShown();
    }
}

void xrr_infoportion_diag_event(pcstr name, bool inbound, bool is_disable)
{
    // Co-op sessions only — the outbound hook also fires in solo play, where
    // nothing reaches the wire and the log lines would be pure noise.
    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->has_active_peers()) return;

    static xr_map<shared_str, InfoPDiagRec> s_records;

    const u32 now  = Device.dwTimeGlobal;
    const bool talk = infop_talk_menu_shown();
    InfoPDiagRec& r = s_records[shared_str(name)];

    if (now - r.win_start > 10000)
    {
        if (r.win_events > r.win_logged)
            Msg("[xrRazom] InfoP %s: +%u more in last 10s (log rate-limited)",
                name, u32(r.win_events - r.win_logged));
        r.win_start  = now;
        r.win_events = 0;
        r.win_logged = 0;
    }
    ++r.win_events;
    if (r.win_logged < (talk ? u16(10) : u16(3)))
    {
        ++r.win_logged;
        Msg("[xrRazom] InfoP %s %c%s%s", inbound ? "recv" : "send",
            is_disable ? '-' : '+', name, talk ? " [talk-open]" : "");
    }

    if (now - r.osc_start > 5000)
    {
        r.osc_start  = now;
        r.osc_events = 0;
    }
    ++r.osc_events;
    if (r.osc_events >= 4 && now >= r.osc_mute_until)
    {
        Msg("! [xrRazom] INFO-PORTION OSCILLATION: %s - %u events in 5s; "
            "dialog-click-breaking churn, candidate for BlockInfoPortion or state alignment",
            name, u32(r.osc_events));
        r.osc_mute_until = now + 60000;
    }
}

void XrrNetManager::rpc_info_portion(pcstr name, HSteamNetConnection originator)
{
    if (m_applying_remote_info_portion) return;  // reflexive guard
    if (!name || !*name) return;
    if (xrr::infofilter::is_local(name)) return;  // per-machine state, never sync
    if (!is_host() && xrr_peer_suppress_condlist_info()) return;  // host re-derives + sets this latch itself
    if (originator == k_HSteamNetConnection_Invalid)  // locally originated (not host relay)
        xrr_infoportion_diag_event(name, /*inbound=*/false, /*is_disable=*/false);
    XrrWriter w;
    w.w_u16(1);
    w.w_str(name);
    route_any_to_any(XrrMsgType::JOIN_INFO_PORTIONS, w.buf, originator);
}

void XrrNetManager::rpc_info_portion_disabled(pcstr name, HSteamNetConnection originator)
{
    if (m_applying_remote_info_portion) return;
    if (!name || !*name) return;
    if (xrr::infofilter::is_local(name)) return;  // per-machine state, never sync
    if (!is_host() && xrr_peer_suppress_condlist_info()) return;  // host re-derives + sets this latch itself
    if (originator == k_HSteamNetConnection_Invalid)  // locally originated (not host relay)
        xrr_infoportion_diag_event(name, /*inbound=*/false, /*is_disable=*/true);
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

void XrrNetManager::rpc_player_item_drop(const XrrItemSnapshot& snap, float x, float y,
                                          float z, u32 lvid, u16 gvid, u32 shared_id)
{
    XrrWriter w;
    w.w_u8(XRR_INTENT_DROP);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(lvid);
    w.w_u16(gvid);
    w.w_u32(shared_id);
    // Full item snapshot LAST (variable length). Carries section, condition,
    // addons, upgrades, ammo AND the per-item se_object blob (from_item captured
    // it), so the host's materialised world copy is CSE-baked fully-formed —
    // a bare section+condition wire made every peer-dropped item revert to its
    // section default on the host (naked weapon after save-load).
    snap.write(w);
    send_up_or_fanout(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_player_item_pickup(pcstr section, float x, float y, float z,
                                            u32 shared_id)
{
    XrrWriter w;
    w.w_u8(XRR_INTENT_TAKE_GROUND);
    w.w_str(section);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_u32(shared_id);
    send_up_or_fanout(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::request_entity_despawn(u16 se_id)
{
    XrrWriter w;
    w.w_u32(se_id);
    if (!m_is_host && m_client.is_connected())
        m_rpc.send_reliable(m_client.connection(), XrrMsgType::DESPAWN_REQUEST, w.buf);
}

// ── Delta-inventory senders (peer → host, ITEM_INTENT ops ADD/REMOVE/MUTATE) ─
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
    w.w_u8(XRR_INTENT_MUTATE);
    w.w_u32(peer_item_id);
    w.w_u16(mask);
    return true;
}

void XrrNetManager::rpc_inv_item_add(u32 peer_item_id, const XrrItemSnapshot& snap,
                                     u8 slot, u8 place)
{
    if (!xrr_inv_send_ready(this)) return;
    XrrWriter w;
    w.w_u8(XRR_INTENT_ADD);
    w.w_u32(peer_item_id);
    snap.write(w);
    w.w_u8(slot);
    w.w_u8(place);
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_remove(u32 peer_item_id, u8 reason)
{
    if (!xrr_inv_send_ready(this)) return;
    XrrWriter w;
    w.w_u8(XRR_INTENT_REMOVE);
    w.w_u32(peer_item_id);
    w.w_u8(reason);             // XrrInvRemoveReason (§1.5)
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_condition(u32 peer_item_id, float condition)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_CONDITION)) return;
    w.w_f32(condition);
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_count(u32 peer_item_id, u16 count)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_COUNT)) return;
    w.w_u16(count);
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_ammo(u32 peer_item_id, u16 ammo_elapsed, u8 ammo_type)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE)) return;
    // Ascending mask-bit order: AMMO_ELAPSED (0x04) then AMMO_TYPE (0x100).
    w.w_u16(ammo_elapsed);
    w.w_u8(ammo_type);
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_gl(u32 peer_item_id, u8 gl_grenades)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_GL_GRENADES)) return;
    w.w_u8(gl_grenades);        // underbarrel GL packed byte (type<<6 | count)
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_addon_state(u32 peer_item_id, u8 addon_state)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_ADDON_STATE)) return;
    w.w_u8(addon_state);
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_slot_place(u32 peer_item_id, u8 slot, u8 place)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_SLOT | INV_F_PLACE)) return;
    w.w_u8(slot);
    w.w_u8(place);
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_remaining_uses(u32 peer_item_id, u8 remaining_uses)
{
    XrrWriter w;
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_REMAINING_USES)) return;
    w.w_u8(remaining_uses);
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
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
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
}

void XrrNetManager::rpc_inv_item_mutate_se(u32 peer_item_id, const xr_vector<u8>& se_blob)
{
    XrrWriter w;
    // se_object blob only — read LAST in handle_inv_item_op.
    if (!xrr_begin_inv_mutate(this, w, peer_item_id, INV_F_SE_DATA)) return;
    xrr_write_se_blob_field(w, se_blob);
    send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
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
    // avatar drop would mis-attribute an ITEM_INTENT REMOVE to the peer's PeerDb
    // (unknown-pid drift-recovery storm). Skip only a KNOWN non-actor owner — at
    // drop time H_Parent may already be cleared, and a null owner must still fall
    // through so a legit local drop is never suppressed.
    if (CObject* parent = item->object().H_Parent())
        if (Actor() && parent->ID() != Actor()->ID()) return;

    pcstr section = item->object().cNameSect().c_str();
    if (!section || !section[0]) return;

    const u16 obj_id       = item->object().ID();
    const u32 peer_item_id = static_cast<u32>(obj_id);

    // Never ask the host to put a use-animation prop anywhere. It tracks no copy
    // of one (xrr_on_actor_item_take refuses it), so a REMOVE would name an
    // unknown id — and the world arm below would ground a section that has no
    // cform, which is the shape that kills a host in Feel::Vision::o_new.
    if (xrr_section_is_anim_prop(section)) return;

    // Consumed eatable (medkit, food, drink) — the engine ejects the empty
    // husk via SetDropManual.  Skip the world-spawn message (no lootable
    // ghost on host), but still emit ITEM_INTENT REMOVE so host's PeerDb
    // drops the now-gone item without waiting for snapshot heartbeat.
    if (CEatableItem* eat = item->cast_eatable_item())
    {
        if (eat->Empty())
        {
            mgr->rpc_inv_item_remove(peer_item_id, XRR_INV_RM_CONSUMED);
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
            mgr->rpc_inv_item_remove(peer_item_id, XRR_INV_RM_DEPLETED);
            return;
        }
    }

    // Trade transfer (actor → live NPC) or container transfer (actor → box /
    // corpse): the item moved to another owner, not onto the ground.
    // xrr_notify_trade_transfer / xrr_suppress_if_container marked it just
    // before TransferItem fired the GE_TRADE_SELL event that triggers this
    // OnItemDrop, and the trade / container intent (ITEM_INTENT) already carries it to
    // the host. Skip the world-spawn channel, but still emit ITEM_INTENT REMOVE
    // so host's PeerDb drops the item — otherwise it lingers in PeerDb and is
    // duplicated on the peer's next rejoin (the item ends up both in the
    // container AND restored to the actor's inventory).
    if (xrr_is_trade_transfer(obj_id) || xrr_is_container_transfer(obj_id))
    {
        mgr->rpc_inv_item_remove(peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    // Peer-to-peer gift (RMB "Send To" submenu): send_peer_give_item marks the
    // item before it sends the intent. Skip the world-spawn channel — the item
    // is going to the recipient, not to the ground.
    if (xrr_is_send_to_peer_transfer(obj_id))
    {
        mgr->rpc_inv_item_remove(peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    // The verb is detaching this item from our own actor because the HOST said
    // so (a gift we sent, now answered; any future host-stated move out of our
    // inventory). It is a possession change, not a drop — answering with
    // PLAYER_ITEM_DROP would ask the host to put on the ground the item it just
    // handed to someone else. PeerDb still needs the REMOVE: the item has left
    // this peer's inventory either way.
    if (xrr_verb_is_moving_own_item(obj_id))
    {
        mgr->rpc_inv_item_remove(peer_item_id, XRR_INV_RM_TRANSFERRED);
        return;
    }

    // We are DESTROYING this entity ourselves, right now — the detach we are
    // answering is the GE_OWNERSHIP_REJECT the teardown emits on its way out, not
    // a drop. Sending PLAYER_ITEM_DROP here would ask the host to spawn on the
    // ground the very item that is being destroyed.
    //
    // An ITEM_REMOVE(CONSUME) has the owner release an item out of its OWN
    // inventory, and unlike the eatable-husk and spent-box arms above, a
    // consumed quest item hits none of the earlier early-outs. The
    // guard is deliberately the general predicate rather than a consume-specific
    // mark — ANY local release of an actor-held item has always had this bug, the
    // husk / box / trade arms just happened to cover the cases that occurred.
    // No REMOVE is emitted here: the release itself fires
    // xrr_on_alife_actor_item_release, which sends it (idempotent either way).
    if (xrr_release_in_flight(obj_id))
        return;

    const Fvector& pos = actor->Position();
    CGameObject* go = smart_cast<CGameObject*>(actor);
    u32 lvid = go ? go->ai_location().level_vertex_id() : 0;
    u16 gvid = go ? go->ai_location().game_vertex_id() : 0;

    // Once on the ground the item is host-authoritative: the host spawns its own
    // copy below and re-sends it (JOIN_WORLD_ITEMS / ITEM_SPAWN) after
    // every transition / rejoin. Exclude the local copy from the peer's saves —
    // otherwise the cross-level transition autosave resurrects it alongside the
    // host's re-send (ground-item dupe on return). The live CObject's cached
    // m_server_flags copy is untouched (no respawn happens here), so grenade
    // Useful()/pickup behaviour is unchanged; xrr_on_actor_item_take restores
    // the SE flag if this peer picks the item back up.
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(obj_id, true))
            if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
                ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

    // World-item channel: the id is the SHARED id, so the host
    // transfers its avatar-held entity out to the world — or, for an item this
    // peer minted itself, promotes the leased id into one. The full snapshot is
    // the §4.5 refresh applied before the move becomes visible (and the spawn
    // payload on the promotion arm), so a dropped modified weapon keeps
    // addons/upgrades/ammo through a host save-load. No host→dropper echo is
    // needed any more: the id never changed, so a later ITEM_MOVE / ITEM_REMOVE
    // for it resolves against our own entity through the handler's identity path.
    mgr->rpc_player_item_drop(XrrItemSnapshot::from_item(item), pos.x, pos.y, pos.z,
                              lvid, gvid, peer_item_id);

    // Delta-inventory channel: host updates PeerDb entry for this peer.
    // TRANSFERRED, and now literally true — PLAYER_ITEM_DROP rides ahead of this
    // on the same reliable stream, so by the time the host handles the REMOVE the
    // entity is re-parented to the world and §1.5's parent test makes the destroy
    // a no-op. Only consumed / depleted still destroy the avatar's copy.
    mgr->rpc_inv_item_remove(peer_item_id, XRR_INV_RM_TRANSFERRED);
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

    // The animation that spawned this prop will consume it here, locally, within
    // the second. Reporting it would have the host mint an avatar copy whose only
    // remaining lifecycle is our REMOVE — and if the session ends inside that
    // window, the copy outlives the animation as a phantom in PeerDb.
    if (xrr_section_is_anim_prop(section)) return;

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

    // Entering the actor's inventory: make the SE saveable again. Ground-item
    // mirrors and re-picked own drops carry flCanSave=FALSE from the world-item
    // channel (host-authoritative while on the ground); left FALSE, the item
    // would silently vanish from the peer's own saves (inventory children are
    // can_save-filtered too). No-op for items that never went through the
    // ground channel.
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(obj_id, true))
            if (CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se))
                ao->m_flags.set(CSE_ALifeObject::flCanSave, TRUE);

    // This seam no longer sends TAKE_GROUND. A routed pickup's intent
    // leaves game_cl_GameState::SendPickUpEvent BEFORE any local take (this
    // hook then fires when the dest-self ITEM_MOVE applies), a local pickup of
    // a peer-local item has nothing to tell the host, and the source side of a
    // trade / container / gift acquisition was handled by its own intent. The
    // old marker fork (trade/container/send-to transfers skipping the pickup
    // send) died with the send; the markers themselves survive for the drop
    // bridge and the container arrived-hooks.
    //
    // What remains is the delta-inventory channel: ITEM_INTENT ADD gives the
    // host's PeerDb the entry with full per-item state — without it anything
    // acquired mid-session vanishes on the peer's next rejoin. An
    // adoption-failed item names its local id here and the host refuses it
    // loudly — the accepted cost of deleting the mirror map.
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
//
// Every mutation seam below is symmetric now. A PEER reports its own
// item upward with ITEM_INTENT MUTATE; the HOST, whose items every peer mirrors
// inside its host-avatar copy, states them downward with ITEM_STATE — same
// mask, same fields, opposite direction (§2.2). Before this, a host-side
// repair / consume / reload simply never reached the mirrors. Both directions
// share this actor-owned filter and the per-item rate caps.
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

// The gate above answers "is this mine"; this one answers "is this mine to
// SAY". They differ for the length of one host-issued verb apply: the peer is
// then replaying an instruction, and everything the replay writes — the
// refresh's condition, the slot CInventory::Take assigns — was authored by the
// host. Reporting it back is noise, and it lands ahead of the ADD that
// registers the item, which is the false "drift" the recovery resend answers.
// Inert on the host: only the peer's move verb arms the flag.
static CInventoryItem* xrr_own_item_to_voice(u16 item_id)
{
    if (xrr_verb_applying()) return nullptr;
    CInventoryItem* itm = xrr_actor_owned_item(item_id);
    // A use-animation prop is never a fact worth voicing: it lives for the length
    // of one animation and the script that spawned it consumes it. Voicing its
    // mutations would name an item the other side deliberately does not track.
    if (itm && xrr_section_is_anim_prop(itm->object().cNameSect().c_str())) return nullptr;
    return itm;
}

// Host-only widening of the gate above for the ADDON seams: the host can flip
// a weapon's addon bitfield while the weapon is parented to a BOX or CORPSE
// (its own container/loot UI — vanilla Detach fires wherever the weapon
// lives). Peers mirror both holder classes, so the fact channel must speak for
// them: the actor-owned gate alone dropped the in-place GL detach — the
// spawned GL rode the creation seam but the weapon's ITEM_STATE(ADDON_STATE)
// was never sent, so every peer kept the launcher attached (scope/sil
// survived only because their detach is a section SWAP covered by
// destroy+creation). Live NPCs stay
// excluded — that inventory class converges via its own channel.
static bool xrr_host_container_held_item(u16 item_id)
{
    CObject* obj = Level().Objects.net_Find(item_id);
    CInventoryItem* itm = obj ? smart_cast<CInventoryItem*>(obj) : nullptr;
    if (!itm) return false;
    CObject* parent = itm->object().H_Parent();
    if (!parent) return false;
    if (smart_cast<CInventoryBox*>(parent)) return true;
    CEntityAlive* ea = smart_cast<CEntityAlive*>(parent);
    return ea && !ea->g_Alive();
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
    if (!xrr_own_item_to_voice(item_id)) return;

    const u8 slot  = static_cast<u8>(std::min(item->CurrSlot(), u16(0xFE)));
    const u8 place = static_cast<u8>(item->CurrPlace());
    mgr->rpc_inv_item_mutate_slot_place(static_cast<u32>(item_id), slot, place);
}

// ── Engine-bridge: weapon reload (magazine fill + ammo box consumption) ─────

void xrr_on_weapon_reload(u16 weapon_id, u16 new_ammo_elapsed, u8 ammo_type,
                          u16 box_id, u16 box_count)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(weapon_id)) return;

    if (mgr->is_host())
    {
        // GL weapons included: the emitter reads the live weapon's canonical
        // magazines, so one call covers primary + underbarrel without repeating
        // the PerformSwitchGL correction below.
        xrr_broadcast_item_state(weapon_id, INV_F_AMMO_ELAPSED | INV_F_AMMO_TYPE | INV_F_GL_GRENADES);
        if (box_id != 0 && box_count > 0)
            xrr_broadcast_item_state(box_id, INV_F_COUNT);
        return;
    }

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
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(weapon_id)) return;

    if (mgr->is_host())
    {
        xrr_broadcast_item_state(weapon_id, INV_F_GL_GRENADES);
        return;
    }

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
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        // Actor-held OR box/corpse-held (in-container addon change) — see
        // xrr_host_container_held_item.
        if (xrr_own_item_to_voice(weapon_id) || xrr_host_container_held_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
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
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        // Only the bitfield: the consumed addon's disappearance rides the
        // destroy hook (ITEM_REMOVE(DESTROY)) — its container arm covers the
        // in-box/corpse case the same way the actor/avatar arm covers a player.
        // Actor-held OR box/corpse-held: an in-place attach onto a weapon
        // inside a container is the detach seam's mirror image.
        if (xrr_own_item_to_voice(weapon_id) || xrr_host_container_held_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
    mgr->rpc_inv_item_mutate_addon_state(static_cast<u32>(weapon_id), new_addon_state);
    // The addon was absorbed into the weapon's bitfield — the item is gone.
    mgr->rpc_inv_item_remove(static_cast<u32>(consumed_item_id), XRR_INV_RM_CONSUMED);
}

// ── Engine-bridge: weapon addon detached (CWeaponMagazined::Detach) ─────────
// The attach seam's mirror image, and the only one of the pair that was never
// wired. Just the bitfield: the addon the base class spawns back into the owner
// is a creation, and both machines already have a channel for that (the peer's
// OnItemTake → ITEM_INTENT ADD, the host's own creation seam). This is why
// the SECTION-SWAP detach and the IN-PLACE detach need different plumbing —
// §3.4 of the wave 6 plan is the same split seen from the engine side.

void xrr_on_weapon_addon_detached(u16 weapon_id, u8 new_addon_state)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (mgr->is_host())
    {
        // Actor-held OR box/corpse-held: the in-place GL detach inside a
        // container is exactly the case the actor-only gate dropped — see
        // xrr_host_container_held_item.
        if (xrr_own_item_to_voice(weapon_id) || xrr_host_container_held_item(weapon_id))
            xrr_broadcast_item_state(weapon_id, INV_F_ADDON_STATE);
        return;
    }
    if (!xrr_own_item_to_voice(weapon_id)) return;
    mgr->rpc_inv_item_mutate_addon_state(static_cast<u32>(weapon_id), new_addon_state);
}

// ── Engine-bridge: item upgrade installed (mechanic) ────────────────────────

void xrr_on_item_upgrade_installed(u16 item_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    CInventoryItem* itm = xrr_own_item_to_voice(item_id);
    if (!itm) return;

    if (mgr->is_host())
    {
        xrr_broadcast_item_state(item_id, INV_F_UPGRADES);
        return;
    }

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
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(item_id)) return;
    if (mgr->is_host())
    {
        xrr_broadcast_item_state(item_id, INV_F_REMAINING_USES);
        return;
    }
    mgr->rpc_inv_item_mutate_remaining_uses(static_cast<u32>(item_id), new_uses);
}

// ── Deferred per-item parts (se_object) resync ──────────────────────────────
// An item's Lua-side se_object table (per-part condition, mod state) is invisible
// to the engine item sync, so a plain condition MUTATE leaves it stale on the
// other machine. The trigger is the se_save_var wrap → xrr_mark_se_object_dirty,
// which routes every item write here whatever wrote it (a repair's set_parts_con,
// item_parts.evaluate_parts minting or re-rolling, any mod key).
//
// The capture is deferred ~100 ms rather than taken at the seam: writers rewrite
// the table across several calls on one frame (a workshop repair runs
// set_condition, then set_parts_con), and one capture after they settle is both
// cheaper and correct. Whether a queued id may actually be voiced is the drain's
// call, not the enqueue's — the owner of the item decides.
struct XrrPendingPartsResync { u16 item_id; u32 ready_at_ms; };
static xr_vector<XrrPendingPartsResync> s_pending_parts_resync;

void xrr_enqueue_parts_resync(u16 item_id)
{
    // Reached for every se_object write on an item, solo included, where nothing
    // drains the queue — refuse here rather than accumulate.
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    const u32 ready = Device.dwTimeGlobal + 100;   // a later frame, after set_parts_con
    for (auto& e : s_pending_parts_resync)
        if (e.item_id == item_id) { e.ready_at_ms = ready; return; }   // coalesce bursts
    s_pending_parts_resync.push_back({ item_id, ready });
}

void xrr_tick_pending_parts_resync()
{
    if (s_pending_parts_resync.empty()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active())
    {
        s_pending_parts_resync.clear();   // no session — drop
        return;
    }

    const u32 now = Device.dwTimeGlobal;
    // Index-based, and each entry is COPIED before it is acted on: capturing a
    // blob runs Lua (the parts mint), whose se_save_var write re-enters
    // xrr_enqueue_parts_resync and can reallocate this very vector. The
    // compaction still holds — write never overtakes read, and an entry appended
    // mid-pass is simply visited by this pass.
    size_t write = 0;
    for (size_t read = 0; read < s_pending_parts_resync.size(); ++read)
    {
        const XrrPendingPartsResync e = s_pending_parts_resync[read];
        if (now < e.ready_at_ms)
        {
            s_pending_parts_resync[write++] = e;   // not ready — keep
            continue;
        }
        // Ownership decides the voice. Host: its own inventory OR a box/corpse
        // item — the same widening the ADDON seams use (:1652), because a peer
        // mirrors both holder classes and cannot evaluate what it doesn't own.
        // Peer: its own inventory only; everything else is the host's to state.
        // The rest drops silently and by design — a live NPC's stock converges
        // through its own channel, ground items through world-items, and an item
        // dropped / traded / destroyed inside the defer window has no pid left
        // (a MUTATE for a gone pid trips host drift-recovery).
        const u16 id = e.item_id;
        if (mgr->is_host())
        {
            if (xrr_actor_owned_item(id) || xrr_host_container_held_item(id))
                xrr_broadcast_item_state(id, INV_F_SE_DATA);
        }
        else if (xrr_actor_owned_item(id))
        {
            mgr->rpc_inv_item_mutate_se(static_cast<u32>(id),
                                        xrr_capture_item_se_blob(id));
        }
        // ready entries are processed (or dropped) — not carried forward
    }
    s_pending_parts_resync.erase(s_pending_parts_resync.begin() + write,
                                 s_pending_parts_resync.end());
}

// ── Engine-bridge: CInventoryItem condition set ─────────────────────────────
// Both the Lua chokepoint (discrete=true: workshop / field repair / degrade) and
// per-shot CInventoryItem::ChangeCondition (discrete=false) funnel here. Anomaly's
// periodic Lua tickers (item_device battery drain, item_artefact degradation) also
// hit the discrete path every few seconds. Apply a per-item rate-cap so only
// meaningful jumps (>= 1%) reach the wire — workshop / degrade writes propagate,
// battery drift catches up gradually.
// The per-part table is NOT queued from here. It moves independently of the
// condition float — a one-part swap can leave the average unchanged, below this
// cap — so it is queued by the seam that actually rewrites it: the se_save_var
// wrap → xrr_mark_se_object_dirty.

void xrr_on_item_condition_set(u16 item_id, float new_condition, bool discrete)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!xrr_own_item_to_voice(item_id)) return;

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

    // Same rate cap on both sides — the host's battery drain is no more worth a
    // message than the peer's.
    if (mgr->is_host())
        xrr_broadcast_item_state(item_id, INV_F_CONDITION);
    else
        mgr->rpc_inv_item_mutate_condition(static_cast<u32>(item_id), new_condition);
}

// ── Engine-bridge: alife release for an actor-owned item ────────────────────
// Walks the alife parent chain so attached scopes (parent = weapon, weapon's
// parent = actor) still resolve through their carrier. Catches workshop
// ingredient consumption, depleted toolkits, attached addons, degrade-to-zero
// — all server-side destructions that bypass CActor::OnItemDrop.

void xrr_on_alife_actor_item_release(u16 item_id, u16 parent_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Host arm: an alife release is the OTHER way an item dies, and it never
    // reaches Process_event_destroy — so the destroy hook's container arm
    // cannot see it. The §3.4 section swap is exactly this path:
    // alife_clone_weapon ends in `alife_release(se_obj)` (_g_patches.script),
    // which destroys the pre-swap weapon inside its container — without this
    // arm every other machine keeps the old scoped weapon as a ghost next to
    // the new clone. Same holder set as the destroy hook — players and
    // containers, never a live NPC.
    if (mgr->is_host())
    {
        xrr_on_host_alife_item_release(item_id, parent_id);
        return;
    }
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
            // Server-side destruction (workshop ingredient, depleted toolkit,
            // degrade-to-zero, absorbed addon, the pre-swap weapon a
            // `menu_scope` detach clones away from) — the entity genuinely died.
            mgr->rpc_inv_item_remove(static_cast<u32>(item_id), XRR_INV_RM_DEPLETED);
            // The send side of the ghost-tracking question. The host logs the
            // REMOVE only when it destroys something, so "no line" there was
            // ambiguous between "never sent" and "arrived and no-op'd"; this
            // half disambiguates it. Capped — an ammo aggregation pass releases
            // boxes in bursts.
            static u32 s_release_lines = 0;
            if (s_release_lines < 40)
            {
                ++s_release_lines;
                CSE_Abstract* se = ai().alife().objects().object(item_id, true);
                Msg("[xrRazom][diag] InvRemove sent: id=%u sec=%s parent=%u (hops=%d)",
                    item_id, se ? se->s_name.c_str() : "<gone>", parent_id, hops);
            }
            return;
        }
        CSE_Abstract* p = ai().alife().objects().object(cur, true);
        if (!p) return;
        cur = p->ID_Parent;
    }
}

// ── PDA notification broadcast ───────────────────────────────────────────────

void XrrNetManager::rpc_game_news(const xr_vector<XrrNewsPart>& caption_parts,
                                  const xr_vector<XrrNewsPart>& text_parts,
                                  pcstr texture,
                                  u32 delay, u32 show_time, u8 type,
                                  pcstr sound)
{
    if (!is_host()) return;
    XrrWriter w;
    XrrNewsI18n::write_parts(w, caption_parts);
    XrrNewsI18n::write_parts(w, text_parts);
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

// ── Mines sync (txr_mines.plant_bomb forwarding) ────────────────────────────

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

void XrrNetManager::rpc_time_advance_request(u16 minutes, u8 reason)
{
    if (is_host()) return;   // peer-only request to the host authority
    XrrWriter w;
    w.w_u16(minutes);
    w.w_u8(reason);
    send_to_host_reliable(XrrMsgType::TIME_ADVANCE_REQUEST, w.buf);
}

void XrrNetManager::rpc_peer_screen_msg(u64 target_netid, u8 kind, pcstr arg)
{
    if (!is_host()) return;
    XrrWriter w;
    w.w_u8(kind);
    w.w_str(arg ? arg : "");
    send_rpc_to(target_netid, XrrMsgType::PEER_SCREEN_MSG, w.buf);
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
    XrrWriter w;
    w.w_u64(get_my_snetid());            // host answers a refusal to this peer alone
    send_to_host_reliable(XrrMsgType::PEER_QUICKSAVE_REQUEST, w.buf);
}

void XrrNetManager::send_peer_load_last_save_request()
{
    send_to_host_reliable(XrrMsgType::PEER_LOAD_LAST_SAVE_REQUEST, xr_vector<u8>{});
}

// TRANSITION_PENDING — accept-time "a level transition is coming" notice.
// Empty payload; routing is the whole message (host: fan out except the
// originator, peer: up to the host, which relays + fades itself).
void XrrNetManager::notify_transition_pending(HSteamNetConnection originator)
{
    route_any_to_any(XrrMsgType::TRANSITION_PENDING, xr_vector<u8>{}, originator);
    // Latch so on_host_level_change's seam C skips re-notifying for a transition
    // whose accept-time seam (A: Lua wrap / B: PEER_LEVEL_REQUEST) already fired.
    m_transition_notice_sent = true;
}

void XrrNetManager::broadcast_game_saved(pcstr save_name)
{
    if (!m_is_host) return;
    XrrWriter w;
    w.w_str(save_name);
    send_rpc_all(XrrMsgType::HOST_GAME_SAVED, w.buf);
}

// ── Peer-to-peer item gift (ITEM_INTENT GIVE) ───────────────────────────────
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
    w.w_u8(XRR_INTENT_GIVE);
    w.w_u64(sender_netid);
    w.w_u64(target_netid);
    w.w_str(get_nickname());   // recipient shows "<nick> sent you an item!"
    snap.write(w);   // snapshot carries the per-item se_object blob (from_item)

    // Mark in-flight so the OnItemDrop bridge — if it fires while the item
    // leaves our inventory — checks xrr_is_send_to_peer_transfer and skips
    // PLAYER_ITEM_DROP, so no ground ghost spawns under the sender.
    xrr_mark_send_to_peer_transfer(item_id);

    // ── Send BEFORE the local teardown ───────────────────────────────────────
    // The order used to be destroy-then-send, and under the possession model
    // that destroys the very entity the gift is supposed to move: our
    // xrr_release_entity's GE_DESTROY is processed inline (CLevel::Send →
    // Server->OnMessage, Level_network.cpp:305) → xrr_on_alife_actor_item_release
    // → ITEM_INTENT REMOVE, which would reach the host AHEAD of this message and
    // find the item still parented to our avatar. Sending first makes the host
    // re-parent it to the recipient, so the REMOVE behind us is the no-op §1.5
    // intends. Same ordering the drop bridge established (DROP, then REMOVE).
    //
    // Host-as-giver EXCEPTION: the transfer + its ITEM_MOVE facts go
    // FIRST, the gift message second. The send-first rationale above is about
    // the GIVER's own ITEM_INTENT REMOVE racing the gift — the host sends no
    // ITEM_INTENT to itself, so it doesn't apply here — while the recipient
    // NEEDS the dest-self ITEM_MOVE ahead of the gift message on the same
    // reliable lane, so its existing copy is re-parented before the gift
    // handler's presence check runs (else it adopt-squats and mints
    // identity-less).
    bool moved = false;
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

        // Host as giver: this IS the shared entity, so hand it to the
        // recipient's avatar instead of destroying it — same one entity, id
        // intact, which is what lets the recipient keep it. Only when that
        // cannot happen (recipient avatar not live) do we fall back to the
        // destroy the peer path uses.
        // The transfer's own ownership seam states the ITEM_MOVE, with the
        // per-recipient dest-self rewrite done in broadcast_item_move — and it
        // fires during the transfer, so the fact still precedes the
        // gift relay below on the same reliable lane.
        const u32 avatar_h = player_dummy_host_id(target_netid);
        if (avatar_h != 0)
            moved = xrr_transfer_item(item_id, static_cast<u16>(avatar_h),
                                      nullptr, &snap);
        if (!moved)
            Msg("![xrRazom][send-to] gift %s(%u) -> avatar of %llu could not be transferred "
                "— destroying our copy, recipient spawns its own",
                snap.section.c_str(), item_id, target_netid);

        send_rpc_to(target_netid, XrrMsgType::ITEM_INTENT, w.buf);
    }
    else
    {
        send_to_host_reliable(XrrMsgType::ITEM_INTENT, w.buf);
    }

    // HOST ONLY. This is the host's own fallback for a transfer it tried and
    // could not complete (recipient avatar not live) — it owns the entity, so
    // destroying it is a decision it is entitled to make.
    //
    // The peer arm used to land here too, unconditionally, and that was the
    // defect: a peer destroyed its copy the moment it clicked "Send To",
    // before the host had transferred anything or said a word. The host's
    // handler DOES do the right thing — xrr_transfer_item on the shared
    // entity, whose seam states the ITEM_MOVE — but it had to skip the giver
    // ("its copy is already destroyed"), so the giver ended up with no entity
    // for an item it now had to mirror, and every later fact about it was
    // refused. Same class as the optimistic detach release already deleted
    // elsewhere.
    //
    // The peer now does NOTHING locally: it sends the intent and applies the
    // ITEM_MOVE that comes back, exactly like a drop or a container put (both
    // of which already keep their local entity alive — this was the only send
    // seam that destroyed).
    if (m_is_host && !moved)
    {
        if (const CALifeSimulator* alife_const = ai().get_alife())
        {
            if (alife_const->objects().object(item_id, true))
                xrr_release_entity(item_id);
        }
    }

    Msg("[xrRazom][send-to] sent target=%llu sec=%s item=%u moved=%d",
        target_netid, snap.section.c_str(), item_id, moved ? 1 : 0);
}

// Host-sourced synthesized gift — see the declaration comment. No entity moves
// and no transfer is attempted: the payload deliberately carries item_id 0xFFFF
// so the recipient's presence/adopt checks fall through to a fresh local spawn.
void XrrNetManager::send_gift_section_to_peer(u64 target_netid, pcstr section, float condition)
{
    if (!m_is_host)                          return;
    if (!is_session_active())                return;
    if (!section || !*section)               return;
    if (target_netid == 0 || target_netid == get_my_snetid())
    {
        Msg("![xrRazom][use] gift-section %s: host cannot target itself", section);
        return;
    }

    XrrItemSnapshot snap;
    snap.section   = section;
    snap.condition = condition;

    XrrWriter w;
    w.w_u8(XRR_INTENT_GIVE);
    w.w_u64(0);              // host-as-sender sentinel
    w.w_u64(target_netid);
    w.w_str("");             // empty nick = quiet grant, no gift tip
    snap.write(w);
    send_rpc_to(target_netid, XrrMsgType::ITEM_INTENT, w.buf);
    Msg("[xrRazom][use] gift-section %s cond=%.2f -> %llu", section, condition, target_netid);
}

// ── Player-to-player money transfer (MONEY_TRANSFER) ─────────────────────────
// Sender side. Money is per-machine authoritative, so clamp + deduct happen
// here and the wire only carries the delta; the receive/relay/refund half
// lives in xrr_rpc_player_sync.cpp.

u32 XrrNetManager::send_money_transfer(u64 target_netid, u32 amount)
{
    if (!is_session_active() || !g_pGameLevel) return 0;
    if (amount == 0) return 0;

    CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
    if (!actor) return 0;

    const u32 have = actor->get_money();
    if (have == 0) return 0;
    if (amount > have) amount = have;   // overdraft sends everything

    if (m_is_host)
    {
        // No refund leg exists for the host's own sends — verify the target's
        // connection BEFORE deducting.
        if (target_netid == 0 || target_netid == get_my_snetid())
        {
            Msg("![xrRazom][money] host send-to-self ignored");
            return 0;
        }
        const XrrPlayerManager::PeerInfo* target = nullptr;
        for (const auto& p : m_players.peers())
            if (p.netid == target_netid) { target = &p; break; }
        if (!target)
        {
            Msg("![xrRazom][money] send: peer %llu not connected — nothing sent", target_netid);
            return 0;
        }

        actor->set_money(have - amount, true);

        XrrWriter w;
        w.w_u8(XRR_MONEY_SEND);
        w.w_u64(0);                 // sender_netid: 0 = host
        w.w_u64(target_netid);
        w.w_str(get_nickname());
        w.w_u32(amount);
        send_rpc_to_conn(target->conn, XrrMsgType::MONEY_TRANSFER, w.buf);
        Msg("[xrRazom][money] sent %u to peer %llu (host sender)", amount, target_netid);
        return amount;
    }

    actor->set_money(have - amount, true);

    XrrWriter w;
    w.w_u8(XRR_MONEY_SEND);
    w.w_u64(get_my_snetid());
    w.w_u64(target_netid);
    w.w_str(get_nickname());
    w.w_u32(amount);
    send_to_host_reliable(XrrMsgType::MONEY_TRANSFER, w.buf);
    Msg("[xrRazom][money] sent %u to %llu (via host)", amount, target_netid);
    return amount;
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
    // Party-follow radius in metres (0 = whole level). Carried in the wire so
    // behaviour follows the initiator's setting, not the recipient's.
    const float radius = float(g_xrr_teleport_radius);
    // Host sits at `origin` (its own pre-teleport pos) → applies to itself.
    apply_teleport_filtered(dest, heading, has_dir, origin, gvid, radius);
    if (m_players.peers().empty()) return;
    XrrWriter w;
    xrr_write_teleport_payload(w, dest, heading, has_dir, origin, gvid, radius);
    send_rpc_all(XrrMsgType::TELEPORT_ALL, w.buf);
    Msg("[xrRazom][tp] host TELEPORT_ALL dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, radius);
}

void XrrNetManager::send_teleport_request(const Fvector& dest, float heading, bool has_dir,
                                          const Fvector& origin, u16 gvid)
{
    if (m_is_host) return;  // host path is send_teleport_all
    const float radius = float(g_xrr_teleport_radius);
    XrrWriter w;
    xrr_write_teleport_payload(w, dest, heading, has_dir, origin, gvid, radius);
    send_to_host_reliable(XrrMsgType::PEER_TELEPORT_REQUEST, w.buf);
    Msg("[xrRazom][tp] peer PEER_TELEPORT_REQUEST dest=(%.1f,%.1f,%.1f) r=%.0f",
        dest.x, dest.y, dest.z, radius);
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

