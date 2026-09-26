#include "stdafx.h"
#include "pch_script.h"
#include "xrr_id_space.h"
#include "xrr_engine_bridge.h"

#include "Level.h"
#include "xrServer.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"

#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../player/xrr_player_manager.h"
#include "../sync/xrr_possession.h"
#include "xrr_buf.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

void xrr::idspace::log_high_water(const char* tag)
{
    if (!g_pGameLevel || !Level().Server)
    {
        Msg("[xrRazom][idspace] %s: no server yet — high-water not sampled", tag);
        return;
    }

    const xrServer& srv = *Level().Server;
    const u32 block_size = srv.xrr_id_block_size();
    const u32 block_count = srv.xrr_id_block_count();
    const u32 used = srv.xrr_id_used_count();
    const u32 used_block_top = srv.xrr_id_used_block_top();
    // Live occupancy, not an all-time watermark: a block fully consumed and
    // freed again reads as untouched.
    const u32 virgin_tail_id = used_block_top * block_size;

    u32 live = 0;
    u32 max_live_id = 0;
    if (ai().get_alife())
    {
        const auto& objects = ai().alife().objects().objects();
        for (const auto& kv : objects)
        {
            const CSE_ALifeDynamicObject* se = kv.second;
            if (!se) continue;
            ++live;
            if (u32(se->ID) > max_live_id)
                max_live_id = u32(se->ID);
        }
    }

    Msg("[xrRazom][idspace] %s: alife live=%u max_id=%u | generator used=%u "
        "virgin_tail=%u (block %u of %u, block_size=%u)",
        tag, live, max_live_id, used,
        virgin_tail_id, used_block_top, block_count, block_size);

    u32 free_blocks = 0;
    u32 run = 0, best_run = 0, best_run_start = 0;
    u32 fill_empty = 0, fill_low = 0, fill_mid = 0, fill_high = 0, fill_full = 0;

    for (u32 b = 0; b < block_count; ++b)
    {
        const u32 b_used = srv.xrr_id_block_used_count(b);

        if (!b_used)
        {
            ++free_blocks;
            if (++run > best_run)
            {
                best_run = run;
                best_run_start = b + 1 - run;
            }
        }
        else
            run = 0;

        // The tail block holds one fewer than block_size, so it never reads "full".
        const u32 pct = (b_used * 100) / block_size;
        if (!b_used)        ++fill_empty;
        else if (pct <= 25) ++fill_low;
        else if (pct <= 75) ++fill_mid;
        else if (pct < 100) ++fill_high;
        else                ++fill_full;
    }

    Msg("[xrRazom][idspace] %s: free_blocks=%u/%u (%u ids) longest_free_run=%u blocks "
        "@ block %u (ids %u..%u)",
        tag, free_blocks, block_count, free_blocks * block_size, best_run,
        best_run_start, best_run_start * block_size,
        best_run ? (best_run_start + best_run) * block_size - 1 : 0);

    Msg("[xrRazom][idspace] %s: block fill: empty=%u 1-25%%=%u 26-75%%=%u 76-99%%=%u full=%u",
        tag, fill_empty, fill_low, fill_mid, fill_high, fill_full);

    if (XrrNetManager* mgr = XrrNetManager::get())
    {
        u32 offline = 0;
        string4096 entries;
        int pos = 0;
        for (const auto& kv : mgr->peer_db())
        {
            const PeerPlayerData& pd = kv.second;
            if (!pd.has_character || pd.connected) continue;
            offline += static_cast<u32>(pd.reserved.size());
            if (pos < (int)sizeof(entries) - 64)
                pos += xr_sprintf(entries + pos, sizeof(entries) - pos,
                                  " %s:%u", pd.nickname.c_str(), (u32)pd.reserved.size());
        }
        Msg("[xrRazom][idspace] %s: offline gear reservations=%u floor=%u free=%u | entries:%s",
            tag, offline, xrr_gear_reserve_floor(), 0x10000u - used,
            pos ? entries : " none");
    }

    log_static_census(tag);
}

