#include "stdafx.h"
#include "pch_script.h"
#include "xrr_rename_sync.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_settings.h"   // xrr_settings_persist_player_name
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../../xrEngine/xr_object_list.h"  // Level().Objects.net_Find
#include <algorithm>

// ── PLAYER_NAME_CHANGE: mid-session player rename ─────────────────────────────
// Nickname is the PRIMARY KEY of a peer's persisted identity (XrrPeerDb), so the
// host validates every rename and applies it atomically on the dispatch tick:
// identity re-key + routing + display + NOTIFY broadcast. Validation is stricter
// than the HELLO join check — it also rejects offline peer_db entries, because
// renaming INTO one would absorb someone else's persisted loadout/relations.

namespace {

// Trim, strip '%' (nicknames render through printf-style CGameFont::Out — see
// xrr_nameplates.cpp) and '"' (a quote in a name is never wanted and every store
// it passes through — user.ltx, the peer_db sidecar — treats it specially), cap
// at 63 bytes (the HELLO snapshot buffer m_nickname_hello[64], which is also the
// xrr_player_name buffer). Inner spaces survive. Returns "" when nothing does.
xr_string sanitize_player_name(pcstr raw)
{
    if (!raw) return {};
    xr_string s(raw);
    s.erase(std::remove_if(s.begin(), s.end(),
                           [](char c) { return c == '%' || c == '"'; }), s.end());
    const char* ws = " \t\r\n";
    const size_t b = s.find_first_not_of(ws);
    if (b == xr_string::npos) return {};
    const size_t e = s.find_last_not_of(ws);
    s = s.substr(b, e - b + 1);
    if (s.size() > 63) s.resize(63);
    return s;
}

// Refresh the display name on this machine's live copy of a player (host: the
// proxy stalker; peer: the local clone) — live object for the nameplate / chat
// author, CSE so future spawns, join bulks and the PDA ranking carry it too.
void set_player_display_name(u16 client_id, pcstr name)
{
    if (client_id == u16(-1) || client_id == 0 || !name || !name[0]) return;

    CObject* obj = Level().Objects.net_Find(client_id);
    if (CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj))
        iown->ChangeName(name);

    if (const CALifeSimulator* alife = ai().get_alife())
    {
        CSE_Abstract* se = alife->objects().object(client_id, true);
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            // Same fields spawn_peer_proxy seeds (xrr_peer_proxy.cpp).
            trader->m_character_name_str = name;
            trader->m_character_name     = TranslateName(name);
        }
    }
}

// The renamed player's OWN actor on its own machine: live name (trade window,
// dialog header, PDA) + the actor CSE character name (saves / ranking) — the
// same pair actor_on_first_update seeds via se_actor:set_character_name
// (xrr_callbacks.script). Direct CSE field writes, NOT the Lua binding — that
// one triggers an ALife serialization that re-enters Lua (see the deferred
// xrr_set_charname time event).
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

// Peer asks the host to validate + apply a rename. The host applies its own
// rename directly (xrr_request_name_change routes it), never through this.
void send_request(XrrNetManager* mgr, pcstr new_name)
{
    if (mgr->is_host() || !mgr->is_connected_to_host()) return;

    XrrWriter w;
    w.w_u8(XRR_NAME_REQUEST);
    w.w_str(new_name ? new_name : "");
    mgr->send_to_host_reliable(XrrMsgType::PLAYER_NAME_CHANGE, w.buf);
}

// Host broadcasts an accepted rename to every ready peer — including the renamed
// one, which applies set_nickname + persists xrr_player_name off its own NOTIFY.
// Not-yet-ready peers are skipped safely: their join bulk / avatar spawn is built
// from the already re-keyed PeerDb + PeerInfo and carries the new name.
void send_notify(XrrNetManager* mgr, u64 netid, pcstr old_name, pcstr new_name)
{
    if (!mgr->is_host()) return;

    XrrWriter w;
    w.w_u8(XRR_NAME_NOTIFY);
    w.w_u64(netid);
    w.w_str(old_name ? old_name : "");
    w.w_str(new_name ? new_name : "");
    mgr->send_rpc_all(XrrMsgType::PLAYER_NAME_CHANGE, w.buf);
}

