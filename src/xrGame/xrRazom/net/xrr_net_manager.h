#pragma once
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_db.h"
#include "../player/xrr_pending_restore.h"
#include "../player/xrr_player_dummy_registry.h"
#include "xrr_link.h"
#include "xrr_net_rpc.h"
#include "xrr_pending_join.h"
#include "../ai/xrr_ai_broadcast.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../sync/xrr_online_bulk.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_corpse_sync.h"
#include "xrr_transport.h"
#include "../core/xrr_settings.h"
#include "../core/xrr_roles.h"

struct lua_State;
class CUIWindow;
class CUIMessageBoxEx;
struct XrrItemSnapshot;
struct XrrNewsPart;

// The local actor's world. Armed at its net_Spawn; Opened ahead of the next scheduler
// pass, which runs the binder's first update; Live behind that pass.
enum class XrrWorldLive : u8 { Down, Armed, Opened, Live };

// Facade exposed to Lua as XrrNet(). Lives for the whole process, so pointers
// into it stay valid; end_session clears what they point at.
class XrrNetManager
{
public:
    static XrrNetManager* instance();
    static void           destroy();

    bool                is_host()            const { return m_is_host; }
    bool                is_session_active()  const { return m_is_host || m_link.is_peer_connected(); }
    // Lua's XrrPeering: the host's creatures are in this world, from the join until
    // its objects go, past a lost link.
    bool                is_peering()         const;
    bool                has_active_peers()   const { return m_link.is_peer_connected() || !m_players.peers().empty(); }
    // Peer: true once JOIN_PRE_COMPLETE landed. Always true solo and on the host.
    bool                is_join_complete()   const noexcept;
    pcstr               get_nickname()       const;
    void                set_nickname(pcstr name);
    u64                 get_my_snetid()      const;
    XrrPlayerManager*   get_player_manager()       { return &m_players; }
    // is_connected_to_host() is always false on the host, which never connects out.
    bool                is_listening()        const { return m_link.is_listening(); }
    bool                is_connected_to_host() const { return m_link.is_peer_connected(); }
    // The connection term keeps a peer that joined with xrr_host_session on
    // from reading as a host.
    bool                host_session_intended() const
    { return xrr_setting(XRR_SET_HOST_SESSION) && !m_is_host && !m_link.is_peer_connected(); }
    // Install-time predicate: the socket opens off the level's frame tick, so
    // is_listening() is false through on_game_start. Undefined at the menu.
    bool                will_host()           const
    { return is_listening() || host_session_intended(); }
    XrrPeerDb&          peer_db()                  { return m_peer_db; }
    const XrrPeerDb&    peer_db() const            { return m_peer_db; }
    bool                has_peer_data_lua(pcstr nickname) const;

    static XrrNetManager* get() noexcept           { return s_instance; }

    // The world is live: the first scheduler pass since the local actor's net_Spawn has run.
    // Down from leave_live_world until the next spawn's pass.
    bool is_game_loaded() const { return m_world_live == XrrWorldLive::Live; }
    // Peer: this world's held actor state has replayed, so the rest of the group dispatches.
    bool actor_state_open() const { return m_world_live >= XrrWorldLive::Opened; }
    // Around the world's scheduler pass, on the thread that runs it.
    void on_world_pass_begin();
    void on_world_pass_end();
    // The one writer of Down: not live, and no later pass of this world goes live. Ends the
    // per-world streams. end_objects calls it at every teardown; a caller that has accepted
    // a teardown still queued calls it first, so the ticks before it see no live world.
    void leave_live_world(pcstr why);
    int  max_players()   const { return g_xrr_max_players; }
    // Gates only the relay of player→player hits; avatars stay locally
    // invulnerable either way, so a flip needs nothing re-applied.
    bool friendly_fire() const { return xrr_setting(XRR_SET_FRIENDLY_FIRE); }
    void set_draw_player_marks(bool marks);

