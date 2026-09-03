#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "../sync/xrr_entity_release.h"
#include "character_community.h"       // live-community seed on mirror CSE
#include "../ai/xrr_ai_flags.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_movement_manager_smart_cover.h"
#include "stalker_animation_manager.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "game_graph.h"                // re-online gvid level check
#include "level_graph.h"               // ... against the level actually loaded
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
#include "../sync/xrr_mirror_map.h"
#include "../core/xrr_perf_stats.h"
#include "../sync/xrr_physics_sync.h"
#include "../sync/xrr_disguise_sync.h"  // xrr_apply_disguise_community
#include "../net/xrr_net_manager.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"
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

// A death/release that beat its mirror's queued spawn acts on the QUEUE, not on
// a note the drain has to match later — see the header for why that is what
// replaces the never-recycled key. Player dummies are skipped: their lifecycle
// is PLAYER_DIED / proxy teardown, never NPC_DIED / a-life release.
void MirrorRegistry::queued_spawn_died(u32 host_id)
{
    for (auto& e : m_pending_spawns)
        if (e.host_id == host_id && e.planner_state != 254)
        {
            e.alive = 0;
            Msg("[xrRazom][rel] queued mirror spawn host=%u sec=%s forced to corpse "
                "(NPC_DIED beat the drain)", host_id, e.section.c_str());
        }
}

// drop_avatars: a true release takes a still-queued avatar with it; the offline
// edge must not, because the host keeps the entity.
void MirrorRegistry::queued_spawn_released(u32 host_id, bool drop_avatars)
{
    const auto doomed = [host_id, drop_avatars](const PendingMirrorSpawn& e)
    { return e.host_id == host_id && (drop_avatars || e.planner_state != 254); };

    for (const auto& e : m_pending_spawns)
        if (doomed(e))
            Msg("[xrRazom][rel] DROP queued mirror spawn host=%u sec=%s "
                "(release beat the drain)", host_id, e.section.c_str());

    m_pending_spawns.erase(
        std::remove_if(m_pending_spawns.begin(), m_pending_spawns.end(), doomed),
        m_pending_spawns.end());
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
            [this, client_id](const PendingMirrorSetup& s)
            {
                if (s.client_id != client_id) return false;
                // An avatar deferral is bound to the setup that would consume
                // it — stranding it would make a later setup for the same
                // netid apply this stale snapshot over its fresh entry.
                if (s.planner_state == 254 && s.netid != 0)
                    m_deferred_equipped.erase(s.netid);
                return true;
            }),
        m_pending_setups.end());
}

