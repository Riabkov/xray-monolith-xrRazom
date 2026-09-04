#pragma once

// The single policy point for "which info portions xrRazom refuses to
// replicate". Every send path (the give/disable deltas in
// xrr_rpc_join.cpp and the join bulk in xrr_join_sync.cpp) asks
// is_local() before putting a name on the wire; nothing else filters.
//
// The filter is SEND-side only, on both machines. There is no receive-side
// check: both ends run the same build (the HELLO config fingerprint rejects
// mismatched installs), so a name blocked here is blocked at every origin.
//
// Two inputs:
//   - the built-in table in the .cpp — xrRazom's own policy, static data with
//     no session lifecycle;
//   - block(), the extension hook for mods, reachable from Lua as
//     XrrPda():BlockInfoPortion(name).
namespace xrr::infofilter
{
    // True when `name` is per-machine state that must never reach the wire.
    bool is_local(pcstr name);

    // Extension hook: add a name to the filter for the rest of the process.
    // Deduplicated, and deliberately never cleared — a blocked name stays
    // blocked across session end / rejoin, so a mod that registers once from
    // on_game_start cannot lose its entry to a mid-game disconnect.
    void block(pcstr name);
}
