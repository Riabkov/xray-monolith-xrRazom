#pragma once
#include "../core/xrr_roles.h"

// Per-family hooks the PDA sync coordinator calls; not public API.

namespace XrrPdaSync { namespace detail
{
    // Host halves end with the world, peer halves with the session; each is empty on
    // the other role.
    void sterrain_host_clear();
    void role_host_clear();
    void role_peer_clear();
    void stash_host_clear();
    void stash_peer_clear();

    // Host-side Lua-seam dispatch.
    void sterrain_host_added  (XrrHost& host, u16 id, pcstr spot_type, pcstr hint);
    void sterrain_host_removed(XrrHost& host, u16 id, pcstr spot_type);
    void role_host_added      (XrrHost& host, u16 id, pcstr spot_type);
    void role_host_removed    (XrrHost& host, u16 id, pcstr spot_type);
    void stash_host_added     (XrrHost& host, u16 id, pcstr spot_type, pcstr hint);
    void stash_host_removed   (XrrHost& host, u16 id, pcstr spot_type);
    void stash_peer_removed   (XrrPeer& peer, u16 id, pcstr spot_type);

    // Host: resends a hint only for a spot this family sent and only when the text differs.
    void sterrain_host_hint   (XrrHost& host, u16 id, pcstr spot_type, pcstr hint);
    void stash_host_hint      (XrrHost& host, u16 id, pcstr spot_type, pcstr hint);

    // Peer: a hint for a stash spot still waiting for its object. False when none waits.
    bool stash_parked_hint(u32 host_id, pcstr spot, pcstr hint);

    // Per-tick hooks.
    void role_tick   (XrrPeer& peer, u32 now);
    void stash_tick  (XrrPeer& peer);

    // Entity-death hooks.
    void role_peer_entity_died      (XrrPeer& peer, u16 id);

    // Peer -> host STASH_REMOVE. Takes the manager, not a peer: the Lua bind
    // send_peer_stash_remove also runs with no session.
    void send_peer_stash_remove_up(XrrNetManager& net, u32 host_id, pcstr spot_type);
}}
