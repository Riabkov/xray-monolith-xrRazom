#pragma once

// Always-on workload counters, logged while a session is active. They count
// volume, not wall time, so they hold up under same-machine contention.

struct XrrPerfStats
{
    u32 crow_forced        = 0;
    // Crow set by verdict tier, sum = crow_forced. An NPC takes the tier of the
    // first peer that crowed it, so with several peers the split is approximate.
    u32 crow_core          = 0;
    u32 crow_wedge         = 0;
    u32 crow_scope         = 0;
    u32 crow_dummy         = 0;
    // Reference only: NPCs vanilla's own rules would crow on the host. Reads 0
    // unless xrr_perf_probe is on.
    u32 crow_vanilla       = 0;
    u32 crow_peak          = 0;
    u32 crow_wedge_peak    = 0;
    // shedule_Scale calls where the peer bubble beat the host camera
    u32 sched_bubble_hits  = 0;

    // Last AI-broadcast tick
    u32 bcast_npc          = 0;
    u32 bcast_eligible     = 0;
    u32 bcast_emitted      = 0;
    u32 bcast_scan_us      = 0;
    // Per 10 s window. extract_us: the send loop of each tick with a due NPC. late:
    // (tick - last check) / skip per due (NPC, peer) pair, 1.0 = on time; a skip that
    // drops (scope on, cone entry) reads late at once.
    u32   bcast_extract_us_sum   = 0;
    u32   bcast_extract_us_max   = 0;
    u32   bcast_extract_ticks    = 0;
    float bcast_late_sum         = 0.f;
    float bcast_late_max         = 0.f;
    u32   bcast_late_n           = 0;
    u32   bcast_bytes_max        = 0;   // largest bulk payload sent to one peer

    u32 phys_scan_visited  = 0;
    u32 phys_scan_added    = 0;
    u32 corpse_scan_visited = 0;
    u32 corpse_scan_added  = 0;

    // Inbound RPCs handled / deferred by the dispatch budget
    u32 dispatch_msgs      = 0;
    u32 dispatch_deferred  = 0;

    u32 equipped_polls     = 0;

    // Peer-side; everything above is host-only. Mirror objects online, and the
    // live ones among them.
    u32 mirrors_online     = 0;
    u32 mirrors_live       = 0;
    // Mirrors switched offline / onlined
    u32 mir_off            = 0;
    u32 mir_on             = 0;
    // The mirror timeline allowance now, and samples whose spacing fitted the buffer
    // but arrived after the render time had passed the mirror's newest one (per window).
    u32 mir_j_ms           = 0;
    u32 mir_underruns      = 0;

    u32 next_log_ms        = 0;
};

inline XrrPerfStats& xrr_stats()
{
    static XrrPerfStats stats;
    return stats;
}

inline void xrr_stats_maybe_log(u32 now_ms)
{
    XrrPerfStats& stats = xrr_stats();
    if (now_ms < stats.next_log_ms) return;
    const bool first = (stats.next_log_ms == 0);
    stats.next_log_ms = now_ms + 10000;
    if (first) return;  // skip the partial first window
    Msg("[xrr-stats] crow=%u(core=%u wedge=%u scope=%u dummy=%u) van=%u crowpk=%u/%u sched=%u "
        "bcast=%u/%u/%u scan_us=%u extract_us=%u/%u late=%.2f/%.2f bulk_max=%u "
        "phys_scan=%u/%u corpse_scan=%u/%u disp=%u/%u eq_polls=%u "
        "mirrors=%u/%u mir_off=%u mir_on=%u mir_j=%u underrun=%u",
        stats.crow_forced, stats.crow_core, stats.crow_wedge, stats.crow_scope, stats.crow_dummy,
        stats.crow_vanilla, stats.crow_peak, stats.crow_wedge_peak, stats.sched_bubble_hits,
        stats.bcast_npc, stats.bcast_eligible, stats.bcast_emitted, stats.bcast_scan_us,
        stats.bcast_extract_ticks ? stats.bcast_extract_us_sum / stats.bcast_extract_ticks : 0u,
        stats.bcast_extract_us_max,
        stats.bcast_late_n ? double(stats.bcast_late_sum / float(stats.bcast_late_n)) : 0.0,
        double(stats.bcast_late_max), stats.bcast_bytes_max,
        stats.phys_scan_visited, stats.phys_scan_added,
        stats.corpse_scan_visited, stats.corpse_scan_added,
        stats.dispatch_msgs, stats.dispatch_deferred, stats.equipped_polls,
        stats.mirrors_live, stats.mirrors_online, stats.mir_off, stats.mir_on, stats.mir_j_ms, stats.mir_underruns);
    stats.mir_off = stats.mir_on = stats.mir_underruns = 0;
    stats.sched_bubble_hits = 0;
    stats.crow_peak = stats.crow_wedge_peak = 0;
    stats.bcast_extract_us_sum = stats.bcast_extract_us_max = stats.bcast_extract_ticks = 0;
    stats.bcast_late_sum = stats.bcast_late_max = 0.f;
    stats.bcast_late_n = stats.bcast_bytes_max = 0;
    stats.phys_scan_visited = stats.phys_scan_added = 0;
    stats.corpse_scan_visited = stats.corpse_scan_added = 0;
    stats.dispatch_msgs = stats.dispatch_deferred = 0;
    stats.equipped_polls = 0;
}
