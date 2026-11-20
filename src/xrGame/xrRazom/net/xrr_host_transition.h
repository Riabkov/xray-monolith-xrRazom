#pragma once
#include "xrr_net_rpc.h"
#include "xrr_phase.h"
#include <unordered_map>

// After the host's new level loads, broadcast and CLIENT_READY wait this long so
// entities are not snapshotted mid-placement by the alife online burst.
static constexpr u32 XRR_TRANSITION_SETTLE_MS = 750;

// A save-load peer's WORLD_CREATE, held until the loaded world's generator exists:
// its gear bundle would otherwise mint ids from the world being left.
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

// Transitioning: from begin() until the new level's first update.
enum class XrrTransitionPhase : u8 { Steady, Transitioning };

// One host level transition, from the injected change to the settled new level.
// Session state, plus a level part (the deferred CLIENT_READY, the notice latch):
// end_level calls reset_for_level(), end_session calls reset().
struct XrrHostTransition
{
    // Once LOAD_LEVEL is out to every peer.
    void begin();

    // True when a transition went live: the caller then purges the stale
    // PEER_LEVEL_REQUESTs its inbound queue carried through the load.
    bool on_level_live(u32 now);

    // A change that never reached begin(): barrier refusal, or the last peer left.
    // One inside a transition leaves it Transitioning, for on_level_live.
    void abort();

    // Only one changer request is acted on per transition.
    bool in_flight() const { return m_phase == XrrTransitionPhase::Transitioning; }

    bool settling(u32 now) const { return m_resume_at != 0 && now < m_resume_at; }

    // A save load inside the settle window: the deadline describes a replaced world.
    void clear_settle_deadline() { m_resume_at = 0; }

    // TRANSITION_PENDING fade notice. Peers set the latch too and never consume it.
    void mark_notice_sent() { m_notice_sent = true; }
    bool consume_notice_sent() { const bool sent = m_notice_sent; m_notice_sent = false; return sent; }

    // Skips the next alife load's PeerDb sidecar reload after a transition with peers.
    bool consume_peerdb_keep_live() { const bool keep = m_peerdb_keep_live; m_peerdb_keep_live = false; return keep; }

    // CLIENT_READY held through the settle window.
    void defer_client_ready(HSteamNetConnection conn, const xr_vector<u8>& raw);
    bool take_deferred_client_ready(xr_vector<XrrRawMessage>& out);
    bool has_deferred_client_ready() const { return !m_deferred_client_ready.empty(); }

    // A departed peer's deferred CLIENT_READY must not replay: it would skip its rejoin bulk.
    void drop_conn(HSteamNetConnection conn);

    // Consecutive level-mismatch redirects per peer, bounded so an unreachable
    // level logs instead of ping-ponging LOAD_LEVEL.
    u8   redirects(u64 netid) const;
    void note_redirect(u64 netid);
    void clear_redirects(u64 netid);

    void queue_save_load_notify(XrrPendingSaveLoadNotify&& notify);
    void clear_save_load_notify() { m_save_load_notify.clear(); }

    // Takes the whole queue, so a failure part-way leaves nothing to replay.
    bool take_save_load_notify(xr_vector<XrrPendingSaveLoadNotify>& out);

    void reset_for_level();
    void reset();

private:
    // The only writer of m_phase.
    void enter(XrrTransitionPhase next, pcstr why);

    XrrTransitionPhase m_phase{ XrrTransitionPhase::Steady };
    u32  m_resume_at{ 0 };

    bool m_notice_sent{ false };
    bool m_peerdb_keep_live{ false };

    xr_vector<XrrRawMessage>            m_deferred_client_ready;
    std::unordered_map<u64, u8>         m_client_ready_redirects;
    xr_vector<XrrPendingSaveLoadNotify> m_save_load_notify;
};

XrrHostTransition& xrr_host_transition();
void xrr_host_transition_end_session();
