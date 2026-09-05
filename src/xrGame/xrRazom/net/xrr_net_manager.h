#pragma once
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
#include "../player/xrr_pending_restore.h"
#include "../player/xrr_player_dummy_registry.h"
#include "xrr_link.h"      // XrrLink — GNS sockets, poll thread, handoff queues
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

struct lua_State;
struct XrrItemSnapshot;  // sync/xrr_item_snapshot.h — queue_npc_inventory payload
struct XrrNewsPart;      // sync/xrr_news_i18n.h — GAME_NEWS locale-ref parts

// Facade exposed to Lua as XrrNet().
// Owns all networking subsystems. instance() creates it lazily and destroy()
// runs at process shutdown, so the object outlives any one session: pointers
// into it — get_player_manager() hands out &m_players — stay valid for the
// process. Their CONTENTS are cleared by end_session (m_players.reset()), so
// anything read through one is stale once that has run.
class XrrNetManager
{
public:
    static XrrNetManager* instance();
    static void           destroy();

    // Lua API — XrrNet()
    bool                is_host()            const { return m_is_host; }
    bool                is_session_active()  const { return m_is_host || m_link.is_peer_connected(); }
    bool                has_active_peers()   const { return m_link.is_peer_connected() || !m_players.peers().empty(); }
    // True once peer-side join sync landed (JOIN_PRE_COMPLETE); unconditionally
    // true for solo/host (no bulk to wait for) — only peers gate on the flag.
    // C++ subsystems (XrrPdaSync etc.) use it to defer work until the host's
    // snapshot is in place.
    bool                is_join_complete()   const noexcept;
    pcstr               get_nickname()       const;
    void                set_nickname(pcstr name);
    u64                 get_my_snetid()      const;
    XrrPlayerManager*   get_player_manager()       { return &m_players; }
    // The two link facts the rest of the tree asks for. The sockets themselves
    // stay inside XrrLink. is_connected_to_host() is peer-side by construction —
    // it is always false on the host, which never opens an outbound connection.
    bool                is_listening()        const { return m_link.is_listening(); }
    bool                is_connected_to_host() const { return m_link.is_peer_connected(); }
    // maybe_host_auto_start's own test — the connection term is what keeps a
    // peer that joined with xrr_host_session on from reading as a host.
    bool                host_session_intended() const
    { return xrr_setting(XRR_SET_HOST_SESSION) && !m_is_host && !m_link.is_peer_connected(); }
    // Install-time predicate: the socket opens off CActor::UpdateCL, so
    // is_listening() is false through on_game_start. Undefined at the menu.
    bool                will_host()           const
    { return is_listening() || host_session_intended(); }
    XrrPeerDb&          peer_db()                  { return m_peer_db; }
    const XrrPeerDb&    peer_db() const            { return m_peer_db; }
    bool                has_peer_data_lua(pcstr nickname) const;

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
    // flags) but preserve user-scoped state (LAN id, nickname). Idempotent: a
    // call with no session open and no parked lost connection returns at once.
    void end_session();

    // Defer end_session() to the next update() tick. See m_pending_session_reset.
    void request_session_reset() { m_pending_session_reset = true; }

    // ALIFE_ONLINE_BULK accumulator — join-time bulk send (host) +
    // inbound source netid (peer). See xrr_online_bulk.h.
    OnlineBulkAccumulator&       online_bulk()       { return m_online_bulk; }
    const OnlineBulkAccumulator& online_bulk() const { return m_online_bulk; }

    // Peer-side mirror registry. State, weapon/torch/detector helpers, and
    // per-tick drain queues live in mirror/xrr_mirror_registry.h. Engine bridges
    // (xrr_is_mirror_npc, xrr_friendly_fire, xrr_is_mirror_torch_item) call
    // through this accessor.
    MirrorRegistry&       mirrors()       { return m_mirrors; }
    const MirrorRegistry& mirrors() const { return m_mirrors; }

    void send_client_ready(pcstr visual, pcstr faction, float x, float y, float z, u32 lvid, u32 gvid);

