// Voice relay: packet validation, the sender check, the host's rate cap and listener
// loop, and the PLAYER_VOICE handlers.
#include "stdafx.h"
#include "xrr_voice.h"
#include "xrr_voice_detail.h"

#include "../core/xrr_roles.h"
#include "../core/xrr_buf.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_send.h"
#include "../player/xrr_player_manager.h"
#include "Level.h"
#include "Actor.h"

namespace
{
struct SenderWindow
{
    u64 netid;
    u32 window_start_ms;
    u32 packets;
};

struct ListenerForwards
{
    u64 netid;
    u32 forwards;
};

// Main tick only. A handful of players, so linear lookups; an entry is added once per player.
xr_vector<SenderWindow>     s_senders;
xr_vector<ListenerForwards> s_forwards;
u32 s_local_plays  = 0;
u32 s_rate_dropped = 0;
u32 s_invalid      = 0;
u32 s_last_log_ms  = 0;

constexpr u32 XRR_VOICE_STATS_PERIOD_MS = 5000;

bool take_rate_slot(u64 sender)
{
    const u32 now_ms = GetTickCount();
    auto it = std::find_if(s_senders.begin(), s_senders.end(),
                           [sender](const SenderWindow& window) { return window.netid == sender; });
    if (it == s_senders.end())
    {
        s_senders.push_back({ sender, now_ms, 1 });
        return true;
    }
    if (now_ms - it->window_start_ms >= 1000)
    {
        it->window_start_ms = now_ms;
        it->packets         = 0;
    }
    return ++it->packets <= XRR_VOICE_HOST_MAX_PACKETS_PER_S;
}

void count_forward(u64 listener)
{
    for (ListenerForwards& entry : s_forwards)
        if (entry.netid == listener)
        {
            ++entry.forwards;
            return;
        }
    s_forwards.push_back({ listener, 1 });
}

CObject* existing_object(u16 id)
{
    if (id == u16(-1)) return nullptr;
    CObject* object = Level().Objects.net_Find(id);
    return object && !object->getDestroy() ? object : nullptr;
}
}

bool xrr_voice_parse(const u8* payload, u32 size, XrrVoicePacket& packet)
{
    if (size > XRR_VOICE_MAX_PAYLOAD_BYTES) return false;
    XrrReader rd(payload, size);
    packet.speaker_netid = rd.r_u64();
    packet.seq           = rd.r_u16();
    packet.flags         = rd.r_u8();
    packet.loudness      = rd.r_u8();
    packet.interference  = rd.r_u8();
    packet.frame_count   = rd.r_u8();
    if (!rd.good() || packet.frame_count < 1 || packet.frame_count > XRR_VOICE_MAX_FRAMES) return false;
    for (u8 frame = 0; frame < packet.frame_count; ++frame)
    {
        const u8 len = rd.r_u8();
        if (!rd.good() || len == 0 || len > rd.remaining()) return false;
        packet.frame_data[frame] = rd.cursor;
        packet.frame_len[frame]  = len;
        rd.cursor += len;
    }
    return rd.remaining() == 0;
}

void xrr_voice_relay(XrrHost& host, const XrrVoicePacket& packet, const xr_vector<u8>& raw_packet)
{
    if (!g_pGameLevel) return;
    XrrNetManager& net = host.net;
    const bool host_speaks = packet.speaker_netid == 0;
    CObject* const host_actor = Actor() && !Actor()->getDestroy() ? Actor() : nullptr;
    CObject* const speaker = host_speaks ? host_actor
                                         : existing_object(net.dummies().avatar_id(packet.speaker_netid));
    const bool radio = xrr_voice_radio();
    if (!speaker && !radio) return;

    // Only without radio, where the speaker always resolved.
    const float range_sq = _sqr(xrr_voice_range());
    auto in_range = [&](const CObject* listener) {
        return listener && listener->Position().distance_to_sqr(speaker->Position()) <= range_sq;
    };
    XrrPlayerManager& players = *net.get_player_manager();
    for (const XrrPlayerManager::PeerInfo& peer : players.peers())
    {
        if (peer.netid == packet.speaker_netid || peer.departing || !players.is_live(peer.netid)) continue;
        if (!radio && !in_range(existing_object(net.dummies().avatar_id(peer.netid)))) continue;
        xrr_relay_unreliable_to(peer.conn, raw_packet);
        count_forward(peer.netid);
    }

    if (host_speaks || (!radio && !in_range(host_actor))) return;
    xrr_voice_play_packet(packet.speaker_netid, packet);
    ++s_local_plays;
}

