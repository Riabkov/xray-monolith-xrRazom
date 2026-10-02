#include "stdafx.h"
#include "xrr_world_seed.h"
#include "xrr_world_objects.h"
#include "xrr_mirror_map.h"
#include "xrr_join_chunk.h"
#include "xrr_item_se_data.h"
#include "../player/xrr_player_sync.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "Level.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <chrono>

static bool owned_by_another_channel(CSE_Abstract* se)
{
    if (smart_cast<CSE_ALifeItem*>(se)) return true;               // world-items channel
    if (smart_cast<CSE_ALifeCreatureAbstract*>(se)) return true;   // mirror channel
    if (smart_cast<CSE_ALifeHelicopter*>(se)) return true;         // heli channel
    if (smart_cast<CSE_ALifeOnlineOfflineGroup*>(se)) return true; // squad channel
    if (xrr_is_sleep_deployable_section(se->s_name.c_str())) return true;  // stash channel owns beds
    if (xrr_is_break_spawn_debris(se)) return true;                // world-object channel owns debris
    return false;
}

bool xrr_is_static_world_seed_se(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (se->m_tSpawnID != ALife::_SPAWN_ID(-1)) return false;      // all.spawn content
    CSE_ALifeObject* ao = smart_cast<CSE_ALifeObject*>(se);
    // flCanSave directly, never can_save(): PHSkeleton overrides it with need_save().
    // Cleared, it marks xrRazom's own peer-side mints; zones are exempt because
    // mods spawn them non-saved.
    if (!ao) return false;
    if (!ao->m_flags.test(CSE_ALifeObject::flCanSave) && !smart_cast<CSE_ALifeCustomZone*>(se))
        return false;
    return !owned_by_another_channel(se);
}

// Unlike the seed, all.spawn statics are in scope: a mod can hang se_object
// state on them. Actor and avatars are out: their store is per-machine.
static bool is_se_mutation_eligible(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (se->ID == 0 || xrr_is_player_dummy(u16(se->ID))) return false;
    return !owned_by_another_channel(se);
}

// Broken-prop debris: GenSpawnReplace stamps source_id, nothing else sets it.
bool xrr_is_break_spawn_debris(CSE_Abstract* se)
{
    CSE_PHSkeleton* phs = smart_cast<CSE_PHSkeleton*>(se);
    return phs && phs->source_id != u16(-1);
}

// Host-side send

// Count-field sentinels. BEGIN resets the peer's stash, so a stale one from an
// aborted world build can't leak into the next, even through an empty burst.
static constexpr u16 XRR_SEED_BEGIN = 0xFFFF;
// Entries apply on arrival instead of joining the world-create stash.
static constexpr u16 XRR_SEED_DELTA = 0xFFFE;
// A batch of se_object mutations. Shares JOIN_WORLD_SEED's reliable stream so
// it can't overtake the fixture's creation delta.
static constexpr u16 XRR_SEED_SE_MUTATE = 0xFFFD;

// Entry: u16 id, u16 spawn_len + Spawn_Write(TRUE), u16 update_len +
// UPDATE_Write, then the flag-gated se_object blob.
static u32 write_seed_entry(XrrWriter& w, CSE_ALifeDynamicObject* se)
{
    NET_Packet pkt;
    se->Spawn_Write(pkt, TRUE);

    w.w_u16(se->ID);
    w.w_u16(u16(pkt.B.count));
    w.w_raw(pkt.B.data, u16(pkt.B.count));
    u32 bytes = 6 + pkt.B.count;

    pkt.w_begin(M_UPDATE);
    se->UPDATE_Write(pkt);
    w.w_u16(u16(pkt.B.count));
    w.w_raw(pkt.B.data, u16(pkt.B.count));
    bytes += pkt.B.count;

    const size_t before = w.buf.size();
    xrr_write_se_blob_field(w, xrr_capture_item_se_blob(static_cast<u16>(se->ID)));
    bytes += u32(w.buf.size() - before);

    return bytes;
}

