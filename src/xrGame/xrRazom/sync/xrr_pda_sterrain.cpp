#include "stdafx.h"
#include "xrr_pda_sync.h"
#include "xrr_pda_detail.h"
#include "xrr_news_i18n.h"
#include "xrr_join_chunk.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_lifetime.h"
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

    // Decompiled while the translation journal still knows the hint's pieces; the raw
    // text only dedupes repeated map_change_spot_hint calls.
    struct KnownHint
    {
        std::string            raw;
        xr_vector<XrrNewsPart> parts;
    };
    // Spots the host told peers about, keyed on the world's ids.
    struct HostPdaSterrainWorldState
    {
        std::unordered_map<u16, std::unordered_map<std::string, KnownHint>> known;
    };
    XrrPerWorld<HostPdaSterrainWorldState> s_host_world;

    bool host_remember(u16 id, pcstr spot, pcstr hint, xr_vector<XrrNewsPart>& parts_out)
    {
        auto& slot = s_host_world->known[id];
        if (slot.count(spot)) return false;
        XrrNewsI18n::decompile(hint ? hint : "", parts_out);
        slot.emplace(spot, KnownHint{ hint ? hint : "", parts_out });
        return true;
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

    void apply_add_local(XrrNetManager& net, u16 id, pcstr spot_type, pcstr hint)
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
            if (lua_State* L = net.lua_state())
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
    for (const char* spot : STERRAIN_SPOTS)
        if (std::strcmp(spot, spot_type) == 0) return true;
    return spot_registered_as(spot_type, SpotFamily::Object);
}

void recv_delta_sterrain_add(XrrNetManager& net, u32 srv_id, pcstr spot_type, pcstr hint)
{
    apply_add_local(net, static_cast<u16>(srv_id), spot_type, hint);
}

void recv_delta_sterrain_remove(u32 srv_id, pcstr spot_type)
{
    apply_remove_local(static_cast<u16>(srv_id), spot_type);
}

void recv_join_sterrain(XrrNetManager& net, pcstr spot_type, u32 srv_id, pcstr hint)
{
    apply_add_local(net, static_cast<u16>(srv_id), spot_type, hint);
}

void append_sterrain_to_join_bulk(JoinBulkChunker& chunker)
{
    if (!xrr_host()) return;
    for (const auto& kv : s_host_world->known)
    {
        const u16 id = kv.first;
        for (const auto& spot : kv.second)
        {
            chunker.next_entry();
            chunker.writer.w_str(spot.first.c_str());
            chunker.writer.w_u32(static_cast<u32>(id));
            XrrNewsI18n::write_parts(chunker.writer, spot.second.parts);
        }
    }
}

// Detail hooks

namespace detail
{
    void sterrain_host_added(XrrHost& host, u16 id, pcstr spot_type, pcstr hint)
    {
        xr_vector<XrrNewsPart> parts;
        if (host_remember(id, spot_type, hint, parts))
            send_sterrain_add(host, id, spot_type, parts);
    }

    void sterrain_host_removed(XrrHost& host, u16 id, pcstr spot_type)
    {
        if (host_forget(id, spot_type))
            send_sterrain_remove(host, id, spot_type);
    }

    void sterrain_host_hint(XrrHost& host, u16 id, pcstr spot_type, pcstr hint)
    {
        auto& known_by_id = s_host_world->known;
        auto it = known_by_id.find(id);
        if (it == known_by_id.end()) return;
        // The peer keeps its own primary_object spot and rebuilds circle_* hints itself.
        if (std::strcmp(spot_type, "primary_object") == 0) return;
        if (std::strncmp(spot_type, "circle_", 7) == 0) return;
        // A scan, not find(): find() would build a std::string per vanilla call.
        auto sit = it->second.begin();
        while (sit != it->second.end() && sit->first != spot_type) ++sit;
        if (sit == it->second.end()) return;
        KnownHint& known = sit->second;
        const char* text = hint ? hint : "";
        if (known.raw == text) return;
        known.raw = text;
        known.parts.clear();
        XrrNewsI18n::decompile(text, known.parts);
        send_spot_hint(host, id, spot_type, known.parts);
    }
}

}  // namespace XrrPdaSync
