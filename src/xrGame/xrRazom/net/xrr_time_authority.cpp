// xrRazom — time authority: the change_game_time chokepoint (see
// xrr_engine_bridge.h) + host apply for TIME_ADVANCE_REQUEST.

#include "stdafx.h"
#include "xrr_net_manager.h"
#include "xrr_net_rpc.h"
#include "xrr_rpc_world.h"   // TIME_SYNC / TIME_ADVANCE_REQUEST senders
#include "../core/xrr_engine_bridge.h"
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
    u8   s_armed_reason    = 0;       // 0 = disarmed; else forward the next blocked jump

    u32 s_next_block_log_ms = 0;
    u32 s_next_tf_block_log_ms = 0;   // separate: jump + tf blocks overlap during a surge
    constexpr u32 BLOCK_LOG_THROTTLE_MS = 5000;

    // A double-fired mod hook repeats a request verbatim; two real actions
    // differ (travel mods randomise the minutes). Per connection, so one peer's
    // advance can never swallow another's.
    constexpr u32 ADVANCE_DEBOUNCE_MS = 4000;
    struct LastAdvance { u8 reason; u16 minutes; u32 at_ms; };
    std::unordered_map<u32, LastAdvance> s_last_advance;
}

void xrr_time_authority_reset()
{
    s_armed_reason = 0;
    s_last_advance.clear();
    s_next_block_log_ms = 0;
    s_next_tf_block_log_ms = 0;
}

XrrTimeSyncApplyGuard::XrrTimeSyncApplyGuard() : m_prev(s_time_sync_apply)
{
    s_time_sync_apply = true;
}

XrrTimeSyncApplyGuard::~XrrTimeSyncApplyGuard()
{
    s_time_sync_apply = m_prev;
}

void xrr_time_advance_arm(u8 reason)  { s_armed_reason = reason; }
void xrr_time_advance_disarm()        { s_armed_reason = 0; }

bool xrr_time_advance_blocked(u32 days, u32 hours, u32 mins)
{
    if (s_time_sync_apply)
        return false;

    if (!xrr_is_peer_session())
        return false;

    if (s_armed_reason)
    {
        // Forward the caller's total verbatim (post-validation, post-random):
        // the host applies the same number, so an action costs the party the
        // same whoever starts it. Out-of-range means a garbage caller, not a
        // long trip — drop it loudly rather than credit a wrong number.
        const u32 total_min = days * 1440 + hours * 60 + mins;
        const u8  reason    = s_armed_reason;
        s_armed_reason = 0;
        if (!total_min || total_min > XRR_TIME_ADV_MAX_MIN)
        {
            Msg("![xrRazom][time] blocked jump +%u min out of range — not forwarded (reason=%u)",
                total_min, reason);
            return true;
        }
        Msg("[xrRazom][time] forwarding blocked jump +%u min to host (reason=%u)",
            total_min, reason);
        if (XrrNetManager* mgr = XrrNetManager::get())
            xrr_world_send_time_advance_request(mgr, u16(total_min), reason);
        return true;
    }

    if (Device.dwTimeGlobal >= s_next_block_log_ms)
    {
        Msg("[xrRazom][time] blocked peer-local change_game_time(d=%u h=%u m=%u) — "
            "world clock is host-owned", days, hours, mins);
        s_next_block_log_ms = Device.dwTimeGlobal + BLOCK_LOG_THROTTLE_MS;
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

    // Same pair vanilla change_game_time performs (level_script.cpp), minus its
    // floor to whole minutes.
    g_pGamePersistent->Environment().ChangeGameTime(float(double(delta_ms) / 1000.0));
    while (delta_ms)   // the alife setter takes u32 milliseconds
    {
        const u32 chunk = delta_ms > 0xFFFFFFFFull ? 0xFFFFFFFFu : u32(delta_ms);
        sv->alife().time_manager().change_game_time(chunk);
        delta_ms -= chunk;
    }
}

void xrr_on_engine_time_advanced()
{
    if (!xrr_is_host() || !xrr_has_active_peers())
        return;
    if (XrrNetManager* mgr = XrrNetManager::get())
        xrr_world_send_time_changed(mgr);
}

bool xrr_time_factor_blocked(float tf)
{
    if (s_time_sync_apply)
        return false;
    if (!xrr_is_peer_session())
        return false;

    if (Device.dwTimeGlobal >= s_next_tf_block_log_ms)
    {
        Msg("[xrRazom][time] blocked peer-local set_time_factor(%.2f) — "
            "clock rate is host-owned", tf);
        s_next_tf_block_log_ms = Device.dwTimeGlobal + BLOCK_LOG_THROTTLE_MS;
    }
    return true;
}

void xrr_on_engine_time_factor_changed(float prev)
{
    if (!xrr_is_host() || !xrr_has_active_peers())
        return;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife)
        return;
    if (fsimilar(prev, alife->time_manager().time_factor()))
        return;  // watchdog & restores re-set the same value constantly
    if (XrrNetManager* mgr = XrrNetManager::get())
        xrr_world_send_time_changed(mgr);
}

bool xrr_device_time_factor_blocked(float requested)
{
    if (!xrr_session_active())
        return false;
    if (fsimilar(requested, 1.f))
        return false;  // restore-to-normal always allowed
    Msg("[xrRazom][time] engine slow-mo (time_factor %.3f) disabled in co-op", requested);
    return true;
}

bool xrr_time_advance_host_apply(u32 sender_conn, u16 minutes, u8 reason)
{
    if (!xrr_is_host())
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
    LastAdvance& last = s_last_advance[sender_conn];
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

    xrr_on_engine_time_advanced();
    return true;
}
