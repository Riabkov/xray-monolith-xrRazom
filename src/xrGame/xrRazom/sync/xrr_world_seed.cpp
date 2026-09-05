#include "stdafx.h"
#include "xrr_world_seed.h"
#include "xrr_world_objects.h"   // xrr_is_sleep_deployable_section
#include "xrr_mirror_map.h"      // xrr_adopt_host_id
#include "xrr_join_chunk.h"
#include "xrr_item_se_data.h"    // se_object blob rider + apply-in-progress flag
#include "../player/xrr_player_sync.h"  // xrr_enqueue_parts_resync
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"  // xrr_is_peer_session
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

// ── Filter ─────────────────────────────────────────────────────────────────

// Classes another channel owns end to end. Shared by the seed cargo filter and
// the se_object mutation filter below so the two can never drift apart.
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
    // flCanSave read directly, never via can_save(): the PHSkeleton classes
    // override that virtual to need_save() (a different flag on a different
    // member), so it cannot answer "is this one of our cleared-flag sync
    // artifacts" — same direct read peer_owned_anchor uses.
    if (!ao || !ao->m_flags.test(CSE_ALifeObject::flCanSave)) return false;
    return !owned_by_another_channel(se);
}

// se_object mutation scope: the seed's class exclusions WITHOUT its
// runtime-mint and flCanSave tests, so all.spawn statics a mod hung state on
// are in scope too — every id here is one both machines hold by construction
// under the shared id space. The actor and the peer avatars are world-parented
// and pass everything else, so they are excluded by name: their store is
// per-machine and replicating the host's is the actor-pstor smell.
static bool is_se_mutation_eligible(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (se->ID == 0 || xrr_is_player_dummy(u16(se->ID))) return false;
    return !owned_by_another_channel(se);
}

// Debris minted by CPHDestroyable::GenSpawnReplace when a prop breaks. It is
// runtime, parentless and flCanSave-true, so it passes every other test here —
// but it belongs to the world-object channel, whose immediate add_online +
// mark_interesting physics tracking is what a piece born already-moving needs.
// The discriminator is the engine's own: GenSpawnReplace stamps source_id with
// the destroyed object's id (PHDestroyable.cpp), and CSE_PHSkeleton's ctor
// leaves it u16(-1) otherwise (xrServer_Objects.cpp) — the field is even
// commented "for break only". Nothing else in the engine sets it.
bool xrr_is_break_spawn_debris(CSE_Abstract* se)
{
    CSE_PHSkeleton* phs = smart_cast<CSE_PHSkeleton*>(se);
    return phs && phs->source_id != u16(-1);
}

// ── Host-side send ─────────────────────────────────────────────────────────
// Entry: u16 id, u16 spawn_len + Spawn_Write(TRUE) blob, u16 update_len +
// UPDATE_Write blob — the CALifeObjectRegistry::save pair, so every subclass
// field (anomaly shape, car config, level-changer story id) rides with zero
// per-class code. The id is duplicated ahead of the blobs so the peer can run
// its identity checks before creating anything.

// Per-burst reset marker (real chunk counts never approach it): a stale stash
// from an aborted world build must not leak into the next one, and a burst
// with zero entries still has to clear it.
static constexpr u16 XRR_SEED_BEGIN = 0xFFFF;

// Runtime-delta marker in the same count field: the entries after it apply on
// arrival rather than joining the world-create stash. Same entry format, so one
// writer and one apply loop serve both paths.
static constexpr u16 XRR_SEED_DELTA = 0xFFFE;

// Third marker in the same field: a batch of se_object MUTATIONS — the Lua-side
// per-object store changing after creation, which the entry format's one-shot
// blob rider has no way to voice. Its own entry grammar (id + section + blob
// field, no CSE packets) and REPLACE apply semantics, so a key the host deleted
// dies on the peer. Sharing 0xB1's reliable ordered stream is the point: a
// mutation can never overtake the creation it mutates.
static constexpr u16 XRR_SEED_SE_MUTATE = 0xFFFD;

