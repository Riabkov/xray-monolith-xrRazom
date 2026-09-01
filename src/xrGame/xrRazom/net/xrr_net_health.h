#pragma once
#include "xrr_transport.h"  // ISteamNetworkingSockets types + HSteamNetConnection

// xrRazom local connection-health indicator.
//
// Detection: GNS/Steam real-time connection status (ping, link quality, reliable
// backlog stall). Local-only: each end watches the connections IT owns (peer →
// its single host link; host → every peer link) and shows the worst tier on its
// own screen. No wire messages.
//
// Presentation: direct CGameFont draw from Level::OnRender (same pattern as
// xrr_render_nameplates) — top-center text, color escalating with severity,
// blinking at the top tier. The vanilla MP "max_ping_warn_*" custom statics were
// tried first but their texture (ui\ui_cm_connection_error) isn't shipped in
// Anomaly, leaving a bare dark quad.
//
// Both transport backends (Steam SDK and standalone GNS) expose the same
// ISteamNetworkingSockets::GetConnectionRealTimeStatus, so one path covers both.
namespace xrr::nethealth
{
    // One connection to watch. label attributes the line on screen: the host
    // passes each peer's nickname ("kulya: 1002 ms"), the peer passes null for
    // its single host link (rendered as "CONNECTION: 1002 ms" — it is always
    // "my link"). With names per line the host can also tell one wedged peer
    // (one name lit) from its own uplink dying (every name lit).
    struct WatchedConn
    {
        HSteamNetConnection conn;
        pcstr               label;  // may be null; not stored beyond evaluate()
    };

    // ~1 Hz gate for the caller's gather loop, which is worth skipping whole.
    // Returns false until the window elapses; returns true and arms the next
    // one otherwise. Owned here so clear() can reset it.
    bool due(u32 now_ms);

    // Evaluate the health of every connection we own and update the indicator
    // state read by the render hook. Gate the caller with due(). Pass the
    // full set of locally-owned connection handles (may be empty → clears).
    void evaluate(const xr_vector<WatchedConn>& conns);

    // Reset indicator state, per-connection stall tracking and the due() gate.
    // Call on session end so a stale indicator never lingers into the main
    // menu, and so the next session's first evaluate is not throttled by the
    // previous one's window.
    void clear();

    // MCM "show_net_health": hide/show the on-screen warning. Detection and
    // the one-shot stall log dumps are NOT affected — field tracing stays on.
    void set_show(bool on);
}