void xrr_voice_handle_packet(XrrUp& up)
{
    XrrVoicePacket packet;
    if (!xrr_voice_parse(up.raw.data() + 1, static_cast<u32>(up.raw.size() - 1), packet))
    {
        ++s_invalid;
        return;
    }
    // The sender is never 0, so a peer claiming to be the host is refused here too.
    if (!xrr_sent_by(up, packet.speaker_netid, "PLAYER_VOICE")) return;
    if (!up.host.net.get_player_manager()->is_live(up.sender)) return;
    if (!take_rate_slot(up.sender))
    {
        ++s_rate_dropped;
        return;
    }
    xrr_voice_relay(up.host, packet, up.raw);
}

void xrr_voice_handle_packet(XrrDown& down)
{
    XrrVoicePacket packet;
    if (!xrr_voice_parse(down.raw.data() + 1, static_cast<u32>(down.raw.size() - 1), packet)) return;
    const u64 speaker_key = packet.speaker_netid ? packet.speaker_netid
                                                 : down.peer.net.online_bulk().inbound_source_netid();
    // Without radio, playback needs the speaker's avatar, so a speaker without one never takes
    // a stream slot. With it, such a speaker is heard as radio.
    if (!xrr_voice_radio() && down.peer.net.dummies().avatar_id(speaker_key) == u16(-1)) return;
    xrr_voice_play_packet(speaker_key, packet);
}

void xrr_voice_relay_tick(XrrHost&)
{
    if (!g_xrr_rpc_stats) return;
    const u32 now_ms = GetTickCount();
    if (!s_last_log_ms) s_last_log_ms = now_ms;
    if (now_ms - s_last_log_ms < XRR_VOICE_STATS_PERIOD_MS) return;
    s_last_log_ms = now_ms;

    u32 total_forwards = 0;
    for (const ListenerForwards& entry : s_forwards) total_forwards += entry.forwards;
    if (total_forwards || s_local_plays || s_rate_dropped || s_invalid)
    {
        string1024 line;
        int pos = xr_sprintf(line, sizeof(line), "[xrRazom][RPC-voice] local:%u capped:%u invalid:%u fwd",
                             s_local_plays, s_rate_dropped, s_invalid);
        for (const ListenerForwards& entry : s_forwards)
            if (pos < (int)sizeof(line) - 48)
                pos += xr_sprintf(line + pos, sizeof(line) - pos, " %llu:%u", entry.netid, entry.forwards);
        Msg("%s", line);
    }
    for (ListenerForwards& entry : s_forwards) entry.forwards = 0;
    s_local_plays  = 0;
    s_rate_dropped = 0;
    s_invalid      = 0;
}

void xrr_voice_relay_end_session()
{
    s_senders.clear();
    s_forwards.clear();
    s_local_plays  = 0;
    s_rate_dropped = 0;
    s_invalid      = 0;
    s_last_log_ms  = 0;
}

void xrr_voice_relay_on_peer_left(u64 netid)
{
    s_senders.erase(std::remove_if(s_senders.begin(), s_senders.end(),
                                   [netid](const SenderWindow& window) { return window.netid == netid; }),
                    s_senders.end());
    s_forwards.erase(std::remove_if(s_forwards.begin(), s_forwards.end(),
                                    [netid](const ListenerForwards& entry) { return entry.netid == netid; }),
                     s_forwards.end());
}