void xrr::idspace::log_static_census(const char* tag)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife)
    {
        Msg("[xrRazom][idspace] static census (%s): no alife yet", tag);
        return;
    }
    u32 total = 0, statics = 0, creatures = 0;
    for (const auto& kv : alife->objects().objects())
    {
        CSE_ALifeDynamicObject* o = kv.second;
        if (!o) continue;
        ++total;
        if (o->m_tSpawnID == ALife::_SPAWN_ID(-1)) continue;   // runtime mint, not all.spawn
        if (o->cast_creature_abstract()) { ++creatures; continue; }
        ++statics;
    }
    Msg("[xrRazom][idspace] static census (%s): %u non-creature spawn-registry statics "
        "(spawn-registry creatures %u, alife total %u)",
        tag, statics, creatures, total);
}

// Peer fresh-mint census

namespace
{
    // Main-thread only: every mint site runs on the game tick.
    u32 s_mint_total = 0;
    std::unordered_map<std::string, u32> s_mint_by_section;

    // A pre-grant mint draws from the peer's own generator, starting at its
    // bootstrap tail: the very window the host leases from. Only the ones at or
    // above the frontier matter, hence the separate count.
    bool s_last_draw_pregrant       = false;
    u32  s_pregrant_mints           = 0;
    u32  s_pregrant_above_frontier  = 0;

    void note_pregrant_mint(u16 id);
}

void xrr::idspace::dump_mint_stats(const char* tag)
{
    if (!s_mint_total)
        return;

    Msg("[xrRazom][idspace][mint] %s: %u fresh mints across %u sections:",
        tag, s_mint_total, (u32)s_mint_by_section.size());

    std::vector<std::pair<std::string, u32>> rows(s_mint_by_section.begin(),
                                                  s_mint_by_section.end());
    std::sort(rows.begin(), rows.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });

    constexpr size_t MAX_ROWS = 40;
    for (size_t i = 0; i < rows.size() && i < MAX_ROWS; ++i)
        Msg("[xrRazom][idspace][mint]   %5u  %s", rows[i].second, rows[i].first.c_str());
    if (rows.size() > MAX_ROWS)
    {
        u32 rest = 0;
        for (size_t i = MAX_ROWS; i < rows.size(); ++i)
            rest += rows[i].second;
        Msg("[xrRazom][idspace][mint]   ... and %u more sections (%u mints)",
            (u32)(rows.size() - MAX_ROWS), rest);
    }

    if (s_pregrant_mints)
        Msg("[xrRazom][idspace][mint]   %u of them PRE-GRANT (no lease yet), "
            "%u at/above the frontier block",
            s_pregrant_mints, s_pregrant_above_frontier);
}

void xrr::idspace::reset_mint_stats(const char* reason)
{
    dump_mint_stats(reason);
    s_mint_total = 0;
    s_mint_by_section.clear();
    s_pregrant_mints = 0;
    s_pregrant_above_frontier = 0;
}

void xrr_note_fresh_id_mint(u16 id, const char* section)
{
    if (!xrr_is_peer_session())
        return;

    ++s_mint_total;
    s_mint_by_section[section ? section : "<null>"]++;
    note_pregrant_mint(id);
}

// Host-leased ID pool

namespace
{
    // Every id is a live reservation in the host generator until freed or dropped.
    struct HostLease
    {
        u32 frontier_block = 0;
        std::vector<u16> ids;
    };
    std::unordered_map<u64, HostLease> s_host_leases;

    // Reverse of s_host_leases: every mutation of a lease's ids must update it too.
    xr_hash_map<u16, u64> s_host_lease_owner;

