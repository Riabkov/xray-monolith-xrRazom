#include "stdafx.h"
#include "xrr_world_rows.h"
#include "xrr_world_seed.h"
#include "xrr_world_objects.h"
#include "xrr_item_se_data.h"
#include "xrr_creation_rows.h"
#include "xrr_host_row.h"
#include "xrr_item_facts.h"
#include "xrr_item_facts_host.h"
#include "../net/xrr_send.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_sockets.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "GameObject.h"
#include "ai_space.h"
#include "game_graph.h"
#include "level_graph.h"
#include "game_level_cross_table.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "alife_story_registry.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "WeaponMagazinedWGrenade.h"
#include "xrr_entity_release.h"
#include "xrCore/rt_compressor.h"
#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>
#include <algorithm>
#include <chrono>

int g_xrr_rows_codec      = XRR_ROWS_RTC;
int g_xrr_rows_drop_chunk = -1;

namespace
{
    using Clock = std::chrono::steady_clock;

    u32 ms_since(Clock::time_point t0)
    {
        return u32(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count());
    }

    pcstr codec_name(u8 codec)
    {
        switch (codec)
        {
        case XRR_ROWS_RTC:  return "rtc";
        case XRR_ROWS_RTC9: return "rtc9";
        default:            return "?";
        }
    }

    u8 current_codec()
    {
        return g_xrr_rows_codec == XRR_ROWS_RTC9 ? u8(XRR_ROWS_RTC9) : u8(XRR_ROWS_RTC);
    }

    // rtc9 compresses against this file when present, and the config
    // fingerprint does not cover it.
    bool has_rtc9_dict()
    {
        string_path fn;
        FS.update_path(fn, "$game_config$", "mp\\lzo-dict.bin");
        return FS.exist(fn) != nullptr;
    }

    void compress(u8 codec, const xr_vector<u8>& raw, xr_vector<u8>& out)
    {
        const u32 raw_size = u32(raw.size());
        out.resize(raw_size + raw_size / 16 + 64 + 3);   // LZO's documented worst case
        const u32 got = codec == XRR_ROWS_RTC
                      ? rtc_compress(out.data(), u32(out.size()), raw.data(), raw_size)
                      : rtc9_compress(out.data(), u32(out.size()), raw.data(), raw_size);
        out.resize(got);
    }

    // The LZO decoders are the unchecked variants: feed them only crc-verified input.
    u32 decompress(u8 codec, const xr_vector<u8>& packed, xr_vector<u8>& out, u32 raw_len)
    {
        out.resize(raw_len);
        return codec == XRR_ROWS_RTC
             ? rtc_decompress(out.data(), raw_len, packed.data(), u32(packed.size()))
             : rtc9_decompress(out.data(), raw_len, packed.data(), u32(packed.size()));
    }

    double ratio(size_t raw, size_t packed)
    {
        return packed ? double(raw) / double(packed) : 0.0;
    }

    void patch_u32(xr_vector<u8>& buf, size_t at, u32 value)
    {
        for (int i = 0; i < 4; ++i)
            buf[at + i] = u8(value >> (8 * i));
    }

    // Host: the row writer

    using Census = xr_map<shared_str, u32>;

    struct LevelStat { u32 rows = 0, bytes = 0; };

    struct FilterStat { u32 actor = 0, creatures = 0, squads = 0, debris = 0; };

    struct RowsBuild
    {
        XrrWriter          raw;
        xr_vector<u16>     ids;
        xr_map<u32, LevelStat> levels;   // the root's level; u32(-1) = no valid vertex
        FilterStat         filtered;
        Census             unsaved, redundant, child_unsaved, refresh_mismatch, refresh_unsaved;
        u32                refreshed = 0, mismatched = 0, conditions_rebaked = 0;
        u64                refresh_us = 0;
        u32                largest_row = 0;
        shared_str         largest_row_section;
    };

    // Roots another channel builds, or that the peer has none of yet.
    bool filter_root(CSE_ALifeDynamicObject* se, FilterStat& st)
    {
        if (se->ID == 0)                                      { ++st.actor;     return true; }
        if (se->cast_creature_abstract())                     { ++st.creatures; return true; }   // avatars too
        if (smart_cast<CSE_ALifeOnlineOfflineGroup*>(se))     { ++st.squads;    return true; }
        if (xrr_is_break_spawn_debris(se))                    { ++st.debris;    return true; }   // WORLD_OBJECT_SPAWN
        return false;
    }

    u32 level_of(const CSE_ALifeDynamicObject* se)
    {
        const CGameGraph& gg = ai().game_graph();
        if (!gg.valid_vertex_id(se->m_tGraphID)) return u32(-1);
        return gg.vertex(se->m_tGraphID)->level_id();
    }

    pcstr level_name(u32 level)
    {
        const auto& levels = ai().game_graph().header().levels();
        const auto it = level == u32(-1) ? levels.end() : levels.find(GameGraph::_LEVEL_ID(level));
        return it != levels.end() ? it->second.name().c_str() : "<no level>";
    }

    // Every field a CSE load overwrites, so a refresh lands in the row and never in
    // the host's entity.
    struct LoadTouched
    {
        xr_vector<u8> client_data;
        Fvector       position, angle;
        Flags8        ph_flags;
        SPHBonesData  bones;
        u16           source_id = u16(-1);
        xr_vector<CSE_ALifeCar::SDoorState>  doors;
        xr_vector<CSE_ALifeCar::SWheelState> wheels;
        float         car_health = 0.f;

