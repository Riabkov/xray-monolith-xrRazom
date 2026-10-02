#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "xrr_mirror_apply.h"
#include "../sync/xrr_entity_release.h"
#include "character_community.h"
#include "../ai/xrr_ai_flags.h"
#include "ai/stalker/ai_stalker.h"
#include "stalker_movement_manager_smart_cover.h"
#include "stalker_animation_manager.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "game_graph.h"
#include "level_graph.h"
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
#include "../sync/xrr_disguise_sync.h"
#include "../net/xrr_net_manager.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"
#include "../player/xrr_peer_avatar.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include <algorithm>
#include <cstring>

// Peer-side drains: queued mirror spawns → a-life entities, then the CObject
// setup once net_Find resolves, plus deferred avatar equips and peer grenades.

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
                // A stranded avatar deferral would replay over a later setup
                // for the same netid.
                if (s.planner_state == 254 && s.netid != 0)
                    m_deferred_equipped.erase(s.netid);
                return true;
            }),
        m_pending_setups.end());
}

void MirrorRegistry::set_script_anim(u16 id, pcstr name, u8 flags)
{
    if (!name || !name[0])
    {
        m_script_anims.erase(id);
        return;
    }
    MirrorScriptAnim& clip = m_script_anims[id];
    clip.name  = name;
    clip.flags = flags;
}

void MirrorRegistry::note_script_anim(u16 id, pcstr name, u8 flags)
{
    const bool clear = (flags == 0xFFu);
    // 0xFE/0xFD are prop sentinels; a play_cycle carries no 0x01.
    if (!clear && (flags == 0xFEu || flags == 0xFDu || !(flags & 0x01u) || !name || !name[0]))
        return;

    const char* anim  = clear ? "" : name;
    const u8    aflag = clear ? 0 : flags;
    // A queued record overwrites the mirror's clip when it drains, so it takes the edge too.
    for (auto& e : m_pending_spawns)
        if (e.host_id == id && e.planner_state != 254)
        {
            e.script_anim       = anim;
            e.script_anim_flags = aflag;
        }

    // A one-shot pops on the host with no edge, so keeping it would replay it stale.
    if (is_mirror(id) && (clear || (flags & XRR_SCRIPT_ANIM_LOOPED)))
        set_script_anim(id, anim, aflag);
}

// Inside net_Spawn the animation manager is not up yet; the drain applies it.
void MirrorRegistry::on_mirror_net_spawn(u16 id)
{
    if (m_script_anims.count(id))
        m_spawned_script_anims.push_back({ id, Device.dwFrame });
}

void MirrorRegistry::drain_spawned_script_anims()
{
    if (!g_pGameLevel || m_spawned_script_anims.empty()) return;

    const u32 now = Device.dwFrame;
    auto it = std::remove_if(m_spawned_script_anims.begin(), m_spawned_script_anims.end(),
        [this, now](const SpawnedMirror& s)
        {
            if (now <= s.frame) return false;

            const auto clip = m_script_anims.find(s.id);
            if (clip == m_script_anims.end()) return true;

            // A queued clip is an edge applied since the spawn, which is newer.
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(Level().Objects.net_Find(s.id));
            if (st && st->g_Alive() && st->animation().script_animations().empty())
                xrr_mirror_add_script_anim(st, clip->second.name.c_str(),
                                           (clip->second.flags & 0x02u) != 0,
                                           (clip->second.flags & 0x04u) != 0);

            // A spawn record's one-shot front is good for this spawn only.
            if (!(clip->second.flags & XRR_SCRIPT_ANIM_LOOPED))
                m_script_anims.erase(clip);
            return true;
        });
    m_spawned_script_anims.erase(it, m_spawned_script_anims.end());
}

