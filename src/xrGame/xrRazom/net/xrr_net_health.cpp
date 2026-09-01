#include "stdafx.h"
#include "xrr_net_health.h"
#include "../core/xrr_engine_bridge.h"
#include "ui_base.h"   // UI().Font() — CGameFont itself comes via stdafx

#include <unordered_map>
#include <algorithm>
#include <iterator>

namespace xrr::nethealth
{
namespace
{
    // ── Tier thresholds ──────────────────────────────────────────────────────
    // Tier 0 = healthy (no indicator). 1..4 map to max_ping_warn_1..4, whose
    // texture alpha ramps 30→64→160→255 — so tier == visible severity.

    // Latency (ms). Below T1 = healthy.
    constexpr int   PING_T1 = 150;
    constexpr int   PING_T2 = 300;
    constexpr int   PING_T3 = 600;
    constexpr int   PING_T4 = 1000;

    // Link quality (fraction of packets arriving, 0..1). Lower = worse.
    constexpr float QUAL_T1 = 0.90f;
    constexpr float QUAL_T2 = 0.70f;
    constexpr float QUAL_T3 = 0.50f;
    constexpr float QUAL_T4 = 0.30f;

    // Stall detection: the symptom we actually care about — link stays "Connected"
    // but real traffic stops moving. Two independent triggers, because the two
    // ends of a dying link see different halves of the problem (field-verified
    // 2026-06-12: host's reliable backlog tripped while the peer — whose sends
    // were fine and who simply stopped RECEIVING — saw nothing):
    //   outbound: our reliable backlog climbs and never drains
    //   inbound:  the remote streams constantly during a live session (player
    //             state / AI bulk / acks), so multi-second receive silence on a
    //             "Connected" link means their traffic is being eaten in flight
    constexpr int   BACKLOG_BYTES   = 2048;   // pending + sent-unacked reliable
    constexpr u32   STALL_MS        = 3000;
    constexpr float RECV_PPS_FLOOR  = 0.5f;   // below this = effectively silent
    constexpr u32   RECV_SILENCE_MS = 5000;   // longer than STALL_MS: rides out
                                              // host level-transition lulls

    struct ConnState
    {
        u32  backlog_since_ms = 0;
        u32  quiet_since_ms   = 0;
        bool dumped           = false;  // one diagnostic dump per stall episode
    };
    std::unordered_map<HSteamNetConnection, ConnState> s_conns;

    // Display list, written by evaluate() (main tick) and read by
    // xrr_render_net_health() (CLevel::OnRender). Both run on the primary
    // thread — the engine's secondary thread is the alife update, which never
    // touches this — so plain data is safe; no synchronisation needed. (The
    // nameplates atomic guards a Lua-fed value, a different hazard.)
    struct Entry
    {
        int      tier;
        int      ping;
        bool     stalled;
        string64 label;     // empty → unattributed "CONNECTION:" line (peer side)
    };
    constexpr u32 MAX_ENTRIES = 8;
    Entry s_entries[MAX_ENTRIES];
    u32   s_entry_count = 0;

    // MCM "show_net_health" — gates the on-screen warning ONLY. Detection and
    // the one-shot stall dumps keep running regardless, so the field tracing
    // survives players who turn the UI off. Plain bool: written from the MCM
    // Lua setter (main thread) and read by the render hook (same thread).
    bool s_show = true;

    // Next Device.dwTimeGlobal at which evaluate() is worth running (due()).
    u32 s_next_ms = 0;

    // Unattributed (peer-side "CONNECTION:") lines render only from this tier
    // up — minor ping wobble is noise to a player who can't act on it. Host
    // lines stay unfiltered: the host is the session operator and the named
    // per-peer lines are its only early view of a degrading peer link.
    constexpr int PEER_MIN_DISPLAY_TIER = 3;

    int tier_from_ping(int ping)
    {
        if (ping >= PING_T4) return 4;
        if (ping >= PING_T3) return 3;
        if (ping >= PING_T2) return 2;
        if (ping >= PING_T1) return 1;
        return 0;
    }

    int tier_from_quality(float q)
    {
        // Quality can read -1 when not yet measured; ignore until known.
        if (q < 0.0f)     return 0;
        if (q < QUAL_T4)  return 4;
        if (q < QUAL_T3)  return 3;
        if (q < QUAL_T2)  return 2;
        if (q < QUAL_T1)  return 1;
        return 0;
    }

    // Stall post-mortem into the game log, once per episode. The detailed dump
    // is GNS's own multi-line report — current route (direct P2P vs which SDR
    // relay), MTU, loss both ways, send buffer depth. Captured at the moment
    // the stall trips so the friend's log answers "what was the link doing"
    // without anyone reproducing it on demand. Reading it:
    //   pending_reliable climbing while quality ~1.0 → MTU blackhole +
    //     reliable head-of-line wedge (big packets dropped, keepalives pass)
    //   route flapping relay↔direct                  → NAT/ICE path death
    //   ping in the thousands                        → uplink saturation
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
        // Multi-line blob (rc>0 = truncated to our buffer; log what we got).
        // Msg one line at a time — the log writer handles long single lines
        // poorly and per-line output keeps the dump grep-able.
        for (char* line = detail; line && *line; )
        {
            char* nl = strchr(line, '\n');
            if (nl) *nl = 0;
            if (*line) Msg("[xrRazom][nethealth]   %s", line);
            line = nl ? nl + 1 : nullptr;
        }
    }