    void start_host(u16 virtual_port = 0);
    // True = a session was entered. With a world loaded neither enters one: they start a
    // join trial (start_join_trial) and return false.
    bool join_host(u64 host_steam64, u16 virtual_port = 0);
    void start_host_lan(u16 port = 27015);
    bool join_host_lan(pcstr addr_port);
    // True = a join is under way: a session entered, or with a world loaded a join trial.
    bool connect(pcstr input);

    // Peer at the menu whose host has not answered yet (SHOW_START, or a returning peer's
    // pre-game LOAD_LEVEL). The menu's "Connecting..." box mirrors it; false with a level loaded.
    bool is_connecting() const;
    // The connecting box's Cancel: ends the session only while is_connecting() holds, so a
    // box left over from an answered join cannot end a session under a world that stays.
    void cancel_connect();
    void on_host_answered();

    // Fires OnConnected(true) once hosting. Falls back to LAN when Steam isn't up.
    // Returns 0 = failed (no session entered), 1 = LAN, 2 = Steam.
    int start_host_auto(u16 port, bool want_steam);

    // Idempotent. Keeps user-scoped state (LAN id, nickname).
    void end_session();

    // end_session() at the next update(): never tear down mid-dispatch batch.
    void request_session_reset() { m_pending_session_reset = true; }
    bool session_reset_pending() const { return m_pending_session_reset; }

    OnlineBulkAccumulator&       online_bulk()       { return m_online_bulk; }
    const OnlineBulkAccumulator& online_bulk() const { return m_online_bulk; }

    MirrorRegistry&       mirrors()       { return m_mirrors; }
    const MirrorRegistry& mirrors() const { return m_mirrors; }

    void send_client_ready(pcstr visual, pcstr faction, float x, float y, float z, u32 lvid, u32 gvid);

    // Once per live world, when the gear restore settled or the actor is dead;
    // the host's transition barrier waits on it. On the manager: it writes
    // m_live_sent, which has no public setter.
    void send_peer_live_if_settled();
    bool peer_live_sent() const { return m_live_sent; }
    // false = gated (no live world, or PEER_LIVE not sent yet), nothing sent.
    bool send_peer_goodwill(u8 community, u8 kind, s32 value);

    // Local actor only. From fake_start it sends CLIENT_READY despite a pending
    // join, to force a host redirect.
    void on_local_actor_net_spawned();
    XrrPendingRestore&       pending_restore()       { return m_pending_restore; }
    const XrrPendingRestore& pending_restore() const { return m_pending_restore; }

    XrrPendingJoin&       pending_join()       { return m_pending_join; }
    const XrrPendingJoin& pending_join() const { return m_pending_join; }

    // Once per frame: session service, then the world tick, live only when
    // level_frame (the call from CLevel::OnFrame).
    void update(lua_State* L, bool level_frame);
    void tick();  // Lua's Update(): the menu's update(), none with a ready level

    // Never cache it: the engine re-creates the VM on every new game and load.
    // Null before the first VM exists.
    lua_State* lua_state() const;
    // update()'s join-flow half, for the loading pump where update() never runs.
    void pump_join_flow(lua_State* L);
    // The peer await step's pull (pull_inbound_messages and m_rpc are private):
    // hands the queued WORLD_ROWS to their pure-C++ handler, then peeks the boot
    // message without consuming it. See XrrRpcDispatcher::take_boot_cut.
    bool poll_boot_message(XrrMsgType& type, xr_vector<u8>& payload);
    // Peer: a boot aborted for a newer LOAD_LEVEL hands that LOAD_LEVEL back to the
    // menu's join pump (m_rpc is private). See XrrRpcDispatcher::requeue_superseded_boot.
    void requeue_superseded_boot(xr_vector<XrrRawMessage>& front) { m_rpc.requeue_superseded_boot(front); }

    // Host: drops a peer through the ordinary disconnect path (m_link is private). False,
    // with nothing queued, for a connection already closed.
    bool close_peer_conn(HSteamNetConnection conn, pcstr reason) { return m_link.close_peer(conn, reason); }