// One entry: u16 id, u16 spawn_len + Spawn_Write(TRUE), u16 update_len +
// UPDATE_Write, then the flag-gated se_object blob. The engine packets carry
// every subclass field (lamp light data, anomaly shape, car config); the blob
// carries the Lua-side per-object state the packets cannot see.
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
static xr_set<u16> s_host_seeded;

// Host-side mutation voice: ids the se_save_var wrap marked since the last
// flush, plus what was last sent for each. The crcs are the change gate — a mod
// that re-writes identical state every update must cost no wire, and one that
// re-writes DRIFTING state every update must cost no more than the heartbeat.
struct SeSentState
{
    u32 crc;         // whole blob — nothing at all moved
    u32 shape_crc;   // blob minus number magnitudes — see below
    u32 ms;
};
static xr_set<u16>              s_se_dirty;
static xr_map<u16, SeSentState> s_se_last_sent;
static u32                      s_se_last_flush_ms = 0;

// Coalescing window. A toggle the player can see is worth ~half a second of
// latency; the bound that matters is that one id costs at most 2 messages/s
// however hard its mod writes.
static constexpr u32 XRR_SE_FLUSH_MS = 500;

// Rate for an id whose blob only DRIFTS. Mod binders recompute an analog scalar
// every update and persist it through se_save_var — Hideout Furniture's lamp
// burns fuel into "condition", its harvester stamps a "last_time_sec" clock —
// and an exact-crc gate calls every one of those a change, so three lit lamps
// cost 6 messages/s forever. A time-derived scalar the receiver re-derives off
// the same synced clock; a change of SHAPE (a key, a string, a bool) it cannot,
// and that still crosses on the next flush. Traded away: a numbers-only write
// that is NOT drift — an id, a reset to a sentinel — reads the same, so inside a
// continuously writing id's stream it waits for the heartbeat too. Measured from
// the last SEND, so a rarely-writing id is already past it and crosses at once.
static constexpr u32 XRR_SE_ANALOG_MS = 10000;

void xrr_world_seed_forget(u16 id)
{
    s_host_seeded.erase(id);
    // Both mutation maps are id-keyed and id pools recycle: a stale crc would
    // silently suppress the first mutation of the number's next tenant.
    s_se_dirty.erase(id);
    s_se_last_sent.erase(id);
}

void xrr_world_seed_clear()
{
    s_host_seeded.clear();
    s_se_dirty.clear();
    s_se_last_sent.clear();
}

// The se_save_var wrap fires for every role and every entity class, so this is
// where a write is routed to the channel that OWNS its class — the same
// taxonomy owned_by_another_channel encodes for the seed cargo. Items ride the
// item channels (the drain decides which of them a role may actually voice);
// parentless eligible fixtures ride the D3 seed mutation channel, host-only.
// Design: docs/plans/xrr_parts_ownership.md §2.
void xrr_mark_se_object_dirty(u16 id)
{
    // Re-storing what a peer/host just sent goes through se_save_var too.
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
            s_host_seeded.insert(static_cast<u16>(se->ID));

            ++census[se->s_name];
            continue;
        }

        // Not seed cargo — the peer's own world build produces this entity —
        // but a mod may have hung se_object state on it host-side (Hideout
        // Furniture converting a map-native lamp via is_world_obj). Ride that
        // state in on a BLOB-ONLY entry (spawn_len 0), so rejoin delivers what
        // the runtime mutation channel delivers. Deliberately NOT recorded in
        // s_host_seeded: that set gates creation deltas, and an all.spawn
        // static never takes that path.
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

    // Census histogram (gate 1): the check is the section families, not an
    // exact total — an aged host save legitimately seeds more.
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

    // Hosting starts before the host's own world finishes onlining its fixtures,
    // so without this every seeded fixture that comes online during load pays a
    // Spawn_Write + blob capture and broadcasts to nobody. Skipped ids are not
    // recorded either: the join walk sends and records them when a peer arrives.
    if (!mgr->has_active_peers()) return;

    CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se);
    if (!dyn) return;

    // Already theirs — this is a re-online of a fixture the join seed carried,
    // not a new one. Without this every bubble transition over the ~1k seeded
    // fixtures would re-broadcast a full CSE packet.
    if (!s_host_seeded.insert(static_cast<u16>(dyn->ID)).second) return;

    XrrWriter w;
    w.w_u16(XRR_SEED_DELTA);
    write_seed_entry(w, dyn);
    // Deliberately NOT send_rpc_all: that filters on is_ready, which a peer only
    // reaches after its world build. A fixture created inside a peer's join
    // window would be dropped for it and then suppressed forever by the
    // s_host_seeded insert above — missing for the whole session. The peer-side
    // no-world stash fallback exists precisely to absorb this case, and this is
    // what lets it be reached.
    mgr->send_rpc_all_incl_joining(XrrMsgType::JOIN_WORLD_SEED, w.buf);

    Msg("[xrRazom][worldseed] delta -> peers: id=%u sec=%s (%u bytes)",
        u32(dyn->ID), dyn->s_name.c_str(), u32(w.buf.size()));
}

