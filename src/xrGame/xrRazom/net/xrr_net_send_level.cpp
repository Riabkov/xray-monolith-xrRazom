#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_manager.h"
#include "xrr_net_level_change.h"
#include "xrr_world_entry.h"
#include "xrr_time_authority.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_id_space.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_world_seed.h"
#include "../sync/xrr_world_rows.h"
#include "../sync/xrr_join_sync.h"
#include "../sync/xrr_peer_mdata.h"
#include "../sync/xrr_world_modes.h"
#include "../player/xrr_player_manager.h"
#include "../player/xrr_player_sync.h"
#include "Actor.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "Weapon.h"
#include "Level.h"
#include "character_info.h"
#include "ai_object_location.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_time_manager.h"
#include "script_engine.h"
#include <steam/isteamnetworkingsockets.h>

bool xrr_level_send_load_level(XrrNetManager* mgr, u64 peer_netid, pcstr level_name,
                               u32 lvid, u32 gvid,
                               float x, float y, float z, float yaw, pcstr faction,
                               bool with_cut,
                               PeerPlayerData* pd,
                               u8 kind,
                               float health)
{
    // A DETACH is this message alone: everything else is minted against the
    // loaded world and follows as WORLD_CREATE from the alife-load seam.
    {
        XrrWriter dest;
        dest.w_str(level_name);
        dest.w_u32(lvid);
        dest.w_u32(gvid);
        dest.w_f32(x);
        dest.w_f32(y);
        dest.w_f32(z);
        dest.w_u8(kind);
        dest.w_f32(yaw);
        mgr->send_rpc_to(peer_netid, XrrMsgType::LOAD_LEVEL, dest.buf);
    }
    if (kind == XRR_LOAD_SAVE_LOAD_DETACH)
    {
        Msg("[xrRazom] Sent LOAD_LEVEL to peer %llu: level=%s kind=save-load detach (destination only)",
            peer_netid, level_name);
        return true;
    }
    return xrr_level_send_world_create(mgr, peer_netid, level_name, faction, with_cut, pd, health);
}

bool xrr_level_send_world_create(XrrNetManager* mgr, u64 peer_netid, pcstr level_name,
                                 pcstr faction, bool with_cut, PeerPlayerData* pd, float health)
{
    // Ahead of WORLD_CREATE on the same reliable stream. A transition skips it:
    // the peer's autosave already holds its world.
    if (with_cut)
        for (const auto& info : mgr->get_player_manager()->peers())
            if (info.netid == peer_netid)
            {
                if (!xrr_world_rows_send(info.conn, peer_netid))
                {
                    xrr_world_rows_cut_done();
                    return false;
                }
                // From the cut on, world deltas reach it ahead of CLIENT_READY.
                mgr->get_player_manager()->subscribe_world(peer_netid);
                break;
            }

    // Before the lease mint: the lease must not take a recorded id, and a generator
    // too full for both shorts the lease, not the gear.
    u32 inv_count = 0;
    if (pd && !pd->inventory.empty())
        inv_count = xrr_serve_peer_gear_ids(peer_netid, *pd);

    // Must ship before the peer's build reserves it, or the peer's generator
    // squats ids the host just handed out.
    xr_vector<u16> lease_ids;
    xrr::idspace::host_mint_lease_inline(peer_netid, xrr::idspace::LEASE_INITIAL, lease_ids);

    // The head: the peer's build needs the lease and the clock before its first row.
    // The clock is not on LOAD_LEVEL: a DETACH's comes from the discarded world.
    XrrWriter writer;
    writer.w_u16(static_cast<u16>(lease_ids.size()));
    for (u16 id : lease_ids)
        writer.w_u16(id);
    {
        const CALifeSimulator* alife = ai().get_alife();
        writer.w_u64(xrr_game_time_now_ms());
        writer.w_f32(alife ? alife->time_manager().time_factor() : 1.f);
    }

    writer.w_str(faction ? faction : "");

    // Not floored: zero is the death mark, so a dead peer does not resurrect by
    // rejoining.
    writer.w_f32(health);

    writer.w_u8(xrr_world_modes_read(ai().script_engine().lua()));

    // Sent even when empty: its delivery lets the peer's m_data sweep arm.
    {
        XrrWriter body;
        if (pd) xrr_peer_mdata_assemble(*pd, body);
        writer.w_u32(static_cast<u32>(body.buf.size()));
        writer.buf.insert(writer.buf.end(), body.buf.begin(), body.buf.end());
        writer.w_u64(pd ? pd->mdata_at : 0);
    }

    if (inv_count)
    {
        writer.w_u32(pd->money);
        writer.w_u16(static_cast<u16>(pd->inventory.size()));
        for (const auto& kv : pd->inventory)
        {
            kv.second.write_entry(writer);
        }

        writer.w_str(pd->armor_section.c_str());
        writer.w_str(pd->weapon_section.c_str());
        writer.w_u8(pd->active_slot);
        writer.w_str(pd->helmet_section.c_str());

        for (int i = 0; i < 4; ++i)
            writer.w_str(pd->quick_slots[i].c_str());
        writer.w_u8(pd->lights);
    }

    mgr->send_rpc_to(peer_netid, XrrMsgType::WORLD_CREATE, writer.buf);

    // Same reliable stream, so the peer has the snapshot before it boots.
    for (const auto& info : mgr->get_player_manager()->peers())
        if (info.netid == peer_netid)
        {
            xrr_send_actor_snapshot(info.conn, peer_netid, ai().script_engine().lua());
            break;
        }

    Msg("[xrRazom] Sent WORLD_CREATE + actor snapshot to peer %llu: level=%s faction=%s inv=%u lease=%u "
        "cut=%d",
        peer_netid, level_name, faction ? faction : "", inv_count,
        (u32)lease_ids.size(), with_cut ? 1 : 0);
    if (pd)
        Msg("[xrRazom] WORLD_CREATE equip: armor=%s weapon=%s helmet=%s slot=%u qs=[%s][%s][%s][%s]",
            pd->armor_section.c_str(), pd->weapon_section.c_str(), pd->helmet_section.c_str(),
            pd->active_slot,
            pd->quick_slots[0].c_str(), pd->quick_slots[1].c_str(),
            pd->quick_slots[2].c_str(), pd->quick_slots[3].c_str());

    if (with_cut)
        xrr_world_rows_cut_done();
    return true;
}

