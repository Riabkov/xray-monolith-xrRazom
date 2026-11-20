#include "stdafx.h"
#include "pch_script.h"
#include "xrr_rename_sync.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_settings.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../../xrEngine/xr_object_list.h"
#include <algorithm>

// Strips '%' (nicknames render through printf-style CGameFont::Out) and '"'
// (every store it passes through treats quotes specially); caps at 63 bytes
// (the HELLO snapshot buffer m_nickname_hello[64]). Inner spaces survive.
xr_string xrr_sanitize_player_name(pcstr raw)
{
    if (!raw) return {};
    xr_string name(raw);
    name.erase(std::remove_if(name.begin(), name.end(),
                           [](char character) { return character == '%' || character == '"'; }), name.end());
    // Cut before the trim, so a cut landing on a space cannot leave one trailing:
    // the host rejects any name this would still change.
    if (name.size() > 63) name.resize(63);
    const char* ws = " \t\r\n";
    const size_t first = name.find_first_not_of(ws);
    if (first == xr_string::npos) return {};
    const size_t last = name.find_last_not_of(ws);
    return name.substr(first, last - first + 1);
}

namespace {

// This machine's copy of a player: the live object for nameplate and chat, the
// CSE so later spawns, join bulks and the PDA ranking carry the name too.
void set_player_display_name(u16 avatar_id, pcstr name)
{
    if (avatar_id == u16(-1) || avatar_id == 0 || !name || !name[0]) return;

    CObject* obj = Level().Objects.net_Find(avatar_id);
    if (CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj))
        iown->ChangeName(name);

    if (const CALifeSimulator* alife = ai().get_alife())
    {
        CSE_Abstract* se = alife->objects().object(avatar_id, true);
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            trader->m_character_name_str = name;
            trader->m_character_name     = TranslateName(name);
        }
    }
}

// Direct CSE field writes, not se_actor:set_character_name: that binding
// triggers an ALife serialization that re-enters Lua.
void set_local_actor_display_name(pcstr name)
{
    if (!name || !name[0] || !g_pGameLevel) return;

    CActor* actor = Actor();
    if (CInventoryOwner* iown = smart_cast<CInventoryOwner*>(actor))
        iown->ChangeName(name);

    if (!actor) return;
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        CSE_Abstract* se = alife->objects().object(actor->ID(), true);
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            trader->m_character_name_str = name;
            trader->m_character_name     = TranslateName(name);
        }
    }
}

void fire_on_name_changed(lua_State* L, u64 netid, pcstr old_name, pcstr new_name,
                          bool is_self)
{
    if (!L) return;
    xrr_lua_push_u64_str(L, netid);  // u64 rule — decimal string, never lua_Number
    lua_pushstring(L, old_name);
    lua_pushstring(L, new_name);
    lua_pushboolean(L, is_self);
    xrr_lua_call_safe(L, "OnNameChanged", 4);
}

void fire_on_name_rejected(lua_State* L, u8 reason, pcstr attempted)
{
    if (!L) return;
    lua_pushnumber(L, reason);
    lua_pushstring(L, attempted);
    xrr_lua_call_safe(L, "OnNameRejected", 2);
}

void send_request(XrrPeer& peer, pcstr new_name)
{
    XrrWriter writer;
    writer.w_u8(XRR_NAME_REQUEST);
    writer.w_str(new_name ? new_name : "");
    peer.net.send_to_host_reliable(XrrMsgType::PLAYER_NAME_CHANGE, writer.buf);
}

// Every ready peer, the renamed one included. A joining peer is skipped safely:
// its join bulk is built from the re-keyed PeerDb and carries the new name.
void send_notify(XrrHost& host, u64 netid, pcstr old_name, pcstr new_name)
{
    XrrWriter writer;
    writer.w_u8(XRR_NAME_NOTIFY);
    writer.w_u64(netid);
    writer.w_str(old_name ? old_name : "");
    writer.w_str(new_name ? new_name : "");
    host.net.send_rpc_all(XrrMsgType::PLAYER_NAME_CHANGE, writer.buf);
}

void send_reject(XrrHost& host, HSteamNetConnection conn, u8 reason, pcstr attempted)
{
    XrrWriter writer;
    writer.w_u8(XRR_NAME_REJECT);
    writer.w_u8(reason);
    writer.w_str(attempted ? attempted : "");
    host.net.send_rpc_to_conn(conn, XrrMsgType::PLAYER_NAME_CHANGE, writer.buf);
}

// Stricter than the HELLO check, which reuses offline peer_db entries so a
// reconnect restores its identity; a rename must not take one over.
u8 validate_name_collision(XrrHost& host, u64 requester_netid,
                           bool requester_is_host,
                           const xr_string& current, const xr_string& new_name)
{
    const xr_string new_key = XrrPeerDb::to_lower(new_name.c_str());

    // Case-only self-rename (alice → Alice): allowed, skips the collision scan.
    if (new_key == XrrPeerDb::to_lower(current.c_str()))
        return XRR_NAME_OK;

    for (const auto& info : host.net.get_player_manager()->peers())
        if (info.netid != requester_netid && XrrPeerDb::to_lower(info.nickname.c_str()) == new_key)
            return XRR_NAME_TAKEN_ACTIVE;

    if (!requester_is_host &&
        XrrPeerDb::to_lower(host.net.get_nickname()) == new_key)
        return XRR_NAME_TAKEN_HOST;

    for (const auto& kv : host.net.peer_db())
        if (kv.first == new_key)
            return kv.second.connected ? XRR_NAME_TAKEN_ACTIVE : XRR_NAME_TAKEN_OFFLINE;

    return XRR_NAME_OK;
}

