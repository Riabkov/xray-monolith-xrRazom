#include "stdafx.h"
#include "pch_script.h"
#include "xrr_send_to_peer.h"
#include "xrr_container_sync.h"
#include "xrr_mirror_map.h"
#include "xrr_entity_release.h"
#include "Level.h"
#include "GameObject.h"
#include "Actor.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "ai_object_location.h"
#include "xrServer_Objects_ALife_Items.h"

static xr_map<u16, u32> s_suppressed_items;  // item_id → timestamp
static constexpr u32 SEND_TO_SUPPRESS_TTL_MS = 2000;

bool xrr_is_send_to_peer_transfer(u16 item_id)
{
    auto it = s_suppressed_items.find(item_id);
    if (it == s_suppressed_items.end()) return false;
    if (Device.dwTimeGlobal - it->second < SEND_TO_SUPPRESS_TTL_MS)
        return true;
    s_suppressed_items.erase(it);
    return false;
}

void xrr_mark_send_to_peer_transfer(u16 item_id)
{
    s_suppressed_items[item_id] = Device.dwTimeGlobal;
}

bool xrr_spawn_gift_into_actor(const XrrItemSnapshot& snap, u16* out_id)
{
    if (snap.section.empty()) return false;
    if (!g_pGameLevel) return false;

    CObject* actor_obj = Level().CurrentEntity();
    if (!actor_obj) return false;
    if (!smart_cast<CActor*>(actor_obj)) return false;  // not in-game actor (spectator etc.)

    CGameObject* go = smart_cast<CGameObject*>(actor_obj);
    if (!go) return false;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return false;

    const Fvector& pos  = actor_obj->Position();
    const u32      lvid = go->ai_location().level_vertex_id();
    const u16      gvid = go->ai_location().game_vertex_id();
    const u16      parent_id = static_cast<u16>(actor_obj->ID());

    // ITEM_MOVE, ahead on the same reliable lane, may already have re-parented
    // our copy here: then this is a refresh, and a spawn would mint a duplicate.
    if (snap.item_id != u16(-1))
        if (CSE_Abstract* held = xrr_server_entity(snap.item_id))
            if (held->ID_Parent == parent_id
                && xr_strcmp(held->s_name.c_str(), snap.section.c_str()) == 0)
            {
                xrr_defer_item_props(snap.item_id, snap);
                Msg("[xrRazom][send-to] gift %s(%u): already re-parented into our actor by "
                    "ITEM_MOVE — refresh only", snap.section.c_str(), snap.item_id);
                if (out_id) *out_id = snap.item_id;
                return true;
            }

    // Baked into the spawn packet: OnItemTake sends ITEM_INTENT ADD before the
    // deferred apply_to runs, so a plain spawn would report section defaults.
    const u16 adopt = xrr_adopt_host_id(snap.item_id, snap.section.c_str());
    CSE_Abstract* se = xrr_spawn_item_with_snapshot(alife, snap, pos, lvid, gvid,
                                                    parent_id, adopt);

    if (!se)
    {
        Msg("![xrRazom][send-to] spawn FAILED sec=%s parent=%u",
            snap.section.c_str(), parent_id);
        return false;
    }
    if (snap.item_id != u16(-1) && se->ID != snap.item_id)
        Msg("![xrRazom][send-to] gift %s: host id %u could not be adopted (local %u) — "
            "identity not shared for this gift", snap.section.c_str(), snap.item_id, se->ID);

    xrr_mark_send_to_peer_transfer(static_cast<u16>(se->ID));
    if (out_id) *out_id = static_cast<u16>(se->ID);

    // Never for section defaults: the empty snapshot would overwrite them with zeros.
    if (!snap.section_defaults)
        xrr_defer_item_props(se->ID, snap);
    return true;
}

int xrr_spawn_section_into_actor(const char* section)
{
    if (!section || !*section)
        return -1;
    XrrItemSnapshot snap;
    snap.section = section;
    snap.section_defaults = true;
    u16 id = u16(-1);
    if (!xrr_spawn_gift_into_actor(snap, &id))
        return -1;
    return int(id);
}