// Host-side: ids peers already hold, via the join walk or an earlier delta.
// Saveable fixtures only: a non-saved one vanishes at the next world rebuild
// with no release hook, and its stale id would suppress the next tenant's delta.
static xr_set<u16> s_host_seeded;

struct SeSentState
{
    u32 crc;
    u32 shape_crc;   // blob minus number magnitudes
    u32 ms;
};
static xr_set<u16>              s_se_dirty;
static xr_map<u16, SeSentState> s_se_last_sent;
static u32                      s_se_last_flush_ms = 0;

// Caps one id at 2 messages/s however hard its mod writes.
static constexpr u32 XRR_SE_FLUSH_MS = 500;

// Heartbeat for a blob that only drifts numerically (the receiver re-derives
// it); a shape change (key/string/bool) ships on the next flush regardless.
static constexpr u32 XRR_SE_ANALOG_MS = 10000;

void xrr_world_seed_forget(u16 id)
{
    s_host_seeded.erase(id);
    // A stale crc would suppress the first mutation of the id's next tenant.
    s_se_dirty.erase(id);
    s_se_last_sent.erase(id);
}

void xrr_world_seed_clear()
{
    s_host_seeded.clear();
    s_se_dirty.clear();
    s_se_last_sent.clear();
}

void xrr_mark_se_object_dirty(u16 id)
{
    // Storing a received blob goes through se_save_var too.
    if (xrr_se_apply_in_progress()) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;
    CSE_Abstract* se = alife->objects().object(id, true);
    if (!se) return;

    if (smart_cast<CSE_ALifeItem*>(se))
    {
        xrr_enqueue_parts_resync(id);
        return;
    }
    if (mgr->is_host() && is_se_mutation_eligible(se))
        s_se_dirty.insert(id);
}

void xrr_send_world_seed(HSteamNetConnection conn, u64 netid)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    {
        XrrWriter begin;
        begin.w_u16(XRR_SEED_BEGIN);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::JOIN_WORLD_SEED, begin.buf);
    }

    xr_map<shared_str, u32> census;
    u32 bytes = 0;
    u32 blob_only = 0;

    JoinBulkChunker c(conn, XrrMsgType::JOIN_WORLD_SEED);
    for (const auto& kv : alife->objects().objects())
    {
        CSE_ALifeDynamicObject* se = kv.second;

        if (xrr_is_static_world_seed_se(se))
        {
            c.next_entry();
            bytes += write_seed_entry(c.w, se);
            if (se->m_flags.test(CSE_ALifeObject::flCanSave))
                s_host_seeded.insert(static_cast<u16>(se->ID));

            ++census[se->s_name];
            continue;
        }

        // Blob-only entry (spawn_len 0) for se_object state on a non-seed static.
        // Not added to s_host_seeded, which gates creation deltas only.
        if (!is_se_mutation_eligible(se)) continue;
        xr_vector<u8> blob = xrr_capture_item_se_blob(static_cast<u16>(se->ID));
        if (blob.empty()) continue;

        c.next_entry();
        c.w.w_u16(u16(se->ID));
        c.w.w_u16(0);   // spawn_len — nothing to create
        c.w.w_u16(0);   // update_len
        const size_t before = c.w.buf.size();
        xrr_write_se_blob_field(c.w, blob);
        bytes += 6 + u32(c.w.buf.size() - before);
        ++blob_only;
    }
    const u32 total = c.finish();

    Msg("[xrRazom][worldseed] seed -> peer %llu: %u entries, %u bytes, %u chunks "
        "(%u blob-only)",
        netid, total, bytes, c.chunks(), blob_only);
    u32 logged = 0, rest_secs = 0, rest_objs = 0;
    for (const auto& kv : census)
    {
        if (logged < 256)
        {
            Msg("[xrRazom][worldseed]   %4u x %s", kv.second, kv.first.c_str());
            ++logged;
        }
        else
        {
            ++rest_secs;
            rest_objs += kv.second;
        }
    }
    if (rest_secs)
        Msg("[xrRazom][worldseed]   ... +%u sections / %u objects more", rest_secs, rest_objs);
}