    // Every id here is already reserved in the local generator.
    std::vector<u16> s_peer_pool;
    // Which world's generator the pool's reservations live in. On a mismatch
    // they died with the old generator: forget, never free.
    u32 s_world_gen      = 0;
    u32 s_pool_world_gen = 0;
    // Not cleared by peer_clear_lease_pool: that runs at the unload of the world
    // being left, and the stash belongs to the next one.
    xr_vector<u16> s_peer_lease_stash;
    u32 s_peer_pool_granted_total = 0;   // across the current world-entry
    u32 s_peer_starved_mints = 0;        // fresh mints that ran with a dry pool
    bool s_peer_refill_in_flight = false;

    constexpr u32 REFILL_AT = xrr::idspace::LEASE_INITIAL / 2;

    u32  s_frontier_block   = 0;
    bool s_frontier_valid   = false;
    bool s_frontier_pending = false;

    xrServer* xrr_server()
    {
        return g_pGameLevel ? Level().Server : nullptr;
    }

    // The engine mint site reports right after the xrr_lease_draw that set the
    // flag, so the flag describes exactly this mint.
    void note_pregrant_mint(u16 id)
    {
        if (!s_last_draw_pregrant)
            return;
        s_last_draw_pregrant = false;
        ++s_pregrant_mints;

        xrServer* srv = xrr_server();
        if (s_frontier_valid && srv
            && u32(id) >= s_frontier_block * srv->xrr_id_block_size())
            ++s_pregrant_above_frontier;
    }
}

static u32 host_static_frontier_block();

// out_ids != nullptr: fill it and send nothing.
static void host_mint_into_lease(u64 netid, HostLease& lease, u32 count,
                                 xr_vector<u16>* out_ids = nullptr)
{
    xrServer* srv = xrr_server();
    XrrNetManager* mgr = XrrNetManager::get();
    if (!srv || !mgr) return;

    const u32 block_count = srv->xrr_id_block_count();
    const u32 frontier = lease.frontier_block;
    if (frontier >= block_count)
    {
        Msg("![xrRazom][idspace] lease: peer %llu frontier block %u out of range — no lease",
            netid, frontier);
        return;
    }

    u32 capacity = 0;
    for (u32 b = frontier; b < block_count; ++b)
        capacity += srv->xrr_id_block_size() - srv->xrr_id_block_used_count(b);
    if (capacity) --capacity;   // tail block nominally holds one less
    // Clamped: xrr_idgen_bounded R_ASSERTs on a full window.
    const u32 n = std::min(count, capacity);
    if (n < count)
        Msg("![xrRazom][idspace] lease: window >=block %u has only %u free — short grant (wanted %u)",
            frontier, capacity, count);
    if (!n) return;

    lease.ids.reserve(lease.ids.size() + n);
    if (out_ids)
        out_ids->reserve(out_ids->size() + n);
    XrrWriter w;
    w.w_u16(static_cast<u16>(n));
    u16 batch_min = u16(-1), batch_max = 0;
    for (u32 i = 0; i < n; ++i)
    {
        const u16 id = srv->xrr_idgen_bounded(frontier, block_count);
        lease.ids.push_back(id);
        s_host_lease_owner[id] = netid;
        if (out_ids) out_ids->push_back(id);
        else         w.w_u16(id);
        if (id < batch_min) batch_min = id;
        if (id > batch_max) batch_max = id;
    }

    if (!out_ids)
        mgr->send_rpc_to(netid, XrrMsgType::ID_LEASE_GRANT, w.buf);
    Msg("[xrRazom][idspace] lease: %s %u ids [%u..%u] (blocks >= %u) to peer %llu (outstanding %u)",
        out_ids ? "minted inline" : "granted", n, u32(batch_min), u32(batch_max),
        frontier, netid, (u32)lease.ids.size());
}

