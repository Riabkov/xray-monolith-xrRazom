#include "stdafx.h"
#include "pch_script.h"
#include "xrr_relation_sync.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"      // xrr_is_player_dummy / xrr_proxy_goodwill_fallback
#include "../player/xrr_player_manager.h"
#include "../player/xrr_peer_data.h"
#include "Level.h"
#include "Actor.h"
#include "entity.h"               // CEntity::ChangeTeam / g_Squad / g_Group (community swap)
#include "InventoryOwner.h"
#include "relation_registry.h"
#include "alife_registry_wrappers.h"
#include "relation_registry_defs.h"
#include "character_community.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "ai/stalker/ai_stalker.h"          // CAI_Stalker (personal-goodwill walk)
#include "../../xrEngine/xr_object_list.h"  // Level().Objects walk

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
    const bool to_dummy = mgr->dummies().is_dummy_local(to);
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
    if (!mgr->dummies().is_dummy_local(to)) return;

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

    u64 peer_netid = mgr->dummies().peer_netid(proxy_id);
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
        const u32 proxy_id = mgr->dummies().host_id(peer.netid);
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
    if (mgr->dummies().is_dummy_local(npc_id)) return;   // disguise channel owns proxies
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

    for (u32 proxy_id : mgr->dummies().host_ids())
        apply_goodwill_blob_to_one_proxy(static_cast<u16>(proxy_id), gw_blob);
}
