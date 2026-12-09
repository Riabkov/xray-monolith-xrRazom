// xrRazom's console variables and commands. Registered from CCC_RegisterCommands,
// which runs before user.ltx is replayed, so a persisted value lands on its variable.
#include "stdafx.h"
#include "xrr_engine_bridge.h"
#include "xrr_settings.h"
#include "../net/xrr_net_handshake.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_perf_probe.h"
#include "../net/xrr_phase.h"
#include "../net/xrr_transport.h"
#include "../player/xrr_player_sync.h"
#include "../sync/xrr_corpse_sync.h"
#include "../sync/xrr_item_facts_host.h"
#include "../sync/xrr_join_sync.h"
#include "../sync/xrr_mirror_map.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_world_rows.h"
#include "../sync/xrr_wounded.h"
#include "../../../xrEngine/xr_ioconsole.h"
#include "../../../xrEngine/xr_ioc_cmd.h"

namespace {

// Wounded/rescue solo test gate + forced enter/exit.
class CCC_XrrWoundedDebug : public IConsole_Command
{
public:
    CCC_XrrWoundedDebug(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = TRUE; };
    virtual void Execute(LPCSTR args) { xrr_wounded_debug_cmd(args); }
};

// Debug teleport to an object, by id.
class CCC_XrrGoto : public IConsole_Command
{
public:
    CCC_XrrGoto(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = TRUE; };
    virtual void Execute(LPCSTR args) { xrr_goto_cmd(args); }
    virtual void Info(TInfo& info) { xr_strcpy(info, "<object id> - stand the actor beside that object"); }
};

// GNS network-condition simulator (fake lag/loss/reorder). Without arguments it
// prints the current values.
class CCC_XrrNetSim : public IConsole_Command
{
public:
    CCC_XrrNetSim(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = TRUE; };
    virtual void Execute(LPCSTR args) { xrr_net_sim_cmd(args); }
    virtual void Info(TInfo& info) { xr_strcpy(info, "<lag_ms> [loss_pct] [reorder_pct] [reorder_ms] | off — fake network conditions, this process only"); }
};

// Settings whose value is cached elsewhere, so a change must be pushed. The
// before/after compare keeps an options Apply that re-sends an unchanged value silent.
class CCC_XrrMask : public CCC_Mask
{
public:
    CCC_XrrMask(LPCSTR name, Flags32* value, u32 mask) : CCC_Mask(name, value, mask), m_mask(mask) {};

