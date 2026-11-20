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
void xrr_handle_peer_heli_hit(XrrUp& up);

// Peer: the heli's id was released; its streamed state must not reach a recycled id.
void xrr_heli_forget(u16 id);

// False until a snapshot has arrived; the caller then keeps the last XFORM.
bool xrr_heli_get_mirror_state(u16 id, Fmatrix& out_xform,
                               bool& out_has_enemy, Fvector& out_enemy_pos,
                               bool& out_flaming);

// 0 = none, 1 = death, 2 = explode. Clears on read.
u8 xrr_heli_consume_lifecycle(u16 id);