    // Engine hook from CActor::net_Spawn (local actor only). Always re-arms the
    // host auto-start window; then sends CLIENT_READY if peer + no pending join,
    // or when stranded in fake_start — that case sends WITH a pending join, to
    // force a host redirect. Fires at level-load completion, before the first tick.
    void on_local_actor_net_spawned();
    // Peer-side inventory bundle waiting on a world to restore into.
    XrrPendingRestore&       pending_restore()       { return m_pending_restore; }
    const XrrPendingRestore& pending_restore() const { return m_pending_restore; }

    // Pending join target — survives Lua VM restart (set on SHOW_START/LOAD_LEVEL
    // receive). Consumed by xrr_override_actor_level() in Level_start.cpp
    // (net_start2 hook).
    XrrPendingJoin&       pending_join()       { return m_pending_join; }
    const XrrPendingJoin& pending_join() const { return m_pending_join; }

    // Called every game tick from xrEngine update — drains RPC queue, dispatches to Lua
    void update(lua_State* L);
    void tick();  // Lua-callable: resolves the live Lua VM itself, then update()

    // The live Lua state — for DLL-fired callbacks outside the RPC dispatch path
    // (host-local rename result). Resolved on every call, never cached: the
    // engine closes and re-creates the VM (CScriptStorage::reinit) on every new
    // game and load. Null before the first VM exists.
    lua_State* lua_state() const;

    // Unreliable fan-out to every ready peer: the per-tick position/pose streams
    // (artifact, corpse, heli, physics, player-sync). NOT the AI state stream —
    // that one is per-connection, via send_rpc_to_conn_unreliable.
    void send_rpc_all_unreliable(XrrMsgType type, const xr_vector<u8>& payload);

    // Player dummy NPC management. These two stay on the class because they
    // coordinate across subsystems around the registry write — mirror registry,
    // map markers, wounded set. The registry makes its add/remove private to
    // them, so dummies() cannot be used to bypass the coordination.
    void    register_player_dummy(u64 peer_netid, u32 host_id, u16 client_id);
    void    release_player_dummy(u64 peer_netid);

    // Peer-avatar id registry: dummy id sets, proxy spawn-weapon handoff and the
    // armour/community UI metadata. See player/xrr_player_dummy_registry.h.
    XrrPlayerDummyRegistry&       dummies()       { return m_dummies; }
    const XrrPlayerDummyRegistry& dummies() const { return m_dummies; }

    // Host-side: called from CALifeUpdateManager::change_level() before the engine
    // processes the level transition. Broadcasts LOAD_LEVEL to all peers and resets
    // per-level + broadcast state. Proxies need no deferred release — see the note
    // at the end of the body.
    void    on_host_level_change(u16 target_gvid, u32 target_lvid,
                                 const Fvector& target_pos,
                                 const Fvector& target_angles);

    void    set_host_directed_level_change(bool v) { m_host_directed_level_change = v; }
    bool    host_directed_level_change()     const { return m_host_directed_level_change; }

    // World is ready to be handed to the player: the join bulk completion sentinel
    // has landed (XrrWorldEntry) AND the mirror spawn/setup queues have drained
    // into live objects. The composite is here because only this class sees both.
    bool    world_sync_ready() const noexcept;

    // Hold shroud: while the load screen is held the live world behind it is
    // sealed off from the player (input locked, invulnerable, sound muted).
    // Driven by XrrWorldEntry's pending_world_sync, asserted every tick by
    // shroud_reconcile. Idempotent — also called from end_session, where update() may never run again.
    void    shroud_release(pcstr reason);

    // Host-side: true during the post-transition settle window (new level just
    // went live, entities still being placed) — defers CLIENT_READY handling
    // and the AI/physics broadcast so the host doesn't snapshot entities
    // mid-placement and race its own engine.
    bool    host_broadcast_settling() const noexcept;

    // Host-side join-phase notice for the Lua OnJoinNotice tip. Queued rather
    // than called directly because the raising paths (HELLO rejects) run where
    // Lua may be absent or the host may still be at the menu; drained from
    // update() once the level is live. A notice never outlives its session.
    void    queue_join_notice(pcstr nick, pcstr stage, pcstr arg);

    // Level-state teardown, phase 1: releases mirror attachments + clears
    // per-level sync caches + pending restore. Mirror/dummy ID maps are
    // deliberately KEPT — xrr_is_mirror_npc()/xrr_is_player_dummy() must stay
    // true until the CObjects die, or un-gated vanilla UpdateCL crashes; phase 2 drops them.
    void    reset_level_state();

