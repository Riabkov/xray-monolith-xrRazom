#pragma once
#include "xrr_net_rpc.h"     // XrrRawMessage (the deferred CLIENT_READY backlog)
#include <unordered_map>

// Host post-transition settle window: after the host's own level finishes loading,
// wait this long before resuming the AI/physics broadcast and processing peers'
// CLIENT_READY, so entities have settled into place and aren't snapshotted
// mid-placement. Tunable; ~0.75 s covers the alife online/placement burst.
static constexpr u32 XRR_TRANSITION_SETTLE_MS = 750;

// A save-load's LOAD_LEVEL fires from xrr_on_alife_load, not on_host_save_load:
// the gear bundle mints its ids as written, from the world being left, not the
// one being entered. Once tried as an engine ChangeLevel and reverted (colliding
// ids CTD). Inseparable from the peer's fresh_rejoin path.
struct XrrPendingSaveLoadNotify
{
    u64       netid;
    xr_string nick;
    xr_string level_name;
    xr_string faction;
    u32       lvid;
    u32       gvid;
    Fvector   pos;
};

// One host level transition, from the frame its change is injected to the frame
// the new level has settled. The instance is a file static in
// xrr_net_level_change.cpp — reach it through xrr_host_transition(). Every field
// is session-scoped; end_session clears the lot via xrr_host_transition_reset().
struct XrrHostTransition
{
    // Post-transition broadcast settle. post_transition marks "this is a
    // transition, not an initial join"; when the new level goes live it arms
    // resume_at, and the AI/physics broadcast plus CLIENT_READY handling hold
    // off until that deadline passes.
    bool post_transition{ false };
    u32  resume_at{ 0 };

    // A change is injected and not yet live. Guards handle_peer_level_request so
    // only ONE changer request is acted on per transition. A request that instead
    // sat in the inbound queue THROUGH the load is purged separately in
    // set_game_loaded — a stale one re-runs the transition.
    bool in_flight{ false };

    // Dedup latch for the TRANSITION_PENDING fade notice. Set by
    // notify_transition_pending() at any accept-time seam, consumed in
    // on_host_level_change() so its own seam fires only when no earlier one did.
    // Peers set it too and never consume it — reset_for_level clears that.
    bool notice_sent{ false };

    // One-shot: armed by a transition with peers, consumed by the next
    // on_alife_load, which then skips the sidecar reload (already written from
    // this live PeerDb) — lossy for peer reports landing between that write and
    // the reload.
    bool peerdb_keep_live{ false };

    // CLIENT_READY packets that arrived while settling(); replayed from update()
    // once the window elapses.
    xr_vector<XrrRawMessage> deferred_client_ready;

    // Consecutive level-mismatch redirects issued to one peer from
    // handle_client_ready, cleared the moment a CLIENT_READY passes validation.
    // Bounds the redirect so a peer that cannot reach the host's level surfaces
    // as a log line instead of an invisible LOAD_LEVEL ping-pong.
    std::unordered_map<u64, u8> client_ready_redirects;

    // Save-load LOAD_LEVELs waiting for the target world's generator to exist.
    // Filled by on_host_save_load, drained by flush_pending_save_load_notify.
    xr_vector<XrrPendingSaveLoadNotify> save_load_notify;

    // handle_peer_level_request, right after the M_CHANGE_LEVEL inject: the
    // engine won't reach on_host_level_change until next frame, so a second
    // request in this same dispatch batch would inject a duplicate transition.
    void on_request_injected() { in_flight = true; }

    // on_host_level_change, once LOAD_LEVEL is out to every peer.
    void begin();

    // set_game_loaded(true). True when a transition actually went live, so the
    // caller can purge the stale PEER_LEVEL_REQUESTs its inbound queue survived.
    bool on_level_live(u32 now);

    // An injected change that never reached begin() — the readiness barrier
    // refused it, or the last peer left first. Without this the in-flight gate
    // stays shut and every later PEER_LEVEL_REQUEST is dropped for the rest of
    // the session, and the unconsumed notice latch mutes the next real fade.
    void abort() { in_flight = false; notice_sent = false; }

    // Inside the post-transition settle window.
    bool settling(u32 now) const { return resume_at != 0 && now < resume_at; }

    // A peer dropped: its deferred CLIENT_READY must not replay, or the departed
    // netid goes back into m_ready_peers and its real rejoin bulk is skipped.
    void drop_conn(HSteamNetConnection conn);

    // reset_level_state. The old level's deferred CLIENT_READYs describe a world
    // that is gone, and a peer's unconsumed notice latch would otherwise suppress
    // the first seam C after a re-host.
    void reset_for_level();

    // end_session. Clears the queues too: a save-load notify surviving into the
    // next session suppresses that peer's gear-id reservation on rejoin.
    void reset();
};

XrrHostTransition& xrr_host_transition();

// Session-end entry point, called beside the other module resets in end_session.
void xrr_host_transition_reset();
