#include "stdafx.h"
#include "pch_script.h"
#include "xrr_pda_sync.h"
#include "xrr_pda_detail.h"
#include "xrr_news_i18n.h"
#include "../core/xrr_section_placement.h"
#include "xrr_container_sync.h"
#include "xrr_entity_release.h"
#include "xrr_send_to_peer.h"
#include "xrr_join_chunk.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "xrr_pstor_serialize.h"
#include "Level.h"
#include "map_manager.h"
#include "map_location.h"
#include "ai_space.h"
#include "script_engine.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <string>

namespace XrrPdaSync
{
// The sleep-location spot also marks ~14 static sleep zones; only beds may
// sync, or a static zone gets a duplicate marker.
bool is_bed_section(pcstr sec)
{
    return sec && (0 == std::strcmp(sec, "ph_sleepbag")
                || 0 == std::strcmp(sec, "ph_tent"));
}

namespace
{
    constexpr const char* TREASURE_SPOTS[] = {
        "treasure",
        "treasure_unique",
        "treasure_searched",
        "treasure_all",
        "treasure_all_opened",
        // Vanilla-defined, unused by vanilla scripts; GAMMA's Quick Release marks player backpacks with it.
        "treasure_player",
        // Deployed tents/sleeping bags.
        "ui_pda2_actor_sleep_location",
    };

    bool sleep_spot_on_nonbed(pcstr spot, u16 id)
    {
        if (!spot || 0 != std::strcmp(spot, "ui_pda2_actor_sleep_location"))
            return false;
        const CALifeSimulator* alife = ai().get_alife();
        CSE_Abstract* se = alife ? alife->objects().object(id, true) : nullptr;
        return !(se && is_bed_section(se->s_name.c_str()));
    }

    struct StashMeta
    {
        std::string section;
        Fvector pos { 0.f, 0.f, 0.f };
        u32   lvid = 0;
        u16   gvid = 0;
        xr_vector<XrrNewsPart> hint_parts;   // the peer rebuilds the label in its own locale
        std::string hint_raw;                // dedupes repeated map_change_spot_hint calls
    };
    // Stashes the host told peers about, keyed on the world's ids.
    struct HostPdaStashWorldState
    {
        std::unordered_map<u32, std::unordered_map<std::string, StashMeta>> known;
        bool scanned = false;
    };
    XrrPerWorld<HostPdaStashWorldState> s_host_world;

    // The peer's three are not declared: the session step clears them before the
    // squad-beacon releases after it reach forget_stash_object.
    std::unordered_map<u32, std::unordered_map<std::string, u16>> s_tracked;
    // Stashes THIS peer packed up: the host hands their backpack back to it alone.
    std::unordered_set<u32> s_pending_removal;

    // A spot reaches the peer before its object's row (the row waits for the next
    // drain, or for the peer's post-load settle), so it waits for the object.
    struct ParkedAdd { u32 host_id; std::string spot, section, hint; };
    xr_vector<ParkedAdd> s_parked_adds;

    // GetHintRaw, not GetHint: raw keeps string-ID hints as IDs for the peer to
    // translate at display time.
    std::string read_live_spot_hint_raw(u16 id, pcstr spot)
    {
        if (!spot || !*spot) return std::string();
        const shared_str spot_ss(spot);
        if (CMapLocation* ml = Level().MapManager().GetMapLocation(spot_ss, id))
            if (LPCSTR raw_hint = ml->GetHintRaw())
                return std::string(raw_hint);
        return std::string();
    }

    // seam_hint is preferred while the translation journal is fresh; quest stashes
    // reuse a named spot and pass none.
    void capture_hint(u16 id, pcstr spot, pcstr seam_hint, StashMeta& meta)
    {
        meta.hint_raw = (seam_hint && *seam_hint) ? seam_hint
                                                  : read_live_spot_hint_raw(id, spot);
        meta.hint_parts.clear();
        XrrNewsI18n::decompile(meta.hint_raw.c_str(), meta.hint_parts);
    }

    // The host's own object at its own id, of any class: a deployed box or bed, a
    // static treasure box, or an item a quest marks. The peer never creates one.
    bool anchor_held(u32 host_id, pcstr section)
    {
        const CALifeSimulator* alife = ai().get_alife();
        if (!alife || host_id >= 0xFFFFu || !section || !*section) return false;
        CSE_Abstract* se = alife->objects().object(static_cast<u16>(host_id), true);
        return se && xr_strcmp(se->s_name.c_str(), section) == 0;
    }