        void take(CSE_ALifeDynamicObject* se)
        {
            client_data = se->client_data;
            position    = se->o_Position;
            angle       = se->o_Angle;
            if (CSE_PHSkeleton* ph = smart_cast<CSE_PHSkeleton*>(se))
            {
                ph_flags  = ph->_flags;
                bones     = ph->saved_bones;
                source_id = ph->source_id;
            }
            if (CSE_ALifeCar* car = smart_cast<CSE_ALifeCar*>(se))
            {
                doors      = car->door_states;
                wheels     = car->wheel_states;
                car_health = car->health;
            }
        }

        void put(CSE_ALifeDynamicObject* se)
        {
            se->client_data.swap(client_data);
            se->o_Position = position;
            se->o_Angle    = angle;
            if (CSE_PHSkeleton* ph = smart_cast<CSE_PHSkeleton*>(se))
            {
                ph->_flags     = ph_flags;
                ph->saved_bones = bones;
                ph->source_id  = source_id;
            }
            if (CSE_ALifeCar* car = smart_cast<CSE_ALifeCar*>(se))
            {
                car->door_states.swap(doors);
                car->wheel_states.swap(wheels);
                car->health = car_health;
            }
        }
    };

    // The vanilla save step (Objects_net_Save + Process_save) for one live object: an
    // online CSE holds only the last save's client_data and bones, or none since the
    // level loaded. On true the caller restores `kept` after writing the row.
    bool refresh_for_row(CSE_ALifeDynamicObject* se, LoadTouched& kept, RowsBuild& build)
    {
        if (!se->m_bOnline || !g_pGameLevel) return false;
        CGameObject* go = smart_cast<CGameObject*>(Level().Objects.net_Find(static_cast<u16>(se->ID)));
        if (!go || go->getDestroy() || !go->net_SaveRelevant()) return false;

        const auto t0 = Clock::now();
        kept.take(se);
        NET_Packet pkt;
        pkt.write_start();
        go->net_Save(pkt);
        pkt.read_start();
        CSE_Abstract* abs = se;
        abs->load(pkt);
        build.refresh_us += u64(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());

        if (pkt.r_tell() != pkt.w_tell())
        {
            kept.put(se);
            ++build.mismatched;
            ++build.refresh_mismatch[se->s_name];
            return false;
        }

        // Single-player net_Export ships no item pose, so the CSE still holds the drop point.
        if (se->ID_Parent == u16(-1) && smart_cast<CSE_ALifeItem*>(se))
        {
            se->o_Position = go->Position();
            go->XFORM().getXYZ(se->o_Angle);
        }
        ++build.refreshed;
        return true;
    }

    // Kept on the host CSE too: a later save or snapshot of it is then right as well.
    // True when a binder table corrected a stale CSE value.
    bool bake_item_condition(CSE_ALifeDynamicObject* se)
    {
        CSE_ALifeInventoryItem* ii = se->cast_inventory_item();
        if (!ii) return false;
        bool from_table = false;
        const float condition = xrr_item_condition_of_se(se, &from_table);
        const bool corrected = from_table && condition != ii->m_fCondition;
        ii->m_fCondition = condition;
        return corrected;
    }

    // The engine's own export into the record, as Process_update applies it each frame:
    // the row's fresh blob needs the magazines in the live mode's layout, and
    // XRR_ROW_MODES reads the modes from it. A row can go out before the next export.
    void export_live_weapon_into_record(CSE_ALifeDynamicObject* se)
    {
        if (!se->cast_item_weapon()) return;
        CGameObject* go = smart_cast<CGameObject*>(xrr_live_object(u16(se->ID)));
        if (!go || !go->net_Relevant()) return;
        NET_Packet pkt;
        pkt.write_start();
        go->net_Export(pkt);
        pkt.read_start();
        se->UPDATE_Read(pkt);
    }

    // CALifeObjectRegistry::save's row, children skipped by its rule. False: no row.
    bool write_subtree(const CALifeSimulator* alife, CSE_ALifeDynamicObject* se, u32 level, RowsBuild& build)
    {
        const size_t before = build.raw.buf.size();
        LoadTouched kept;
        const bool refreshed = refresh_for_row(se, kept, build);
        // The save walk filters after ClientSave: a destroyed or exploded object has just
        // turned flNotSave on.
        if (refreshed && !se->can_save() && !smart_cast<CSE_ALifeCustomZone*>(se))
        {
            kept.put(se);
            ++build.refresh_unsaved[se->s_name];
            return false;
        }
        export_live_weapon_into_record(se);   // first: its condition is q8
        if (bake_item_condition(se)) ++build.conditions_rebaked;
        NET_Packet pkt;
        se->Spawn_Write(pkt, TRUE);
        if (refreshed) kept.put(se);
        build.raw.w_u16(u16(pkt.B.count));
        build.raw.w_raw(pkt.B.data, u16(pkt.B.count));
        pkt.w_begin(M_UPDATE);
        se->UPDATE_Write(pkt);
        build.raw.w_u16(u16(pkt.B.count));
        build.raw.w_raw(pkt.B.data, u16(pkt.B.count));
        build.ids.push_back(u16(se->ID));

        const u32 row_bytes = u32(build.raw.buf.size() - before);
        if (row_bytes > build.largest_row)
        {
            build.largest_row         = row_bytes;
            build.largest_row_section = se->s_name;
        }
        LevelStat& ls = build.levels[level];
        ++ls.rows;
        ls.bytes += row_bytes;

        for (const ALife::_OBJECT_ID child_id : se->children)
        {
            CSE_ALifeDynamicObject* child = alife->objects().object(child_id, true);
            if (!child) continue;
            if (!child->can_save())
            {
                ++build.child_unsaved[child->s_name];
                continue;
            }
            write_subtree(alife, child, level, build);
        }
        return true;
    }

