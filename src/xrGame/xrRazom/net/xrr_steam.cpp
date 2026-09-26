#include "stdafx.h"
#include "xrr_steam.h"
#include "xrr_transport.h"
#include "xrr_net_manager.h"

void xrr_steam_init()
{
    xrr::transport::init();

    // A friend's "Join Game" launch passes "+connect <steam64>"; it is stashed
    // until the session machinery can connect.
    if (xrr::transport::has_friends() && Core.Params)
    {
        if (const char* p = strstr(Core.Params, "+connect "))
        {
            u64 id = strtoull(p + 9, nullptr, 10);
            if (id)
            {
                Msg("[xrRazom] cold-start +connect detected, host steam64=%llu", id);
                XrrNetManager::instance()->set_pending_join_steam64(id);
            }
        }
    }
}

void xrr_steam_tick()     { xrr::transport::tick(); }
void xrr_steam_shutdown() { xrr::transport::shutdown(); }
bool xrr_steam_ready()    { return xrr::transport::mode() == xrr::transport::Mode::Steam; }
