#pragma once
#include "xrr_peer_data.h"
#include <unordered_map>

// Host-side database of peer player state, surviving disconnect and level
// transition. Keyed by lowercase nickname: the stable identity across reconnects.
class XrrPeerDb
{
public:
    PeerPlayerData*       find(pcstr nickname);
    const PeerPlayerData* find(pcstr nickname) const;
    bool                  has(pcstr nickname) const;

    PeerPlayerData&       ensure(pcstr nickname, u64 netid);

    // game_time_ms 0 = clock unavailable: the previous last_seen stamp is kept.
    void                  mark_disconnected(pcstr nickname, u64 game_time_ms);

    // Returns false when old_nickname is absent or new_nickname is already taken
    // (never overwritten); the caller owns collision validation.
    bool                  rename(pcstr old_nickname, pcstr new_nickname);

    void capture_player_state(pcstr nickname, u16 mask,
                              const Fvector& pos, float yaw, float aim_yaw,
                              float health, float radiation);

    // outfit_item_id / helmet_item_id: 0xFFFF = slot empty.
    void capture_player_equipped(pcstr nickname,
                                 pcstr visual, pcstr armor, pcstr helmet,
                                 pcstr detector, pcstr weapon,
                                 u8 slot, u8 addon, s8 fire_mode, u8 gl_mode,
                                 u16 weapon_item_id, u16 outfit_item_id, u16 helmet_item_id,
                                 u8 lights);

    void capture_quickslots(pcstr nickname, const xr_string slots[4]);

    // Replaces the whole stored inventory.
    void store_inventory(pcstr nickname, u32 money,
                         const xr_vector<PeerInventoryItem>& items);

    void on_item_add   (pcstr nickname, u32 peer_item_id,
                        const PeerInventoryItem& item);
    void on_item_remove(pcstr nickname, u32 peer_item_id);
    void on_item_mutate(pcstr nickname, u32 peer_item_id,
                        u16 field_mask, const PeerInventoryItem& diff);

    void clear();  // world-load seam only: lifetime is the world's, not the session's

    using Map = std::unordered_map<xr_string, PeerPlayerData>;
    Map::iterator       begin()       { return m_db.begin(); }
    Map::iterator       end()         { return m_db.end(); }
    Map::const_iterator begin() const { return m_db.begin(); }
    Map::const_iterator end()   const { return m_db.end(); }
    bool                empty() const { return m_db.empty(); }

    // host_seat > 0: the host sits in host_car's passenger seat k, for a load to resume.
    void save(pcstr save_name, u16 host_car, u8 host_seat) const;
    void load(pcstr save_name);
    bool has_any_character() const;

    // The host seat the last load() found; seat 0 = none.
    u16  loaded_host_car()  const { return m_loaded_host_car; }
    u8   loaded_host_seat() const { return m_loaded_host_seat; }

    static xr_string to_lower(pcstr text);

private:
    Map m_db;
    u16 m_loaded_host_car{ u16(-1) };
    u8  m_loaded_host_seat{ 0 };
};