// Single-threaded on the dispatch tick, so netid → nick → db stays consistent.
void host_apply_name_change(XrrHost& host, lua_State* L, u64 netid,
                            HSteamNetConnection reply_conn, pcstr requested)
{
    XrrPlayerManager& players = *host.net.get_player_manager();
    const bool is_self = (netid == host.net.get_my_snetid());

    const xr_string current = is_self ? xr_string(host.net.get_nickname())
                                      : players.peer_nickname(netid);
    if (current.empty()) return;  // requester vanished mid-flight — drop silently

    const xr_string new_name = xrr_sanitize_player_name(requested);
    const u8 verdict = new_name.empty()
        ? u8(XRR_NAME_INVALID)
        : validate_name_collision(host, netid, is_self, current, new_name);

    if (verdict != XRR_NAME_OK)
    {
        xr_string attempted = new_name;
        if (attempted.empty())
        {
            attempted = requested ? requested : "";
            if (attempted.size() > 63) attempted.resize(63);
        }
        Msg("[xrRazom][rename] rejected '%s' → '%s' (reason %u)",
            current.c_str(), attempted.c_str(), verdict);
        if (reply_conn != k_HSteamNetConnection_Invalid)
            send_reject(host, reply_conn, verdict, attempted.c_str());
        else
        {
            // Roll xrr_player_name back to the name in use, or Options keeps
            // offering one the host refuses on every Apply.
            xrr_settings_persist_player_name(host.net.get_nickname());
            fire_on_name_rejected(L, verdict, attempted.c_str());
        }
        return;
    }

    if (is_self)
    {
        // The host has no peer_db entry and no PeerInfo; its avatar clones on the
        // peers refresh via NOTIFY.
        host.net.set_nickname(new_name.c_str());
        xrr_settings_persist_player_name(new_name.c_str());
        set_local_actor_display_name(new_name.c_str());
    }
    else
    {
        // HELLO accept ensures the entry exists, so a false means the identity model broke.
        if (!host.net.peer_db().rename(current.c_str(), new_name.c_str()))
            Msg("![xrRazom][rename] peer_db has no entry for '%s' — identity not re-keyed",
                current.c_str());
        players.rename_peer(netid, new_name.c_str());
        set_player_display_name(host.net.dummies().avatar_id(netid), new_name.c_str());
    }

    Msg("[xrRazom][rename] '%s' → '%s' (netid=%llu%s)",
        current.c_str(), new_name.c_str(), netid, is_self ? ", host" : "");

    send_notify(host, netid, current.c_str(), new_name.c_str());
    fire_on_name_changed(L, netid, current.c_str(), new_name.c_str(), is_self);
}

} // namespace

void xrr_request_name_change(pcstr new_name)
{
    if (XrrHost* host = xrr_host())
        host_apply_name_change(*host, host->net.lua_state(), host->net.get_my_snetid(),
                               k_HSteamNetConnection_Invalid, new_name ? new_name : "");
    else if (XrrPeer* peer = xrr_peer())
        send_request(*peer, new_name ? new_name : "");
}

void xrr_handle_player_name_change(XrrUp& up)
{
    const u8 sub = up.rd.r_u8();

    switch (sub)
    {
    case XRR_NAME_REQUEST:
    {
        XrrStrView name = up.rd.r_str();
        if (!up.rd.good()) return;

        XrrPlayerManager& players = *up.host.net.get_player_manager();
        const u64 netid = up.sender;
        if (!players.is_ready(netid))
        {
            // The peer-side applier gates on is_join_complete(), so this is a
            // race or a stale install.
            Msg("[xrRazom][rename] REQUEST dropped: sender not ready (netid=%llu)", netid);
            return;
        }
        const xr_string requested(name.ptr, name.len);
        host_apply_name_change(up.host, up.L, netid, up.conn, requested.c_str());
        return;
    }

    default:
        Msg("![xrRazom][rename] unknown sub-action %u", sub);
        return;
    }
}

void xrr_handle_player_name_change(XrrDown& down)
{
    const u8 sub = down.rd.r_u8();

    switch (sub)
    {
    case XRR_NAME_NOTIFY:
    {
        const u64  netid = down.rd.r_u64();
        XrrStrView oldv  = down.rd.r_str();
        XrrStrView newv  = down.rd.r_str();
        if (!down.rd.good()) return;

        const xr_string old_name(oldv.ptr, oldv.len);
        const xr_string new_name(newv.ptr, newv.len);
        const bool is_self = (netid == down.peer.net.get_my_snetid());

        if (is_self)
        {
            // Persisted now: the next HELLO must carry the accepted name, or the
            // re-keyed sidecar entry is orphaned.
            down.peer.net.set_nickname(new_name.c_str());
            xrr_settings_persist_player_name(new_name.c_str());
            set_local_actor_display_name(new_name.c_str());
        }
        else
        {
            // Best-effort: if the clone isn't spawned yet, its spawn reads the
            // current (already renamed) name from the host anyway.
            set_player_display_name(down.peer.net.dummies().avatar_id(netid), new_name.c_str());
        }

        fire_on_name_changed(down.L, netid, old_name.c_str(), new_name.c_str(), is_self);
        return;
    }

    case XRR_NAME_REJECT:  // the requester only
    {
        const u8   reason = down.rd.r_u8();
        XrrStrView att    = down.rd.r_str();
        if (!down.rd.good()) return;

        const xr_string attempted(att.ptr, att.len);
        // As on the host: roll xrr_player_name back to the name in use.
        xrr_settings_persist_player_name(down.peer.net.get_nickname());
        fire_on_name_rejected(down.L, reason, attempted.c_str());
        return;
    }

    default:
        Msg("![xrRazom][rename] unknown sub-action %u", sub);
        return;
    }
}