void xrr::idspace::host_grant_lease(u64 netid, u32 frontier_block, u32 count)
{
    // A re-sent CLIENT_READY (transition/rejoin) supersedes the old lease.
    host_free_lease(netid);

    HostLease& lease = s_host_leases[netid];
    lease.frontier_block = frontier_block;
    host_mint_into_lease(netid, lease, count);
    if (lease.ids.empty())
        s_host_leases.erase(netid);
}

u32 xrr::idspace::host_mint_lease_inline(u64 netid, u32 frontier_hint, u32 count,
                                         xr_vector<u16>& out_ids)
{
    // Must resolve the window exactly as host_mint_possession_id does, so the
    // lease and the gear bundle come out of one window and stay disjoint.
    u32 frontier = frontier_hint;
    for (const auto& kv : s_host_leases)
        frontier = std::max(frontier, kv.second.frontier_block);
    if (frontier == 0)
        frontier = host_static_frontier_block();

    host_free_lease(netid);

    HostLease& lease = s_host_leases[netid];
    lease.frontier_block = frontier;
    host_mint_into_lease(netid, lease, count, &out_ids);
    if (lease.ids.empty())
        s_host_leases.erase(netid);
    return (u32)out_ids.size();
}

bool xrr::idspace::host_has_lease(u64 netid)
{
    auto it = s_host_leases.find(netid);
    return it != s_host_leases.end() && !it->second.ids.empty();
}

void xrr::idspace::host_refill_lease(u64 netid, u32 count)
{
    auto it = s_host_leases.find(netid);
    if (it == s_host_leases.end())
    {
        // Raced a host-side drop (alife load); the peer re-grants on rejoin.
        Msg("![xrRazom][idspace] lease refill from peer %llu with no lease record — ignored", netid);
        return;
    }
    // Not clamped against lease.ids.size(): that counts ids not yet promoted,
    // the peer's pool counts ids not yet drawn, and most drawn ids never promote.
    if (count > LEASE_INITIAL)
    {
        Msg("![xrRazom][idspace] lease refill: peer %llu asked for %u — clamped to %u",
            netid, count, LEASE_INITIAL);
        count = LEASE_INITIAL;
    }
    host_mint_into_lease(netid, it->second, count);
}

void xrr::idspace::host_free_lease(u64 netid)
{
    auto it = s_host_leases.find(netid);
    if (it == s_host_leases.end()) return;
    xrServer* srv = xrr_server();
    if (srv)
        for (u16 id : it->second.ids)
            srv->FreeID(id, 0);
    for (u16 id : it->second.ids)
        s_host_lease_owner.erase(id);
    Msg("[xrRazom][idspace] lease: freed %u ids of peer %llu", (u32)it->second.ids.size(), netid);
    s_host_leases.erase(it);
}

void xrr::idspace::host_free_all_leases()
{
    while (!s_host_leases.empty())
        host_free_lease(s_host_leases.begin()->first);
}

// Possession primitives

u64 xrr::idspace::host_lease_owner_of(u16 id)
{
    auto it = s_host_lease_owner.find(id);
    return it != s_host_lease_owner.end() ? it->second : 0;
}

void xrr::idspace::host_lease_consume(u64 netid, u16 id)
{
    auto it = s_host_leases.find(netid);
    if (it == s_host_leases.end()) return;
    auto& v = it->second.ids;
    v.erase(std::remove(v.begin(), v.end(), id), v.end());
    s_host_lease_owner.erase(id);
}

// Cold-start bound: both worlds allocate their spawn-registry statics from the
// same all.spawn in the same order, so the host's highest live static
// approximates the peer's virgin frontier.
static u32 s_static_watermark_cache = 0;

void xrr::idspace::host_reset_static_watermark()
{
    s_static_watermark_cache = 0;
}

