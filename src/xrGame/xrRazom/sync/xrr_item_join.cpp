#include "stdafx.h"
#include "pch_script.h"
#include "xrr_item_join.h"
#include "xrr_item_facts_host.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "Level.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Items.h"

static u32 send_player_item_facts(HSteamNetConnection conn, const CALifeSimulator* alife,
                                  u16 player_id)
{
    CSE_Abstract* pse = alife->objects().object(player_id, true);
    if (!pse) return 0;

    const u16 parent_wire = player_id == 0 ? XRR_PARENT_HOST_ACTOR : player_id;

    u32 count = 0;
    for (u16 child_id : pse->children)
    {
        CSE_Abstract* cse = alife->objects().object(child_id, true);
        if (!cse || !smart_cast<CSE_ALifeItem*>(cse)) continue;
        if (xrr_item_withheld_from_peers(cse->s_name.c_str(), player_id)) continue;

        XrrWriter writer;
        xrr_write_item_spawn(writer, cse, parent_wire);
        XrrRpcDispatcher::send_reliable(conn, XrrMsgType::ITEM_SPAWN, writer.buf);
        ++count;
    }
    return count;
}

void xrr_send_join_player_items(HSteamNetConnection conn, u64 joiner_netid)
{
    XrrHost* host = xrr_host();
    if (!host || !g_pGameLevel) return;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    xr_vector<u16> players;
    if (CObject* actor = Level().CurrentEntity())
        players.push_back(static_cast<u16>(actor->ID()));
    for (const auto& info : host->net.get_player_manager()->peers())
    {
        if (info.netid == joiner_netid) continue;
        const u16 avatar_h = host->net.dummies().avatar_id(info.netid);
        if (avatar_h != u16(-1)) players.push_back(avatar_h);
    }

    u32 total = 0;
    for (u16 pid : players)
        total += send_player_item_facts(conn, alife, pid);
    Msg("[xrRazom] JoinPlayerItems: %u items across %u players -> peer %llu",
        total, static_cast<u32>(players.size()), joiner_netid);
}