    // A spot on an object this peer does not save (an item a mirror carries) would
    // dangle after a reload.
    bool anchor_saved(u16 id)
    {
        const CALifeSimulator* alife = ai().get_alife();
        for (CSE_ALifeDynamicObject* se = alife ? alife->objects().object(id, true) : nullptr; se;
             se = se->ID_Parent != u16(-1) ? alife->objects().object(se->ID_Parent, true) : nullptr)
            if (!se->can_save()) return false;
        return true;
    }

    void drop_parked_add(u32 host_id, pcstr spot)
    {
        s_parked_adds.erase(std::remove_if(s_parked_adds.begin(), s_parked_adds.end(),
            [host_id, spot](const ParkedAdd& parked) { return parked.host_id == host_id && parked.spot == spot; }),
            s_parked_adds.end());
    }

    void apply_add(u32 host_id, pcstr spot, pcstr section, pcstr hint)
    {
        if (!spot || !*spot) return;

        if (!anchor_held(host_id, section))
        {
            for (ParkedAdd& parked : s_parked_adds)
                if (parked.host_id == host_id && parked.spot == spot)
                {
                    parked.section = section ? section : "";
                    parked.hint    = hint ? hint : "";
                    return;
                }
            s_parked_adds.push_back({ host_id, spot, section ? section : "", hint ? hint : "" });
            Msg("[xrRazom][PDA] apply_stash_add: parked host=%u spot=%s section=%s — its object has not landed",
                host_id, spot, section ? section : "");
            return;
        }
        drop_parked_add(host_id, spot);

        const u16 anchor_id = static_cast<u16>(host_id);
        const shared_str spot_ss(spot);
        if (!Level().MapManager().HasMapLocation(spot_ss, anchor_id))
        {
            pcstr label = (hint && *hint) ? hint : section;
            RemoteApplyScope scope;
            if (CMapLocation* ml = Level().MapManager().AddMapLocation(spot_ss, anchor_id))
            {
                ml->SetSerializable(anchor_saved(anchor_id));
                ml->SetHint(label);
            }
            Msg("[xrRazom][PDA] apply_stash_add: placed host=%u spot=%s label=%s",
                host_id, spot, label);
        }
        s_tracked[host_id][spot] = anchor_id;
    }

    void apply_remove(u32 host_id, pcstr spot, pcstr item_section)
    {
        if (!spot || !*spot) return;

        drop_parked_add(host_id, spot);

        // The marker only: the host's own release voice removes a deployed object.
        auto it = s_tracked.find(host_id);
        if (it != s_tracked.end())
        {
            auto sit = it->second.find(spot);
            if (sit != it->second.end())
            {
                const u16 anchor_id = sit->second;
                const shared_str spot_ss(spot);
                if (Level().MapManager().HasMapLocation(spot_ss, anchor_id))
                {
                    RemoteApplyScope scope;
                    Level().MapManager().RemoveMapLocation(spot_ss, anchor_id);
                }
                Msg("[xrRazom][PDA] apply_stash_remove: marker removed host=%u spot=%s",
                    host_id, spot);
                it->second.erase(sit);
                if (it->second.empty()) s_tracked.erase(it);
            }
        }

        auto pit = s_pending_removal.find(host_id);
        if (pit != s_pending_removal.end())
        {
            s_pending_removal.erase(pit);

            // The backpack the host hands back to the initiator only.
            if (item_section && *item_section)
            {
                if (xrr_spawn_section_into_actor(item_section) != -1)
                    Msg("[xrRazom][PDA] stash backpack returned: section=%s", item_section);
                else
                    Msg("![xrRazom][PDA] stash backpack return failed: section=%s", item_section);
            }
        }
    }

