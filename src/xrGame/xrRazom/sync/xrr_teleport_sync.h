#pragma once
#include "xrCore/xrCore.h"
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
struct XrrWriter;
class  XrrNetManager;

// Intra-level teleport sync. The patched xr_effects.teleport_actor routes its
// locally resolved move through the host; only xrr_teleport_apply_filtered moves
// the local actor, so every machine teleports in one radius-gated, deduped step.

// radius rides the wire: every machine gates on the host's setting. A peer's
// request still carries its own, which the host replaces.
struct XrrTeleportWire
{
    Fvector dest   { 0.f, 0.f, 0.f };
    float   heading{ 0.f };
    bool    has_dir{ false };
    Fvector origin { 0.f, 0.f, 0.f };
    u16     gvid   { 0 };
    float   radius { 0.f };

    void write(XrrWriter& w) const;
    bool read(XrrReader& rd);   // false when the reader ran dry
};

// origin is the caller's own pre-teleport position; the radius gate measures from it.
void xrr_teleport_send_all(const Fvector& dest, float heading,
                           bool has_dir, const Fvector& origin, u16 gvid);

// Peer: forwards to the host and does not move locally.
void xrr_teleport_send_request(XrrNetManager* mgr, const Fvector& dest, float heading,
                               bool has_dir, const Fvector& origin, u16 gvid);

// Host: sync teleport and its radius are the host's session rules. While the host's own
// xrr_sync_teleport is off the requester alone is moved: it skipped its local move.
void xrr_teleport_handle_request(XrrReader& rd, HSteamNetConnection sender);

// Moves the local actor only when dest is on this level,
// the actor is within radius of origin, and it is not a repeat of the last teleport.
void xrr_teleport_apply_filtered(const XrrTeleportWire& tp);

void xrr_teleport_sync_reset();