    // One row on the wire: u16 id, u16 len + Spawn_Write(TRUE), u16 len +
    // UPDATE_Write, the se blob field, then the flags (xrr_host_row_read).
    void write_row_entry(XrrWriter& writer, CSE_ALifeDynamicObject* se, bool strip_client_data, bool with_se,
                         u8 flags)
    {
        xr_vector<u8> kept_data;
        if (strip_client_data) kept_data.swap(se->client_data);
        export_live_weapon_into_record(se);
        bake_item_condition(se);
        NET_Packet pkt;
        se->Spawn_Write(pkt, TRUE);
        if (strip_client_data) se->client_data.swap(kept_data);

        writer.w_u16(u16(se->ID));
        writer.w_u16(u16(pkt.B.count));
        writer.w_raw(pkt.B.data, u16(pkt.B.count));
        pkt.w_begin(M_UPDATE);
        se->UPDATE_Write(pkt);
        writer.w_u16(u16(pkt.B.count));
        writer.w_raw(pkt.B.data, u16(pkt.B.count));
        xrr_write_se_blob_field(writer, with_se ? xrr_capture_item_se_blob(u16(se->ID)) : xr_vector<u8>());
        xrr_host_row_write_flags(writer, flags, se);
    }

    // write_subtree's child rule; the actor-class skip mirrors add_online_impl.
    void write_creature_children(XrrWriter& writer, const CALifeSimulator* alife, CSE_ALifeDynamicObject* parent,
                                 bool refresh, RowsBuild& build, u16& count)
    {
        for (const ALife::_OBJECT_ID child_id : parent->children)
        {
            CSE_ALifeDynamicObject* child = alife->objects().object(child_id, true);
            if (!child || child_id == 0 || !child->can_save() || smart_cast<CSE_ALifeCreatureActor*>(child))
                continue;
            LoadTouched kept;
            const bool refreshed = refresh && refresh_for_row(child, kept, build);
            if (refreshed && !child->can_save())
            {
                kept.put(child);
                continue;
            }
            // Without refresh this is the a-life thread's online edge: no client objects yet.
            write_row_entry(writer, child, false, true, refresh ? xrr_creation_row_flags(u16(child->ID)) : 0);
            if (refreshed) kept.put(child);
            ++count;
            write_creature_children(writer, alife, child, refresh, build, count);
        }
    }

    // write_subtree's rule, written as row entries.
    void write_creation_subtree(XrrWriter& writer, const CALifeSimulator* alife, CSE_ALifeDynamicObject* se,
                                RowsBuild& build, u16& count)
    {
        LoadTouched kept;
        const bool refreshed = refresh_for_row(se, kept, build);
        if (refreshed && !se->can_save() && !smart_cast<CSE_ALifeCustomZone*>(se))
        {
            kept.put(se);
            return;
        }
        write_row_entry(writer, se, false, true, xrr_creation_row_flags(u16(se->ID)));
        if (refreshed) kept.put(se);
        ++count;
        for (const ALife::_OBJECT_ID child_id : se->children)
        {
            CSE_ALifeDynamicObject* child = alife->objects().object(child_id, true);
            if (child && child->can_save())
                write_creation_subtree(writer, alife, child, build, count);
        }
    }

    void log_census(pcstr what, const Census& census)
    {
        u32 logged = 0, rest_secs = 0, rest_objs = 0;
        for (const auto& kv : census)
        {
            if (logged < 256)
            {
                Msg("[xrRazom][rows]   %s %4u x %s", what, kv.second, kv.first.c_str());
                ++logged;
            }
            else
            {
                ++rest_secs;
                rest_objs += kv.second;
            }
        }
        if (rest_secs)
            Msg("[xrRazom][rows]   %s ... +%u sections / %u objects more", what, rest_secs, rest_objs);
    }

    struct Cut
    {
        bool valid = false;
        u8   codec = 0;
        xr_vector<u8> packed;
        u32  packed_crc = 0;
        u32  raw_len = 0;
        u32  raw_crc = 0;
    };

    struct HostWorldRowsSessionState
    {
        Cut cut;
    };
    XrrPerSession<HostWorldRowsSessionState> s_host_session;
    u32  s_batch_depth = 0;

