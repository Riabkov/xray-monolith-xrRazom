#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "../sync/xrr_entity_release.h"
#include "../ai/xrr_ai_flags.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_movement_manager_smart_cover.h"
#include "stalker_animation_manager.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "CustomMonster.h"
#include "InventoryOwner.h"
#include "ai_object_location.h"
#include "Level.h"
#include "ai_monster_space.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "ai/monsters/control_animation_base.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/monsters/pseudodog/psy_dog.h"
#include "ai/crow/ai_crow.h"
#include "Missile.h"
#include "Explosive.h"
#include "entity_alive.h"
#include "xrServer_Objects_Abstract.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_mirror_map.h"
#include "../sync/xrr_physics_sync.h"
#include "../net/xrr_net_manager.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"
#include "../player/xrr_proxy_stalker.h"
#include "../player/xrr_peer_avatar.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include <algorithm>
#include <cstring>

// ── Pending mirror spawn / setup drain (peer-side) ───────────────────────────
// ALIFE_ONLINE_BULK and ALIFE_ENTITY_ONLINE handlers push entries through
// MirrorRegistry::enqueue_spawn so the per-tick drain can do CObject-online
// work (inventory cleanup, weapon attach, initial AI state) once
// Level().Objects.net_Find resolves.

void MirrorRegistry::note_pending_dead(u32 sync_uid)
{
    m_pending_dead.insert(sync_uid);
}

void MirrorRegistry::note_pending_released(u32 sync_uid)
{
    // Release supersedes a death note for the same uid (drop, don't corpse).
    m_pending_dead.erase(sync_uid);
    m_pending_released.insert(sync_uid);
}

void MirrorRegistry::mark_pending_setup_dead(u16 client_id)
{
    for (auto& s : m_pending_setups)
        if (s.client_id == client_id)
            s.alive = 0;
}

void MirrorRegistry::drop_pending_setup(u16 client_id)
{
    m_pending_setups.erase(
        std::remove_if(m_pending_setups.begin(), m_pending_setups.end(),
            [client_id](const PendingMirrorSetup& s) { return s.client_id == client_id; }),
        m_pending_setups.end());
}