    void host_discovery_sweep(XrrHost&)
    {
        if (s_host_world->scanned) return;
        s_host_world->scanned = true;
        if (!ai().get_alife()) return;

        // One Locations() walk: probing HasMapLocation per object x spot type
        // freezes a mature save for seconds at first join.
        xr_vector<shared_str> spot_ss;
        for (const char* spot : TREASURE_SPOTS)
            spot_ss.emplace_back(spot);
        registered_spot_types(SpotFamily::Stash, spot_ss);
        const shared_str sleep_spot_ss("ui_pda2_actor_sleep_location");

        u32 found = 0;
        for (const SLocationKey& lk : Level().MapManager().Locations())
        {
            bool is_treasure = false;
            for (const shared_str& ss : spot_ss)
                if (ss == lk.spot_type) { is_treasure = true; break; }
            if (!is_treasure) continue;

            const u16 id = lk.object_id;
            CSE_ALifeDynamicObject* se = ai().alife().objects().object(id, true);
            if (!se) continue;

            if (lk.spot_type == sleep_spot_ss && !is_bed_section(se->s_name.c_str()))
                continue;

            pcstr spot = lk.spot_type.c_str();
            auto& slots = s_host_world->known[static_cast<u32>(id)];
            if (slots.count(spot)) continue;

            StashMeta meta;
            meta.section = se->s_name.c_str();
            meta.pos = se->o_Position;
            meta.lvid = se->m_tNodeID;
            meta.gvid = se->m_tGraphID;
            capture_hint(id, spot, nullptr, meta);
            slots.emplace(spot, std::move(meta));
            ++found;
        }
        if (found > 0)
            Msg("[xrRazom][PDA] stash discovery sweep: backfilled %u entries", found);
    }
}

bool is_stash_spot(pcstr spot_type)
{
    if (!spot_type) return false;
    for (const char* spot : TREASURE_SPOTS)
        if (std::strcmp(spot, spot_type) == 0) return true;
    return spot_registered_as(spot_type, SpotFamily::Stash);
}

void recv_stash_add(u32 host_id, pcstr spot, pcstr section, pcstr hint)
{
    apply_add(host_id, spot, section, hint);
}

void host_peer_emptied_stash(XrrHost& host, u32 host_id, pcstr spot, u64 sender_netid)
{
    const u16 uid = static_cast<u16>(host_id);
    const shared_str spot_ss(spot);

    xr_string bp_section;
    {
        luabind::functor<pcstr> fn;
        if (ai().script_engine().functor("xrr_on_stash_cleaned", fn))
        {
            char netid_buf[32];
            snprintf(netid_buf, sizeof(netid_buf), "%llu", (unsigned long long)sender_netid);
            pcstr section = fn(host_id, (pcstr)netid_buf);
            if (section && *section) bp_section = section;
        }
    }

    if (Level().MapManager().HasMapLocation(spot_ss, uid))
    {
        RemoteApplyScope scope;
        Level().MapManager().RemoveMapLocation(spot_ss, uid);
    }
    // A backpack section means a player-deployed stash; world stash boxes are permanent.
    if (!bp_section.empty())
        xrr_release_entity(uid);   // offline-safe: the box may be outside the host's bubble

    auto& known = s_host_world->known;
    auto it = known.find(host_id);
    if (it != known.end())
    {
        it->second.erase(spot);
        if (it->second.empty()) known.erase(it);
    }

    send_stash_remove(host, host_id, spot,
        bp_section.empty() ? nullptr : bp_section.c_str());

    Msg("[xrRazom][PDA] host: peer removed stash host_id=%u spot=%s item=%s",
        host_id, spot, bp_section.c_str());
}

void recv_delta_stash_remove(u32 host_id, pcstr spot, pcstr item_section)
{
    apply_remove(host_id, spot, item_section);
}

void invalidate_stale_stash_anchors()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    for (auto it = s_tracked.begin(); it != s_tracked.end(); )
    {
        for (auto sit = it->second.begin(); sit != it->second.end(); )
        {
            if (!ai().get_alife() || !ai().alife().objects().object(sit->second, true))
            {
                Msg("[xrRazom][PDA] stash anchor pruned: host=%u spot=%s anchor=%u",
                    it->first, sit->first.c_str(), sit->second);
                sit = it->second.erase(sit);
            }
            else
                ++sit;
        }
        if (it->second.empty())
            it = s_tracked.erase(it);
        else
            ++it;
    }
}

bool is_stash_anchor(u16 id)
{
    auto it = s_tracked.find(id);
    return it != s_tracked.end() && !it->second.empty();
}

void forget_stash_object(u16 id)
{
    s_host_world->known.erase(id);
    s_parked_adds.erase(std::remove_if(s_parked_adds.begin(), s_parked_adds.end(),
        [id](const ParkedAdd& parked) { return parked.host_id == id; }), s_parked_adds.end());
}

