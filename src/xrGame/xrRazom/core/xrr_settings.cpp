#include "stdafx.h"
#include "xrr_settings.h"
#include "xrr_engine_bridge.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_health.h"
#include "../sync/xrr_chat.h"
#include "../sync/xrr_rename_sync.h"
#include "../ui/xrr_nameplates.h"
#include "../../../xrEngine/xr_ioconsole.h"

Flags32  g_xrr_flags = { XRR_SET_HOST_STEAM | XRR_SET_ALLOW_PEER_SAVE_LOAD
                       | XRR_SET_SYNC_TELEPORT | XRR_SET_SHOW_MARKS
                       | XRR_SET_SHOW_NAMES | XRR_SET_SHOW_PLAYERS_HP
                       | XRR_SET_SHOW_NET_HEALTH | XRR_SET_CHAT_ENABLE
                       | XRR_SET_CHAT_SOUND
                       | XRR_SET_PARTY_FAST_TRAVEL
                       | XRR_SET_RESCUE | XRR_SET_RESCUE_MEDKIT
                       | XRR_SET_VOICE_ENABLE | XRR_SET_VOICE_DENOISE
                       | XRR_SET_VOICE_RADIO | XRR_SET_VOICE_INTERFERENCE };
int      g_xrr_host_lan_port  = 27015;
int      g_xrr_max_players    = 3;
int      g_xrr_teleport_radius = 30;
int      g_xrr_gather_radius  = 10;
int      g_xrr_tag_duration   = 60;
string64 g_xrr_player_name    = "Player";
int       g_xrr_voice_volume  = 100;
int       g_xrr_voice_radio_volume = 80;
int       g_xrr_voice_radio_noise  = 100;
int       g_xrr_voice_mic_volume = 100;
int       g_xrr_voice_range   = 30;
string256 g_xrr_voice_device  = "";
u32       g_xrr_voice_mode    = XRR_VOICE_MODE_PTT;
int       g_xrr_voice_sensitivity  = 50;

namespace {

void apply_map_spots()
{
    // Without a manager yet, its constructor seeds m_show_marks.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->set_draw_player_marks(xrr_setting(XRR_SET_SHOW_MARKS));
}

} // namespace

void xrr_settings_on_flag_changed(u32 mask)
{
    switch (mask)
    {
    case XRR_SET_SHOW_MARKS:      apply_map_spots(); break;
    case XRR_SET_SHOW_NAMES:      xrr_nameplates_set_show(xrr_setting(mask)); break;
    case XRR_SET_SHOW_NET_HEALTH: xrr::nethealth::set_show(xrr_setting(mask)); break;
    case XRR_SET_CHAT_SOUND:      xrr_chat_set_sound(xrr_setting(mask)); break;
    case XRR_SET_FRIENDLY_FIRE:
        Msg("[xrRazom] friendly_fire = %s", xrr_setting(mask) ? "on" : "off");
        break;
    case XRR_SET_SKIP_MOD_CHECK:
        Msg("![xrRazom] skip_mod_check = %s (UNSUPPORTED when on: peers with a "
            "different mod set are admitted)", xrr_setting(mask) ? "on" : "off");
        break;
    default: break;   // read at point of use
    }
}

void xrr_settings_apply_all()
{
    xrr_nameplates_set_show(xrr_setting(XRR_SET_SHOW_NAMES));
    xrr::nethealth::set_show(xrr_setting(XRR_SET_SHOW_NET_HEALTH));
    xrr_chat_set_sound(xrr_setting(XRR_SET_CHAT_SOUND));
}

void xrr_settings_persist_player_name(const char* name)
{
    xr_strcpy(g_xrr_player_name, sizeof(g_xrr_player_name), name ? name : "");
    if (Console) Console->Execute("cfg_save");
}

void xrr_settings_on_player_name_changed()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;   // user.ltx replay; the constructor seeds from the variable

    if (0 == xr_strcmp(g_xrr_player_name, mgr->get_nickname())) return;

    if (!mgr->is_session_active())
    {
        mgr->set_nickname(g_xrr_player_name);   // "" coerces to "Player"
        return;
    }

    // In-session the nickname is the host's peer_db identity key, so it can only
    // change through the host-validated rename.
    if (!mgr->is_join_complete())
    {
        // The host drops a Phase A request; restore the name still in use.
        xrr_settings_persist_player_name(mgr->get_nickname());
        Msg("[xrRazom][rename] request dropped: join not complete");
        return;
    }
    xrr_request_name_change(g_xrr_player_name);
}