    void build_cut(const CALifeSimulator* alife, u64 netid)
    {
        RowsBuild build;
        build.raw.buf.reserve(8u << 20);
        const size_t count_at = build.raw.buf.size();
        build.raw.w_u32(0);

        const auto t_rows = Clock::now();
        for (const auto& kv : alife->objects().objects())
        {
            CSE_ALifeDynamicObject* se = kv.second;
            if (se->ID_Parent != 0xffff) continue;
            if (filter_root(se, build.filtered)) continue;
            if (se->redundant()) { ++build.redundant[se->s_name]; continue; }
            // The save walk, widened to non-saved zones: mods spawn them non-saved.
            if (!se->can_save() && !smart_cast<CSE_ALifeCustomZone*>(se))
            {
                ++build.unsaved[se->s_name];
                continue;
            }
            write_subtree(alife, se, level_of(se), build);
        }
        patch_u32(build.raw.buf, count_at, u32(build.ids.size()));
        const u32 rows_ms = ms_since(t_rows);

        const auto t_se = Clock::now();
        const size_t se_count_at = build.raw.buf.size();
        build.raw.w_u32(0);
        u32 se_count = 0;
        for (const u16 id : build.ids)
        {
            const xr_vector<u8> blob = xrr_capture_item_se_blob(id, /*for_cut*/ true);
            if (blob.empty()) continue;
            build.raw.w_u16(id);
            xrr_write_se_blob_field(build.raw, blob);
            ++se_count;
        }
        patch_u32(build.raw.buf, se_count_at, se_count);
        const u32 se_ms = ms_since(t_se);

        // The rows are vanilla's save format, which has no room for client-only state or
        // a scope section.
        const size_t flags_count_at = build.raw.buf.size();
        build.raw.w_u32(0);
        u32 flags_count = 0;
        for (const u16 id : build.ids)
        {
            const size_t entry_at = build.raw.buf.size();
            build.raw.w_u16(id);
            if (xrr_host_row_write_flags(build.raw, xrr_creation_row_flags(id), alife->objects().object(id, true)))
                ++flags_count;
            else
                build.raw.buf.resize(entry_at);
        }
        patch_u32(build.raw.buf, flags_count_at, flags_count);

        Cut& cut = s_host_session->cut;
        cut.valid   = true;
        cut.codec   = current_codec();
        cut.raw_len = u32(build.raw.buf.size());
        cut.raw_crc = crc32(build.raw.buf.data(), cut.raw_len);

        const auto t_c = Clock::now();
        compress(cut.codec, build.raw.buf, cut.packed);
        const u32 compress_ms = ms_since(t_c);
        cut.packed_crc = crc32(cut.packed.data(), u32(cut.packed.size()));

        Msg("[xrRazom][rows] cut for peer %llu: %u rows + %u se blobs + %u client flags, raw %u B -> %s %u B (%.2fx); "
            "serialize %u ms (rows %u, se %u), compress %u ms",
            netid, u32(build.ids.size()), se_count, flags_count, cut.raw_len, codec_name(cut.codec),
            u32(cut.packed.size()), ratio(cut.raw_len, cut.packed.size()),
            rows_ms + se_ms, rows_ms, se_ms, compress_ms);
        for (const auto& kv : build.levels)
            Msg("[xrRazom][rows]   level %-24s %6u rows %9u B", level_name(kv.first), kv.second.rows, kv.second.bytes);
        const FilterStat& filtered = build.filtered;
        Msg("[xrRazom][rows]   filtered roots: actor %u, creatures %u, squads %u, debris %u",
            filtered.actor, filtered.creatures, filtered.squads, filtered.debris);
        Msg("%s[xrRazom][rows]   refresh: %u live objects in %u ms, %u load/save mismatches, "
            "%u stale item conditions re-baked; largest row %u B (%s)",
            build.mismatched ? "!" : "", build.refreshed, u32(build.refresh_us / 1000),
            build.mismatched, build.conditions_rebaked, build.largest_row, build.largest_row_section.c_str());
        log_census("written unrefreshed (load/save mismatch)", build.refresh_mismatch);
        log_census("skipped (not saveable once refreshed)", build.refresh_unsaved);
        log_census("skipped (not saveable)", build.unsaved);
        log_census("skipped (redundant)", build.redundant);
        log_census("skipped (child not saveable)", build.child_unsaved);
    }

    void log_send_rate(HSteamNetConnection conn, u64 netid, u32 chunks, u32 queue_ms)
    {
        ISteamNetworkingSockets* sockets = SteamNetworkingSockets();
        ISteamNetworkingUtils*   utils   = SteamNetworkingUtils();
        if (!sockets || !utils) return;

        SteamNetConnectionRealTimeStatus_t st{};
        sockets->GetConnectionRealTimeStatus(conn, &st, 0, nullptr);

        auto cfg = [&](ESteamNetworkingConfigValue setting) -> int
        {
            int32 out = 0;
            size_t cb = sizeof(out);
            const auto result = utils->GetConfigValue(setting, k_ESteamNetworkingConfig_Connection, intptr_t(conn),
                                                 nullptr, &out, &cb);
            return (result == k_ESteamNetworkingGetConfigValue_OK
                 || result == k_ESteamNetworkingGetConfigValue_OKInherited) ? int(out) : -1;
        };

        Msg("[xrRazom][rows] cut -> peer %llu: %u chunks queued in %u ms; send rate %d B/s "
            "(config min %d, max %d), pending reliable %d B",
            netid, chunks, queue_ms, st.m_nSendRateBytesPerSecond,
            cfg(k_ESteamNetworkingConfig_SendRateMin), cfg(k_ESteamNetworkingConfig_SendRateMax),
            st.m_cbPendingReliable);
    }

    bool send_failed(HSteamNetConnection conn, u64 netid, pcstr what, u32 index, u32 chunks)
    {
        Msg("![xrRazom][rows] cut -> peer %llu: %s %u/%u send FAILED — closing the connection",
            netid, what, index, chunks);
        if (XrrNetManager* mgr = XrrNetManager::get())
            mgr->close_peer_conn(conn, "ui_xrr_session_lost_during_load");
        return false;
    }
}

