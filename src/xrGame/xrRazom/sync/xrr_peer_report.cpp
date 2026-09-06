#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_report.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../player/xrr_player_manager.h"   // xrr_peer_data_for_conn / _for_proxy
#include "../player/xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "alife_graph_registry_inline.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../../xrEngine/xr_object_list.h"  // Level().Objects walk
#include <map>                              // s_local_peer_vars

// Peer-side: keep the alife server-entity actor rank/rep current. SE-based
// displays (PDA leaderboard) normally refresh from the client actor on SAVE, but
// the co-op peer never saves — its SE rank stays frozen at spawn while the client
// climbs. Mirror the client values onto the SE so the displays match.
void xrr_sync_actor_se_progress(s32 rank, s32 rep)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // sim:actor() == graph().actor() — the same SE any other se_obj:rank()/
    // reputation() consumer (relations, an un-overridden PDA path) reads.
    if (CSE_ALifeCreatureActor* se_actor = alife->graph().actor())
    {
        se_actor->m_rank       = rank;
        se_actor->m_reputation = rep;
    }
}

// ── Peer-report senders: rank/rep, PDA statistics, survival condition ────────
// Three peer-authored domains, one discipline: the peer's actor is recreated at
// fresh defaults before the host's RESTORE lands, so each reporter disarms on a
// new CActor and stays disarmed until its seed re-arms it. PeerReporter is that.

struct PeerReporter
{
    bool        inited{ false };
    const void* last_actor{ nullptr };

    // Reporting is allowed only while the actor we were seeded against is still
    // the live one. Sighting a different CObject records it and disarms.
    bool armed()
    {
        const void* actor = static_cast<const void*>(Actor());
        if (actor != last_actor)
        {
            last_actor = actor;
            inited     = false;
            return false;
        }
        return inited;
    }

    void seed()
    {
        last_actor = static_cast<const void*>(Actor());
        inited     = true;
    }
};

// One object so xrr_peer_report_session_reset can restate it wholesale — a field
// added here is reset by construction, never by remembering to list it.
struct PeerReportState
{
    PeerReporter progress;
    s32          last_sent_rank{ 0 };
    s32          last_sent_rep{ 0 };
    u32          progress_ctr{ 0 };

    PeerReporter stats;
    xr_string    last_sent_stats_blob;

    PeerReporter condition;
    xr_string    last_sent_condition_blob;
};
static PeerReportState s_pr;

// The peer→host report of each pair is file-local: its only caller is the poll /
// setter directly below it. The host→peer restore halves are public — they are
// driven from xrr_proxy_spawn.

static void send_peer_progress_report(XrrNetManager* mgr, s32 rank, s32 rep)
{
    XrrWriter w;
    w.w_s32(rank);
    w.w_s32(rep);
    mgr->send_to_host_reliable(XrrMsgType::PEER_PROGRESS, w.buf);
}

void xrr_send_peer_progress_restore(XrrNetManager* mgr, u64 peer_netid, s32 rank, s32 rep)
{
    XrrWriter w;
    w.w_s32(rank);
    w.w_s32(rep);
    mgr->send_rpc_to(peer_netid, XrrMsgType::PEER_PROGRESS, w.buf);
}

static void send_peer_stats_report(XrrNetManager* mgr, pcstr blob)
{
    XrrWriter w;
    w.w_str(blob);
    mgr->send_to_host_reliable(XrrMsgType::PEER_STATS, w.buf);
}

void xrr_send_peer_stats_restore(XrrNetManager* mgr, u64 peer_netid, pcstr blob)
{
    XrrWriter w;
    w.w_str(blob);
    mgr->send_rpc_to(peer_netid, XrrMsgType::PEER_STATS, w.buf);
}

static void send_peer_condition_report(XrrNetManager* mgr, pcstr blob)
{
    XrrWriter w;
    w.w_str(blob);
    mgr->send_to_host_reliable(XrrMsgType::PEER_CONDITION, w.buf);
}