void xrr_send_world_seed_delta(CSE_Abstract* se)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    // Skips the host's own load-time online burst, unrecorded: the join walk seeds these.
    if (!mgr->has_active_peers()) return;

    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (!dyn) return;

    // A re-online of a fixture peers already hold, not a new one. An unrecorded
    // zone can't re-online: a restrictor never switches offline.
    if (dyn->m_flags.test(CSE_ALifeObject::flCanSave)
        && !s_host_seeded.insert(static_cast<u16>(dyn->ID)).second) return;

    XrrWriter w;
    w.w_u16(XRR_SEED_DELTA);
    write_seed_entry(w, dyn);
    // send_rpc_all skips peers still building their world, and the insert above
    // would then suppress this fixture for them forever.
    mgr->send_rpc_all_incl_joining(XrrMsgType::JOIN_WORLD_SEED, w.buf);

    Msg("[xrRazom][worldseed] delta -> peers: id=%u sec=%s (%u bytes)",
        u32(dyn->ID), dyn->s_name.c_str(), u32(w.buf.size()));
}

// Peer-side stash

namespace
{
    xr_vector<u8> s_stash_bytes;
    u32           s_stash_count = 0;

    // Blobs a world-create apply couldn't store: the storage manager isn't
    // reliably up at that seam. tick() flushes them once xrr_se_data_ready().
    struct PendingBlob { u16 id; xr_vector<u8> blob; };
    xr_vector<PendingBlob> s_pending_blobs;

    // Entries whose id is still held by local ghost content the id-space sweep
    // hasn't freed yet. Retried, not overwritten; the seed can't just run after
    // the sweep, since scripts that read treasure caches need it first.
    struct PendingRetry { xr_vector<u8> bytes; u32 first_frame; bool bring_online; };
    xr_vector<PendingRetry> s_pending_retries;

    // Lamps and projectors are held offline until the world settles: a light
    // whose CObject is born before that stays dark all session.
    struct HeldOnline { u16 id; shared_str section; };  // section: fingerprint against id-pool reuse
    xr_vector<HeldOnline> s_online_held;
    u32 s_postload_frames = 0;
    constexpr u32 XRR_SEED_SETTLE_FRAMES = 120;  // ~2 s past precache

    void restore_held_online(const char* reason)
    {
        if (s_online_held.empty()) return;

        u32 restored = 0;
        const CALifeSimulator* alife = ai().get_alife();
        if (alife)
        {
            for (const HeldOnline& h : s_online_held)
            {
                CSE_ALifeDynamicObject* se = alife->objects().object(h.id, true);
                if (se && se->s_name == h.section)
                {
                    se->can_switch_online(true);
                    ++restored;
                }
            }
        }
        Msg("[xrRazom][worldseed] online hold released (%s): %u of %u fixtures",
            reason, restored, u32(s_online_held.size()));
        s_online_held.clear();
    }

    // Past this the id genuinely belongs to someone else.
    constexpr u32 XRR_SEED_RETRY_FRAMES = 3000;

    // Every received mutation waits here for its fixture; newest blob per id wins.
    struct PendingMutation { u16 id; shared_str section; xr_vector<u8> blob; u32 first_frame; };
    xr_vector<PendingMutation> s_pending_mutations;

    void queue_se_mutation(u16 id, const shared_str& section, xr_vector<u8>&& blob)
    {
        for (PendingMutation& pm : s_pending_mutations)
        {
            if (pm.id != id) continue;
            pm.section = section;
            pm.blob    = std::move(blob);
            return;
        }
        PendingMutation pm;
        pm.id          = id;
        pm.section     = section;
        pm.blob        = std::move(blob);
        pm.first_frame = 0;
        s_pending_mutations.push_back(std::move(pm));
    }

    struct SeedApplyStats { u32 applied = 0, present = 0, taken = 0, bad = 0, blobs = 0, deferred = 0; };