bool xrr_world_rows_send(HSteamNetConnection conn, u64 netid)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return send_failed(conn, netid, "no a-life", 0, 0);

    // Pending creations go to the peers already holding a world, so the cut is
    // their joiner's only copy.
    xrr_creation_rows_host_tick();

    const Cut& cut = s_host_session->cut;
    const bool reuse = s_batch_depth && cut.valid && cut.codec == current_codec();
    if (reuse)
        Msg("[xrRazom][rows] cut for peer %llu: reusing the batch's cut (%u B %s)",
            netid, u32(cut.packed.size()), codec_name(cut.codec));
    else
        build_cut(alife, netid);

    constexpr u32 XRR_ROWS_CHUNK_BYTES = 64 * 1024;
    const u32 packed_len = u32(cut.packed.size());
    const u32 chunks     = (packed_len + XRR_ROWS_CHUNK_BYTES - 1) / XRR_ROWS_CHUNK_BYTES;

    // Checked up front: a send that overflows is dropped, not queued, and the
    // peer's world is built from these rows.
    {
        SteamNetConnectionRealTimeStatus_t st{};
        if (SteamNetworkingSockets()->GetConnectionRealTimeStatus(conn, &st, 0, nullptr) == k_EResultOK)
        {
            constexpr s64 XRR_ROWS_TAIL_BYTES = 256 * 1024;   // WORLD_CREATE + actor snapshot
            const s64 pending = s64(st.m_cbPendingReliable) + st.m_cbPendingUnreliable;
            if (pending + packed_len + XRR_ROWS_TAIL_BYTES > XRR_NET_SEND_BUFFER_BYTES)
            {
                Msg("![xrRazom][rows] cut -> peer %llu: %u B + %lld B pending would overflow the "
                    "%d B send buffer", netid, packed_len, pending, XRR_NET_SEND_BUFFER_BYTES);
                return send_failed(conn, netid, "buffer", 0, chunks);
            }
        }
    }

    {
        XrrWriter begin;
        begin.w_u16(XRR_ROWS_BEGIN);
        begin.w_u8(cut.codec);
        begin.w_u8(has_rtc9_dict() ? 1 : 0);
        if (!xrr_send_to_conn(conn, XrrMsgType::WORLD_ROWS, begin.buf))
            return send_failed(conn, netid, "BEGIN", 0, chunks);
    }

    const auto t0 = Clock::now();
    for (u32 i = 0; i < chunks; ++i)
    {
        if (int(i) == g_xrr_rows_drop_chunk)
        {
            g_xrr_rows_drop_chunk = -1;
            Msg("![xrRazom][rows] debug: chunk %u/%u NOT sent (xrr_rows_drop_chunk)", i, chunks);
            continue;
        }
        const u32 off = i * XRR_ROWS_CHUNK_BYTES;
        const u32 len = _min(XRR_ROWS_CHUNK_BYTES, packed_len - off);
        XrrWriter chunk;
        chunk.buf.reserve(4 + len);
        chunk.w_u16(XRR_ROWS_CHUNK);
        chunk.w_u16(u16(i));
        chunk.buf.insert(chunk.buf.end(), cut.packed.begin() + off, cut.packed.begin() + off + len);
        if (!xrr_send_to_conn(conn, XrrMsgType::WORLD_ROWS, chunk.buf))
            return send_failed(conn, netid, "chunk", i, chunks);
    }

    XrrWriter end;
    end.w_u16(XRR_ROWS_END);
    end.w_u16(u16(chunks));
    end.w_u32(packed_len);
    end.w_u32(cut.packed_crc);
    end.w_u32(cut.raw_len);
    end.w_u32(cut.raw_crc);
    if (!xrr_send_to_conn(conn, XrrMsgType::WORLD_ROWS, end.buf))
        return send_failed(conn, netid, "END", chunks, chunks);

    log_send_rate(conn, netid, chunks, ms_since(t0));
    return true;
}

void xrr_write_row_entry(XrrWriter& writer, CSE_ALifeDynamicObject* se)
{
    write_row_entry(writer, se, /*strip_client_data*/ false, /*with_se*/ false, /*flags*/ 0);
}

u16 xrr_write_creature_rows(XrrWriter& writer, CSE_ALifeDynamicObject* root, bool refresh_children)
{
    const size_t count_at = writer.buf.size();
    writer.w_u16(0);
    u16 count = 1;

    // A squad member can come online still holding a game vertex of another level:
    // synchronize_location keeps it while the position stays inside its level node.
    // The row carries the vertex the cross table gives for that node.
    const GameGraph::_GRAPH_ID gv = root->m_tGraphID;
    const u32 lv = root->m_tNodeID;
    const CGameGraph& gg = ai().game_graph();
    const CLevelGraph& lg = ai().level_graph();
    if (!gg.valid_vertex_id(gv) || gg.vertex(gv)->level_id() != lg.level_id())
    {
        if (!lg.valid_vertex_id(root->m_tNodeID) && lg.valid_vertex_position(root->o_Position))
            root->m_tNodeID = lg.vertex_id(root->o_Position);
        if (lg.valid_vertex_id(root->m_tNodeID))
            root->m_tGraphID = ai().cross_table().vertex(root->m_tNodeID).game_vertex_id();
    }
    write_row_entry(writer, root, /*strip_client_data*/ true, /*with_se*/ false, /*flags*/ 0);
    root->m_tGraphID = gv;
    root->m_tNodeID  = lv;
    if (const CALifeSimulator* alife = ai().get_alife())
    {
        RowsBuild build;
        write_creature_children(writer, alife, root, refresh_children, build, count);
    }
    writer.buf[count_at]     = u8(count);
    writer.buf[count_at + 1] = u8(count >> 8);
    return count;
}

bool xrr_world_rows_skips_root(CSE_ALifeDynamicObject* se)
{
    FilterStat st;
    return filter_root(se, st);
}

bool xrr_rows_carry_root(CSE_ALifeDynamicObject* se)
{
    return se->ID_Parent == 0xffff && !xrr_world_rows_skips_root(se) && !se->redundant()
        && (se->can_save() || smart_cast<CSE_ALifeCustomZone*>(se));
}

