#include "stdafx.h"
#include "xrr_level_music_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "Level.h"
#include "level_sounds.h"

// Process-wide like the engine's serial, so a level change needs no reset.
static u32 s_sent_serial = 0;

static bool playing_track(string_path& file, u32& elapsed_ms, u32& serial)
{
    if (!g_pGameLevel) return false;
    CLevelSoundManager* snd = Level().level_sound_manager();
    return snd && snd->PlayingTrack(file, elapsed_ms, serial);
}

static XrrWriter track_payload(pcstr file, u32 elapsed_ms)
{
    XrrWriter writer;
    writer.w_str(file);
    writer.w_u32(elapsed_ms);
    return writer;
}

void xrr_level_music_host_tick(XrrHost& host)
{
    string_path file;
    u32 elapsed_ms, serial;
    if (!playing_track(file, elapsed_ms, serial) || serial == s_sent_serial) return;
    s_sent_serial = serial;
    host.net.send_rpc_all(XrrMsgType::LEVEL_MUSIC, track_payload(file, elapsed_ms).buf);
    Msg("[xrRazom][music] host: '%s' +%ums -> all", file, elapsed_ms);
}

void xrr_level_music_send_current(XrrNetManager* mgr, HSteamNetConnection conn)
{
    string_path file;
    u32 elapsed_ms, serial;
    if (!playing_track(file, elapsed_ms, serial)) return;
    mgr->send_rpc_to_conn(conn, XrrMsgType::LEVEL_MUSIC, track_payload(file, elapsed_ms).buf);
    Msg("[xrRazom][music] host: '%s' +%ums -> conn %u", file, elapsed_ms, conn);
}

void xrr_handle_level_music(XrrDown& down)
{
    XrrReader& rd = down.rd;
    const XrrStrView name = rd.r_str();
    const u32 elapsed_ms  = rd.r_u32();
    if (!rd.ok || !name.len || name.len >= sizeof(string_path))
    {
        Msg("![xrRazom][music] peer: unreadable track message — dropped");
        return;
    }

    // Before PEER_LIVE a broadcast may have waited out the load, so its offset is
    // stale; the host answers PEER_LIVE with the current track.
    if (!down.peer.net.peer_live_sent() || !g_pGameLevel)
    {
        Msg("[xrRazom][music] peer: '%.*s' before PEER_LIVE — dropped", int(name.len), name.ptr);
        return;
    }
    CLevelSoundManager* snd = Level().level_sound_manager();
    if (!snd)
    {
        Msg("![xrRazom][music] peer: '%.*s' with no level sound manager — dropped", int(name.len), name.ptr);
        return;
    }

    string_path file;
    memcpy(file, name.ptr, name.len);
    file[name.len] = 0;
    snd->QueueHostTrack(file, elapsed_ms);
}