void MirrorRegistry::drain_pending_mirror_spawns(u64 inbound_source_netid,
                                                  const PlayerDummyCallback& on_player_dummy)
{
    // No TTL sweep: the pending notes are keyed by the never-recycled sync-uid, so
    // a lingering note can't alias an unrelated future entity (the only reason the
    // old 5 s expiry existed). Notes are consumed on spawn-drain below and cleared
    // wholesale on level transition.
    if (!g_pGameLevel || m_pending_spawns.empty()) return;

    // Render-registration gate. A CObject brought online while the level is still
    // precaching (dwPrecacheFrame > 0) is never registered by the renderer — present
    // and flagged visible but never drawn. Hold the spawn drain until precache
    // completes, then online the mirrors at runtime where they register normally.
    // Keeping the entries queued meanwhile keeps has_pending_spawns() true, so the
    // level-transition load-screen hold (xrr_should_hold_load) stays up until the
    // mirrors are renderable. (Separately: a mirror that goes dormant out of the
    // peer's view is kept tracking the host by the apply-path XFORM push in
    // xrr_mirror_apply.cpp — UpdateCL alone never moves a dormant mirror.)
    if (Device.dwPrecacheFrame > 0) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    auto it = std::remove_if(m_pending_spawns.begin(), m_pending_spawns.end(),
        [this, a, inbound_source_netid, &on_player_dummy](PendingMirrorSpawn& entry)
        {
            // Already registered? Resolve via the never-recycled uid (the host id may
            // have been recycled). A repeat online edge for an existing mirror is a
            // no-op — the peer's own a-life cycles the mirror's CObject in/out by
            // distance while the CSE persists. The mirror is torn down by ENTITY_RELEASED
            // (true release) or ENTITY_OFFLINE (the host's a-life offlined it); the next
            // online edge then spawns it fresh rather than hitting this no-op.
            const u16 existing = (entry.sync_uid != 0)
                                 ? client_id_by_uid(entry.sync_uid)
                                 : client_id(entry.host_id);
            if (existing != u16(-1))
                return true;

            // Ordering guard: a death/release for this host id beat its spawn.
            // Release wins — drop the spawn entirely; otherwise a death note
            // makes it come up as a corpse instead of a live NPC running in place.
            // Player dummies (proxies) are exempt — their lifecycle is PLAYER_DIED
            // / proxy teardown, never NPC_DIED / a-life-offline release.
            if (entry.planner_state != 254)
            {
                if (m_pending_released.erase(entry.sync_uid))
                {
                    m_pending_dead.erase(entry.sync_uid);
                    // A queued mirror spawn dropped because a release for its uid
                    // arrived first — the host released the entity before its spawn
                    // drained. (uid-keyed, so no recycled-id false positive.)
                    Msg("[xrRazom][rel] DROP queued mirror spawn uid=%u sec=%s "
                        "(pending_released hit)", entry.sync_uid, entry.section.c_str());
                    return true;
                }
                if (m_pending_dead.erase(entry.sync_uid))
                {
                    // Queued spawn forced to corpse because NPC_DIED beat it.
                    Msg("[xrRazom][rel] queued mirror spawn uid=%u sec=%s forced to "
                        "corpse (pending_dead hit)", entry.sync_uid, entry.section.c_str());
                    entry.alive = 0;
                }
            }

            Fvector pos{ entry.x, entry.y, entry.z };
            CSE_Abstract* se = a->spawn_item(entry.section.c_str(), pos, entry.lvid, entry.gvid, u16(-1), true);
            if (!se)
            {
                Msg("![xrRazom][Client] MirrorSpawn failed: host=%u sec=%s", entry.host_id, entry.section.c_str());
                return true;
            }

            // Mirror/proxy entities are re-synced from the host on every level —
            // they must never persist into the peer's autosave. Clearing flCanSave
            // on the (parentless) mirror excludes it AND its child subtree (mirror
            // weapons, torch) from serialization (alife_object_registry only saves
            // savable top-level objects and recurses their children), so a
            // cross-level autosave reload resurrects NO stale mirrors. Set here —
            // after spawn_item/register_object, not via CALifeSimulatorBase::create
            // — so it touches only the save path, never runtime alife control.
            // (Replaced the old deferred stale-mirror collect/release machinery;
            // host proxies use the same flag in xrr_peer_proxy::spawn_peer_proxy.)
            if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
                ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

            // Set visual if provided
            if (!entry.visual.empty())
            {
                if (auto* visual = smart_cast<CSE_Visual*>(se))
                    visual->set_visual(entry.visual.c_str());
            }

            // Set character name if provided. Both fields must be written:
            // CInventoryOwner::load (called during net_Spawn) reassigns
            // m_game_name = TranslateName(m_character_name_str.c_str()), which
            // clobbers a m_character_name-only assignment with TranslateName("").
            // Match spawn_peer_proxy's pattern: raw key in *_str, translated in
            // the display field.
            if (!entry.char_name.empty())
            {
                if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                {
                    trader->m_character_name_str = entry.char_name;
                    trader->m_character_name     = TranslateName(entry.char_name.c_str());
                }
            }

            u16 cid = static_cast<u16>(se->ID);

            // planner_state == 254 marks this as a player dummy (other peer's
            // actor representation). Use the per-entry owner_netid — it carries
            // the netid of the player this proxy belongs to. inbound_source_netid
            // (bulk sender) is the host for every entry, so using it here would
            // clobber m_netid_to_* maps in 3+ player sessions.
            if (entry.planner_state == 254)
            {
                const u64 owner = entry.owner_netid != 0 ? entry.owner_netid : inbound_source_netid;
                on_player_dummy(owner, entry.host_id, cid);
                Msg("[xrRazom][Client] PlayerDummySpawn: owner_netid=%llu host=%u → client=%u sec=%s",
                    owner, entry.host_id, cid, entry.section.c_str());
            }
            else
            {
                add(entry.sync_uid, entry.host_id, cid);
            }

            // Bring the mirror online now: spawn_item only *registers* the entity
            // (offline), so force it online so it's immediately visible and the setup
            // pass can resolve net_Find. Done after the host↔client mapping is
            // registered so the engine recognises it as a mirror (xrr_is_mirror_npc)
            // from its very first net_Spawn.
            //
            // Pinning (peer-autonomous model): PLAYER DUMMIES (proxies) stay pinned —
            // their lifecycle is proxy teardown, never the local actor's distance, so
            // the peer's switch manager must never offline them. NPC MIRRORS are left
            // UNPINNED so the peer's own a-life manages their online/offline by distance
            // (Stage E exempts mirrors from the native-creature online block, so they
            // online/offline freely; the host hooks inside remove_online/add_online are
            // host-gated → no-op on the peer → no loop, no re-broadcast). A mirror the
            // peer walks away from is engine-offlined (CObject gone, CSE kept) and
            // re-onlined for free on return; the CSE is removed only by ENTITY_RELEASED.
            // The old resurrect-on-return bug (a host NPC_DIED hitting a null net_Find
            // while the mirror was offline → comes back alive) is closed in the NPC_DIED
            // handler, which marks the offline CSE's health to 0 so it onlines dead.
            if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
            {
                a->switch_online(dyn);
                if (entry.planner_state == 254)
                {
                    dyn->can_switch_offline(false);
                    dyn->can_switch_online(false);
                }
            }

            // Push setup entry for deferred CObject work
            PendingMirrorSetup setup;
            setup.client_id     = cid;
            setup.weap_slot     = entry.weap_slot;
            setup.weap_sec      = entry.weap_sec;
            setup.visual        = entry.visual;
            setup.body_state    = entry.body_state;
            setup.mental_state  = entry.mental_state;
            setup.movement_type = entry.movement_type;
            setup.flags         = entry.flags;
            setup.planner_state = entry.planner_state;
            setup.invulnerable  = entry.invulnerable;
            setup.alive         = entry.alive;
            setup.deadline_ms   = Device.dwTimeGlobal + 3000u;
            if (entry.planner_state == 254)
                setup.netid = entry.owner_netid != 0 ? entry.owner_netid : inbound_source_netid;
            m_pending_setups.push_back(std::move(setup));

            Msg("[xrRazom][Client] MirrorSpawn: host=%u → client=%u sec=%s",
                entry.host_id, cid, entry.section.c_str());
            return true;
        });

    m_pending_spawns.erase(it, m_pending_spawns.end());
}