static u32 host_static_frontier_block()
{
    u32& s_cached = s_static_watermark_cache;
    if (s_cached) return s_cached;

    const CALifeSimulator* alife = ai().get_alife();
    xrServer* srv = g_pGameLevel ? Level().Server : nullptr;
    if (!alife || !srv) return 0;

    u16 top = 0;
    for (const auto& kv : alife->objects().objects())
    {
        CSE_ALifeDynamicObject* o = kv.second;
        if (!o || o->m_tSpawnID == ALife::_SPAWN_ID(-1)) continue;
        if (o->ID > top) top = o->ID;
    }
    if (!top) return 0;

    // +1 block of margin: a destroyed top-range static would otherwise pull the
    // bound down into the peer's static range.
    s_cached = (top / srv->xrr_id_block_size()) + 2;
    Msg("[xrRazom][idspace] host static watermark: top spawn-registry id %u -> frontier block %u "
        "(cold-start bound for peer-gear mints)", top, s_cached);
    return s_cached;
}

u16 xrr::idspace::host_mint_possession_id(u32 frontier_hint)
{
    xrServer* srv = xrr_server();
    if (!srv) return u16(-1);

    // Peers' bootstrap frontiers differ only by noise, so the max is the safe
    // bound. A persisted frontier_hint stays valid: it belongs to the world lineage.
    u32 frontier = frontier_hint;
    for (const auto& kv : s_host_leases)
        frontier = std::max(frontier, kv.second.frontier_block);
    if (frontier == 0)
        frontier = host_static_frontier_block();

    const u32 block_count = srv->xrr_id_block_count();
    if (frontier > 0 && frontier < block_count)
    {
        u32 capacity = 0;
        for (u32 b = frontier; b < block_count; ++b)
            capacity += srv->xrr_id_block_size() - srv->xrr_id_block_used_count(b);
        if (capacity > 1)
            return srv->xrr_idgen_bounded(frontier, block_count);
        Msg("![xrRazom][possess] possession mint: window >=block %u full — unbounded fresh", frontier);
    }
    else if (frontier == 0)
    {
        // Once per frame: the gear mint calls this once per bundle item.
        static u32 s_last_warn_frame = 0;
        if (s_last_warn_frame != Device.dwFrame)
        {
            s_last_warn_frame = Device.dwFrame;
            Msg("![xrRazom][possess] possession mint with no frontier on record — unbounded fresh (peer adopt may fall back)");
        }
    }

    return srv->PerformIDgen(u16(-1));
}

void xrr::idspace::host_reserve_lease_records_after_load()
{
    if (s_host_leases.empty()) return;
    xrServer* srv = xrr_server();
    if (!srv)
    {
        s_host_leases.clear();
        s_host_lease_owner.clear();
        return;
    }

    // Never FreeID here: the old reservations died with the old generator, and
    // vfFreeID is unchecked. Re-take each id in the rebuilt one instead.
    u32 kept = 0, lost = 0;
    for (auto& kv : s_host_leases)
    {
        auto& ids = kv.second.ids;
        for (size_t i = 0; i < ids.size(); )
        {
            if (srv->xrr_id_is_free(ids[i]))
            {
                srv->PerformIDgen(ids[i]);
                ++kept;
                ++i;
            }
            else
            {
                s_host_lease_owner.erase(ids[i]);
                ids.erase(ids.begin() + i);
                ++lost;
            }
        }
    }
    Msg("[xrRazom][idspace] lease: re-reserved %u leased id(s) after alife load "
        "(%u lost to the loaded world)", kept, lost);
}

void xrr::idspace::host_reserve_wire_sentinels(pcstr when)
{
    static_assert(XRR_AIM_TARGET_SELF == XRR_ITEM_DEST_SELF, "one 'you' sentinel on the wire");
    xrServer* srv = xrr_server();
    if (!srv) return;

    const u16 sentinels[] = { XRR_PARENT_HOST_ACTOR, XRR_ITEM_DEST_SELF };
    for (u16 id : sentinels)
    {
        if (srv->xrr_id_is_free(id))
        {
            srv->PerformIDgen(id);
            Msg("[xrRazom][idspace] wire sentinel id %u reserved (%s)", u32(id), when);
            continue;
        }
        Msg("![xrRazom][idspace] wire sentinel id %u already taken (%s) — the entity wearing it "
            "reads as 'self' on every peer", u32(id), when);
    }
}

