#include "stdafx.h"
#include "pch_script.h"
#include "xrr_id_space.h"
#include "xrr_engine_bridge.h"
#include "xrr_lifetime.h"

#include "Level.h"
#include "xrServer.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"

#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../player/xrr_player_manager.h"
#include "../sync/xrr_possession.h"
#include "xrr_buf.h"

#include <algorithm>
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

    for (u32 block = 0; block < block_count; ++block)
    {
        const u32 b_used = srv.xrr_id_block_used_count(block);

        if (!b_used)
        {
            ++free_blocks;
            if (++run > best_run)
            {
                best_run = run;
                best_run_start = block + 1 - run;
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
}

// Host-leased ID pool

namespace
{
    // Every id is a live reservation in the host generator until freed or dropped.
    struct HostLease
    {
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
    u32  s_peer_refill_asked_frame = 0;

    constexpr u32 REFILL_AT = xrr::idspace::LEASE_INITIAL / 2;
    // The host answers nothing when it holds no lease record or has no free ids.
    constexpr u32 REFILL_RETRY_FRAMES = 1200;

    struct PeerIdSpaceWorldState
    {
        bool world_ids_prepared = false;
        bool lease_from_queue   = false;   // this boot's lease came from the await step
    };
    XrrPerWorld<PeerIdSpaceWorldState> s_peer_world_state;

    xrServer* xrr_server()
    {
        return g_pGameLevel ? Level().Server : nullptr;
    }

    // PerformIDgen R_ASSERTs on an exhausted generator; co-op mints leave vanilla's
    // own mints a reserve.
    constexpr u32 HOST_ID_RESERVE = 1024;

    u32 host_free_id_count(const xrServer& srv)
    {
        const u32 free_ids = 0xFFFFu - srv.xrr_id_used_count();   // ids 0..0xFFFE
        return free_ids > HOST_ID_RESERVE ? free_ids - HOST_ID_RESERVE : 0;
    }
}

// out_ids != nullptr: fill it and send nothing.
static void host_mint_into_lease(u64 netid, HostLease& lease, u32 count,
                                 xr_vector<u16>* out_ids = nullptr)
{
    xrServer* srv = xrr_server();
    XrrNetManager* mgr = XrrNetManager::get();
    if (!srv || !mgr) return;

    const u32 capacity = host_free_id_count(*srv);
    const u32 grant_count = std::min(count, capacity);
    if (grant_count < count)
        Msg("![xrRazom][idspace] lease: generator has only %u free — short grant (wanted %u)",
            capacity, count);
    if (!grant_count) return;

    lease.ids.reserve(lease.ids.size() + grant_count);
    if (out_ids)
        out_ids->reserve(out_ids->size() + grant_count);
    XrrWriter writer;
    writer.w_u16(static_cast<u16>(grant_count));
    u16 batch_min = u16(-1), batch_max = 0;
    for (u32 i = 0; i < grant_count; ++i)
    {
        const u16 id = srv->PerformIDgen(u16(-1));
        lease.ids.push_back(id);
        s_host_lease_owner[id] = netid;
        if (out_ids) out_ids->push_back(id);
        else         writer.w_u16(id);
        if (id < batch_min) batch_min = id;
        if (id > batch_max) batch_max = id;
    }

    if (!out_ids)
        mgr->send_rpc_to(netid, XrrMsgType::ID_LEASE_GRANT, writer.buf);
    Msg("[xrRazom][idspace] lease: %s %u ids [%u..%u] to peer %llu (outstanding %u)",
        out_ids ? "minted inline" : "granted", grant_count, u32(batch_min), u32(batch_max),
        netid, (u32)lease.ids.size());
}

void xrr::idspace::host_grant_lease(u64 netid, u32 count)
{
    // A re-sent CLIENT_READY (transition/rejoin) supersedes the old lease.
    host_free_lease(netid);

    HostLease& lease = s_host_leases[netid];
    host_mint_into_lease(netid, lease, count);
    if (lease.ids.empty())
        s_host_leases.erase(netid);
}

u32 xrr::idspace::host_mint_lease_inline(u64 netid, u32 count, xr_vector<u16>& out_ids)
{
    host_free_lease(netid);

    HostLease& lease = s_host_leases[netid];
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
    auto& lease_ids = it->second.ids;
    lease_ids.erase(std::remove(lease_ids.begin(), lease_ids.end(), id), lease_ids.end());
    s_host_lease_owner.erase(id);
}

u16 xrr::idspace::host_mint_possession_id()
{
    xrServer* srv = xrr_server();
    if (!srv) return u16(-1);
    if (!host_free_id_count(*srv))
    {
        Msg("![xrRazom][possess] possession mint: id generator exhausted");
        return u16(-1);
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
                if (++lost <= 8)
                {
                    char who[192];
                    xrr_describe_id_occupant(ids[i], who, sizeof(who));
                    Msg("![xrRazom][idspace] lease id %u of peer %llu already taken AT ALIFE LOAD "
                        "— occupant %s", u32(ids[i]), kv.first, who);
                }
                s_host_lease_owner.erase(ids[i]);
                ids.erase(ids.begin() + i);
            }
        }
    }
    Msg("[xrRazom][idspace] lease: re-reserved %u leased id(s) after alife load "
        "(%u lost to the loaded world)", kept, lost);
}

void xrr::idspace::host_audit_lease_records(pcstr when)
{
    xrServer* srv = xrr_server();
    if (!srv) return;

    u32 unreserved = 0;
    for (const auto& kv : s_host_leases)
        for (u16 id : kv.second.ids)
            if (srv->xrr_id_is_free(id) && ++unreserved <= 8)
                Msg("![xrRazom][idspace] lease id %u of peer %llu is NOT reserved (%s)",
                    u32(id), kv.first, when);
    if (unreserved)
        Msg("![xrRazom][idspace] lease audit (%s): %u leased id(s) not reserved in the generator",
            when, unreserved);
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
    if (s_peer_world_state->lease_from_queue)
    {
        Msg("[xrRazom][idspace] lease: %u ids in WORLD_CREATE already taken by the await step — not re-stashed",
            count);
        return;
    }
    s_peer_lease_stash.assign(ids, ids + count);
    Msg("[xrRazom][idspace] lease: %u ids stashed from WORLD_CREATE — applied before the world's first mint",
        count);
}

void xrr::idspace::peer_stash_queued_lease(const u16* ids, u32 count)
{
    s_peer_lease_stash.assign(ids, ids + count);
    s_peer_world_state->lease_from_queue = true;
    Msg("[xrRazom][idspace] lease: %u ids stashed from the queued WORLD_CREATE — applied in the build",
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

void xrr::idspace::peer_pool_withdraw(u16 id)
{
    const auto it = std::find(s_peer_pool.begin(), s_peer_pool.end(), id);
    if (it == s_peer_pool.end()) return;
    s_peer_pool.erase(it);

    if (s_pool_world_gen != s_world_gen)
    {
        Msg("![xrRazom][idspace] lease pool withdraw: id %u belongs to a PREVIOUS world "
            "(gen %u != %u) — forgotten, not freed", u32(id), s_pool_world_gen, s_world_gen);
        return;
    }
    if (xrServer* srv = xrr_server())
        srv->FreeID(id, 0);
}

void xrr::idspace::peer_prepare_world_ids(const char* tag)
{
    // A second bump would mark the pool just applied as a previous world's, so
    // its undrawn ids would be forgotten instead of freed.
    if (s_peer_world_state->world_ids_prepared) return;
    s_peer_world_state->world_ids_prepared = true;

    // Before the lease apply, so the lease is stamped with this world's generation.
    peer_note_world_built();
    if (xrr_peer())
        Msg("[xrRazom][idspace] world ids prepared at %s: generation %u", tag, s_world_gen);
    // Before the first fresh mint, so every one draws the pool.
    peer_apply_stashed_lease();
}

void xrr::idspace::peer_reset_world_ids_latch()
{
    *s_peer_world_state = {};
}

u16 xrr_lease_draw()
{
    XrrPeer* peer = xrr_peer();
    if (!peer)
        return 0xffff;

    if (s_peer_pool.empty())
    {
        if (s_peer_pool_granted_total)
        {
            ++s_peer_starved_mints;
            Msg("![xrRazom][idspace] lease pool DRY — falling back to local fresh mint (starved %u)",
                s_peer_starved_mints);
        }
        return 0xffff;
    }

    const u16 id = s_peer_pool.back();
    s_peer_pool.pop_back();

    const bool refill_unanswered = s_peer_refill_in_flight
        && Device.dwFrame - s_peer_refill_asked_frame > REFILL_RETRY_FRAMES;
    if ((!s_peer_refill_in_flight || refill_unanswered) && s_peer_pool.size() < REFILL_AT)
    {
        s_peer_refill_in_flight = true;
        s_peer_refill_asked_frame = Device.dwFrame;
        const u16 wanted = static_cast<u16>(xrr::idspace::LEASE_INITIAL - s_peer_pool.size());
        XrrWriter writer;
        writer.w_u64(peer->net.get_my_snetid());
        writer.w_u16(wanted);
        peer->net.send_to_host_reliable(XrrMsgType::ID_LEASE_REFILL, writer.buf);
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

void xrr_handle_id_lease_refill(XrrUp& up)
{
    const u64 claimed = up.rd.r_u64();
    const u16 wanted  = up.rd.r_u16();
    if (!up.rd.good()) return;

    // The connection is the identity; the payload netid is only a claim.
    const u64 sender_netid = up.sender;
    if (sender_netid != claimed)
        Msg("![xrRazom][idspace] lease refill claims netid %llu but the sender is %llu — using the sender",
            claimed, sender_netid);
    xrr::idspace::host_refill_lease(sender_netid, wanted);
}