    // Host: a peer's whole departure, from the disconnect drain or where the host itself sends
    // the peer away. Its link is left alone; its close later drains as unregistered.
    void unregister_peer(u64 netid, lua_State* L, pcstr why);
    // Host: unregisters every peer whose link the poll thread saw close.
    void drain_pending_disconnects(lua_State* L);

    // For the sends in xrr_send.h: the link to the host and the raw relay path.
    XrrLink& link() { return m_link; }

    // dummies() cannot add or remove: these two also keep the mirror registry,
    // map markers and wounded set in step.
    void    register_player_dummy(u64 peer_netid, u16 id);
    void    release_player_dummy(u64 peer_netid);

    XrrPlayerDummyRegistry&       dummies()       { return m_dummies; }
    const XrrPlayerDummyRegistry& dummies() const { return m_dummies; }

    // Host: from CALifeUpdateManager::change_level(), before the engine runs the transition.
    void    on_host_level_change(u16 target_gvid, u32 target_lvid,
                                 const Fvector& target_pos,
                                 const Fvector& target_angles);

    // Peer: the next change_level is the host's LOAD_LEVEL, not a changer request to intercept.
    void    set_host_directed_level_change(bool value) { m_host_directed_level_change = value; }
    bool    host_directed_level_change()     const { return m_host_directed_level_change; }

    // Open while a peer runs a dialog chain the host authored no answer for.
    // Outside it a peer's box-child write may be bind_item replaying a stale value.
    void    set_peer_chain_window(bool value) { m_peer_chain_window = value; }
    bool    peer_chain_window()     const { return m_peer_chain_window; }

    // Join bulk sentinel landed and the mirror spawn queues drained.
    bool    world_sync_ready() const noexcept;

    // Lifts the load-screen hold shroud (input lock, god RT, mute). Idempotent.
    void    shroud_release(pcstr reason);

    // Host: delivered to Lua OnJoinNotice once the level is live — the raising
    // paths (HELLO rejects) can run at the menu.
    void    queue_join_notice(pcstr nick, pcstr stage, pcstr arg);

    // Level teardown phase 1. The peer-world flag stays set until the CObjects die,
    // or un-gated vanilla UpdateCL crashes.
    void    end_level(pcstr level_reason);

    // end_level, then the world: a host's save load, a peer's LOAD_LEVEL, a session end.
    // A host's world outlives its level change.
    void    end_world(pcstr level_reason, pcstr world_reason);

    // Phase 2: end of CLevel::remove_objects(), after every CObject is destroyed.
    void    end_objects();

    // Start of CLevel::net_Stop, while the level stands.
    void    on_level_net_stop();

    // Only the per-level sync caches; prefer end_level().
    void    clear_level_sync_state(pcstr level_reason);

    // fwd = XZ-normalized facing, zero when degenerate (omnidirectional).
    // hid = the proxy's host id, a stable cache key; the vector index is not.
    struct PeerView { Fvector pos; Fvector fwd; bool scoped; u32 hid; };
    const xr_vector<PeerView>& sched_peer_views() const { return m_sched_peer_views; }

    // radius in metres.
    bool    any_peer_proxy_beyond(float radius) const;

    // Returns a main-thread scratch buffer the next call overwrites: never hold
    // it across a nested send.
    const xr_vector<HSteamNetConnection>& ready_conns(
        HSteamNetConnection exclude = k_HSteamNetConnection_Invalid,
        XrrReach reach = XrrReach::Ready);

    // Self-gating: the request is peer-only, the begin host-only.
    void    rpc_sleep_request(u8 hours);
    void    rpc_sleep_begin(u8 hours);

    // Peer-delegated save/load
    void    send_peer_quicksave_request();
    void    send_peer_load_last_save_request();
    void    broadcast_game_saved(pcstr save_name);
    // One stamp for every peer: a save or load is host-wide, and a refused one does not stamp.
    bool    check_peer_save_load_cooldown() const;
    void    stamp_peer_save_load_cooldown();

    // Survives disconnect and the Lua VM restart; the main menu consumes it.
    void    set_pending_error(pcstr msg) { m_pending_error = msg ? msg : ""; }
    pcstr   pending_error() const        { return m_pending_error.c_str(); }
    void    clear_pending_error()        { m_pending_error.clear(); }