    void store_seed_blob(u16 id, xr_vector<u8>&& blob, bool defer, SeedApplyStats& st)
    {
        if (blob.empty()) return;
        if (defer || !xrr_se_data_ready())
        {
            s_pending_blobs.push_back({ id, std::move(blob) });
            ++st.deferred;
            return;
        }
        XrrReader br(blob.data(), blob.size());
        xrr_read_item_se_data(br, id);
        ++st.blobs;
    }

    // Every field, blob included, must be read before any `continue`, or the
    // reader desyncs every entry behind it.
    void apply_seed_entries(XrrReader& rd, bool bring_online, bool defer_blobs,
                            SeedApplyStats& st, bool allow_retry)
    {
        const CALifeSimulator* alife_c = ai().get_alife();
        xrServer* srv = g_pGameLevel ? Level().Server : nullptr;
        if (!alife_c || !srv)
        {
            Msg("![xrRazom][worldseed] apply: no alife/server");
            ++st.bad;
            return;
        }
        CALifeSimulator* alife = const_cast<CALifeSimulator*>(alife_c);

        while (rd.good() && rd.p < rd.end)
        {
            const u8* entry_begin = rd.p;   // entry start, saved for the retry queue

            const u16 id        = rd.r_u16();
            const u16 spawn_len = rd.r_u16();
            XrrStrView spawn    = rd.r_str_raw(spawn_len);
            const u16 upd_len   = rd.r_u16();
            XrrStrView upd      = rd.r_str_raw(upd_len);
            xr_vector<u8> blob;
            const bool blob_ok  = xrr_read_se_blob_field(rd, blob);
            if (!rd.good() || !blob_ok) { ++st.bad; break; }

            // Blob-only entry for an id the peer's own world build produced; if
            // it's absent, the worlds disagree on static content: report, don't retry.
            if (!spawn_len)
            {
                if (alife_c->objects().object(id, true))
                    store_seed_blob(id, std::move(blob), defer_blobs, st);
                else
                {
                    Msg("![xrRazom][worldseed] blob-only id=%u absent locally — dropped", u32(id));
                    ++st.bad;
                }
                continue;
            }

            const u8* entry_end = rd.p;
            auto queue_retry = [&]()
            {
                if (!allow_retry) return;
                // Field-by-field, not brace-init: xr_vector's braced forms bind to
                // the explicit count ctor and silently produce the wrong buffer.
                PendingRetry pr;
                pr.bytes.assign(entry_begin, entry_end);
                pr.first_frame   = Device.dwFrame;
                pr.bring_online  = bring_online;
                s_pending_retries.push_back(std::move(pr));
            };

            NET_Packet pkt;
            if (spawn_len > sizeof(pkt.B.data) || upd_len > sizeof(pkt.B.data))
            {
                ++st.bad;
                continue;
            }
            pkt.B.count = spawn_len;
            std::memcpy(pkt.B.data, spawn.ptr, spawn_len);

            u16 pkt_id;
            pkt.r_begin(pkt_id);
            if (pkt_id != M_SPAWN) { ++st.bad; continue; }
            string128 section;
            pkt.r_stringZ(section);

            // Already present with this section: the host's blob still lands.
            if (CSE_Abstract* existing = alife_c->objects().object(id, true))
            {
                if (0 == xr_strcmp(existing->s_name.c_str(), section))
                {
                    ++st.present;
                    store_seed_blob(id, std::move(blob), defer_blobs, st);
                    continue;
                }
                Msg("![xrRazom][worldseed] id=%u wears %s locally (wire %s) — %s",
                    u32(id), existing->s_name.c_str(), section,
                    allow_retry ? "queued for retry" : "skipped");
                ++st.taken;
                queue_retry();
                continue;   // deliberately no blob: that id is a different entity
            }

            // Probe first: PerformIDgen on a taken id asserts, and a fixture at a
            // freshly minted id would break every id-keyed sync.
            if (xrr_adopt_host_id(id, section) == u16(-1)) { ++st.taken; queue_retry(); continue; }

            CSE_Abstract* se = F_entity_Create(section);
            if (!se)
            {
                Msg("![xrRazom][worldseed] can't create entity '%s' (id=%u)", section, u32(id));
                ++st.bad;
                continue;
            }
            CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
            if (!dyn)
            {
                F_entity_Destroy(se);
                ++st.bad;
                continue;
            }

            dyn->Spawn_Read(pkt);
            VERIFY(dyn->ID == id);

            NET_Packet upkt;
            upkt.B.count = upd_len;
            std::memcpy(upkt.B.data, upd.ptr, upd_len);
            u16 upkt_id;
            upkt.r_begin(upkt_id);
            if (upkt_id != M_UPDATE)
            {
                F_entity_Destroy(se);
                ++st.bad;
                continue;
            }
            dyn->UPDATE_Read(upkt);

            srv->PerformIDgen(id);   // safe: probed free above, same tick, nothing allocates between
            alife->register_object(dyn, true);
            dyn->m_bALifeControl = true;

            // Deltas too: one can arrive once the world exists but before it settles.
            // Not dwPrecacheFrame: precache is armed only after the world build returns.
            const bool held = s_postload_frames <= XRR_SEED_SETTLE_FRAMES
                           && (smart_cast<CSE_ALifeObjectHangingLamp*>(dyn) != nullptr ||
                               smart_cast<CSE_ALifeObjectProjector*>(dyn) != nullptr)
                           && dyn->can_switch_online();
            if (held)
            {
                dyn->can_switch_online(false);
                s_online_held.push_back({ static_cast<u16>(dyn->ID), dyn->s_name });
            }

            // Blob after registration: se_save_var resolves alife_object(id).
            store_seed_blob(id, std::move(blob), defer_blobs, st);

            // Runtime only: at world-create a-life onlines by proximity, and a
            // load-time spawn never renders anyway.
            if (bring_online && !held && !dyn->m_bOnline)
                alife->add_online(dyn, true);

            ++st.applied;
        }
    }
}

