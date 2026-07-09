#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../sync/xrr_entity_release.h"
#include "ai/stalker/ai_stalker.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "Weapon.h"
#include "WeaponMagazined.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "CustomMonster.h"
#include "InventoryOwner.h"
#include "ai_object_location.h"
#include "Level.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "xrServer_Objects_Abstract.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <algorithm>

// ── Mirror weapon spawn / activate / addon state (peer-side) ─────────────────

// Pending-arm deadline. Each tick the drain re-tries reconcile_active_weapon, waiting for
// the desired weapon to appear in the NPC's inventory — either from the ALIFE_NPC_INVENTORY
// snapshot (join/corpse NPCs) or a fallback spawn (runtime NPCs). The wait covers the
// snapshot landing + the weapon CObject coming online, which can span several ticks on a
// dense join wave. Only past this deadline (with no snapshot coming) do we fallback-spawn.
static constexpr u32 ACTIVATE_TIMEOUT_MS = 6000u;

// Deadline for replaying a WEAPON_CHANGE that beat its mirror into existence. On a
// level transition the peer is still loading when the host fires these, so the gap
// to mapping + online can span a load screen — keep the bound generous, but drop
// the entry eventually so an NPC that went offline host-side doesn't leak.
static constexpr u32 WEAPON_CHANGE_RETRY_TIMEOUT_MS = 15000u;

// ── Mirror weapon magazine refill (peer-side fire sync) ───────────────────────

// CInventoryOwner, not CAI_Stalker: the actor-class peer avatar replays shots
// through the same channel (handle_actor_shots → fire_mirror_shells).
void MirrorRegistry::refill_weapon(CInventoryOwner* st, bool force)
{
    if (!st) return;

    CWeaponMagazined* w = smart_cast<CWeaponMagazined*>(st->inventory().ActiveItem());
    if (!w) return;

    // If magazine has enough ammo, no refill needed. The host's GOAP reload + ammo-box
    // top-up (CObjectActionReload / try_advance_ammo) is dead on mirrors, so without a
    // forced top-up on the host's reload edge the mirror's magazine drifts down and can
    // empty mid-burst. force=true bypasses this threshold for exactly that case.
    if (!force && w->GetAmmoElapsed() >= 5) return;

    // Refill magazine to full — prevents VERIFY(m_magazine.size()) failure in FireTrace
    // This is a visual-only sync: mirror bullets don't deal damage (SendHitAllowed guard).
    // No log here: fire_mirror_shells force-calls this per shell (hot path) — a Msg would spam.
    w->RefillMagazineForMirror();
}

// ── Mirror weapon state management (peer-side) ─────────────────────────────────

void MirrorRegistry::release_weapon(u16 client_id)
{
    auto it = m_weapons.find(client_id);
    if (it == m_weapons.end()) return;

    u16 item_id = it->second.item_id;

    // Level().Server exists even in singleplayer (local server for A-Life)
    // but we guard for safety during level transitions.
    // Validate the alife object registry too: the mirror weapon may have been
    // released elsewhere (e.g. NPC AI dropping a bolt). xrr_release_entity sends
    // GE_DESTROY for the online weapon — the engine detaches + destroys its addon
    // children first, then frees the CSE/id. A raw alife->release() here would
    // orphan the live CObject and recycle its id under it.
    if (g_pGameLevel && Level().Server && ai().get_alife()
        && ai().get_alife()->objects().object(item_id, true))
    {
        xrr_release_entity(item_id);
        Msg("[xrRazom][Client] release_weapon: client_id=%u item_id=%u", client_id, item_id);
    }
    m_weapons.erase(it);
}

