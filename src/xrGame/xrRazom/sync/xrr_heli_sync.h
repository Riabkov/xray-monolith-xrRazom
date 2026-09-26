#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
class  XrrNetManager;

// AI helicopters as host-authoritative kinematic mirrors: the host streams pose
// and death/explosion edges; the peer renders the interpolated transform with
// its own brain suppressed, and forwards its hits to the host.

void xrr_heli_host_tick(u32 dt_ms, XrrNetManager* mgr);

void xrr_handle_heli_state(XrrReader& rd);
void xrr_handle_heli_lifecycle(XrrReader& rd);
void xrr_handle_peer_heli_hit(XrrReader& rd);
void xrr_handle_heli_spawn(XrrReader& rd);
void xrr_handle_heli_remove(XrrReader& rd);

void xrr_send_join_helis(HSteamNetConnection conn, u64 netid);

void xrr_heli_sync_reset();