    ~XrrNetManager(); // public: luabind_delete.h requires accessible dtor

    XrrPhysBroadcast&       phys_broadcast()       { return m_phys_broadcast; }
    const XrrPhysBroadcast& phys_broadcast() const { return m_phys_broadcast; }

    XrrCorpseBroadcast&       corpse_broadcast()       { return m_corpse_broadcast; }
    const XrrCorpseBroadcast& corpse_broadcast() const { return m_corpse_broadcast; }

    XrrAiBroadcast&         ai_broadcast()         { return m_ai_broadcast; }

    void note_actor_shot(const Fvector& fire_pos, const Fvector& fire_dir)
    {
        ++m_pending_actor_shots;
        m_actor_shot_pos = fire_pos;
        m_actor_shot_dir = fire_dir;
    }

    // Safe before Lua exists; update() drains it.
    void set_pending_join_steam64(u64 id) { m_link.set_pending_join_steam64(id); }

private:
    XrrNetManager();

    void    shroud_reconcile();

    // Consumes the shot count into an ACTOR_SHOTS payload; empty when nothing fired.
    xr_vector<u8> take_actor_shots();
    void refresh_sched_peer_views();

    bool connection_health_due();
    void update_host_connection_health();
    void update_peer_connection_health();

    void pull_inbound_messages();

    // update()'s steps, in tick order. Each role's list recomputes game_live once,
    // after its replay, and passes it on: a dispatch can leave the live world, and
    // every later gate in the tick must agree.
    bool service_session(lua_State* L);             // false = abandon this tick
    bool service_session_lifecycle(lua_State* L);
    void tick_world(lua_State* L, bool level_frame);
    void maybe_host_auto_start(lua_State* L);
    void check_coop_boot_landing(lua_State* L);
    void tick_host(XrrHost& host, lua_State* L, bool live);
    void tick_peer(XrrPeer& peer, lua_State* L, bool live);
    void replay_deferred_client_ready(lua_State* L);
    void replay_deferred_load_level(lua_State* L);
    void fire_pending_join_notices(lua_State* L);
    template <class Role> void drain_mirror_queues(Role& role);
    void run_host_frame_polls(XrrHost& host, lua_State* L);
    void run_peer_frame_polls(XrrPeer& peer, lua_State* L);
    // Dispatches the credits parked before this world's restore; m_rpc is private.
    void replay_parked_credits(lua_State* L);
    void refresh_host_peer_views(XrrHost& host, bool game_live);
    void run_host_broadcasts(XrrHost& host, bool game_live);
    void flush_host_npc_edges(XrrHost& host, bool game_live);
    void run_peer_physics(XrrPeer& peer, bool game_live);
    void tick_peer_world_entry(XrrPeer& peer, lua_State* L, bool game_live);
    void run_host_player_streams(XrrHost& host, bool game_live);
    void run_peer_player_streams(XrrPeer& peer, bool game_live);

    // Only once the link is up: a failed connect must arm none of it, since no
    // end_session will come to undo it.
    void enter_session(bool as_host, pcstr presence_id);