void MirrorRegistry::drain_pending_mirror_spawns(u64 inbound_source_netid,
                                                  const PlayerDummyCallback& on_player_dummy)
{
    if (!g_pGameLevel || m_pending_spawns.empty()) return;

    // A CObject onlined during precache is never registered by the renderer, so
    // it is never drawn.
    if (Device.dwPrecacheFrame > 0) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    auto it = std::remove_if(m_pending_spawns.begin(), m_pending_spawns.end(),
        [this, a, inbound_source_netid, &on_player_dummy](PendingMirrorSpawn& entry)
        {
            // Already registered: the CSE outlives offline edges, so re-online in
            // place. Not dummies (re-onlining clears their pin) nor corpses (a
            // setup push would re-mint into the corpse reconcile's loadout).
            if (entry.host_id <= 0xFFFFu && is_mirror_or_corpse(u16(entry.host_id)))
            {
                if (entry.planner_state != 254 && is_mirror(u16(entry.host_id)))
                    reonline_mirror(entry, a, inbound_source_netid);
                return true;
            }

            // The probe is mandatory: PerformIDgen on a taken id is an R_ASSERT
            // CTD. On refusal the mirror gets a pool-drawn id.
            const u16 adopt = xrr_adopt_host_id(entry.host_id, entry.section.c_str());

            CSE_Abstract* se = a->spawn_item(entry.section.c_str(), entry.pos, entry.lvid, entry.gvid, u16(-1), true, adopt);
            if (!se)
            {
                Msg("![xrRazom][Client] MirrorSpawn failed: host=%u sec=%s", entry.host_id, entry.section.c_str());
                return true;
            }

            // spawn_item zeroes the angle, and a mirror whose UpdateCL never runs
            // keeps it. The CSE stores the negated rotateY yaw (net_Spawn negates
            // o_torso.yaw back).
            se->o_Angle.y = -entry.yaw;
            if (auto* cr = smart_cast<CSE_ALifeCreatureAbstract*>(se))
                cr->o_torso.yaw = -entry.yaw;

            // Never saved: flCanSave on the parentless mirror also excludes its
            // child subtree. Set after spawn_item so only the save path sees it.
            if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
                ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);

            if (!entry.visual.empty())
            {
                if (auto* visual = smart_cast<CSE_Visual*>(se))
                    visual->set_visual(entry.visual.c_str());
            }

            // Both fields: CInventoryOwner::load re-translates m_character_name_str
            // during net_Spawn, clobbering a display-name-only write.
            if (!entry.char_name.empty())
            {
                if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                {
                    trader->m_character_name_str = entry.char_name;
                    trader->m_character_name     = TranslateName(entry.char_name.c_str());
                }
            }

            // The host's live community: the section profile's goes stale once the host
            // changes the faction, and CharacterInfo().Init falls back to it only while
            // the index is unset. Dummies send "".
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

            // 254 = player dummy. The bulk sender is always the host, so the owner
            // comes from owner_netid.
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
                set_script_anim(cid, entry.script_anim.c_str(), entry.script_anim_flags);
            }

            // After registration, so the first net_Spawn is already gated. Only
            // dummies are pinned; NPC mirrors online/offline by the peer's own distance.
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
    setup.body_state    = entry.body_state;
    setup.mental_state  = entry.mental_state;
    setup.movement_type = entry.movement_type;
    setup.flags         = entry.flags;
    setup.planner_state = entry.planner_state;
    setup.invulnerable  = entry.invulnerable;
    setup.alive         = entry.alive;
    if (entry.planner_state == 254)
        setup.netid = entry.owner_netid != 0 ? entry.owner_netid : inbound_netid;

    // Newest wins: a stale setup must not replay pre-offline state over a re-online.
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

    set_script_anim(cid, entry.script_anim.c_str(), entry.script_anim_flags);

    dyn->can_switch_online(true);   // cleared on the host's offline edge

    if (dyn->m_bOnline)
        return;

    // add_online requires the entity on the level being played; onlining a foreign
    // level's vertex would corrupt this level's registries.
    const CGameGraph& gg = ai().game_graph();
    if (!gg.valid_vertex_id(entry.gvid)
        || gg.vertex(entry.gvid)->level_id() != ai().level_graph().level_id())
    {
        dyn->can_switch_online(false);
        Msg("![xrRazom][Client] MirrorReOnline: host=%u gvid=%u not on this level — left offline",
            entry.host_id, entry.gvid);
        return;
    }

    // Not a field write: the graph registry buckets by m_tGraphID.
    a->teleport_object(cid, entry.gvid, entry.lvid, entry.pos);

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
            // No timeout: the state is sent once and unrecoverable.
            CObject* obj = Level().Objects.net_Find(entry.client_id);
            if (!obj)
                return false;

            if (smart_cast<CAI_Crow*>(obj))
            {
                if (entry.alive == 0)
                {
                    if (CEntity* ent = smart_cast<CEntity*>(obj))
                    {
                        if (ent->g_Alive())
                        {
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

            // Dummies only: drop a weapon from an early PLAYER_EQUIPPED so the equip
            // below re-applies. An NPC mirror's weapon is its inventory snapshot's.
            if (entry.planner_state == 254)
                release_weapon(entry.client_id);

            // Fresher than the spawn entry: when present it supplies the equip.
            const DeferredPlayerEquipped* deferred =
                (entry.planner_state == 254 && entry.netid != 0)
                    ? take_deferred_equipped(entry.netid) : nullptr;

            if (!entry.weap_sec.empty() && entry.weap_slot > 0 && !deferred)
                ensure_weapon(entry.client_id, entry.weap_slot, entry.weap_sec.c_str());

            CAI_Stalker* st = smart_cast<CAI_Stalker*>(obj);
            if (st)
            {
                using namespace MonsterSpace;

                EBodyState body = (entry.body_state == u8(eBodyStateCrouch))
                                ? eBodyStateCrouch : eBodyStateStand;

                // Walk=0, Run=1, Stand=2 — NOT a vtier; do not remap.
                EMovementType mtype = static_cast<EMovementType>(entry.movement_type);
                if (mtype != eMovementTypeWalk && mtype != eMovementTypeRun
                    && mtype != eMovementTypeStand)
                    mtype = eMovementTypeStand;

                EMentalState mental = static_cast<EMentalState>(entry.mental_state);
                if (mental != eMentalStateDanger && mental != eMentalStateFree
                    && mental != eMentalStatePanic)
                    mental = eMentalStateFree;

                // Seed the dedup caches so AI_FLAGS doesn't re-issue these. From the
                // next frame UpdateCL derives movement_type from velocity.
                st->movement().set_body_state(body);
                m_last_body_state[entry.client_id] = static_cast<u8>(body);
                st->movement().set_movement_type(mtype);

                // Free+Crouch is an invalid combination.
                if (!(mental == eMentalStateFree && body == eBodyStateCrouch))
                {
                    st->movement().set_mental_state(mental);
                    m_last_mental_state[entry.client_id] = static_cast<u8>(mental);
                }

                if (entry.planner_state != u8(-1) && entry.planner_state != 254)
                    st->animation().set_mirror_planner_state(static_cast<u32>(entry.planner_state));

                // A dummy's health is the sender's; local damage would fork it. The
                // _direct setter, because invulnerable() refuses writes on mirrors.
                if (entry.planner_state == 254)
                    st->set_invulnerable_direct(true);

                if (entry.planner_state != 254 && entry.invulnerable)
                    st->set_invulnerable_direct(true);
            }

            // Idle override until the first state bulk, so local AI never animates it.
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

            // Corpse-on-join: no NPC_DIED will come for a death that preceded the join.
            if (entry.alive == 0 && entry.planner_state != 254)
            {
                if (CEntityAlive* ea = smart_cast<CEntityAlive*>(obj))
                {
                    if (ea->g_Alive())
                    {
                        // Before Die, so xrr_on_entity_die doesn't echo PEER_NPC_KILLED.
                        move_to_dead(entry.client_id);
                        ea->Die(ea);
                        Msg("[xrRazom][Client] MirrorSetup corpse: id=%u",
                            entry.client_id);
                    }
                }
            }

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
                                       deferred->lights,
                                       deferred->weapon_item_id,
                                       deferred->outfit_item_id,
                                       deferred->helmet_item_id);
                else
                    Msg("![xrRazom][Client] deferred PLAYER_EQUIPPED: client=%u is not an avatar — dropped",
                        entry.client_id);
                m_deferred_equipped.erase(entry.netid);
            }

            // DISGUISE_MIRROR usually lands before the avatar exists, so only the
            // netid-keyed copy was set; apply it now that net_Find resolves.
            if (entry.planner_state == 254 && entry.netid != 0)
            {
                if (XrrNetManager* mgr = XrrNetManager::get())
                {
                    const xr_string comm = mgr->dummies().community(entry.netid);
                    if (!comm.empty())
                        xrr_apply_disguise_community(entry.client_id, comm.c_str());
                }
            }

            apply_actor_goodwill(entry.client_id);

            return true;
        });

    m_pending_setups.erase(it, m_pending_setups.end());
}