// Host rejects the requester's rename — targeted, carries the attempted name for
// the localized notice (reason codes: XrrNameChangeReason).
void send_reject(XrrNetManager* mgr, HSteamNetConnection conn, u8 reason, pcstr attempted)
{
    if (!mgr->is_host()) return;

    XrrWriter w;
    w.w_u8(XRR_NAME_REJECT);
    w.w_u8(reason);
    w.w_str(attempted ? attempted : "");
    mgr->send_rpc_to_conn(conn, XrrMsgType::PLAYER_NAME_CHANGE, w.buf);
}

// Uniqueness check, host-side. Stricter than the HELLO join check
// (xrr_net_handshake.cpp): the join check deliberately REUSES offline peer_db
// entries (that's how reconnect restores an identity), but a rename must not be
// able to take one over. The requester's own entry is excluded via the case-only
// guard (its db key IS to_lower(current)).
u8 validate_name_collision(XrrNetManager* mgr, u64 requester_netid,
                           bool requester_is_host,
                           const xr_string& current, const xr_string& new_name)
{
    const xr_string new_key = XrrPeerDb::to_lower(new_name.c_str());

    // Case-only self-rename (alice → Alice): allowed, skips the collision scan.
    if (new_key == XrrPeerDb::to_lower(current.c_str()))
        return XRR_NAME_OK;

    for (const auto& p : mgr->get_player_manager()->peers())
        if (p.netid != requester_netid && XrrPeerDb::to_lower(p.nickname.c_str()) == new_key)
            return XRR_NAME_TAKEN_ACTIVE;

    if (!requester_is_host &&
        XrrPeerDb::to_lower(mgr->get_nickname()) == new_key)
        return XRR_NAME_TAKEN_HOST;

    for (const auto& kv : mgr->peer_db())
        if (kv.first == new_key)
            return kv.second.connected ? XRR_NAME_TAKEN_ACTIVE : XRR_NAME_TAKEN_OFFLINE;

    return XRR_NAME_OK;
}

// Host-side validate + apply, shared by the peer REQUEST handler and the host's
// own rename (reply_conn = Invalid → result fires as local Lua callbacks).
// Single-threaded on the dispatch tick, so netid → nick → db stays consistent.
void host_apply_name_change(XrrNetManager* mgr, lua_State* L, u64 netid,
                            HSteamNetConnection reply_conn, pcstr requested)
{
    XrrPlayerManager& players = *mgr->get_player_manager();
    const bool is_self = (netid == mgr->get_my_snetid());

    const xr_string current = is_self ? xr_string(mgr->get_nickname())
                                      : players.peer_nickname(netid);
    if (current.empty()) return;  // requester vanished mid-flight — drop silently

    const xr_string new_name = sanitize_player_name(requested);
    const u8 verdict = new_name.empty()
        ? u8(XRR_NAME_INVALID)
        : validate_name_collision(mgr, netid, is_self, current, new_name);

    if (verdict != XRR_NAME_OK)
    {
        // Attempted name in the notice: the sanitized form when one survived,
        // else the raw request capped to nickname length.
        xr_string attempted = new_name;
        if (attempted.empty())
        {
            attempted = requested ? requested : "";
            if (attempted.size() > 63) attempted.resize(63);
        }
        Msg("[xrRazom][rename] rejected '%s' → '%s' (reason %u)",
            current.c_str(), attempted.c_str(), verdict);
        if (reply_conn != k_HSteamNetConnection_Invalid)
            send_reject(mgr, reply_conn, verdict, attempted.c_str());
        else
        {
            // Own request refused: put the name still in use back in
            // xrr_player_name, or the Options box would keep offering a name the
            // host will refuse again on every Apply.
            xrr_settings_persist_player_name(mgr->get_nickname());
            fire_on_name_rejected(L, verdict, attempted.c_str());
        }
        return;
    }

    if (is_self)
    {
        // The host has no peer_db entry and no PeerInfo; its avatar clones on the
        // peers refresh via NOTIFY.
        mgr->set_nickname(new_name.c_str());
        xrr_settings_persist_player_name(new_name.c_str());
        set_local_actor_display_name(new_name.c_str());
    }
    else
    {
        // Order matters: peer_db().rename keys off the OLD nick. The entry is
        // guaranteed to exist (peer_db().ensure at HELLO accept) — a false here
        // means the identity model broke somewhere upstream.
        if (!mgr->peer_db().rename(current.c_str(), new_name.c_str()))
            Msg("![xrRazom][rename] peer_db has no entry for '%s' — identity not re-keyed",
                current.c_str());
        players.rename_peer(netid, new_name.c_str());
        set_player_display_name(mgr->player_dummy_client_id(netid), new_name.c_str());
    }

    Msg("[xrRazom][rename] '%s' → '%s' (netid=%llu%s)",
        current.c_str(), new_name.c_str(), netid, is_self ? ", host" : "");

    send_notify(mgr, netid, current.c_str(), new_name.c_str());
    fire_on_name_changed(L, netid, current.c_str(), new_name.c_str(), is_self);
}

} // namespace