void MirrorRegistry::drain_pending_mirror_setups()
{
    if (!g_pGameLevel || m_pending_setups.empty()) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    auto it = std::remove_if(m_pending_setups.begin(), m_pending_setups.end(),
        [this, a](PendingMirrorSetup& entry)
        {
            CObject* obj = Level().Objects.net_Find(entry.client_id);
            if (!obj)
            {
                if (Device.dwTimeGlobal > entry.deadline_ms)
                {
                    Msg("![xrRazom][Client] MirrorSetup timeout: client=%u", entry.client_id);
                    return true;
                }
                return false;  // keep waiting
            }

            // Crows: no inventory, weapons, AI state, or invulnerability.
            // Only handle corpse-on-join, then skip all NPC setup.
            if (smart_cast<CAI_Crow*>(obj))
            {
                if (entry.alive == 0)
                {
                    if (CEntity* ent = smart_cast<CEntity*>(obj))
                    {
                        if (ent->g_Alive())
                        {
                            const u32 hid = host_id(entry.client_id);
                            if (hid != 0) move_to_dead(hid);
                            ent->Die(ent);
                            Msg("[xrRazom][Client] MirrorSetup crow corpse: client=%u host=%u",
                                entry.client_id, hid);
                        }
                    }
                }
                Msg("[xrRazom][Client] MirrorSetup crow done: client=%u", entry.client_id);
                return true;
            }

            // Player dummies only: discard a weapon spawned by an early PLAYER_EQUIPPED so
            // the authoritative equip below re-applies cleanly (proxies get their weapon
            // from PLAYER_EQUIPPED, not from an inventory snapshot). NPC mirrors get their
            // weapon from the ALIFE_NPC_INVENTORY snapshot and equip it via
            // reconcile_active_weapon — never destroy it here. The old unconditional
            // release + "clear every non-outfit/helmet item" loop fought the snapshot and
            // left NPCs permanently weaponless when it ran after the inventory arrived.
            if (entry.planner_state == 254)
                release_weapon(entry.client_id);

            // Torch: same early-PLAYER_EQUIPPED reasoning. Player dummies (254) get torch
            // from PLAYER_EQUIPPED only — releasing would destroy what send_full created.
            if (entry.planner_state != 254)
                release_torch(entry.client_id);

            // No inventory cleanup: mirrors spawn empty (0093b546 suppresses default
            // supplies + the random loadout), so the only items present are the snapshot's.
            // Stripping them here is exactly what produced the weaponless-mirror bug.

            // Equip the host's drawn weapon. ensure_weapon now ACTIVATES the matching item
            // already in the inventory (the snapshot's), and only fallback-spawns for
            // runtime NPCs that get no snapshot — it no longer re-spawns/destroys per setup.
            if (!entry.weap_sec.empty() && entry.weap_slot > 0)
                ensure_weapon(entry.client_id, entry.weap_slot, entry.weap_sec.c_str());

            // Apply initial AI state for stalkers
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
            if (st)
            {
                using namespace MonsterSpace;

                // Decode body state from flags
                EBodyState body = (entry.flags & FLAG_CROUCH) ? eBodyStateCrouch : eBodyStateStand;

                // entry.movement_type is the raw EMovementType enum value the host
                // wrote in derive_stalker_initial_state (xrr_peer_proxy.cpp):
                // Walk=0, Run=1, Stand=2 — NOT a vtier; do not remap.
                EMovementType mtype = static_cast<EMovementType>(entry.movement_type);
                if (mtype != eMovementTypeWalk && mtype != eMovementTypeRun
                    && mtype != eMovementTypeStand)
                    mtype = eMovementTypeStand;

                // Decode mental state from flags bits
                u8 mental_bits = entry.flags & (FLAG_MENTAL_LO | FLAG_MENTAL_HI);
                EMentalState mental;
                if (mental_bits == FLAG_MENTAL_LO)
                    mental = eMentalStateDanger;
                else if (mental_bits == FLAG_MENTAL_HI)
                    mental = eMentalStatePanic;
                else
                    mental = eMentalStateFree;

                // Apply initial body/movement/mental state. Body and mental
                // are deduped via caches on MirrorRegistry so the runtime
                // AI_FLAGS path (apply_stalker_flags) doesn't re-issue them.
                // movement_type is set once here for the initial pose; the
                // receiver-side speed-derive in CAI_Stalker::UpdateCL takes
                // over from the next frame onward, classifying tier from the
                // NET-deque velocity window.
                st->movement().set_body_state(body);
                m_last_body_state[entry.client_id] = static_cast<u8>(body);
                st->movement().set_movement_type(mtype);

                // Apply mental state — guard Free+Crouch (invalid combination)
                if (!(mental == eMentalStateFree && body == eBodyStateCrouch))
                {
                    st->movement().set_mental_state(mental);
                    m_last_mental_state[entry.client_id] = static_cast<u8>(mental);
                }

                // Apply planner state for Layer 2 animations.
                // 254 is the player-dummy sentinel; skip it (not a valid anim state).
                if (entry.planner_state != u8(-1) && entry.planner_state != 254)
                    st->animation().set_mirror_planner_state(static_cast<u32>(entry.planner_state));

                // Player dummies are driven by PLAYER_STATE health from the sender;
                // they must never take local damage (their health is authoritative
                // elsewhere — local damage would create a second, unsynced pool and
                // let the proxy die independently of the real peer). Set early so the
                // proxy is shielded before the first PLAYER_STATE arrives; the
                // PLAYER_STATE handler re-asserts it idempotently. PvP runs through
                // the Hit() relay, not by making this avatar locally killable.
                // set_invulnerable_direct, not invulnerable(true): the regular setter
                // now blocks ALL local writes on mirrors/dummies (host-authoritative
                // flag — see CCustomMonster::invulnerable). Only the direct path may set it.
                if (entry.planner_state == 254)
                    st->set_invulnerable_direct(true);

                // Apply invulnerability for regular NPC mirrors (quest NPCs, etc.).
                // Player dummies already handled above; this path covers planner != 254.
                if (entry.planner_state != 254 && entry.invulnerable)
                    st->set_invulnerable_direct(true);
            }

            // Initial state for mirror monsters: set idle override so the
            // local AI doesn't drive animations before the first state-bulk
            // packet arrives with the correct velocity tier and flags.
            if (auto* bm = smart_cast<CBaseMonster*>(obj))
            {
                bm->xrr_mirror_anim = true;
                bm->anim().set_override_animation(eAnimStandIdle);

                u8 vis_bits = entry.flags & (FLAG_MONSTER_VIS_PARTIAL | FLAG_MONSTER_VIS_NONE);
                if (vis_bits)
                {
                    if (auto* bs = smart_cast<CAI_Bloodsucker*>(bm))
                    {
                        if (vis_bits & FLAG_MONSTER_VIS_NONE)
                            bs->force_visibility_state(CAI_Bloodsucker::no_visibility);
                        else if (vis_bits & FLAG_MONSTER_VIS_PARTIAL)
                            bs->force_visibility_state(CAI_Bloodsucker::partial_visibility);
                    }
                }

                if (smart_cast<CPsyDogPhantom*>(bm))
                {
                    obj->setVisible(TRUE);
                    obj->setEnabled(TRUE);
                    obj->spatial_move();
                }
            }

            // Corpse-on-join: host included this NPC in the bulk with alive=0
            // (already dead at the moment the peer connected). The runtime
            // NPC_DIED RPC won't fire — the engine Die() already happened on
            // the host before the peer connected — so we ragdoll the mirror
            // here. Skip player dummies (they use PLAYER_DIED, not the alive
            // byte) and only act when the mirror actually came online alive.
            if (entry.alive == 0 && entry.planner_state != 254)
            {
                if (CEntityAlive* ea = smart_cast<CEntityAlive*>(obj))
                {
                    if (ea->g_Alive())
                    {
                        // Move to dead-mirror table BEFORE Die so the death
                        // callback path (xrr_on_entity_die peer path →
                        // rpc_peer_npc_killed) doesn't echo back. The dead table
                        // preserves the ID mapping for corpse container sync.
                        const u32 hid = host_id(entry.client_id);
                        if (hid != 0) move_to_dead(hid);
                        ea->Die(ea);
                        Msg("[xrRazom][Client] MirrorSetup corpse: client=%u host=%u",
                            entry.client_id, hid);
                    }
                }
            }

            // Apply deferred PLAYER_EQUIPPED state for player dummies — torch,
            // detector, addon/fire-mode/GL that arrived before CObject was ready.
            if (entry.planner_state == 254 && entry.netid != 0)
            {
                if (const DeferredPlayerEquipped* d = take_deferred_equipped(entry.netid))
                {
                    ensure_torch(entry.client_id, d->torch_sec.c_str(),
                                 d->torch_on != 0);
                    ensure_detector(entry.client_id, d->detector_sec.c_str());

                    // Avatar PDA pose flag (live channel sets it in
                    // apply_equipped; the deferred path must too, or a player
                    // browsing the PDA at join shows the relaxed stance).
                    if (CXrrPeerAvatar* av = smart_cast<CXrrPeerAvatar*>(obj))
                        av->note_detector_section(d->detector_sec.c_str());
                    ensure_weapon(entry.client_id, entry.weap_slot, entry.weap_sec.c_str(),
                                  d->addon_state);

                    // CInventoryOwner, not CProxyStalker: the actor-class peer
                    // avatar takes the same deferred fire/GL mode. GL mode is
                    // what makes the ACTOR_SHOTS replay's Action(kWPN_FIRE)
                    // resolve to LaunchGrenade (PerformSwitchGL also attaches
                    // the underbarrel rocket).
                    if (CInventoryOwner* io = smart_cast<CInventoryOwner*>(obj))
                    {
                        if (CWeaponMagazined* w = smart_cast<CWeaponMagazined*>(io->inventory().ActiveItem()))
                        {
                            w->SetFireMode(static_cast<int>(d->fire_mode));
                            if (CWeaponMagazinedWGrenade* glw = smart_cast<CWeaponMagazinedWGrenade*>(w))
                                glw->SetGrenadeLauncherMode(d->gl_mode != 0);
                        }
                    }
                    m_deferred_equipped.erase(entry.netid);
                }
            }

            // Replay any host-pushed mirror→actor relation (RELATION_SYNC personal
            // goodwill) that arrived before this mirror was online — fixes the crosshair
            // staying neutral over NPCs the peer had provoked before a rejoin/transition.
            // No-op for proxies/monsters (the host only caches stalker NPC goodwill).
            apply_actor_goodwill(entry.client_id);

            Msg("[xrRazom][Client] MirrorSetup done: client=%u", entry.client_id);
            return true;
        });

    m_pending_setups.erase(it, m_pending_setups.end());
}