void xrr_send_peer_condition_restore(XrrNetManager* mgr, u64 peer_netid, pcstr blob)
{
    XrrWriter w;
    w.w_str(blob);
    mgr->send_rpc_to(peer_netid, XrrMsgType::PEER_CONDITION, w.buf);
}

// Rank and reputation are peer-authored — a dozen local game_statistics sources
// the host never sees — so the host persists what the peer reports here rather
// than recomputing them on the proxy. Throttled and change-gated; rank/rep move
// rarely, so this is near-silent.
void xrr_peer_progress_poll(XrrNetManager* mgr)
{
    if (mgr->is_host() || !mgr->is_session_active()) return;
    if (!s_pr.progress.armed()) return;
    if (++s_pr.progress_ctr < 30) return;   // ~0.5 s at 60 fps
    s_pr.progress_ctr = 0;

    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(Actor());
    if (!iown) return;

    const s32 rank = iown->Rank();
    const s32 rep  = iown->Reputation();

    // Cheap; runs ahead of the change-gate below regardless of whether the value
    // changed (the local kill cascade climbs the client between reports).
    xrr_sync_actor_se_progress(rank, rep);

    if (rank == s_pr.last_sent_rank && rep == s_pr.last_sent_rep) return;

    s_pr.last_sent_rank = rank;
    s_pr.last_sent_rep  = rep;
    send_peer_progress_report(mgr, rank, rep);
}

static void xrr_seed_peer_progress_baseline(s32 rank, s32 rep)
{
    s_pr.last_sent_rank = rank;
    s_pr.last_sent_rep  = rep;
    s_pr.progress.seed();
}

void xrr_peer_stats_set(XrrNetManager* mgr, pcstr blob)
{
    if (mgr->is_host() || !mgr->is_session_active()) return;
    if (!s_pr.stats.armed()) return;
    if (!blob || !blob[0] || s_pr.last_sent_stats_blob == blob) return;

    s_pr.last_sent_stats_blob = blob;
    send_peer_stats_report(mgr, blob);
}

static void xrr_seed_peer_stats_baseline(pcstr blob)
{
    s_pr.last_sent_stats_blob = blob ? blob : "";
    s_pr.stats.seed();
}

void xrr_peer_condition_set(XrrNetManager* mgr, pcstr blob)
{
    if (mgr->is_host() || !mgr->is_session_active()) return;
    if (!s_pr.condition.armed()) return;
    if (!blob || !blob[0] || s_pr.last_sent_condition_blob == blob) return;

    s_pr.last_sent_condition_blob = blob;
    send_peer_condition_report(mgr, blob);
}

static void xrr_seed_peer_condition_baseline(pcstr blob)
{
    s_pr.last_sent_condition_blob = blob ? blob : "";
    s_pr.condition.seed();
}

// ── PEER_VAR local mirror ────────────────────────────────────────────────────
// This machine's own vars — written directly by SetPeerVar (own-var set) and by
// the inbound PEER_VAR handler below (a peer applying the host's restore push);
// polled from Lua. Lives here, next to the session reset that clears it.
static std::map<xr_string, xr_string> s_local_peer_vars;

void xrr_local_peer_var_store(pcstr key, pcstr value)
{
    if (!key || !key[0]) return;
    if (!value || !value[0])
        s_local_peer_vars.erase(key);
    else
        s_local_peer_vars[key] = value;
}

pcstr xrr_local_peer_var(pcstr key)
{
    if (!key || !key[0]) return "";
    auto it = s_local_peer_vars.find(key);
    return (it != s_local_peer_vars.end()) ? it->second.c_str() : "";
}

// Drop everything the three reporters above and the peer-var mirror hold, so the
// next session re-arms from its own RESTORE. The actor-ptr guard alone will not
// do: the allocator can reuse the actor address on rejoin, and a zeroed blob
// shipped before that session's RESTORE clobbers PeerDb.
void xrr_peer_report_session_reset()
{
    s_pr = PeerReportState{};
    s_local_peer_vars.clear();   // next session re-seeds from the host's restore push
}

