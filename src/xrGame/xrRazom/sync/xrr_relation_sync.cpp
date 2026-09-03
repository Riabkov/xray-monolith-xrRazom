#include "stdafx.h"
#include "pch_script.h"
#include "xrr_relation_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"      // xrr_is_player_dummy / xrr_proxy_goodwill_fallback
#include "../core/xrr_lua_call.h"
#include "../player/xrr_player_manager.h"
#include "../ai/xrr_ai_broadcast.h"         // alive-NPC registry (disguise evaluator walk)
#include "../player/xrr_peer_db.h"
#include "../player/xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "entity.h"               // CEntity::ChangeTeam / g_Squad / g_Group (disguise apply)
#include "InventoryOwner.h"
#include "relation_registry.h"
#include "alife_registry_wrappers.h"
#include "relation_registry_defs.h"
#include "character_community.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "alife_graph_registry_inline.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "ai/stalker/ai_stalker.h"          // CAI_Stalker (personal-goodwill walk)
#include "../../xrEngine/xr_object_list.h"  // Level().Objects walk
#include "memory_manager.h"                  // disguise v2 evaluator: NPC vision + enemy pick
#include "visual_memory_manager.h"
#include "enemy_manager.h"
#include "script_engine.h"                   // ai().script_engine().lua() — expose-penalty callout
#include "character_info.h"                  // CCharacterInfo::Community() (NPC community read)
#include <map>                               // s_local_peer_vars

// ── Host-side: snapshot / restore a proxy's relations across its lifetime ─────
// Persisted into PeerPlayerData on release/save and re-applied on the recreated
// proxy on spawn, so a peer's earned goodwill survives level transitions and saves.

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
            // Capture POSITIVE (quest-earned) goodwill only — the overlay is never
            // negative (enemy hostility is community_to_community's job, the -2000
            // base matrix), mirroring the host actor. Persist is also guarded in
            // XrrPeerDb::save for peers not re-snapshotted.
            if (it->second.Goodwill() > 0)
            {
                PeerCommunityGoodwill cg;
                cg.community_index = static_cast<u8>(it->first);
                cg.goodwill        = it->second.Goodwill();
                pd.relation_community.push_back(cg);
            }
        }
    }

    // 2. Personal goodwill FROM NPCs toward the proxy.
    const u32 n = Level().Objects.o_count();
    for (u32 i = 0; i < n; ++i)
    {
        CObject* o = Level().Objects.o_get_by_iterator(i);
        if (!o) continue;
        CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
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

    // Reputation/rank are NOT snapshotted here — they are peer-authored and kept
    // current in PeerDb by the PEER_PROGRESS report handler. The proxy only holds
    // a seed value, which could lag the peer's live total or drift from the engine
    // combat cascade, so reading it back would persist a stale number.

    Msg("[xrRazom] snapshot_proxy_relations id=%u: community=%u personal=%u",
        proxy_id, pd.relation_community.size(), pd.relation_personal.size());
}