void xrr::idspace::peer_apply_lease_grant(const u16* ids, u32 count)
{
    xrServer* srv = xrr_server();
    if (!srv)
    {
        Msg("![xrRazom][idspace] lease grant with no local server — dropped");
        return;
    }

    // Must clear before the stamp below: appending would re-stamp stale ids as
    // current-generation and let peer_clear_lease_pool FreeID them.
    if (s_pool_world_gen != s_world_gen && !s_peer_pool.empty())
    {
        Msg("![xrRazom][idspace] lease grant into a pool from a PREVIOUS world "
            "(gen %u != %u) — %u stale ids forgotten, not freed",
            s_pool_world_gen, s_world_gen, (u32)s_peer_pool.size());
        s_peer_pool.clear();
    }

    u32 accepted = 0;
    s_peer_pool.reserve(s_peer_pool.size() + count);
    for (u32 i = 0; i < count; ++i)
    {
        const u16 id = ids[i];
        if (!srv->xrr_id_is_free(id))
        {
            Msg("![xrRazom][idspace] lease grant: id %u already taken locally — dropped", u32(id));
            continue;
        }
        srv->PerformIDgen(id);
        s_peer_pool.push_back(id);
        ++accepted;
    }
    s_pool_world_gen = s_world_gen;
    s_peer_pool_granted_total += accepted;
    s_peer_refill_in_flight = false;
    Msg("[xrRazom][idspace] lease grant: %u/%u ids accepted, pool=%u",
        accepted, count, (u32)s_peer_pool.size());
}

void xrr::idspace::peer_stash_lease(const u16* ids, u32 count)
{
    s_peer_lease_stash.assign(ids, ids + count);
    Msg("[xrRazom][idspace] lease: %u ids stashed from LOAD_LEVEL — applied at world-create",
        count);
}

void xrr::idspace::peer_drop_stashed_lease()
{
    // The stash is applied at world-create even in solo, so a dead session's
    // stash would reserve a whole lease in a single-player world.
    if (!s_peer_lease_stash.empty())
        Msg("[xrRazom][idspace] lease: dropping %u stashed ids (session end)",
            (u32)s_peer_lease_stash.size());
    s_peer_lease_stash.clear();
}

void xrr::idspace::peer_apply_stashed_lease()
{
    if (s_peer_lease_stash.empty()) return;
    xr_vector<u16> ids;
    ids.swap(s_peer_lease_stash);
    peer_apply_lease_grant(ids.data(), (u32)ids.size());
}

void xrr::idspace::peer_clear_lease_pool(const char* reason)
{
    if (!s_peer_pool.empty() || s_peer_starved_mints)
        Msg("[xrRazom][idspace] lease pool cleared (%s): %u undrawn, %u granted total, %u starved mints",
            reason, (u32)s_peer_pool.size(), s_peer_pool_granted_total, s_peer_starved_mints);
    // A world swapped under a live pool leaves the server present but rebuilt;
    // freeing stale ids into it overruns the unchecked vfFreeID block lists.
    if (s_pool_world_gen == s_world_gen)
    {
        if (xrServer* srv = xrr_server())
            for (u16 id : s_peer_pool)
                srv->FreeID(id, 0);
    }
    else if (!s_peer_pool.empty())
        Msg("![xrRazom][idspace] lease pool: %u undrawn ids belong to a PREVIOUS world "
            "(gen %u != %u) — forgotten, not freed",
            (u32)s_peer_pool.size(), s_pool_world_gen, s_world_gen);
    s_peer_pool.clear();
    s_peer_pool_granted_total = 0;
    s_peer_starved_mints = 0;
    s_peer_refill_in_flight = false;
}

