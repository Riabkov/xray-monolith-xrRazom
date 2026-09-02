#pragma once
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
#include "../player/xrr_pending_restore.h"
#include "../player/xrr_player_dummy_registry.h"
#include "xrr_net_sockets.h"
#include "xrr_net_rpc.h"
#include "xrr_pending_join.h"
#include "../ai/xrr_ai_broadcast.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../mirror/xrr_npc_inventory_queue.h"
#include "../sync/xrr_online_bulk.h"
#include "../sync/xrr_physics_sync.h"  // XrrPhysBroadcast (m_phys_broadcast)
#include "../sync/xrr_corpse_sync.h"   // XrrCorpseBroadcast (m_corpse_broadcast)
#include "xrr_transport.h"           // transport accessors + Steam interface types
#include "../core/xrr_settings.h"    // console-variable store behind the inline accessors below
#include <steam/isteamfriends.h>     // GameRichPresenceJoinRequested_t (Steam-mode only)
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

struct lua_State;
struct XrrItemSnapshot;  // sync/xrr_item_snapshot.h — ITEM_INTENT ADD payload
struct XrrNewsPart;      // sync/xrr_news_i18n.h — GAME_NEWS locale-ref parts

// Facade exposed to Lua as XrrNet().
// Owns all networking subsystems. Lifetime matches the engine session.
// XrrPlayerManager pointer returned by get_player_manager() is valid for
// the entire lifetime of this object — never store it past session end.
class XrrNetManager
{
public:
    static XrrNetManager* instance();
    static void           destroy();
    static void           init_gns();   // idempotent — safe to call at engine start

    // Lua API — XrrNet()
    bool                is_host()            const { return m_is_host; }
    bool                is_session_active()  const { return m_is_host || m_client.is_connected(); }
    bool                has_active_peers()   const { return m_client.is_connected() || !m_players.peers().empty(); }
    // True once peer-side join sync landed (JOIN_PRE_COMPLETE); unconditionally
    // true for solo/host (no bulk to wait for) — only peers gate on the flag.
    // C++ subsystems (XrrPdaSync etc.) use it to defer work until the host's
    // snapshot is in place.
    bool                is_join_complete()   const noexcept;
    pcstr               get_nickname()       const;
    void                set_nickname(pcstr name);
    u64                 get_my_snetid()      const;
    XrrPlayerManager*   get_player_manager()       { return &m_players; }
    XrrServer*          get_server()               { return &m_server; }
    XrrClient*          get_client()               { return &m_client; }
    XrrPeerDb&          peer_db()                  { return m_peer_db; }
    const XrrPeerDb&    peer_db() const            { return m_peer_db; }
    bool                has_peer_data_lua(pcstr nickname) const;

    static void         script_register(lua_State* L);
    static XrrNetManager* get() noexcept           { return s_instance; }

    void set_game_loaded(bool loaded);
    bool is_game_loaded() const { return m_game_loaded; }
    int  max_players()   const { return g_xrr_max_players; }
    // FF gates only whether player→player hits are relayed as authoritative
    // damage to the target peer (see CXrrPeerAvatar::Hit /
    // xrr_relay_npc_hit_to_peer). Avatars stay permanently invulnerable to local
    // damage either way, so a flip needs nothing re-applied — hence no cache.
    bool friendly_fire() const { return xrr_setting(XRR_SET_FRIENDLY_FIRE); }
    void set_draw_player_marks(bool marks, bool names);

    void start_host(u16 virtual_port = 0);
    void join_host(u64 host_steam64, u16 virtual_port = 0);
    void start_host_lan(u16 port = 27015);
    void join_host_lan(pcstr addr_port);
    void connect(pcstr input);

    // Picks Steam P2P vs LAN and starts hosting in one call (want_steam is
    // intent only — falls back to LAN if Steam isn't up), and fires
    // OnConnected(true) on the cached Lua state so the tip dialog still
    // appears. Returns 0=failed, 1=LAN, 2=Steam.
    int start_host_auto(u16 port, bool want_steam);

    // Graceful teardown: peer closes connection to host (GNS signals close
    // immediately vs TCP timeout), host closes its listen socket. Both destroy
    // the poll group and clear session-scoped state (mirrors, pending join,
    // flags) but preserve user-scoped state (LAN id, nickname). Idempotent.
    void end_session();

    // Defer end_session() to the next update() tick. See m_pending_session_reset.
    void request_session_reset() { m_pending_session_reset.store(true); }