void xrr_restore_proxy_relations(u16 new_proxy_id, const PeerPlayerData& pd)
{
    // 1. Restore community goodwill toward the new proxy ID. Skip any negative entry
    //    left in a legacy (pre-clamp) sidecar so a fresh proxy comes up matching the
    //    host's own state (enemy factions at 0, hostility from community_to_community).
    //    Combined with the snapshot >0 guard, this self-heals existing corrupted saves.
    for (const auto& cg : pd.relation_community)
    {
        if (cg.goodwill <= 0) continue;
        RELATION_REGISTRY().SetCommunityGoodwill(
            static_cast<CHARACTER_COMMUNITY_INDEX>(cg.community_index),
            new_proxy_id, cg.goodwill);
    }

    // 2. Restore personal goodwill from NPCs that are still online.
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

// ── [rel-dbg] host-side relation diagnostics ─────────────────────────────────

static bool rel_dbg_active(XrrNetManager*& mgr)
{
    mgr = XrrNetManager::get();
    return mgr && mgr->is_host() && mgr->is_session_active();
}

void xrr_debug_log_npc_attitude(u16 npc_id, u16 proxy_id)
{
    XrrNetManager* mgr;
    if (!rel_dbg_active(mgr)) return;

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
    XrrNetManager* mgr;
    if (!rel_dbg_active(mgr)) return;

    // Writes toward a proxy (any value), plus NEGATIVE writes toward the actor —
    // the proxy fallback inherits actor entries raw, so a negative actor entry
    // (typically a ForceSetGoodwill offset) is a future proxy-hostility source.
    const bool to_dummy = mgr->is_player_dummy_local(to);
    bool neg_to_actor = false;
    if (!to_dummy && goodwill < 0)
    {
        CActor* a = Actor();
        neg_to_actor = a && a->ID() == to;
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

void xrr_debug_community_goodwill_write(int from_community, u16 to, int goodwill, const char* src)
{
    XrrNetManager* mgr;
    if (!rel_dbg_active(mgr)) return;
    if (!mgr->is_player_dummy_local(to)) return;

    if (const RELATION_DATA* rel =
            RELATION_REGISTRY::relation_registry().registry().objects_ptr(to))
    {
        auto it = rel->communities.find(static_cast<CHARACTER_COMMUNITY_INDEX>(from_community));
        if (it != rel->communities.end() && it->second.Goodwill() == goodwill) return;
    }
    Msg("[xrRazom][rel-dbg] %s: community %d -> proxy %u gw=%d", src, from_community, to, goodwill);
}

// ── Personal-goodwill fallback: a proxy inherits the actor's quest relations ──
// Bridge function, called from RELATION_REGISTRY::GetGoodwill when no explicit
// from→to personal entry exists (see xrr_engine_bridge.h for the full rationale).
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

    // Rebase the inherited entry: actor entries are routinely ForceSetGoodwill
    // OFFSETS baked against the actor's own community overlay, so raw hand-off to
    // the proxy's overlay can cross the enemy threshold. Only the community-
    // GOODWILL term is swapped — c2c stays evaluated against the proxy's own faction.
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        // Live-first with a CSE fallback: RELATION_SYNC sends can run inside spawn
        // frames before the client CObject exists, and a net_Find-only rebase
        // degraded to the raw value there (peer crosshair red over friendly NPCs).
        // GetCommunityGoodwill never calls GetGoodwill — no recursion here.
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

// ── Host-side: send relation state to the owning peer ────────────────────────

void xrr_send_relation_sync(u16 proxy_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u64 peer_netid = mgr->player_dummy_peer_netid(proxy_id);
    if (peer_netid == 0) return;

    // Collect community goodwill entries toward this proxy.
    const RELATION_DATA* proxy_rel =
        RELATION_REGISTRY::relation_registry().registry().objects_ptr(proxy_id);

    XrrWriter w;

    u8 comm_count = 0;
    const size_t count_pos = w.buf.size();
    w.w_u8(0); // placeholder

    if (proxy_rel)
    {
        for (auto it = proxy_rel->communities.begin();
             it != proxy_rel->communities.end() && comm_count < 255; ++it)
        {
            // Positive (quest-earned) goodwill only — never push a negative overlay to
            // the peer. Enemy hostility comes from community_to_community; a negative
            // overlay here is corruption that would read a disguised peer as hostile
            // to a faction the host stays neutral to.
            if (it->second.Goodwill() > 0)
            {
                w.w_u8(static_cast<u8>(it->first));
                w.w_s32(it->second.Goodwill());
                ++comm_count;
            }
        }
    }
    w.buf[count_pos] = comm_count;

    // Personal goodwill: community goodwill is sympathy-gated to 0 so it never
    // carries per-NPC aggro. Mirror NPCs never run the hit cascade locally
    // (CCustomMonster::Hit skips it for invulnerable mirrors), so without this the
    // peer's crosshair stays neutral over an NPC that is in fact shooting it.
    u16 pers_count = 0;
    const size_t pers_pos = w.buf.size();
    w.w_u16(0); // placeholder

    if (g_pGameLevel)
    {
        const u32 n = Level().Objects.o_count();
        for (u32 i = 0; i < n && pers_count < 128; ++i)
        {
            CObject* o = Level().Objects.o_get_by_iterator(i);
            if (!o) continue;
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
            if (!st || st->ID() == proxy_id) continue;

            // Effective goodwill (GetGoodwill), not the raw map entry — so the
            // actor-inherited fallback (xrr_proxy_goodwill_fallback) reaches the
            // peer too: quest NPCs force-set neutral to the actor show a neutral
            // crosshair over the peer's mirrors, matching the host's behaviour.
            const CHARACTER_GOODWILL gw = RELATION_REGISTRY().GetGoodwill(st->ID(), proxy_id);
            if (gw == 0) continue;

            w.w_u16(st->ID());
            w.w_s32(gw);
            ++pers_count;
        }
    }
    memcpy(&w.buf[pers_pos], &pers_count, sizeof(u16));

    mgr->send_rpc_to(peer_netid, XrrMsgType::RELATION_SYNC, w.buf);
}

// Per-hit RELATION_SYNC coalescing: full-auto fire lands one PEER_NPC_HIT per
// bullet, and each xrr_send_relation_sync is an O(Level().Objects) sweep. Leading
// edge sends immediately; further hits in the window just mark dirty for one
// coalesced flush. Join/quest call sites bypass this and must never be suppressed.
namespace
{
    constexpr u32 REL_SYNC_WINDOW_MS = 250;

    struct RelSyncSlot
    {
        u16  proxy_id;
        u32  window_end_tg;
        bool dirty;
    };
    xr_vector<RelSyncSlot> s_rel_sync_slots;
}

void xrr_request_relation_sync(u16 proxy_id)
{
    const u32 tg = Device.dwTimeGlobal;
    for (RelSyncSlot& s : s_rel_sync_slots)
    {
        if (s.proxy_id != proxy_id) continue;
        if (tg >= s.window_end_tg)
        {
            s.window_end_tg = tg + REL_SYNC_WINDOW_MS;
            s.dirty = false;
            xrr_send_relation_sync(proxy_id);
        }
        else
            s.dirty = true;
        return;
    }
    s_rel_sync_slots.push_back({ proxy_id, tg + REL_SYNC_WINDOW_MS, false });
    xrr_send_relation_sync(proxy_id);
}

void xrr_relation_sync_flush_tick()
{
    if (s_rel_sync_slots.empty()) return;
    const u32 tg = Device.dwTimeGlobal;
    for (auto it = s_rel_sync_slots.begin(); it != s_rel_sync_slots.end(); )
    {
        if (tg < it->window_end_tg) { ++it; continue; }
        if (it->dirty)
        {
            it->dirty = false;
            it->window_end_tg = tg + REL_SYNC_WINDOW_MS;
            xrr_send_relation_sync(it->proxy_id);
            ++it;
        }
        else
            it = s_rel_sync_slots.erase(it);   // idle slot — released proxy ids must not pile up
    }
}

// Host-side: crosshair parity for late-online NPCs. Reuses the RELATION_SYNC wire
// (comm_count=0 is valid). Sent even when goodwill is 0: the peer's per-id cache
// survives mirror offline/online cycles, so a zero must overwrite a stale non-zero
// from an earlier incarnation. GetGoodwill is effective value incl. actor-fallback.
void xrr_send_npc_goodwill_on_online(u16 npc_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->has_active_peers()) return;

    for (const auto& peer : mgr->get_player_manager()->peers())
    {
        const u32 proxy_id = mgr->player_dummy_host_id(peer.netid);
        if (proxy_id == 0) continue;

        const CHARACTER_GOODWILL gw =
            RELATION_REGISTRY().GetGoodwill(npc_id, static_cast<u16>(proxy_id));

        XrrWriter w;
        w.w_u8(0);      // no community entries
        w.w_u16(1);     // one personal entry
        w.w_u16(npc_id);
        w.w_s32(gw);
        mgr->send_rpc_to(peer.netid, XrrMsgType::RELATION_SYNC, w.buf);
    }
}

// COMMUNITY_RELATIONS: host -> peer c2c-matrix sync. The matrix is runtime-mutable
// (quests/goodwill thresholds call set_community_relation over a playthrough) and
// feeds every relation evaluation, so a joining peer starting from ltx defaults
// diverges — loners the host holds at ~0 showed red on a peer's stale -2000 row.

void xrr_send_community_relations_snapshot(u64 peer_netid)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    const int n = CHARACTER_COMMUNITY::GetMaxIndex() + 1;
    if (n <= 0 || n > 255) return;

    XrrWriter w;
    w.w_u8(0);   // sub-action: full snapshot
    w.w_u8(static_cast<u8>(n));
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j)
            w.w_s32(RELATION_REGISTRY().GetCommunityRelation(i, j));
    mgr->send_rpc_to(peer_netid, XrrMsgType::COMMUNITY_RELATIONS, w.buf);
    Msg("[xrRazom] community-relations snapshot: %d communities -> peer %llu", n, peer_netid);
}

