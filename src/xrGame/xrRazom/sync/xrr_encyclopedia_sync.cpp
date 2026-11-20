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
    const int count = xrr_emit_lua_string_list(conn, XrrMsgType::JOIN_ENCYCLOPEDIA, L,
                                           "xrr_collect_encyclopedia",
                                           "JoinEncyclopedia: collector");
    if (count > 0)
        Msg("[xrRazom] SyncJoinEncyclopedia: %d section(s) -> peer %llu", count, netid);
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
    XrrWriter writer;
    writer.w_u16(1);          // count
    writer.w_str(section);
    mgr->route_any_to_any(XrrMsgType::ENCYCLOPEDIA_UNLOCKED, writer.buf, originator);
}

static void apply_unlocked(lua_State* L, const XrrStrView& section)
{
    lua_pushlstring(L, section.ptr, section.len);
    if (!xrr_lua_call_safe(L, "OnEncyclopediaUnlocked", 1))
        Msg("![xrRazom] OnEncyclopediaUnlocked: Lua call failed (handler missing?)");
}

void handle_unlocked(XrrUp& up)
{
    const u16 count = up.rd.r_u16();
    if (count == 0) return;

    for (u16 i = 0; i < count && up.rd.good(); ++i)
    {
        XrrStrView section = up.rd.r_str();
        apply_unlocked(up.L, section);

        char sec[128];
        xrr_copy_strview(sec, section);
        send_unlocked(&up.host.net, sec, up.conn);
    }

    Msg("[xrRazom] EncyclopediaUnlocked: applied %u section(s) (host=%d sender=%u)",
        count, 1, static_cast<unsigned>(up.conn));
}

void handle_unlocked(XrrDown& down)
{
    const u16 count = down.rd.r_u16();
    if (count == 0) return;

    for (u16 i = 0; i < count && down.rd.good(); ++i)
        apply_unlocked(down.L, down.rd.r_str());

    Msg("[xrRazom] EncyclopediaUnlocked: applied %u section(s) (host=%d sender=%u)",
        count, 0, static_cast<unsigned>(down.conn));
}

}  // namespace XrrEncyclopediaSync