u16 xrr_write_creation_rows(XrrWriter& writer, CSE_ALifeDynamicObject* top)
{
    const size_t count_at = writer.buf.size();
    writer.w_u16(0);
    u16 count = 0;
    RowsBuild build;
    if (const CALifeSimulator* alife = ai().get_alife())
        write_creation_subtree(writer, alife, top, build, count);
    if (!count)
    {
        writer.buf.resize(count_at);
        return 0;
    }
    writer.buf[count_at]     = u8(count);
    writer.buf[count_at + 1] = u8(count >> 8);
    return count;
}

void xrr_world_rows_cut_done()
{
    if (!s_batch_depth)
        s_host_session->cut = Cut{};
}

XrrWorldRowsBatch::XrrWorldRowsBatch()
{
    ++s_batch_depth;
}

XrrWorldRowsBatch::~XrrWorldRowsBatch()
{
    if (--s_batch_depth == 0)
        s_host_session->cut = Cut{};
}

namespace
{
    // Section-fingerprinted: a recycled id must not inherit host ownership. Not declared:
    // the squad-beacon releases after the session step erase from it.
    xr_map<u16, shared_str> s_row_owned;
    // Ground items the last build made with the host's client_data, until a boot or a
    // move. Once one has been online, switch_offline clears its data anyway.
    xr_set<u16> s_row_data_kept;
}

void xrr_world_rows_end_session()
{
    s_row_owned.clear();
    s_row_data_kept.clear();
}

bool xrr_peer_keeps_row_client_data(u16 id)
{
    return !s_row_data_kept.empty() && s_row_data_kept.count(id);
}

bool xrr_world_rows_peer_owns(u16 id)
{
    const auto it = s_row_owned.find(id);
    if (it == s_row_owned.end()) return false;
    const CALifeSimulator* alife = ai().get_alife();
    const CSE_Abstract* se = alife ? alife->objects().object(id, true) : nullptr;
    return se && se->s_name == it->second;
}

void xrr_world_rows_note_owned(u16 id, const shared_str& section)
{
    s_row_owned[id] = section;
}

void xrr_world_rows_forget(u16 id)
{
    s_row_owned.erase(id);
    s_row_data_kept.erase(id);
}

void xrr_world_rows_drop_kept_data(u16 id)
{
    if (!s_row_data_kept.erase(id)) return;
    if (const CALifeSimulator* alife = ai().get_alife())
        if (CSE_Abstract* se = alife->objects().object(id, true))
            se->client_data.clear();
}

// Peer: the assembler

namespace
{
    enum class RowsState : u8 { Idle, InFlight, Ok, Failed };

    pcstr state_name(RowsState state)
    {
        switch (state)
        {
        case RowsState::Idle:     return "none received";
        case RowsState::InFlight: return "no END";
        case RowsState::Ok:       return "ok";
        default:                  return "failed";
        }
    }

    struct PeerRows
    {
        RowsState state     = RowsState::Idle;
        bool      expected  = false;
        bool      built     = false;
        u8        codec     = 0;
        bool      host_dict = false;
        u32       begin_ms  = 0;
        u32       received  = 0;
        xr_vector<xr_vector<u8>> chunks;
        xr_vector<u8> raw;   // the verified stream, held for the build
    };
    PeerRows s_peer;

    constexpr u32 XRR_ROWS_MAX_CHUNKS = 4096;
    constexpr u32 XRR_ROWS_MAX_RAW    = 256u << 20;

    void peer_fail(pcstr why)
    {
        Msg("![xrRazom][rows] rx FAILED: %s (%u chunks held)", why, s_peer.received);
        s_peer.state = RowsState::Failed;
        s_peer.chunks.clear();
        s_peer.raw.clear();
        s_peer.received = 0;
    }

    // The framing end to end: a row stream that parses but leaves bytes over is
    // still a writer/reader mismatch.
    bool walk_stream(const xr_vector<u8>& raw, u32& rows, u32& se, u32& flags)
    {
        XrrReader rd(raw.data(), raw.size());
        rows = rd.r_u32();
        for (u32 i = 0; i < rows && rd.good(); ++i)
        {
            rd.r_str_raw(rd.r_u16());
            rd.r_str_raw(rd.r_u16());
        }
        se = rd.r_u32();
        xr_vector<u8> blob;
        for (u32 i = 0; i < se && rd.good(); ++i)
        {
            rd.r_u16();
            if (!xrr_read_se_blob_field(rd, blob)) return false;
        }
        flags = rd.r_u32();
        u8 row_flags;
        xr_string scope_section;
        for (u32 i = 0; i < flags && rd.good(); ++i)
        {
            rd.r_u16();
            xrr_host_row_read_flags(rd, row_flags, scope_section);
        }
        return rd.good() && rd.cursor == rd.end;
    }
}

static void peer_begin(XrrReader& rd, u32 recv_ms)
{
    const u8   codec = rd.r_u8();
    const bool dict  = rd.r_u8() != 0;
    if (s_peer.state == RowsState::InFlight)
        Msg("![xrRazom][rows] rx: BEGIN drops an unfinished cut (%u chunks)", s_peer.received);

    s_peer.chunks.clear();
    s_peer.raw.clear();
    s_peer.received = 0;
    // Fixture traffic still queued belongs to the world this cut replaces.
    xrr::worldseed::peer_drop_pending();
    if (!rd.good() || codec > XRR_ROWS_RTC9)
    {
        peer_fail("BEGIN malformed");
        return;
    }
    s_peer.state     = RowsState::InFlight;
    s_peer.codec     = codec;
    s_peer.host_dict = dict;
    s_peer.begin_ms  = recv_ms;
    Msg("[xrRazom][rows] rx BEGIN: codec=%s", codec_name(codec));
}