// Make the desired weapon (m_weapons[client_id]) the active item, using an item ALREADY
// in the NPC's inventory — placed there by the ALIFE_NPC_INVENTORY snapshot, or by a
// fallback spawn. This is the vanilla model: weapons live in the inventory; "switching
// weapons" is just Activate(slot) / strapped_mode, never create/destroy. Returns true once
// our weapon is the active item (or holstered); false if it isn't in the inventory yet.
bool MirrorRegistry::reconcile_active_weapon(u16 client_id)
{
    auto wit = m_weapons.find(client_id);
    if (wit == m_weapons.end()) return true;        // nothing desired

    if (!g_pGameLevel) return false;
    CObject* obj = Level().Objects.net_Find(client_id);
    if (!obj) return false;
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(obj);
    if (!io) return false;

    const u8 slot = wit->second.slot;

    // slot 0 = holstered: nothing active. The weapon stays in inventory (vanilla).
    if (slot == 0)
    {
        io->inventory().Activate(0);
        return true;
    }
    if (wit->second.section.empty()) return true;

    // Find the desired weapon already in the inventory, matched by section (the host's
    // active weapon is unique by section). Snapshot- or fallback-spawned.
    CInventoryItem* found = nullptr;
    for (CInventoryItem* item : io->inventory().m_all)
    {
        if (item && wit->second.section == item->object().cNameSect().c_str())
        {
            found = item;
            break;
        }
    }
    if (!found) return false;                        // not in inventory yet

    // Force it into the active slot and activate. strict_placement writes m_slots[slot]
    // directly, so it wins regardless of BaseSlot — no destructive slot-strip needed
    // (mirrors carry no default supplies post-0093b546).
    io->inventory().Slot(slot, found, /*bNotActivate*/true, /*strict_placement*/true);
    io->inventory().Activate(slot);

    if (CWeapon* wpn = smart_cast<CWeapon*>(found))
    {
        wpn->SetAddonsState(wit->second.addon_state);
        wpn->InitAddons();              // re-load addon-derived params (e.g. GL launch speed)
        wpn->UpdateAddonsVisibility();  // refresh world-model bones (silencer/scope/GL)
    }
    wit->second.item_id = found->object().ID();

    if (io->inventory().GetActiveSlot() == slot)
    {
        CInventoryItem* active = io->inventory().ActiveItem();
        if (active && active->object().ID() == wit->second.item_id)
            return true;
    }
    return false;
}

// Fallback only: spawn the desired weapon into the NPC's inventory. Used for runtime NPCs
// that never receive an ALIFE_NPC_INVENTORY snapshot (join/corpse NPCs get the weapon from
// the snapshot instead). Spawns as a child of the NPC; it lands in m_all when it comes
// online, and reconcile_active_weapon then activates it. Does NOT activate or track here.
void MirrorRegistry::spawn_weapon_entity(u16 client_id)
{
    auto wit = m_weapons.find(client_id);
    if (wit == m_weapons.end() || wit->second.section.empty()) return;
    if (!g_pGameLevel) return;

    // CGameObject, not CCustomMonster: player avatars (CXrrPeerAvatar) are
    // CActor-derived — a SIBLING of CCustomMonster — and get their weapon only
    // through PLAYER_EQUIPPED → ensure_weapon → this fallback (no NPC-inventory
    // snapshot). The old cast silently dropped them empty-handed. Everything
    // used below (Position, ai_location, parenting by id) lives on CGameObject.
    CGameObject* owner = smart_cast<CGameObject*>(Level().Objects.net_Find(client_id));
    if (!owner) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    const xr_string section = wit->second.section;   // copy: spawn may rehash m_weapons
    const Fvector&  pos  = owner->Position();
    u32             lvid = owner->ai_location().level_vertex_id();
    u16             gvid = owner->ai_location().game_vertex_id();

    NET_Packet packet;
    packet.w_begin(M_SPAWN);
    packet.w_stringZ(section.c_str());

    CSE_Abstract* item = a->spawn_item(section.c_str(), pos, lvid, gvid, client_id, false);
    if (!item)
    {
        Msg("![xrRazom][Client] mirror weapon fallback spawn_item(%s) failed for client=%u", section.c_str(), client_id);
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
        Msg("![xrRazom][Client] mirror weapon fallback Process_spawn failed for client=%u", client_id);
        return;
    }
    Msg("[xrRazom][Client] mirror weapon fallback spawned %s -> id=%u parent=%u",
        section.c_str(), se->ID, client_id);
}

void MirrorRegistry::queue_arm(u16 client_id)
{
    for (auto& e : m_pending_slot_activations)
        if (e.client_id == client_id)
        {
            e.spawned     = false;
            e.deadline_ms = Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS;
            return;
        }
    m_pending_slot_activations.push_back({ client_id, false, Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS });
}

void MirrorRegistry::rearm(u16 client_id)
{
    if (m_weapons.find(client_id) == m_weapons.end()) return;   // nothing desired yet
    if (reconcile_active_weapon(client_id)) return;
    queue_arm(client_id);
}