    // Level-state teardown, phase 2: called via the xrr_on_level_objects_removed
    // bridge from CLevel::net_Stop, after remove_objects() destroyed all CObjects.
    void    on_level_objects_removed();

    // Low-level piece — prefer reset_level_state() unless only the per-level
    // sync caches are meant to go.
    void    clear_level_sync_state();

    // Per-frame snapshot of a connected peer's avatar: world position + facing
    // (XZ-normalized camera-yaw stand-in). Read by scheduler hooks (shedule_Scale:
    // pos; crow override: pos+fwd); fwd zero = degenerate (omnidirectional
    // fallback). hid = proxy's host id — a stable cache key; the vector index is not.
    struct PeerView { Fvector pos; Fvector fwd; bool scoped; u32 hid; };
    const xr_vector<PeerView>& sched_peer_views() const { return m_sched_peer_views; }

    // Returns true if any registered peer-proxy is farther than `radius` (metres)
    // from the local actor. Empty registry (single-player) returns false.
    // Used by the sleep proximity gate; safe to call from Lua.
    bool    any_peer_proxy_beyond(float radius) const;

    // The routing primitives every domain sender goes through — dozens of
    // callers each across the whole subsystem, not a short list worth naming.
    void    send_rpc_all(XrrMsgType type, const xr_vector<u8>& payload);
    void    send_rpc_to(u64 netid, XrrMsgType type, const xr_vector<u8>& payload);
    void    send_rpc_to_conn(HSteamNetConnection conn, XrrMsgType type, const xr_vector<u8>& payload);
    // Broadcast to every connected peer INCLUDING one still joining — send_rpc_all
    // filters on is_ready (reached only after the 15-60s world build), silently
    // dropping messages a mid-join peer must not miss. Only for handlers that
    // tolerate that (e.g. JOIN_WORLD_SEED); else use send_rpc_all. False if any send failed.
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
    //
    // include_joining lifts the host fan-out's is_ready filter. Only the info
    // portions use it: their bulk snapshot now goes out at LOAD_LEVEL rather
    // than at CLIENT_READY, so the filter's window is the peer's whole level
    // load, and the ordering it protects is instead guaranteed peer-side — the
    // group is held in arrival order until the actor exists, and a union give
    // reorders harmlessly against it (send_info_portion has the full argument).
    void    route_any_to_any(XrrMsgType type, const xr_vector<u8>& payload,
                             HSteamNetConnection originator = k_HSteamNetConnection_Invalid,
                             bool include_joining = false);

    // Sleep coordination — peer→host request (SLEEP_REQUEST), host→all begin
    // (SLEEP_BEGIN). Self-gating.
    void    rpc_sleep_request(u8 hours);
    void    rpc_sleep_begin(u8 hours);

    // Peer-delegated save/load.
    void    send_peer_quicksave_request();
    void    send_peer_load_last_save_request();
    void    broadcast_game_saved(pcstr save_name);
    bool    check_peer_save_load_cooldown();

    // Pending error — survives disconnect + Lua VM restart.
    void    set_pending_error(pcstr msg) { m_pending_error = msg ? msg : ""; }
    pcstr   pending_error() const        { return m_pending_error.c_str(); }
    void    clear_pending_error()        { m_pending_error.clear(); }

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

    bool                m_is_host{ false };

    // Set when peer receives LOAD_LEVEL from host. Cleared in change_level()
    // after the intercept is skipped. Prevents the peer from re-intercepting
    // the host-directed transition as a new level-changer request.
    bool                m_host_directed_level_change{ false };
    u32                 m_peer_save_load_cooldown_ms{ 0 };

    XrrPendingJoin      m_pending_join;
    XrrPendingRestore   m_pending_restore;

    bool                m_game_loaded{ false };
    // Enforces one update() per Device.dwFrame: every CActor-derived object's
    // UpdateCL (host actor + each peer avatar) calls xrr_tick.
    u32                 m_last_update_frame{ 0 };

