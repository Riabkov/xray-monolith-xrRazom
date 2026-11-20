#include "stdafx.h"
#include "xrr_net_health.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "ui_base.h"
#include "string_table.h"

#include <unordered_map>
#include <algorithm>
#include <iterator>

namespace xrr::nethealth
{
namespace
{
    // Tier 0 = healthy, no line; 1..4 = rising severity. Pings in ms.
    constexpr int   PING_T1 = 150;
    constexpr int   PING_T2 = 300;
    constexpr int   PING_T3 = 600;
    constexpr int   PING_T4 = 1000;

    // Fraction of packets arriving, 0..1.
    constexpr float QUAL_T1 = 0.90f;
    constexpr float QUAL_T2 = 0.70f;
    constexpr float QUAL_T3 = 0.50f;
    constexpr float QUAL_T4 = 0.30f;

    // A stall keeps the link "Connected" while traffic stops. Each end sees only
    // its half: outbound, a backlog that never drains; inbound, silence from a
    // remote that always streams during a session.
    constexpr int   BACKLOG_BYTES   = 2048;   // pending + sent-unacked reliable
    constexpr u32   STALL_MS        = 3000;
    constexpr float RECV_PPS_FLOOR  = 0.5f;
    constexpr u32   RECV_SILENCE_MS = 5000;   // rides out host level-transition lulls

    struct ConnState
    {
        u32  backlog_since_ms = 0;
        int  last_backlog     = 0;
        u32  quiet_since_ms   = 0;
        bool dumped           = false;  // one diagnostic dump per stall episode
    };

    // Written by the main tick, read by OnRender: both on the primary thread.
    struct Entry
    {
        int      tier;
        int      ping;
        bool     stalled;
        string64 label;     // empty = the peer's host link
    };
    constexpr u32 MAX_ENTRIES = 8;
    // Not declared: only the first entry_count rows are ever read.
    Entry s_entries[MAX_ENTRIES];

    struct NetHealthSessionState
    {
        std::unordered_map<HSteamNetConnection, ConnState> conns;
        u32 entry_count = 0;
        u32 next_ms     = 0;
    };
    XrrPerSession<NetHealthSessionState> s_session;

    bool s_show = true;

    constexpr u32 WINDOW_MS = 1000;

    // Peer-side lines hide ping wobble the player cannot act on; the host's
    // named per-peer lines stay unfiltered.
    constexpr int PEER_MIN_DISPLAY_TIER = 3;

    int tier_from_ping(int ping)
    {
        if (ping >= PING_T4) return 4;
        if (ping >= PING_T3) return 3;
        if (ping >= PING_T2) return 2;
        if (ping >= PING_T1) return 1;
        return 0;
    }

    int tier_from_quality(float quality)
    {
        // -1 until measured.
        if (quality < 0.0f)     return 0;
        if (quality < QUAL_T4)  return 4;
        if (quality < QUAL_T3)  return 3;
        if (quality < QUAL_T2)  return 2;
        if (quality < QUAL_T1)  return 1;
        return 0;
    }

    void dump_stall_diagnostics(ISteamNetworkingSockets* sockets,
                                HSteamNetConnection conn, pcstr label, pcstr reason,
                                const SteamNetConnectionRealTimeStatus_t& st)
    {
        Msg("[xrRazom][nethealth] STALL(%s) on '%s': state=%d ping=%dms qual_local=%.2f qual_remote=%.2f "
            "in=%.1fpps out=%.1fpps pend_unrel=%d pend_rel=%d unacked_rel=%d",
            reason, (label && *label) ? label : "host-link", (int)st.m_eState, st.m_nPing,
            st.m_flConnectionQualityLocal, st.m_flConnectionQualityRemote,
            st.m_flInPacketsPerSec, st.m_flOutPacketsPerSec,
            st.m_cbPendingUnreliable, st.m_cbPendingReliable, st.m_cbSentUnackedReliable);

        char detail[4096];
        const int rc = sockets->GetDetailedConnectionStatus(conn, detail, sizeof(detail));
        if (rc < 0)
        {
            Msg("[xrRazom][nethealth] detailed status unavailable (rc=%d)", rc);
            return;
        }
        // rc > 0 = truncated to our buffer. One Msg per line: the log writer
        // handles long single lines poorly.
        for (char* line = detail; line && *line; )
        {
            char* nl = strchr(line, '\n');
            if (nl) *nl = 0;
            if (*line) Msg("[xrRazom][nethealth]   %s", line);
            line = nl ? nl + 1 : nullptr;
        }
    }

