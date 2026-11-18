#pragma once

// The one line format of every phase machine's edges: the host transition, the host's
// per-peer stage, the peer's world entry. Each machine keeps its enum, names and legal-edge
// table, checks an edge itself and reports it here; an illegal edge is reported as an error,
// then asserted under xrr_phase_assert. The caller takes the edge either way.

// machine carries the subject when there is one ("peer <netid>").
void xrr_phase_log(pcstr machine, pcstr from, pcstr to, pcstr why, bool legal);
