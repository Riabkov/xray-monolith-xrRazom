#include "stdafx.h"
#include "xrr_pda_sync.h"
#include "xrr_pda_detail.h"
#include "xrr_news_i18n.h"
#include "xrr_join_chunk.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "Level.h"
#include "map_manager.h"
#include "map_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <string>

namespace XrrPdaSync
{
namespace
{
    constexpr const char* STERRAIN_SPOTS[] = {
        "circle_stalker",  "circle_bandit",   "circle_csky",   "circle_army",
        "circle_freedom",  "circle_dolg",     "circle_ecolog", "circle_killer",
        "circle_monolith", "circle_renegade", "circle_greh",   "circle_isg",
        "circle_zombied",  "circle_empty",    "circle_target",
        "primary_object",  "fast_travel",
    };

    // Hints are decompiled at spot add, the only moment their pieces are known;
    // later map_change_spot_hint updates are not synced.
    std::unordered_map<u16, std::unordered_map<std::string, xr_vector<XrrNewsPart>>> s_host_known;

    bool host_remember(u16 id, pcstr spot, pcstr hint, xr_vector<XrrNewsPart>& parts_out)
    {
        auto& slot = s_host_known[id];
        if (slot.count(spot)) return false;
        XrrNewsI18n::decompile(hint ? hint : "", parts_out);
        slot.emplace(spot, parts_out);
        return true;
    }

    bool host_forget(u16 id, pcstr spot)
    {
        auto it = s_host_known.find(id);
        if (it == s_host_known.end()) return false;
        bool erased = it->second.erase(spot) > 0;
        if (it->second.empty()) s_host_known.erase(it);
        return erased;
    }

    void apply_add_local(u16 id, pcstr spot_type, pcstr hint)
    {
        if (!spot_type || !*spot_type) return;
        if (std::strcmp(spot_type, "primary_object") == 0) return;
        if (!ai().get_alife()) return;
        if (!ai().alife().objects().object(id, true)) return;
        const shared_str spot_ss(spot_type);
        if (Level().MapManager().HasMapLocation(spot_ss, id)) return;
        RemoteApplyScope scope;
        CMapLocation* ml = Level().MapManager().AddMapLocation(spot_ss, id);
        if (ml && hint && *hint)
            ml->SetHint(hint);

        // Warfare circles: peer Lua rebuilds the host-locale hint in the peer's
        // language; the host hint set above is the fallback.
        if (ml && std::strncmp(spot_type, "circle_", 7) == 0)
        {
            XrrNetManager* mgr = XrrNetManager::get();
            lua_State* L = mgr ? mgr->lua_state() : nullptr;
            if (L)
            {
                lua_pushnumber(L, id);
                lua_pushstring(L, spot_type);
                xrr_lua_call_safe(L, "OnWarfareSpotApplied", 2);
            }
        }
    }

    void apply_remove_local(u16 id, pcstr spot_type)
    {
        if (!spot_type || !*spot_type) return;
        const shared_str spot_ss(spot_type);
        if (!Level().MapManager().HasMapLocation(spot_ss, id)) return;
        RemoteApplyScope scope;
        Level().MapManager().RemoveMapLocation(spot_ss, id);
    }
}

// Public API

bool is_sterrain_spot(pcstr spot_type)
{
    if (!spot_type) return false;
    for (const char* s : STERRAIN_SPOTS)
        if (std::strcmp(s, spot_type) == 0) return true;
    return false;
}

void recv_delta_sterrain_add(u32 srv_id, pcstr spot_type, pcstr hint)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    apply_add_local(static_cast<u16>(srv_id), spot_type, hint);
}

void recv_delta_sterrain_remove(u32 srv_id, pcstr spot_type)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    apply_remove_local(static_cast<u16>(srv_id), spot_type);
}

void recv_join_sterrain(pcstr spot_type, u32 srv_id, pcstr hint)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    apply_add_local(static_cast<u16>(srv_id), spot_type, hint);
}

void append_sterrain_to_join_bulk(JoinBulkChunker& c)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    for (const auto& kv : s_host_known)
    {
        const u16 id = kv.first;
        for (const auto& spot : kv.second)
        {
            c.next_entry();
            c.w.w_str(spot.first.c_str());
            c.w.w_u32(static_cast<u32>(id));
            XrrNewsI18n::write_parts(c.w, spot.second);
        }
    }
}

// Detail hooks

namespace detail
{
    void sterrain_clear()
    {
        s_host_known.clear();
    }

    void sterrain_host_added(u16 id, pcstr spot_type, pcstr hint)
    {
        xr_vector<XrrNewsPart> parts;
        if (host_remember(id, spot_type, hint, parts))
            send_sterrain_add(id, spot_type, parts);
    }

    void sterrain_host_removed(u16 id, pcstr spot_type)
    {
        if (host_forget(id, spot_type))
            send_sterrain_remove(id, spot_type);
    }
}

}  // namespace XrrPdaSync