    // See queue_join_notice.
    struct PendingJoinNotice
    {
        xr_string nick;
        xr_string stage;
        xr_string arg;
    };
    xr_vector<PendingJoinNotice> m_pending_join_notices;
    // Applied state of xrr_show_marks, not the authored value: the map spots are
    // added/removed on the edge, so set_draw_player_marks needs to know what is
    // currently drawn. The variable is the setting; this is the cache.
    bool                m_show_marks{ true };      // PDA "green_location" spot per peer
    xr_string           m_nickname;      // main-thread only (set_nickname reassigns)
    XrrPlayerManager    m_players;
    XrrPeerDb           m_peer_db;
    XrrRpcDispatcher    m_rpc;
    XrrAiBroadcast      m_ai_broadcast;
    XrrPhysBroadcast    m_phys_broadcast;
    XrrCorpseBroadcast  m_corpse_broadcast;

    u32                 m_pending_actor_shots{ 0 };  // local actor shells since last flush (ACTOR_SHOTS)

    // ALIFE_ONLINE_BULK accumulator. State + send-path methods live in
    // xrr_online_bulk.h; the manager just owns the instance.
    OnlineBulkAccumulator         m_online_bulk{ *this };

    // Peer-side mirror registry. No back-pointer — drain methods take any
    // parameters they need from the call site (e.g. inbound_source_netid).
    MirrorRegistry                m_mirrors;

public:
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
    // links) and drives the on-screen warning. Throttled by nethealth::try_consume_window.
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

    // Peer: SESSION_RESET handler defers end_session() to the next tick.
    // Tearing down inline would leave the rest of the current dispatch batch
    // running against half-torn state. Set and consumed on the main thread.
    bool               m_pending_session_reset{ false };

    // Host: had at least one peer last tick — drives the gained-first-peer edge.
    bool               m_had_peers{ false };

    // Error message that survives Lua VM restart (disconnect). Set when session
    // is lost mid-game; consumed by main_menu:Update() after menu reappears.
    xr_string          m_pending_error;

    // GNS sockets, the poll thread and its handoff queues — see XrrLink.
    // Declared LAST on purpose: every sibling is constructed before its ctor
    // starts the poll thread, and its dtor joins that thread before any sibling
    // is destroyed. Our own ctor body still runs after — keep it out of poll_loop.
    XrrLink            m_link;

    // Resolves each conn the link parked into a netid and runs the departure.
    void drain_pending_disconnects(lua_State* L);
    // Classifies what the link received: HELLO / HELLO_MODS_DIFF inline, the
    // rest onto the dispatcher's inbound queue.
    void pull_inbound_messages();

    // update()'s steps, in tick order. Private and single-caller by design —
    // they name the phases, they do not widen the surface. Each owns its own
    // role/liveness gate. game_live is passed, never recomputed: update()
    // decides it once and every gate in the tick must agree with that decision.
    bool service_session_lifecycle(lua_State* L);   // false = abandon this tick
    void maybe_host_auto_start(lua_State* L);
    void check_coop_boot_landing(lua_State* L);
    void replay_deferred_client_ready(lua_State* L);
    void replay_deferred_load_level(lua_State* L);
    void fire_pending_join_notices(lua_State* L);
    void drain_mirror_queues();
    void run_frame_polls(lua_State* L);
    void refresh_peer_view_caches(bool game_live);
    void run_host_broadcasts(bool game_live);
    void flush_host_npc_edges(bool game_live);
    void run_peer_physics(bool game_live);
    void tick_peer_world_entry(lua_State* L, bool game_live);
    void run_player_streams(bool game_live);

    // What every session entry does, whichever transport and whichever role
    // opened it. Called only once the link is up: a failed connect must arm
    // none of it, because no end_session will come to undo it.
    void enter_session(bool as_host, pcstr presence_status);

    // end_session()'s steps, in teardown order. The order is load-bearing across
    // them — the reports and the peer notify both read m_is_host, which
    // reset_session_flags() clears.
    void send_final_peer_reports(lua_State* L);
    void notify_and_close_peer_links(lua_State* L);
    void reset_session_flags();
    void reset_session_modules();
    void reset_owned_subsystems();

public:
    // Called from xrr_steam.cpp's cold-start +connect parse (before Lua / actor
    // binder is up). Drained on the main thread in update().
    void set_pending_join_steam64(u64 id) { m_link.set_pending_join_steam64(id); }

private:
    static XrrNetManager* s_instance;
};
