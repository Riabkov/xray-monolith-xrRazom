#include "stdafx.h"
#include "xrr_npc_info_sync.h"
#include "xrr_join_chunk.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_dispatch_ctx.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_lifetime.h"
#include "../mirror/xrr_mirror_registry.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_registry_container.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "InventoryOwner.h"
#include "GameObject.h"
#include "Level.h"
#include "UIGameSP.h"
#include "ui/UITalkWnd.h"
#include "../../xrEngine/xr_object_list.h"
#include <cstring>

namespace
{
    constexpr char kPrefix[]    = "npcx_";
    constexpr char kCompanion[] = "npcx_is_companion";
    // Snapshot sentinel: the host's set replaces the peer's, which a host
    // save-load changes wholesale with no deltas.
    constexpr u16  kClearAll    = u16(-1);

    struct PeerNpcInfoSessionState
    {
        // The host's npcx_ set per NPC. Kept across the mirror's offline spells,
        // erased by the host's release of the id.
        xr_map<u16, xr_set<shared_str>> infos;
        xr_vector<u16>                   roster;
    };
    XrrPerSession<PeerNpcInfoSessionState> s_peer_session;
    bool s_applying = false;

    bool is_npcx(pcstr name) { return name && 0 == std::strncmp(name, kPrefix, sizeof(kPrefix) - 1); }

    // An avatar's infos are its owner's, like a mirror's, dead or alive.
    bool remote_owned(XrrNetManager& net, u16 id)
    {
        return xrr_host_creature_at(id) || net.dummies().is_dummy(id);
    }

    CInventoryOwner* online_mirror(u16 id)
    {
        auto* mgr = XrrNetManager::get();
        if (!mgr || !g_pGameLevel || !remote_owned(*mgr, id)) return nullptr;
        return smart_cast<CInventoryOwner*>(Level().Objects.net_Find(id));
    }

    // CActor::OnReceiveInfo's refresh, for the partner: a forwarded recruit's flag lands
    // after the talk window rebuilt its topics without it.
    void refresh_talk_with(const CInventoryOwner* io)
    {
        CUIGameSP* ui = smart_cast<CUIGameSP*>(CurrentGameUI());
        if (ui && ui->TalkMenu && ui->TalkMenu->IsShown() && ui->TalkMenu->OthersInvOwner() == io)
            ui->TalkMenu->NeedUpdateQuestions();
    }

    void apply(CInventoryOwner* io, const shared_str& name, bool add)
    {
        if (io->HasInfo(name) == add) return;
        s_applying = true;
        io->TransferInfo(name, add);
        s_applying = false;
        refresh_talk_with(io);
    }

    void write_entry(XrrWriter& writer, u16 id, pcstr name, bool add)
    {
        writer.w_u16(id);
        writer.w_u8(add ? 1 : 0);
        writer.w_str(name);
    }
}

void xrr_on_npc_info_portion(u16 id, const char* info_id, bool add)
{
    if (!is_npcx(info_id)) return;
    XrrHost* host = xrr_host();
    if (!host || !host->net.has_active_peers()) return;

    XrrWriter writer;
    writer.w_u16(1);
    write_entry(writer, id, info_id, add);
    host->net.send_rpc_all_incl_joining(XrrMsgType::NPC_INFO_PORTION, writer.buf);
}

bool xrr_npc_info_write_blocked(u16 id, const char* info_id)
{
    if (s_applying || !is_npcx(info_id)) return false;
    XrrPeer* peer = xrr_peer();
    return peer && remote_owned(peer->net, id);
}

void XrrNpcInfoSync::send_snapshot(HSteamNetConnection conn, u64 netid)
{
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    JoinBulkChunker chunker(conn, XrrMsgType::NPC_INFO_PORTION);
    chunker.next_entry();
    write_entry(chunker.writer, kClearAll, "", false);
    for (const auto& [id, infos] : alife->registry().get<CInfoPortionRegistry>().objects())
    {
        // The registry keeps a released NPC's infos, and its id may now hold an item; a
        // dead companion keeps its flag. Neither is the host's companion any more.
        const auto* npc = smart_cast<const CSE_ALifeCreatureAbstract*>(alife->objects().object(id, true));
        if (!npc || !npc->g_Alive() || !smart_cast<const CSE_ALifeTraderAbstract*>(npc))
            continue;
        for (const auto& name : infos)
            if (is_npcx(name.c_str()))
            {
                chunker.next_entry();
                write_entry(chunker.writer, id, name.c_str(), true);
            }
    }
    const u32 total = chunker.finish() - 1;
    if (total)
        Msg("[xrRazom][companion] npcx snapshot: %u infos (%u chunks) -> peer %llu",
            total, chunker.chunks(), netid);
}

void XrrNpcInfoSync::handle(XrrDown& down)
{
    XrrReader& rd = down.rd;
    xr_map<u16, xr_set<shared_str>>& peer_infos = s_peer_session->infos;
    const u16 count = rd.r_u16();
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const u16 id  = rd.r_u16();
        const bool add = rd.r_u8() != 0;
        char buf[256];
        xrr_copy_strview(buf, rd.r_str());
        if (!rd.good()) break;

        if (id == kClearAll)
        {
            peer_infos.clear();
            continue;
        }

        const shared_str name(buf);
        if (add)
            peer_infos[id].insert(name);
        else if (auto it = peer_infos.find(id); it != peer_infos.end())
            it->second.erase(name);

        if (CInventoryOwner* io = online_mirror(id))
            apply(io, name, add);
    }
}

void XrrNpcInfoSync::on_mirror_net_spawn(CGameObject* obj)
{
    const xr_map<u16, xr_set<shared_str>>& peer_infos = s_peer_session->infos;
    const auto infos = peer_infos.find(obj->ID());
    if (infos == peer_infos.end()) return;
    XrrPeer* peer = xrr_peer();
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(obj);
    if (!io || !peer || !remote_owned(peer->net, obj->ID())) return;
    for (const auto& name : infos->second)
        apply(io, name, true);
}

u32 XrrNpcInfoSync::companion_count()
{
    static const shared_str companion(kCompanion);
    PeerNpcInfoSessionState& session = *s_peer_session;
    session.roster.clear();
    for (const auto& [id, infos] : session.infos)
        if (infos.count(companion) && xrr_peer_world_live(smart_cast<CEntity*>(online_mirror(id))))
            session.roster.push_back(id);
    return u32(session.roster.size());
}

u16 XrrNpcInfoSync::companion_id_at(u32 index)
{
    const xr_vector<u16>& roster = s_peer_session->roster;
    return index < roster.size() ? roster[index] : u16(-1);
}

u32 XrrNpcInfoSync::companion_known_count()
{
    static const shared_str companion(kCompanion);
    u32 count = 0;
    for (const auto& [id, infos] : s_peer_session->infos)
        if (infos.count(companion) && (!xrr_host_creature_at(id) || xrr_live_host_creature_at(id)))
            ++count;
    return count;
}

void XrrNpcInfoSync::forget(u16 id)
{
    s_peer_session->infos.erase(id);
}