// Bridge hook — see xrr_engine_bridge.h. The peer applying an inbound sync also
// lands here (its apply calls SetCommunityRelation); the is_host gate kills the echo.
void xrr_on_community_relation_set(int from, int to, int goodwill)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->has_active_peers()) return;

    // Called BEFORE the write — GetCommunityRelation still returns the old value,
    // so the no-op dedup works. Bounds first: this hook reads the table, and a
    // bad index must fail in the vanilla writer, not here.
    const int n = CHARACTER_COMMUNITY::GetMaxIndex() + 1;
    if (from < 0 || from >= n || to < 0 || to >= n) return;
    if (RELATION_REGISTRY().GetCommunityRelation(from, to) == goodwill) return;

    XrrWriter w;
    w.w_u8(1);   // sub-action: single delta
    w.w_u8(static_cast<u8>(from));
    w.w_u8(static_cast<u8>(to));
    w.w_s32(goodwill);
    mgr->send_rpc_all(XrrMsgType::COMMUNITY_RELATIONS, w.buf);
    Msg("[xrRazom] community-relation delta: %d -> %d gw=%d", from, to, goodwill);
}

void xrr_handle_community_relations(XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;   // host → peer only

    const int n_local = CHARACTER_COMMUNITY::GetMaxIndex() + 1;
    const u8 sub = rd.r_u8();
    if (sub == 0)
    {
        // Full snapshot. The config fingerprint guarantees identical ltx, so
        // n_wire == n_local in practice; the bounds guard is malformed-payload
        // hygiene, not a compatibility layer.
        const int n_wire = rd.r_u8();
        u32 applied = 0;
        for (int i = 0; i < n_wire && rd.good(); ++i)
            for (int j = 0; j < n_wire; ++j)
            {
                const s32 v = rd.r_s32();
                if (i < n_local && j < n_local
                    && RELATION_REGISTRY().GetCommunityRelation(i, j) != v)
                {
                    RELATION_REGISTRY().SetCommunityRelation(i, j, v);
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
        const s32 v    = rd.r_s32();
        if (from < n_local && to < n_local)
            RELATION_REGISTRY().SetCommunityRelation(from, to, v);
    }
}

// ── NPC_COMMUNITY_CHANGE: mid-session NPC faction swap → peer mirrors ────────

// Bridge hook — see xrr_engine_bridge.h.
void xrr_on_npc_community_change(u16 npc_id, pcstr bare_community)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->has_active_peers()) return;
    if (!bare_community || !bare_community[0]) return;
    if (mgr->is_player_dummy_local(npc_id)) return;   // disguise channel owns proxies
    if (!g_pGameLevel) return;
    if (!smart_cast<CAI_Stalker*>(Level().Objects.net_Find(npc_id))) return;  // excludes the actor too

    XrrWriter w;
    w.w_u16(npc_id);
    w.w_str(bare_community);
    mgr->send_rpc_all(XrrMsgType::NPC_COMMUNITY_CHANGE, w.buf);
    Msg("[xrRazom] npc community change: id=%u -> %s", npc_id, bare_community);

    // The scripts that swap a community pair it with set_relation toward the
    // actor (agent-rescue join) — refresh the proxies' inherited view too.
    xrr_send_npc_goodwill_on_online(npc_id);
}

void xrr_handle_npc_community_change(XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;   // host → peer only

    const u16  npc_id = rd.r_u16();
    XrrStrView comm   = rd.r_str();
    const xr_string bare(comm.ptr, comm.len);
    if (bare.empty()) return;

    // Unknown here (peer on another level / never mirrored): nothing to update —
    // a future mirror spawn carries the live community in its spawn entry.
    if (!mgr->mirrors().is_mirror_or_corpse(npc_id)) return;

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

// ── Peer-side: apply community goodwill to local actor ───────────────────────
// Goodwill only — rank/rep are owned by PEER_PROGRESS (peer-authored), so this
// can no longer clobber the dozen local rank/rep sources the host never sees.

void xrr_handle_relation_sync(XrrReader& rd)
{
    u8 comm_count = rd.r_u8();

    CActor* actor = Actor();
    u16 actor_id = actor ? actor->ID() : u16(-1);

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

    // Personal goodwill: host-authoritative npc->proxy relation applied as
    // mirror->actor so the crosshair matches the host. A pre-format sender omits
    // this section; XrrReader is EOF-safe so r_u16 reads 0 and the loop is skipped.
    // set_actor_goodwill caches by id and replays for a not-yet-online mirror.
    XrrNetManager* mgr = XrrNetManager::get();
    u16 pers_count = rd.r_u16();
    for (u16 i = 0; i < pers_count; ++i)
    {
        u16 npc_id = rd.r_u16();
        s32 gw     = rd.r_s32();
        if (mgr) mgr->mirrors().set_actor_goodwill(npc_id, gw);
    }
}

// ── Host-authoritative goodwill accumulation ─────────────────────────────────

static void apply_goodwill_blob_to_one_proxy(u16 proxy_id, pcstr gw_blob)
{
    // Format mirrors xrr_quest_reward.broadcast: "community:delta,community:delta".
    const char* p = gw_blob;
    while (p && *p)
    {
        const char* comma = strchr(p, ',');
        const char* end   = comma ? comma : (p + xr_strlen(p));

        const char* colon = p;
        while (colon < end && *colon != ':') ++colon;
        if (colon < end)
        {
            string128 comm;
            const size_t name_len = static_cast<size_t>(colon - p);
            if (name_len > 0 && name_len < sizeof(comm))
            {
                memcpy(comm, p, name_len);
                comm[name_len] = 0;

                const s32 delta = atoi(colon + 1);
                if (delta != 0)
                {
                    CHARACTER_COMMUNITY c;
                    c.set(comm);
                    RELATION_REGISTRY().ChangeCommunityGoodwill(c.index(), proxy_id, delta);
                }
            }
        }

        if (!comma) break;
        p = comma + 1;
    }

    xrr_send_relation_sync(proxy_id);
}

void xrr_proxy_apply_quest_goodwill(pcstr gw_blob)
{
    if (!gw_blob || !gw_blob[0]) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    for (u32 proxy_id : mgr->player_dummy_host_ids())
        apply_goodwill_blob_to_one_proxy(static_cast<u16>(proxy_id), gw_blob);
}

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
// driven from spawn_peer_proxy.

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
    if (!L) return;

    // Vanilla application (game_statistics.increment_rank/reputation) so tier
    // clamping and the "rank improved" PDA news behave exactly as for a local
    // gain; the peer's next PEER_PROGRESS report echoes the new total back.
    lua_pushnumber(L, static_cast<lua_Number>(rank_delta));
    lua_pushnumber(L, static_cast<lua_Number>(rep_delta));
    xrr_lua_call_safe(L, "OnProgressDelta", 2);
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

        const u32 proxy_id = mgr->player_dummy_host_id(netid);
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

// PEER_DISGUISE: apply a peer's disguise community onto its proxy. The disguise
// effect is just a community swap (vanilla gameplay_disguise.set_comm); NPCs then
// re-evaluate hostility through the relation system, but those NPCs run on the
// HOST against the proxy — so the host must mirror the swap onto it here.

void xrr_apply_disguise_community(u16 obj_id, pcstr bare_community)
{
    if (!bare_community || !bare_community[0]) return;

    CObject* obj = Level().Objects.net_Find(obj_id);
    CInventoryOwner* iown = smart_cast<CInventoryOwner*>(obj);
    CEntity*         ent  = smart_cast<CEntity*>(obj);
    if (!iown || !ent) return;

    // Proxies (like the actor) carry an "actor_<faction>" community; the peer reports
    // the bare name. Replicate SetCharacterCommunity (SetCommunity + ChangeTeam),
    // preserving the proxy's current squad/group.
    string128 full;
    strconcat(sizeof(full), full, "actor_", bare_community);

    CHARACTER_COMMUNITY community;
    community.set(full);
    if (community.index() < 0) return;

    iown->SetCommunity(community.index());
    ent->ChangeTeam(community.team(), ent->g_Squad(), ent->g_Group());
}

// Spawn-time counterpart of xrr_apply_disguise_community, for a proxy CSE not
// online yet: switch_online creates the client CObject asynchronously, so a
// live-entity apply from the spawn call stack always misses. Seeding
// m_community_index/s_team here lets net_Spawn pick the community up natively.
void xrr_seed_cse_community(CSE_Abstract* se, pcstr bare_community)
{
    if (!se || !bare_community || !bare_community[0]) return;

    auto* trader   = smart_cast<CSE_ALifeTraderAbstract*>(se);
    auto* creature = smart_cast<CSE_ALifeCreatureAbstract*>(se);
    if (!trader || !creature) return;

    string128 full;
    strconcat(sizeof(full), full, "actor_", bare_community);

    CHARACTER_COMMUNITY community;
    community.set(full);
    if (community.index() < 0) return;

    trader->m_community_index = community.index();
    creature->s_team          = community.team();
}

// Host-side handler. v1 is peer→host only (the sender above no-ops on the
// host), so this is only reached on the host with a peer `sender`.
void xrr_send_peer_disguise_report(XrrNetManager* mgr, pcstr community, bool is_disguised)
{
    if (mgr->is_host()) return;              // host disguise is native; v2 handles mirrors
    if (!mgr->is_connected_to_host()) return;

    XrrWriter w;
    w.w_u8(is_disguised ? 1 : 0);
    w.w_str(community ? community : "");
    mgr->send_to_host_reliable(XrrMsgType::PEER_DISGUISE, w.buf);
}

void xrr_handle_peer_disguise(XrrReader& rd, HSteamNetConnection sender)
{
    const u8   is_disguised = rd.r_u8();
    XrrStrView comm         = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u64 netid = 0;
    PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender, &netid);
    if (netid == 0) return;

    const xr_string bare(comm.ptr, comm.len);

    // Record runtime-only — NEVER write pd->faction (the persisted true faction).
    // Empty disguise_faction == not disguised; re-applied on the proxy's next spawn.
    if (pd)
        pd->disguise_faction = is_disguised ? bare : xr_string();

    // Apply onto the live proxy so the host-run NPCs around the peer re-evaluate it.
    const u32 proxy_id = mgr->player_dummy_host_id(netid);
    if (proxy_id != 0 && !bare.empty())
        xrr_apply_disguise_community(static_cast<u16>(proxy_id), bare.c_str());

    // Multi-peer cosmetic: relay to every OTHER peer so their local mirror of this peer
    // shows the same community (carries whatever arrived — disguise faction or, on revert,
    // the true faction). The host's own NPCs already reacted via the proxy apply above.
    xrr_send_disguise_mirror(mgr, netid, bare.c_str());
}

