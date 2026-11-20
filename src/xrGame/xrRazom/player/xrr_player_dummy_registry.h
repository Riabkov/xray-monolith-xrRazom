#pragma once
#include "xrCore/_stl_extensions.h"
#include <unordered_map>
#include <unordered_set>

struct ProxySpawnWeapon { u8 slot{ 0 }; xr_string section; };

// Keyed by sender netid: the netid→id mapping may not exist yet. Carries
// the full snapshot, since after a level transition the spawn visual is naked.
struct DeferredPlayerEquipped {
    xr_string visual;
    xr_string weapon_sec;
    u8        active_slot{ 0 };
    u8        lights{ 0 };
    u16       device_id{ u16(-1) };        // the hand device showing; 0xFFFF = none
    u8        addon_state{ 0 };
    u8        fire_mode{ 0 };
    u8        gl_mode{ 0 };
    u16       weapon_item_id{ u16(-1) };   // 0xFFFF = unknown
    u16       outfit_item_id{ u16(-1) };   // 0xFFFF = slot empty
    u16       helmet_item_id{ u16(-1) };
    u16       torch_item_id{ u16(-1) };
    u16       worn_light_id{ u16(-1) };
};

// The deferred PLAYER_EQUIPPED is level state (end_level calls drop_deferred_equipped());
// the rest is objects state (end_objects calls clear(), as end_session does).
class XrrPlayerDummyRegistry
{
    // Private: a dummy's arrival and departure also drive the mirror registry, map
    // marker and wounded set, which only XrrNetManager's register/release do.
    friend class XrrNetManager;
    void    add(u64 peer_netid, u16 id);
    u16     remove(u64 peer_netid);   // u16(-1) when not registered

public:
    void    clear();

    bool    is_dummy(u16 id)         const { return m_ids.count(id) > 0; }
    u16     avatar_id(u64 netid)     const;   // u16(-1) when unknown
    u64     peer_netid(u32 id)       const;
    const std::unordered_set<u16>& ids() const { return m_ids; }
    // Works on both sides, unlike the host-only XrrPlayerManager::peers().
    const std::unordered_map<u64, u16>& netid_to_id() const { return m_netid_to_id; }

    void    register_proxy_weapon(u16 proxy_id, u8 slot, pcstr section);
    bool    consume_proxy_weapon(u16 proxy_id, u8& out_slot, xr_string& out_section);

    // UI metadata, keyed by netid so it survives the avatar going offline.
    void      set_armor(u64 peer_netid, pcstr section) { m_armor[peer_netid] = section ? section : ""; }
    xr_string armor(u64 peer_netid) const;

    void      set_community(u64 peer_netid, pcstr bare) { m_community[peer_netid] = bare ? bare : ""; }
    xr_string community(u64 peer_netid) const;

    // A PLAYER_EQUIPPED that arrived before its avatar; the avatar's setup applies it.
    void defer_player_equipped(u64 sender_netid, pcstr visual, pcstr weapon_sec,
                               u8 active_slot, u8 lights,
                               u16 device_id, u8 addon_state, u8 fire_mode, u8 gl_mode,
                               u16 weapon_item_id, u16 outfit_item_id, u16 helmet_item_id,
                               u16 torch_item_id, u16 worn_light_id);
    const DeferredPlayerEquipped* deferred_equipped(u64 netid) const;
    // A newer live-applied PLAYER_EQUIPPED must drop the deferral, or the setup
    // drain later in the same tick replays the older snapshot over it.
    void clear_deferred_equipped(u64 netid) { m_deferred_equipped.erase(netid); }
    // The next level's setup must not replay this one's snapshot.
    void drop_deferred_equipped() { m_deferred_equipped.clear(); }

private:
    std::unordered_set<u16>              m_ids;
    std::unordered_map<u64, u16>         m_netid_to_id;
    std::unordered_map<u16, ProxySpawnWeapon> m_proxy_weapons;
    std::unordered_map<u64, xr_string>        m_armor;
    std::unordered_map<u64, xr_string>        m_community;
    std::unordered_map<u64, DeferredPlayerEquipped> m_deferred_equipped;
};

// Returns the count written (≤ cap); 0 in solo.
u32 xrr_player_dummy_ids(u16* out, u32 cap);
