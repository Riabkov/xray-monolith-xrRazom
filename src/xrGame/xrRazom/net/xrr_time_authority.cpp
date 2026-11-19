// The change_game_time chokepoint and the host apply of TIME_ADVANCE_REQUEST.

#include "stdafx.h"
#include "xrr_net_manager.h"
#include "xrr_net_rpc.h"
#include "xrr_rpc_world.h"
#include "xrr_time_authority.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_time_manager.h"
#include "level.h"
#include "xrServer.h"
#include "game_sv_single.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/Environment.h"

#include <unordered_map>

namespace
{
    bool s_time_sync_apply = false;   // peer's authorized apply in progress

    constexpr u32 BLOCK_LOG_THROTTLE_MS = 5000;

    // A double-fired mod hook repeats a request verbatim; two real actions
    // differ (travel mods randomise the minutes).
    constexpr u32 ADVANCE_DEBOUNCE_MS = 4000;
    struct LastAdvance { u8 reason; u16 minutes; u32 at_ms; };

    // DLL statics outlive the script VM; a disconnect mid-travel would re-arm next session.
    struct TimeAuthoritySessionState
    {
        u8  armed_reason = 0;          // 0 = disarmed; else forward the next blocked jump
        u32 next_block_log_ms = 0;
        u32 next_tf_block_log_ms = 0;  // separate: jump + tf blocks overlap during a surge
        std::unordered_map<u32, LastAdvance> last_advance;
    };
    XrrPerSession<TimeAuthoritySessionState> s_session;
}

XrrTimeSyncApplyGuard::XrrTimeSyncApplyGuard() : m_prev(s_time_sync_apply)
{
    s_time_sync_apply = true;
}

XrrTimeSyncApplyGuard::~XrrTimeSyncApplyGuard()
{
    s_time_sync_apply = m_prev;
}

void xrr_time_advance_arm(u8 reason)  { s_session->armed_reason = reason; }
void xrr_time_advance_disarm()        { s_session->armed_reason = 0; }

bool xrr_time_advance_blocked(u32 days, u32 hours, u32 mins)
{
    if (s_time_sync_apply)
        return false;

    XrrPeer* peer = xrr_peer();
    if (!peer)
        return false;

    TimeAuthoritySessionState& session = *s_session;
    if (session.armed_reason)
    {
        // The caller's post-random total, verbatim, so an action costs the
        // party the same whoever starts it.
        const u32 total_min = days * 1440 + hours * 60 + mins;
        const u8  reason    = session.armed_reason;
        session.armed_reason = 0;
        if (!total_min || total_min > XRR_TIME_ADV_MAX_MIN)
        {
            Msg("![xrRazom][time] blocked jump +%u min out of range — not forwarded (reason=%u)",
                total_min, reason);
            return true;
        }
        Msg("[xrRazom][time] forwarding blocked jump +%u min to host (reason=%u)",
            total_min, reason);
        xrr_world_send_time_advance_request(*peer, u16(total_min), reason);
        return true;
    }

    if (Device.dwTimeGlobal >= session.next_block_log_ms)
    {
        Msg("[xrRazom][time] blocked peer-local change_game_time(d=%u h=%u m=%u) — "
            "world clock is host-owned", days, hours, mins);
        session.next_block_log_ms = Device.dwTimeGlobal + BLOCK_LOG_THROTTLE_MS;
    }
    return true;
}

void xrr_apply_clock_delta_ms(u64 delta_ms)
{
    if (!delta_ms || !g_pGameLevel || !ai().get_alife())
        return;
    game_sv_Single* sv = smart_cast<game_sv_Single*>(Level().Server->game);
    if (!sv)
        return;

    // Same pair vanilla change_game_time performs, minus its floor to whole minutes.
    g_pGamePersistent->Environment().ChangeGameTime(float(double(delta_ms) / 1000.0));
    while (delta_ms)   // the alife setter takes u32 milliseconds
    {
        const u32 chunk = delta_ms > 0xFFFFFFFFull ? 0xFFFFFFFFu : u32(delta_ms);
        sv->alife().time_manager().change_game_time(chunk);
        delta_ms -= chunk;
    }
}

void xrr_apply_time_factor(float tf)
{
    if (!(tf > 0.f) || !g_pGameLevel || !ai().get_alife())
        return;
    if (game_sv_Single* sv = smart_cast<game_sv_Single*>(Level().Server->game))
        sv->SetGameTimeFactor(tf);
}

u64 xrr_game_time_now_ms()
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return 0;
    const u32 now      = Device.TimerAsync();
    const u32 frame_ms = now > Device.dwTimeGlobal ? now - Device.dwTimeGlobal : 0;
    return alife->time_manager().game_time()
         + u64(double(alife->time_manager().time_factor()) * double(frame_ms));
}

static void host_send_time_changed(XrrHost& host)
{
    if (host.net.has_active_peers())
        xrr_world_send_time_changed(&host.net);
}

void xrr_on_engine_time_advanced()
{
    if (XrrHost* host = xrr_host())
        host_send_time_changed(*host);
}

bool xrr_time_factor_blocked(float tf)
{
    if (s_time_sync_apply)
        return false;
    if (!xrr_peer())
        return false;

    u32& next_log_ms = s_session->next_tf_block_log_ms;
    if (Device.dwTimeGlobal >= next_log_ms)
    {
        Msg("[xrRazom][time] blocked peer-local set_time_factor(%.2f) — "
            "clock rate is host-owned", tf);
        next_log_ms = Device.dwTimeGlobal + BLOCK_LOG_THROTTLE_MS;
    }
    return true;
}

void xrr_on_engine_time_factor_changed(float prev)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers())
        return;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife)
        return;
    if (fsimilar(prev, alife->time_manager().time_factor()))
        return;  // watchdog & restores re-set the same value constantly
    xrr_world_send_time_changed(&host->net);
}

bool xrr_device_time_factor_blocked(float requested)
{
    if (!xrr_session_active())
        return false;
    if (fsimilar(requested, 1.f))
        return false;
    Msg("[xrRazom][time] engine slow-mo (time_factor %.3f) disabled in co-op", requested);
    return true;
}

bool xrr_time_advance_host_apply(u32 sender_conn, u16 minutes, u8 reason)
{
    XrrHost* host = xrr_host();
    if (!host)
        return false;
    const bool known_reason =
        reason == XRR_TIME_ADV_FAST_TRAVEL || reason == XRR_TIME_ADV_WAIT_ITEM;
    if (!minutes || minutes > XRR_TIME_ADV_MAX_MIN || !known_reason)
    {
        Msg("![xrRazom][time] TIME_ADVANCE_REQUEST rejected: min=%u reason=%u", minutes, reason);
        return false;
    }
    if (!g_pGameLevel || !ai().get_alife())
        return false;
    game_sv_Single* sv = smart_cast<game_sv_Single*>(Level().Server->game);
    if (!sv)
        return false;

    const u32 now = Device.dwTimeGlobal;
    LastAdvance& last = s_session->last_advance[sender_conn];
    if (last.at_ms && last.reason == reason && last.minutes == minutes &&
        now - last.at_ms < ADVANCE_DEBOUNCE_MS)
    {
        Msg("[xrRazom][time] TIME_ADVANCE_REQUEST debounced (conn=%u reason=%u min=%u)",
            sender_conn, reason, minutes);
        return false;
    }
    last = { reason, minutes, now };

    xrr_apply_clock_delta_ms(u64(minutes) * 60000ull);
    Msg("[xrRazom][time] peer time advance applied +%u min (reason=%u)", minutes, reason);

    host_send_time_changed(*host);
    return true;
}