// PEER_FACTION_CHANGE: persist a peer's permanent true-faction change. Unlike a
// disguise (runtime-only), a true-faction change (vanilla set_actor_true_community)
// is permanent — it must update PeerPlayerData::faction so the proxy respawns
// from it after save/load or rejoin. The sidecar already serializes it here.

void xrr_send_peer_faction_change(XrrNetManager* mgr, pcstr community)
{
    if (mgr->is_host()) return;
    if (!mgr->is_connected_to_host()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    mgr->send_to_host_reliable(XrrMsgType::PEER_FACTION_CHANGE, w.buf);
}

void xrr_handle_peer_faction_change(XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView comm = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    u64 netid = 0;
    PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender, &netid);
    if (netid == 0) return;

    const xr_string bare(comm.ptr, comm.len);
    if (bare.empty()) return;
    if (!pd) return;

    if (pd->faction == bare) return;     // idempotent — peer seeds + may resend the same value
    pd->faction = bare;                  // PERSISTED true faction; proxy (re)spawns from this

    // Apply onto the live proxy + mirror to other peers only when the peer isn't
    // disguised right now — a disguise owns the live community until it reverts, and the
    // revert/expose path re-asserts pd->faction (now the new one). When not disguised the
    // disguise poller carries the same change too; this apply is idempotent.
    const u32 proxy_id = mgr->player_dummy_host_id(netid);
    if (proxy_id != 0 && pd->disguise_faction.empty())
    {
        xrr_apply_disguise_community(static_cast<u16>(proxy_id), bare.c_str());
        xrr_send_disguise_mirror(mgr, netid, bare.c_str());
    }
}

