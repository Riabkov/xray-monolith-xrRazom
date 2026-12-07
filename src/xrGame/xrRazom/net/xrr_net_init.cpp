#include "stdafx.h"
#include "xrr_net_init.h"
#include "xrr_link.h"
#include "xrr_net_manager.h"
#include "xrr_net_handshake.h"
#include "xrr_rpc_monster_ability.h"
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_chat.h"
#include "../sync/xrr_wounded_view.h"
#include "../sync/xrr_voice.h"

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
    // The main path runs this before destroySound(): a file-static ref_sound still
    // loaded at exit calls the by-then null ::Sound from its atexit destructor.
    // Each release is a no-op once done, so destroyEngine's repeat is safe.
    xrr_artifact_release_sound();
    xrr_chat_release_sound();
    xrr_monster_ability_release_sounds();
    xrr_wounded_view_release_sound();
    xrr_voice_end_session();
    XrrNetManager::destroy();
}
