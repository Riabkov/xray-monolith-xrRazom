#pragma once
#include <steam/steamnetworkingtypes.h>
#include "../core/xrr_roles.h"

struct XrrWriter;
struct JoinBulkChunker;
struct XrrNewsPart;

// PDA marker / map-spot sync (host ↔ peers).
namespace XrrPdaSync
{
    void on_session_start(bool as_host);
    // The peer's received spots, after on_world_end.
    void on_session_end();

    // Drops the host's spot bookkeeping, keyed by the ending world's ids.
    void on_world_end();
    // Host save load: the log line only; on_world_end has run.
    void on_world_reload();

    void update(XrrPeer& peer);

    // Run before CMapManager sees the spot; no-ops inside a RemoteApplyScope.
    void on_lua_spot_added       (u16 id, pcstr spot_type, pcstr hint, bool serializable);
    void on_lua_spot_removed     (u16 id, pcstr spot_type);
    // Role markers carry no hint on the wire, so their edits are not sent.
    void on_lua_spot_hint_changed(u16 id, pcstr spot_type, pcstr hint);

    // Peer: applies a host hint edit to whatever spot carries it here.
    void recv_delta_spot_hint(u32 host_id, pcstr spot_type, pcstr hint);

    // A mod's own spot type joins a family's sync, beside the built-in lists. Object:
    // applied at the host's id, so only for objects the peer already holds when the add
    // arrives. Npc: deferred until the mirror is online. Stash: a box, anchored on the peer.
    enum class SpotFamily : u8 { Object, Npc, Stash };

    void register_spot_type(pcstr spot_type, SpotFamily family);
    bool spot_registered_as(pcstr spot_type, SpotFamily family);
    void registered_spot_types(SpotFamily family, xr_vector<shared_str>& out);

    struct RemoteApplyScope
    {
        RemoteApplyScope();
        ~RemoteApplyScope();
        RemoteApplyScope(const RemoteApplyScope&)            = delete;
        RemoteApplyScope& operator=(const RemoteApplyScope&) = delete;
    };

    // Sterrain spots (circle_*, primary_object, fast_travel): their alife slot ids
    // match on both sides, so the peer applies the host's id directly.

    bool is_sterrain_spot(pcstr spot_type);

    void recv_delta_sterrain_add   (XrrNetManager& net, u32 srv_id, pcstr spot_type, pcstr hint);
    void recv_delta_sterrain_remove(u32 srv_id, pcstr spot_type);

    void recv_join_sterrain        (XrrNetManager& net, pcstr spot_type, u32 srv_id, pcstr hint);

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
    void on_entity_died(u16 id);

    // Stash spots (treasure / tent / sleepbag), shadow-anchored.

    bool is_stash_spot(pcstr spot_type);
    bool is_bed_section(pcstr section);   // a deployed tent or sleeping bag

    // Peer: one stash spot from the join bulk or a live STASH_ADD.
    void recv_stash_add         (u32 host_id, pcstr spot, pcstr section, pcstr hint);
    // sender_netid: the peer that emptied the stash, credited with the find.
    void host_peer_emptied_stash(XrrHost& host, u32 host_id, pcstr spot, u64 sender_netid);
    void recv_delta_stash_remove(u32 host_id, pcstr spot, pcstr item_section);

    void emit_stash_join_bulk(HSteamNetConnection conn, u64 netid);

    // Peer: drops anchors whose alife slot was released; the next join bulk re-resolves them.
    void invalidate_stale_stash_anchors();

    bool is_stash_anchor(u16 id);

    // The object at `id` was released: no stash spot may wait for it, and the host
    // stops re-sending one that the engine dropped past the Lua seam.
    void forget_stash_object(u16 id);

    // Outbound sends

    void send_sterrain_add   (XrrHost& host, u32 server_id, pcstr spot_type,
                              const xr_vector<XrrNewsPart>& hint_parts);
    void send_sterrain_remove(XrrHost& host, u32 server_id, pcstr spot_type);
    void send_role_add       (XrrHost& host, u32 server_id, pcstr spot_type);
    void send_role_remove    (XrrHost& host, u32 server_id, pcstr spot_type);
    // The hint travels as parts so the peer rebuilds it in its own locale.
    void send_stash_add      (XrrHost& host, u32 server_id, pcstr spot_type, pcstr section,
                              float x, float y, float z, u32 lvid, u16 gvid,
                              const xr_vector<XrrNewsPart>& hint_parts);
    void send_stash_remove   (XrrHost& host, u32 server_id, pcstr spot_type,
                              pcstr item_section = nullptr);
    void send_spot_hint      (XrrHost& host, u32 server_id, pcstr spot_type,
                              const xr_vector<XrrNewsPart>& hint_parts);
    void send_peer_stash_remove(u32 host_id, pcstr spot_type);
    void send_peer_stash_deploy(pcstr section, float x, float y, float z,
                                u32 lvid, u16 gvid, pcstr hint,
                                pcstr spot_type, pcstr item_section);
}