// HOST_FACTION_SET: peer applies a host-commanded true-faction change. The host
// redirects a DRX cf-task's faction change here so its own actor stays unchanged;
// Lua applies it via vanilla gameplay_disguise.update_default, and the peer's
// faction poll reports it back through the normal PEER_FACTION_CHANGE path.
void xrr_send_host_faction_set(XrrNetManager* mgr, HSteamNetConnection conn, pcstr community)
{
    if (!mgr->is_host()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    mgr->send_rpc_to_conn(conn, XrrMsgType::HOST_FACTION_SET, w.buf);
}

void xrr_handle_host_faction_set(XrrReader& rd, lua_State* L)
{
    XrrStrView comm = rd.r_str();
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnHostFactionSet", 1);
}

// Disguise v2: host-authoritative suspicion / exposure. The host evaluates
// vanilla's suspicion formula against each disguised proxy: awareness/distance/
// stay_time/best_enemy run host-side (Lua, xrr_patch_disguise) against the real
// NPCs; the actor-owned half (item_factor + spike) arrives via PEER_DISGUISE_INPUT.

static PeerPlayerData* peer_data_for_proxy(u32 proxy_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return nullptr;
    const u64 netid = mgr->player_dummy_peer_netid(proxy_id);
    if (netid == 0) return nullptr;
    const xr_string nick = mgr->get_player_manager()->peer_nickname(netid);
    return mgr->peer_db().find(nick.c_str());
}

void xrr_send_peer_disguise_input(XrrNetManager* mgr, u8 item_factor, u8 spike)
{
    if (mgr->is_host()) return;
    if (!mgr->is_connected_to_host()) return;

    XrrWriter w;
    w.w_u8(item_factor);
    w.w_u8(spike);
    mgr->send_to_host_unreliable(XrrMsgType::PEER_DISGUISE_INPUT, w.buf);
}

void xrr_handle_peer_disguise_input(XrrReader& rd, HSteamNetConnection sender)
{
    const u8 item_factor = rd.r_u8();
    const u8 spike       = rd.r_u8();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    if (PeerPlayerData* pd = xrr_peer_data_for_conn(mgr, sender))
    {
        pd->disguise_item_factor = item_factor;
        pd->disguise_spike       = spike;
        pd->disguise_input_seen  = true;   // evaluator gate: fresh inputs for this proxy incarnation
    }
}

void xrr_handle_disguise_expose(XrrReader& rd, lua_State* L)
{
    const u8   is_enem = rd.r_u8();
    const s32  rep_hit = rd.r_s32();
    XrrStrView comm    = rd.r_str();

    // Peer-side: run the local half of vanilla expose_actor (revert community, apply
    // the personal reputation hit, show the banner). Lua owns it because set_comm /
    // game_statistics / actor_menu are all Lua — no DLL→Lua→DLL loop (this is a pure
    // host→peer command, the callback does not call back into C++).
    lua_pushboolean(L, is_enem ? 1 : 0);
    lua_pushinteger(L, rep_hit);
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnDisguiseExpose", 3);
}

// Peer-side: seed/arm the local disguise state at (re)spawn. Lua owns the apply
// (gameplay_disguise.set_comm + the reporter arm live there); like DISGUISE_EXPOSE
// this is a pure host→peer command — the callback does not call back into C++.
void xrr_send_disguise_restore(XrrNetManager* mgr, u64 peer_netid, pcstr community)
{
    if (!mgr->is_host()) return;

    XrrWriter w;
    w.w_str(community ? community : "");
    mgr->send_rpc_to(peer_netid, XrrMsgType::DISGUISE_RESTORE, w.buf);
}

void xrr_handle_disguise_restore(XrrReader& rd, lua_State* L)
{
    XrrStrView comm = rd.r_str();
    lua_pushlstring(L, comm.ptr, comm.len);
    xrr_lua_call_safe(L, "OnDisguiseRestore", 1);
}

const char* xrr_proxy_disguise_faction(u32 proxy_id)
{
    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    return (pd && !pd->disguise_faction.empty()) ? pd->disguise_faction.c_str() : "";
}

const char* xrr_proxy_true_faction(u32 proxy_id)
{
    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    return (pd && !pd->faction.empty()) ? pd->faction.c_str() : "";
}

u8 xrr_proxy_disguise_item_factor(u32 proxy_id)
{
    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    return pd ? pd->disguise_item_factor : u8(100);
}

u8 xrr_proxy_disguise_spike(u32 proxy_id)
{
    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    return pd ? pd->disguise_spike : u8(0);
}

// DISGUISE_EXPOSE — host tells the owning peer its disguise was seen through. Host
// already reverted the proxy community + applied faction-matrix hits; peer runs the
// LOCAL half of vanilla expose_actor (community revert, reputation hit, banner).
// Reliable — a missed exposure would desync the peer's disguise state from host's.
static void send_disguise_expose(XrrNetManager* mgr, u64 peer_netid, u8 is_enem,
                                 s32 rep_hit, pcstr npc_community)
{
    XrrWriter w;
    w.w_u8(is_enem);
    w.w_s32(rep_hit);
    w.w_str(npc_community ? npc_community : "");
    mgr->send_rpc_to(peer_netid, XrrMsgType::DISGUISE_EXPOSE, w.buf);
}

void xrr_expose_proxy(u16 proxy_id, u8 is_enem, s32 rep_hit, const char* npc_community)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    PeerPlayerData* pd = peer_data_for_proxy(proxy_id);
    if (!pd) return;

    // Revert the proxy to its true community (drops the disguise) so host-run NPCs
    // re-evaluate it as the real faction, and clear the runtime disguise so a respawn
    // doesn't re-assert it.
    const xr_string true_faction = pd->faction;
    pd->disguise_faction.clear();
    pd->disguise_item_factor = 100;
    pd->disguise_spike       = 0;
    if (!true_faction.empty())
        xrr_apply_disguise_community(proxy_id, true_faction.c_str());

    // Notify the owning peer to run the local half of expose_actor.
    const u64 netid = mgr->player_dummy_peer_netid(proxy_id);
    if (netid != 0)
        send_disguise_expose(mgr, netid, is_enem, rep_hit,
                             npc_community ? npc_community : "");
}

// Peer-side cache of the host-computed suspicion meter for this peer's own proxy. A peer
// has exactly one proxy (itself), so a single value suffices. Read by the peer's vanilla
// disguise-bar override (xrr_patch_disguise) via the DisguiseSuspicion binding.
static u8 g_peer_disguise_suspicion = 0;

void xrr_handle_disguise_suspicion(XrrReader& rd)
{
    g_peer_disguise_suspicion = rd.r_u8();
}

u8 xrr_peer_disguise_suspicion()
{
    return g_peer_disguise_suspicion;
}

// Unreliable + sent only on change: a dropped sample just delays one bar step (the
// bar slides toward the target anyway). Addressed by connection because there is no
// send_rpc_to_*_unreliable lane — the peers() scan below is that lane's stand-in.
void xrr_send_disguise_suspicion(u16 proxy_id, u8 suspicion)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    const u64 netid = mgr->player_dummy_peer_netid(proxy_id);
    if (netid == 0) return;

    for (const auto& p : mgr->get_player_manager()->peers())
    {
        if (p.netid != netid) continue;
        XrrWriter w;
        w.w_u8(suspicion);
        mgr->send_rpc_to_conn_unreliable(p.conn, XrrMsgType::DISGUISE_SUSPICION, w.buf);
        return;
    }
}

// Disguise v2 host suspicion evaluator: promoted from Lua (xrr_patch_disguise)
// for perf — a ~4 Hz O(proxies x stalkers) loop paid per binding call there.
// Faction-matrix penalty stays Lua (XrrDisguiseExposePenalty; no C++ table).
// Timing: Device.dwTimeGlobal (ms) directly; the Lua time_factor math cancelled out.

namespace
{
    struct DisguiseHostCfg
    {
        bool  loaded             = false;   // set by the Lua config push
        float break_point        = 90.f;
        float usual_memory_limit = 10.f;
        float enemy_memory_limit = 30.f;
        float memory_multi       = 10.f;
        bool  distance_en        = true;  float distance_factor  = 5.f;
        bool  stay_time_en       = true;  float stay_time_factor = 20.f;
        bool  speed_en           = true;  float speed_factor     = 1.f;
        float awareness[6]       = { 1.f, 1.f, 1.f, 1.1f, 1.2f, 1.3f };
    };
    DisguiseHostCfg s_dcfg;