void xrr::worldseed::peer_stash_chunk(XrrReader& rd)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;

    const u16 count = rd.r_u16();
    if (!rd.good()) return;

    if (count == XRR_SEED_BEGIN)
    {
        if (!s_stash_bytes.empty())
            Msg("[xrRazom][worldseed] stash: dropping %u stale entries (new burst)", s_stash_count);
        s_stash_bytes.clear();
        s_stash_count = 0;
        // Restore, not drop: teardown order isn't guaranteed, and a fixture left
        // pinned in a surviving world would never online again.
        restore_held_online("new burst");
        // Left settled from the previous world, it would skip the next build's hold.
        s_postload_frames = 0;
        return;
    }
    if (count == XRR_SEED_DELTA)
    {
        // Join window: no world yet, so it joins the stash for world-create.
        if (!g_pGameLevel || !Level().Server)
        {
            s_stash_bytes.insert(s_stash_bytes.end(), rd.p, rd.end);
            ++s_stash_count;
            Msg("[xrRazom][worldseed] delta stashed — no world yet (join window)");
            return;
        }

        SeedApplyStats st;
        apply_seed_entries(rd, /*bring_online*/ true, /*defer_blobs*/ false, st,
                           /*allow_retry*/ true);
        Msg("[xrRazom][worldseed] delta applied: %u (present=%u taken=%u bad=%u)",
            st.applied, st.present, st.taken, st.bad);
        return;
    }
    if (count == XRR_SEED_SE_MUTATE)
    {
        const u16 n = rd.r_u16();
        u16 taken = 0;
        bool truncated = false;
        for (u16 i = 0; i < n && rd.good(); ++i)
        {
            // Read every field before any reject, or the rest of the batch desyncs.
            const u16  id  = rd.r_u16();
            XrrStrView sec = rd.r_str();
            xr_vector<u8> blob;
            const bool blob_ok = xrr_read_se_blob_field(rd, blob);
            if (!rd.good() || !blob_ok) { truncated = true; break; }

            string128 secbuf;
            xrr_copy_strview(secbuf, sec);
            // Never applied here: a single apply site keeps a newer batch from
            // overtaking an older one the queue still holds.
            queue_se_mutation(id, shared_str(secbuf), std::move(blob));
            ++taken;
        }
        if (truncated)
            Msg("![xrRazom][sestore] mutate batch TRUNCATED: %u/%u entries read, "
                "%u dropped — sender and receiver disagree on the entry format",
                u32(taken), u32(n), u32(n - taken));
        Msg("[xrRazom][sestore] mutate rx: %u ids (%u pending)",
            u32(taken), u32(s_pending_mutations.size()));
        return;
    }
    if (!count) return;

    s_stash_bytes.insert(s_stash_bytes.end(), rd.p, rd.end);
    s_stash_count += count;
}

