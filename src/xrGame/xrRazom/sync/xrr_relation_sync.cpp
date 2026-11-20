#include "stdafx.h"
#include "pch_script.h"
#include "xrr_relation_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "entity.h"
#include "InventoryOwner.h"
#include "relation_registry.h"
#include "alife_registry_wrappers.h"
#include "relation_registry_defs.h"
#include "character_community.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "ai/stalker/ai_stalker.h"
#include "../../xrEngine/xr_object_list.h"
#include "script_engine.h"

namespace
{
    // PEER_GOODWILL kind bits.
    enum : u8
    {
        GW_KIND_SET = 1 << 0,   // absolute value; clear = a delta
        GW_KIND_OWN = 1 << 1,   // the acting player's alone; clear = shared
    };

    int s_change_depth = 0;   // inside ChangeCommunityGoodwill's inner Set
    int s_own_depth    = 0;   // see XrrOwnGoodwillScope
    int s_apply_depth  = 0;   // xrRazom's own writes: restore, RELATION_SYNC apply, avatar share

    struct GoodwillApplyScope
    {
        GoodwillApplyScope()  { ++s_apply_depth; }
        ~GoodwillApplyScope() { --s_apply_depth; }
        GoodwillApplyScope(const GoodwillApplyScope&)            = delete;
        GoodwillApplyScope& operator=(const GoodwillApplyScope&) = delete;
    };
}

void xrr_snapshot_proxy_relations(u16 proxy_id, PeerPlayerData& pd)
{
    pd.relation_community.clear();
    pd.relation_personal.clear();

    // 1. Community goodwill toward the proxy (stored in proxy's own RELATION_DATA).
    const RELATION_DATA* proxy_rel =
        RELATION_REGISTRY::relation_registry().registry().objects_ptr(proxy_id);
    if (proxy_rel)
    {
        for (auto it = proxy_rel->communities.begin(); it != proxy_rel->communities.end(); ++it)
        {
            PeerCommunityGoodwill cg;
            cg.community_index = static_cast<u8>(it->first);
            cg.goodwill        = it->second.Goodwill();
            pd.relation_community.push_back(cg);
        }
    }

    // 2. Personal goodwill FROM NPCs toward the proxy.
    const u32 count = Level().Objects.o_count();
    for (u32 i = 0; i < count; ++i)
    {
        CObject* obj = Level().Objects.o_get_by_iterator(i);
        if (!obj) continue;
        CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
        if (!st || st->ID() == proxy_id) continue;

        const RELATION_DATA* rel =
            RELATION_REGISTRY::relation_registry().registry().objects_ptr(st->ID());
        if (!rel) continue;
        auto pit = rel->personal.find(proxy_id);
        if (pit != rel->personal.end() && pit->second.Goodwill() != 0)
        {
            PeerRelationEntry entry;
            entry.npc_id   = st->ID();
            entry.goodwill = pit->second.Goodwill();
            pd.relation_personal.push_back(entry);
            if (pd.relation_personal.size() >= 128) break;
        }
    }

    // Not rank/rep: the proxy holds only a seed value; PEER_PROGRESS keeps PeerDb current.

    Msg("[xrRazom] snapshot_proxy_relations id=%u: community=%u personal=%u",
        proxy_id, pd.relation_community.size(), pd.relation_personal.size());
}

void xrr_restore_proxy_relations(u16 new_proxy_id, const PeerPlayerData& pd)
{
    {
        GoodwillApplyScope apply;
        for (const auto& cg : pd.relation_community)
        {
            RELATION_REGISTRY().SetCommunityGoodwill(
                static_cast<CHARACTER_COMMUNITY_INDEX>(cg.community_index),
                new_proxy_id, cg.goodwill);
        }
    }

    u32 restored = 0;
    for (const auto& pe : pd.relation_personal)
    {
        CObject* npc = Level().Objects.net_Find(pe.npc_id);
        if (npc)
        {
            RELATION_REGISTRY().SetGoodwill(pe.npc_id, new_proxy_id, pe.goodwill);
            ++restored;
        }
    }
    Msg("[xrRazom] restore_proxy_relations id=%u: community=%u personal=%u/%u",
        new_proxy_id, pd.relation_community.size(), restored, pd.relation_personal.size());
}

// [rel-dbg] host-side relation diagnostics

static XrrHost* rel_dbg_host()
{
    return xrr_setting(XRR_SET_DEBUG_RELATIONS) ? xrr_host() : nullptr;
}