void MirrorRegistry::drain_pending_mirror_spawns(u64 inbound_source_netid,
                                                  const PlayerDummyCallback& on_player_dummy)
{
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
            // Already registered: the CSE outlives both the peer's own distance
            // cycling and the host's ENTITY_OFFLINE, so re-online in place — only
            // ENTITY_RELEASED tears a mirror down. Dummies stay a no-op: they are
            // pinned at spawn, and re-onlining would clear a pin they own. Corpses
            // too, symmetrically with the offline edge: a body's loadout belongs to
            // the kind=Corpse reconcile, and a setup push would re-mint into it.
            if (entry.host_id <= 0xFFFFu && is_mirror_or_corpse(u16(entry.host_id)))
            {
                if (entry.planner_state != 254 && is_mirror(u16(entry.host_id)))
                    reonline_mirror(entry, a, inbound_source_netid);
                return true;
            }

            // Wave 5 stages 2 + 3: every mirror takes the host's id, so one
            // creature reads as the same number on every machine. Avatars joined
            // in stage 3, once the host's own actor stopped riding the wire as
            // the relative id 0 (see XrrNetManager::host_actor_wire_id).
            //
            // Probing first is mandatory, not defensive: PerformIDgen on a taken
            // id is an R_ASSERT CTD, not a failure code. xrr_adopt_host_id owns
            // that probe (and the fallback tally and the divergence alarm), so
            // creatures share one authority with items rather than growing a
            // second. On refusal this is today's path exactly — a pool-drawn id —
            // plus a loud line naming the occupant.
            const u16 adopt = xrr_adopt_host_id(entry.host_id, entry.section.c_str());

            Fvector pos{ entry.x, entry.y, entry.z };
            CSE_Abstract* se = a->spawn_item(entry.section.c_str(), pos, entry.lvid, entry.gvid, u16(-1), true, adopt);
            if (!se)
            {
                Msg("![xrRazom][Client] MirrorSpawn failed: host=%u sec=%s", entry.host_id, entry.section.c_str());
                return true;
            }

            // Facing: spawn_item leaves the CSE angle zeroed, so every mirror came
            // up facing the world default until the first AI bulk — and a mirror
            // whose UpdateCL never runs (dormant / post-transition scheduled-but-
            // not-processed limbo) kept that wrong heading indefinitely. entry.yaw
            // is rotateY-convention body yaw; the engine stores the NEGATED value:
            // o_Angle.y feeds the spawn XFORM via setXYZ (heading = -rotateY yaw)
            // and o_torso.yaw seeds m_body + the NET deque, which
            // CCustomMonster::net_Spawn negates back (o_model = -o_torso.yaw).
            se->o_Angle.y = -entry.yaw;
            if (auto* cr = smart_cast<CSE_ALifeCreatureAbstract*>(se))
                cr->o_torso.yaw = -entry.yaw;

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

            // Seed the host's LIVE community when provided (stalker NPC entries):
            // the mirror otherwise gets the section-profile community, which goes
            // stale the moment the host changes an NPC's faction (agent-rescue
            // join — the spy stayed enemy-tinted on peers). Same pre-net_Spawn CSE
            // seeding as xrr_seed_cse_community, with the NPC's bare community;
            // CharacterInfo().Init only falls back to the profile when the index
            // is unset. Player-dummy entries arrive with "" — DISGUISE_MIRROR
            // owns their community.
            if (!entry.community.empty())
            {
                CHARACTER_COMMUNITY community;
                community.set(entry.community.c_str());
                if (community.index() >= 0)
                {
                    if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                        trader->m_community_index = community.index();
                    if (auto* creature = smart_cast<CSE_ALifeCreatureAbstract*>(se))
                        creature->s_team = community.team();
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
                add(cid);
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

            push_mirror_setup(entry, cid, inbound_source_netid);

            Msg("[xrRazom][Client] MirrorSpawn: host=%u → client=%u sec=%s",
                entry.host_id, cid, entry.section.c_str());
            return true;
        });

    m_pending_spawns.erase(it, m_pending_spawns.end());
}

void MirrorRegistry::push_mirror_setup(const PendingMirrorSpawn& entry, u16 cid, u64 inbound_netid)
{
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
    if (entry.planner_state == 254)
        setup.netid = entry.owner_netid != 0 ? entry.owner_netid : inbound_netid;

    // One entry per client, newest wins: a re-announce while the CObject is
    // still materialising must not stack a second setup, and a stale one must
    // not replay pre-offline state over a fresh re-online.
    for (auto& s : m_pending_setups)
        if (s.client_id == cid)
        {
            s = std::move(setup);
            return;
        }
    m_pending_setups.push_back(std::move(setup));
}