void xrr::idspace::peer_note_world_built()
{
    ++s_world_gen;
}

bool xrr::idspace::peer_pool_holds(u16 id)
{
    return std::find(s_peer_pool.begin(), s_peer_pool.end(), id) != s_peer_pool.end();
}

u32 xrr::idspace::peer_virgin_frontier_block()
{
    if (s_frontier_valid)
        return s_frontier_block;
    xrServer* srv = xrr_server();
    return srv ? srv->xrr_id_used_block_top() : 0;
}

void xrr::idspace::peer_on_world_created(bool loaded_from_save)
{
    if (loaded_from_save) return;   // same lineage
    s_frontier_pending = true;
    s_frontier_valid   = false;
}

void xrr::idspace::peer_capture_frontier(const char* tag)
{
    if (!s_frontier_pending) return;
    log_static_census(tag);
    xrServer* srv = xrr_server();
    if (!srv) return;
    s_frontier_block   = srv->xrr_id_used_block_top();
    s_frontier_valid   = true;
    s_frontier_pending = false;
    Msg("[xrRazom][idspace] bootstrap frontier captured at %s: block %u (id %u)",
        tag, s_frontier_block, s_frontier_block * srv->xrr_id_block_size());
}

u16 xrr_lease_draw()
{
    if (!xrr_is_peer_session())
        return 0xffff;

    XrrNetManager* mgr = XrrNetManager::get();

    if (s_peer_pool.empty())
    {
        if (s_peer_pool_granted_total)
        {
            ++s_peer_starved_mints;
            Msg("![xrRazom][idspace] lease pool DRY — falling back to local fresh mint (starved %u)",
                s_peer_starved_mints);
        }
        else
        {
            s_last_draw_pregrant = true;
        }
        return 0xffff;
    }

    s_last_draw_pregrant = false;
    const u16 id = s_peer_pool.back();
    s_peer_pool.pop_back();

    if (!s_peer_refill_in_flight && s_peer_pool.size() < REFILL_AT && mgr)
    {
        s_peer_refill_in_flight = true;
        const u16 wanted = static_cast<u16>(xrr::idspace::LEASE_INITIAL - s_peer_pool.size());
        XrrWriter w;
        w.w_u64(mgr->get_my_snetid());
        w.w_u16(wanted);
        mgr->send_to_host_reliable(XrrMsgType::ID_LEASE_REFILL, w.buf);
        Msg("[xrRazom][idspace] lease pool low (%u) — refill of %u requested",
            (u32)s_peer_pool.size(), u32(wanted));
    }
    return id;
}

void xrr_handle_id_lease_grant(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    xr_vector<u16> ids;
    ids.reserve(count);
    for (u16 i = 0; i < count && rd.good(); ++i)
        ids.push_back(rd.r_u16());
    if (!ids.empty())
        xrr::idspace::peer_apply_lease_grant(ids.data(), (u32)ids.size());
}

void xrr_handle_id_lease_refill(XrrReader& rd, u32 sender_conn)
{
    const u64 claimed = rd.r_u64();
    const u16 wanted  = rd.r_u16();
    if (!rd.good()) return;

    // The connection is the identity; the payload netid is only a claim.
    XrrNetManager* mgr = XrrNetManager::get();
    XrrPlayerManager* pm = mgr ? mgr->get_player_manager() : nullptr;
    const u64 sender_netid = pm ? pm->netid_by_conn(sender_conn) : 0;
    if (!sender_netid)
    {
        Msg("![xrRazom][idspace] lease refill from an unregistered connection — ignored");
        return;
    }
    if (sender_netid != claimed)
        Msg("![xrRazom][idspace] lease refill claims netid %llu but the sender is %llu — using the sender",
            claimed, sender_netid);
    xrr::idspace::host_refill_lease(sender_netid, wanted);
}
