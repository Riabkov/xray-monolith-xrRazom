#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_entity_release.h"
#include "Torch.h"
#include "attachable_item.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "InventoryOwner.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "GameObject.h"
#include "ai_object_location.h"
#include "Level.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "xrServer_Objects_Abstract.h"
#include "ai_monster_space.h"
#include <algorithm>

static constexpr u32 ACTIVATE_TIMEOUT_MS = 6000u;

bool MirrorRegistry::is_torch_item(u16 id) const
{
    for (const auto& kv : m_torches)
        if (kv.second.item_id == id) return true;
    return false;
}

bool xrr_is_mirror_torch_item(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->mirrors().is_torch_item(id);
}

// False while the torch has not come online yet; the caller defers.
static bool xrr_apply_mirror_torch(CObject* parent_obj, u16 item_id, bool on)
{
    CObject* torch_obj = Level().Objects.net_Find(item_id);
    if (!torch_obj) return false;

    CTorch* torch = smart_cast<CTorch*>(torch_obj);
    if (!torch) return true;  // wrong class: a retry can't help

    CInventoryOwner* io = smart_cast<CInventoryOwner*>(parent_obj);

    // A torch spawned after its owner is online skips vanilla's slot auto-routing.
    if (io && !io->inventory().InSlot(torch))
        io->inventory().Slot(TORCH_SLOT, torch, /*bNotActivate*/true, /*strict_placement*/true);

    // Without enable(true) attach silently no-ops and the torch renders at its
    // spawn point instead of the head bone.
    if (CAttachableItem* attachable = smart_cast<CAttachableItem*>(torch))
    {
        if (!attachable->enabled())
            attachable->enable(true);
    }

    torch->Switch(on);
    return true;
}

void MirrorRegistry::ensure_torch(u16 client_id, pcstr section, bool on)
{
    if (!g_pGameLevel) return;

    CObject* obj = Level().Objects.net_Find(client_id);
    if (!obj) return;
    if (!smart_cast<CInventoryOwner*>(obj)) return;

    xr_string new_sec = section ? section : "";

    auto it = m_torches.find(client_id);
    bool have_entry = (it != m_torches.end());

    // A torch gone offline is respawned rather than deferred against forever.
    if (have_entry && !Level().Objects.net_Find(it->second.item_id))
    {
        release_torch(client_id);
        have_entry = false;
        it = m_torches.end();
    }

    if (!on && !have_entry) return;

    // Off keeps the item alive so the next on-toggle is a plain Switch.
    if (!on && have_entry)
    {
        if (!xrr_apply_mirror_torch(obj, it->second.item_id, false))
            m_pending_torch_switches.push_back({ client_id, false, Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS });
        it->second.on = false;
        return;
    }

    if (have_entry && it->second.section != new_sec)
    {
        release_torch(client_id);
        have_entry = false;
        it = m_torches.end();
    }

    if (have_entry)
    {
        if (!xrr_apply_mirror_torch(obj, it->second.item_id, true))
            m_pending_torch_switches.push_back({ client_id, true, Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS });
        it->second.on = true;
        return;
    }

    if (new_sec.empty()) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;
    if (!Level().Server) return;

    CGameObject* parent = smart_cast<CGameObject*>(obj);
    if (!parent) return;

    const Fvector& pos = parent->Position();
    u32 lvid = parent->ai_location().level_vertex_id();
    u16 gvid = parent->ai_location().game_vertex_id();

    NET_Packet packet;
    packet.w_begin(M_SPAWN);
    packet.w_stringZ(new_sec.c_str());

    CSE_Abstract* item = a->spawn_item(new_sec.c_str(), pos, lvid, gvid, client_id, false);
    if (!item)
    {
        Msg("![xrRazom][Client] ensure_torch: spawn_item(%s) failed for client_id=%u",
            new_sec.c_str(), client_id);
        return;
    }
    item->Spawn_Write(packet, FALSE);
    a->server().FreeID(item->ID, 0);
    F_entity_Destroy(item);

    ClientID clientID;
    clientID.set(0xffff);

    u16 dummy;
    packet.r_begin(dummy);
    VERIFY(dummy == M_SPAWN);
    CSE_Abstract* se = a->server().Process_spawn(packet, clientID);
    if (!se)
    {
        Msg("![xrRazom][Client] ensure_torch: Process_spawn failed for client_id=%u", client_id);
        return;
    }

    MirrorTorch entry;
    entry.section = new_sec;
    entry.item_id = se->ID;
    entry.on      = true;
    m_torches[client_id] = entry;

    if (!xrr_apply_mirror_torch(obj, se->ID, true))
        m_pending_torch_switches.push_back({ client_id, true, Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS });
}

void MirrorRegistry::drain_pending_torch_switches()
{
    if (!g_pGameLevel || m_pending_torch_switches.empty()) return;

    auto it = std::remove_if(m_pending_torch_switches.begin(), m_pending_torch_switches.end(),
        [this](PendingTorchSwitch& entry)
        {
            auto mit = m_torches.find(entry.client_id);
            if (mit == m_torches.end())
                return true;

            CObject* parent_obj = Level().Objects.net_Find(entry.client_id);
            if (parent_obj && xrr_apply_mirror_torch(parent_obj, mit->second.item_id, entry.on))
            {
                mit->second.on = entry.on;
                return true;
            }

            if (Device.dwTimeGlobal > entry.deadline_ms)
            {
                Msg("![xrRazom][torch] drain: item=%u never came online for client=%u",
                    (unsigned)mit->second.item_id, entry.client_id);
                return true;
            }
            return false;
        });

    m_pending_torch_switches.erase(it, m_pending_torch_switches.end());
}

void MirrorRegistry::detach_torch_attachment(u16 client_id)
{
    auto it = m_torches.find(client_id);
    if (it == m_torches.end()) return;

    if (!g_pGameLevel) return;
    if (CObject* item_obj = Level().Objects.net_Find(it->second.item_id))
        if (auto* attachable = smart_cast<CAttachableItem*>(item_obj))
            if (attachable->enabled())
                attachable->enable(false);
}

void MirrorRegistry::release_torch(u16 client_id)
{
    auto it = m_torches.find(client_id);
    if (it == m_torches.end()) return;

    u16 item_id = it->second.item_id;
    if (g_pGameLevel && Level().Server)
    {
        // Undo enable(true) before the release, or the parent keeps a dangling
        // attached-object pointer and CAttachmentOwner::net_Destroy asserts on unload.
        if (CObject* item_obj = Level().Objects.net_Find(item_id))
        {
            if (auto* attachable = smart_cast<CAttachableItem*>(item_obj))
            {
                if (attachable->enabled())
                    attachable->enable(false);
            }
        }

        xrr_release_entity(item_id);
    }
    m_torches.erase(it);
}