void MirrorRegistry::reonline_mirror(const PendingMirrorSpawn& entry, CALifeSimulator* a,
                                     u64 inbound_netid)
{
    const u16 cid = u16(entry.host_id);
    auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(
        static_cast<const CALifeSimulator*>(a)->objects().object(cid, true));
    if (!dyn) return;

    dyn->can_switch_online(true);   // cleared on the host's offline edge

    if (dyn->m_bOnline)
        return;   // already live — the host merely re-announced it

    // The switch manager's own precondition (synchronize_location, add_online) is
    // that the entity sits on the level being played, so the wire location is
    // measured against THIS level, not against the stale vertex we still hold.
    const CGameGraph& gg = ai().game_graph();
    if (!gg.valid_vertex_id(entry.gvid)
        || gg.vertex(entry.gvid)->level_id() != ai().level_graph().level_id())
    {
        // Onlining it anyway would file a foreign level's graph/level vertex into
        // this level's registries — stay offline and wait for a usable online edge.
        dyn->can_switch_online(false);
        Msg("![xrRazom][Client] MirrorReOnline: host=%u gvid=%u not on this level — left offline",
            entry.host_id, entry.gvid);
        return;
    }

    // teleport_object owns the move: add_offline files the object into the graph
    // registry under m_tGraphID, so a bare field write leaves it in the old bucket.
    // It overwrites o_Position/m_tNodeID, hence the wire values go through it.
    Fvector pos{ entry.x, entry.y, entry.z };
    a->teleport_object(cid, entry.gvid, entry.lvid, pos);

    a->switch_online(dyn);
    ++xrr_stats().mir_reon;

    push_mirror_setup(entry, cid, inbound_netid);

    Msg("[xrRazom][Client] MirrorReOnline: host=%u sec=%s", entry.host_id, entry.section.c_str());
}

void MirrorRegistry::drain_pending_mirror_setups()
{
    if (!g_pGameLevel || m_pending_setups.empty()) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    auto it = std::remove_if(m_pending_setups.begin(), m_pending_setups.end(),
        [this, a](PendingMirrorSetup& entry)
        {
            // No timeout: the state is sent once and unrecoverable, so the entry
            // waits until net_Find resolves or an invalidation edge drops it.
            CObject* obj = Level().Objects.net_Find(entry.client_id);
            if (!obj)
                return false;  // keep waiting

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
                            // No-op if it is not a live mirror — the guard that
                            // used to sit here is inside move_to_dead.
                            move_to_dead(entry.client_id);
                            ent->Die(ent);
                            Msg("[xrRazom][Client] MirrorSetup crow corpse: id=%u",
                                entry.client_id);
                        }
                    }
                }
                Msg("[xrRazom][Client] MirrorSetup crow done: client=%u", entry.client_id);
                return true;
            }

            // Player dummies only: discard a weapon spawned by an early PLAYER_EQUIPPED so
            // the authoritative equip below re-applies cleanly (proxies get their weapon
            // from PLAYER_EQUIPPED, not from an inventory snapshot). NPC mirrors get their
            // weapon from the NPC-inventory snapshot and equip it via
            // reconcile_active_weapon — never destroy it here. The old unconditional
            // release + "clear every non-outfit/helmet item" loop fought the snapshot and
            // left NPCs permanently weaponless when it ran after the inventory arrived.
            if (entry.planner_state == 254)
                release_weapon(entry.client_id);

            // A PLAYER_EQUIPPED that arrived before this dummy came online is
            // fresher than the spawn entry — when one is queued, it supplies the
            // weapon (and everything else) below instead of entry.weap_sec.
            const DeferredPlayerEquipped* deferred =
                (entry.planner_state == 254 && entry.netid != 0)
                    ? take_deferred_equipped(entry.netid) : nullptr;

            // Torch: same early-PLAYER_EQUIPPED reasoning. Player dummies (254) get torch
            // from PLAYER_EQUIPPED only — releasing would destroy what send_full created.
            if (entry.planner_state != 254)
                release_torch(entry.client_id);

            // No inventory cleanup: mirrors spawn empty (0093b546 suppresses default
            // supplies + the random loadout), so the only items present are the snapshot's.
            // Stripping them here is exactly what produced the weaponless-mirror bug.

            // Equip the host's drawn weapon: ensure_weapon ACTIVATES the matching
            // item already in the inventory, and never spawns one for an NPC mirror.
            if (!entry.weap_sec.empty() && entry.weap_slot > 0 && !deferred)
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
                        // Move to the corpse set BEFORE Die so the death
                        // callback path (xrr_on_entity_die peer path →
                        // rpc_peer_npc_killed) doesn't echo back. The id stays
                        // registered for corpse container sync.
                        move_to_dead(entry.client_id);
                        ea->Die(ea);
                        Msg("[xrRazom][Client] MirrorSetup corpse: id=%u",
                            entry.client_id);
                    }
                }
            }

            // Apply deferred PLAYER_EQUIPPED for player dummies through the SAME
            // apply_equipped the live handler calls — visual swap, weapon channel,
            // detector/PDA pose, torch, fire/GL mode. The old piecemeal replay here
            // dropped the visual (and used the stale spawn-entry weapon), so an
            // equip that landed in the spawn window left the avatar unarmored
            // until the sender's next equip change.
            if (deferred)
            {
                if (CXrrPeerAvatar* av = smart_cast<CXrrPeerAvatar*>(obj))
                    av->apply_equipped(deferred->visual.c_str(),
                                       deferred->weapon_sec.c_str(),
                                       deferred->active_slot,
                                       deferred->addon_state,
                                       deferred->fire_mode,
                                       deferred->gl_mode,
                                       deferred->detector_sec.c_str(),
                                       deferred->torch_sec.c_str(),
                                       deferred->torch_on,
                                       deferred->weapon_item_id);
                else
                    Msg("![xrRazom][Client] deferred PLAYER_EQUIPPED: client=%u is not an avatar — dropped",
                        entry.client_id);
                m_deferred_equipped.erase(entry.netid);
            }

            // Community: the avatar spawns from the faction-neutral xrr_avatar section
            // (actor_stalker → reads as Loner on any target UI), and the DISGUISE_MIRROR
            // carrying the real community usually lands BEFORE this entity exists (the
            // join seed is even sent ahead of the bulk flush), so that handler's entity
            // apply misses and only the netid-keyed registry copy (the party-HUD source)
            // is set. Apply the retained community here, where net_Find has resolved.
            if (entry.planner_state == 254 && entry.netid != 0)
            {
                if (XrrNetManager* mgr = XrrNetManager::get())
                {
                    const xr_string comm = mgr->player_dummy_community(entry.netid);
                    if (!comm.empty())
                        xrr_apply_disguise_community(entry.client_id, comm.c_str());
                }
            }

            // Replay any host-pushed mirror→actor relation (RELATION_SYNC personal
            // goodwill) that arrived before this mirror was online — fixes the crosshair
            // staying neutral over NPCs the peer had provoked before a rejoin/transition.
            // No-op for proxies/monsters (the host only caches stalker NPC goodwill).
            apply_actor_goodwill(entry.client_id);

            return true;
        });

    m_pending_setups.erase(it, m_pending_setups.end());
}

