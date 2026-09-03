#pragma once

// xrRazom transport layer — single interface, two backends:
//   Steam : ISteamNetworkingSockets accessor from steam_api64.dll  (full features)
//   Gns   : ISteamNetworkingSockets accessor from GameNetworkingSockets.dll
//           (LAN / direct-IP only, no Friends, no SDR, no P2P-by-SteamID).
//
// Compile-time requirement: BOTH STEAMNETWORKINGSOCKETS_STEAMAPI and
// STEAMNETWORKINGSOCKETS_STANDALONELIB must be defined for all xrRazom TUs
// that include this header. With both defined, Valve's headers expose the
// per-mode accessors (_SteamAPI / _LibV12) but suppress the inline plain
// SteamNetworkingSockets() shim — we provide the runtime-dispatching one here.

#include <steam/steam_api_common.h>
#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#include <steam/isteamnetworkingmessages.h>

namespace xrr::transport
{
    enum class Mode { None, Steam, Gns };

    bool init();
    void shutdown();
    void tick();           // poll-loop hook: RunCallbacks on the active backend.

    Mode mode();
    bool has_friends();    // Steam Friends/Presence/overlay-join.
    bool has_relay();      // Steam Datagram Relay.
    bool has_p2p();        // ConnectP2P via SteamNetworkingIdentity.

    // Identity + presentation.
    u64    self_id();      // SteamID in Steam mode; persistent LAN ID in Gns mode.
    u64    lan_id();       // Persistent LAN ID, regardless of mode (used for m_is_lan override).
    pcstr  nickname();     // Steam persona name; "Player" fallback in Gns mode.

    // Interface accessors. Always non-null after a successful init(); null only
    // when both backends failed to come up (the no-crash guard catches that
    // upstream in XrrLink::init_gns).
    ISteamNetworkingSockets*  sockets();
    ISteamNetworkingUtils*    utils();
    ISteamNetworkingMessages* messages();
}

// Bare-name forwarders so existing call sites (~30 of them) keep compiling
// unchanged. Only emitted when both STEAMAPI and STANDALONELIB are defined —
// that is the xrRazom build config (xrRazom.vcxproj). In other xrGame TUs
// that pull this header transitively (only STEAMAPI defined), Valve's own
// inline SteamNetworkingSockets() takes over and we stay out of the way to
// avoid ODR collisions.
#if defined(STEAMNETWORKINGSOCKETS_STEAMAPI) && defined(STEAMNETWORKINGSOCKETS_STANDALONELIB)
inline ISteamNetworkingSockets*  SteamNetworkingSockets()  { return xrr::transport::sockets();  }
inline ISteamNetworkingUtils*    SteamNetworkingUtils()    { return xrr::transport::utils();    }
inline ISteamNetworkingMessages* SteamNetworkingMessages() { return xrr::transport::messages(); }
#endif
