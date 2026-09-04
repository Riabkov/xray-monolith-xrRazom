#include "stdafx.h"
#include "pch_script.h"
#include "xrr_achievement_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "xrr_lua_string_list.h"

// Reflexive-broadcast guard, mirroring xrr_rpc_join.cpp's. Set around the Lua
// apply so the actor_on_achievement_earned hook fired from inside the apply
// path doesn't re-send back onto the wire. Entered and left inside one
// main-tick dispatch, so a plain file-static bool suffices.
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
    const int n = xrr_emit_lua_string_list(conn, XrrMsgType::JOIN_ACHIEVEMENTS, L,
                                           "xrr_collect_achievements_unlocked",
                                           "JoinAchievements: collector");
    if (n > 0)
        Msg("[xrRazom] SyncJoinAchievements: %d names → peer %llu", n, netid);
}

void handle_join_bulk(XrrReader& rd, lua_State* L)
{
    // Apply silently — bit-flip only, no news / rank / Bucket 2.
    const u16 count = xrr_apply_lua_string_list(rd, L, "OnAchievementBulk",
                                                /*skip_when_empty=*/true);
    if (count)
        Msg("[xrRazom] OnAchievementBulk: applied %u names", count);
}

void send_earned(XrrNetManager* mgr, pcstr name, HSteamNetConnection originator)
{
    if (s_applying_remote_achievement) return;  // reflexive guard
    if (!name || !*name) return;
    XrrWriter w;
    w.w_u16(1);
    w.w_str(name);
    mgr->route_any_to_any(XrrMsgType::ACHIEVEMENT_EARNED, w.buf, originator);
}

void handle_earned(XrrReader& rd, lua_State* L, HSteamNetConnection sender)
{
    auto* mgr = XrrNetManager::get();
    const u16 count = rd.r_u16();
    if (count == 0) return;

    // Collect names up front so we can re-broadcast on host after the apply
    // scope ends.  XrrStrView points into the inbound packet buffer; valid
    // for the lifetime of this dispatch frame.
    xr_vector<XrrStrView> names;
    names.reserve(count);

    {
        AchievementApplyScope scope;
        for (u16 i = 0; i < count && rd.good(); ++i)
        {
            XrrStrView name = rd.r_str();
            names.push_back(name);

            // Pick the Lua handler by recipient role.  Host applies its own
            // local rewards (incl. Bucket 3 world-spawn) inside the helper.
            const char* fn = (mgr && mgr->is_host()) ? "OnPeerAchievementEarned"
                                                     : "OnAchievementEarned";
            lua_pushlstring(L, name.ptr, name.len);
            if (!xrr_lua_call_safe(L, fn, 1))
                Msg("![xrRazom] %s: Lua call failed (handler missing?)", fn);
        }
    }

    // Host fan-out: re-broadcast each name to every peer except the
    // originator.  Peer side has no fan-out (only one connection — host).
    if (mgr && mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
    {
        for (const auto& n : names)
        {
            char buf[256];
            xrr_copy_strview(buf, n);
            send_earned(mgr, buf, sender);
        }
    }

    Msg("[xrRazom] AchievementEarned: applied %u name(s) (host=%d sender=%u)",
        count, mgr && mgr->is_host() ? 1 : 0,
        static_cast<unsigned>(sender));
}

}  // namespace XrrAchievementSync