void xrr_debug_log_npc_attitude(u16 npc_id, u16 proxy_id)
{
    if (!rel_dbg_host()) return;

    // Once per (npc, proxy) per 30 s — an attacking NPC lands hits continuously.
    static xr_map<u32, u32> s_last;
    const u32 key = (u32(npc_id) << 16) | proxy_id;
    const u32 now = Device.dwTimeGlobal;
    auto lit = s_last.find(key);
    if (lit != s_last.end() && now - lit->second < 30000) return;
    s_last[key] = now;

    CInventoryOwner* npc_io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(npc_id));
    CInventoryOwner* prx_io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(proxy_id));
    if (!npc_io || !prx_io) return;

    const int personal = RELATION_REGISTRY().GetGoodwill(npc_id, proxy_id); // incl. actor-inherit fallback
    bool explicit_entry = false;
    if (const RELATION_DATA* rel =
            RELATION_REGISTRY::relation_registry().registry().objects_ptr(npc_id))
        explicit_entry = rel->personal.find(proxy_id) != rel->personal.end();

    const int comm_gw  = RELATION_REGISTRY().GetCommunityGoodwill(npc_io->Community(), proxy_id);
    const int c2c      = RELATION_REGISTRY().GetCommunityRelation(npc_io->Community(), prx_io->Community());
    const int attitude = RELATION_REGISTRY().GetAttitude(npc_io, prx_io);

    Msg("[xrRazom][rel-dbg] npc %u (%s '%s') -> proxy %u (%s): attitude=%d "
        "[personal=%d(%s) commGW=%d c2c=%d rank+rep=%d]",
        npc_id, npc_io->CharacterInfo().Community().id().c_str(), npc_io->Name(),
        proxy_id, prx_io->CharacterInfo().Community().id().c_str(),
        attitude, personal, explicit_entry ? "explicit" : "fallback",
        comm_gw, c2c, attitude - personal - comm_gw - c2c);
}

void xrr_debug_goodwill_write(u16 from, u16 to, int goodwill, const char* src)
{
    XrrHost* host = rel_dbg_host();
    if (!host) return;

    // Negative writes toward the actor too: the proxy fallback inherits them.
    const bool to_dummy = host->net.dummies().is_dummy(to);
    bool neg_to_actor = false;
    if (!to_dummy && goodwill < 0)
    {
        CActor* actor = Actor();
        neg_to_actor = actor && actor->ID() == to;
    }
    if (!to_dummy && !neg_to_actor) return;

    // Skip no-op rewrites (the disguise evaluator re-pins ally goodwill ~4 Hz).
    if (const RELATION_DATA* rel =
            RELATION_REGISTRY::relation_registry().registry().objects_ptr(from))
    {
        auto it = rel->personal.find(to);
        if (it != rel->personal.end() && it->second.Goodwill() == goodwill) return;
    }
    Msg("[xrRazom][rel-dbg] %s: %u -> %s %u gw=%d",
        src, from, to_dummy ? "proxy" : "actor", to, goodwill);
}

// Community goodwill toward a player: a write toward the host actor is shared
// with every peer unless own; one toward a peer's actor goes up as PEER_GOODWILL.

void xrr_change_goodwill_enter() { ++s_change_depth; }
void xrr_change_goodwill_leave() { --s_change_depth; }

void xrr_own_goodwill_enter() { ++s_own_depth; }
void xrr_own_goodwill_leave() { --s_own_depth; }

static void write_community_goodwill(int community, u16 to, s32 value, bool is_delta)
{
    if (is_delta)
        RELATION_REGISTRY().ChangeCommunityGoodwill(community, to, value);
    else
        RELATION_REGISTRY().SetCommunityGoodwill(community, to, value);
}

// The saved copy bypasses the engine setter, so it clamps per write as the setter
// does — clamping once at restore would turn +3500 then -600 into 2900, not 2400.
static void write_saved_community_goodwill(PeerPlayerData& pd, int community, s32 value, bool is_delta)
{
    static Ivector2 gw_limits = pSettings->r_ivector2(ACTIONS_POINTS_SECT, "community_goodwill_limits");

    PeerCommunityGoodwill* entry = nullptr;
    for (PeerCommunityGoodwill& cg : pd.relation_community)
        if (cg.community_index == community) { entry = &cg; break; }
    if (!entry)
    {
        pd.relation_community.push_back({ static_cast<u8>(community), NEUTRAL_GOODWILL });
        entry = &pd.relation_community.back();
    }

    s32 gw = is_delta ? entry->goodwill + value : value;
    clamp(gw, gw_limits.x, gw_limits.y);
    entry->goodwill = gw;
}

