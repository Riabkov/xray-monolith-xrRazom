#pragma once
#include "xrCore/xrCore.h"

struct XrrReader;
struct XrrWriter;
class  XrrNetManager;

// Intra-level teleport sync. The patched xr_effects.teleport_actor routes its
// locally resolved move through the host; only xrr_teleport_apply_filtered moves
// the local actor, so every machine teleports in one radius-gated, deduped step.

// radius rides the wire: every machine gates on the originator's setting.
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
void xrr_teleport_send_all(XrrNetManager* mgr, const Fvector& dest, float heading,
                           bool has_dir, const Fvector& origin, u16 gvid);

// Peer: forwards to the host and does not move locally.
void xrr_teleport_send_request(XrrNetManager* mgr, const Fvector& dest, float heading,
                               bool has_dir, const Fvector& origin, u16 gvid);

void xrr_teleport_handle_request(XrrNetManager* mgr, XrrReader& rd);

// Moves the local actor (via Lua OnTeleportApply) only when dest is on this level,
// the actor is within radius of origin, and it is not a repeat of the last teleport.
void xrr_teleport_apply_filtered(const XrrTeleportWire& tp);

void xrr_teleport_sync_reset();
