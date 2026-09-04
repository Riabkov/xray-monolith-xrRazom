#include "stdafx.h"
#include "pch_script.h"
#include "xrr_encyclopedia_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "xrr_lua_string_list.h"

// State (unlocked_notes/unlocked_articles) lives entirely in Lua as
// ui_pda_encyclopedia_tab module-locals, so this module is a thin transport:
// a Lua collector feeds the join bulk and Lua callbacks apply incoming
// sections through the saved vanilla unlock fns.  Loop-freedom is structural
// — the Lua apply callbacks call the SAVED originals, never the wrapped
// ones, so an applied section never re-enters the outbound wrapper.  Host
// fan-out for peer-originated unlocks is done explicitly below
// (send_unlocked with sender).

namespace XrrEncyclopediaSync
{

void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    const int n = xrr_emit_lua_string_list(conn, XrrMsgType::JOIN_ENCYCLOPEDIA, L,
                                           "xrr_collect_encyclopedia",
                                           "JoinEncyclopedia: collector");
    if (n > 0)
        Msg("[xrRazom] SyncJoinEncyclopedia: %d section(s) -> peer %llu", n, netid);
}

void handle_join_bulk(XrrReader& rd, lua_State* L)
{
    const u16 count = xrr_apply_lua_string_list(rd, L, "OnEncyclopediaBulk",
                                                /*skip_when_empty=*/false);
    Msg("[xrRazom] OnEncyclopediaBulk: applied %u section(s)", count);
}

void send_unlocked(XrrNetManager* mgr, pcstr section, HSteamNetConnection originator)
{
    if (!section || !*section) return;
    XrrWriter w;
    w.w_u16(1);          // count
    w.w_str(section);
    mgr->route_any_to_any(XrrMsgType::ENCYCLOPEDIA_UNLOCKED, w.buf, originator);
}

void handle_unlocked(XrrReader& rd, lua_State* L, HSteamNetConnection sender)
{
    auto* mgr = XrrNetManager::get();
    const u16 count = rd.r_u16();
    if (count == 0) return;

    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView s = rd.r_str();

        lua_pushlstring(L, s.ptr, s.len);
        if (!xrr_lua_call_safe(L, "OnEncyclopediaUnlocked", 1))
            Msg("![xrRazom] OnEncyclopediaUnlocked: Lua call failed (handler missing?)");

        // Host fan-out: re-broadcast to every peer except the originator.
        // Peer side has no fan-out (only one connection — host).
        // XrrStrView points into the inbound packet buffer — copy to a
        // NUL-terminated local before re-sending.
        if (mgr && mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
        {
            char sec[128];
            xrr_copy_strview(sec, s);
            send_unlocked(mgr, sec, sender);
        }
    }

    Msg("[xrRazom] EncyclopediaUnlocked: applied %u section(s) (host=%d sender=%u)",
        count, mgr && mgr->is_host() ? 1 : 0, static_cast<unsigned>(sender));
}

}  // namespace XrrEncyclopediaSync