static void peer_chunk(XrrReader& rd)
{
    const u16 idx = rd.r_u16();
    if (s_peer.state != RowsState::InFlight)
    {
        Msg("![xrRazom][rows] rx: chunk %u outside a cut (%s) — dropped", u32(idx), state_name(s_peer.state));
        return;
    }
    if (!rd.good() || rd.cursor == rd.end || idx >= XRR_ROWS_MAX_CHUNKS)
    {
        peer_fail("chunk malformed");
        return;
    }
    if (s_peer.chunks.size() <= idx)
        s_peer.chunks.resize(idx + 1);
    if (!s_peer.chunks[idx].empty())
    {
        peer_fail("duplicate chunk");
        return;
    }
    s_peer.chunks[idx].assign(rd.cursor, rd.end);
    ++s_peer.received;
}

static void peer_end(XrrReader& rd, u32 recv_ms)
{
    const u32 count      = rd.r_u16();
    const u32 packed_len = rd.r_u32();
    const u32 packed_crc = rd.r_u32();
    const u32 raw_len    = rd.r_u32();
    const u32 raw_crc    = rd.r_u32();
    if (s_peer.state != RowsState::InFlight)
    {
        Msg("![xrRazom][rows] rx: END outside a cut (%s) — dropped", state_name(s_peer.state));
        return;
    }
    if (!rd.good()) { peer_fail("END malformed"); return; }
    if (s_peer.received != count || s_peer.chunks.size() != count)
    {
        string128 why;
        xr_sprintf(why, "chunks missing: %u of %u", s_peer.received, count);
        peer_fail(why);
        return;
    }

    size_t held = 0;
    for (const xr_vector<u8>& chunk : s_peer.chunks)
        held += chunk.size();
    xr_vector<u8> packed;
    packed.reserve(held);
    for (const xr_vector<u8>& chunk : s_peer.chunks)
        packed.insert(packed.end(), chunk.begin(), chunk.end());
    s_peer.chunks.clear();

    if (packed.size() != packed_len || crc32(packed.data(), packed_len) != packed_crc)
    {
        peer_fail("packed crc mismatch");
        return;
    }
    if (s_peer.codec == XRR_ROWS_RTC9 && s_peer.host_dict != has_rtc9_dict())
    {
        peer_fail("rtc9 dictionary present on one machine only");
        return;
    }
    if (raw_len > XRR_ROWS_MAX_RAW)
    {
        peer_fail("raw length out of range");
        return;
    }

    xr_vector<u8> raw;
    const auto t0  = Clock::now();
    const u32  got = decompress(s_peer.codec, packed, raw, raw_len);
    const u32  d_ms = ms_since(t0);
    if (got != raw_len || crc32(raw.data(), raw_len) != raw_crc)
    {
        peer_fail("raw crc mismatch after decompress");
        return;
    }

    u32 rows = 0, se = 0, flags = 0;
    if (!walk_stream(raw, rows, se, flags))
    {
        peer_fail("row stream framing broken");
        return;
    }

    s_peer.state = RowsState::Ok;
    s_peer.raw.swap(raw);
    Msg("[xrRazom][rows] rx complete: %u rows + %u se blobs + %u client flags, %u chunks, %u -> %u B (%s), "
        "decompress %u ms, transfer %u ms, crc ok",
        rows, se, flags, count, packed_len, raw_len, codec_name(s_peer.codec), d_ms, recv_ms - s_peer.begin_ms);
}

void xrr::worldrows::peer_handle(XrrReader& rd, u32 recv_ms)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;

    const u16 lead = rd.r_u16();
    if (!rd.good()) return;
    switch (lead)
    {
    case XRR_ROWS_BEGIN: peer_begin(rd, recv_ms); break;
    case XRR_ROWS_CHUNK: peer_chunk(rd);          break;
    case XRR_ROWS_END:   peer_end(rd, recv_ms);   break;
    default:
        Msg("![xrRazom][rows] rx: unknown sub-action 0x%04X — dropped", u32(lead));
        break;
    }
}

void xrr::worldrows::peer_reset(pcstr why)
{
    if (s_peer.state == RowsState::InFlight)
        Msg("[xrRazom][rows] rx: unfinished cut dropped (%s, %u chunks)", why, s_peer.received);
    s_peer = PeerRows{};
    // A reload of the peer's own save follows vanilla's offline clear again.
    s_row_data_kept.clear();
}

void xrr::worldrows::peer_arm_expected()
{
    s_peer.expected = true;
}

void xrr::worldrows::peer_note_world_create()
{
    if (!peer_rows_missing()) return;
    Msg("![xrRazom][rows] WORLD_CREATE without a complete cut (%s, %u/%u chunks) — the boot aborts",
        state_name(s_peer.state), s_peer.received, u32(s_peer.chunks.size()));
}

bool xrr::worldrows::peer_rows_ok()
{
    return s_peer.state == RowsState::Ok && !s_peer.raw.empty();
}

bool xrr::worldrows::peer_rows_expected()
{
    return s_peer.expected;
}

bool xrr::worldrows::peer_built_from_rows()
{
    return s_peer.built;
}

bool xrr::worldrows::peer_rows_missing()
{
    return s_peer.expected && s_peer.state != RowsState::Ok;
}

