#pragma once

struct XrrReader;
class  CGameObject;

// Host-authoritative zone state (ZONE_STATE). Every machine runs a local
// server, so each CCustomZone would cycle privately; a peer stops generating
// state (xrr_zone_state_is_remote) and applies the host's stream instead.
namespace XrrZoneStateSync
{
    // Rides with an id so a recycled id can't take a state meant for its old
    // wearer. A u32, not the string: it goes out with every delta.
    u32 section_crc(pcstr section);

    // Join bulk and runtime delta share one wire shape, so this parses both.
    // Peer-side; drops loudly on a host.
    void handle(XrrReader& rd);

    // A state that arrived before the peer had the zone: applied from the
    // xrr_on_object_net_spawn seam when the zone comes online.
    void apply_pending(CGameObject* obj);

    // The host released this id; drop its cached state before the id is re-minted.
    void forget(u16 id);

    // Level change / session teardown.
    void reset();
}