void MirrorRegistry::defer_player_equipped(u64 sender_netid, pcstr visual, pcstr weapon_sec,
                                           u8 active_slot, pcstr torch_sec, u8 lights,
                                           pcstr detector, u8 addon_state, u8 fire_mode, u8 gl_mode,
                                           u16 weapon_item_id, u16 outfit_item_id, u16 helmet_item_id)
{
    DeferredPlayerEquipped d;
    d.visual       = visual ? visual : "";
    d.weapon_sec   = weapon_sec ? weapon_sec : "";
    d.active_slot  = active_slot;
    d.torch_sec    = torch_sec ? torch_sec : "";
    d.lights       = lights;
    d.detector_sec = detector ? detector : "";
    d.addon_state  = addon_state;
    d.fire_mode    = fire_mode;
    d.gl_mode      = gl_mode;
    d.weapon_item_id = weapon_item_id;
    d.outfit_item_id = outfit_item_id;
    d.helmet_item_id = helmet_item_id;
    m_deferred_equipped[sender_netid] = std::move(d);
    Msg("[xrRazom][Client] defer_player_equipped: netid=%llu visual=%s weapon=%s torch=%s lights=%u",
        sender_netid, visual ? visual : "", weapon_sec ? weapon_sec : "",
        torch_sec ? torch_sec : "", (unsigned)lights);
}

