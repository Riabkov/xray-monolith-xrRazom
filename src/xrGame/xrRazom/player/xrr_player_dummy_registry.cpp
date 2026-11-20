#include "stdafx.h"
#include "pch_script.h"
#include "xrr_player_dummy_registry.h"
#include "../core/xrr_engine_bridge.h"
#include "../net/xrr_net_manager.h"
#include "Actor.h"

void XrrPlayerDummyRegistry::add(u64 peer_netid, u16 id)
{
    // Re-registering a netid onto a new id must not orphan the previous one in the
    // set — is_dummy and GetPeerCount answer from it.
    auto it = m_netid_to_id.find(peer_netid);
    if (it != m_netid_to_id.end() && it->second != id)
        m_ids.erase(it->second);

    m_ids.insert(id);
    m_netid_to_id[peer_netid] = id;
}

u16 XrrPlayerDummyRegistry::remove(u64 peer_netid)
{
    u16 id = u16(-1);
    auto it = m_netid_to_id.find(peer_netid);
    if (it != m_netid_to_id.end())
    {
        id = it->second;
        m_ids.erase(id);
        m_netid_to_id.erase(it);
    }
    m_armor.erase(peer_netid);
    m_community.erase(peer_netid);
    return id;
}

void XrrPlayerDummyRegistry::clear()
{
    m_ids.clear();
    m_netid_to_id.clear();
    m_proxy_weapons.clear();
    m_armor.clear();
    m_community.clear();
    m_deferred_equipped.clear();
}

void XrrPlayerDummyRegistry::defer_player_equipped(u64 sender_netid, pcstr visual, pcstr weapon_sec,
                                                   u8 active_slot, u8 lights,
                                                   u16 device_id, u8 addon_state, u8 fire_mode, u8 gl_mode,
                                                   u16 weapon_item_id, u16 outfit_item_id,
                                                   u16 helmet_item_id, u16 torch_item_id,
                                                   u16 worn_light_id)
{
    DeferredPlayerEquipped deferred;
    deferred.visual         = visual ? visual : "";
    deferred.weapon_sec     = weapon_sec ? weapon_sec : "";
    deferred.active_slot    = active_slot;
    deferred.lights         = lights;
    deferred.device_id      = device_id;
    deferred.addon_state    = addon_state;
    deferred.fire_mode      = fire_mode;
    deferred.gl_mode        = gl_mode;
    deferred.weapon_item_id = weapon_item_id;
    deferred.outfit_item_id = outfit_item_id;
    deferred.helmet_item_id = helmet_item_id;
    deferred.torch_item_id  = torch_item_id;
    deferred.worn_light_id  = worn_light_id;
    m_deferred_equipped[sender_netid] = std::move(deferred);
    Msg("[xrRazom][Client] defer_player_equipped: netid=%llu visual=%s weapon=%s torch=%u lights=%u worn_light=%u",
        sender_netid, visual ? visual : "", weapon_sec ? weapon_sec : "",
        (unsigned)torch_item_id, (unsigned)lights, (unsigned)worn_light_id);
}

const DeferredPlayerEquipped* XrrPlayerDummyRegistry::deferred_equipped(u64 netid) const
{
    auto it = m_deferred_equipped.find(netid);
    return it != m_deferred_equipped.end() ? &it->second : nullptr;
}

xr_string XrrPlayerDummyRegistry::armor(u64 peer_netid) const
{
    auto it = m_armor.find(peer_netid);
    return (it != m_armor.end()) ? it->second : xr_string();
}

xr_string XrrPlayerDummyRegistry::community(u64 peer_netid) const
{
    auto it = m_community.find(peer_netid);
    return (it != m_community.end()) ? it->second : xr_string();
}

u16 XrrPlayerDummyRegistry::avatar_id(u64 netid) const
{
    auto it = m_netid_to_id.find(netid);
    return (it != m_netid_to_id.end()) ? it->second : u16(-1);
}

u64 XrrPlayerDummyRegistry::peer_netid(u32 id) const
{
    for (const auto& kv : m_netid_to_id)
        if (kv.second == id) return kv.first;
    return 0;
}

void XrrPlayerDummyRegistry::register_proxy_weapon(u16 proxy_id, u8 slot, pcstr section)
{
    if (!section || slot == 0) return;
    m_proxy_weapons[proxy_id] = { slot, xr_string(section) };
}

bool XrrPlayerDummyRegistry::consume_proxy_weapon(u16 proxy_id, u8& out_slot, xr_string& out_section)
{
    auto it = m_proxy_weapons.find(proxy_id);
    if (it == m_proxy_weapons.end()) return false;
    out_slot    = it->second.slot;
    out_section = it->second.section;
    m_proxy_weapons.erase(it);
    return true;
}

bool xrr_is_player_dummy(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->dummies().is_dummy(id);
}

bool xrr_is_remote_actor(const CActor* actor)
{
    return actor != g_actor;
}

u32 xrr_player_dummy_ids(u16* out, u32 cap)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return 0;
    u32 count = 0;
    for (u32 host_id : mgr->dummies().ids())
    {
        if (count >= cap) break;
        out[count++] = u16(host_id);
    }
    return count;
}
