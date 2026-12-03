#include "stdafx.h"
#include "xrr_world_seed.h"
#include "xrr_world_objects.h"
#include "xrr_mirror_map.h"
#include "xrr_item_se_data.h"
#include "xrr_entity_release.h"
#include "xrr_creation_rows.h"
#include "xrr_squad_rows.h"
#include "../player/xrr_player_sync.h"
#include "../net/xrr_send.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "../ai/xrr_ai_broadcast.h"
#include "Level.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"

static bool owned_by_another_channel(CSE_Abstract* se)
{
    if (smart_cast<CSE_ALifeItem*>(se)) return true;               // world-items channel
    if (smart_cast<CSE_ALifeCreatureAbstract*>(se)) return true;   // mirror channel
    if (smart_cast<CSE_ALifeOnlineOfflineGroup*>(se)) return true; // squad channel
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
bool xrr_is_world_fixture_se(CSE_Abstract* se)
{
    if (!se || se->ID_Parent != u16(-1)) return false;
    if (se->ID == 0 || xrr_is_player_dummy(u16(se->ID))) return false;
    return !owned_by_another_channel(se);
}

// Destroy debris (GenSpawnReplace) and live split copies (SpawnCopy) carry a
// source_id until the next save clears it (ClientSave → CSE_PHSkeleton::load). The host
// decides only at that save whether a piece is kept, so a piece never saved yet matches
// whichever way it will go.
bool xrr_is_break_spawn_debris(CSE_Abstract* se)
{
    CSE_PHSkeleton* phs = smart_cast<CSE_PHSkeleton*>(se);
    return phs && phs->source_id != u16(-1);
}

// Host-side send

// WORLD_FIXTURE sub-actions, by leading u16 sentinel. Both share one reliable
// stream, so a mutation can't overtake its fixture's creation.
static constexpr u16 XRR_SEED_SE_MUTATE = 0xFFFD;

struct SeSentState
{
    u32 crc;
    u32 shape_crc;   // blob minus number magnitudes
    u32 ms;
};
// Keyed on the world's ids, so a level change keeps it and a save load does not.
struct HostWorldSeedWorldState
{
    xr_set<u16>              se_dirty;
    xr_map<u16, SeSentState> se_last_sent;
};
static XrrPerWorld<HostWorldSeedWorldState> s_host_world;
static u32                                 s_se_last_flush_ms = 0;   // a throttle no seam resets

// Caps one id at 2 messages/s however hard its mod writes.
static constexpr u32 XRR_SE_FLUSH_MS = 500;

// Heartbeat for a blob that only drifts numerically (the receiver re-derives
// it); a shape change (key/string/bool) ships on the next flush regardless.
static constexpr u32 XRR_SE_ANALOG_MS = 10000;

void xrr_world_seed_forget(u16 id)
{
    // A stale crc would suppress the first mutation of the id's next tenant.
    s_host_world->se_dirty.erase(id);
    s_host_world->se_last_sent.erase(id);
}

void xrr_world_seed_end_world()
{
    xrr::squadrows::host_clear();
}

void xrr_mark_se_object_dirty(u16 id)
{
    // Storing a received blob goes through se_save_var too.
    if (xrr_se_apply_in_progress()) return;

    XrrHost* host = xrr_host();
    if (!host && !xrr_peer()) return;

    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;
    CSE_Abstract* se = alife->objects().object(id, true);
    if (!se) return;

    if (smart_cast<CSE_ALifeItem*>(se))
    {
        xrr_enqueue_parts_resync(id);
        return;
    }
    if (host && xrr_is_world_fixture_se(se))
        s_host_world->se_dirty.insert(id);
}

// Peer side

namespace
{
    // A build's item m_data riders, stored once xrr_se_data_ready().
    struct PendingBlob { u16 id; xr_vector<u8> blob; };
    xr_vector<PendingBlob> s_pending_blobs;

    // Non-item creation rows wait until the world has settled: a light whose CObject
    // is born before that stays dark all session.
    u32 s_postload_frames = 0;
    constexpr u32 XRR_SEED_SETTLE_FRAMES = 120;   // ~2 s past precache
    constexpr u32 XRR_SEED_RETRY_FRAMES  = 3000;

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

    void flush_pending_blobs()
    {
        if (s_pending_blobs.empty()) return;
        if (!xrr_se_data_ready()) return;

        const CALifeSimulator* alife = ai().get_alife();
        if (!alife) return;

        // Moved out first: each apply drops its id from s_pending_blobs.
        const xr_vector<PendingBlob> blobs = std::move(s_pending_blobs);
        s_pending_blobs.clear();
        u32 stored = 0, orphan = 0;
        for (const PendingBlob& pb : blobs)
        {
            // se_save_var silently no-ops on a fixture released since the apply.
            if (!alife->objects().object(pb.id, true)) { ++orphan; continue; }
            // The build stored the se half; a live state since then may have replaced it.
            XrrReader br(pb.blob.data(), pb.blob.size());
            xrr_read_item_se_data(br, pb.id, XrrSeHalves::MdataOnly);
            ++stored;
        }

        Msg("[xrRazom][worldseed] deferred blobs flushed: %u stored, %u orphaned",
            stored, orphan);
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
        auto write_pos = s_pending_mutations.begin();
        for (auto read_pos = s_pending_mutations.begin(); read_pos != s_pending_mutations.end(); ++read_pos)
        {
            // Section fingerprint: never land on the next tenant of a recycled id.
            CSE_Abstract* se = alife->objects().object(read_pos->id, true);
            if (se && 0 == xr_strcmp(se->s_name.c_str(), read_pos->section.c_str()))
            {
                XrrReader br(read_pos->blob.data(), read_pos->blob.size());
                xrr_apply_se_blob_replace(br, read_pos->id);
                Msg("[xrRazom][sestore] mutate applied: id=%u sec=%s",
                    u32(read_pos->id), read_pos->section.c_str());
                continue;
            }

            // The fixture's creation row is still waiting; the mutation waits as long as it does.
            if (!read_pos->first_frame || xrr::creationrows::peer_parked(read_pos->id)) read_pos->first_frame = now;
            if (now - read_pos->first_frame > XRR_SEED_RETRY_FRAMES)
            {
                Msg("![xrRazom][sestore] mutation gave up: id=%u sec=%s never arrived",
                    u32(read_pos->id), read_pos->section.c_str());
                continue;
            }
            if (write_pos != read_pos) *write_pos = std::move(*read_pos);
            ++write_pos;
        }
        s_pending_mutations.erase(write_pos, s_pending_mutations.end());
    }

    // Coalesced broadcast of the se_save_var dirty set.
    void host_flush_se_mutations(XrrHost& host)
    {
        HostWorldSeedWorldState& world = *s_host_world;
        if (world.se_dirty.empty()) return;

        // Nobody listening: each later peer's cut carries current state.
        if (!host.net.has_active_peers()) { world.se_dirty.clear(); return; }

        const u32 now = Device.dwTimeGlobal;
        if (now - s_se_last_flush_ms < XRR_SE_FLUSH_MS) return;
        s_se_last_flush_ms = now;

        const CALifeSimulator* alife = ai().get_alife();
        if (!alife) { world.se_dirty.clear(); return; }

        // Cleared up front so a failed send's re-armed ids wait for the next flush.
        xr_vector<u16> dirty;
        dirty.assign(world.se_dirty.begin(), world.se_dirty.end());
        world.se_dirty.clear();

        XrrWriter              body;
        xr_vector<u16>         staged_ids;
        xr_vector<SeSentState> staged_state;

        // crcs commit only on a successful send: the channel is edge-triggered, and
        // a write-once mod never writes again to recover a dropped state.
        auto emit = [&]()
        {
            if (staged_ids.empty()) return;

            XrrWriter writer;
            writer.w_u16(XRR_SEED_SE_MUTATE);
            writer.w_u16(u16(staged_ids.size()));
            writer.buf.insert(writer.buf.end(), body.buf.begin(), body.buf.end());
            // A peer not yet cut gets the current blobs in its cut.
            const bool sent = xrr_send(host, XrrMsgType::WORLD_FIXTURE, writer.buf);

            if (sent)
            {
                for (size_t i = 0; i < staged_ids.size(); ++i)
                    world.se_last_sent[staged_ids[i]] = staged_state[i];
                Msg("[xrRazom][sestore] mutate -> peers: %u ids (%u bytes)",
                    u32(staged_ids.size()), u32(writer.buf.size()));
            }
            else
            {
                for (u16 id : staged_ids)
                    world.se_dirty.insert(id);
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
            if (!xrr_is_world_fixture_se(se)) continue;

            // Its creation row, still queued, captures the blob when it is written.
            if (xrr_creation_rows_pending(id)) continue;

            xr_vector<u8> blob = xrr_capture_item_se_blob(id);
            const u32 crc = blob.empty() ? 0 : crc32(blob.data(), u32(blob.size()));
            auto it = world.se_last_sent.find(id);
            if (it != world.se_last_sent.end() && it->second.crc == crc) continue;

            const u32 shape_crc = xrr_se_blob_shape_crc(blob);
            if (it != world.se_last_sent.end() && it->second.shape_crc == shape_crc
                && now - it->second.ms < XRR_SE_ANALOG_MS)
            {
                // Re-arm, not drop: the set clears per flush.
                world.se_dirty.insert(id);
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

void xrr::worldseed::peer_handle_fixture(XrrReader& rd)
{
    const u16 lead = rd.r_u16();
    if (!rd.good()) return;

    if (lead == XRR_FIXTURE_DELTA)
    {
        xrr::creationrows::peer_handle(rd);
        return;
    }
    if (lead == XRR_SEED_SE_MUTATE)
    {
        const u16 count = rd.r_u16();
        u16 taken = 0;
        bool truncated = false;
        for (u16 i = 0; i < count && rd.good(); ++i)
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
                u32(taken), u32(count), u32(count - taken));
        Msg("[xrRazom][sestore] mutate rx: %u ids (%u pending)",
            u32(taken), u32(s_pending_mutations.size()));
        return;
    }
    Msg("![xrRazom][worldseed] rx: unknown sub-action 0x%04X — dropped", u32(lead));
}

void xrr::worldseed::defer_blob(u16 id, xr_vector<u8>&& blob)
{
    s_pending_blobs.push_back({ id, std::move(blob) });
}

void xrr::worldseed::forget_pending_blob(u16 id)
{
    s_pending_blobs.erase(std::remove_if(s_pending_blobs.begin(), s_pending_blobs.end(),
                                         [id](const PendingBlob& pb) { return pb.id == id; }),
                          s_pending_blobs.end());
}

void xrr::worldseed::peer_drop_pending()
{
    if (!s_pending_blobs.empty())
        Msg("[xrRazom][worldseed] dropping %u pending blobs", u32(s_pending_blobs.size()));
    s_pending_blobs.clear();

    xrr::creationrows::peer_drop_pending();

    if (!s_pending_mutations.empty())
        Msg("[xrRazom][sestore] dropping %u pending mutations", u32(s_pending_mutations.size()));
    s_pending_mutations.clear();
    s_postload_frames = 0;
}

bool xrr::worldseed::peer_settled()
{
    return s_postload_frames > XRR_SEED_SETTLE_FRAMES;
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

void xrr::worldseed::peer_tick()
{
    if (g_pGameLevel && Device.dwPrecacheFrame == 0)
        ++s_postload_frames;
    else
        s_postload_frames = 0;

    // Creations first, so a fixture landing this tick gets its queued mutation
    // applied the same tick.
    xrr::creationrows::peer_tick();
    flush_pending_blobs();
    drain_pending_mutations();
}

void xrr::worldseed::host_tick(XrrHost& host)
{
    host_flush_se_mutations(host);
}