// ── Peer-side stash ────────────────────────────────────────────────────────

namespace
{
    xr_vector<u8> s_stash_bytes;
    u32           s_stash_count = 0;

    // se_object blobs a world-create apply could not store yet. se_save_var
    // writes into alife_storage_manager's state, which is not reliably up at
    // that seam — flushed from tick() once xrr_se_data_ready() holds.
    struct PendingBlob { u16 id; xr_vector<u8> blob; };
    xr_vector<PendingBlob> s_pending_blobs;

    // Entries whose id is still held by peer-local content the host does not
    // have. That content is a ghost by definition, and the id-space sweep frees
    // it — on a fresh join the sweep now runs ahead of the seed at the same
    // world-create seam, but the save-load-rejoin path drops the LOAD_LEVEL
    // bitset and its ids stay occupied until the Phase-B catch-up sweep, so the
    // seed's first pass must not overwrite them. Re-probed from tick() until
    // the id frees. Reordering the seed behind that sweep is not an option: it
    // has to precede the world scripts that read treasure caches.
    struct PendingRetry { xr_vector<u8> bytes; u32 first_frame; bool bring_online; };
    xr_vector<PendingRetry> s_pending_retries;

    // Light-owning fixtures pinned can_switch_online(false) until the settle
    // drain: an engine light whose CObject is born before settled runtime stays
    // dark for the session, immune to turn_off/turn_on. ONLY those classes —
    // other renderables are fine born there, and holding the whole seed costs
    // seconds of furniture pop-in plus an online spike after entry. The settle
    // counter gates BOTH ends, not dwPrecacheFrame: PreCache is armed only
    // after the world build returns. Section fingerprint: id pools recycle.
    struct HeldOnline { u16 id; shared_str section; };
    xr_vector<HeldOnline> s_online_held;
    u32 s_postload_frames = 0;
    constexpr u32 XRR_SEED_SETTLE_FRAMES = 120;  // ~2 s past precache, world-items cadence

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

    // Generous: the observed sweep lag is ~8 s, and the only cost of waiting is
    // one queue slot. Past this the id is genuinely someone else's.
    constexpr u32 XRR_SEED_RETRY_FRAMES = 3000;

    // se_object mutations that could not be applied on arrival: no world yet
    // (JOIN_WORLD_SEED is join-flow, so a batch can land at menu time),
    // the fixture still parked in s_pending_retries behind the ghost sweep, or
    // the storage manager not up. Newest wins — a second mutation for a queued
    // id replaces the blob rather than queueing a generation nobody observes.
    // first_frame == 0 means the deadline has not started: it is stamped on the
    // first drain pass that could have applied, so a mutation does not expire
    // waiting for a world to exist.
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

    // Shared by the world-create stash apply and the runtime delta — one entry
    // format, one clone-from-CSE path.
    //
    // Every field of an entry, blob included, is read BEFORE any validation
    // branch: the loop rejects entries with `continue`, and a branch taken
    // before the blob field was consumed would leave the reader mid-entry and
    // desync every entry behind it.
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
            const u8* entry_begin = rd.p;   // for the retry queue — see PendingRetry