    constexpr float XRR_DISGUISE_SUSP_COOL = 5.f;     // per-tick meter cooldown
    constexpr int   XRR_DISGUISE_ALLY_GW   = 1000;    // ally-exemption pin
    constexpr int   XRR_FACTION_ENEMIES    = -1000;   // game_relations.ENEMIES

    struct DisguiseNpcEntry
    {
        bool  is_enem    = false;
        float awareness  = 1.f;
        u32   memo_ms    = 0;    // memory window (multiplied ×memory_multi on expose)
        u32   first_seen = 0;
        u32   last_seen  = 0;
    };

    struct DisguiseProxyMem
    {
        xr_map<u16, DisguiseNpcEntry> npcs;
        float   highest_value = 0.f;
        u16     highest_id    = u16(-1);
        bool    has_old_pos   = false;
        Fvector old_pos       = {};
        u32     last_tg       = 0;
        s32     last_sent     = -1;
        bool    allies_pinned = false;
    };

    xr_map<u16, DisguiseProxyMem> s_disguise_mem;
    u32 s_disguise_next_tg = 0;

    // vanilla game_relations.is_factions_enemies
    bool disg_factions_enemies(pcstr a, pcstr b)
    {
        if (!a || !a[0] || !b || !b[0]) return false;
        if (std::strcmp(a, "none") == 0 || std::strcmp(b, "none") == 0) return false;
        CHARACTER_COMMUNITY ca; ca.set(a);
        CHARACTER_COMMUNITY cb; cb.set(b);
        if (ca.index() < 0 || cb.index() < 0) return false;
        return RELATION_REGISTRY().GetCommunityRelation(ca.index(), cb.index()) <= XRR_FACTION_ENEMIES;
    }

    // vanilla gameplay_disguise.get_npc_awareness — first "_N" substring wins
    float disg_npc_awareness(pcstr sec)
    {
        if (!sec) return 1.f;
        static const char* keys[6] = { "_0", "_1", "_2", "_3", "_4", "_5" };
        for (int i = 0; i < 6; ++i)
            if (std::strstr(sec, keys[i])) return s_dcfg.awareness[i];
        return 1.f;
    }

    float disg_exam_distance(const Fvector& proxy_pos, const Fvector& npc_pos)
    {
        if (!s_dcfg.distance_en) return 1.f;
        float d = proxy_pos.distance_to(npc_pos);
        if (d < 1.f) d = 1.f;
        return (d < s_dcfg.distance_factor) ? (s_dcfg.distance_factor / d) : 1.f;
    }

    float disg_exam_stay_time(u32 first_ms, u32 last_ms)
    {
        if (!s_dcfg.stay_time_en) return 1.f;
        const float stay = float(last_ms - first_ms) / 1000.f;
        return (stay > s_dcfg.stay_time_factor) ? (stay / s_dcfg.stay_time_factor) : 1.f;
    }

    float disg_exam_speed(float speed_mps)
    {
        if (!s_dcfg.speed_en) return 1.f;
        const float s = (speed_mps > 1.f && speed_mps < 10.f) ? std::floor(speed_mps) : 1.f;
        return ((9.f + s) / 10.f) * s_dcfg.speed_factor;
    }

    s32 disg_calc_suspicion(CAI_Stalker* npc, u16 proxy_id, float awareness,
                            float item_factor, float spike, float stay, float dist, float speed)
    {
        const CEntityAlive* be = npc->memory().enemy().selected();
        const float discount = (be && be->ID() != proxy_id) ? 50.f : 0.f;
        float susp = awareness * (stay * dist * speed) * item_factor + spike - discount;
        if (susp < 1.f)   susp = 1.f;
        if (susp > 100.f) susp = 100.f;
        return static_cast<s32>(std::floor(susp));
    }

    void disg_expire_memory(DisguiseProxyMem& mem, u32 now_ms)
    {
        for (auto it = mem.npcs.begin(); it != mem.npcs.end(); )
        {
            if (now_ms - it->second.last_seen > it->second.memo_ms)
            {
                if (it->first == mem.highest_id)
                {
                    mem.highest_value = 0.f;
                    mem.highest_id    = u16(-1);
                }
                it = mem.npcs.erase(it);
            }
            else
                ++it;
        }
        if (mem.highest_value < 0.f)   mem.highest_value = 0.f;
        if (mem.highest_value > 100.f) mem.highest_value = 100.f;
        if (mem.highest_value == 0.f)  mem.highest_id = u16(-1);
    }

    // Feed the owning peer's vanilla disguise bar with the host-computed meter (on change).
    void disg_push_suspicion(u16 proxy_id, DisguiseProxyMem& mem)
    {
        const s32 v = static_cast<s32>(std::floor(mem.highest_value));
        if (v != mem.last_sent)
        {
            mem.last_sent = v;
            xrr_send_disguise_suspicion(proxy_id, static_cast<u8>(v));
        }
    }

    // Ally-exemption revert: unpin the host actor's + companions' forced goodwill
    // once the proxy is no longer disguised, letting the true (friendly) community
    // govern again.
    void disg_unpin_allies(XrrNetManager* mgr, u16 proxy_id, DisguiseProxyMem& mem)
    {
        if (!mem.allies_pinned) return;
        mem.allies_pinned = false;
        if (!Level().Objects.net_Find(proxy_id)) return;   // proxy already gone

        if (CActor* a = Actor())
            RELATION_REGISTRY().SetGoodwill(a->ID(), proxy_id, 0);

        const u32 n = Level().Objects.o_count();
        for (u32 i = 0; i < n; ++i)
        {
            CObject* o = Level().Objects.o_get_by_iterator(i);
            if (!o || mgr->is_player_dummy_local(static_cast<u16>(o->ID()))) continue;
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
            if (!st || !st->g_Alive()) continue;
            CInventoryOwner* io = smart_cast<CInventoryOwner*>(o);
            if (io && io->HasInfo("npcx_is_companion"))
                RELATION_REGISTRY().SetGoodwill(st->ID(), proxy_id, 0);
        }
    }

