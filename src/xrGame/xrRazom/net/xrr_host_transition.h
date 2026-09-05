#pragma once
#include "xrr_net_rpc.h"     // XrrRawMessage (the deferred CLIENT_READY backlog)
#include <unordered_map>

// Host post-transition settle window: after the host's own level finishes loading,
// wait this long before resuming the AI/physics broadcast and processing peers'
// CLIENT_READY, so entities have settled into place and aren't snapshotted
// mid-placement. Tunable; ~0.75 s covers the alife online/placement burst.
static constexpr u32 XRR_TRANSITION_SETTLE_MS = 750;

// A save-load's LOAD_LEVEL fires from xrr_on_alife_load, not from
// xrr_level_on_host_save_load: the gear bundle mints ids as written, from the
// world being left, not the one entered. Tried once as an engine ChangeLevel and
// reverted (colliding ids CTD). Inseparable from the peer's fresh_rejoin path.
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
// xrr_net_level_change.cpp — reach it through xrr_host_transition(). Every latch
// and queue is session-scoped; end_session clears the lot via
// xrr_host_transition_reset().
struct XrrHostTransition
{
    // ── The transition itself ────────────────────────────────────────────────

    // on_host_level_change, once LOAD_LEVEL is out to every peer.
    void begin();

    // set_game_loaded(true). True when a transition actually went live, so the
    // caller can purge the stale PEER_LEVEL_REQUESTs its inbound queue survived.
    bool on_level_live(u32 now);

    // A change that never reached begin(): the readiness barrier refused it, or
    // the last peer left first. Clears both latches so nothing from the refused
    // change survives into the next changer contact — a shut in-flight gate
    // drops every later PEER_LEVEL_REQUEST for the rest of the session, and an
    // unconsumed notice latch mutes the next real fade.
    void abort() { m_in_flight = false; m_notice_sent = false; }

    // LOAD_LEVEL is out and the new level is not yet live. Guards
    // xrr_level_handle_peer_request so only ONE changer request is acted on per
    // transition. A request that instead sat in the inbound queue THROUGH the
    // load is purged separately in set_game_loaded — a stale one re-runs it.
    bool in_flight() const { return m_in_flight; }

    // Inside the post-transition settle window.
    bool settling(u32 now) const { return m_resume_at != 0 && now < m_resume_at; }

    // A save load landing inside a still-running settle window: the deadline
    // describes a world that is being replaced. When a transition IS pending,
    // the same function's set_game_loaded(true) re-arms it.
    void clear_settle_deadline() { m_resume_at = 0; }

    // ── TRANSITION_PENDING fade notice ───────────────────────────────────────

    // Dedup latch, set by xrr_join_notify_transition_pending() at any accept-time
    // seam. Peers set it too and never consume it — reset_for_level clears that.
    void mark_notice_sent() { m_notice_sent = true; }

    // Consumed in on_host_level_change() so its own seam fires only when no earlier
    // one did — and by the readiness barrier, which retracts the fade when it finds
    // one went out.
    bool consume_notice_sent() { const bool sent = m_notice_sent; m_notice_sent = false; return sent; }

    // ── PeerDb keep-live ─────────────────────────────────────────────────────

    // One-shot: armed by a transition with peers, consumed by the next
    // xrr_level_on_alife_load (the PeerDb seam, not the bridge entry point of
    // the similar name), which then skips the sidecar reload — already written
    // from this live PeerDb. Lossy for peer reports landing in between.
    bool consume_peerdb_keep_live() { const bool keep = m_peerdb_keep_live; m_peerdb_keep_live = false; return keep; }

    // ── CLIENT_READY held through the settle window ──────────────────────────

    void defer_client_ready(HSteamNetConnection conn, const xr_vector<u8>& raw);

    // Hands the backlog to update() for replay; false when there is none.
    bool take_deferred_client_ready(xr_vector<XrrRawMessage>& out);
    bool has_deferred_client_ready() const { return !m_deferred_client_ready.empty(); }

    // A peer dropped: its deferred CLIENT_READY must not replay, or the departed
    // netid goes back into m_ready_peers and its real rejoin bulk is skipped.
    void drop_conn(HSteamNetConnection conn);

    // ── CLIENT_READY level-mismatch redirects ────────────────────────────────
    // Consecutive redirects issued to one peer from handle_client_ready, cleared
    // the moment a CLIENT_READY passes validation. Bounds the redirect so a peer
    // that cannot reach the host's level surfaces as a log line instead of an
    // invisible LOAD_LEVEL ping-pong.

    u8   redirects(u64 netid) const;
    void note_redirect(u64 netid);
    void clear_redirects(u64 netid);

    // ── Save-load LOAD_LEVEL queue ───────────────────────────────────────────
    // Waiting for the target world's generator to exist. Filled by
    // xrr_level_on_host_save_load, drained by xrr_level_flush_save_load_notify.

    void queue_save_load_notify(XrrPendingSaveLoadNotify&& n);
    void clear_save_load_notify() { m_save_load_notify.clear(); }
    bool save_load_notify_pending(u64 netid) const;

    // Takes the whole queue: a failure part-way must not leave a half-drained
    // one behind for the next world to replay. False when there is none.
    bool take_save_load_notify(xr_vector<XrrPendingSaveLoadNotify>& out);

    // ── Resets ───────────────────────────────────────────────────────────────

    // reset_level_state. The old level's deferred CLIENT_READYs describe a world
    // that is gone, and a peer's unconsumed notice latch would otherwise suppress
    // the first seam C after a re-host.
    void reset_for_level();

    // end_session. Clears the queues too: a save-load notify surviving into the
    // next session suppresses that peer's gear-id reservation on rejoin.
    void reset();

private:
    // Post-transition broadcast settle. m_post_transition marks "this is a
    // transition, not an initial join"; when the new level goes live it arms
    // m_resume_at, and the AI/physics broadcast plus CLIENT_READY handling hold
    // off until that deadline passes.
    bool m_post_transition{ false };
    u32  m_resume_at{ 0 };

    bool m_in_flight{ false };
    bool m_notice_sent{ false };
    bool m_peerdb_keep_live{ false };

    xr_vector<XrrRawMessage>            m_deferred_client_ready;
    std::unordered_map<u64, u8>         m_client_ready_redirects;
    xr_vector<XrrPendingSaveLoadNotify> m_save_load_notify;
};

XrrHostTransition& xrr_host_transition();

// Session-end entry point, called beside the other module resets in end_session.
void xrr_host_transition_reset();