// ── PEER_PROGRESS: peer-authored rank/rep, host-persisted ────────────────────

// Forward the proxy's rank/rep drift since baseline to the owning peer
// (PEER_PROGRESS_DELTA). Engine cascades (per-hit ATTACK rep, per-kill rep +
// rank_kill_points, fight-help rep) credit the PROXY, which the peer can't run
// locally. Called on the host tick and before an absolute PEER_PROGRESS overwrite.
static void forward_progress_delta(XrrNetManager* mgr, u64 netid,
                                   PeerPlayerData* pd, CInventoryOwner* iown)
{
    const s32 cur_rank = iown->Rank();
    const s32 cur_rep  = iown->Reputation();
    if (!pd->fwd_base_valid)
    {
        // First look at this proxy incarnation: adopt, don't forward — the
        // current value is restored/seeded state, not earned progress.
        pd->fwd_rank_base  = cur_rank;
        pd->fwd_rep_base   = cur_rep;
        pd->fwd_base_valid = true;
        return;
    }
    const s32 dr = cur_rank - pd->fwd_rank_base;
    const s32 dp = cur_rep  - pd->fwd_rep_base;
    if (dr == 0 && dp == 0) return;
    Msg("[xrRazom][progress] fwd peer=%llu rank%+d rep%+d", netid, dr, dp);
    pd->fwd_rank_base = cur_rank;
    pd->fwd_rep_base  = cur_rep;

    // Bank the forwarded amount immediately: a peer that drops before its next
    // report would otherwise lose it (the base has already moved past it). This
    // keeps PeerDb holding host-side truth at all times; the peer's later echo
    // just writes the same (or its clamped) total back on top.
    pd->rank       += dr;
    pd->reputation += dp;

    XrrWriter w;
    w.w_s32(dr);
    w.w_s32(dp);
    mgr->send_rpc_to(netid, XrrMsgType::PEER_PROGRESS_DELTA, w.buf);
}

// Host ~500 ms tick, matching the peer's own report cadence.
void xrr_peer_progress_delta_tick()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->has_active_peers()) return;
    if (!g_pGameLevel) return;

    static u32 s_next_tg = 0;
    const u32 tg = Device.dwTimeGlobal;
    if (tg < s_next_tg) return;
    s_next_tg = tg + 500;   // matches the peer's own PEER_PROGRESS report cadence

    for (u32 hid : mgr->dummies().host_ids())
    {
        if (hid == 0 || hid == 0xFFFFFFFFu) continue;
        PeerPlayerData* pd = xrr_peer_data_for_proxy(hid);
        if (!pd) continue;
        const u64 netid = mgr->dummies().peer_netid(static_cast<u16>(hid));
        if (netid == 0) continue;
        CInventoryOwner* iown =
            smart_cast<CInventoryOwner*>(Level().Objects.net_Find(static_cast<u16>(hid)));
        if (!iown) continue;
        forward_progress_delta(mgr, netid, pd, iown);
    }
}

void xrr_absorb_proxy_progress_drift(u16 proxy_id, PeerPlayerData& pd)
{
    if (!pd.fwd_base_valid || !g_pGameLevel) return;
    CInventoryOwner* iown =
        smart_cast<CInventoryOwner*>(Level().Objects.net_Find(proxy_id));
    if (!iown) return;

    // Persist rather than forward: the release is the peer leaving, so a
    // PEER_PROGRESS_DELTA aimed at it has no one left to apply it. PeerDb is
    // where the rejoin re-seed (xrr_send_peer_progress_restore) reads from, and this
    // is the last moment the drift is still readable off the live proxy.
    Msg("[xrRazom][progress] absorb id=%u rank%+d rep%+d", proxy_id,
        iown->Rank() - pd.fwd_rank_base, iown->Reputation() - pd.fwd_rep_base);
    pd.rank       += iown->Rank()       - pd.fwd_rank_base;
    pd.reputation += iown->Reputation() - pd.fwd_rep_base;
    pd.fwd_base_valid = false;
}