            const u16 id        = rd.r_u16();
            const u16 spawn_len = rd.r_u16();
            XrrStrView spawn    = rd.r_str_raw(spawn_len);
            const u16 upd_len   = rd.r_u16();
            XrrStrView upd      = rd.r_str_raw(upd_len);
            xr_vector<u8> blob;
            const bool blob_ok  = xrr_read_se_blob_field(rd, blob);
            if (!rd.good() || !blob_ok) { ++st.bad; break; }

            // Blob-only entry: se_object state for an id the peer's OWN world
            // build produced (an all.spawn static a mod hung state on). Nothing
            // to create, and nothing to retry — if the id is empty here the two
            // worlds disagree about their own static content, which is a
            // divergence to report, not to wait out.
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

            // Idempotent re-apply: this id already holds this section locally.
            // The blob still lands — the host is authoritative for it, and a
            // second seam re-storing the same keys is a no-op.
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

            // Probe-first adoption, skip-on-taken. Never PerformIDgen blind (a
            // taken id is an R_ASSERT CTD) and never mint identity-less — a
            // fixture at the wrong id poisons the id-keyed syncs the seed exists
            // for, and a fresh mint squats on a number the host will hand out.
            // Any hit here means world divergence; xrr_adopt_host_id's census is
            // the alarm for that.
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

            // See HeldOnline. Any apply path can land before settled runtime —
            // a delta arrives once the world exists, which is before it finished
            // loading.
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

