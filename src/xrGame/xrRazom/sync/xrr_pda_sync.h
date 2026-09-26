#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrWriter;
struct JoinBulkChunker;
struct XrrNewsPart;

// PDA marker / map-spot sync (host ↔ peers).
namespace XrrPdaSync
{
    void on_session_start(bool as_host);
    void on_session_end();

    // Host world replaced mid-session: drops spot bookkeeping keyed by the old world's ids.
    void on_world_reload();

    void update();

    // Run before CMapManager sees the spot; no-ops under in_remote_apply().
    void on_lua_spot_added       (u16 id, pcstr spot_type, pcstr hint, bool serializable);
    void on_lua_spot_removed     (u16 id, pcstr spot_type);

    struct RemoteApplyScope
    {
        RemoteApplyScope();
        ~RemoteApplyScope();
        RemoteApplyScope(const RemoteApplyScope&)            = delete;
        RemoteApplyScope& operator=(const RemoteApplyScope&) = delete;
    };
    bool in_remote_apply();

    // Sterrain spots (circle_*, primary_object, fast_travel): their alife slot ids
    // match on both sides, so the peer applies the host's id directly.

    bool is_sterrain_spot(pcstr spot_type);

    void recv_delta_sterrain_add   (u32 srv_id, pcstr spot_type, pcstr hint);
    void recv_delta_sterrain_remove(u32 srv_id, pcstr spot_type);

    void recv_join_sterrain        (pcstr spot_type, u32 srv_id, pcstr hint);

    void append_sterrain_to_join_bulk(JoinBulkChunker& c);

    // Role markers (story-NPC location spots): the peer defers the apply until the
    // mirror is online, giving up after 30 s.

    bool is_role_spot(pcstr spot_type);
    void recv_delta_role_add   (u32 srv_id, pcstr spot_type);
    void recv_delta_role_remove(u32 srv_id, pcstr spot_type);
    void recv_join_role_marker (pcstr spot_type, u32 srv_id);
    void append_role_to_join_bulk(JoinBulkChunker& c);

    // Always false on the host.
    bool role_spot_on_srv(u32 srv_id);

    // Removes a dead mirror's role markers; a no-op on the host.
    void on_entity_died(u16 local_id);

    // Stash spots (treasure / tent / sleepbag), shadow-anchored.

    bool is_stash_spot(pcstr spot_type);

    void recv_delta_stash_add   (u32 host_id, pcstr spot, pcstr section,
                                 float x, float y, float z, u32 lvid, u16 gvid,
                                 pcstr hint);
    void recv_delta_stash_remove(u32 host_id, pcstr spot, pcstr item_section);

    void recv_join_stash_spot   (u32 host_id, pcstr spot, pcstr section,
                                 float x, float y, float z, u32 lvid, u16 gvid,
                                 pcstr hint);

    void emit_stash_join_bulk(HSteamNetConnection conn, u64 netid);

    // Peer: drops anchors whose alife slot was released; the next join bulk re-resolves them.
    void invalidate_stale_stash_anchors();

    bool is_stash_anchor(u16 id);

    // Outbound sends

    void send_sterrain_add   (u32 server_id, pcstr spot_type,
                              const xr_vector<XrrNewsPart>& hint_parts);
    void send_sterrain_remove(u32 server_id, pcstr spot_type);
    void send_role_add       (u32 server_id, pcstr spot_type);
    void send_role_remove    (u32 server_id, pcstr spot_type);
    // The hint travels as parts so the peer rebuilds it in its own locale.
    void send_stash_add      (u32 server_id, pcstr spot_type, pcstr section,
                              float x, float y, float z, u32 lvid, u16 gvid,
                              const xr_vector<XrrNewsPart>& hint_parts);
    void send_stash_remove   (u32 server_id, pcstr spot_type, pcstr item_section = nullptr);
    void send_peer_stash_remove(u32 host_id, pcstr spot_type);
    void send_peer_stash_deploy(pcstr section, float x, float y, float z,
                                u32 lvid, u16 gvid, pcstr hint,
                                pcstr spot_type, pcstr item_section);
}