// The middle of CALifeStorageManager::load, without its loop over objects():
// that would re-register the actor already built, and its story id asserts.
void xrr_peer_build_rows()
{
    if (!xrr_peer_world_build_active() || s_peer.raw.empty()) return;
    const CALifeSimulator* alife_c = ai().get_alife();
    if (!alife_c) return;
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(alife_c);
    CALifeObjectRegistry& objects = const_cast<CALifeObjectRegistry&>(alife_c->objects());
    xrServer& srv = alife->server();

    xr_vector<u8> raw;
    raw.swap(s_peer.raw);
    s_row_owned.clear();
    s_row_data_kept.clear();
    s_peer.built = true;
    // on_register drops off-level client_data, so only the actor's level keeps any.
    const CSE_ALifeCreatureActor* build_actor = alife_c->graph().actor();
    const u32 build_level = build_actor ? level_of(build_actor) : u32(-2);

    const auto t0 = Clock::now();
    IReader file(raw.data(), int(raw.size()));
    const u32 row_count = file.r_u32();

    // Pass 1, parent first: a row whose parent was dropped goes with it. The parent
    // test is this set, never objects(): a taken id holds someone else.
    xr_set<u16> kept_ids;
    xr_set<ALife::_STORY_ID> stories;
    xr_vector<CSE_ALifeDynamicObject*> kept;
    kept.reserve(row_count);
    u32 unknown = 0, orphaned = 0, taken = 0, story_dupes = 0;
    for (u32 i = 0; i < row_count; ++i)
    {
        CSE_ALifeDynamicObject* obj = CALifeObjectRegistry::get_object(file);
        if (!obj) { ++unknown; continue; }
        const u16 id = static_cast<u16>(obj->ID);

        pcstr drop = nullptr;
        if (obj->ID_Parent != 0xffff && !kept_ids.count(static_cast<u16>(obj->ID_Parent)))
        {
            drop = "parent dropped";
            ++orphaned;
        }
        else if (!srv.xrr_id_is_free(id) || objects.object(id, true))
        {
            drop = "id taken";
            ++taken;
        }
        else if (obj->m_story_id != ALife::_STORY_ID(-1)
                 && (stories.count(obj->m_story_id) || alife_c->story_objects().object(obj->m_story_id, true)))
        {
            // A host with duplicate_story_id_crash 0 can hold duplicates; here one asserts.
            drop = "story id taken";
            ++story_dupes;
        }
        if (drop)
        {
            if (orphaned + taken + story_dupes <= 32)
                Msg("![xrRazom][rows] peer build: row id=%u %s dropped — %s",
                    u32(id), obj->s_name.c_str(), drop);
            CSE_Abstract* doomed = obj;
            F_entity_Destroy(doomed);
            continue;
        }

        srv.PerformIDgen(id);
        objects.add(obj);
        kept_ids.insert(id);
        if (obj->m_story_id != ALife::_STORY_ID(-1))
            stories.insert(obj->m_story_id);
        kept.push_back(obj);
    }

    // Pass 2: everything is added first, so a parent lookup never misses.
    std::sort(kept.begin(), kept.end(),
              [](const CSE_ALifeDynamicObject* first, const CSE_ALifeDynamicObject* second) { return first->ID < second->ID; });
    for (CSE_ALifeDynamicObject* obj : kept)
    {
        alife->register_object(obj, false);
        if (obj->ID_Parent != 0xffff) continue;
        if (!smart_cast<CSE_ALifeItem*>(obj))
            s_row_owned[static_cast<u16>(obj->ID)] = obj->s_name;
        else if (!obj->client_data.empty() && level_of(obj) == build_level)
            s_row_data_kept.insert(static_cast<u16>(obj->ID));
    }

    // se_object keys now, before new_game's on_register loop reads them. An item's
    // m_data rider waits for the world: mod apply hooks must not run in the build.
    u32 se_applied = 0, se_deferred = 0;
    XrrReader rd(raw.data() + file.tell(), raw.size() - file.tell());
    const u32 se_count = rd.r_u32();
    xr_vector<u8> blob;
    for (u32 i = 0; i < se_count && rd.good(); ++i)
    {
        const u16 id = rd.r_u16();
        if (!xrr_read_se_blob_field(rd, blob) || blob.empty() || !kept_ids.count(id)) continue;
        XrrReader br(blob.data(), blob.size());
        xrr_read_item_se_data(br, id, /*apply_mdata*/ false);
        ++se_applied;
        if (smart_cast<CSE_ALifeItem*>(objects.object(id, true)))
        {
            xrr::worldseed::defer_blob(id, std::move(blob));
            ++se_deferred;
        }
    }

    // The boot's end_level ran before this build, so the queues outlive it.
    u32 flags_queued = 0;
    const u32 flags_count = rd.r_u32();
    xr_string scope_section;
    for (u32 i = 0; i < flags_count && rd.good(); ++i)
    {
        const u16 id = rd.r_u16();
        u8 flags = 0;
        if (!xrr_host_row_read_flags(rd, flags, scope_section) || !kept_ids.count(id)) continue;
        xrr_queue_row_flags(id, flags, scope_section);
        if (flags) ++flags_queued;
    }

    Msg("%s[xrRazom][rows] peer build: %u of %u rows registered (%u unknown section, %u orphaned, "
        "%u ids taken, %u story duplicates), %u story ids, %u se blobs (%u item riders deferred), "
        "%u client flags queued, %u host-owned, %u ground items keep client_data until online, %u ms",
        (unknown || orphaned || taken || story_dupes) ? "!" : "", u32(kept.size()), row_count, unknown,
        orphaned, taken, story_dupes, u32(stories.size()), se_applied, se_deferred, flags_queued,
        u32(s_row_owned.size()), u32(s_row_data_kept.size()), ms_since(t0));
}
