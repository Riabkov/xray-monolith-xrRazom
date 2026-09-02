#pragma once
#include "xrr_transport.h"  // ISteamNetworkingSockets types + HSteamNetConnection

// xrRazom local connection-health indicator: GNS/Steam real-time connection
// status (ping, quality, reliable backlog), local-only per end, rendered via
// direct CGameFont draw from Level::OnRender — the vanilla MP "max_ping_warn_*"
// statics were tried first but their texture isn't shipped in Anomaly.
namespace xrr::nethealth
{
    // One connection to watch. label attributes the line on screen: host passes
    // each peer's nickname ("kulya: 1002 ms"), peer passes null for its single
    // host link ("CONNECTION: 1002 ms"). Per-name lines let the host tell one
    // wedged peer (one name lit) from its own uplink dying (all lit).
    struct WatchedConn
    {
        HSteamNetConnection conn;
        pcstr               label;  // may be null; not stored beyond evaluate()
    };

    // ~1 Hz gate for the caller's gather loop, which is worth skipping whole.
    // CONSUMES the window: true arms the next one, so a second call in the same
    // frame returns false. One caller only. Owned here so clear() can reset it.
    bool try_consume_window(u32 now_ms);

    // Evaluate the health of every connection we own and update the indicator
    // state read by the render hook. Gate the caller with try_consume_window().
    // Pass the full set of locally-owned connection handles (empty → clears).
    void evaluate(const xr_vector<WatchedConn>& conns);

    // Reset indicator state, per-connection stall tracking and the ~1 Hz gate.
    // Call on session end so a stale indicator never lingers into the main
    // menu, and so the next session's first evaluate is not throttled by the
    // previous one's window.
    void clear();

    // MCM "show_net_health": hide/show the on-screen warning. Detection and
    // the one-shot stall log dumps are NOT affected — field tracing stays on.
    void set_show(bool on);
}
