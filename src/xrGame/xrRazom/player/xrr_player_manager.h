#pragma once
#include "../core/xrr_buf.h"
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct PeerPlayerData;
class XrrNetManager;

// Per-player routing state and targeted in-session sync (Lua: XrrPlayers()).
class XrrPlayerManager
{
public:
    void sync_task_with   (u64 netid, pcstr task, u32 giver_id, u16 stage);

    void      add_peer     (u64 netid, HSteamNetConnection conn, pcstr nickname);
    void      remove_peer  (u64 netid);
    // Routing only; the PeerDb identity is re-keyed separately.
    void      rename_peer  (u64 netid, pcstr new_nickname);
    xr_string peer_nickname(u64 netid) const;
    xr_string peer_nickname_by_conn(HSteamNetConnection conn) const;
    u64       netid_by_conn(HSteamNetConnection conn) const;
    HSteamNetConnection conn_by_netid(u64 netid) const;

    // False, with nothing sent, when this peer already received its join bundle.
    bool sync_join_all(u64 netid, lua_State* L);

    // Allows re-sync on reconnect without removing the peer from the registry.
    void clear_ready(u64 netid);

    void reset();

    struct PeerInfo
    {
        u64                 netid;
        HSteamNetConnection conn;
        xr_string           nickname;
    };
    const xr_vector<PeerInfo>& peers() const { return m_peers; }

    bool is_ready(u64 netid) const;

    // Live = past the load screen with the gear restore settled. A level
    // transition or save load waits for live, not ready: before it the peer's
    // actor is not yet the one its autosave would have to carry.
    void mark_live(u64 netid);
    bool is_live(u64 netid) const;

private:
    xr_vector<PeerInfo>  m_peers;
    xr_vector<u64>       m_ready_peers;
    xr_vector<u64>       m_live_peers;
};

// nullptr for an unknown sender or one with no PeerDb record; out_netid is 0
// only in the unknown-sender case.
PeerPlayerData* xrr_peer_data_for_conn(XrrNetManager* mgr, HSteamNetConnection conn,
                                       u64* out_netid = nullptr);

// Host-only; nullptr elsewhere.
PeerPlayerData* xrr_peer_data_for_proxy(u32 proxy_id);
