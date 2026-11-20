#include "stdafx.h"
#include "xrr_transport.h"

// Only here: steam_api.h carries the inline SteamAPI_Init wrapper and its
// interface-version check.
#include <steam/steam_api.h>
#include <steam/isteamuser.h>
#include <steam/isteamfriends.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <random>
#include <thread>

// Exported by GameNetworkingSockets.dll but declared in no partner-SDK header.
extern "C" {
    __declspec(dllimport) bool GameNetworkingSockets_Init(
        const SteamNetworkingIdentity* pIdentity, SteamNetworkingErrMsg& errMsg);
    __declspec(dllimport) void GameNetworkingSockets_Kill();
}

namespace
{
    xrr::transport::Mode g_mode = xrr::transport::Mode::None;
    u64                   g_lan_id = 0;
    bool                  g_lan_id_loaded = false;

    // Heap-held: a joinable global std::thread would std::terminate in its static
    // dtor on any exit that skips shutdown().
    std::thread*          g_pump = nullptr;
    std::atomic<bool>     g_pump_running{ false };

    // Capped to 48 bits so it round-trips through a Lua double.
    u64 load_or_create_lan_id()
    {
        string_path path;
        xr_strcpy(path, FS.get_path("$app_data_root$")->m_Path);
        xr_strcat(path, "xrrazom_lan_id.bin");

        static const u64 k_id_mask = 0x0000FFFFFFFFFFFFull;

        FILE* file = fopen(path, "rb");
        if (file)
        {
            u64 id = 0;
            fread(&id, sizeof(id), 1, file);
            fclose(file);
            if (id != 0 && id <= k_id_mask) return id;
        }

        std::random_device rd;
        std::mt19937_64    gen(rd());
        u64 id = (gen() & k_id_mask) | 1ull;

        file = fopen(path, "wb");
        if (file)
        {
            fwrite(&id, sizeof(id), 1, file);
            fclose(file);
        }
        return id;
    }

    void ensure_lan_id()
    {
        if (!g_lan_id_loaded)
        {
            g_lan_id = load_or_create_lan_id();
            g_lan_id_loaded = true;
        }
    }

    pcstr steam_init_result_name(ESteamAPIInitResult result)
    {
        switch (result)
        {
            case k_ESteamAPIInitResult_OK:              return "OK";
            case k_ESteamAPIInitResult_FailedGeneric:   return "FailedGeneric";
            case k_ESteamAPIInitResult_NoSteamClient:   return "NoSteamClient";
            case k_ESteamAPIInitResult_VersionMismatch: return "VersionMismatch";
        }
        return "Unknown";
    }

    // Writes the file's first line into `out`, or "MISSING" / "(empty)".
    void read_steam_appid(pcstr dir, string64& out)
    {
        string_path path{};
        xr_strconcat(path, dir, "\\steam_appid.txt");

        FILE* file = fopen(path, "rb");
        if (!file)
        {
            xr_strcpy(out, "MISSING");
            return;
        }
        out[0] = 0;
        fgets(out, sizeof(out), file);
        fclose(file);
        out[strcspn(out, " \t\r\n")] = 0;
        if (!out[0]) xr_strcpy(out, "(empty)");
    }

    // A launcher, MO2 or a debugger can start the exe with a cwd other than bin\,
    // so both candidate folders are reported with what each file actually holds.
    void log_steam_appid_context()
    {
        string_path cwd{};
        GetCurrentDirectoryA(sizeof(cwd), cwd);

        string_path exe_dir{};
        GetModuleFileNameA(nullptr, exe_dir, sizeof(exe_dir));
        if (char* slash = strrchr(exe_dir, '\\')) *slash = 0;

        string64 cwd_appid, exe_appid;
        read_steam_appid(cwd, cwd_appid);
        read_steam_appid(exe_dir, exe_appid);

        char env[32]{};
        const DWORD env_len = GetEnvironmentVariableA("SteamAppId", env, sizeof(env));

        Msg("[xrRazom] steam init context: exe_dir=\"%s\" cwd=\"%s\" steam_appid.txt: exe_dir=%s cwd=%s SteamAppId=%s",
            exe_dir, cwd, exe_appid, cwd_appid, env_len ? env : "(unset)");
    }