    int evaluate_conn(HSteamNetConnection conn, pcstr label, int& out_ping, bool& out_stalled)
    {
        auto* sockets = SteamNetworkingSockets();
        if (!sockets) return 0;

        SteamNetConnectionRealTimeStatus_t st{};
        if (sockets->GetConnectionRealTimeStatus(conn, &st, 0, nullptr) != k_EResultOK)
            return 0;

        out_ping = st.m_nPing;

        float qual = st.m_flConnectionQualityLocal;
        if (st.m_flConnectionQualityRemote >= 0.0f)
            qual = (qual < 0.0f) ? st.m_flConnectionQualityRemote
                                 : std::min(qual, st.m_flConnectionQualityRemote);

        int tier = std::max(tier_from_ping(st.m_nPing), tier_from_quality(qual));

        const u32 now     = Device.dwTimeGlobal;
        const int backlog = st.m_cbPendingReliable + st.m_cbSentUnackedReliable;
        ConnState& cs = s_session->conns[conn];
        if (backlog > BACKLOG_BYTES)
        {
            // A shrinking backlog is a bulk being acked, not a stall.
            if (cs.backlog_since_ms == 0 || backlog < cs.last_backlog)
                cs.backlog_since_ms = now;
        }
        else
            cs.backlog_since_ms = 0;
        cs.last_backlog = backlog;

        if (st.m_flInPacketsPerSec < RECV_PPS_FLOOR)
        {
            if (cs.quiet_since_ms == 0)
                cs.quiet_since_ms = now;
        }
        else
            cs.quiet_since_ms = 0;

        pcstr reason = nullptr;
        if (cs.backlog_since_ms != 0 && now - cs.backlog_since_ms >= STALL_MS)
            reason = "backlog";
        else if (cs.quiet_since_ms != 0 && now - cs.quiet_since_ms >= RECV_SILENCE_MS)
            reason = "recv-silence";
        else if (st.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
            reason = "problem-detected";
        const bool stalled = reason != nullptr;

        if (stalled)
        {
            tier        = 4;
            out_stalled = true;
            if (!cs.dumped)
            {
                cs.dumped = true;
                dump_stall_diagnostics(sockets, conn, label, reason, st);
            }
        }
        else if (cs.dumped)
        {
            // A heal without reconnect tells a route hiccup from a reliable
            // stream wedged until rejoin.
            cs.dumped = false;
            Msg("[xrRazom][nethealth] stall on '%s' cleared (ping=%dms)",
                (label && *label) ? label : "host-link", st.m_nPing);
        }
        return tier;
    }

}

void evaluate(const xr_vector<WatchedConn>& conns)
{
    NetHealthSessionState& session = *s_session;
    session.entry_count = 0;
    for (const WatchedConn& wc : conns)
    {
        if (wc.conn == k_HSteamNetConnection_Invalid) continue;
        int  ping    = 0;
        bool stalled = false;
        int  tier    = evaluate_conn(wc.conn, wc.label, ping, stalled);
        if (tier <= 0 || session.entry_count >= MAX_ENTRIES) continue;

        Entry& entry = s_entries[session.entry_count++];
        entry.tier    = tier;
        entry.ping    = ping;
        entry.stalled = stalled;
        xr_strcpy(entry.label, (wc.label && *wc.label) ? wc.label : "");
    }

    for (auto it = session.conns.begin(); it != session.conns.end(); )
    {
        const bool present = std::find_if(conns.begin(), conns.end(),
            [&](const WatchedConn& wc) { return wc.conn == it->first; }) != conns.end();
        it = present ? std::next(it) : session.conns.erase(it);
    }
}

bool try_consume_window(u32 now_ms)
{
    u32& next_ms = s_session->next_ms;
    if (now_ms < next_ms) return false;
    next_ms = now_ms + WINDOW_MS;
    return true;
}

void set_show(bool on)
{
    s_show = on;
}
}

// Render slot: never touches GNS or Lua.
void xrr_render_net_health()
{
    PROF_EVENT("xrr::net_health");
    using namespace xrr::nethealth;

    const u32 entry_count = s_session->entry_count;
    if (entry_count == 0 || !s_show) return;

    CGameFont* font = UI().Font().pFontGraffiti22Russian;
    if (!font) return;

    static const u32 tier_colors[5] = {
        0,
        0xB4EE9B17,   // t1: vanilla warn orange, slightly translucent
        0xFFEE9B17,   // t2: warn orange, full
        0xFFE06A19,   // t3: deep orange
        0xFFE03A2A,   // t4: red
    };

    // Top tier blinks so a sustained outage does not fade into the scenery; one
    // phase for all lines, so a multi-peer outage flashes as a block.
    const float phase   = Device.fTimeGlobal * 2.0f;
    const bool  blanked = (phase - int(phase)) > 0.7f;

    const float x      = float(Device.dwWidth) * 0.5f;
    float       y      = float(Device.dwHeight) * 0.08f;
    const float line_h = font->GetHeight() * 1.1f;

    // Re-read each draw: the language can change at runtime.
    const STRING_VALUE host_link   = CStringTable().translate("st_xrr_net_health_connection");
    const STRING_VALUE no_response = CStringTable().translate("st_xrr_net_health_no_response");
    const STRING_VALUE ms_unit     = CStringTable().translate("st_xrr_unit_ms");

    for (u32 i = 0; i < entry_count; ++i)
    {
        const Entry& entry = s_entries[i];
        if (!entry.label[0] && entry.tier < PEER_MIN_DISPLAY_TIER) continue;
        if (entry.tier >= 4 && blanked) { y += line_h; continue; }

        string128 buf;
        pcstr who = entry.label[0] ? entry.label : host_link.c_str();
        if (entry.stalled)
            xr_sprintf(buf, "%s: %s", who, no_response.c_str());
        else
            xr_sprintf(buf, "%s: %d %s", who, entry.ping, ms_unit.c_str());

        font->SetAligment(CGameFont::alCenter);
        font->SetColor(tier_colors[entry.tier]);
        font->Out(x, y, "%s", buf);
        y += line_h;
    }
}