    // Lua API — RPC outbound
    void send_peer_anim(pcstr motion, u8 flags, float duration, pcstr sound, pcstr item_section);
    void rpc_peer_anim(pcstr motion, float duration, pcstr sound);
    void rpc_peer_anim_item(pcstr motion, float duration, pcstr sound, pcstr item);
    void rpc_peer_anim_torso_item(pcstr motion, float duration, pcstr sound, pcstr item);
    void rpc_peer_anim_loop_item(pcstr motion, float duration, pcstr sound, pcstr item);
    void rpc_peer_anim_cancel();
    void rpc_interact(u16 obj_id, u8 type, bool state);
    void rpc_use_intent(pcstr verb, u16 obj_id, u8 state, pcstr args);
    void rpc_door_state(u16 obj_id, pcstr section);
    void rpc_radio_channel_state(u8 channel, u8 kind, pcstr name);
    void rpc_get_task(pcstr task, u32 giver_id, u16 stage, u32 target_id,
                      pcstr title, pcstr descr);
    void rpc_task_enemy_spot(pcstr task_id, bool show, u32 squad_srv_id);
    void rpc_forced_task_state(pcstr task_id, u8 state);
    void rpc_emission_psy(bool is_psy, bool active, u32 y, u32 mo, u32 d, u32 h, u32 mi, u32 s,
                          u32 delta, u32 ay, u32 amo, u32 ad, u32 ah, u32 ami, u32 as);
    void rpc_anomaly_zones_sync();
    void rpc_artifact_paths_sync();
    void rpc_custom_sound(pcstr name, const Fvector& pos, u16 se_id);
    void rpc_time_changed();
    void rpc_weather_changed(bool changed);
    // Single info-portion delta. originator = the connection the change came
    // from (Invalid = locally originated); host broadcasts to all peers except
    // originator, peer sends to host. Suppressed while
    // m_applying_remote_info_portion guards the receive handler's local apply.
    void rpc_info_portion(pcstr name,
                          HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
    void rpc_info_portion_disabled(pcstr name,
                                   HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
    // Filtered names (both info-portion RPCs) live in net/xrr_info_filter.h —
    // shared with the join bulk.
    // Single achievement delta; same fan-out as rpc_info_portion, guarded by
    // m_applying_remote_achievement during the receive handler's local apply.
    void rpc_achievement_earned(pcstr name,
                                HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
    // Single route-open delta (level-transition discovery); same fan-out as
    // rpc_info_portion. No reflexive guard needed — the Lua apply path calls
    // the saved original open_route, so it never re-enters the outbound
    // wrapper.
    void rpc_route_opened(pcstr map1, pcstr map2,
                          HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
    // Single encyclopedia-unlock delta (craft recipe/manual note or article);
    // same fan-out as rpc_info_portion. No reflexive guard needed — the Lua
    // apply path calls the saved original unlock_note/unlock_article, so it
    // never re-enters the outbound wrapper.
    void rpc_encyclopedia_unlocked(pcstr section,
                                   HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
    // "The Pulse" sky-thunderbolt strike (anomaly domain); same fan-out as
    // rpc_info_portion. Recipients replay it locally (level + proximity gated
    // in Lua), so there is no reflexive guard — a replayed pulse is not
    // re-announced.
    void rpc_pulse_anomaly(pcstr level, float x, float y, float z,
                           HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
    // Co-op ping/tag (PLAYER_TAG, see xrr_net_rpc.h).  Same fan-out as
    // PULSE_ANOMALY: on host broadcasts to all peers except originator, on peer
    // sends to host.  The payload is pre-built by xrr_tag_sync.cpp (place /
    // remove share one message; this just routes the bytes).
    void rpc_player_tag(const xr_vector<u8>& payload,
                        HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
    // Co-op text chat (PLAYER_CHAT, see xrr_net_rpc.h).  Same fan-out as
    // PLAYER_TAG; payload is pre-built by xrr_chat.cpp.
    void rpc_player_chat(const xr_vector<u8>& payload,
                         HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
    // Both addressed by the shared id; ITEM_INTENT ops DROP / TAKE_GROUND in
    // xrr_net_rpc.h. shared_id 0 is a retired key (the host's fuzzy arm is
    // deleted) — always pass the real id.
    void rpc_player_item_drop(const XrrItemSnapshot& snap, float x, float y, float z,
                              u32 lvid, u16 gvid, u32 shared_id);
    void rpc_player_item_pickup(pcstr section, float x, float y, float z,
                                u32 shared_id);
    void request_entity_despawn(u16 se_id);

    // ── Delta-inventory senders (ITEM_INTENT, peer → host) ───────────────────
    // No-op on host and outside an active session.  XrrItemSnapshot is the
    // ADD payload — same wire blob used by container / trader / NPC inventory.
    void rpc_inv_item_add   (u32 peer_item_id, const XrrItemSnapshot& snap,
                             u8 slot, u8 place);
    // reason: XrrInvRemoveReason — why the peer's copy went away. The host
    // destroys its avatar-held entity when that entity is still parented to the
    // avatar; the byte is telemetry + the settlement input.
    void rpc_inv_item_remove(u32 peer_item_id, u8 reason);
    // Mutation helpers — one per field (or per logical group).  Each builds a tiny
    // MUTATE payload with the matching mask bit(s) set.  Reload sends two of these
    // (weapon mag+type, then box count).
    void rpc_inv_item_mutate_condition     (u32 peer_item_id, float condition);
    void rpc_inv_item_mutate_count         (u32 peer_item_id, u16 count);
    // Magazine count + loaded ammo type travel together (a reload can change both).
    void rpc_inv_item_mutate_ammo          (u32 peer_item_id, u16 ammo_elapsed, u8 ammo_type);
    // Underbarrel GL packed byte (type<<6 | count) — fired alongside the ammo mutate
    // on a GL weapon reload (see xrr_on_weapon_reload).
    void rpc_inv_item_mutate_gl            (u32 peer_item_id, u8 gl_grenades);
    void rpc_inv_item_mutate_addon_state   (u32 peer_item_id, u8 addon_state);
    void rpc_inv_item_mutate_slot_place    (u32 peer_item_id, u8 slot, u8 place);
    void rpc_inv_item_mutate_remaining_uses(u32 peer_item_id, u8 remaining_uses);
    void rpc_inv_item_mutate_upgrades      (u32 peer_item_id,
                                            const xr_vector<xr_string>& upgrades);
    // Deferred per-item se_object blob resync (parts/…) after a discrete condition
    // write — INV_F_SE_DATA only. See xrr_tick_pending_parts_resync.
    void rpc_inv_item_mutate_se            (u32 peer_item_id, const xr_vector<u8>& se_blob);

    // ── Peer-to-peer item gift (ITEM_INTENT GIVE) ────────────────────────────
    // From the "Send To <Nickname>" RMB menu (XrrPlayers():SendGiveItem).
    // Destroys the item locally (alife-release emits ITEM_INTENT REMOVE to
    // keep host's PeerDb consistent); host routes directly, peer routes via host.
    void send_peer_give_item(u64 target_netid, u16 item_id);

    // Host-sourced SYNTHESIZED gift: delivers a fresh item (section+condition,
    // no source entity, item_id stays 0xFFFF) via the same ITEM_INTENT GIVE leg
    // — recipient takes the transfer-failed fallback path and spawns its own
    // copy, reporting back via ITEM_INTENT ADD. Empty nick = quiet grant.
    void send_gift_section_to_peer(u64 target_netid, pcstr section, float condition);

    // ── Player-to-player money transfer (MONEY_TRANSFER) ─────────────────────
    // Clamps to the local balance, deducts, then sends; returns what was
    // actually sent, 0 = nothing happened. A host caller verifies the target's
    // connection BEFORE deducting: its own sends have no refund leg.
    u32  send_money_transfer(u64 target_netid, u32 amount);

    // The gift no longer states its own ITEM_MOVE: broadcast_item_move (the
    // ownership seam) does the per-recipient dest-self rewrite itself (the
    // vanilla-MP ASPLAYER trick), so xrr_transfer_item inside the gift handler
    // is all it takes. It fires ahead of the gift relay on the same lane — order matters.

    // Reflexive-broadcast guard: the info-portion receive handler sets this
    // around its local give/disable_info_portion call so the engine hook fired
    // during the apply doesn't re-send back to the wire. Single-threaded
    // main-tick dispatch, so a plain bool suffices — see InfoPortionApplyScope.
    bool                m_applying_remote_info_portion{ false };

    // Reflexive-broadcast guard for ACHIEVEMENT_EARNED, same pattern as
    // m_applying_remote_info_portion — set by AchievementApplyScope
    // (xrr_achievement_sync.cpp) around the Lua apply.
    bool                m_applying_remote_achievement{ false };

    // Quest sync RPCs
    void rpc_quest_list_request(u32 npc_host_id);
    void rpc_quest_list_response(HSteamNetConnection conn, u32 npc_host_id,
                                 const char* blob, size_t blob_len);
    void rpc_quest_accept(pcstr task_id, u32 npc_host_id, pcstr fetch_sec, u32 fetch_count);
    void rpc_quest_skip(u32 npc_host_id);
    void rpc_quest_reward(pcstr task_id, s32 money,
                          pcstr items_blob, pcstr gw_blob);

    // PDA statistics / rankings / NPC messages RPCs
    void rpc_stat_increment(u64 target_netid, pcstr key, u8 count, s16 rank_delta, s16 rep_delta);
    void rpc_stat_increment_all(pcstr key, u8 count, s16 rank_delta, s16 rep_delta);
    // PEER_PROGRESS — peer-authored rank/rep, host-persisted (see XrrMsgType).
    void rpc_peer_progress_report(s32 rank, s32 rep);                 // peer → host
    void rpc_peer_progress_restore(u64 peer_netid, s32 rank, s32 rep); // host → peer
    // PEER_STATS — peer-authored PDA game_statistics counts, host-persisted (opaque blob).
    void rpc_peer_stats_report(pcstr blob);                   // peer → host
    void rpc_peer_stats_restore(u64 peer_netid, pcstr blob);  // host → peer
    // PEER_CONDITION — peer-authored survival condition (satiety/thirst/sleep), host-
    // persisted (opaque blob).
    void rpc_peer_condition_report(pcstr blob);                  // peer → host
    void rpc_peer_condition_restore(u64 peer_netid, pcstr blob); // host → peer
    // PEER_VAR — small peer-authored key→value store, host-persisted (PeerDb
    // sidecar) and echoed back at proxy (re)spawn. Consumers own key + format.
    void rpc_peer_var_set(pcstr key, pcstr value);                    // peer → host
    void rpc_peer_var_push(u64 peer_netid, pcstr key, pcstr value);   // host → peer
    // PEER_DISGUISE — peer → host: the local actor's disguise community changed.
    // `community` is the bare faction to apply now (disguise faction while disguised,
    // true faction when reverting). Peer-only; no-op on the host (host disguise is
    // native) and when no session is active (vanilla/solo untouched).
    void rpc_peer_disguise_report(pcstr community, bool is_disguised);
    // PEER_FACTION_CHANGE — peer → host: the peer's TRUE (default) community changed
    // (vanilla set_actor_true_community). `community` is the bare new faction. Peer-only;
    // no-op on the host (its own change is native) and off a session (vanilla untouched).
    void rpc_peer_faction_change(pcstr community);
    // HOST_FACTION_SET — host → one peer (conn): command that peer to set its TRUE
    // faction locally (DRX cf-task redirect). Host-only; sent to the owning peer's conn.
    void rpc_host_faction_set(HSteamNetConnection conn, pcstr community);
    // PLAYER_NAME_CHANGE — mid-session host-validated rename (see xrr_rename_sync.h).
    void rpc_request_name_change(pcstr new_name);                                // peer → host (sub REQUEST)
    void rpc_broadcast_name_change(u64 netid, pcstr old_name, pcstr new_name);   // host → all  (sub NOTIFY)
    void rpc_send_name_change_reject(HSteamNetConnection conn, u8 reason,
                                     pcstr attempted);                           // host → one  (sub REJECT)
    // PEER_DISGUISE_INPUT — peer → host (v2): actor-owned suspicion inputs, reported
    // periodically while disguised. Peer-only; no-op on host / off session.
    void rpc_peer_disguise_input(u8 item_factor, u8 spike);
    // DISGUISE_EXPOSE — host → peer (v2): tell the owning peer its disguise was seen
    // through. Host-only.
    void rpc_disguise_expose(u64 peer_netid, u8 is_enem, s32 rep_hit, pcstr npc_community);
    // DISGUISE_SUSPICION — host → peer (v2): the host-computed suspicion meter (0..100)
    // for the peer's proxy, feeding the peer's vanilla disguise bar. Host-only.
    void rpc_disguise_suspicion(u64 peer_netid, u8 suspicion);
    // DISGUISE_MIRROR — host → peers (v2 cosmetic): apply player <player_netid>'s current
    // disguise community onto every OTHER client's local copy. Sent to all peers except
    // player_netid (a client never mirrors its own disguise). Host-only.
    void rpc_disguise_mirror(u64 player_netid, pcstr community);
    // Targeted DISGUISE_MIRROR — same payload, sent to ONE peer. Join seed: tells a
    // joining peer the current community of every already-present player (host +
    // other peers), which the broadcast variant only carries on change. Host-only.
    void rpc_disguise_mirror_to(u64 to_netid, u64 player_netid, pcstr community);
    // Broadcast the host's OWN disguise community to all peers (player_netid = host snetid).
    void rpc_broadcast_my_disguise(pcstr community);
    // DISGUISE_RESTORE — host → one peer: seed/arm the peer's disguise state at (re)spawn.
    // ALWAYS sent from spawn_peer_proxy (empty community = not disguised) — an empty
    // restore still ARMS the peer's disguise reporter. Host-only.
    void rpc_disguise_restore(u64 peer_netid, pcstr community);
    void rpc_ranking_request(u32 actor_rank);
    void rpc_ranking_response(HSteamNetConnection conn, const char* blob, size_t blob_len);
    void rpc_pda_info(const char* blob, size_t blob_len);
    void rpc_pda_stash_reveal(u32 box_id, pcstr spot_type, pcstr hint);
    void rpc_rf_bind(const char* blob, size_t blob_len);
    // MUTANT_LOOT — host-authoritative mutant-corpse loot (see xrr_net_rpc.h).
    bool rpc_mutant_loot_request(u16 local_corpse_id);            // peer → host; false = no host mapping (crow/local corpse → vanilla path)
    void rpc_mutant_loot_close(u16 local_corpse_id, bool more_loot); // peer → host; remaining table via Lua xrr_get_mutant_close_table()
    void rpc_mutant_looted_edge(u16 host_corpse_id, bool looted); // host → all peers

    // ALIFE_ONLINE_BULK accumulator — join-time bulk send (host) +
    // inbound source netid (peer). See xrr_online_bulk.h.
    OnlineBulkAccumulator&       online_bulk()       { return m_online_bulk; }
    const OnlineBulkAccumulator& online_bulk() const { return m_online_bulk; }

    // A-Life entity mirroring — runtime delta
    void rpc_alife_entity_online(u32 host_id, pcstr section,
                                 float x, float y, float z, float yaw, u16 gvid, u32 lvid, u8 alive,
                                 pcstr weapon_section, u8 active_slot,
                                 pcstr visual_name, pcstr character_name,
                                 u8 body_state, u8 mental_state, u8 movement_type,
                                 u8 flags, u8 planner_state, u8 invulnerable = 0,
                                 u64 owner_netid = 0, pcstr community = "");
    void rpc_entity_released(u32 host_id);
    // Host → all peers (UNGATED — reaches a peer still mid-rejoin): an a-life
    // entity went OFFLINE on host. Peer drops its mirror (or cancels a queued
    // join-snapshot spawn). Unlike rpc_entity_released, the host KEEPS the entity so
    // a re-online re-mirrors. See xrr_on_alife_npc_offline + XrrMsgType::ENTITY_OFFLINE.
    void rpc_entity_offline(u32 host_id);
    // Host → all peers: NPC died — peer plays death animation + ragdoll on mirror.
    // Distinct from ENTITY_RELEASED, which silently despawns (used for player-proxy
    // disconnects). NPC death must visually ragdoll, so peer calls CEntityAlive::Die
    // on the mirror instead of releasing the server entity.
    void rpc_npc_died(u32 host_id);
    void rpc_peer_npc_killed(u16 npc_id);   // peer→host; shared id space, no resolve
    void send_npc_weapon_change(u32 host_id, pcstr section, u8 slot);
    // Send grenade throw event to all peers (host → all peers).
    // grenade_id is the host-side flying CGrenade entity id, adopted verbatim by
    // each peer's mirror spawn.
    void send_grenade_throw(u32 thrower_id, u32 grenade_id, pcstr section,
                            Fvector origin, Fvector vel);
    // Send player grenade throw event. Sender is the local actor; receiver
    // resolves the player dummy via sender_netid (same scheme as PLAYER_STATE) —
    // except the thrower, which has no avatar of itself to resolve. grenade_id
    // is the host's flying-missile id; peer→host it's vestigial (host rewrites before relay).
    void send_player_grenade_throw(pcstr section, u32 grenade_id,
                                   Fvector origin, Fvector vel);

    // Peer-side mirror registry. State, weapon/torch/detector helpers, and
    // per-tick drain queues live in mirror/xrr_mirror_registry.h. Engine bridges
    // (xrr_is_mirror_npc, xrr_friendly_fire, xrr_is_mirror_torch_item) call
    // through this accessor.
    MirrorRegistry&       mirrors()       { return m_mirrors; }
    const MirrorRegistry& mirrors() const { return m_mirrors; }

    // kind (XrrLoadKind) says what this LOAD_LEVEL is for: transition, save-load
    // gear bundle, or its DETACH notice. pd is non-const — re-keyed onto fresh
    // ids as written; two senders pass pd=nullptr yet still need health kept
    // separate (else level change heals to full). with_seed: true only on a fresh world build.
    void send_load_level(u64 peer_netid, pcstr level_name, u32 lvid, u32 gvid,
                         float x, float y, float z, pcstr faction,
                         bool with_seed,
                         PeerPlayerData* pd = nullptr,
                         u8 kind = XRR_LOAD_TRANSITION,
                         float health = 1.f);
    // game_mode_flags: bit 0 = story_mode, bit 1 = warfare
    // eco_tier: host's Progression-difficulty (economy) tier, 1 = easiest
    void send_show_start(u64 peer_netid, pcstr level_name, u32 lvid, u32 gvid,
                         float x, float y, float z, u8 game_mode_flags, u8 eco_tier);
    void send_client_ready(pcstr visual, pcstr faction, float x, float y, float z, u32 lvid, u32 gvid);

    // Engine hook from CActor::net_Spawn (local actor only): sends CLIENT_READY
    // if peer + no pending join, no-op otherwise. Fires at level-load completion
    // so the host's bulk has the full RTT window to arrive before the actor's
    // first update tick runs.
    void on_local_actor_net_spawned();
    XrrPendingRestore&       pending_restore()       { return m_pending_restore; }
    const XrrPendingRestore& pending_restore() const { return m_pending_restore; }
    void set_pending_restore(xr_vector<PeerInventoryItem>&& inv, u32 money,
                             u8 slot = 0, bool authoritative = false)
                             { m_pending_restore.set(std::move(inv), money, slot, authoritative); }
    void set_pending_quickslots(const xr_string slots[4])
                             { m_pending_restore.set_quickslots(slots); }
    void clear_pending_restore() { m_pending_restore.clear(); }

    // Pending join target — survives Lua VM restart (set on SHOW_START/LOAD_LEVEL receive).
    // Consumed by xrr_override_actor_level() in Level_start.cpp (net_start2 hook).
    // health defaults to full: SHOW_START is a brand-new character with no
    // PeerDb record to carry one. LOAD_LEVEL passes the host's stored value.
    void   set_pending_join(pcstr level, u32 lvid, u32 gvid, float x, float y, float z,
                            float health = 1.f)
                            { m_pending_join.set(level, lvid, gvid, x, y, z, health); }
    void   clear_pending_join()    { m_pending_join.clear(); }
    bool   has_pending_join() const { return m_pending_join.has(); }
    pcstr  pending_join_level() const { return m_pending_join.level.c_str(); }
    u32    pending_join_gvid() const { return m_pending_join.gvid(); }
    u32    pending_join_lvid() const { return m_pending_join.lvid(); }
    float  pending_join_x()    const { return m_pending_join.x(); }
    float  pending_join_y()    const { return m_pending_join.y(); }
    float  pending_join_z()    const { return m_pending_join.z(); }
    float  pending_join_health() const { return m_pending_join.health(); }

    // Peer joined into a death: host's stored health was 0 (handle_player_died's
    // mark). Actor is NOT spawned dead (xrr_override_actor_level spawns at the
    // floor, killed once the world is live) — latched here because
    // clear_pending_join() runs before the kill seam.
    void   set_join_died(bool v)  { m_join_died = v; }
    bool   join_died() const      { return m_join_died; }
    pcstr  pending_join_faction() const { return m_pending_faction.c_str(); }
    void   set_pending_faction(pcstr f) { m_pending_faction = f ? f : ""; }
    void   clear_pending_faction()      { m_pending_faction.clear(); }

    // Host's Progression-difficulty (economy) tier, delivered on SHOW_START so the
    // peer faction/loadout dialog shows the host session's point budget and item
    // availability. 1 = easiest (also the pre-SHOW_START default). Lua: XrrNet():HostEcoTier().
    u8     host_eco_tier() const     { return m_host_eco_tier; }
    void   set_host_eco_tier(u8 t)   { m_host_eco_tier = t ? t : u8(1); }

    // Called every game tick from xrEngine update — drains RPC queue, dispatches to Lua
    void update(lua_State* L);
    void tick();  // Lua-callable: uses m_L cached from last update() call

    // Cached Lua state from update() — for DLL-fired callbacks outside the RPC
    // dispatch path (host-local rename result). Null until the first update tick.
    lua_State* lua_state() const { return m_L; }

    // Layer 3: replicate NPC play_cycle / add_animation to peer mirrors.
    void send_npc_script_anim(u32 host_id, LPCSTR anim, u8 flags);
    void send_npc_script_anim_clear(u32 host_id);
    // Prop attach/detach: reuses ALIFE_NPC_SCRIPT_ANIM wire with sentinel flags
    // 0xFE (attach) / 0xFD (detach); `section` is the prop's ltx section.
    void send_npc_prop_attach(u32 host_id, LPCSTR section, bool attached);

    // Called by XrrAiBroadcast to fan out the state-stream packet unreliably.
    void send_rpc_all_unreliable(XrrMsgType type, const xr_vector<u8>& payload);

    // Player dummy NPC management — thin wrappers around XrrPlayerDummyRegistry
    // with cross-subsystem coordination (mirror, player manager, map markers).
    void    register_player_dummy(u64 peer_netid, u32 host_id, u16 client_id);
    void    release_player_dummy(u64 peer_netid);
    bool    is_player_dummy(u32 host_id)           const { return m_dummies.is_dummy(host_id); }
    bool    is_player_dummy_local(u16 local_id)    const { return m_dummies.is_dummy_local(local_id); }
    u16     player_dummy_client_id(u64 peer_netid) const { return m_dummies.client_id(peer_netid); }
    u32     player_dummy_host_id(u64 peer_netid)   const { return m_dummies.host_id(peer_netid); }
    // Reverse of the above (avatar entity id → owning peer). 0 when unknown.
    u64     player_dummy_netid(u32 host_id)        const { return m_dummies.peer_netid(host_id); }
    void    register_proxy_spawn_weapon(u16 proxy_id, u8 slot, pcstr section)
            { m_dummies.register_proxy_weapon(proxy_id, slot, section); }
    bool    consume_proxy_spawn_weapon(u16 proxy_id, u8& out_slot, xr_string& out_section)
            { return m_dummies.consume_proxy_weapon(proxy_id, out_slot, out_section); }

    // Join-time bulk: walks Level().Objects, sends ALIFE_ONLINE_BULK + per-stalker
    // CONTAINER_SNAPSHOT kind=Npc (full list) to a single peer. Replaces Lua
    // emit_online_entities_to_peer and send_inventories_to_peer. Called from
    // Lua OnClientReady.
    void    emit_join_sync_to(u64 peer_netid);

    // Spawn / release the peer's host-side avatar (proxy stalker). Replaces the
    // alife_create + RegisterPlayerDummy + RegisterProxySpawnWeapon + SendPlayerSyncFull
    // sequence formerly in Lua OnClientReady, and the alife_release + SendEntityReleased
    // + ReleasePlayerDummy sequence in OnPlayerDisconnected.
    void    spawn_peer_proxy(u64 peer_netid, pcstr nickname, pcstr visual,
                             pcstr faction, pcstr weapon_section, u8 active_slot,
                             float x, float y, float z, u32 lvid, u32 gvid);
    void    release_peer_proxy(u64 peer_netid);

    // The host actor's PEER-FACING id: the engine hard-assigns real id 0 to the
    // actor locally on every machine, so Actor()->ID() on the wire is ambiguous.
    // Host mints a stand-in instead (bounded generator reservation) — dropped,
    // never freed: freeing across a rebuilt generator is unchecked-vfFreeID heap corruption.
    u16     host_actor_wire_id();
    void    drop_host_actor_wire_id(const char* reason);

    // The peer-side counterpart: WHICH registered avatar is the host's. Since
    // the host's id is minted (not fixed), agreement between the dummy
    // registry's owner_netid and the bulk header's inbound_source_netid is
    // what "this is the host's avatar" means. 0 = "not yet", never a real id.
    u32     host_avatar_host_id()                  const
            { const u64 h = m_online_bulk.inbound_source_netid();
              return h ? m_dummies.host_id(h) : 0; }

    // Host-side: snapshot every live proxy's reputation/rank/goodwill into PeerDb.
    // Called before the sidecar is serialized so a mid-session save is current.
    void    snapshot_all_proxy_relations();

    // Host-side: called from CALifeUpdateManager::change_level() before the engine
    // processes the level transition. Broadcasts LOAD_LEVEL to all peers, collects
    // stale proxy host IDs for post-transition release, resets broadcast state.
    void    on_host_level_change(u16 target_gvid, u32 target_lvid,
                                 const Fvector& target_pos,
                                 const Fvector& target_angles);

    // Host-side: called from Level_network_messages.cpp before M_LOAD_GAME /
    // M_RELOAD_GAME processing. Loads the target save's .xrr_peers sidecar,
    // sends LOAD_LEVEL (with inventory) to peers with data in the sidecar,
    // sends SESSION_RESET (reason=1) to peers without data, and resets state.
    void    on_host_save_load(pcstr save_name);

    // A save-load's LOAD_LEVEL fires from xrr_on_alife_load, not
    // on_host_save_load: the gear bundle mints its ids as written, from the
    // world being left, not the one being entered. Once tried as an engine
    // ChangeLevel and reverted (colliding ids caused a CTD) — depends on the peer's fresh_rejoin path too; the two are one mechanism, do not separate.
    struct PendingSaveLoadNotify
    {
        u64       netid;
        xr_string nick;
        xr_string level_name;
        xr_string faction;
        u32       lvid;
        u32       gvid;
        Fvector   pos;
    };
    void    flush_pending_save_load_notify();
    // True while this peer's gear bundle is queued to be re-minted from the
    // world currently being loaded. Its recorded ids describe the world we just
    // LEFT and are about to be discarded, so nothing should re-reserve them.
    bool    save_load_notify_pending(u64 netid) const;

    // PeerDb world seam — THE single (re)load point. Clears PeerDb, re-reads
    // the .xrr_peers sidecar (save loads only), re-binds live peer connections.
    // Called from CALifeUpdateManager::load (xrr_on_alife_load) on every world
    // creation, and from on_host_save_load. PeerDb lifetime == world lifetime.
    void    on_alife_load(pcstr game_name, bool loaded_from_save);

    // Disarms the level-transition "keep PeerDb live" latch (xrr_net_level_change.cpp)
    // without waiting for the next on_alife_load to consume it. Called from
    // on_host_save_load and end_session — see the flag's comment there.
    void    disarm_peerdb_keep_live_on_next_load();

    // Peer-side: send PEER_LEVEL_REQUEST to host when the peer enters a level
    // changer. Suppresses local transition — host will respond with LOAD_LEVEL.
    void    send_peer_level_request(u16 gvid, u32 lvid,
                                     const Fvector& pos, const Fvector& angles);

    // Host-side: handle incoming PEER_LEVEL_REQUEST by injecting M_CHANGE_LEVEL
    // into the engine pipeline (triggers on_host_level_change naturally).
    // Returns true when accepted; `requester` is the sender connection — a
    // refusal is reported back to it alone via PEER_SCREEN_MSG.
    bool    handle_peer_level_request(u16 gvid, u32 lvid,
                                      const Fvector& pos, const Fvector& angles,
                                      HSteamNetConnection requester);

    // Host-side readiness barrier: true when a connected peer has a character
    // but hasn't reported CLIENT_READY yet — blocks the host from starting a
    // transition or save load out from under it. Peers still on the faction
    // screen never block (their join resumes on its own). Yields the first such nickname.
    bool    any_peer_in_flight(xr_string& out_nick) const;

    // Host-side: consecutive level-mismatch redirects issued to one peer from
    // handle_client_ready, reset the moment a CLIENT_READY passes validation.
    // Bounds the redirect so a peer that cannot reach the host's level surfaces
    // as a log line instead of an invisible LOAD_LEVEL ping-pong.
    u8      client_ready_redirects(u64 netid) const;
    void    note_client_ready_redirect(u64 netid);
    void    clear_client_ready_redirects(u64 netid);

    // TRANSITION_PENDING accept-time notice: host fans to every peer except
    // `originator` (Invalid = locally accepted → all peers); a peer sends up to
    // the host, which relays and fades itself. Receivers run Lua
    // OnTransitionPending (fade + input lock).
    void    notify_transition_pending(HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

    void    set_host_directed_level_change(bool v) { m_host_directed_level_change = v; }
    bool    host_directed_level_change()     const { return m_host_directed_level_change; }

    // ── Level-transition load-screen hold (peer side) ─────────────────────────
    // m_pending_world_sync arms on a host-directed cross-level transition
    // (handle_load_level) and gates xrr_should_hold_load until the host's full
    // join bulk + mirror spawns land. Both flags reset on reset_level_state/end_session.
    void    set_pending_world_sync(bool v) noexcept { m_pending_world_sync = v; }
    bool    pending_world_sync()     const noexcept { return m_pending_world_sync; }
    void    mark_join_bulk_received()      noexcept { m_join_bulk_received = true; }
    // World is ready to be handed to the player: the join bulk completion sentinel
    // has landed AND the mirror spawn/setup queues have drained into live objects.
    bool    world_sync_ready() const noexcept
            { return m_join_bulk_received && !m_mirrors.has_pending_spawns(); }

    // Hold shroud: while the load screen is held the live world behind it is
    // sealed off from the player (input locked, invulnerable, sound muted).
    // Derived from m_pending_world_sync, asserted every tick by
    // shroud_reconcile. Idempotent — also called from end_session, where update() may never run again.
    void    shroud_release(pcstr reason);

    // Host-side: true during the post-transition settle window (new level just
    // went live, entities still being placed) — defers CLIENT_READY handling
    // and the AI/physics broadcast so the host doesn't snapshot entities
    // mid-placement and race its own engine.
    bool    host_broadcast_settling() const noexcept;
    // Stash a CLIENT_READY packet received during the settle window; replayed
    // from update() once host_broadcast_settling() clears.
    void    defer_client_ready(HSteamNetConnection conn, const xr_vector<u8>& raw)
            { m_deferred_client_ready.push_back(XrrRawMessage{ conn, raw }); }

    // Host-side join-phase notice for the Lua OnJoinNotice tip. Queued rather
    // than called directly because the raising paths (HELLO rejects) run where
    // Lua may be absent or the host may still be at the menu; drained from
    // update() once the level is live. A notice never outlives its session.
    void    queue_join_notice(pcstr nick, pcstr stage, pcstr arg);

    // Peer-side: set when same-level reload requires disconnect + fresh start.
    // Checked by main_menu:Update after engine restart; triggers StartGame.
    void    set_pending_auto_rejoin(bool v)  { m_pending_auto_rejoin = v; }
    bool    consume_pending_auto_rejoin()
            {
                bool v = m_pending_auto_rejoin;
                m_pending_auto_rejoin = false;
                // The menu calls StartGame the moment this returns true.
                if (v) { arm_boot_in_flight(); arm_coop_boot_latch(); }
                return v;
            }
    // Non-consuming peek: handle_load_level checks this before issuing its own
    // pre-game StartGame, so a fresh LOAD_LEVEL arriving at the menu while an
    // auto-rejoin is still queued doesn't queue a second "start server".
    bool    is_auto_rejoin_pending() const   { return m_pending_auto_rejoin; }

    // Peer: a fresh rejoin is between "we left the old world" and "the new one
    // is live". A save load sends TWO LOAD_LEVELs — a bare evict, then the gear
    // bundle once the host's world exists — and the second lands mid-boot,
    // after consume_pending_auto_rejoin cleared the guard that would otherwise stop a second handle_load_level boot.
    void    set_fresh_rejoin_in_flight(bool v) noexcept { m_fresh_rejoin_in_flight = v; }
    bool    fresh_rejoin_in_flight()     const noexcept { return m_fresh_rejoin_in_flight; }

    // Peer: a world build from the join flow, between "asked the engine for
    // it" and "new world live" — spans all 3 boot shapes (auto-rejoin,
    // pre-game StartGame, host-directed ChangeLevel), which neither
    // m_fresh_rejoin_in_flight (DETACH-only) nor m_pending_world_sync (reset per LOAD_LEVEL) covers.
    void    arm_boot_in_flight() noexcept { m_boot_in_flight = true; }
    bool    boot_in_flight() const noexcept { return m_boot_in_flight; }

    // A LOAD_LEVEL that arrived while boot_in_flight(); replayed from update()
    // once the world is live, where handle_load_level's in-game branches are
    // reachable. Arrival order is preserved.
    void    defer_load_level(HSteamNetConnection conn, const xr_vector<u8>& raw)
            { m_deferred_load_level.push_back(XrrRawMessage{ conn, raw }); }
    bool    has_deferred_load_level() const { return !m_deferred_load_level.empty(); }

    // One-shot: a co-op REJOIN boot was issued. Consumed at the first live
    // frame; if the session is gone by then and the actor is in fake_start, the
    // level override never ran. Deliberately NOT cleared by end_session — a
    // session dying mid-boot is the case this exists to catch.
    void    arm_coop_boot_latch() noexcept { m_coop_boot_latch = true; }

    // Peer-side: set in connect() when a new client connection handle is
    // established. Polled by main_menu:Update to raise the "Connecting..."
    // dialog uniformly for manual-IP and Steam-overlay joins.
    bool    consume_show_connecting()        { bool v = m_pending_show_connecting; m_pending_show_connecting = false; return v; }

    // Level-state teardown, phase 1: releases mirror attachments + clears
    // per-level sync caches + pending restore. Mirror/dummy ID maps are
    // deliberately KEPT — xrr_is_mirror_npc()/xrr_is_player_dummy() must stay
    // true until the engine destroys the CObjects, or un-gated vanilla UpdateCL crashes. Phase 2 drops the maps once objects are gone.
    void    reset_level_state();

    // Level-state teardown, phase 2: called via the xrr_on_level_objects_removed
    // bridge from CLevel::net_Stop, after remove_objects() destroyed all CObjects.
    void    on_level_objects_removed();

    // Low-level pieces — prefer reset_level_state() unless only a subset is needed.
    void    clear_level_sync_state();
    void    clear_player_dummy_maps() { m_dummies.clear(); }

    // Host → peer: relay a hit on a player-dummy proxy to the owning peer's actor.
    // Takes unpacked hit params so callers don't need to include Hit.h.
    // No-op if proxy_host_id is not a registered dummy.
    void    relay_npc_hit_to_peer(u32 attacker_host_id, u32 proxy_host_id,
                                  float power, Fvector dir,
                                  u16 bone_id, u8 hit_type, float impulse);
    u64     player_dummy_peer_netid(u32 host_id) const { return m_dummies.peer_netid(host_id); }
    const std::unordered_set<u32>& player_dummy_host_ids()   const { return m_dummies.host_ids(); }
    const std::unordered_set<u16>& player_dummy_client_ids() const { return m_dummies.client_ids(); }
    const std::unordered_map<u64, u16>& player_dummy_netid_to_client() const { return m_dummies.netid_to_client(); }
    void      set_player_dummy_armor(u64 netid, pcstr sec) { m_dummies.set_armor(netid, sec); }
    xr_string player_dummy_armor(u64 netid)          const { return m_dummies.armor(netid); }
    void      set_player_dummy_community(u64 netid, pcstr bare) { m_dummies.set_community(netid, bare); }
    xr_string player_dummy_community(u64 netid)      const { return m_dummies.community(netid); }

    // Per-frame snapshot of a connected peer's avatar: world position + facing
    // (XZ-normalized camera-yaw stand-in). Read by scheduler hooks (shedule_Scale:
    // pos; crow override: pos+fwd); fwd zero = degenerate (omnidirectional
    // fallback). hid = proxy's host id — stable cache key (vector index is NOT, it follows unordered_set order).
    struct PeerView { Fvector pos; Fvector fwd; bool scoped; u32 hid; };
    const xr_vector<PeerView>& sched_peer_views() const { return m_sched_peer_views; }

    // Returns true if any registered peer-proxy is farther than `radius` (metres)
    // from the local actor. Empty registry (single-player) returns false.
    // Used by the sleep proximity gate; safe to call from Lua.
    bool    any_peer_proxy_beyond(float radius) const;

    // Generic send helpers — also used by grenade and player-sync send paths.
    void    send_rpc_all(XrrMsgType type, const xr_vector<u8>& payload);
    void    send_rpc_to(u64 netid, XrrMsgType type, const xr_vector<u8>& payload);
    void    send_rpc_to_conn(HSteamNetConnection conn, XrrMsgType type, const xr_vector<u8>& payload);
    // Broadcast to every connected peer INCLUDING one still joining — send_rpc_all
    // filters on is_ready (reached only after the 15-60s world build), silently
    // dropping messages a mid-join peer must not miss. Only for handlers that
    // tolerate arriving before the world exists (e.g. JOIN_WORLD_SEED); else use send_rpc_all. Returns false if any send failed.
    bool    send_rpc_all_incl_joining(XrrMsgType type, const xr_vector<u8>& payload);
    // Unreliable single-peer send — used by the per-peer AI bulk broadcast so each
    // peer receives only the NPC subset relevant to its view.
    void    send_rpc_to_conn_unreliable(HSteamNetConnection conn, XrrMsgType type, const xr_vector<u8>& payload);
    void    send_to_host_unreliable(XrrMsgType type, const xr_vector<u8>& payload);
    void    send_to_host_reliable(XrrMsgType type, const xr_vector<u8>& payload);
    void    relay_player_state_to_all_except(HSteamNetConnection exclude, const xr_vector<u8>& full_raw_packet);
    // Reliable broadcast to all peers except `exclude` (typically the originator).
    // Generalisation of relay_player_state_to_all_except used by host-fanout
    // RPCs that re-broadcast peer-originated deltas (e.g. PDA spot deltas).
    void    send_rpc_all_except(HSteamNetConnection exclude, XrrMsgType type, const xr_vector<u8>& payload);
    // Raw reliable relay of a full inbound packet (type byte included) to every
    // peer except `exclude`. Reliable twin of relay_player_state_to_all_except;
    // shared by the player-sync handlers and the INTERACT/DOOR_STATE dispatcher.
    void    relay_raw_reliable_except(HSteamNetConnection exclude, const xr_vector<u8>& full_raw_packet);
    // Reliable "up or fan out": host broadcasts to all peers, peer sends to host.
    // The canonical routing for symmetric any-originator events.
    void    send_up_or_fanout(XrrMsgType type, const xr_vector<u8>& payload);
    // Any↔any event routing: host re-broadcasts to every peer except the
    // originator (Invalid = locally originated → degenerates to all); peer
    // sends its only connection (the host).
    void    route_any_to_any(XrrMsgType type, const xr_vector<u8>& payload,
                             HSteamNetConnection originator = k_HSteamNetConnection_Invalid);

    // PDA notification broadcast — host → all peers. Caption/text travel as
    // string-table parts lists so peers rebuild them in their own locale
    // (sync/xrr_news_i18n.h).
    void    rpc_game_news(const xr_vector<XrrNewsPart>& caption_parts,
                          const xr_vector<XrrNewsPart>& text_parts,
                          pcstr texture,
                          u32 delay, u32 show_time, u8 type,
                          pcstr sound = "");

    // Host → one peer: generic screen message, composed peer-side from a kind and
    // an opaque argument (see PEER_SCREEN_MSG). kind 0 = warfare auto-capture
    // (arg = raw smart name), kind 1 = host refused a delegated save (arg unused),
    // kind 2 = host refused a transition request (arg = the still-loading nick).
    void    rpc_peer_screen_msg(u64 target_netid, u8 kind, pcstr arg);

    // Cosmetic sr_timer HUD mirror — host → all peers (see WORLD_HUD_TIMER).
    void    rpc_hud_timer(u8 action, pcstr timer_id, pcstr string_id,
                          u8 type, u32 value_ms);

    // Cosmetic effector mirror — host → all peers (see WORLD_EFFECTOR).
    void    rpc_world_effector(u8 kind, pcstr name, u16 id, u8 loop, float param);

    // Mines sync — peer→host plant forward (PEER_MINE_PLANT). Self-gating
    // (no-op on the host).
    void    rpc_peer_mine_plant(pcstr section, u8 mode, u8 delay,
                                float x, float y, float z, u32 lvid, u16 gvid);

    // Sleep coordination — peer→host request (SLEEP_REQUEST), host→all begin
    // (SLEEP_BEGIN). Self-gating.
    void    rpc_sleep_request(u8 hours);
    void    rpc_sleep_begin(u8 hours);

    // Peer → host: forward a peer action's time cost to the shared clock
    // (TIME_ADVANCE_REQUEST, reason = XrrTimeAdvanceReason). Self-gating.
    void    rpc_time_advance_request(u16 minutes, u8 reason);

    // Peer → host: faction/loadout selection from the new-game menu (PEER_CHARACTER_SELECT).
    // items carry only section + count; the host builds the authoritative PeerPlayerData.
    void    send_character_select(pcstr faction, u32 money,
                                  const xr_vector<PeerInventoryItem>& items);

    // Peer-delegated save/load.
    void    send_peer_quicksave_request();
    void    send_peer_load_last_save_request();
    void    broadcast_game_saved(pcstr save_name);
    bool    check_peer_save_load_cooldown();

    // Pending error — survives disconnect + Lua VM restart.
    void    set_pending_error(pcstr msg) { m_pending_error = msg ? msg : ""; }
    pcstr   pending_error() const        { return m_pending_error.c_str(); }
    void    clear_pending_error()        { m_pending_error.clear(); }

    // Lua toggle: suppress auto-broadcast from _give_news for the next call.
    void    set_news_broadcast(bool enabled) { m_news_broadcast = enabled; }
    bool    news_broadcast() const           { return m_news_broadcast; }

    // Host mid-game difficulty re-push: re-sends the JOIN_DIFFICULTY blob to
    // every ready peer. Lua-callable (XrrNet():ResyncDifficulty(), debounced
    // in xrr_patch_difficulty). No-op on peer / solo / no lua state.
    void    resync_difficulty();

    ~XrrNetManager(); // public: luabind_delete.h requires accessible dtor

private:
    XrrNetManager();

    // The recipient set every fan-out is built from: connected peers, optionally
    // minus one (originator) and optionally including those still joining.
    // Returns a capacity-retaining scratch buffer, main-thread-only; the
    // reference dies at the next call — send helpers must not hold it across a nested send.
    const xr_vector<HSteamNetConnection>& ready_conns(
        HSteamNetConnection exclude = k_HSteamNetConnection_Invalid,
        bool include_joining = false);

    // Per-tick assert/release of the hold shroud. See shroud_release.
    void    shroud_reconcile();

    lua_State*          m_L{ nullptr };      // cached from first update() call — used by tick()
    bool                m_is_host{ false };

    // Set when peer receives LOAD_LEVEL from host. Cleared in change_level()
    // after the intercept is skipped. Prevents the peer from re-intercepting
    // the host-directed transition as a new level-changer request.
    bool                m_host_directed_level_change{ false };
    // Dedup latch for the TRANSITION_PENDING fade notice. Set by
    // notify_transition_pending() at any accept-time seam (Lua ChangeLevel
    // wrap, ui_sr_teleport OnMsgOk, PEER_LEVEL_REQUEST backstop). Consumed in
    // on_host_level_change() so its own seam only fires when no earlier seam fired (silent engine changers).
    bool                m_transition_notice_sent{ false };
    // A host level change is injected and not yet live. Guards
    // handle_peer_level_request so only ONE changer request is acted on per
    // transition. A request that instead sat in the inbound queue THROUGH the
    // load is purged separately in set_game_loaded (else a stale request re-runs the transition — double load screen for everyone).
    bool                m_level_change_in_flight{ false };
    u32                 m_peer_save_load_cooldown_ms{ 0 };
    // Save-load LOAD_LEVELs waiting for the target world's generator to exist.
    // Filled by on_host_save_load, drained by flush_pending_save_load_notify at
    // the xrr_on_alife_load seam. Cleared before every early return in
    // on_host_save_load so a load reaching no seam can't replay a stale placement.
    xr_vector<PendingSaveLoadNotify> m_pending_save_load_notify;

    XrrPendingJoin      m_pending_join;
    bool                m_join_died{ false };
    XrrPendingRestore   m_pending_restore;
    xr_string           m_pending_faction;
    u8                  m_host_eco_tier{ 1 };

    bool                m_is_lan{ false };
    bool                m_game_loaded{ false };
    // Enforces one update() per Device.dwFrame: every CActor-derived object's
    // UpdateCL (host actor + each peer avatar) calls xrr_tick.
    u32                 m_last_update_frame{ 0 };
    bool                m_pending_auto_rejoin{ false };
    bool                m_pending_show_connecting{ false };

    // Peer-side level-transition load-screen hold. See set_pending_world_sync.
    bool                m_pending_world_sync{ false };
    // Hold shroud latch — the effects are applied. See shroud_release.
    bool                m_shroud_on{ false };
    // See set_fresh_rejoin_in_flight.
    bool                m_fresh_rejoin_in_flight{ false };
    // See arm_boot_in_flight.
    bool                m_boot_in_flight{ false };
    // See arm_coop_boot_latch. Survives end_session on purpose.
    bool                m_coop_boot_latch{ false };
    // LOAD_LEVELs held across a peer world build (see defer_load_level).
    // Cleared ONLY in end_session — explicitly NOT in reset_level_state(),
    // which runs as part of the very boot this queue has to outlive; clearing
    // it there would drop the message the replay exists to deliver.
    xr_vector<XrrRawMessage> m_deferred_load_level;
    bool                m_join_bulk_received{ false };

    // Once-per-world-entry decision latch: consumed the first ready frame in
    // update() regardless of hosting, so a failed auto-start doesn't retry
    // every tick. Re-armed only on a fresh net_Spawn, NOT end_session — a
    // mid-game disconnect must not re-host (would grab port 27015, blocking its own reconnect).
    bool                m_host_auto_attempted{ false };

    // Host-side post-transition broadcast settle. Set in on_host_level_change
    // (distinguishes a transition from an initial join); when the new level
    // goes live it arms m_broadcast_resume_at = now + TRANSITION_SETTLE_MS —
    // AI/physics broadcast and CLIENT_READY handling wait for that deadline.
    bool                m_host_post_transition{ false };
    u32                 m_broadcast_resume_at{ 0 };
    // CLIENT_READY packets received while host_broadcast_settling(); replayed in
    // update() once the settle window elapses.
    xr_vector<XrrRawMessage> m_deferred_client_ready;
    // See queue_join_notice.
    struct PendingJoinNotice
    {
        xr_string nick;
        xr_string stage;
        xr_string arg;
    };
    xr_vector<PendingJoinNotice> m_pending_join_notices;
    // See client_ready_redirects.
    std::unordered_map<u64, u8> m_client_ready_redirects;
    // Peer-side: flips true when JOIN_PRE_COMPLETE arrives. Read via
    // is_join_complete() (which short-circuits to true for solo / host).
    // Reset to false in end_session.
    bool                m_join_complete{ false };
public:
    void                mark_join_complete() noexcept { m_join_complete = true; }
private:
    // Applied state of xrr_show_marks, not the authored value: the map spots are
    // added/removed on the edge, so set_draw_player_marks needs to know what is
    // currently drawn. The variable is the setting; this is the cache.
    bool                m_show_marks{ true };      // PDA "green_location" spot per peer
    bool                m_news_broadcast{ true };  // Lua-toggled: auto-broadcast give_game_news
    u64                 m_lan_id{ 0 };   // random per-instance ID — unique per process, used as peer identity
    xr_string           m_nickname;      // main-thread only (set_nickname reassigns)
    // Fixed-buffer snapshot of m_nickname for the poll thread's HELLO send —
    // written under m_pending_disc_mutex in set_nickname, read under the same
    // mutex in poll_loop. The xr_string itself must never cross threads (UAF
    // window on reassignment).
    char                m_nickname_hello[64]{};
    XrrPlayerManager    m_players;
    XrrPeerDb           m_peer_db;
    XrrServer           m_server;
    XrrClient           m_client;
    XrrRpcDispatcher    m_rpc;
    XrrAiBroadcast      m_ai_broadcast;
    XrrPhysBroadcast    m_phys_broadcast;
    XrrCorpseBroadcast  m_corpse_broadcast;
    HSteamNetPollGroup  m_poll_group{ k_HSteamNetPollGroup_Invalid };

    u32                 m_pending_actor_shots{ 0 };  // local actor shells since last flush (ACTOR_SHOTS)

    // ALIFE_ONLINE_BULK accumulator. State + send-path methods live in
    // xrr_online_bulk.h; the manager just owns the instance.
    OnlineBulkAccumulator         m_online_bulk{ *this };

    // Peer-side mirror registry. No back-pointer — drain methods take any
    // parameters they need from the call site (e.g. inbound_source_netid).
    MirrorRegistry                m_mirrors;

public:
    bool has_pending_restore() const { return m_pending_restore.has_pending(); }

    // Physics object sync — host-side broadcast loop. Tracked objects are synced at
    // 10 Hz; peer impulses and explosion blasts register objects into the tracked set.
    XrrPhysBroadcast&       phys_broadcast()       { return m_phys_broadcast; }
    const XrrPhysBroadcast& phys_broadcast() const { return m_phys_broadcast; }

    // Corpse ragdoll sync — host-authoritative, awake-only per-element pose stream.
    XrrCorpseBroadcast&       corpse_broadcast()       { return m_corpse_broadcast; }
    const XrrCorpseBroadcast& corpse_broadcast() const { return m_corpse_broadcast; }

    XrrAiBroadcast&         ai_broadcast()         { return m_ai_broadcast; }

    // ── Actor (player) per-shell fire (ACTOR_SHOTS) ──────────────────────────
    // CWeaponMagazined::OnShot (xrr_on_weapon_shot) bumps this; flush_actor_shots
    // drains it once per tick as reliable ACTOR_SHOTS (peer→host→others, or
    // host→all). Both run on the game tick, so no synchronisation needed.
    void note_actor_shot() { ++m_pending_actor_shots; }
    void flush_actor_shots();
private:
    // Rebuild m_sched_peer_views from the live peer-proxy registry. Called once per
    // frame from update() when hosting with peers (cleared at the call site
    // otherwise). Main-thread only — the scheduler that reads the cache and update()
    // that writes it both run on the main game thread, so no synchronisation needed.
    void refresh_sched_peer_views();

    // ~1 Hz local connection-health indicator (reuses vanilla max_ping_warn_*).
    // Gathers the connections this process owns (peer → host link; host → all peer
    // links) and drives the on-screen warning. Throttled by xrr::nethealth::due.
    void update_connection_health();

    xr_vector<PeerView>      m_sched_peer_views;
    XrrPlayerDummyRegistry   m_dummies;
    XrrNpcInventoryQueue     m_npc_inv_queue;
public:
    void queue_npc_inventory(u32 host_id, xr_vector<XrrItemSnapshot> items,
                             u32 money, xr_string cfg, bool stock)
    {
        m_npc_inv_queue.queue(host_id, std::move(items), money, std::move(cfg), stock);
    }
    // True while an inventory snapshot for this owner is still queued — the mirror
    // weapon arm waits on it before minting an avatar's bolt.
    bool npc_inventory_pending(u16 id) const { return m_npc_inv_queue.has_pending(id); }
    // The host-authoritative despawn edge invalidates anything still addressed to
    // this id — the ordering that makes the queue safe without a separate key.
    void drop_npc_inventory(u16 id) { m_npc_inv_queue.drop(id); }
private:

    // Pending main-thread Lua notifications (set from GNS callback thread).
    std::atomic<bool>  m_pending_client_connected{ false };
    std::atomic<bool>  m_pending_session_lost{ false };  // peer: host closed connection
    char               m_pending_close_reason[128]{};    // written before m_pending_session_lost store
    // Peer: the remote-closed conn handle, kept past assign_connection(Invalid)
    // so drain_lost_connection can pull the messages GNS delivered before the
    // close (the HELLO_MODS_DIFF report races the close event) and then free
    // the half-closed connection properly.
    std::atomic<u32>   m_pending_lost_conn{ k_HSteamNetConnection_Invalid };

    // Peer: SESSION_RESET handler defers end_session() to the next tick.
    // Tearing down inline would leave the rest of the current dispatch batch
    // running against half-torn state.
    std::atomic<bool>  m_pending_session_reset{ false };

    // Steam-overlay-triggered join (cold-start +connect or in-game "Join Game"
    // click). Set from cold-start parse OR from on_join_requested (Steam callback
    // thread). Drained on main thread in update() so the connect routes through
    // the normal connect()/join_host() path.
    std::atomic<u64>   m_pending_join_steam64{ 0 };

    // Guards the poll-thread → main-thread handoff queues below + m_nickname_hello.
    // The GNS callback stashes only raw conn handles; conn→netid resolution and
    // all GNS accept/poll-group calls happen on the main thread (drain_*).
    std::mutex         m_pending_disc_mutex;
    xr_vector<u32>     m_pending_disconnects;   // conn handles, resolved in drain_pending_disconnects
    xr_vector<u32>     m_pending_accepts;       // incoming conns awaiting AcceptConnection (host)
    bool               m_had_peers{ false };

    // Error message that survives Lua VM restart (disconnect). Set when session
    // is lost mid-game; consumed by main_menu:Update() after menu reappears.
    xr_string          m_pending_error;

    // Background poll thread — calls RunCallbacks() so GNS delivers state changes
    // even when no game level is running (e.g. peer at main menu).
    std::thread              m_gns_poll_thread;
    std::atomic<bool>        m_gns_poll_running{ false };
    std::atomic<u32>         m_pending_hello_conn{ k_HSteamNetConnection_Invalid };
    void                     poll_loop();

    void drain_pending_disconnects(lua_State* L);
    void drain_pending_accepts();
    void pull_inbound_messages();
    void drain_lost_connection();

    static void s_on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info);
    void        on_connection_changed(SteamNetConnectionStatusChangedCallback_t* info);

    // Steam overlay "Join Game" → fires on the Steam callback thread
    // (mt_SteamCallbackThread, device.cpp). Parses "+connect <id>" into
    // m_pending_join_steam64; main thread runs the connect. Registered only if SteamAPI_Init succeeded (xrr_steam_ready()).
    STEAM_CALLBACK_MANUAL(XrrNetManager, on_join_requested,
                          GameRichPresenceJoinRequested_t,
                          m_cb_join_requested);

public:
    // Called from xrr_steam.cpp's cold-start +connect parse (before Lua / actor
    // binder is up). Drained on the main thread in update().
    void set_pending_join_steam64(u64 id)
    {
        m_pending_join_steam64.store(id, std::memory_order_relaxed);
    }

private:
    static XrrNetManager* s_instance;
};

// ── Info-portion channel diagnostics ─────────────────────────────────────────
// Permanent, rate-limited tracing: a give/disable applied while the local talk
// window is open rebuilds the dialog question list and silently breaks
// in-flight option clicks (see esc_skip_angry, xrr_patch_quests.script). inbound = arrived from the wire; is_disable = disable delta (vs give).
void xrr_infoportion_diag_event(pcstr name, bool inbound, bool is_disable);

// Drop the condition-mutate rate cap xrr_on_item_condition_set applies on both
// sides (host ITEM_STATE, peer ITEM_INTENT). Called from end_session: item ids
// are session-scoped, so a recycled id must not inherit the old session's
// baseline (would suppress real sends) — the map would also grow unbounded otherwise.
void xrr_item_condition_cap_clear();