// ── Deferred PLAYER_EQUIPPED for player dummies ─────────────────────────────
// Keyed by sender netid: the player_dummy mapping (netid→client_id) may not
// exist yet when PLAYER_EQUIPPED is dispatched (same tick as ALIFE_ONLINE_BULK).

void MirrorRegistry::defer_player_equipped(u64 sender_netid, pcstr torch_sec, u8 torch_on,
                                           pcstr detector, u8 addon_state, u8 fire_mode, u8 gl_mode)
{
    DeferredPlayerEquipped d;
    d.torch_sec    = torch_sec ? torch_sec : "";
    d.torch_on     = torch_on;
    d.detector_sec = detector ? detector : "";
    d.addon_state  = addon_state;
    d.fire_mode    = fire_mode;
    d.gl_mode      = gl_mode;
    m_deferred_equipped[sender_netid] = std::move(d);
    Msg("[xrRazom][Client] defer_player_equipped: netid=%llu torch=%s(%u)",
        sender_netid, torch_sec ? torch_sec : "", (unsigned)torch_on);
}

const DeferredPlayerEquipped* MirrorRegistry::take_deferred_equipped(u64 netid)
{
    auto it = m_deferred_equipped.find(netid);
    if (it == m_deferred_equipped.end()) return nullptr;
    return &it->second;
}