void emit_stash_join_bulk(HSteamNetConnection conn, u64 netid)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    host_discovery_sweep(*host);

    // A destroyed bed's spot dies in C++, past the Lua seam that would forget it here.
    auto& known = s_host_world->known;
    for (auto it = known.begin(); it != known.end(); )
    {
        for (auto sit = it->second.begin(); sit != it->second.end(); )
        {
            if (anchor_held(it->first, sit->second.section.c_str())) ++sit;
            else sit = it->second.erase(sit);
        }
        if (it->second.empty()) it = known.erase(it);
        else ++it;
    }

    JoinBulkChunker chunker(conn, XrrMsgType::JOIN_STASH_SPOTS);
    for (const auto& kv : known)
    {
        const u32 host_id = kv.first;
        for (const auto& sv : kv.second)
        {
            const StashMeta& meta = sv.second;
            chunker.next_entry();
            chunker.writer.w_u32(host_id);
            chunker.writer.w_str(sv.first.c_str());
            XrrSectionPlacement place;
            place.section = XrrStrView{ meta.section.c_str(),
                                        u16(meta.section.size()) };
            place.pos  = meta.pos;
            place.lvid = meta.lvid;
            place.gvid = meta.gvid;
            place.write(chunker.writer);
            XrrNewsI18n::write_parts(chunker.writer, meta.hint_parts);
        }
    }

    const u32 total = chunker.finish();
    Msg("[xrRazom][PDA] SyncJoinStashSpots: %u stashes (%u chunks) -> peer %llu",
        total, chunker.chunks(), netid);
}

namespace detail
{
    void stash_peer_clear()
    {
        s_tracked.clear();
        s_pending_removal.clear();
        s_parked_adds.clear();
    }

    bool stash_parked_hint(u32 host_id, pcstr spot, pcstr hint)
    {
        for (ParkedAdd& parked : s_parked_adds)
            if (parked.host_id == host_id && parked.spot == spot)
            {
                parked.hint = hint ? hint : "";
                return true;
            }
        return false;
    }

    void stash_tick(XrrPeer&)
    {
        if (s_parked_adds.empty() || !g_pGameLevel || !ai().get_alife()) return;
        // Collected first: apply_add drops the entry it lands.
        xr_vector<ParkedAdd> landed;
        for (const ParkedAdd& parked : s_parked_adds)
            if (anchor_held(parked.host_id, parked.section.c_str())) landed.push_back(parked);
        for (const ParkedAdd& parked : landed)
            apply_add(parked.host_id, parked.spot.c_str(), parked.section.c_str(), parked.hint.c_str());
    }

    void stash_host_added(XrrHost& host, u16 id, pcstr spot_type, pcstr hint)
    {
        if (sleep_spot_on_nonbed(spot_type, id)) return;

        const u32 uid = static_cast<u32>(id);
        auto& slots = s_host_world->known[uid];
        if (slots.count(spot_type)) return;

        CSE_ALifeDynamicObject* se = nullptr;
        if (ai().get_alife())
            if (CSE_Abstract* abs = ai().alife().objects().object(id, true))
                se = smart_cast<CSE_ALifeDynamicObject*>(abs);

        StashMeta meta;
        if (se)
        {
            meta.section = se->s_name.c_str();
            meta.pos = se->o_Position;
            meta.lvid = se->m_tNodeID;
            meta.gvid = se->m_tGraphID;
        }
        capture_hint(id, spot_type, hint, meta);

        send_stash_add(host, uid, spot_type, meta.section.c_str(),
                       meta.pos.x, meta.pos.y, meta.pos.z, meta.lvid, meta.gvid,
                       meta.hint_parts);
        slots.emplace(spot_type, std::move(meta));
    }

    void stash_host_removed(XrrHost& host, u16 id, pcstr spot_type)
    {
        const u32 uid = static_cast<u32>(id);
        auto& known = s_host_world->known;
        auto it = known.find(uid);
        if (it == known.end()) return;
        if (it->second.erase(spot_type) > 0)
            send_stash_remove(host, uid, spot_type);
        if (it->second.empty()) known.erase(it);
    }

    void stash_peer_removed(XrrPeer& peer, u16 id, pcstr spot_type)
    {
        if (!is_stash_anchor(id)) return;   // untracked prop — not ours to forward

        s_pending_removal.insert(id);
        send_peer_stash_remove_up(peer.net, id, spot_type);

        auto it = s_tracked.find(id);
        it->second.erase(spot_type);
        if (it->second.empty()) s_tracked.erase(it);
        Msg("[xrRazom][PDA] peer: stash removed id=%u spot=%s", id, spot_type);
    }

    void stash_host_hint(XrrHost& host, u16 id, pcstr spot_type, pcstr hint)
    {
        auto& known = s_host_world->known;
        auto it = known.find(static_cast<u32>(id));
        if (it == known.end()) return;
        auto sit = it->second.begin();   // find() would build a std::string per call
        while (sit != it->second.end() && sit->first != spot_type) ++sit;
        if (sit == it->second.end()) return;
        StashMeta& meta = sit->second;
        if (meta.hint_raw == (hint ? hint : "")) return;
        capture_hint(id, spot_type, hint, meta);
        send_spot_hint(host, id, spot_type, meta.hint_parts);
    }
}

}  // namespace XrrPdaSync