    // Faction-matrix relation/goodwill hits live in Lua (game_relations tables);
    // returns the reputation hit xrr_expose_proxy forwards to the owning peer.
    s32 disg_lua_expose_penalty(pcstr comm, pcstr true_faction, bool is_enem)
    {
        lua_State* L = ai().script_engine().lua();
        if (!L) return 0;
        lua_getglobal(L, "XrrDisguiseExposePenalty");
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return 0; }
        lua_pushstring(L, comm ? comm : "");
        lua_pushstring(L, true_faction ? true_faction : "");
        lua_pushboolean(L, is_enem ? 1 : 0);
        if (!xrr_lua_pcall(L, 3, 1, "XrrDisguiseExposePenalty")) return 0;
        const s32 rep_hit = static_cast<s32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return rep_hit;
    }

    void disg_host_expose(u16 proxy_id, pcstr comm, bool is_enem, pcstr true_faction,
                          DisguiseProxyMem& mem)
    {
        const s32 rep_hit = disg_lua_expose_penalty(comm, true_faction, is_enem);

        // Long-term memory: keep watchers remembering this proxy (re-disguise stays
        // exposed while remembered — the evaluator re-fires expose immediately if
        // still seen). Capped at 24h: repeated exposes multiply ×memory_multi each
        // time and would overflow u32 (UB on the float→u32 cast) in a long session.
        for (auto& kv : mem.npcs)
        {
            const float grown = kv.second.memo_ms * s_dcfg.memory_multi;
            kv.second.memo_ms = (grown > 86400000.f) ? 86400000u : static_cast<u32>(grown);
        }
        mem.highest_value = 0.f;
        mem.highest_id    = u16(-1);
        disg_push_suspicion(proxy_id, mem);   // drop the peer's bar to empty on exposure

        // Revert the proxy community + tell the owning peer to run the local half.
        xrr_expose_proxy(proxy_id, is_enem ? 1 : 0, rep_hit, comm);
        Msg("[xrRazom] disguise expose: proxy=%u caught-by-comm=%s is_enem=%d rep_hit=%d",
            static_cast<u32>(proxy_id), comm ? comm : "", is_enem ? 1 : 0, rep_hit);
    }

    void disg_cool_and_expire(XrrNetManager* mgr, u16 proxy_id, DisguiseProxyMem& mem, u32 now_ms)
    {
        mem.highest_value -= XRR_DISGUISE_SUSP_COOL;
        if (mem.highest_value < 0.f) mem.highest_value = 0.f;
        disg_expire_memory(mem, now_ms);
        disg_push_suspicion(proxy_id, mem);
        disg_unpin_allies(mgr, proxy_id, mem);   // proxy no longer disguised
        if (mem.highest_value == 0.f && mem.npcs.empty())
            s_disguise_mem.erase(proxy_id);      // mem dangles — caller must not touch it
    }

    void disg_eval_proxy(XrrNetManager* mgr, u16 proxy_id, pcstr disg, u32 tg)
    {
        CObject*      po  = Level().Objects.net_Find(proxy_id);
        CGameObject*  pgo = po ? smart_cast<CGameObject*>(po) : nullptr;
        CEntityAlive* pea = po ? smart_cast<CEntityAlive*>(po) : nullptr;
        if (!pgo || !pea || !pea->g_Alive())
        {
            s_disguise_mem.erase(proxy_id);
            return;
        }

        DisguiseProxyMem& mem = s_disguise_mem[proxy_id];
        const Fvector proxy_pos = po->Position();

        // speed: derive from the proxy's own movement (host owns the proxy transform)
        const float dt = mem.last_tg ? float(tg - mem.last_tg) / 1000.f : 0.f;
        float speed_mps = 1.f;
        if (mem.has_old_pos && dt > 0.f)
            speed_mps = proxy_pos.distance_to(mem.old_pos) / dt;
        mem.old_pos     = proxy_pos;
        mem.has_old_pos = true;
        mem.last_tg     = tg;

        // Ally-exemption: the host player sees through the disguise (companions are
        // pinned in the loop below). Marked before any early expose return so the
        // revert path always unpins.
        if (CActor* a = Actor())
            RELATION_REGISTRY().ForceSetGoodwill(a->ID(), proxy_id, XRR_DISGUISE_ALLY_GW);
        mem.allies_pinned = true;

        pcstr       true_faction = xrr_proxy_true_faction(proxy_id);
        const float item_factor  = static_cast<float>(xrr_proxy_disguise_item_factor(proxy_id));
        const float spike        = static_cast<float>(xrr_proxy_disguise_spike(proxy_id));

        // Iterate the AI broadcaster's alive-NPC registry instead of all of
        // Level().Objects: same stalker population (dummies never enter it,
        // monsters filtered by the cached classification) but a fraction of
        // the entries and no per-object smart_cast chain.
        for (const auto& kv : mgr->ai_broadcast().alive_npcs())
        {
            const u16 id = static_cast<u16>(kv.first);
            if (mgr->is_player_dummy_local(id)) continue;   // skip all proxies (incl. self)
            CObject* o = Level().Objects.net_Find(id);
            if (!o) continue;
            const NpcClass& nc = kv.second;
            // The cached classification is only trusted for the pointer it was
            // made for (id reuse recreates the object) — cast directly on
            // mismatch instead of mutating the broadcaster's cache from here.
            CAI_Stalker* st = (nc.classified && nc.obj == o)
                ? (nc.is_stalker ? static_cast<CAI_Stalker*>(nc.mon) : nullptr)
                : smart_cast<CAI_Stalker*>(o);
            if (!st || !st->g_Alive()) continue;
            CInventoryOwner* io = st;   // CAI_Stalker is-a CInventoryOwner

            if (io->HasInfo("npcx_is_companion"))
            {
                // Ally-exemption: a companion sees through the disguise (friendly
                // regardless of community, even before it has LOS) and never builds
                // suspicion.
                RELATION_REGISTRY().ForceSetGoodwill(id, proxy_id, XRR_DISGUISE_ALLY_GW);
                continue;
            }
            if (!st->memory().visual().visible_now(pgo)) continue;

            pcstr comm = io->CharacterInfo().Community().id().c_str();

            auto it = mem.npcs.find(id);
            if (it == mem.npcs.end())
            {
                DisguiseNpcEntry e;
                e.is_enem = disg_factions_enemies(true_faction, comm);
                const float limit = e.is_enem ? s_dcfg.enemy_memory_limit
                                              : s_dcfg.usual_memory_limit;
                e.memo_ms   = static_cast<u32>(limit * 1000.f * ::Random.randF(0.8f, 1.2f));
                e.awareness = disg_npc_awareness(st->cNameSect().c_str());
                e.first_seen = tg;
                it = mem.npcs.emplace(id, e).first;
            }
            DisguiseNpcEntry& e = it->second;
            e.last_seen = tg;

            // Only suspicious if the NPC isn't already a natural enemy of the disguise.
            if (!disg_factions_enemies(disg, comm))
            {
                const float stay  = disg_exam_stay_time(e.first_seen, e.last_seen);
                const float dist  = disg_exam_distance(proxy_pos, o->Position());
                const float speed = disg_exam_speed(speed_mps);
                const s32   susp  = disg_calc_suspicion(st, proxy_id, e.awareness,
                                                        item_factor, spike, stay, dist, speed);

                if (float(susp) > mem.highest_value)
                {
                    mem.highest_value = float(susp);
                    mem.highest_id    = id;
                }
                else if (id == mem.highest_id && float(susp) < mem.highest_value)
                    mem.highest_value -= XRR_DISGUISE_SUSP_COOL;

                if (mem.highest_value > s_dcfg.break_point)
                {
                    disg_host_expose(proxy_id, comm, e.is_enem, true_faction, mem);
                    return;
                }
            }
        }

        disg_expire_memory(mem, tg);
        disg_push_suspicion(proxy_id, mem);
    }
} // namespace