void xrr_request_name_change(pcstr new_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;  // solo assigns the name directly

    if (mgr->is_host())
        host_apply_name_change(mgr, mgr->lua_state(), mgr->get_my_snetid(),
                               k_HSteamNetConnection_Invalid, new_name ? new_name : "");
    else
        send_request(mgr, new_name ? new_name : "");
}

void xrr_handle_player_name_change(lua_State* L, XrrReader& rd, HSteamNetConnection sender)
{
    const u8 sub = rd.r_u8();
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    switch (sub)
    {
    case XRR_NAME_REQUEST:  // host side
    {
        XrrStrView name = rd.r_str();
        if (!rd.good() || !mgr->is_host()) return;

        XrrPlayerManager& players = *mgr->get_player_manager();
        const u64 netid = players.netid_by_conn(sender);
        if (netid == 0 || !players.is_ready(netid))
        {
            // Not registered / still mid-join (Phase A) — the peer-side watcher
            // gates on IsJoinComplete, so this is a race or a stale install.
            Msg("[xrRazom][rename] REQUEST dropped: sender not ready (netid=%llu)", netid);
            return;
        }
        const xr_string requested(name.ptr, name.len);
        host_apply_name_change(mgr, L, netid, sender, requested.c_str());
        return;
    }

    case XRR_NAME_NOTIFY:  // peer side
    {
        const u64  netid = rd.r_u64();
        XrrStrView oldv  = rd.r_str();
        XrrStrView newv  = rd.r_str();
        if (!rd.good() || mgr->is_host()) return;

        const xr_string old_name(oldv.ptr, oldv.len);
        const xr_string new_name(newv.ptr, newv.len);
        const bool is_self = (netid == mgr->get_my_snetid());

        if (is_self)
        {
            // Own rename accepted: the next HELLO (reconnect / level transition)
            // must carry the accepted name or the re-keyed sidecar entry is
            // orphaned, so the sanitized name is persisted here and not left to
            // the next options Apply.
            mgr->set_nickname(new_name.c_str());
            xrr_settings_persist_player_name(new_name.c_str());
            set_local_actor_display_name(new_name.c_str());
        }
        else
        {
            // Best-effort: if the clone isn't spawned yet, its spawn reads the
            // current (already renamed) name from the host anyway.
            set_player_display_name(mgr->player_dummy_client_id(netid), new_name.c_str());
        }

        fire_on_name_changed(L, netid, old_name.c_str(), new_name.c_str(), is_self);
        return;
    }

    case XRR_NAME_REJECT:  // peer side (requester only)
    {
        const u8   reason = rd.r_u8();
        XrrStrView att    = rd.r_str();
        if (!rd.good() || mgr->is_host()) return;

        const xr_string attempted(att.ptr, att.len);
        // See the host self-reject path: roll xrr_player_name back to the name in use.
        xrr_settings_persist_player_name(mgr->get_nickname());
        fire_on_name_rejected(L, reason, attempted.c_str());
        return;
    }

    default:
        Msg("![xrRazom][rename] unknown sub-action %u", sub);
        return;
    }
}