void xrr::worldseed::peer_drop_stashed_seed()
{
    if (!s_stash_bytes.empty())
        Msg("[xrRazom][worldseed] stash: dropping %u entries (session end)", s_stash_count);
    s_stash_bytes.clear();
    s_stash_count = 0;

    if (!s_pending_blobs.empty())
        Msg("[xrRazom][worldseed] stash: dropping %u pending blobs (session end)",
            u32(s_pending_blobs.size()));
    s_pending_blobs.clear();

    if (!s_pending_retries.empty())
        Msg("[xrRazom][worldseed] stash: dropping %u pending retries (session end)",
            u32(s_pending_retries.size()));
    s_pending_retries.clear();

    if (!s_pending_mutations.empty())
        Msg("[xrRazom][sestore] stash: dropping %u pending mutations (session end)",
            u32(s_pending_mutations.size()));
    s_pending_mutations.clear();

    restore_held_online("session end");
}

void xrr::worldseed::peer_apply_stashed_seed()
{
    if (s_stash_bytes.empty())
    {
        if (xrr_is_peer_session())
            Msg("[xrRazom][worldseed] apply seam: stash empty");
        s_stash_count = 0;
        return;
    }

    xr_vector<u8> bytes;
    bytes.swap(s_stash_bytes);
    const u32 announced = s_stash_count;
    s_stash_count = 0;

    const auto t0 = std::chrono::steady_clock::now();
    SeedApplyStats st;

    XrrReader rd(bytes.data(), bytes.size());
    apply_seed_entries(rd, /*bring_online*/ false, /*defer_blobs*/ true, st,
                       /*allow_retry*/ true);

    const u32 ms = u32(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count());
    Msg("[xrRazom][worldseed] seed applied: %u/%u (present=%u taken=%u bad=%u) "
        "blobs=%u deferred=%u in %u ms",
        st.applied, announced, st.present, st.taken, st.bad, st.blobs, st.deferred, ms);
}

// Deferred work drained per tick

namespace
{
    void drain_pending_retries()
    {
        if (s_pending_retries.empty()) return;

        const CALifeSimulator* alife = ai().get_alife();
        if (!alife || !g_pGameLevel || !Level().Server) return;

        const u32 now = Device.dwFrame;
        auto w = s_pending_retries.begin();
        for (auto r = s_pending_retries.begin(); r != s_pending_retries.end(); ++r)
        {
            if (r->bytes.size() < 2) continue;              // malformed — drop
            u16 id;
            std::memcpy(&id, r->bytes.data(), 2);           // entry starts with the id

            // Probe, not re-apply: an occupied id would log "wears X locally" every tick.
            if (alife->objects().object(id, true))
            {
                if (now - r->first_frame <= XRR_SEED_RETRY_FRAMES)
                {
                    if (w != r) *w = std::move(*r);
                    ++w;
                }
                else
                {
                    Msg("![xrRazom][worldseed] retry gave up: id=%u still held after %u frames",
                        u32(id), XRR_SEED_RETRY_FRAMES);
                }
                continue;
            }

            SeedApplyStats st;
            XrrReader rr(r->bytes.data(), r->bytes.size());
            apply_seed_entries(rr, r->bring_online, /*defer_blobs*/ false, st,
                               /*allow_retry*/ false);      // no re-queue: the id was free
            Msg("[xrRazom][worldseed] retry applied: id=%u (applied=%u taken=%u bad=%u blobs=%u)",
                u32(id), st.applied, st.taken, st.bad, st.blobs);
        }
        s_pending_retries.erase(w, s_pending_retries.end());
    }

