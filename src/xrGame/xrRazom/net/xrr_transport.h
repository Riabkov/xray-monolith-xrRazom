#pragma once

// One transport over two backends: Steam (steam_api64.dll, full features) and
// standalone GameNetworkingSockets.dll (LAN / direct-IP only: no Friends, SDR
// or P2P-by-SteamID). xrRazom TUs define both STEAMNETWORKINGSOCKETS_STEAMAPI
// and _STANDALONELIB, so Valve's headers drop the plain SteamNetworkingSockets()
// shim and this file supplies a runtime-dispatching one.

#include <steam/steam_api_common.h>
#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#include <steam/isteamnetworkingmessages.h>

namespace xrr::transport
{
    enum class Mode { None, Steam, Gns };

    bool init();
    void shutdown();
    void tick();

    Mode mode();
    bool has_friends();    // Steam Friends/Presence/overlay-join.
    bool has_relay();      // Steam Datagram Relay.
    bool has_p2p();        // ConnectP2P via SteamNetworkingIdentity.

    u64    self_id();      // SteamID in Steam mode; persistent LAN ID in Gns mode.
    u64    lan_id();       // regardless of mode
    pcstr  nickname();     // Steam persona name; "Player" fallback in Gns mode.

    // Null only when both backends failed to come up.
    ISteamNetworkingSockets*  sockets();
    ISteamNetworkingUtils*    utils();
    ISteamNetworkingMessages* messages();
}

// Other xrGame TUs define only STEAMAPI and get Valve's own inline accessors;
// emitting these there too would collide (ODR).
#if defined(STEAMNETWORKINGSOCKETS_STEAMAPI) && defined(STEAMNETWORKINGSOCKETS_STANDALONELIB)
inline ISteamNetworkingSockets*  SteamNetworkingSockets()  { return xrr::transport::sockets();  }
inline ISteamNetworkingUtils*    SteamNetworkingUtils()    { return xrr::transport::utils();    }
inline ISteamNetworkingMessages* SteamNetworkingMessages() { return xrr::transport::messages(); }
#endif