    void pump_loop()
    {
        PROF_THREAD("xrRazom Net Pump");
        while (g_pump_running.load(std::memory_order_relaxed))
        {
            {
                PROF_EVENT("xrr::net_callbacks");
                if (g_mode == xrr::transport::Mode::Steam)
                    SteamAPI_RunCallbacks();
                else if (auto* sockets = SteamNetworkingSockets_LibV12())
                    sockets->RunCallbacks();   // standalone GNS has no SteamAPI pipe
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    void start_pump()
    {
        g_pump_running = true;
        g_pump = new std::thread(pump_loop);
    }

    // Steamworks forbids any Steam call racing SteamAPI_Shutdown / GameNetworkingSockets_Kill.
    void stop_pump()
    {
        if (!g_pump) return;
        g_pump_running = false;
        g_pump->join();
        delete g_pump;
        g_pump = nullptr;
    }
}

namespace xrr::transport
{

bool init()
{
    if (g_mode != Mode::None) return true;

    SteamErrMsg               steam_err{};
    const ESteamAPIInitResult steam_res = SteamAPI_InitEx(&steam_err);
    if (steam_res == k_ESteamAPIInitResult_OK)
    {
        g_mode = Mode::Steam;
        Msg("[xrRazom] transport=Steam (steam_api64.dll, full P2P/SDR/Friends)");
        start_pump();
        return true;
    }

    Msg("[xrRazom] SteamAPI_Init failed (%s): %s", steam_init_result_name(steam_res), steam_err);
    log_steam_appid_context();
    Msg("[xrRazom] falling back to standalone GameNetworkingSockets");

    SteamNetworkingErrMsg err{};
    if (!GameNetworkingSockets_Init(nullptr, err))
    {
        Msg("![xrRazom] GameNetworkingSockets_Init failed: %s — co-op networking disabled this run", err);
        g_mode = Mode::None;
        return false;
    }

    ensure_lan_id();
    Msg("[xrRazom] transport=GNS (GameNetworkingSockets.dll, LAN/direct-IP only) self_id=%llu", g_lan_id);
    g_mode = Mode::Gns;
    start_pump();
    return true;
}

void shutdown()
{
    stop_pump();
    switch (g_mode)
    {
        case Mode::Steam: SteamAPI_Shutdown();             break;
        case Mode::Gns:   GameNetworkingSockets_Kill();    break;
        case Mode::None:                                   break;
    }
    g_mode = Mode::None;
}

Mode mode()        { return g_mode; }
bool has_friends() { return g_mode == Mode::Steam; }
bool has_relay()   { return g_mode == Mode::Steam; }
bool has_p2p()     { return g_mode == Mode::Steam; }

u64 self_id()
{
    if (g_mode == Mode::Steam)
    {
        if (auto* user = ::SteamUser())
        {
            u64 id = user->GetSteamID().ConvertToUint64();
            if (id != 0) return id;
        }
    }
    return lan_id();
}

u64 lan_id()
{
    ensure_lan_id();
    return g_lan_id;
}

pcstr nickname()
{
    if (g_mode == Mode::Steam)
    {
        if (auto* friends = ::SteamFriends()) return friends->GetPersonaName();
    }
    return "Player";
}

ISteamNetworkingSockets* sockets()
{
    switch (g_mode)
    {
        case Mode::Steam: return SteamNetworkingSockets_SteamAPI();
        case Mode::Gns:   return SteamNetworkingSockets_LibV12();
        case Mode::None:  return nullptr;
    }
    return nullptr;
}

ISteamNetworkingUtils* utils()
{
    switch (g_mode)
    {
        case Mode::Steam: return SteamNetworkingUtils_SteamAPI();
        case Mode::Gns:   return SteamNetworkingUtils_LibV4();
        case Mode::None:  return nullptr;
    }
    return nullptr;
}

ISteamNetworkingMessages* messages()
{
    switch (g_mode)
    {
        case Mode::Steam: return SteamNetworkingMessages_SteamAPI();
        case Mode::Gns:   return SteamNetworkingMessages_LibV2();
        case Mode::None:  return nullptr;
    }
    return nullptr;
}

} // namespace xrr::transport

namespace
{
    // -1 = not reported, by a Steam client that predates the knob.
    int netsim_read_i32(ISteamNetworkingUtils* utils, ESteamNetworkingConfigValue config)
    {
        int32 out = 0; size_t cb = sizeof(out);
        const auto result = utils->GetConfigValue(config, k_ESteamNetworkingConfig_Global, 0, nullptr, &out, &cb);
        return (result == k_ESteamNetworkingGetConfigValue_OK
             || result == k_ESteamNetworkingGetConfigValue_OKInherited) ? int(out) : -1;
    }
    float netsim_read_float(ISteamNetworkingUtils* utils, ESteamNetworkingConfigValue config)
    {
        float out = 0.f; size_t cb = sizeof(out);
        const auto result = utils->GetConfigValue(config, k_ESteamNetworkingConfig_Global, 0, nullptr, &out, &cb);
        return (result == k_ESteamNetworkingGetConfigValue_OK
             || result == k_ESteamNetworkingGetConfigValue_OKInherited) ? out : -1.f;
    }
}

void xrr_net_sim_cmd(const char* args)
{
    ISteamNetworkingUtils* utils = xrr::transport::utils();
    if (!utils)
    {
        Msg("![xrRazom][netsim] transport not initialized yet");
        return;
    }

    if (args && *args)
    {
        // "off" is the all-defaults parse, not a second assignment path.
        int lag = 0, rtime = 20;
        float loss = 0.f, reorder = 0.f;
        if (0 != xr_strcmp(args, "off")
            && sscanf(args, "%d %f %f %d", &lag, &loss, &reorder, &rtime) < 1)
        {
            Msg("![xrRazom][netsim] usage: xrr_net_sim <lag_ms> [loss_pct] [reorder_pct] [reorder_ms] | off");
            return;
        }
        clamp(lag,     0, 100000);   // two-sided: lag*2 in the print must not overflow
        clamp(loss,    0.f, 100.f);
        clamp(reorder, 0.f, 100.f);
        clamp(rtime,   0, 10000);

        bool ok = true;
        ok &= utils->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_FakePacketLag_Send, lag);
        ok &= utils->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_FakePacketLag_Recv, lag);
        ok &= utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketLoss_Send, loss);
        ok &= utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketLoss_Recv, loss);
        ok &= utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketReorder_Send, reorder);
        ok &= utils->SetGlobalConfigValueFloat(k_ESteamNetworkingConfig_FakePacketReorder_Recv, reorder);
        ok &= utils->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_FakePacketReorder_Time, rtime);
        if (!ok)
            Msg("![xrRazom][netsim] transport rejected one or more values (older Steam client?)");
    }

    // Read back, never echoed: in Steam mode the installed client may silently
    // ignore a knob.
    const int   lag_ms  = netsim_read_i32(utils, k_ESteamNetworkingConfig_FakePacketLag_Send);
    const float loss_p  = netsim_read_float(utils, k_ESteamNetworkingConfig_FakePacketLoss_Send);
    const float reo_p   = netsim_read_float(utils, k_ESteamNetworkingConfig_FakePacketReorder_Send);
    const int   reo_ms  = netsim_read_i32(utils,k_ESteamNetworkingConfig_FakePacketReorder_Time);
    Msg("[xrRazom][netsim] applied: lag=%d ms each way (RTT +%d ms), loss=%.1f%%, reorder=%.1f%% (+%d ms) — this process only (-1 = not reported)",
        lag_ms, lag_ms >= 0 ? lag_ms * 2 : -1, loss_p, reo_p, reo_ms);
}