enum class PeerApplied { NONE, AVATAR, SAVED_ROW };

static void host_request_relation_sync(XrrHost& host, u16 proxy_id);

// Present needs the live object too: a registered id can be stale after a QuickLoad.
static PeerApplied apply_to_peer(XrrHost& host, u64 netid, pcstr nickname,
                                 int community, s32 value, bool is_delta)
{
    GoodwillApplyScope apply;
    const u16 hid = host.net.dummies().avatar_id(netid);
    if (hid != u16(-1) && Level().Objects.net_Find(hid))
    {
        write_community_goodwill(community, hid, value, is_delta);
        host_request_relation_sync(host, hid);
        return PeerApplied::AVATAR;
    }
    if (PeerPlayerData* pd = host.net.peer_db().find(nickname))
    {
        write_saved_community_goodwill(*pd, community, value, is_delta);
        return PeerApplied::SAVED_ROW;
    }
    return PeerApplied::NONE;
}

// Connected peers only: a disconnected peer's saved row is left alone.
static void share_with_peers(XrrHost& host, int community, s32 value, bool is_delta)
{
    u32 avatars = 0, saved = 0;
    for (const auto& peer : host.net.get_player_manager()->peers())
    {
        switch (apply_to_peer(host, peer.netid, peer.nickname.c_str(), community, value, is_delta))
        {
        case PeerApplied::AVATAR:    ++avatars; break;
        case PeerApplied::SAVED_ROW: ++saved;   break;
        case PeerApplied::NONE:                 break;
        }
    }
    if (avatars || saved)
        Msg("[xrRazom][goodwill] shared: %u avatar(s), %u saved row(s)", avatars, saved);
}

// Condlist effects run on both machines; the peer's copy is a replay of what the
// host applies itself. Only a boolean true counts — the script seeds it false.
static bool in_condlist_replay()
{
    lua_State* L = ai().script_engine().lua();
    if (!L) return false;
    lua_getglobal(L, "xrr_in_condlist_effects");
    const bool value = lua_type(L, -1) == LUA_TBOOLEAN && lua_toboolean(L, -1);
    lua_pop(L, 1);
    return value;
}

static void log_lua_traceback()
{
    lua_State* L = ai().script_engine().lua();
    lua_Debug ar;
    if (!L || !lua_getstack(L, 0, &ar)) return;

    luaL_traceback(L, L, nullptr, 0);
    // One Msg per line: Msg formats into a 2 KB buffer, a deep stack overflows it.
    for (const char* cursor = lua_tostring(L, -1); cursor && *cursor; )
    {
        const char* nl = strchr(cursor, '\n');
        Msg("[xrRazom][goodwill]   %.*s", nl ? (int)(nl - cursor) : (int)xr_strlen(cursor), cursor);
        cursor = nl ? nl + 1 : nullptr;
    }
    lua_pop(L, 1);
}

static void host_on_actor_goodwill(XrrHost& host, int community, pcstr comm_id,
                                   int value, bool is_delta, bool own)
{
    Msg("[xrRazom][goodwill] %s %d %s -> host actor, %s",
        is_delta ? "delta" : "set", value, comm_id, own ? "own" : "shared");
    if (!own)
        share_with_peers(host, community, value, is_delta);
}

static void peer_on_actor_goodwill(XrrPeer& peer, int community, pcstr comm_id,
                                   int value, bool is_delta, bool own)
{
    if (s_apply_depth > 0) return;
    const char* verdict;
    if (in_condlist_replay())
        verdict = "condlist replay, not forwarded";
    else
    {
        const u8 kind_bits = (is_delta ? 0 : GW_KIND_SET) | (own ? GW_KIND_OWN : 0);
        if (!peer.net.send_peer_goodwill(static_cast<u8>(community), kind_bits, value))
            verdict = "world not live, not forwarded";
        else
            verdict = own ? "forwarded own" : "forwarded shared";
    }
    Msg("[xrRazom][goodwill] %s %d %s -> actor, %s",
        is_delta ? "delta" : "set", value, comm_id, verdict);
}

