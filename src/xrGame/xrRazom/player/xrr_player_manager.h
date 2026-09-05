#pragma once
#include "../core/xrr_buf.h"
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct PeerPlayerData;
class XrrNetManager;

// Per-player state and targeted in-session sync.
// Exposed to Lua via the XrrPlayers() facade.
// Join-time bulk sync lives in xrr_join_sync.h — called via sync_join_all.
class XrrPlayerManager
{
public:
    // Lua API — targeted in-session sync
    void sync_task_with   (u64 netid, pcstr task, u32 giver_id, u16 stage);

    // Called by XrrNetManager on connect/disconnect
    void      add_peer     (u64 netid, HSteamNetConnection conn, pcstr nickname);
    void      remove_peer  (u64 netid);
    // Mid-session rename (PLAYER_NAME_CHANGE) — host-side routing update only;
    // XrrPeerDb::rename re-keys the identity separately.
    void      rename_peer  (u64 netid, pcstr new_nickname);
    xr_string peer_nickname(u64 netid) const;  // returns "" if not found
    xr_string peer_nickname_by_conn(HSteamNetConnection conn) const;
    u64       netid_by_conn(HSteamNetConnection conn) const;  // returns 0 if not found

    // Join-time sync — called from dispatch on CLIENT_READY.
    // Returns false and skips sync if this peer already received its join bundle.
    bool sync_join_all(u64 netid, lua_State* L);

    // Allows re-sync on reconnect without removing the peer from the registry.
    void clear_ready(u64 netid);

    // Full reset — called from end_session.
    void reset();

    struct PeerInfo
    {
        u64                 netid;
        HSteamNetConnection conn;
        xr_string           nickname;
        // The actor snapshot normally rides behind this peer's LOAD_LEVEL. The
        // save-load bundle is sent from the alife-load seam, where the host has
        // no actor to read pstor from, so it marks the group owed instead and
        // handle_client_ready pays it right before Phase A. Survives clear_ready
        // — a debt from one level entry is still owed at the next one's ready.
        bool                snapshot_owed{ false };
    };
    const xr_vector<PeerInfo>& peers() const { return m_peers; }

    void mark_snapshot_owed(u64 netid);
    bool take_snapshot_owed(u64 netid);

    bool is_ready(u64 netid) const;

private:
    xr_vector<PeerInfo>  m_peers;
    xr_vector<u64>       m_ready_peers;  // netids that already received join bundle
};

// Shared host-side scaffold of a peer-authored report handler: conn → netid →
// nickname → PeerPlayerData. Returns nullptr when the sender is unknown OR has
// no PeerDb record; out_netid (optional) is 0 only in the unknown-sender case,
// letting callers that also need the netid distinguish.
PeerPlayerData* xrr_peer_data_for_conn(XrrNetManager* mgr, HSteamNetConnection conn,
                                       u64* out_netid = nullptr);

// The same scaffold keyed by a proxy's host-side object id instead of a
// connection: proxy → netid → nickname → PeerPlayerData. Host-only; nullptr off
// host, for an unmapped proxy, or with no PeerDb record.
PeerPlayerData* xrr_peer_data_for_proxy(u32 proxy_id);
