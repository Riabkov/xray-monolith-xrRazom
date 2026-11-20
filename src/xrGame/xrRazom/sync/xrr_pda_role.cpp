#include "stdafx.h"
#include "xrr_pda_sync.h"
#include "xrr_pda_detail.h"
#include "xrr_join_chunk.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "Level.h"
#include "map_manager.h"
#include "map_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <string>

namespace XrrPdaSync
{
namespace
{
    constexpr const char* IMPORTANT_SPOTS[] = {
        "ui_pda2_trader_location",
        "ui_pda2_mechanic_location",
        "ui_pda2_medic_location",
        "ui_pda2_barman_location",
        "ui_pda2_quest_npc_location",
        "ui_pda2_special_location",
        "ui_pda2_scout_location",
        "ui_pda2_companion_location",
    };

    // Both must pass: one long frame costs one frame. The wire names no section and
    // the creature row's release is not seen here, so a TTL is the only bound.
    constexpr u32 PENDING_ROLE_TTL_MS     = 30000;
    constexpr u32 PENDING_ROLE_TTL_FRAMES = 600;
    constexpr u32 RETRY_TICK_INTERVAL_MS  = 1000;

    // Markers the host told peers about, keyed on the world's ids.
    struct HostPdaRoleWorldState
    {
        std::unordered_map<u16, std::unordered_set<std::string>> known;
        bool scanned = false;
    };
    XrrPerWorld<HostPdaRoleWorldState> s_host_world;

    struct PendingRole { u32 srv_id; std::string spot; u32 since_ms; u32 since_frame; };

    struct PeerPdaRoleSessionState
    {
        std::unordered_map<u32, std::unordered_set<std::string>> tracked;
        xr_vector<PendingRole> pending;
        u32 last_retry_tick_ms = 0;
    };
    XrrPerSession<PeerPdaRoleSessionState> s_peer_session;

    bool mirror_here(u32 srv_id)
    {
        return srv_id <= 0xFFFFu && xrr_host_creature_at(static_cast<u16>(srv_id));
    }

    xr_vector<PendingRole>::iterator find_pending(u32 srv_id, pcstr spot)
    {
        xr_vector<PendingRole>& pending = s_peer_session->pending;
        return std::find_if(pending.begin(), pending.end(),
            [srv_id, spot](const PendingRole& role) { return role.srv_id == srv_id && role.spot == spot; });
    }

    // A repeat keeps the first stamp: the join bulk re-sends every marker.
    void park_role(u32 srv_id, pcstr spot)
    {
        if (find_pending(srv_id, spot) == s_peer_session->pending.end())
            s_peer_session->pending.push_back({ srv_id, spot, Device.dwTimeGlobal, Device.dwFrame });
    }

    bool host_remember(u16 id, pcstr spot)
    {
        return s_host_world->known[id].insert(spot).second;
    }

    bool host_forget(u16 id, pcstr spot)
    {
        auto& known = s_host_world->known;
        auto it = known.find(id);
        if (it == known.end()) return false;
        bool erased = it->second.erase(spot) > 0;
        if (it->second.empty()) known.erase(it);
        return erased;
    }

    pcstr role_spot_hint(pcstr spot_type)
    {
        if (!spot_type) return "";
        if (std::strcmp(spot_type, "ui_pda2_trader_location")    == 0) return "st_ui_pda_legend_trader";
        if (std::strcmp(spot_type, "ui_pda2_mechanic_location")  == 0) return "st_ui_pda_legend_mechanic";
        if (std::strcmp(spot_type, "ui_pda2_medic_location")     == 0) return "st_ui_pda_legend_medic";
        if (std::strcmp(spot_type, "ui_pda2_barman_location")    == 0) return "st_ui_pda_legend_barman";
        if (std::strcmp(spot_type, "ui_pda2_quest_npc_location") == 0) return "st_ui_pda_legend_vip";
        if (std::strcmp(spot_type, "ui_pda2_special_location")   == 0) return "st_ui_pda_legend_special";
        if (std::strcmp(spot_type, "ui_pda2_scout_location")     == 0) return "st_ui_pda_legend_scout";
        if (std::strcmp(spot_type, "ui_pda2_companion_location") == 0) return "st_ui_pda_companion";
        return "";
    }

    void apply_add_local(u32 srv_id, pcstr spot_type, bool from_drain = false)
    {
        if (!spot_type || !*spot_type) return;

        auto& tracked_by_srv = s_peer_session->tracked;
        auto tracked = tracked_by_srv.find(srv_id);
        if (tracked != tracked_by_srv.end() && tracked->second.count(spot_type))
            return;

        // Only a mirror counts: a spot for an NPC the host hasn't put online waits
        // rather than anchor on the dormant copy.
        if (!mirror_here(srv_id) || !Level().Objects.net_Find(static_cast<u16>(srv_id)))
        {
            if (!from_drain)
                park_role(srv_id, spot_type);
            return;
        }
        const u16 id = static_cast<u16>(srv_id);

        const shared_str spot_ss(spot_type);
        if (!Level().MapManager().HasMapLocation(spot_ss, id))
        {
            pcstr hint = role_spot_hint(spot_type);
            RemoteApplyScope scope;
            CMapLocation* ml = Level().MapManager().AddMapLocation(spot_ss, id);
            if (ml && hint && *hint) ml->SetHint(hint);
        }

        tracked_by_srv[srv_id].insert(spot_type);
    }