void xrr_on_community_goodwill_written(int community, u16 to, int value, bool is_delta)
{
    if (!is_delta && s_change_depth > 0) return;
    if (is_delta && value == 0) return;

    XrrHost* host = xrr_host();
    XrrPeer* peer = host ? nullptr : xrr_peer();
    if ((!host && !peer) || !g_pGameLevel) return;
    if (community < 0 || community > CHARACTER_COMMUNITY::GetMaxIndex()) return;

    CHARACTER_COMMUNITY comm;
    comm.set(static_cast<CHARACTER_COMMUNITY_INDEX>(community));
    const bool own = s_own_depth > 0;

    XrrNetManager& net = host ? host->net : peer->net;
    if (net.dummies().is_dummy(to))
    {
        if (s_apply_depth > 0) return;
        Msg("[xrRazom][goodwill] %s %d %s -> avatar %u (own-scope=%d)",
            is_delta ? "delta" : "set", value, comm.id().c_str(), to, (int)own);
        log_lua_traceback();
        return;
    }

    CActor* actor = Actor();
    if (!actor || actor->ID() != to) return;

    if (host)
        host_on_actor_goodwill(*host, community, comm.id().c_str(), value, is_delta, own);
    else
        peer_on_actor_goodwill(*peer, community, comm.id().c_str(), value, is_delta, own);
}

// Shared goes onto the host actor, whose hook re-shares it to every peer, sender included.
void xrr_handle_peer_goodwill(XrrUp& up)
{
    if (!g_pGameLevel) return;

    XrrHost& host = up.host;
    XrrReader& rd = up.rd;
    const u64 netid = up.sender;
    const xr_string nick = host.net.get_player_manager()->peer_nickname(netid);
    CActor* actor = Actor();

    const u8 count = rd.r_u8();
    for (u8 i = 0; i < count && rd.good(); ++i)
    {
        const u8  community = rd.r_u8();
        const u8  kind      = rd.r_u8();
        const s32 value     = rd.r_s32();
        if (community > CHARACTER_COMMUNITY::GetMaxIndex()) continue;

        const bool is_delta = !(kind & GW_KIND_SET);
        const char* outcome;
        if (kind & GW_KIND_OWN)
        {
            switch (apply_to_peer(host, netid, nick.c_str(), community, value, is_delta))
            {
            case PeerApplied::AVATAR:    outcome = "own, avatar";          break;
            case PeerApplied::SAVED_ROW: outcome = "own, saved row";       break;
            default:                     outcome = "own, dropped (no row)"; break;
            }
        }
        else if (actor)
        {
            write_community_goodwill(community, actor->ID(), value, is_delta);
            outcome = "shared";
        }
        else
            outcome = "dropped, no actor";

        Msg("[xrRazom][goodwill] PEER_GOODWILL from '%s': %s %d community %u, %s",
            nick.c_str(), is_delta ? "delta" : "set", value, community, outcome);
    }
}

// Personal-goodwill fallback: a proxy inherits the actor's quest relations.
// Reads the raw registry map — never calls GetGoodwill — so there is no recursion.
bool xrr_proxy_goodwill_fallback(u16 from, u16 to, int& goodwill)
{
    if (!xrr_is_player_dummy(to)) return false;

    CActor* actor = Actor();
    if (!actor || from == actor->ID()) return false;

    const RELATION_DATA* rel =
        RELATION_REGISTRY::relation_registry().registry().objects_ptr(from);
    if (!rel) return false;

    auto it = rel->personal.find(actor->ID());
    if (it == rel->personal.end()) return false;

    int gw = it->second.Goodwill();

    // Rebase: actor entries are often ForceSetGoodwill offsets baked against the
    // actor's community overlay. Only that community-goodwill term is swapped.
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        // Live-first with a CSE fallback: RELATION_SYNC can run inside spawn
        // frames before the client CObject exists.
        CHARACTER_COMMUNITY_INDEX comm = NO_COMMUNITY_INDEX;
        if (g_pGameLevel)
            if (CInventoryOwner* io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(from)))
                comm = io->Community();
        if (comm == NO_COMMUNITY_INDEX)
            if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(alife->objects().object(from, true)))
                comm = trader->Community();

        if (comm != NO_COMMUNITY_INDEX)
            gw += RELATION_REGISTRY().GetCommunityGoodwill(comm, actor->ID())
                - RELATION_REGISTRY().GetCommunityGoodwill(comm, to);
    }

    goodwill = gw;
    return true;
}