    void flush_pending_blobs()
    {
        if (s_pending_blobs.empty()) return;
        if (!xrr_se_data_ready()) return;

        const CALifeSimulator* alife = ai().get_alife();
        if (!alife) return;

        u32 stored = 0, orphan = 0;
        for (PendingBlob& pb : s_pending_blobs)
        {
            // se_save_var silently no-ops on a fixture released since the apply.
            if (!alife->objects().object(pb.id, true)) { ++orphan; continue; }
            XrrReader br(pb.blob.data(), pb.blob.size());
            xrr_read_item_se_data(br, pb.id);
            ++stored;
        }

        Msg("[xrRazom][worldseed] deferred blobs flushed: %u stored, %u orphaned",
            stored, orphan);
        s_pending_blobs.clear();
    }

    void drain_pending_mutations()
    {
        if (s_pending_mutations.empty()) return;
        // Gates the whole pass so the deadline below only ever counts time spent
        // waiting for the fixture itself.
        if (!g_pGameLevel || !xrr_se_data_ready()) return;
        const CALifeSimulator* alife = ai().get_alife();
        if (!alife) return;

        const u32 now = Device.dwFrame;
        auto w = s_pending_mutations.begin();
        for (auto m = s_pending_mutations.begin(); m != s_pending_mutations.end(); ++m)
        {
            // Section fingerprint: never land on the next tenant of a recycled id.
            CSE_Abstract* se = alife->objects().object(m->id, true);
            if (se && 0 == xr_strcmp(se->s_name.c_str(), m->section.c_str()))
            {
                XrrReader br(m->blob.data(), m->blob.size());
                xrr_apply_se_blob_replace(br, m->id);
                Msg("[xrRazom][sestore] mutate applied: id=%u sec=%s",
                    u32(m->id), m->section.c_str());
                continue;
            }

            if (!m->first_frame) m->first_frame = now;
            if (now - m->first_frame > XRR_SEED_RETRY_FRAMES)
            {
                Msg("![xrRazom][sestore] mutation gave up: id=%u sec=%s never arrived",
                    u32(m->id), m->section.c_str());
                continue;
            }
            if (w != m) *w = std::move(*m);
            ++w;
        }
        s_pending_mutations.erase(w, s_pending_mutations.end());
    }

