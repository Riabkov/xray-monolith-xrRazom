#pragma once

// The single policy point for which info portions never replicate: every send
// path asks is_local() before putting a name on the wire. Send-side only; both
// ends run the same build (HELLO fingerprint), so a name blocked here is
// blocked at every origin.
namespace xrr::infofilter
{
    bool is_local(pcstr name);

    // Mod extension hook. Never cleared: a name stays blocked across session
    // end and rejoin.
    void block(pcstr name);
}
