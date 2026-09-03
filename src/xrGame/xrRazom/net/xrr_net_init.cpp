#include "stdafx.h"
#include "xrr_net_init.h"
#include "xrr_link.h"
#include "xrr_net_manager.h"
#include "xrr_net_handshake.h"

void xrr_net_global_init()
{
    // Steam SDK networking interface comes up with SteamAPI_Init (called earlier
    // by xrr_steam_init). This step registers global callbacks and kicks off
    // async SDR warm-up: the user navigates the main menu while relay-cert
    // fetch + pinging completes in the background before they can click Join.
    XrrLink::init_gns();
    xrr_handshake_log_identity();
    Msg("[xrRazom] net global init");
}

void xrr_net_global_shutdown()
{
    XrrNetManager::destroy();
}