static void host_send_relation_sync(XrrHost& host, u16 proxy_id)
{
    u64 peer_netid = host.net.dummies().peer_netid(proxy_id);
    if (peer_netid == 0) return;

    // Every community, 0 where the avatar has no entry: the peer sets each one, so
    // a stale local entry is overwritten. There is no communities-only clear.
    const int n_comm = CHARACTER_COMMUNITY::GetMaxIndex() + 1;

    XrrWriter writer;
    writer.w_u8(static_cast<u8>(n_comm));
    for (int i = 0; i < n_comm; ++i)
    {
        writer.w_u8(static_cast<u8>(i));
        writer.w_s32(RELATION_REGISTRY().GetCommunityGoodwill(i, proxy_id));
    }

    // Community goodwill is sympathy-gated to 0 and mirrors never run the hit
    // cascade, so personal goodwill is the only way aggro reaches the peer.
    u16 pers_count = 0;
    const size_t pers_pos = writer.buf.size();
    writer.w_u16(0); // placeholder

    if (g_pGameLevel)
    {
        const u32 count = Level().Objects.o_count();
        for (u32 i = 0; i < count && pers_count < 128; ++i)
        {
            CObject* obj = Level().Objects.o_get_by_iterator(i);
            if (!obj) continue;
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
            if (!st || st->ID() == proxy_id) continue;

            // Effective goodwill (GetGoodwill), not the raw map entry, so the
            // actor-inherited fallback reaches the peer's crosshair too.
            const CHARACTER_GOODWILL gw = RELATION_REGISTRY().GetGoodwill(st->ID(), proxy_id);
            if (gw == 0) continue;

            writer.w_u16(st->ID());
            writer.w_s32(gw);
            ++pers_count;
        }
    }
    memcpy(&writer.buf[pers_pos], &pers_count, sizeof(u16));

    host.net.send_rpc_to(peer_netid, XrrMsgType::RELATION_SYNC, writer.buf);
}

void xrr_send_relation_sync(u16 proxy_id)
{
    if (XrrHost* host = xrr_host())
        host_send_relation_sync(*host, proxy_id);
}

namespace
{
    constexpr u32 REL_SYNC_WINDOW_MS = 250;

    struct RelSyncSlot
    {
        u16  proxy_id;
        u32  window_end_tg;
        bool dirty;
    };

    // The throttle slots are keyed by the session's proxy ids.
    struct RelationSessionState
    {
        xr_vector<RelSyncSlot> slots;
    };
    XrrPerSession<RelationSessionState> s_session;
}

// The slots advance on every machine; only a host sends.
static bool relation_sync_leading_edge(u16 proxy_id)
{
    const u32 tg = Device.dwTimeGlobal;
    xr_vector<RelSyncSlot>& slots = s_session->slots;
    for (RelSyncSlot& slot : slots)
    {
        if (slot.proxy_id != proxy_id) continue;
        if (tg >= slot.window_end_tg)
        {
            slot.window_end_tg = tg + REL_SYNC_WINDOW_MS;
            slot.dirty = false;
            return true;
        }
        slot.dirty = true;
        return false;
    }
    slots.push_back({ proxy_id, tg + REL_SYNC_WINDOW_MS, false });
    return true;
}

static void host_request_relation_sync(XrrHost& host, u16 proxy_id)
{
    if (relation_sync_leading_edge(proxy_id))
        host_send_relation_sync(host, proxy_id);
}

void xrr_request_relation_sync(u16 proxy_id)
{
    if (!relation_sync_leading_edge(proxy_id)) return;
    if (XrrHost* host = xrr_host())
        host_send_relation_sync(*host, proxy_id);
}

void xrr_relation_sync_flush_tick(XrrHost& host)
{
    xr_vector<RelSyncSlot>& slots = s_session->slots;
    if (slots.empty()) return;
    const u32 tg = Device.dwTimeGlobal;
    for (auto it = slots.begin(); it != slots.end(); )
    {
        if (tg < it->window_end_tg) { ++it; continue; }
        if (it->dirty)
        {
            it->dirty = false;
            it->window_end_tg = tg + REL_SYNC_WINDOW_MS;
            host_send_relation_sync(host, it->proxy_id);
            ++it;
        }
        else
            it = slots.erase(it);   // idle slot — released proxy ids must not pile up
    }
}