    // A join asked for from inside a world. The world, and any session it hosts or joins,
    // stays as it is while the trial link handshakes; only the host's acceptance (its first
    // MCM_AUTHORITY) ends them and drops to the menu, where the trial link becomes the
    // session's. addr_port null = Steam. True = a trial started.
    bool start_join_trial(pcstr route, u64 host_steam64, u16 virtual_port, pcstr addr_port);
    // A world still loading, or a join to the host already joined: logged, tipped, no trial.
    bool join_trial_refused(pcstr route, u64 host_steam64, pcstr addr_port);
    // A Steam join from inside a world asks first, as the ESC menu's Connect does in Lua;
    // the trial starts only on Yes. The world's unload drops an unanswered question.
    void ask_join_from_world(u64 host_steam64, u16 virtual_port);
    void drop_join_question();
    void xr_stdcall on_join_question_yes(CUIWindow*, void*);
    void xr_stdcall on_join_question_no(CUIWindow*, void*);
    struct JoinQuestion
    {
        u64 host_steam64{ 0 };
        u16 virtual_port{ 0 };
    };
    JoinQuestion        m_join_question;
    CUIMessageBoxEx*    m_join_question_box{ nullptr };
    void service_join_trial();
    // A newer join, or the world's unload, ends a running trial; the host sees that link close.
    void cancel_join_trial(pcstr why);
    // reason: the host's close token, or the transport's text.
    void fail_join_trial(const xr_string& reason);
    struct JoinTrial
    {
        bool          active{ false };
        bool          accepted{ false };
        u32           deadline_ms{ 0 };   // GetTickCount() clock; until accepted
        XrrRawMessage acceptance;         // the MCM_AUTHORITY, first in the session's queue
    };
    JoinTrial           m_join_trial;
    // Lua globals XrrSessionActive / XrrHosting / XrrPeerCount, cheap enough for a
    // per-NPC-think script gate, and the read-only GameLoaded mods poll. Writes only on
    // change; force after the VM is rebuilt.
    void sync_lua_session_flags(bool force = false);

    // end_session()'s steps, in teardown order: the reports and the peer notify
    // read m_is_host, which reset_session_flags() clears.
    void send_final_peer_reports(lua_State* L);
    void notify_and_close_peer_links(lua_State* L);
    void reset_session_flags();
    void reset_session_modules();
    void reset_owned_subsystems();

    friend XrrHost* xrr_host();
    friend XrrPeer* xrr_peer();

    bool                m_is_host{ false };

    bool                m_host_directed_level_change{ false };
    // Peer: PEER_LIVE sent this world entry.
    bool                m_live_sent{ false };
    bool                m_peer_chain_window{ false };
    u32                 m_peer_save_load_cooldown_ms{ 0 };

    XrrPendingJoin      m_pending_join;
    XrrPendingRestore   m_pending_restore;

    XrrWorldLive        m_world_live{ XrrWorldLive::Down };
    u32                 m_last_update_frame{ 0 };
    struct
    {
        bool active{ false }; bool hosting{ false }; bool peering{ false }; u32 peers{ 0 };
        bool game_loaded{ false };
    } m_lua_flags;

    struct PendingJoinNotice
    {
        xr_string nick;
        xr_string stage;
        xr_string arg;
    };
    xr_vector<PendingJoinNotice> m_pending_join_notices;
    // What is drawn now, not the xrr_show_marks setting: set_draw_player_marks acts on the edge.
    bool                m_show_marks{ true };
    xr_string           m_nickname;      // main-thread only
    XrrPlayerManager    m_players;
    XrrPeerDb           m_peer_db;
    XrrRpcDispatcher    m_rpc;
    XrrAiBroadcast      m_ai_broadcast;
    XrrPhysBroadcast    m_phys_broadcast;
    XrrCorpseBroadcast  m_corpse_broadcast;

    u32                 m_pending_actor_shots{ 0 };  // shells since the last flush
    Fvector             m_actor_shot_pos{ 0, 0, 0 }; // the last shell's g_fireParams ray
    Fvector             m_actor_shot_dir{ 0, 0, 1 };

    OnlineBulkAccumulator         m_online_bulk;

    MirrorRegistry                m_mirrors;

    xr_vector<PeerView>      m_sched_peer_views;
    XrrPlayerDummyRegistry   m_dummies;
    bool               m_pending_session_reset{ false };
    bool               m_had_peers{ false };
    bool               m_awaiting_host{ false };   // peer: from enter_session to the host's first answer
    xr_string          m_pending_error;

    XrrHost            m_host_ctx{ *this };
    XrrPeer            m_peer_ctx{ *this };

    // Declared LAST: every sibling is constructed before its ctor starts the poll
    // thread, and its dtor joins that thread before any sibling is destroyed.
    // Our own ctor body still runs after it — keep that out of poll_loop.
    XrrLink            m_link;

    static XrrNetManager* s_instance;
};

// A ready level holding a local actor that is not being destroyed.
bool xrr_world_ready();