// ── Deferred PLAYER_EQUIPPED for player dummies ─────────────────────────────
// Keyed by sender netid: the player_dummy mapping (netid→client_id) may not
// exist yet when PLAYER_EQUIPPED is dispatched (same tick as ALIFE_ONLINE_BULK).

void MirrorRegistry::defer_player_equipped(u64 sender_netid, pcstr visual, pcstr weapon_sec,
                                           u8 active_slot, pcstr torch_sec, u8 torch_on,
                                           pcstr detector, u8 addon_state, u8 fire_mode, u8 gl_mode,
                                           u16 weapon_item_id)
{
    DeferredPlayerEquipped d;
    d.visual       = visual ? visual : "";
    d.weapon_sec   = weapon_sec ? weapon_sec : "";
    d.active_slot  = active_slot;
    d.torch_sec    = torch_sec ? torch_sec : "";
    d.torch_on     = torch_on;
    d.detector_sec = detector ? detector : "";
    d.addon_state  = addon_state;
    d.fire_mode    = fire_mode;
    d.gl_mode      = gl_mode;
    d.weapon_item_id = weapon_item_id;
    m_deferred_equipped[sender_netid] = std::move(d);
    Msg("[xrRazom][Client] defer_player_equipped: netid=%llu visual=%s weapon=%s torch=%s(%u)",
        sender_netid, visual ? visual : "", weapon_sec ? weapon_sec : "",
        torch_sec ? torch_sec : "", (unsigned)torch_on);
}

