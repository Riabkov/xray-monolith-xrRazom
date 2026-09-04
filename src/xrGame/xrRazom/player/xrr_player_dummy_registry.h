#pragma once
#include "xrCore/_stl_extensions.h"  // xr_string
#include <unordered_map>
#include <unordered_set>

struct ProxySpawnWeapon { u8 slot{ 0 }; xr_string section; };

struct RemovedDummy { u32 host_id{ 0 }; u16 client_id{ u16(-1) }; };

class XrrPlayerDummyRegistry
{
    // A dummy's arrival and departure also drive the mirror registry, its map
    // marker and the wounded set — only XrrNetManager::register_player_dummy /
    // release_player_dummy do all of that. Private so no holder of the registry
    // can write it directly and skip the rest.
    friend class XrrNetManager;
    void    add(u64 peer_netid, u32 host_id, u16 client_id);
    RemovedDummy remove(u64 peer_netid);

public:
    void    clear();

    bool    is_dummy(u32 host_id)    const { return m_host_ids.count(host_id) > 0; }
    bool    is_dummy_local(u16 id)   const { return m_client_ids.count(id) > 0; }
    u16     client_id(u64 netid)     const;
    u32     host_id(u64 netid)       const;
    u64     peer_netid(u32 host_id)  const;
    const std::unordered_set<u32>& host_ids()   const { return m_host_ids; }
    const std::unordered_set<u16>& client_ids() const { return m_client_ids; }
    // Iteration source for any code that needs both the remote snetid and the
    // local proxy stalker id (push detection, etc.) without going through
    // XrrPlayerManager::peers() — that vector is host-only.
    const std::unordered_map<u64, u16>& netid_to_client() const { return m_netid_to_client; }

    void    register_proxy_weapon(u16 proxy_id, u8 slot, pcstr section);
    bool    consume_proxy_weapon(u16 proxy_id, u8& out_slot, xr_string& out_section);

    // UI metadata: the peer's equipped outfit section (PLAYER_EQUIPPED armor
    // field). Keyed by netid so it survives the avatar going offline during
    // transitions/join — feeds the party-HUD portrait (GetPeerOutfitAt).
    void      set_armor(u64 peer_netid, pcstr section) { m_armor[peer_netid] = section ? section : ""; }
    xr_string armor(u64 peer_netid) const;

    // UI metadata: a player's current bare community (DISGUISE_MIRROR join seed +
    // live changes). Peer-side substitute for PeerDb (host-only) — feeds the
    // party-HUD faction colour (GetPeerFactionAt). Same netid keying as armor.
    void      set_community(u64 peer_netid, pcstr bare) { m_community[peer_netid] = bare ? bare : ""; }
    xr_string community(u64 peer_netid) const;

private:
    std::unordered_set<u32>              m_host_ids;
    std::unordered_set<u16>              m_client_ids;
    // host_id and client_id are the same number since wave 5 (an avatar mirror
    // adopts the host's id); the two sets and the two netid maps are kept apart
    // because they answer from different sides — the host reads host_ids, the
    // peer reads client_ids.
    std::unordered_map<u64, u32>         m_netid_to_host;
    std::unordered_map<u64, u16>         m_netid_to_client;
    std::unordered_map<u16, ProxySpawnWeapon> m_proxy_weapons;
    std::unordered_map<u64, xr_string>        m_armor;
    std::unordered_map<u64, xr_string>        m_community;
};