    // Worst tier across one connection, plus whether it's an outright stall.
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

        // Reliable backlog stall tracking (per connection).
        const u32 now     = Device.dwTimeGlobal;
        const int backlog = st.m_cbPendingReliable + st.m_cbSentUnackedReliable;
        ConnState& cs = s_conns[conn];
        if (backlog > BACKLOG_BYTES)
        {
            if (cs.backlog_since_ms == 0)
                cs.backlog_since_ms = now;
        }
        else
            cs.backlog_since_ms = 0;

        // Inbound-silence tracking — the receiving-end half of stall detection.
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
            // Episode over — re-arm, and record that the link healed WITHOUT a
            // reconnect (distinguishes a transient route hiccup from the
            // wedged-until-rejoin reliable-stream case).
            cs.dumped = false;
            Msg("[xrRazom][nethealth] stall on '%s' cleared (ping=%dms)",
                (label && *label) ? label : "host-link", st.m_nPing);
        }
        return tier;
    }

}

void evaluate(const xr_vector<WatchedConn>& conns)
{
    s_entry_count = 0;
    for (const WatchedConn& wc : conns)
    {
        if (wc.conn == k_HSteamNetConnection_Invalid) continue;
        int  ping    = 0;
        bool stalled = false;
        int  tier    = evaluate_conn(wc.conn, wc.label, ping, stalled);
        if (tier <= 0 || s_entry_count >= MAX_ENTRIES) continue;

        Entry& e = s_entries[s_entry_count++];
        e.tier    = tier;
        e.ping    = ping;
        e.stalled = stalled;
        xr_strcpy(e.label, (wc.label && *wc.label) ? wc.label : "");
    }

    // Forget stall state for connections we no longer own (disconnected peers).
    for (auto it = s_conns.begin(); it != s_conns.end(); )
    {
        const bool present = std::find_if(conns.begin(), conns.end(),
            [&](const WatchedConn& wc) { return wc.conn == it->first; }) != conns.end();
        it = present ? std::next(it) : s_conns.erase(it);
    }
}

bool due(u32 now_ms)
{
    if (now_ms < s_next_ms) return false;
    s_next_ms = now_ms + 1000;
    return true;
}

void clear()
{
    s_conns.clear();
    s_entry_count = 0;
    s_next_ms     = 0;
}

void set_show(bool on)
{
    s_show = on;
}
}

// Render hook — called from CLevel::OnRender right after xrr_render_nameplates.
// Top-center warning text, one line per problematic connection: the peer sees
// its own host link ("CONNECTION: 1002 ms"), the host sees each affected peer
// by name ("kulya: 1002 ms") — one name lit = that peer's problem, all names
// lit = the host's own uplink. Severity-colored, blinking at the top tier.
// Never touches GNS or Lua from the render slot.
void xrr_render_net_health()
{
    using namespace xrr::nethealth;

    if (s_entry_count == 0 || !s_show) return;

    CGameFont* font = UI().Font().pFontGraffiti22Russian;
    if (!font) return;

    static const u32 tier_colors[5] = {
        0,
        0xB4EE9B17,   // t1: vanilla warn orange, slightly translucent
        0xFFEE9B17,   // t2: warn orange, full
        0xFFE06A19,   // t3: deep orange
        0xFFE03A2A,   // t4: red
    };

    // Top tier blinks (2 Hz, 70% duty) — sustained outage must not fade into
    // the scenery the way a static element does. One phase for all lines so a
    // multi-peer outage flashes as a block, not a shimmer.
    const float phase   = Device.fTimeGlobal * 2.0f;
    const bool  blanked = (phase - int(phase)) > 0.7f;

    const float x      = float(Device.dwWidth) * 0.5f;
    float       y      = float(Device.dwHeight) * 0.08f;
    const float line_h = font->GetHeight() * 1.1f;

    for (u32 i = 0; i < s_entry_count; ++i)
    {
        const Entry& e = s_entries[i];
        if (!e.label[0] && e.tier < PEER_MIN_DISPLAY_TIER) continue;
        if (e.tier >= 4 && blanked) { y += line_h; continue; }

        string128 buf;
        pcstr who = e.label[0] ? e.label : "CONNECTION";
        if (e.stalled)
            xr_sprintf(buf, "%s: NO RESPONSE", who);
        else
            xr_sprintf(buf, "%s: %d ms", who, e.ping);

        font->SetAligment(CGameFont::alCenter);
        font->SetColor(tier_colors[e.tier]);
        font->Out(x, y, "%s", buf);
        y += line_h;
    }
}