void xrr_handle_peer_progress_delta(XrrReader& rd, lua_State* L)
{
    const s32 rank_delta = rd.r_s32();
    const s32 rep_delta  = rd.r_s32();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;   // host → peer only

    // This is engine cascade credit, applied the way the engine applies it in
    // solo: the C++ setters, not game_statistics.increment_rank — a script mod
    // that scales its own Lua gains (GAMMA quarters increment_rank) must not
    // scale these. Lua notices the new tier on its next own increment, as it
    // does for a solo kill. The next PEER_PROGRESS report echoes the total back.
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(Actor());
    if (!iown) return;
    if (rank_delta) iown->ChangeRank(rank_delta);
    if (rep_delta)  iown->ChangeReputation(rep_delta);
    Msg("[xrRazom][progress] delta rank%+d rep%+d -> actor rank=%d rep=%d",
        rank_delta, rep_delta, iown->Rank(), iown->Reputation());
}

void xrr_handle_peer_progress(XrrReader& rd, HSteamNetConnection sender, lua_State* L)
{
    const s32 rank = rd.r_s32();
    const s32 rep  = rd.r_s32();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        // Report from a peer (always absolute): persist into PeerDb (save sidecar /
        // rejoin seed) and mirror onto the proxy so AI strength matches. This lands
        // FIRST so the delta-forward below banks credit the peer hadn't seen yet on
        // top of it; the peer's next report echoes that same total back.
        u64 netid = 0;
        PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender, &netid);
        if (pd)
        {
            pd->rank       = rank;
            pd->reputation = rep;
        }
        if (netid == 0) return;

        const u32 proxy_id = mgr->dummies().host_id(netid);
        if (proxy_id != 0)
        {
            CObject* obj = Level().Objects.net_Find(static_cast<u16>(proxy_id));
            if (CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj))
            {
                // Cascade credit that landed since the last delta tick would be
                // erased by the absolute write below — forward it first.
                if (pd)
                    forward_progress_delta(mgr, netid, pd, iown);
                iown->SetRank(rank);
                iown->SetReputation(rep);
                if (pd)
                {
                    // The absolute write is the new baseline.
                    pd->fwd_rank_base  = rank;
                    pd->fwd_rep_base   = rep;
                    pd->fwd_base_valid = true;
                }
            }
            // Also mirror onto the proxy's SERVER ENTITY — the PDA ranking leaderboard
            // reads se:rank()/reputation() (on_ranking_request), not the client. Spawn
            // seeds it once from pd->rank; without this it freezes at that value while
            // the peer climbs, so the peer sees their own row at a stale rank.
            if (const CALifeSimulator* alife = ai().get_alife())
            {
                CSE_Abstract* se = alife->objects().object(static_cast<u16>(proxy_id), false);
                if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                {
                    trader->m_rank       = rank;
                    trader->m_reputation = rep;
                }
            }
        }
        return;
    }

    // Peer side: spawn restore — write the persisted rank/rep onto the recreated
    // actor and seed the report baseline (arms reporting; the actor-identity guard
    // in xrr_peer_progress_poll keeps it disarmed until this lands).
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(Actor());
    if (!iown) return;

    Msg("[xrRazom][progress] restore rank=%d rep=%d", rank, rep);
    iown->SetRank(rank);
    iown->SetReputation(rep);
    xrr_sync_actor_se_progress(rank, rep);  // keep PDA leaderboard current
    xrr_seed_peer_progress_baseline(rank, rep);

    // Re-sync game_statistics' notification baseline to the restored values: the
    // peer never loads a save, so the Lua baseline stays at the new-game default
    // (0/0). Without this, the first increment sees tier(restored) > tier(0) and
    // pops a spurious "rank/reputation improved" PDA news.
    if (L) xrr_lua_call_safe(L, "OnPeerProgressRestore", 0);
}

// ── PEER_STATS: peer-authored PDA game_statistics counts, host-persisted ─────

