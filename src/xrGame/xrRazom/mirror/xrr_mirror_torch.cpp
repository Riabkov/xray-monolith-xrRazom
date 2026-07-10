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

// Torch-spawn deadline shares the weapon-activation budget — both retry against
// the same "alife item not online yet" race window.
static constexpr u32 ACTIVATE_TIMEOUT_MS = 6000u;

// ── Mirror flashlight (peer-side) ────────────────────────────────────────────
// Spawns a CTorch on the proxy stalker the first time the peer's actor turns
// theirs on, and toggles via CTorch::Switch thereafter.
//
// Vanilla NPC torches work because the torch is in default supplies and goes
// through the standard inventory pickup chain on spawn:
//
//   net_Spawn → OnH_A_Chield → inventory().Take → routes by BaseSlot →
//   CInventory::Slot → CTorch::OnMoveToSlot → CAttachmentOwner::attach()
//
// Last step makes the torch a renderable child of the parent's torch_def_bone
// (the "head torch" model that visibly appears) AND lets CTorch::UpdateCL
// position light_render correctly via the parent's bone transforms.
//
// Spawning AFTER the stalker is online doesn't reliably auto-route through
// Slot — so we drive Slot() ourselves once the CObject is online, ensuring
// OnMoveToSlot/attach fire.
//
// Section change (rare — flashlight upgrade) triggers release+respawn so the
// new section's light params are loaded.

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

// Apply Slot placement + attach + Switch to a tracked mirror torch. Returns
// true if the CObject was online and the chain ran (or was already in the
// target state); false if the CObject hasn't come online yet — caller defers.
static bool xrr_apply_mirror_torch(CObject* parent_obj, u16 item_id, bool on)
{
    CObject* torch_obj = Level().Objects.net_Find(item_id);
    if (!torch_obj) return false;

    CTorch* torch = smart_cast<CTorch*>(torch_obj);
    if (!torch) return true;  // wrong class — nothing useful to retry

    CInventoryOwner* io = smart_cast<CInventoryOwner*>(parent_obj);

    // Drive Slot placement so the inventory tracks the torch in TORCH_SLOT —
    // dynamically-spawned children skip the auto-routing that vanilla supplies
    // get, so we do it explicitly. bNotActivate keeps the torch out of the
    // active item slot; strict_placement bypasses CanPutInSlot.
    if (io && !io->inventory().InSlot(torch))
        io->inventory().Slot(TORCH_SLOT, torch, /*bNotActivate*/true, /*strict_placement*/true);

    // enable(true) is the call vanilla NPC scripts make via
    // :enable_attachable_item(true). It flips m_enabled (so can_attach passes)
    // AND recursively invokes owner->attach(this), routing the torch's XFORM
    // through AttachmentCallback against the parent's bone (`bip01_head` per
    // device_torch ltx). Without it, attach silently no-ops and the torch
    // renders at its spawn coordinates instead of the head.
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

    // Self-heal: if the tracked CObject went offline for any reason, drop the
    // stale entry so the on-toggle path falls through to a fresh respawn
    // instead of forever deferring against a dead id.
    if (have_entry && !Level().Objects.net_Find(it->second.item_id))
    {
        release_torch(client_id);
        have_entry = false;
        it = m_torches.end();
    }

    // Off + nothing tracked → noop.
    if (!on && !have_entry) return;

    // Off with a tracked torch → flip the switch in place, keep the item alive
    // so the next on-toggle is a single Switch(true) without respawn churn.
    if (!on && have_entry)
    {
        if (!xrr_apply_mirror_torch(obj, it->second.item_id, false))
            m_pending_torch_switches.push_back({ client_id, false, Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS });
        it->second.on = false;
        return;
    }

    // Section change (rare — flashlight upgrade) → respawn with new params.
    if (have_entry && it->second.section != new_sec)
    {
        release_torch(client_id);
        have_entry = false;
        it = m_torches.end();
    }

    // Same section, already tracked → just flip the switch.
    if (have_entry)
    {
        if (!xrr_apply_mirror_torch(obj, it->second.item_id, true))
            m_pending_torch_switches.push_back({ client_id, true, Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS });
        it->second.on = true;
        return;
    }

    // Fresh spawn requested with no section → nothing to spawn.
    if (new_sec.empty()) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;
    if (!Level().Server) return;

    // CGameObject is all the spawn needs (Position + ai_location) — the old
    // CCustomMonster cast silently no-op'ed the fresh-spawn path for the
    // CActor-class peer avatar.
    CGameObject* parent = smart_cast<CGameObject*>(obj);
    if (!parent) return;

    const Fvector& pos = parent->Position();
    u32 lvid = parent->ai_location().level_vertex_id();
    u16 gvid = parent->ai_location().game_vertex_id();

    // Mirror the ensure_weapon spawn pattern: alife->spawn_item, then
    // Process_spawn so the server entity registry picks it up.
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

    // CObject usually isn't online the same tick Process_spawn returned;
    // defer the apply to drain_pending_torch_switches.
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
                return true;  // mirror torch released — drop the request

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
            return false;  // keep waiting
        });

    m_pending_torch_switches.erase(it, m_pending_torch_switches.end());
}

void MirrorRegistry::release_torch(u16 client_id)
{
    auto it = m_torches.find(client_id);
    if (it == m_torches.end()) return;

    u16 item_id = it->second.item_id;
    if (g_pGameLevel && Level().Server)
    {
        // Detach the torch from CAttachmentOwner::m_attached_objects before
        // releasing the alife entity. Torches enter that vector via
        // xrr_apply_mirror_torch's enable(true); skipping the matching
        // enable(false) leaves a dangling pointer on the parent stalker
        // and CAttachmentOwner::net_Destroy hits R_ASSERT(empty()) on level
        // unload (vanilla net_Stop bulk-destroys both child and parent).
        if (CObject* item_obj = Level().Objects.net_Find(item_id))
        {
            if (auto* attachable = smart_cast<CAttachableItem*>(item_obj))
            {
                if (attachable->enabled())
                    attachable->enable(false);
            }
        }

        // Online torch must go through GE_DESTROY (engine detaches + destroys it,
        // then frees the CSE/id); a raw alife->release would orphan the live
        // CObject and recycle its id. xrr_release_entity encodes the rule.
        xrr_release_entity(item_id);
    }
    m_torches.erase(it);
}