    void apply_remove_local(u32 srv_id, pcstr spot_type)
    {
        if (!spot_type || !*spot_type) return;

        const auto pending = find_pending(srv_id, spot_type);
        if (pending != s_peer_session->pending.end()) s_peer_session->pending.erase(pending);

        auto& tracked_by_srv = s_peer_session->tracked;
        auto tracked = tracked_by_srv.find(srv_id);
        if (tracked == tracked_by_srv.end() || !tracked->second.count(spot_type)) return;

        if (mirror_here(srv_id))
        {
            const u16        loc_id = static_cast<u16>(srv_id);
            const shared_str spot_ss(spot_type);
            if (Level().MapManager().HasMapLocation(spot_ss, loc_id))
            {
                RemoteApplyScope scope;
                Level().MapManager().RemoveMapLocation(spot_ss, loc_id);
            }
        }

        tracked->second.erase(spot_type);
        if (tracked->second.empty()) tracked_by_srv.erase(tracked);
    }

    void drain_pending()
    {
        xr_vector<PendingRole>& pending = s_peer_session->pending;
        if (pending.empty()) return;

        const u32 now = Device.dwTimeGlobal;
        for (auto it = pending.begin(); it != pending.end(); )
        {
            if (!mirror_here(it->srv_id) ||
                !Level().Objects.net_Find(static_cast<u16>(it->srv_id)))
            {
                if (now - it->since_ms > PENDING_ROLE_TTL_MS
                    && Device.dwFrame - it->since_frame > PENDING_ROLE_TTL_FRAMES)
                {
                    Msg("[xrRazom][PDA] gave up on role srv=%u spot=%s", it->srv_id, it->spot.c_str());
                    it = pending.erase(it);
                    continue;
                }
                ++it;
                continue;
            }

            const u32 srv_copy = it->srv_id;
            const std::string spot_copy = it->spot;
            it = pending.erase(it);
            apply_add_local(srv_copy, spot_copy.c_str(), true);
        }
    }

    void host_discovery_sweep(XrrHost&)
    {
        if (s_host_world->scanned) return;
        s_host_world->scanned = true;

        if (!ai().get_alife()) return;
        xr_vector<shared_str> spots;
        for (const char* spot : IMPORTANT_SPOTS)
            spots.emplace_back(spot);
        registered_spot_types(SpotFamily::Npc, spots);

        const auto& objects = ai().alife().objects().objects();
        u32 found = 0;
        for (const auto& kv : objects)
        {
            CSE_ALifeDynamicObject* se = kv.second;
            if (!se || !se->m_bOnline) continue;
            if (!smart_cast<CSE_ALifeHumanStalker*>(se)) continue;

            for (const shared_str& spot_ss : spots)
            {
                if (Level().MapManager().HasMapLocation(spot_ss, se->ID))
                {
                    if (host_remember(se->ID, spot_ss.c_str())) ++found;
                }
            }
        }
        if (found > 0)
            Msg("[xrRazom][PDA] role discovery sweep: backfilled %u markers", found);
    }
}

// Public API

bool is_role_spot(pcstr spot_type)
{
    if (!spot_type) return false;
    for (const char* spot : IMPORTANT_SPOTS)
        if (std::strcmp(spot, spot_type) == 0) return true;
    return spot_registered_as(spot_type, SpotFamily::Npc);
}

bool role_spot_on_srv(u32 srv_id)
{
    // An id leaves the tracked set with its last marker. Always false on the host.
    return s_peer_session->tracked.count(srv_id) != 0;
}

void recv_delta_role_add(u32 srv_id, pcstr spot_type)
{
    apply_add_local(srv_id, spot_type);
}

void recv_delta_role_remove(u32 srv_id, pcstr spot_type)
{
    apply_remove_local(srv_id, spot_type);
}

void recv_join_role_marker(pcstr spot_type, u32 srv_id)
{
    apply_add_local(srv_id, spot_type);
}

void append_role_to_join_bulk(JoinBulkChunker& chunker)
{
    XrrHost* host = xrr_host();
    if (!host) return;
    host_discovery_sweep(*host);

    for (const auto& kv : s_host_world->known)
    {
        const u16 id = kv.first;
        for (const auto& spot : kv.second)
        {
            chunker.next_entry();
            chunker.writer.w_str(spot.c_str());
            chunker.writer.w_u32(static_cast<u32>(id));
            chunker.writer.w_u8(0);  // empty hint: the entry shape is shared with sterrain
        }
    }
}

// Detail hooks

namespace detail
{
    void role_host_added(XrrHost& host, u16 id, pcstr spot_type)
    {
        if (host_remember(id, spot_type))
            send_role_add(host, id, spot_type);
    }

    void role_host_removed(XrrHost& host, u16 id, pcstr spot_type)
    {
        if (host_forget(id, spot_type))
            send_role_remove(host, id, spot_type);
    }

    void role_tick(XrrPeer&, u32 now)
    {
        PeerPdaRoleSessionState& session = *s_peer_session;
        if (session.pending.empty()) return;
        if (now - session.last_retry_tick_ms < RETRY_TICK_INTERVAL_MS) return;
        session.last_retry_tick_ms = now;
        drain_pending();
    }

    void role_peer_entity_died(XrrPeer&, u16 id)
    {
        auto& tracked_by_srv = s_peer_session->tracked;
        auto rt = tracked_by_srv.find(id);
        if (rt == tracked_by_srv.end()) return;

        RemoteApplyScope scope;
        for (const auto& spot : rt->second)
        {
            const shared_str spot_ss(spot.c_str());
            if (Level().MapManager().HasMapLocation(spot_ss, id))
                Level().MapManager().RemoveMapLocation(spot_ss, id);
        }
        tracked_by_srv.erase(rt);
    }
}

}  // namespace XrrPdaSync
