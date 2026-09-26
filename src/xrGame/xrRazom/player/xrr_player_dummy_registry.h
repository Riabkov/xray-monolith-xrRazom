#pragma once
#include "xrCore/_stl_extensions.h"
#include <unordered_map>
#include <unordered_set>

struct ProxySpawnWeapon { u8 slot{ 0 }; xr_string section; };

struct RemovedDummy { u32 host_id{ 0 }; u16 client_id{ u16(-1) }; };

class XrrPlayerDummyRegistry
{
    // Private: a dummy's arrival and departure also drive the mirror registry, map
    // marker and wounded set, which only XrrNetManager's register/release do.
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
    // Works on both sides, unlike the host-only XrrPlayerManager::peers().
    const std::unordered_map<u64, u16>& netid_to_client() const { return m_netid_to_client; }

    void    register_proxy_weapon(u16 proxy_id, u8 slot, pcstr section);
    bool    consume_proxy_weapon(u16 proxy_id, u8& out_slot, xr_string& out_section);

    // UI metadata, keyed by netid so it survives the avatar going offline.
    void      set_armor(u64 peer_netid, pcstr section) { m_armor[peer_netid] = section ? section : ""; }
    xr_string armor(u64 peer_netid) const;

    void      set_community(u64 peer_netid, pcstr bare) { m_community[peer_netid] = bare ? bare : ""; }
    xr_string community(u64 peer_netid) const;

private:
    std::unordered_set<u32>              m_host_ids;
    std::unordered_set<u16>              m_client_ids;
    // host_id and client_id are the same number (the avatar mirror adopts the
    // host's id); kept apart because the host reads one side, the peer the other.
    std::unordered_map<u64, u32>         m_netid_to_host;
    std::unordered_map<u64, u16>         m_netid_to_client;
    std::unordered_map<u16, ProxySpawnWeapon> m_proxy_weapons;
    std::unordered_map<u64, xr_string>        m_armor;
    std::unordered_map<u64, xr_string>        m_community;
};