void MirrorRegistry::ensure_weapon(u16 client_id, u8 slot, pcstr section, u8 addon_state)
{
    if (!g_pGameLevel) return;

    CObject* obj = Level().Objects.net_Find(client_id);
    if (!obj) return;
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(obj);
    if (!io) return;

    // Holster: slot 0 = NO_ACTIVE_SLOT. Deactivate; the weapon stays in inventory so a
    // later re-draw just re-activates it (vanilla — no destroy/respawn).
    if (slot == 0)
    {
        io->inventory().Activate(0);
        if (auto it = m_weapons.find(client_id); it != m_weapons.end())
            it->second.slot = 0;
        return;
    }

    if (!section || !section[0]) return;

    auto it = m_weapons.find(client_id);

    // True no-op: same weapon already desired and active.
    if (it != m_weapons.end()
        && it->second.slot == slot
        && it->second.section == section
        && it->second.addon_state == addon_state
        && it->second.item_id != u16(-1))
        return;

    // Addon-only change on the same active weapon (e.g. scope attached): apply in place,
    // no re-activation (avoids replaying the draw animation).
    if (it != m_weapons.end()
        && it->second.slot == slot
        && it->second.section == section
        && it->second.item_id != u16(-1))
    {
        it->second.addon_state = addon_state;
        if (CObject* item_obj = Level().Objects.net_Find(it->second.item_id))
            if (CWeapon* wpn = smart_cast<CWeapon*>(item_obj))
            {
                wpn->SetAddonsState(addon_state);
                wpn->InitAddons();
                wpn->UpdateAddonsVisibility();
                return;
            }
        // item not online → fall through to reconcile/queue
    }

    // Record the desired weapon. Reset the cached item_id on a section change so reconcile
    // re-finds the right item; keep it otherwise (re-draw after a holster).
    const bool section_changed = (it == m_weapons.end()) || (it->second.section != section);
    MirrorWeapon& w = m_weapons[client_id];
    w.section     = section;
    w.slot        = slot;
    w.addon_state = addon_state;
    if (section_changed) w.item_id = u16(-1);

    // Arm from an item already in inventory (the snapshot's weapon). No spawn, and the
    // previously-active weapon is LEFT in inventory (vanilla slot switch — never destroyed).
    // If the weapon isn't present yet, queue a pending arm: the drain waits for the
    // snapshot and only fallback-spawns for runtime NPCs that get no snapshot.
    if (!reconcile_active_weapon(client_id))
        queue_arm(client_id);
}

void MirrorRegistry::drain_pending_slot_activations()
{
    if (!g_pGameLevel || m_pending_slot_activations.empty()) return;

    XrrNetManager* mgr = XrrNetManager::get();

    auto it = std::remove_if(m_pending_slot_activations.begin(), m_pending_slot_activations.end(),
        [this, mgr](PendingSlotActivate& e)
        {
            if (!Level().Objects.net_Find(e.client_id))
                return true;                       // mirror gone

            // Arm from an item already in the NPC's inventory (snapshot- or fallback-
            // spawned). Succeeds once our weapon is the active item (or holstered).
            if (reconcile_active_weapon(e.client_id))
                return true;

            // Not armed yet — the desired weapon isn't in the inventory. Decide whether to
            // keep waiting for the ALIFE_NPC_INVENTORY snapshot or fallback-spawn it.
            // Key on the sync-uid (persists across death) — matches the inventory queue.
            const u32  uid             = uid_of_client(e.client_id);
            const bool snapshot_coming = mgr && mgr->npc_inventory_pending(uid);

            if (!e.spawned && !snapshot_coming)
            {
                // No snapshot will populate this weapon (runtime NPC) → spawn it now.
                // reconcile activates it on a later tick once it comes online.
                spawn_weapon_entity(e.client_id);
                e.spawned     = true;
                e.deadline_ms = Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS;
            }
            else if (Device.dwTimeGlobal > e.deadline_ms)
            {
                if (!e.spawned)
                {
                    // Snapshot was expected but never delivered the weapon → last-resort spawn.
                    spawn_weapon_entity(e.client_id);
                    e.spawned     = true;
                    e.deadline_ms = Device.dwTimeGlobal + ACTIVATE_TIMEOUT_MS;
                }
                else
                {
                    // Diagnose which leg of the arm chain failed: item never
                    // reached m_all (spawn/ownership leg) vs present but never
                    // became the active item (activation leg).
                    pcstr want = "?";
                    if (auto wit = m_weapons.find(e.client_id); wit != m_weapons.end())
                        want = wit->second.section.c_str();
                    int   in_inv   = -1;    // -1 = owner unresolved
                    u32   act_slot = 0;
                    pcstr act_sec  = "";
                    if (CInventoryOwner* io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(e.client_id)))
                    {
                        in_inv = 0;
                        for (CInventoryItem* item : io->inventory().m_all)
                            if (item && 0 == xr_strcmp(want, item->object().cNameSect().c_str()))
                            {
                                in_inv = 1;
                                break;
                            }
                        act_slot = io->inventory().GetActiveSlot();
                        if (CInventoryItem* act = io->inventory().ActiveItem())
                            act_sec = act->object().cNameSect().c_str();
                    }
                    Msg("![xrRazom][Client] mirror weapon arm timeout: client=%u uid=%u want=%s in_inv=%d act_slot=%u act=%s",
                        e.client_id, uid, want, in_inv, act_slot, act_sec);
                    return true;
                }
            }
            return false;                          // keep retrying
        });

    m_pending_slot_activations.erase(it, m_pending_slot_activations.end());
}

