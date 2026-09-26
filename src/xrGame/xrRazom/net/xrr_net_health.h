#pragma once
#include "xrr_transport.h"

// Local connection-health indicator from GNS real-time status, drawn with
// CGameFont: the vanilla MP max_ping_warn_* textures are not shipped in Anomaly.
namespace xrr::nethealth
{
    struct WatchedConn
    {
        HSteamNetConnection conn;
        pcstr               label;  // peer nickname on the host, null for the peer's host link; not stored
    };

    // ~1 Hz gate that CONSUMES the window: a second call in the same frame
    // returns false. One caller only.
    bool try_consume_window(u32 now_ms);

    // Pass every locally owned connection; stall state for absent ones is dropped.
    void evaluate(const xr_vector<WatchedConn>& conns);

    // Session end; also resets the ~1 Hz gate so the next session is not throttled.
    void clear();

    // Hides the warning only; detection and stall log dumps keep running.
    void set_show(bool on);
}
