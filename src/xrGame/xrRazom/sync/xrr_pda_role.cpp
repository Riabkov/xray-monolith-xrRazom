#include "stdafx.h"
#include "xrr_pda_sync.h"
#include "xrr_pda_detail.h"
#include "xrr_join_chunk.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "Level.h"
#include "map_manager.h"
#include "map_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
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
    };

    constexpr u32 PENDING_ROLE_TTL_MS    = 30000;
    constexpr u32 RETRY_TICK_INTERVAL_MS = 1000;

    std::unordered_map<u16, std::unordered_set<std::string>> s_host_known;
    std::unordered_map<u32, std::unordered_set<std::string>> s_tracked;

    struct PendingRole { u32 srv_id; std::string spot; u32 deadline_ms; };
    xr_vector<PendingRole> s_pending;
    u32 s_last_retry_tick_ms = 0;
    bool s_host_scanned = false;

    bool mirror_here(const XrrNetManager* mgr, u32 srv_id)
    {
        return srv_id <= 0xFFFFu && mgr->mirrors().is_mirror(static_cast<u16>(srv_id));
    }

    bool host_remember(u16 id, pcstr spot)
    {
        return s_host_known[id].insert(spot).second;
    }

    bool host_forget(u16 id, pcstr spot)
    {
        auto it = s_host_known.find(id);
        if (it == s_host_known.end()) return false;
        bool erased = it->second.erase(spot) > 0;
        if (it->second.empty()) s_host_known.erase(it);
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
        return "";
    }

    void apply_add_local(u32 srv_id, pcstr spot_type, bool from_drain = false)
    {
        if (!spot_type || !*spot_type) return;
        XrrNetManager* mgr = XrrNetManager::get();
        if (!mgr) return;

        auto tracked = s_tracked.find(srv_id);
        if (tracked != s_tracked.end() && tracked->second.count(spot_type))
            return;

        // srv_id is also the local id, but only a mirror counts: a spot for an NPC
        // the host hasn't put online waits rather than anchor on the dormant copy.
        if (!mirror_here(mgr, srv_id))
        {
            if (!from_drain)
                s_pending.push_back({ srv_id, spot_type, Device.dwTimeGlobal + PENDING_ROLE_TTL_MS });
            return;
        }
        const u16 loc_id = static_cast<u16>(srv_id);

        if (!Level().Objects.net_Find(loc_id))
        {
            if (!from_drain)
                s_pending.push_back({ srv_id, spot_type, Device.dwTimeGlobal + PENDING_ROLE_TTL_MS });
            return;
        }

        const shared_str spot_ss(spot_type);
        if (!Level().MapManager().HasMapLocation(spot_ss, loc_id))
        {
            pcstr hint = role_spot_hint(spot_type);
            RemoteApplyScope scope;
            CMapLocation* ml = Level().MapManager().AddMapLocation(spot_ss, loc_id);
            if (ml && hint && *hint) ml->SetHint(hint);
        }

        s_tracked[srv_id].insert(spot_type);
    }

    void apply_remove_local(u32 srv_id, pcstr spot_type)
    {
        if (!spot_type || !*spot_type) return;
        XrrNetManager* mgr = XrrNetManager::get();
        if (!mgr) return;

        auto tracked = s_tracked.find(srv_id);
        if (tracked == s_tracked.end() || !tracked->second.count(spot_type)) return;

        if (mirror_here(mgr, srv_id))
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
        if (tracked->second.empty()) s_tracked.erase(tracked);
    }

    void drain_pending()
    {
        if (s_pending.empty()) return;
        XrrNetManager* mgr = XrrNetManager::get();
        if (!mgr) return;

        const u32 now = Device.dwTimeGlobal;
        for (auto it = s_pending.begin(); it != s_pending.end(); )
        {
            if (now > it->deadline_ms)
            {
                Msg("[xrRazom][PDA] gave up on role srv=%u spot=%s", it->srv_id, it->spot.c_str());
                it = s_pending.erase(it);
                continue;
            }

            if (!mirror_here(mgr, it->srv_id) ||
                !Level().Objects.net_Find(static_cast<u16>(it->srv_id)))
            {
                ++it;
                continue;
            }

            const u32 srv_copy = it->srv_id;
            const std::string spot_copy = it->spot;
            it = s_pending.erase(it);
            apply_add_local(srv_copy, spot_copy.c_str(), true);
        }
    }

    void host_discovery_sweep()
    {
        if (s_host_scanned) return;
        s_host_scanned = true;

        if (!ai().get_alife()) return;
        const auto& objects = ai().alife().objects().objects();
        u32 found = 0;
        for (const auto& kv : objects)
        {
            CSE_ALifeDynamicObject* se = kv.second;
            if (!se || !se->m_bOnline) continue;
            if (!smart_cast<CSE_ALifeHumanStalker*>(se)) continue;

            for (const char* spot : IMPORTANT_SPOTS)
            {
                const shared_str spot_ss(spot);
                if (Level().MapManager().HasMapLocation(spot_ss, se->ID))
                {
                    if (host_remember(se->ID, spot)) ++found;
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
    for (const char* s : IMPORTANT_SPOTS)
        if (std::strcmp(s, spot_type) == 0) return true;
    return false;
}

bool role_spot_on_srv(u32 srv_id)
{
    // An id leaves s_tracked with its last marker. Always false on the host.
    return s_tracked.find(srv_id) != s_tracked.end();
}

void recv_delta_role_add(u32 srv_id, pcstr spot_type)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    apply_add_local(srv_id, spot_type);
}

void recv_delta_role_remove(u32 srv_id, pcstr spot_type)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    apply_remove_local(srv_id, spot_type);
}

void recv_join_role_marker(pcstr spot_type, u32 srv_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    apply_add_local(srv_id, spot_type);
}

void append_role_to_join_bulk(JoinBulkChunker& c)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    host_discovery_sweep();

    for (const auto& kv : s_host_known)
    {
        const u16 id = kv.first;
        for (const auto& spot : kv.second)
        {
            c.next_entry();
            c.w.w_str(spot.c_str());
            c.w.w_u32(static_cast<u32>(id));
            c.w.w_u8(0);  // empty hint: the entry shape is shared with sterrain
        }
    }
}

// Detail hooks

namespace detail
{
    void role_clear()
    {
        s_host_known.clear();
        s_host_scanned = false;
        s_tracked.clear();
        s_pending.clear();
        s_last_retry_tick_ms = 0;
    }

    void role_host_added(u16 id, pcstr spot_type)
    {
        if (host_remember(id, spot_type))
            send_role_add(id, spot_type);
    }

    void role_host_removed(u16 id, pcstr spot_type)
    {
        if (host_forget(id, spot_type))
            send_role_remove(id, spot_type);
    }

    void role_tick(u32 now)
    {
        if (s_pending.empty()) return;
        if (now - s_last_retry_tick_ms < RETRY_TICK_INTERVAL_MS) return;
        s_last_retry_tick_ms = now;
        drain_pending();
    }

    void role_peer_entity_died(u16 local_id)
    {
        // s_tracked's host server ids are local ids too.
        auto rt = s_tracked.find(local_id);
        if (rt == s_tracked.end()) return;

        RemoteApplyScope scope;
        for (const auto& spot : rt->second)
        {
            const shared_str spot_ss(spot.c_str());
            if (Level().MapManager().HasMapLocation(spot_ss, local_id))
                Level().MapManager().RemoveMapLocation(spot_ss, local_id);
        }
        s_tracked.erase(rt);
    }
}

}  // namespace XrrPdaSync