const DeferredPlayerEquipped* MirrorRegistry::take_deferred_equipped(u64 netid)
{
    auto it = m_deferred_equipped.find(netid);
    if (it == m_deferred_equipped.end()) return nullptr;
    return &it->second;
}

void MirrorRegistry::drain_pending_grenades()
{
    if (!g_pGameLevel || m_pending_grenades.empty()) return;

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    auto it = std::remove_if(m_pending_grenades.begin(), m_pending_grenades.end(),
        [this, a](PendingPeerGrenade& e)
        {
            // Peers only (the host pre-fills entity_id). On an adopt refusal a bolt
            // is skipped, since an unnamed lootable bolt is worse than none; a
            // grenade flies at a fresh id, its damage being host-authoritative.
            if (e.entity_id == 0)
            {
                const u16 adopt = e.host_grenade_id != 0
                    ? xrr_adopt_host_id(e.host_grenade_id, e.section.c_str())
                    : u16(-1);
                if (e.host_grenade_id != 0 && adopt == u16(-1))
                {
                    // An unreadable section reads as a bolt — the safe half.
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
                if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
                    ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
                return false;
            }

            CObject* obj = Level().Objects.net_Find(e.entity_id);
            if (!obj)
            {
                if (Device.dwTimeGlobal > e.deadline_ms)
                {
                    Msg("![xrRazom] PeerGrenade timeout: entity=%u sec=%s", e.entity_id, e.section.c_str());
                    return true;
                }
                return false;
            }

            CMissile* missile = smart_cast<CMissile*>(obj);
            if (missile)
            {
                missile->peer_activate_throw(e.pos, e.vel, e.initiator_id);
                // Else Initiator() is the grenade itself and Explode's mirror gate
                // stops suppressing the local damage.
                if (CExplosive* explosive = smart_cast<CExplosive*>(obj))
                    explosive->SetInitiator(e.initiator_id);

                XrrNetManager* mgr = XrrNetManager::get();

                if (e.host_grenade_id != 0 && e.entity_id == u16(e.host_grenade_id)
                    && mgr && !mgr->is_host())
                {
                    // Seeding Disable()s the body so host snapshots drive it, not
                    // local ODE. Never for a fresh-id fallback: nothing would drive it.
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
                    // Only once the CObject exists, or on_host_tick erases the mark.
                    mgr->phys_broadcast().mark_interesting(e.entity_id);
                }
            }
            return true;
        });

    m_pending_grenades.erase(it, m_pending_grenades.end());
}
