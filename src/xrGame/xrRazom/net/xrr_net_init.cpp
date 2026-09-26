#include "stdafx.h"
#include "xrr_net_init.h"
#include "xrr_link.h"
#include "xrr_net_manager.h"
#include "xrr_net_handshake.h"

void xrr_net_global_init()
{
    // Starts the async SDR warm-up so relay certs and pings finish while the
    // user is still in the main menu.
    XrrLink::init_gns();
    xrr_handshake_log_identity();
    Msg("[xrRazom] net global init");
}

void xrr_net_global_shutdown()
{
    XrrNetManager::destroy();
}