void xrr_handle_peer_stats(XrrReader& rd, HSteamNetConnection sender, lua_State* L)
{
    XrrStrView blob = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        // Report from a peer: persist the opaque blob into PeerDb (single writer,
        // same discipline as PEER_PROGRESS). Restored verbatim on the peer's next
        // spawn; the format is the Lua collector's private contract.
        if (PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender))
            pd->stats_blob.assign(blob.ptr, blob.len);
        return;
    }

    // Peer side: spawn restore — apply the persisted counts onto game_statistics (the
    // Lua applier SETs, never increments) and seed the report baseline so the periodic
    // push only ships genuine post-restore changes, never the fresh-default zeros of a
    // recreated actor.
    const xr_string blob_str(blob.ptr, blob.len);
    lua_pushlstring(L, blob.ptr, blob.len);
    xrr_lua_call_safe(L, "OnPeerStatsRestore", 1);
    xrr_seed_peer_stats_baseline(blob_str.c_str());
}

// ── PEER_CONDITION: peer-authored survival condition, host-persisted ─────────

void xrr_handle_peer_condition(XrrReader& rd, HSteamNetConnection sender, lua_State* L)
{
    XrrStrView blob = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    if (mgr->is_host())
    {
        // Report from a peer: persist the opaque blob into PeerDb (single writer).
        // Restored verbatim on the peer's next spawn; the format is the Lua
        // collector's private contract.
        if (PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender))
            pd->condition_blob.assign(blob.ptr, blob.len);
        return;
    }

    // Peer side: spawn restore — apply satiety/thirst/sleep onto the recreated actor
    // (Lua applier SETs the levels; checkpoints re-baseline to now) and seed the
    // report baseline so the periodic push only ships genuine post-restore changes,
    // never the fresh-default values of a recreated actor.
    const xr_string blob_str(blob.ptr, blob.len);
    lua_pushlstring(L, blob.ptr, blob.len);
    xrr_lua_call_safe(L, "OnPeerConditionRestore", 1);
    xrr_seed_peer_condition_baseline(blob_str.c_str());
}

// ── PEER_VAR: peer-authored key→value store, host-persisted ──────────────────
// Same shape both directions. Host: persist into PeerDb (sidecar v11); empty
// value deletes. Peer: mirror the host's restore push locally — Lua polls via
// XrrPlayers():GetPeerVar, no callback needed.
void xrr_send_peer_var_set(XrrNetManager* mgr, pcstr key, pcstr value)
{
    XrrWriter w;
    w.w_str(key);
    w.w_str(value ? value : "");
    mgr->send_to_host_reliable(XrrMsgType::PEER_VAR, w.buf);
}

void xrr_send_peer_var_push(XrrNetManager* mgr, u64 peer_netid, pcstr key, pcstr value)
{
    XrrWriter w;
    w.w_str(key);
    w.w_str(value ? value : "");
    mgr->send_rpc_to(peer_netid, XrrMsgType::PEER_VAR, w.buf);
}

void xrr_handle_peer_var(XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView key = rd.r_str();
    XrrStrView val = rd.r_str();
    if (!rd.good() || key.len == 0 || key.len > XRR_PEER_VAR_KEY_MAX
        || val.len > XRR_PEER_VAR_VALUE_MAX)
    {
        Msg("![xrRazom][PeerVar] malformed/oversized (key=%u val=%u) — dropped",
            key.len, val.len);
        return;
    }

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    const xr_string k(key.ptr, key.len);
    const xr_string v(val.ptr, val.len);

    if (mgr->is_host())
    {
        PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender);
        if (!pd) return;
        if (v.empty())
            pd->vars.erase(k);
        else if (pd->vars.count(k) || pd->vars.size() < XRR_PEER_VAR_COUNT_MAX)
            pd->vars[k] = v;
        else
            Msg("![xrRazom][PeerVar] %s: var cap reached, '%s' dropped",
                pd->nickname.c_str(), k.c_str());
        return;
    }

    xrr_local_peer_var_store(k.c_str(), v.c_str());
}