    // Host: coalesced broadcast of the se_save_var dirty set.
    void flush_se_mutations()
    {
        if (s_se_dirty.empty()) return;

        XrrNetManager* mgr = XrrNetManager::get();
        if (!mgr || !mgr->is_session_active() || !mgr->is_host()) { s_se_dirty.clear(); return; }
        // Nobody listening: the join walk carries current state to later arrivals.
        if (!mgr->has_active_peers()) { s_se_dirty.clear(); return; }

        const u32 now = Device.dwTimeGlobal;
        if (now - s_se_last_flush_ms < XRR_SE_FLUSH_MS) return;
        s_se_last_flush_ms = now;

        const CALifeSimulator* alife = ai().get_alife();
        if (!alife) { s_se_dirty.clear(); return; }

        // Cleared up front so a failed send's re-armed ids wait for the next flush.
        xr_vector<u16> dirty;
        dirty.assign(s_se_dirty.begin(), s_se_dirty.end());
        s_se_dirty.clear();

        XrrWriter              body;
        xr_vector<u16>         staged_ids;
        xr_vector<SeSentState> staged_state;

        // crcs commit only on a successful send: the channel is edge-triggered, and
        // a write-once mod never writes again to recover a dropped state.
        auto emit = [&]()
        {
            if (staged_ids.empty()) return;

            XrrWriter w;
            w.w_u16(XRR_SEED_SE_MUTATE);
            w.w_u16(u16(staged_ids.size()));
            w.buf.insert(w.buf.end(), body.buf.begin(), body.buf.end());
            // incl_joining: a joining peer's join walk may already be past this change.
            const bool sent = mgr->send_rpc_all_incl_joining(XrrMsgType::JOIN_WORLD_SEED, w.buf);

            if (sent)
            {
                for (size_t i = 0; i < staged_ids.size(); ++i)
                    s_se_last_sent[staged_ids[i]] = staged_state[i];
                Msg("[xrRazom][sestore] mutate -> peers: %u ids (%u bytes)",
                    u32(staged_ids.size()), u32(w.buf.size()));
            }
            else
            {
                for (u16 id : staged_ids)
                    s_se_dirty.insert(id);
                Msg("![xrRazom][sestore] mutate send failed: %u ids re-armed for the next flush",
                    u32(staged_ids.size()));
            }

            staged_ids.clear();
            staged_state.clear();
            body.buf.clear();
        };

        for (u16 id : dirty)
        {
            CSE_Abstract* se = alife->objects().object(id, true);
            if (!se) continue;                          // gone — the release voice already spoke
            if (!is_se_mutation_eligible(se)) continue;

            xr_vector<u8> blob = xrr_capture_item_se_blob(id);
            const u32 crc = blob.empty() ? 0 : crc32(blob.data(), u32(blob.size()));
            auto it = s_se_last_sent.find(id);
            if (it != s_se_last_sent.end() && it->second.crc == crc) continue;

            const u32 shape_crc = xrr_se_blob_shape_crc(blob);
            if (it != s_se_last_sent.end() && it->second.shape_crc == shape_crc
                && now - it->second.ms < XRR_SE_ANALOG_MS)
            {
                // Re-arm, not drop: the set clears per flush.
                s_se_dirty.insert(id);
                continue;
            }

            // Flush before the write so one oversized entry still ships whole.
            if (body.buf.size() > XRR_BULK_CHUNK_BYTES - 256)
                emit();

            staged_ids.push_back(id);
            staged_state.push_back({ crc, shape_crc, now });
            body.w_u16(id);
            body.w_str(se->s_name.c_str());
            xrr_write_se_blob_field(body, blob);
        }
        emit();
    }
}

void xrr::worldseed::forget_pending_retry(u16 id)
{
    for (auto it = s_pending_retries.begin(); it != s_pending_retries.end(); ++it)
    {
        if (it->bytes.size() < 2) continue;
        u16 pending_id;
        std::memcpy(&pending_id, it->bytes.data(), 2);
        if (pending_id != id) continue;

        Msg("[xrRazom][worldseed] retry dropped: id=%u released by host before it landed", u32(id));
        s_pending_retries.erase(it);
        return;
    }
}

void xrr::worldseed::forget_pending_mutation(u16 id)
{
    for (auto it = s_pending_mutations.begin(); it != s_pending_mutations.end(); ++it)
    {
        if (it->id != id) continue;
        Msg("[xrRazom][sestore] mutation dropped: id=%u released by host before it landed", u32(id));
        s_pending_mutations.erase(it);
        return;
    }
}

void xrr::worldseed::tick()
{
    // Retries first, so a fixture landing this tick gets its blob flushed and
    // its queued mutation applied the same tick.
    drain_pending_retries();
    flush_pending_blobs();
    drain_pending_mutations();

    if (g_pGameLevel && Device.dwPrecacheFrame == 0)
        ++s_postload_frames;
    else
        s_postload_frames = 0;
    if (s_postload_frames > XRR_SEED_SETTLE_FRAMES)
        restore_held_online("postload settle");

    flush_se_mutations();
}