// Sent even at goodwill 0: the peer's per-id cache survives mirror
// offline/online cycles, so a zero must overwrite a stale value.
static void host_send_npc_goodwill_on_online(XrrHost& host, u16 npc_id)
{
    for (const auto& peer : host.net.get_player_manager()->peers())
    {
        const u16 proxy_id = host.net.dummies().avatar_id(peer.netid);
        if (proxy_id == u16(-1)) continue;

        const CHARACTER_GOODWILL gw =
            RELATION_REGISTRY().GetGoodwill(npc_id, proxy_id);

        XrrWriter writer;
        writer.w_u8(0);      // no community entries
        writer.w_u16(1);     // one personal entry
        writer.w_u16(npc_id);
        writer.w_s32(gw);
        host.net.send_rpc_to(peer.netid, XrrMsgType::RELATION_SYNC, writer.buf);
    }
}

void xrr_send_npc_goodwill_on_online(u16 npc_id)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;
    host_send_npc_goodwill_on_online(*host, npc_id);
}

// The c2c matrix is runtime-mutable, so a peer starting from ltx defaults diverges.
void xrr_send_community_relations_snapshot(u64 peer_netid)
{
    XrrHost* host = xrr_host();
    if (!host) return;

    const int count = CHARACTER_COMMUNITY::GetMaxIndex() + 1;
    if (count <= 0 || count > 255) return;

    XrrWriter writer;
    writer.w_u8(0);   // sub-action: full snapshot
    writer.w_u8(static_cast<u8>(count));
    for (int i = 0; i < count; ++i)
        for (int to_index = 0; to_index < count; ++to_index)
            writer.w_s32(RELATION_REGISTRY().GetCommunityRelation(i, to_index));
    host->net.send_rpc_to(peer_netid, XrrMsgType::COMMUNITY_RELATIONS, writer.buf);
    Msg("[xrRazom] community-relations snapshot: %d communities -> peer %llu", count, peer_netid);
}

// The peer applying an inbound sync also lands here (its apply calls
// SetCommunityRelation); the host gate kills the echo.
void xrr_on_community_relation_set(int from, int to, int goodwill)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;

    // Called BEFORE the write — GetCommunityRelation still returns the old value,
    // so the no-op dedup works. Bounds first: this hook reads the table, and a
    // bad index must fail in the vanilla writer, not here.
    const int count = CHARACTER_COMMUNITY::GetMaxIndex() + 1;
    if (from < 0 || from >= count || to < 0 || to >= count) return;
    if (RELATION_REGISTRY().GetCommunityRelation(from, to) == goodwill) return;

    XrrWriter writer;
    writer.w_u8(1);   // sub-action: single delta
    writer.w_u8(static_cast<u8>(from));
    writer.w_u8(static_cast<u8>(to));
    writer.w_s32(goodwill);
    host->net.send_rpc_all(XrrMsgType::COMMUNITY_RELATIONS, writer.buf);
    Msg("[xrRazom] community-relation delta: %d -> %d gw=%d", from, to, goodwill);
}

void xrr_handle_community_relations(XrrReader& rd)
{
    const int n_local = CHARACTER_COMMUNITY::GetMaxIndex() + 1;
    const u8 sub = rd.r_u8();
    if (sub == 0)
    {
        // The config fingerprint guarantees n_wire == n_local; the bounds guard
        // is malformed-payload hygiene, not a compatibility layer.
        const int n_wire = rd.r_u8();
        u32 applied = 0;
        for (int i = 0; i < n_wire && rd.good(); ++i)
            for (int to_index = 0; to_index < n_wire; ++to_index)
            {
                const s32 value = rd.r_s32();
                if (i < n_local && to_index < n_local
                    && RELATION_REGISTRY().GetCommunityRelation(i, to_index) != value)
                {
                    RELATION_REGISTRY().SetCommunityRelation(i, to_index, value);
                    ++applied;
                }
            }
        Msg("[xrRazom] community-relations snapshot applied: %d communities, %u entries changed",
            n_wire, applied);
    }
    else if (sub == 1)
    {
        const u8  from = rd.r_u8();
        const u8  to   = rd.r_u8();
        const s32 value    = rd.r_s32();
        if (from < n_local && to < n_local)
            RELATION_REGISTRY().SetCommunityRelation(from, to, value);
    }
}