// ── WEAPON_CHANGE deferral (peer-side) ───────────────────────────────────────
// ALIFE_NPC_WEAPON_CHANGE is dispatched the instant it arrives, but the mirror it
// targets is only *queued* by ALIFE_ONLINE_BULK — the host↔client mapping isn't
// registered until drain_pending_mirror_spawns, and the CObject isn't online until
// the setup pass. On a level transition (peer mid-load) the change reliably beats
// both, so it must be held on host_id and replayed once the mirror is ready.

void MirrorRegistry::apply_weapon_change(u32 sync_uid, u8 slot, pcstr section)
{
    const u16  cid   = client_id_by_uid(sync_uid);
    const bool ready = (cid != u16(-1)) && g_pGameLevel
                       && Level().Objects.net_Find(cid) != nullptr;

    if (ready)
        ensure_weapon(cid, slot, section);
    else
        defer_weapon_change(sync_uid, slot, section);
}

void MirrorRegistry::defer_weapon_change(u32 sync_uid, u8 slot, pcstr section)
{
    // Collapse to latest-per-uid: a burst of changes while the mirror isn't ready
    // should converge on the host's final weapon, not replay churn.
    for (auto& e : m_pending_weapon_changes)
    {
        if (e.sync_uid == sync_uid)
        {
            e.slot        = slot;
            e.section     = section ? section : "";
            e.deadline_ms = Device.dwTimeGlobal + WEAPON_CHANGE_RETRY_TIMEOUT_MS;
            return;
        }
    }
    m_pending_weapon_changes.push_back({ sync_uid, slot, section ? section : "",
                                         Device.dwTimeGlobal + WEAPON_CHANGE_RETRY_TIMEOUT_MS });
}

void MirrorRegistry::drain_pending_weapon_changes()
{
    if (!g_pGameLevel || m_pending_weapon_changes.empty()) return;

    auto it = std::remove_if(m_pending_weapon_changes.begin(), m_pending_weapon_changes.end(),
        [this](PendingWeaponChange& e)
        {
            // Replay only once the mirror is mapped AND online, so ensure_weapon's
            // own net_Find succeeds (it can't re-enter this queue — apply paths only
            // defer, and ensure_weapon never touches m_pending_weapon_changes).
            const u16 cid = client_id_by_uid(e.sync_uid);
            if (cid != u16(-1) && Level().Objects.net_Find(cid))
            {
                ensure_weapon(cid, e.slot, e.section.c_str());
                return true;
            }
            if (Device.dwTimeGlobal > e.deadline_ms)
            {
                Msg("![xrRazom][Client] weapon-change retry timeout: uid=%u section=%s slot=%u — mirror never came online",
                    e.sync_uid, e.section.empty() ? "<empty>" : e.section.c_str(), e.slot);
                return true;
            }
            return false;
        });

    m_pending_weapon_changes.erase(it, m_pending_weapon_changes.end());
}
