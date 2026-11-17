#include "stdafx.h"
#include "pch_script.h"
#include "xrr_encyclopedia_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "xrr_lua_string_list.h"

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

static void apply_unlocked(lua_State* L, const XrrStrView& s)
{
    lua_pushlstring(L, s.ptr, s.len);
    if (!xrr_lua_call_safe(L, "OnEncyclopediaUnlocked", 1))
        Msg("![xrRazom] OnEncyclopediaUnlocked: Lua call failed (handler missing?)");
}

void handle_unlocked(XrrUp& c)
{
    const u16 count = c.rd.r_u16();
    if (count == 0) return;

    for (u16 i = 0; i < count && c.rd.good(); ++i)
    {
        XrrStrView s = c.rd.r_str();
        apply_unlocked(c.L, s);

        if (c.conn != k_HSteamNetConnection_Invalid)
        {
            char sec[128];
            xrr_copy_strview(sec, s);
            send_unlocked(&c.host.net, sec, c.conn);
        }
    }

    Msg("[xrRazom] EncyclopediaUnlocked: applied %u section(s) (host=%d sender=%u)",
        count, 1, static_cast<unsigned>(c.conn));
}

void handle_unlocked(XrrDown& c)
{
    const u16 count = c.rd.r_u16();
    if (count == 0) return;

    for (u16 i = 0; i < count && c.rd.good(); ++i)
        apply_unlocked(c.L, c.rd.r_str());

    Msg("[xrRazom] EncyclopediaUnlocked: applied %u section(s) (host=%d sender=%u)",
        count, 0, static_cast<unsigned>(c.conn));
}

}  // namespace XrrEncyclopediaSync