const DeferredPlayerEquipped* MirrorRegistry::take_deferred_equipped(u64 netid)
{
    auto it = m_deferred_equipped.find(netid);
    if (it == m_deferred_equipped.end()) return nullptr;
    return &it->second;
}

// ── Peer grenade throw handling ───────────────────────────────────────────────

void MirrorRegistry::drain_pending_grenades()
{
    if (!g_pGameLevel || m_pending_grenades.empty()) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    auto it = std::remove_if(m_pending_grenades.begin(), m_pending_grenades.end(),
        [this, a](PendingPeerGrenade& e)
        {
            // Phase 1 (peers only — the host handler pre-fills entity_id):
            // spawn at the host's id. Adoption is the whole identity here, since
            // PHYS_STATE_BULK, TELE_GRAB and pickup all resolve by that number;
            // a refusal means the id is taken locally, a lease divergence.
            //
            // What that costs depends on what was thrown. A bolt outlives its
            // throw as a lootable world item, so an identity-less copy is a bolt
            // nobody can name — skip it. A grenade detonates on its own fuse and
            // its damage is host-authoritative either way, so skipping it only
            // hides the render; fly that one at a fresh id.
            if (e.entity_id == 0)
            {
                const u16 adopt = e.host_grenade_id != 0
                    ? xrr_adopt_host_id(e.host_grenade_id, e.section.c_str())
                    : u16(-1);
                if (e.host_grenade_id != 0 && adopt == u16(-1))
                {
                    // The engine's own discriminator (Level.cpp:671). An
                    // unreadable section reads as a bolt — the safe half.
                    pcstr cls = pSettings->section_exist(e.section.c_str())
                             && pSettings->line_exist(e.section.c_str(), "class")
                              ? pSettings->r_string(e.section.c_str(), "class") : nullptr;
                    const bool is_bolt = !cls || strstr(cls, "II_BOLT") != nullptr;
                    Msg("![xrRazom][grenade] adopt of host id %u (%s) failed — %s",
                        e.host_grenade_id, e.section.c_str(),
                        is_bolt ? "spawn skipped"
                                : "flying it at a fresh local id (no host physics)");
                    if (is_bolt)
                        return true;
                }
                CSE_Abstract* se = a->spawn_item(e.section.c_str(), e.pos, e.lvid, e.gvid, u16(-1), true, adopt);
                if (!se)
                {
                    Msg("![xrRazom] PeerGrenade spawn failed: sec=%s", e.section.c_str());
                    return true;
                }
                e.entity_id = se->ID;
                e.deadline_ms = Device.dwTimeGlobal + 500u;
                // Same save exclusion every other mirror gets: one caught in an
                // autosave would resurrect as a stale CSE burning its id.
                if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
                    ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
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
                missile->peer_activate_throw(e.pos, e.vel, e.initiator_id);
                // Without this, Initiator() falls back to the grenade's own id
                // and CExplosive::Explode's xrr_is_mirror_npc gate misses —
                // frag bullets and blast-wave hits stop being suppressed.
                if (CExplosive* explosive = smart_cast<CExplosive*>(obj))
                    explosive->SetInitiator(e.initiator_id);

                XrrNetManager* mgr = XrrNetManager::get();

                if (e.host_grenade_id != 0 && e.entity_id == u16(e.host_grenade_id)
                    && mgr && !mgr->is_host())
                {
                    // Seeding with the just-activated throw state Disable()s the
                    // body now, so the first inbound PHYS_STATE_BULK is already
                    // the second snapshot and interpolation starts one host tick
                    // in rather than letting local ODE drift. The id test excludes
                    // Phase 1's fresh-id fallback: no PHYS_STATE_BULK will ever
                    // name that one, so seeding would freeze a body nothing drives.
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
                    // Deferred to here, not the handler: marking before CObject
                    // exists has on_host_tick erase the entry immediately.
                    mgr->phys_broadcast().mark_interesting(e.entity_id);
                }
            }
            return true;  // done
        });

    m_pending_grenades.erase(it, m_pending_grenades.end());
}