// ── Peer grenade throw handling ───────────────────────────────────────────────
// Host sends GRENADE_THROW with target position. Peer reconstructs trajectory
// from mirror stalker's position, spawns grenade, activates physics shell.

void MirrorRegistry::drain_pending_grenades()
{
    if (!g_pGameLevel || m_pending_grenades.empty()) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    auto it = std::remove_if(m_pending_grenades.begin(), m_pending_grenades.end(),
        [this, a](PendingPeerGrenade& e)
        {
            // Phase 1: spawn the grenade entity
            if (e.entity_id == 0)
            {
                CSE_Abstract* se = a->spawn_item(e.section.c_str(), e.pos, e.lvid, e.gvid, u16(-1), true);
                if (!se)
                {
                    Msg("![xrRazom] PeerGrenade spawn failed: sec=%s", e.section.c_str());
                    return true;
                }
                e.entity_id = se->ID;
                e.deadline_ms = Device.dwTimeGlobal + 500u;
                // PLAYER_GRENADE_THROW relay handles peer sync — suppress
                // the automatic WORLD_ITEM_SPAWN that fires when the
                // grenade comes online, otherwise peers get a lootable duplicate.
                xrr_suppress_world_item(se->ID);
                return false;  // keep waiting for CObject
            }

            // Phase 2: activate physics shell once CObject is available
            CObject* obj = Level().Objects.net_Find(e.entity_id);
            if (!obj)
            {
                if (Device.dwTimeGlobal > e.deadline_ms)
                {
                    Msg("![xrRazom] PeerGrenade timeout: entity=%u sec=%s", e.entity_id, e.section.c_str());
                    return true;
                }
                return false;  // keep waiting
            }

            CMissile* missile = smart_cast<CMissile*>(obj);
            if (missile)
            {
                missile->peer_activate_throw(e.pos, e.vel);
                // Attribute the explosion to the mirror stalker so
                // CExplosive::Explode's xrr_is_mirror_npc(Initiator()) gate
                // suppresses frag bullets + blast-wave hits. Without an
                // initiator, Initiator() falls back to the grenade's own ID
                // and the gate misses.
                if (CExplosive* explosive = smart_cast<CExplosive*>(obj))
                    explosive->SetInitiator(e.initiator_id);

                XrrNetManager* mgr = XrrNetManager::get();

                if (e.host_grenade_id != 0 && mgr && !mgr->is_host())
                {
                    // Peer path: register host_id ↔ peer_local_id so host-
                    // authoritative messages (PHYS_STATE_BULK, TELE_GRAB)
                    // resolve to this entity; then seed push_kinematic_snapshot
                    // with the just-activated throw state so the body Disable()s
                    // immediately and the first inbound PHYS_STATE_BULK becomes
                    // the second snapshot — interpolation begins one host tick
                    // later instead of letting local ODE drift independently.
                    xrr_mirror_map_record(e.host_grenade_id, e.entity_id);

                    CPhysicsShellHolder* psh =
                        smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
                    if (psh && psh->PPhysicsShell() && psh->PPhysicsShell()->isActive())
                    {
                        if (CPHSynchronize* sync = psh->PHGetSyncItem(0))
                        {
                            SPHNetState st;
                            sync->get_State(st);
                            mgr->phys_broadcast().push_kinematic_snapshot(
                                e.entity_id, st.position, st.quaternion,
                                psh->PPhysicsShell());
                        }
                    }
                }
                else if (mgr && mgr->is_host())
                {
                    // Host path: this entry is the host's mirror of a peer-thrown
                    // grenade.  CObject just came online; mark it interesting now
                    // so PHYS_STATE_BULK starts the next tick.  Doing it in the
                    // handler (before drain Phase 2) would mark before CObject
                    // exists and on_host_tick would immediately erase the entry.
                    mgr->phys_broadcast().mark_interesting(e.entity_id);
                }
            }
            return true;  // done
        });

    m_pending_grenades.erase(it, m_pending_grenades.end());
}