// NPC_COMMUNITY_CHANGE: mid-session NPC faction swap -> peer mirrors
void xrr_on_npc_community_change(u16 npc_id, pcstr bare_community)
{
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;
    if (!bare_community || !bare_community[0]) return;
    if (host->net.dummies().is_dummy(npc_id)) return;   // disguise channel owns proxies
    if (!g_pGameLevel) return;
    if (!smart_cast<CAI_Stalker*>(Level().Objects.net_Find(npc_id))) return;  // excludes the actor too

    XrrWriter writer;
    writer.w_u16(npc_id);
    writer.w_str(bare_community);
    host->net.send_rpc_all(XrrMsgType::NPC_COMMUNITY_CHANGE, writer.buf);
    Msg("[xrRazom] npc community change: id=%u -> %s", npc_id, bare_community);

    // The scripts that swap a community pair it with set_relation toward the
    // actor (agent-rescue join) — refresh the proxies' inherited view too.
    host_send_npc_goodwill_on_online(*host, npc_id);
}

void xrr_handle_npc_community_change(XrrReader& rd)
{
    const u16  npc_id = rd.r_u16();
    XrrStrView comm   = rd.r_str();
    const xr_string bare(comm.ptr, comm.len);
    if (bare.empty()) return;

    // Unknown here (peer on another level / never mirrored): nothing to update —
    // a future mirror spawn carries the live community in its spawn entry.
    if (!xrr_host_creature_at(npc_id)) return;

    CHARACTER_COMMUNITY community;
    community.set(bare.c_str());
    if (community.index() < 0) return;

    // Live mirror: the same apply SetCharacterCommunity does (community + team).
    if (g_pGameLevel)
    {
        CObject*         obj  = Level().Objects.net_Find(npc_id);
        CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj);
        CEntity*         ent  = smart_cast<CEntity*>(obj);
        if (iown && ent)
        {
            iown->SetCommunity(community.index());
            ent->ChangeTeam(community.team(), ent->g_Squad(), ent->g_Group());
        }
    }

    // Mirror CSE (kept across distance-offline): seed so a re-online keeps it.
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        CSE_Abstract* se = alife->objects().object(npc_id, true);
        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
            trader->m_community_index = community.index();
        if (auto* creature = smart_cast<CSE_ALifeCreatureAbstract*>(se))
            creature->s_team = community.team();
    }
    Msg("[xrRazom] npc community change applied: id=%u -> %s", npc_id, bare.c_str());
}

void xrr_handle_relation_sync(XrrDown& down)
{
    XrrReader& rd = down.rd;
    u8 comm_count = rd.r_u8();

    CActor* actor = Actor();
    u16 actor_id = actor ? actor->ID() : u16(-1);

    {
        GoodwillApplyScope apply;
        for (u8 i = 0; i < comm_count; ++i)
        {
            u8  cidx = rd.r_u8();
            s32 gw   = rd.r_s32();
            if (actor)
            {
                RELATION_REGISTRY().SetCommunityGoodwill(
                    static_cast<CHARACTER_COMMUNITY_INDEX>(cidx), actor_id, gw);
            }
        }
    }

    // Host-authoritative npc->proxy relation, applied as mirror->actor.
    u16 pers_count = rd.r_u16();
    for (u16 i = 0; i < pers_count; ++i)
    {
        u16 npc_id = rd.r_u16();
        s32 gw     = rd.r_s32();
        down.peer.net.mirrors().set_actor_goodwill(npc_id, gw);
    }
}

static bool community_relation(pcstr first, pcstr second, CHARACTER_GOODWILL& out)
{
    if (!first || !first[0] || !second || !second[0]) return false;
    if (std::strcmp(first, "none") == 0 || std::strcmp(second, "none") == 0) return false;
    CHARACTER_COMMUNITY ca; ca.set(first);
    CHARACTER_COMMUNITY cb; cb.set(second);
    if (ca.index() < 0 || cb.index() < 0) return false;
    out = RELATION_REGISTRY().GetCommunityRelation(ca.index(), cb.index());
    return true;
}

bool xrr_factions_enemies(pcstr first, pcstr second)
{
    CHARACTER_GOODWILL rel;
    return community_relation(first, second, rel) && rel <= XRR_FACTION_ENEMIES;
}

bool xrr_factions_friends(pcstr first, pcstr second)
{
    CHARACTER_GOODWILL rel;
    return community_relation(first, second, rel) && rel >= XRR_FACTION_FRIENDS;
}
