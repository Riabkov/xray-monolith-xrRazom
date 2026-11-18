#pragma once

struct XrrReader;
struct XrrUp;
struct XrrHost;

// AI helicopters as host-authoritative kinematic mirrors. A heli reaches the peer as
// a row and comes and goes with its level there as on the host (it never switches
// offline by distance); the host streams pose, damage and death state and the
// explosion edge, the peer renders the interpolated transform with its own brain
// suppressed and forwards its hits to the host.

void xrr_heli_host_tick(XrrHost& host, u32 dt_ms);

void xrr_handle_heli_state(XrrReader& rd);
void xrr_handle_heli_lifecycle(XrrReader& rd);
void xrr_handle_peer_heli_hit(XrrUp& c);

// Peer: the heli's id was released; its streamed state must not reach a recycled id.
void xrr_heli_forget(u16 id);

void xrr_heli_sync_reset();
