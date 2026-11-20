#include "stdafx.h"
#include "pch_script.h"

#include "xrr_player_roster.h"
#include "xrr_peer_data.h"
#include "xrr_player_manager.h"

#include "../core/xrr_buf.h"
#include "../core/xrr_lifetime.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_dispatch_ctx.h"

#include "Level.h"
#include "map_manager.h"
#include "map_location.h"
#include "map_marks.h"

namespace {

struct RosterEntry { u64 netid; u8 index; };

struct RosterSessionState
{
    // The table last sent (host) or received (peer); read every frame by the tint.
    xr_vector<RosterEntry> table;
};
XrrPerSession<RosterSessionState> s_session;

// A connected player's index is taken; an offline one's is kept for its rejoin unless
// nothing else is free. Index 0 is the host's.
void assign(XrrNetManager* mgr, PeerPlayerData& pd)
{
    const u32 size = CMapMarkManager::palette_size();
    if (!size)
        return;
    xr_vector<u8> taken(size, 0), reserved(size, 0);
    taken[0] = 1;
    for (const auto& kv : mgr->peer_db())
    {
        const PeerPlayerData& other = kv.second;
        if (&other == &pd || other.palette_index >= size)
            continue;
        (other.connected ? taken : reserved)[other.palette_index] = 1;
    }
    if (pd.palette_index < size && !taken[pd.palette_index])
        return;
    for (int honour_reserved = 1; honour_reserved >= 0; --honour_reserved)
        for (u8 i = 1; i < size; ++i)
            if (!taken[i] && !(honour_reserved && reserved[i]))
            {
                pd.palette_index = i;
                return;
            }
}

void send_table(XrrNetManager* mgr)
{
    xr_vector<RosterEntry>& table = s_session->table;
    table.clear();
    table.push_back({ mgr->get_my_snetid(), 0 });
    XrrPlayerManager* pm = mgr->get_player_manager();
    for (const auto& peer : pm->peers())
    {
        const PeerPlayerData* pd = mgr->peer_db().find(pm->peer_nickname(peer.netid).c_str());
        if (pd && pd->palette_index < CMapMarkManager::palette_size())
            table.push_back({ peer.netid, pd->palette_index });
    }

    XrrWriter writer;
    writer.w_u8(u8(table.size()));
    for (const RosterEntry& entry : table)
    {
        writer.w_u64(entry.netid);
        writer.w_u8(entry.index);
    }
    mgr->send_rpc_all(XrrMsgType::PLAYER_ROSTER, writer.buf);
    xrr_player_roster_tint_arrows(mgr);
}

} // namespace

u8 xrr_player_palette_index(u64 netid)
{
    if (netid == 0)
        return 0;
    for (const RosterEntry& entry : s_session->table)
        if (entry.netid == netid)
            return entry.index;
    return XRR_PALETTE_NONE;
}

u32 xrr_player_color(u64 netid)
{
    return CMapMarkManager::palette_color(xrr_player_palette_index(netid));
}

void xrr_player_roster_on_join(XrrNetManager* mgr, u64 netid)
{
    XrrPlayerManager* pm = mgr->get_player_manager();
    if (PeerPlayerData* pd = mgr->peer_db().find(pm->peer_nickname(netid).c_str()))
        assign(mgr, *pd);
    send_table(mgr);
}

void xrr_player_roster_receive(XrrDown& down)
{
    XrrReader& rd = down.rd;
    const u8 count = rd.r_u8();
    xr_vector<RosterEntry> table(count);
    for (RosterEntry& entry : table)
    {
        entry.netid = rd.r_u64();
        entry.index = rd.r_u8();
    }
    if (!rd.good())
    {
        Msg("![xrRazom][Roster] dropped: malformed table");
        return;
    }
    s_session->table.swap(table);
    xrr_player_roster_tint_arrows(&down.peer.net);
}

void xrr_player_roster_tint_arrows(XrrNetManager* mgr)
{
    if (!g_pGameLevel || !mgr->is_session_active())
        return;

    static const shared_str spot_type("xrr_player_location");
    CMapManager& mm = Level().MapManager();
    for (const auto& kv : mgr->dummies().netid_to_id())
        if (CMapLocation* ml = mm.GetMapLocation(spot_type, kv.second))
            ml->SetSpotColor(xrr_player_color(kv.first));
}