void xrr_disguise_set_cfg(float break_point, float usual_memory_limit,
                          float enemy_memory_limit, float memory_multi)
{
    s_dcfg.break_point        = break_point;
    s_dcfg.usual_memory_limit = usual_memory_limit;
    s_dcfg.enemy_memory_limit = enemy_memory_limit;
    s_dcfg.memory_multi       = memory_multi;
    s_dcfg.loaded             = true;
}

void xrr_disguise_set_factors(bool distance_en, float distance_factor,
                              bool stay_time_en, float stay_time_factor,
                              bool speed_en, float speed_factor)
{
    s_dcfg.distance_en      = distance_en;
    s_dcfg.distance_factor  = distance_factor;
    s_dcfg.stay_time_en     = stay_time_en;
    s_dcfg.stay_time_factor = stay_time_factor;
    s_dcfg.speed_en         = speed_en;
    s_dcfg.speed_factor     = speed_factor;
}

void xrr_disguise_set_awareness(float a0, float a1, float a2, float a3, float a4, float a5)
{
    s_dcfg.awareness[0] = a0; s_dcfg.awareness[1] = a1; s_dcfg.awareness[2] = a2;
    s_dcfg.awareness[3] = a3; s_dcfg.awareness[4] = a4; s_dcfg.awareness[5] = a5;
}

void xrr_peer_progress_delta_tick()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !mgr->has_active_peers()) return;
    if (!g_pGameLevel) return;

    static u32 s_next_tg = 0;
    const u32 tg = Device.dwTimeGlobal;
    if (tg < s_next_tg) return;
    s_next_tg = tg + 500;   // matches the peer's own PEER_PROGRESS report cadence

    for (u32 hid : mgr->player_dummy_host_ids())
    {
        if (hid == 0 || hid == 0xFFFFFFFFu) continue;
        PeerPlayerData* pd = peer_data_for_proxy(hid);
        if (!pd) continue;
        const u64 netid = mgr->player_dummy_peer_netid(static_cast<u16>(hid));
        if (netid == 0) continue;
        CInventoryOwner* iown =
            smart_cast<CInventoryOwner*>(Level().Objects.net_Find(static_cast<u16>(hid)));
        if (!iown) continue;
        forward_progress_delta(mgr, netid, pd, iown);
    }
}

void xrr_disguise_host_tick()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    if (!mgr->has_active_peers())
    {
        // Session drained — drop stale per-proxy memory (proxies are released with
        // their peers; alive-checks would clear entries lazily, this is just tidy).
        if (!s_disguise_mem.empty()) s_disguise_mem.clear();
        return;
    }
    if (!s_dcfg.loaded) return;   // Lua pushes the config on its first host tick
    if (!g_pGameLevel) return;

    const u32 tg = Device.dwTimeGlobal;
    if (tg < s_disguise_next_tg) return;
    s_disguise_next_tg = tg + 250;   // ~4 Hz; suspicion accumulates via stay_time, not poll rate

    for (u32 hid : mgr->player_dummy_host_ids())
    {
        if (hid == 0xFFFFFFFFu) continue;
        const u16 proxy_id = static_cast<u16>(hid);
        pcstr disg = xrr_proxy_disguise_faction(hid);
        if (disg && disg[0])
        {
            // Hold evaluation until the peer's first PEER_DISGUISE_INPUT of this
            // proxy incarnation (~1 s after spawn): a restored disguise would
            // otherwise be judged on the load-time default item_factor (100 =
            // max equipment suspicion) and could insta-expose right at rejoin.
            PeerPlayerData* pd = peer_data_for_proxy(hid);
            if (pd && !pd->disguise_input_seen) continue;
            disg_eval_proxy(mgr, proxy_id, disg, tg);
        }
        else
        {
            auto it = s_disguise_mem.find(proxy_id);
            if (it != s_disguise_mem.end())
                disg_cool_and_expire(mgr, proxy_id, it->second, tg);
        }
    }
}

// Reliable + on-change only (a dropped one would leave a stale faction colour).
// Excludes player_netid: a client never mirrors its own disguise (its actor
// community is swapped locally by vanilla). The loop is deliberate — send_rpc_all
// has no per-message exclusion and would drop peers still joining.
void xrr_send_disguise_mirror(XrrNetManager* mgr, u64 player_netid, pcstr community)
{
    if (!mgr->is_host()) return;

    XrrWriter w;
    w.w_u64(player_netid);
    w.w_str(community ? community : "");
    for (const auto& p : mgr->get_player_manager()->peers())
    {
        if (p.netid == player_netid) continue;
        mgr->send_rpc_to_conn(p.conn, XrrMsgType::DISGUISE_MIRROR, w.buf);
    }
}

void xrr_send_disguise_mirror_to(XrrNetManager* mgr, u64 to_netid, u64 player_netid,
                                 pcstr community)
{
    if (!mgr->is_host()) return;
    if (!community || !community[0]) return;

    XrrWriter w;
    w.w_u64(player_netid);
    w.w_str(community);
    mgr->send_rpc_to(to_netid, XrrMsgType::DISGUISE_MIRROR, w.buf);
}

void xrr_send_my_disguise(XrrNetManager* mgr, pcstr community)
{
    if (!mgr->is_host()) return;
    xrr_send_disguise_mirror(mgr, mgr->get_my_snetid(), community);
}

void xrr_handle_disguise_mirror(XrrReader& rd)
{
    const u64  player_netid = rd.r_u64();
    XrrStrView comm         = rd.r_str();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;   // host→peer only

    const xr_string bare(comm.ptr, comm.len);
    if (bare.empty()) return;

    // Retain per netid regardless of whether the local avatar copy exists yet —
    // the join seed (xrr_send_disguise_mirror_to) can land before the ALIFE bulk
    // avatars spawn, and the party HUD reads this map (GetPeerFactionAt), not
    // the entity, so it also survives the avatar going offline on a transition.
    mgr->set_player_dummy_community(player_netid, bare.c_str());

    // Map the player's netid to this client's local copy of that player (the
    // peer avatar). u16(-1) = not mirrored here; never our own actor.
    const u16 local_id = mgr->player_dummy_client_id(player_netid);
    if (local_id == u16(-1)) return;
    if (CActor* a = Actor(); a && a->ID() == local_id) return;

    xrr_apply_disguise_community(local_id, bare.c_str());
}