            // Runtime only. At world-create the peer's own a-life onlines by
            // proximity, and a load-time spawn never registers with the renderer
            // (see engine notes) — mid-session neither applies, and the placer
            // may be standing next to it.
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
        // Restore, not drop: the pinned SEs belong to the world being replaced,
        // but teardown order is not guaranteed and a fixture left pinned in a
        // surviving world would never online again.
        restore_held_online("new burst");
        // A new burst precedes the world build it feeds; a counter left settled
        // by the previous world would skip the pin for the whole next build.
        s_postload_frames = 0;
        return;
    }
    if (count == XRR_SEED_DELTA)
    {
        // JOIN_WORLD_SEED is on the menu-time join-flow whitelist, and the host
        // keeps playing while a peer joins — so a delta can land before this peer
        // has a world. Fall back to the stash: identical entry format, and
        // world-create applies it with the rest of the seed.
        if (!g_pGameLevel || !Level().Server)
        {
            s_stash_bytes.insert(s_stash_bytes.end(), rd.p, rd.end);
            ++s_stash_count;
            Msg("[xrRazom][worldseed] delta stashed — no world yet (join window)");
            return;
        }

        // Mid-session: the world exists and Lua is up, so apply straight through
        // — including the blob, and online now rather than waiting for the peer's
        // own a-life proximity switch (the placer may be standing right there).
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
            // Every field before any branch: a reject that left the reader
            // mid-entry would desync every entry behind it.
            const u16  id  = rd.r_u16();
            XrrStrView sec = rd.r_str();
            xr_vector<u8> blob;
            const bool blob_ok = xrr_read_se_blob_field(rd, blob);
            if (!rd.good() || !blob_ok) { truncated = true; break; }

            string128 secbuf;
            xrr_copy_strview(secbuf, sec);
            // Queued rather than applied here, even when it could land now: the
            // drain runs later in this same frame (dispatch precedes
            // worldseed::tick in XrrNetManager::update), and a single apply site
            // is what stops a batch from overtaking an older generation the
            // queue is still holding for the same id.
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

    // Un-flushed blobs die with the session too: their ids belong to a world
    // that is going away, and id pools recycle.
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

// ── Peer-side apply ────────────────────────────────────────────────────────
// The vanilla clone-from-CSE path: F_entity_Create from the section read off
// the packet head, Spawn_Read + UPDATE_Read (mirrors CALifeObjectRegistry::
// get_object), then register into the local registries. Objects land OFFLINE
// at the host's gvid; the peer's own a-life onlines them by proximity exactly
// like all.spawn content (no add_online at load time — a load-time spawn never
// renders, see engine notes).

void xrr::worldseed::peer_apply_stashed_seed()
{
    if (s_stash_bytes.empty())
    {
        // Loud in a peer session: an empty stash at a seam means either a
        // genuinely empty seed or chunks that were not dispatched yet — the
        // silent variant of the latter cost a full test run. Quiet solo
        // (the seams run on every world create).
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
    // defer_blobs: this seam runs at world-create, ahead of the storage manager
    // being reliably loaded — tick() flushes them once it is.
    apply_seed_entries(rd, /*bring_online*/ false, /*defer_blobs*/ true, st,
                       /*allow_retry*/ true);

    const u32 ms = u32(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count());
    Msg("[xrRazom][worldseed] seed applied: %u/%u (present=%u taken=%u bad=%u) "
        "blobs=%u deferred=%u in %u ms",
        st.applied, announced, st.present, st.taken, st.bad, st.blobs, st.deferred, ms);
}

// ── Deferred work drained per tick ─────────────────────────────────────────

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

            // Probe rather than re-running the apply: a still-occupied id would
            // otherwise log its "wears X locally" line on every single tick.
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
            // The fixture can have been released between apply and flush; se_save_var
            // needs alife_object(id) to resolve or it silently no-ops.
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
        // Gating the whole pass, not each entry: below this point the only
        // thing a mutation can still be waiting for is its own fixture, which
        // is what makes the deadline stamp below meaningful.
        if (!g_pGameLevel || !xrr_se_data_ready()) return;
        const CALifeSimulator* alife = ai().get_alife();
        if (!alife) return;

        const u32 now = Device.dwFrame;
        auto w = s_pending_mutations.begin();
        for (auto m = s_pending_mutations.begin(); m != s_pending_mutations.end(); ++m)
        {
            // Section fingerprint, not mere presence: a queued mutation must
            // never land on whatever entity inherited a recycled id.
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
        // Same reasoning as the creation delta: with nobody listening the
        // capture + crc work is pure cost, and the join walk states current
        // state to whoever arrives later.
        if (!mgr->has_active_peers()) { s_se_dirty.clear(); return; }

        const u32 now = Device.dwTimeGlobal;
        if (now - s_se_last_flush_ms < XRR_SE_FLUSH_MS) return;
        s_se_last_flush_ms = now;

        const CALifeSimulator* alife = ai().get_alife();
        if (!alife) { s_se_dirty.clear(); return; }

        // Snapshot and clear up front: a failed send re-arms its ids below, and
        // that must land in the NEXT flush's set, not this one's iteration.
        xr_vector<u16> dirty;
        dirty.assign(s_se_dirty.begin(), s_se_dirty.end());
        s_se_dirty.clear();

        XrrWriter              body;
        xr_vector<u16>         staged_ids;
        xr_vector<SeSentState> staged_state;

        // One batch out. The crc is committed only on success: a failed reliable
        // send is a drop, not a retry, and this channel is edge-triggered — a
        // crc that claims "peers have this" after a drop hides the state until
        // the next genuine change, which for a write-once mod never comes.
        auto emit = [&]()
        {
            if (staged_ids.empty()) return;

            XrrWriter w;
            w.w_u16(XRR_SEED_SE_MUTATE);
            w.w_u16(u16(staged_ids.size()));
            w.buf.insert(w.buf.end(), body.buf.begin(), body.buf.end());
            // incl_joining for the delta's reason: a peer still in its join
            // window has no other way to hear a change the join walk missed.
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
                // Drift alone, inside the heartbeat. Re-arm rather than drop:
                // the set is cleared per flush, so an id let go here would wait
                // on the mod's NEXT write — and a binder whose last write was
                // the drifting one would leave the peer stale until a rejoin.
                s_se_dirty.insert(id);
                continue;
            }

            // Chunk on the channel's own cap, flushing BEFORE the write so a
            // single oversized entry still ships whole (JoinBulkChunker's rule;
            // it can't be reused here because it targets one connection and
            // this is a broadcast). Unbounded batches are reachable: the first
            // flush of a session has no crc baseline, so every dirty id ships
            // at once.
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
    // Retries first: a fixture that lands this tick can still defer its blob,
    // and the flush below (or the next tick's) picks it up. The mutation drain
    // follows for the same reason — a fixture that just landed can take its
    // queued mutation on the same tick.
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
