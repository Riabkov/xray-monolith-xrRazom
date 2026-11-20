#pragma once
#include "../core/xrr_buf.h"
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct PeerPlayerData;
struct XrrHost;
struct XrrUp;
class XrrNetManager;

// LiveUnready: PEER_LIVE handled while the peer's CLIENT_READY is held or dropped.
enum class XrrPeerStage : u8 { Joining, Ready, LiveUnready, Live };

// Per-player routing state and the join-time sync (Lua: XrrPlayers()).
class XrrPlayerManager
{
public:
    void      add_peer    (u64 netid, HSteamNetConnection conn, pcstr nickname);
    void      remove_peer  (u64 netid);
    // Routing only; the PeerDb identity is re-keyed separately.
    void      rename_peer  (u64 netid, pcstr new_nickname);
    // Valid until the peer list next changes.
    const xr_string& peer_nickname(u64 netid) const;
    xr_string peer_nickname_by_conn(HSteamNetConnection conn) const;
    u64       netid_by_conn(HSteamNetConnection conn) const;
    HSteamNetConnection conn_by_netid(u64 netid) const;

    // False, with nothing sent, when this peer already received its join bundle.
    bool sync_join_all(u64 netid, lua_State* L);

    // Allows re-sync on reconnect without removing the peer from the registry.
    // Back to Joining; why names the cause in the phase line.
    void clear_ready(u64 netid, pcstr why);

    void reset();

    struct PeerInfo
    {
        u64                 netid;
        HSteamNetConnection conn;
        xr_string           nickname;
        // Once per connection, unlike the stage: survives transitions and
        // save loads, which also rebuild the host's Lua VM.
        bool                ever_ready{ false };
        // The transport already closed `conn`; the disconnect teardown still needs
        // the record, but nothing may be sent to it.
        bool                departing{ false };
        XrrPeerStage        stage{ XrrPeerStage::Joining };
        // world and the report discard cross clear_ready.
        bool                world{ false };
        bool                discarding{ false };
        u32                 discard_dropped{ 0 };
    };
    const xr_vector<PeerInfo>& peers() const { return m_peers; }
    void mark_departing(u64 netid);

    // True the first time only; false for an unknown netid.
    bool mark_ever_ready(u64 netid);
    bool was_ever_ready(u64 netid) const;

    bool is_ready(u64 netid) const;

    // World-subscribed = holds a row-built copy of the host's world, so world
    // deltas must reach it before CLIENT_READY. Survives clear_ready: a
    // cross-level transition keeps the peer's world.
    void subscribe_world(u64 netid);
    void clear_world(u64 netid);
    bool is_world_reachable(u64 netid) const;

    // Live = the peer sent PEER_LIVE: its world ticks and its gear restore has
    // settled. It may still be behind its load screen. A level
    // transition or save load waits for live, not ready: before it the peer's
    // actor is not yet the one its autosave would have to carry.
    void mark_live(u64 netid);
    bool is_live(u64 netid) const;

    // From a host save load's DETACH to the peer's CLIENT_READY for the loaded
    // world, what the peer reports belongs to the discarded timeline.
    void begin_report_discard(u64 netid);
    bool discards_reports(u64 netid) const;
    // Counts the drop; false when the peer is not discarding.
    bool drop_report(u64 netid);
    // False when the peer was not discarding; dropped = reports dropped meanwhile.
    bool end_report_discard(u64 netid, u32& dropped);

private:
    PeerInfo*       find(u64 netid);
    const PeerInfo* find(u64 netid) const;
    // The only writer of PeerInfo::stage.
    void enter(PeerInfo& info, XrrPeerStage next, pcstr why);

    xr_vector<PeerInfo>  m_peers;
};

// nullptr, with out_netid 0, for a sender whose reports a host save load discards;
// nullptr alone for a sender with no PeerDb record.
PeerPlayerData* xrr_peer_data_for(XrrHost& host, u64 sender, u64* out_netid = nullptr);

// A payload netid is only a claim: true when it names the sender's own.
bool xrr_sent_by(const XrrUp& up, u64 claimed, pcstr what);

// Host-only; nullptr elsewhere.
PeerPlayerData* xrr_peer_data_for_proxy(u32 proxy_id);

// Over the alive players: the local actor and every avatar. The inside test is
// the one Lua's zone:inside(pos) runs. Host-only; false elsewhere.
bool  xrr_players_any_inside(u16 zone_id);
bool  xrr_players_all_inside(u16 zone_id);
// Either side (the host is an avatar on a peer); flt_max with no level.
float xrr_players_nearest_dist_sq(const Fvector& pos);
