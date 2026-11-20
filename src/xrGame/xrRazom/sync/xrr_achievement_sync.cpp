#include "stdafx.h"
#include "pch_script.h"
#include "xrr_achievement_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "xrr_lua_string_list.h"

// Set during a remote apply, so the earn hook it fires doesn't re-send.
static bool s_applying_remote_achievement = false;

namespace XrrAchievementSync
{
    bool applying_remote() { return s_applying_remote_achievement; }
}

namespace
{
    struct AchievementApplyScope
    {
        AchievementApplyScope()  { s_applying_remote_achievement = true; }
        ~AchievementApplyScope() { s_applying_remote_achievement = false; }
    };
}

namespace XrrAchievementSync
{

void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L)
{
    const int count = xrr_emit_lua_string_list(conn, XrrMsgType::JOIN_ACHIEVEMENTS, L,
                                           "xrr_collect_achievements_unlocked",
                                           "JoinAchievements: collector");
    if (count > 0)
        Msg("[xrRazom] SyncJoinAchievements: %d names → peer %llu", count, netid);
}

void handle_join_bulk(XrrReader& rd, lua_State* L)
{
    const u16 count = xrr_apply_lua_string_list(rd, L, "OnAchievementBulk",
                                                /*skip_when_empty=*/true);
    if (count)
        Msg("[xrRazom] OnAchievementBulk: applied %u names", count);
}

void send_earned(XrrNetManager* mgr, pcstr name, HSteamNetConnection originator)
{
    if (s_applying_remote_achievement) return;
    if (!name || !*name) return;
    XrrWriter writer;
    writer.w_u16(1);
    writer.w_str(name);
    mgr->route_any_to_any(XrrMsgType::ACHIEVEMENT_EARNED, writer.buf, originator);
}

static void apply_earned(XrrReader& rd, lua_State* L, u16 count, const char* fn,
                         xr_vector<XrrStrView>& names)
{
    names.reserve(count);

    AchievementApplyScope scope;
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        XrrStrView name = rd.r_str();
        names.push_back(name);

        lua_pushlstring(L, name.ptr, name.len);
        if (!xrr_lua_call_safe(L, fn, 1))
            Msg("![xrRazom] %s: Lua call failed (handler missing?)", fn);
    }
}

void handle_earned(XrrUp& up)
{
    const u16 count = up.rd.r_u16();
    if (count == 0) return;

    // Re-broadcast waits until the apply scope ends: send_earned is muted inside it.
    xr_vector<XrrStrView> names;
    apply_earned(up.rd, up.L, count, "OnPeerAchievementEarned", names);

    for (const auto& name : names)
    {
        char buf[256];
        xrr_copy_strview(buf, name);
        send_earned(&up.host.net, buf, up.conn);
    }

    Msg("[xrRazom] AchievementEarned: applied %u name(s) (host=%d sender=%u)",
        count, 1,
        static_cast<unsigned>(up.conn));
}

void handle_earned(XrrDown& down)
{
    const u16 count = down.rd.r_u16();
    if (count == 0) return;

    xr_vector<XrrStrView> names;
    apply_earned(down.rd, down.L, count, "OnAchievementEarned", names);

    Msg("[xrRazom] AchievementEarned: applied %u name(s) (host=%d sender=%u)",
        count, 0,
        static_cast<unsigned>(down.conn));
}

}  // namespace XrrAchievementSync