    virtual void Execute(LPCSTR args)
    {
        const BOOL was = GetValue();
        CCC_Mask::Execute(args);
        if (was != GetValue()) xrr_settings_on_flag_changed(m_mask);
    }

private:
    u32 m_mask;
};

// Never written to user.ltx, so the compiled default decides every launch.
class CCC_XrrUnsavedInteger : public CCC_Integer
{
public:
    CCC_XrrUnsavedInteger(LPCSTR name, int* value, int _min, int _max) : CCC_Integer(name, value, _min, _max) {};
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestClaimHold : public IConsole_Command
{
public:
    CCC_XrrTestClaimHold(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = TRUE; };
    virtual void Execute(LPCSTR args) { xrr_test_claim_hold_cmd(args); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestReserveId : public IConsole_Command
{
public:
    CCC_XrrTestReserveId(LPCSTR name, bool reserve) : IConsole_Command(name), m_reserve(reserve) {};
    virtual void Execute(LPCSTR args) { xrr_test_reserve_id_cmd(args, m_reserve); }
    virtual void Save(IWriter*) {}

private:
    bool m_reserve;
};

class CCC_XrrTestHoldHello : public IConsole_Command
{
public:
    CCC_XrrTestHoldHello(LPCSTR name) : IConsole_Command(name) {};
    virtual void Execute(LPCSTR args) { xrr_test_hold_hello_cmd(args); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestForgeSender : public IConsole_Command
{
public:
    CCC_XrrTestForgeSender(LPCSTR name) : IConsole_Command(name) {};
    virtual void Execute(LPCSTR args) { xrr_test_forge_sender_cmd(args); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestCorpseGrab : public IConsole_Command
{
public:
    CCC_XrrTestCorpseGrab(LPCSTR name) : IConsole_Command(name) {};
    virtual void Execute(LPCSTR args) { xrr_test_corpse_grab_cmd(args); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestSendPeerLive : public IConsole_Command
{
public:
    CCC_XrrTestSendPeerLive(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = TRUE; };
    virtual void Execute(LPCSTR) { xrr_test_send_peer_live_cmd(); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestHoldDispatch : public IConsole_Command
{
public:
    CCC_XrrTestHoldDispatch(LPCSTR name) : IConsole_Command(name) {};
    virtual void Execute(LPCSTR args) { xrr_test_hold_dispatch_cmd(args); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestFailSend : public IConsole_Command
{
public:
    CCC_XrrTestFailSend(LPCSTR name) : IConsole_Command(name) {};
    virtual void Execute(LPCSTR args) { xrr_test_fail_send_cmd(args); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestHoldClientReady : public IConsole_Command
{
public:
    CCC_XrrTestHoldClientReady(LPCSTR name) : IConsole_Command(name) {};
    virtual void Execute(LPCSTR args) { xrr_test_hold_client_ready_cmd(args); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrTestState : public IConsole_Command
{
public:
    CCC_XrrTestState(LPCSTR name) : IConsole_Command(name) {};
    virtual void Execute(LPCSTR args) { xrr_test_state_cmd(args); }
    virtual void Save(IWriter*) {}
};

class CCC_XrrPlayerName : public CCC_String
{
public:
    CCC_XrrPlayerName(LPCSTR name, LPSTR value, int size) : CCC_String(name, value, size) {};

    virtual void Execute(LPCSTR args)
    {
        string64 was;
        xr_strcpy(was, sizeof(was), g_xrr_player_name);
        CCC_String::Execute(args);
        if (0 != xr_strcmp(was, g_xrr_player_name)) xrr_settings_on_player_name_changed();
    }
};

} // namespace

void xrr_register_console_commands()
{
    // Periodic 5 s RPC volume dump per message type.
    CMD4(CCC_Integer, "xrr_rpc_stats", &g_xrr_rpc_stats, 0, 1);

    // World-row codec (0 rtc default, 1 rtc9) and a one-shot skipped chunk
    // (-1 = none). Both persist in user.ltx.
    CMD4(CCC_Integer, "xrr_rows_codec", &g_xrr_rows_codec, 0, 1);
    CMD4(CCC_Integer, "xrr_rows_drop_chunk", &g_xrr_rows_drop_chunk, -1, 4095);

    // Perf probe: frame-stutter detection + windowed engine-timer capture (the
    // latter needs rs_stats 1).
    CMD4(CCC_Integer, "xrr_perf_probe", &g_xrr_perf_probe, 0, 1);
    CMD4(CCC_Integer, "xrr_perf_stutter_ms", &g_xrr_perf_stutter_ms, 0, 1000);

    // An illegal phase edge also asserts (0 = logged only).
    CMD4(CCC_XrrUnsavedInteger, "xrr_phase_assert", &g_xrr_phase_assert, 0, 1);

    // Name the keys the actor-pstor ownership filter drops at join (0 = count only).
    CMD4(CCC_Integer, "xrr_pstor_dump_dropped", &g_xrr_pstor_dump_dropped, 0, 1);

    // PLAYER_STATE send period in ms: a netcode tuning lever, not one of the
    // player-facing options below.
    CMD4(CCC_Integer, "xrr_player_sync_ms", &g_xrr_player_sync_ms, 20, 150);

    // The player-facing settings, edited through Options → xrRazom and persisted in
    // user.ltx; defaults live in the variable initialisers. Bools are masks, not
    // integers: the options page sends "on"/"off".
    CMD3(CCC_XrrPlayerName, "xrr_player_name", g_xrr_player_name, (int)sizeof(g_xrr_player_name));
    CMD3(CCC_XrrMask, "xrr_host_session", &g_xrr_flags, XRR_SET_HOST_SESSION);
    CMD3(CCC_XrrMask, "xrr_host_steam", &g_xrr_flags, XRR_SET_HOST_STEAM);
    CMD4(CCC_Integer, "xrr_host_lan_port", &g_xrr_host_lan_port, 1024, 65535);
    CMD4(CCC_Integer, "xrr_max_players", &g_xrr_max_players, 1, 4);
    CMD3(CCC_XrrMask, "xrr_skip_mod_check", &g_xrr_flags, XRR_SET_SKIP_MOD_CHECK);
    CMD3(CCC_XrrMask, "xrr_friendly_fire", &g_xrr_flags, XRR_SET_FRIENDLY_FIRE);
    CMD3(CCC_XrrMask, "xrr_allow_peer_save_load", &g_xrr_flags, XRR_SET_ALLOW_PEER_SAVE_LOAD);
    CMD3(CCC_XrrMask, "xrr_sync_teleport", &g_xrr_flags, XRR_SET_SYNC_TELEPORT);
    CMD4(CCC_Integer, "xrr_teleport_radius", &g_xrr_teleport_radius, 0, 200);
    CMD4(CCC_Integer, "xrr_gather_radius", &g_xrr_gather_radius, 5, 250);
    CMD3(CCC_XrrMask, "xrr_party_fast_travel", &g_xrr_flags, XRR_SET_PARTY_FAST_TRAVEL);
    CMD3(CCC_XrrMask, "xrr_rescue", &g_xrr_flags, XRR_SET_RESCUE);
    CMD3(CCC_XrrMask, "xrr_rescue_medkit", &g_xrr_flags, XRR_SET_RESCUE_MEDKIT);
    CMD3(CCC_XrrMask, "xrr_wait_for_players", &g_xrr_flags, XRR_SET_WAIT_FOR_PLAYERS);
    CMD4(CCC_Integer, "xrr_tag_duration", &g_xrr_tag_duration, 5, 300);
    CMD3(CCC_XrrMask, "xrr_show_marks", &g_xrr_flags, XRR_SET_SHOW_MARKS);
    CMD3(CCC_XrrMask, "xrr_show_names", &g_xrr_flags, XRR_SET_SHOW_NAMES);
    CMD3(CCC_XrrMask, "xrr_show_players_hp", &g_xrr_flags, XRR_SET_SHOW_PLAYERS_HP);
    CMD3(CCC_XrrMask, "xrr_show_net_health", &g_xrr_flags, XRR_SET_SHOW_NET_HEALTH);
    CMD3(CCC_XrrMask, "xrr_chat_enable", &g_xrr_flags, XRR_SET_CHAT_ENABLE);
    CMD3(CCC_XrrMask, "xrr_chat_sound", &g_xrr_flags, XRR_SET_CHAT_SOUND);

    // GNS fake-network simulator for local latency testing (lag is per direction:
    // "xrr_net_sim 50 2" ≈ a 100 ms-ping peer with 2% loss).
    CMD1(CCC_XrrNetSim, "xrr_net_sim");

    // Wounded/rescue solo debug.
    CMD1(CCC_XrrWoundedDebug, "xrr_wounded_debug");
    CMD3(CCC_XrrMask, "xrr_debug_relations", &g_xrr_flags, XRR_SET_DEBUG_RELATIONS);
    CMD1(CCC_XrrGoto, "xrr_goto");

    // The scripted-test runner's hooks; absent from a normal launch.
    if (strstr(Core.Params, "-xrr_test ") || strstr(Core.Params, "-xrr_suite "))
    {
        CMD1(CCC_XrrTestClaimHold, "xrr_test_claim_hold");
        CMD2(CCC_XrrTestReserveId, "xrr_test_reserve_id", true);
        CMD2(CCC_XrrTestReserveId, "xrr_test_free_id", false);
        CMD1(CCC_XrrTestHoldHello, "xrr_test_hold_hello");
        CMD1(CCC_XrrTestForgeSender, "xrr_test_forge_sender");
        CMD1(CCC_XrrTestCorpseGrab, "xrr_test_corpse_grab");
        CMD1(CCC_XrrTestSendPeerLive, "xrr_test_send_peer_live");
        CMD1(CCC_XrrTestHoldDispatch, "xrr_test_hold_dispatch");
        CMD1(CCC_XrrTestFailSend, "xrr_test_fail_send");
        CMD1(CCC_XrrTestHoldClientReady, "xrr_test_hold_client_ready");
        CMD1(CCC_XrrTestState, "xrr_test_state");    }
}