bool xrr_read_world_create_head(XrrReader& rd, xr_vector<u16>& lease, u64& host_ms, float& tf)
{
    lease.clear();
    const u16 count = rd.r_u16();
    if (!rd.ok || u32(count) * 2 > u32(rd.end - rd.cursor))
    {
        rd.ok = false;
        return false;
    }
    lease.resize(count);
    for (u16 i = 0; i < count; ++i)
        lease[i] = rd.r_u16();
    host_ms = rd.r_u64();
    tf      = rd.r_f32();
    return rd.ok;
}

void xrr_level_send_show_start(XrrNetManager* mgr, u64 peer_netid, pcstr level_name,
                               u32 lvid, u32 gvid,
                               float x, float y, float z, u8 game_mode_flags, u8 eco_tier)
{
    XrrWriter writer;
    writer.w_str(level_name);
    writer.w_u32(lvid);
    writer.w_u32(gvid);
    writer.w_f32(x);
    writer.w_f32(y);
    writer.w_f32(z);
    writer.w_u8(game_mode_flags);
    writer.w_u8(eco_tier);
    mgr->send_rpc_to(peer_netid, XrrMsgType::SHOW_START, writer.buf);
    Msg("[xrRazom] Sent SHOW_START to peer %llu: level=%s game_mode_flags=0x%02X eco_tier=%u",
        peer_netid, level_name, game_mode_flags, eco_tier);
}

void XrrNetManager::send_client_ready(pcstr visual, pcstr faction,
                                      float x, float y, float z, u32 lvid, u32 gvid)
{
    if (!m_link.is_peer_connected()) return;

    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    xr_string weapon_section;
    u8 active_slot = 0;

    if (actor)
    {
        active_slot = xrr_avatar_hand_slot(actor);
        if (active_slot != NO_ACTIVE_SLOT)
            weapon_section = actor->inventory().ActiveItem()->object().cNameSect().c_str();
    }

    CInventoryOwner* inv_owner = smart_cast<CInventoryOwner*>(actor);

    XrrWriter writer;
    writer.w_u64(get_my_snetid());
    writer.w_str(visual  ? visual  : "");
    writer.w_str(faction ? faction : "");
    writer.w_f32(x); writer.w_f32(y); writer.w_f32(z);
    writer.w_u32(lvid);
    writer.w_u32(gvid);
    writer.w_str(weapon_section.c_str());
    writer.w_u8(active_slot);
    writer.w_s32(inv_owner ? inv_owner->Reputation() : 0);
    writer.w_s32(inv_owner ? inv_owner->Rank()       : 0);
    send_to_host_reliable(XrrMsgType::CLIENT_READY, writer.buf);
    Msg("[xrRazom] ClientReady sent: visual=%s faction=%s pos=(%.1f,%.1f,%.1f) lvid=%u gvid=%u weapon=%s slot=%u",
        visual, faction, x, y, z, lvid, gvid, weapon_section.c_str(), active_slot);
}

void XrrNetManager::on_local_actor_net_spawned()
{
    xrr_world_entry().rearm_host_auto();

    if (!m_link.is_peer_connected())  return;

    if (m_pending_join.has())
    {
        // On fake_start with the target still armed, xrr_relocate_join_actor never
        // applied: report anyway so the host's CLIENT_READY check redirects us.
        const bool stranded_in_fake_start =
            g_pGameLevel
            && 0 == xr_strcmp("fake_start", Level().name().c_str())
            && 0 != xr_strcmp("fake_start", m_pending_join.level.c_str());
        if (!stranded_in_fake_start) return;
        Msg("! [xrRazom] actor spawned on fake_start with pending join to '%s' — "
            "override failed, sending CLIENT_READY for redirect", m_pending_join.level.c_str());
    }

    CActor* actor = Actor();
    if (!actor) return;

    pcstr      visual_pc  = actor->cNameVisual().c_str();
    shared_str fac_id     = actor->CharacterInfo().Community().id();
    pcstr      faction_pc = (fac_id.size() > 0) ? *fac_id : "stalker";
    const Fvector& pos    = actor->Position();
    u32 lvid              = actor->ai_location().level_vertex_id();
    u32 gvid              = static_cast<u32>(actor->ai_location().game_vertex_id());

    send_client_ready(visual_pc ? visual_pc : "", faction_pc,
                      pos.x, pos.y, pos.z, lvid, gvid);

    Msg("[xrRazom] on_local_actor_net_spawned: CLIENT_READY sent  game_loaded=%d  auto_rejoin=%d",
        (int)m_game_loaded, (int)xrr_world_entry().auto_rejoin_pending());
}
