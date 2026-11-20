#include "stdafx.h"
#include "pch_script.h"
#include "xrr_peer_report.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_roles.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../../xrEngine/xr_object_list.h"
#include <map>

// The peer's actor is recreated at fresh defaults before the host's RESTORE
// lands; reporting then would ship those defaults over PeerDb. So a new CActor
// disarms the reporter until its seed re-arms it.
struct PeerReporter
{
    bool        inited{ false };
    const void* last_actor{ nullptr };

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

// The actor-ptr guard alone won't do: the allocator can reuse the actor
// address on rejoin, and a zeroed blob shipped before RESTORE clobbers PeerDb.
struct PeerReportSessionState
{
    PeerReporter progress;
    s32          last_sent_rank{ 0 };
    s32          last_sent_rep{ 0 };
    u32          last_sent_money{ 0 };
    u32          progress_ctr{ 0 };

    PeerReporter stats;
    xr_string    last_sent_stats_blob;

    PeerReporter condition;
    xr_string    last_sent_condition_blob;
};
static XrrPerSession<PeerReportSessionState> s_peer_session;

static void send_peer_progress_report(XrrPeer& peer, s32 rank, s32 rep, u32 money)
{
    XrrWriter writer;
    writer.w_s32(rank);
    writer.w_s32(rep);
    writer.w_u32(money);
    peer.net.send_to_host_reliable(XrrMsgType::PEER_PROGRESS, writer.buf);
}

void xrr_send_peer_progress_restore(XrrNetManager* mgr, u64 peer_netid, s32 rank, s32 rep,
                                    u32 money)
{
    XrrWriter writer;
    writer.w_s32(rank);
    writer.w_s32(rep);
    writer.w_u32(money);
    mgr->send_rpc_to(peer_netid, XrrMsgType::PEER_PROGRESS, writer.buf);
}

static void send_peer_stats_report(XrrPeer& peer, pcstr blob)
{
    XrrWriter writer;
    writer.w_str(blob);
    peer.net.send_to_host_reliable(XrrMsgType::PEER_STATS, writer.buf);
}

void xrr_send_peer_stats_restore(XrrNetManager* mgr, u64 peer_netid, pcstr blob)
{
    XrrWriter writer;
    writer.w_str(blob);
    mgr->send_rpc_to(peer_netid, XrrMsgType::PEER_STATS, writer.buf);
}

static void send_peer_condition_report(XrrPeer& peer, pcstr blob)
{
    XrrWriter writer;
    writer.w_str(blob);
    peer.net.send_to_host_reliable(XrrMsgType::PEER_CONDITION, writer.buf);
}

void xrr_send_peer_condition_restore(XrrNetManager* mgr, u64 peer_netid, pcstr blob)
{
    XrrWriter writer;
    writer.w_str(blob);
    mgr->send_rpc_to(peer_netid, XrrMsgType::PEER_CONDITION, writer.buf);
}

// Peer-authored: a dozen local game_statistics sources the host never sees.
static bool progress_reportable(XrrPeer& peer)
{
    if (!s_peer_session->progress.armed()) return false;
    // The gear restore sets the money; before it the actor holds a fresh default.
    return !peer.net.pending_restore().has_pending();
}

static void send_progress_if_changed(XrrPeer& peer)
{
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(Actor());
    if (!iown) return;

    const s32 rank  = iown->Rank();
    const s32 rep   = iown->Reputation();
    const u32 money = iown->get_money();

    PeerReportSessionState& session = *s_peer_session;
    if (rank == session.last_sent_rank && rep == session.last_sent_rep
        && money == session.last_sent_money)
        return;

    session.last_sent_rank  = rank;
    session.last_sent_rep   = rep;
    session.last_sent_money = money;
    send_peer_progress_report(peer, rank, rep, money);
}

void xrr_peer_progress_poll(XrrPeer& peer)
{
    if (!progress_reportable(peer)) return;
    u32& progress_ctr = s_peer_session->progress_ctr;
    if (++progress_ctr < 30) return;   // ~0.5 s at 60 fps
    progress_ctr = 0;
    send_progress_if_changed(peer);
}

// The poll without its cadence: the last report before the link closes.
static void peer_progress_flush(XrrPeer& peer)
{
    if (progress_reportable(peer)) send_progress_if_changed(peer);
}

static void xrr_seed_peer_progress_baseline(s32 rank, s32 rep, u32 money)
{
    PeerReportSessionState& session = *s_peer_session;
    session.last_sent_rank  = rank;
    session.last_sent_rep   = rep;
    session.last_sent_money = money;
    session.progress.seed();
}

static void peer_stats_set(XrrPeer& peer, pcstr blob)
{
    PeerReportSessionState& session = *s_peer_session;
    if (!session.stats.armed()) return;
    if (!blob || !blob[0] || session.last_sent_stats_blob == blob) return;

    session.last_sent_stats_blob = blob;
    send_peer_stats_report(peer, blob);
}

void xrr_peer_stats_set(pcstr blob)
{
    if (XrrPeer* peer = xrr_peer())
        peer_stats_set(*peer, blob);
}

static void xrr_seed_peer_stats_baseline(pcstr blob)
{
    s_peer_session->last_sent_stats_blob = blob ? blob : "";
    s_peer_session->stats.seed();
}

static void peer_condition_set(XrrPeer& peer, pcstr blob)
{
    PeerReportSessionState& session = *s_peer_session;
    if (!session.condition.armed()) return;
    if (!blob || !blob[0] || session.last_sent_condition_blob == blob) return;

    session.last_sent_condition_blob = blob;
    send_peer_condition_report(peer, blob);
}

void xrr_peer_condition_set(pcstr blob)
{
    if (XrrPeer* peer = xrr_peer())
        peer_condition_set(*peer, blob);
}

static void xrr_seed_peer_condition_baseline(pcstr blob)
{
    s_peer_session->last_sent_condition_blob = blob ? blob : "";
    s_peer_session->condition.seed();
}

static bool collect_blob(lua_State* L, pcstr collector, xr_string& blob)
{
    lua_getglobal(L, collector);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    if (!xrr_lua_pcall(L, 0, 1, collector)) return false;
    const bool got = lua_isstring(L, -1) != 0;
    if (got) blob = lua_tostring(L, -1);
    lua_pop(L, 1);
    return got;
}

// The collectors run without a peer link too; only their push needs one.
void xrr_peer_reports_final_flush(lua_State* L)
{
    XrrPeer* peer = xrr_peer();
    xr_string blob;
    if (collect_blob(L, "xrr_collect_condition_blob", blob) && peer)
        peer_condition_set(*peer, blob.c_str());
    if (collect_blob(L, "xrr_collect_stats_blob", blob) && peer)
        peer_stats_set(*peer, blob.c_str());
    if (peer) peer_progress_flush(*peer);
}

// This machine's own peer vars, on either role. The next session re-seeds a
// peer's from the host's restore push.
struct LocalPeerVarSessionState
{
    std::map<xr_string, xr_string> vars;
};
static XrrPerSession<LocalPeerVarSessionState> s_session;

void xrr_local_peer_var_store(pcstr key, pcstr value)
{
    if (!key || !key[0]) return;
    if (!value || !value[0])
        s_session->vars.erase(key);
    else
        s_session->vars[key] = value;
}

bool xrr_local_peer_var_fits(pcstr key)
{
    const std::map<xr_string, xr_string>& vars = s_session->vars;
    return vars.count(key) || vars.size() < XRR_PEER_VAR_COUNT_MAX;
}

pcstr xrr_local_peer_var(pcstr key)
{
    if (!key || !key[0]) return "";
    const std::map<xr_string, xr_string>& vars = s_session->vars;
    auto it = vars.find(key);
    return (it != vars.end()) ? it->second.c_str() : "";
}

// Engine cascades (per-hit ATTACK rep, per-kill rep, fight-help rep) credit the
// PROXY, which the peer can't run locally.
static void forward_progress_delta(XrrHost& host, u64 netid,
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
    // report would otherwise lose it, since the base has already moved past it.
    pd->rank       += dr;
    pd->reputation += dp;

    XrrWriter writer;
    writer.w_s32(dr);
    writer.w_s32(dp);
    host.net.send_rpc_to(netid, XrrMsgType::PEER_PROGRESS_DELTA, writer.buf);
}

void xrr_peer_progress_delta_tick(XrrHost& host)
{
    if (!host.net.has_active_peers()) return;
    if (!g_pGameLevel) return;

    static u32 s_next_tg = 0;
    const u32 tg = Device.dwTimeGlobal;
    if (tg < s_next_tg) return;
    s_next_tg = tg + 500;   // matches the peer's own PEER_PROGRESS report cadence

    for (u32 hid : host.net.dummies().ids())
    {
        if (hid == 0 || hid == 0xFFFFFFFFu) continue;
        PeerPlayerData* pd = xrr_peer_data_for_proxy(hid);
        if (!pd) continue;
        const u64 netid = host.net.dummies().peer_netid(static_cast<u16>(hid));
        if (netid == 0) continue;
        CInventoryOwner* iown =
            smart_cast<CInventoryOwner*>(Level().Objects.net_Find(static_cast<u16>(hid)));
        if (!iown) continue;
        forward_progress_delta(host, netid, pd, iown);
    }
}

void xrr_absorb_proxy_progress_drift(u16 proxy_id, PeerPlayerData& pd)
{
    if (!pd.fwd_base_valid || !g_pGameLevel) return;
    CInventoryOwner* iown =
        smart_cast<CInventoryOwner*>(Level().Objects.net_Find(proxy_id));
    if (!iown) return;

    // Persist rather than forward: the peer is leaving, and this is the last
    // moment the drift is readable off the live proxy.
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

    // C++ setters, not game_statistics.increment_rank: a mod scaling its own Lua
    // gains (GAMMA quarters increment_rank) must not scale engine cascade credit.
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(Actor());
    if (!iown) return;
    if (rank_delta) iown->ChangeRank(rank_delta);
    if (rep_delta)  iown->ChangeReputation(rep_delta);
    Msg("[xrRazom][progress] delta rank%+d rep%+d -> actor rank=%d rep=%d",
        rank_delta, rep_delta, iown->Rank(), iown->Reputation());
}

static void host_store_peer_progress(XrrHost& host, u64 sender,
                                     s32 rank, s32 rep, u32 money)
{
    // The PeerDb write must precede the forward below, which banks credit
    // the peer hasn't seen yet on top of it.
    u64 netid = 0;
    PeerPlayerData* pd = xrr_peer_data_for(host, sender, &netid);
    if (pd)
    {
        pd->rank       = rank;
        pd->reputation = rep;
        pd->money      = money;
    }
    if (netid == 0) return;

    const u16 proxy_id = host.net.dummies().avatar_id(netid);
    if (proxy_id == u16(-1)) return;

    CObject* obj = Level().Objects.net_Find(proxy_id);
    if (CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj))
    {
        // Cascade credit that landed since the last delta tick would be
        // erased by the absolute write below — forward it first.
        if (pd)
            forward_progress_delta(host, netid, pd, iown);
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
    // SetRank writes the CSE only for an online object; net_Spawn reads it back.
    else if (const CALifeSimulator* alife = ai().get_alife())
    {
        CSE_Abstract* se = alife->objects().object(proxy_id, true);
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
        {
            trader->m_rank       = rank;
            trader->m_reputation = rep;
        }
    }
}

void xrr_handle_peer_progress(XrrUp& up)
{
    const s32 rank  = up.rd.r_s32();
    const s32 rep   = up.rd.r_s32();
    const u32 money = up.rd.r_u32();
    if (!up.rd.good()) return;

    host_store_peer_progress(up.host, up.sender, rank, rep, money);
}

// Spawn restore.
void xrr_handle_peer_progress(XrrDown& down)
{
    const s32 rank  = down.rd.r_s32();
    const s32 rep   = down.rd.r_s32();
    const u32 money = down.rd.r_u32();
    if (!down.rd.good()) return;

    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(Actor());
    if (!iown) return;

    Msg("[xrRazom][progress] restore rank=%d rep=%d money=%u", rank, rep, money);
    iown->SetRank(rank);
    iown->SetReputation(rep);
    // The gear bundle carries money only with a non-empty inventory, and is older.
    iown->set_money(money, false);
    down.peer.net.pending_restore().drop_money();
    xrr_seed_peer_progress_baseline(rank, rep, money);

    // The peer never loads a save, so game_statistics' notification baseline sits
    // at new-game defaults and the first increment would pop a spurious PDA news.
    if (down.L) xrr_lua_call_safe(down.L, "OnPeerProgressRestore", 0);
}

// PEER_STATS: peer-authored PDA game_statistics counts, host-persisted

void xrr_handle_peer_stats(XrrUp& up)
{
    XrrStrView blob = up.rd.r_str();

    // Opaque blob: the format is the Lua collector's private contract.
    if (PeerPlayerData* pd = xrr_peer_data_for(up.host, up.sender))
        pd->stats_blob.assign(blob.ptr, blob.len);
}

// Spawn restore: the Lua applier SETs counts (never increments), so the
// seeded baseline only ships genuine post-restore changes afterward.
void xrr_handle_peer_stats(XrrDown& down)
{
    XrrStrView blob = down.rd.r_str();

    const xr_string blob_str(blob.ptr, blob.len);
    lua_pushlstring(down.L, blob.ptr, blob.len);
    xrr_lua_call_safe(down.L, "OnPeerStatsRestore", 1);
    xrr_seed_peer_stats_baseline(blob_str.c_str());
}

// PEER_CONDITION: peer-authored survival condition, host-persisted

void xrr_handle_peer_condition(XrrUp& up)
{
    XrrStrView blob = up.rd.r_str();

    // Opaque blob: the format is the Lua collector's private contract.
    if (PeerPlayerData* pd = xrr_peer_data_for(up.host, up.sender))
        pd->condition_blob.assign(blob.ptr, blob.len);
}

// Spawn restore: SETs satiety/thirst/sleep onto the recreated actor
// (checkpoints re-baseline to now), then seeds the report baseline.
void xrr_handle_peer_condition(XrrDown& down)
{
    XrrStrView blob = down.rd.r_str();

    const xr_string blob_str(blob.ptr, blob.len);
    lua_pushlstring(down.L, blob.ptr, blob.len);
    xrr_lua_call_safe(down.L, "OnPeerConditionRestore", 1);
    xrr_seed_peer_condition_baseline(blob_str.c_str());
}

// PEER_VAR: peer-authored key->value store, host-persisted. Same shape both
// directions; empty value deletes.
void xrr_send_peer_var_set(XrrNetManager* mgr, pcstr key, pcstr value)
{
    XrrWriter writer;
    writer.w_str(key);
    writer.w_str(value ? value : "");
    mgr->send_to_host_reliable(XrrMsgType::PEER_VAR, writer.buf);
}

void xrr_send_peer_var_push(XrrNetManager* mgr, u64 peer_netid, pcstr key, pcstr value)
{
    XrrWriter writer;
    writer.w_str(key);
    writer.w_str(value ? value : "");
    mgr->send_rpc_to(peer_netid, XrrMsgType::PEER_VAR, writer.buf);
}

static bool read_peer_var(XrrReader& rd, xr_string& out_key, xr_string& out_value)
{
    XrrStrView key = rd.r_str();
    XrrStrView val = rd.r_str();
    if (!rd.good() || key.len == 0 || key.len > XRR_PEER_VAR_KEY_MAX
        || val.len > XRR_PEER_VAR_VALUE_MAX)
    {
        Msg("![xrRazom][PeerVar] malformed/oversized (key=%u val=%u) — dropped",
            key.len, val.len);
        return false;
    }
    out_key.assign(key.ptr, key.len);
    out_value.assign(val.ptr, val.len);
    return true;
}

void xrr_handle_peer_var(XrrUp& up)
{
    xr_string key, value;
    if (!read_peer_var(up.rd, key, value)) return;

    PeerPlayerData* pd = xrr_peer_data_for(up.host, up.sender);
    if (!pd) return;
    if (value.empty())
        pd->vars.erase(key);
    else if (pd->vars.count(key) || pd->vars.size() < XRR_PEER_VAR_COUNT_MAX)
        pd->vars[key] = value;
    else
        Msg("![xrRazom][PeerVar] %s: var cap reached, '%s' dropped",
            pd->nickname.c_str(), key.c_str());
}

void xrr_handle_peer_var(XrrDown& down)
{
    xr_string key, value;
    if (!read_peer_var(down.rd, key, value)) return;

    xrr_local_peer_var_store(key.c_str(), value.c_str());
}
