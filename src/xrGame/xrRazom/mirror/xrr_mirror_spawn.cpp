#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "xrr_mirror_apply.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_item_facts_peer.h"
#include "../sync/xrr_squad_rows.h"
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
#include "../core/xrr_id_space.h"
#include "xrServer.h"
#include "../sync/xrr_physics_sync.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_host_row.h"
#include "../sync/xrr_creation_rows.h"
#include "../sync/xrr_online_bulk.h"
#include "../core/xrr_buf.h"
#include "xrMessages.h"
#include "alife_story_registry.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"
#include "../player/xrr_peer_avatar.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include <algorithm>
#include <cstring>

// Peer-side drains: queued mirror spawns → a-life entities, then the CObject
// setup once net_Find resolves, plus deferred avatar equips and peer grenades.

namespace
{
    // A claim waits only on an occupant whose release is in flight. Still bounded:
    // has_pending_spawns holds the join load screen with no timeout of its own.
    constexpr u32 MIRROR_CLAIM_RETRY_MS = 5000;

    // add_online brings each NPC's whole inventory onto the client, and an
    // unthrottled dense join can exhaust the heap mid-spawn.
    constexpr u32 MIRROR_ONLINES_PER_DRAIN = 4;

    // An old client object leaves the slots in a destroy pass, so the wait is counted
    // in frames too: one long frame must not use it up.
    constexpr u32 MIRROR_SLOTS_WAIT_FRAMES = 30;

    // Each phase's bound: the id's old occupant leaving, then the peer copy's a-life
    // switch online (spawn_item only registers it); the spawn prefetch is waited on
    // separately. Unmeasured.
    constexpr u32 GRENADE_WAIT_MS     = 2000;
    constexpr u32 GRENADE_WAIT_FRAMES = 60;
}

void MirrorRegistry::queued_spawn_died(u32 host_id)
{
    for (auto& entry : m_pending_spawns)
        if (entry.host_id == host_id && entry.planner_state != XRR_PLANNER_PLAYER_DUMMY)
        {
            entry.alive = 0;
            Msg("[xrRazom][rel] queued mirror spawn host=%u sec=%s forced to corpse "
                "(NPC_DIED beat the drain)", host_id, entry.section.c_str());
        }
}

void MirrorRegistry::queued_spawn_moved(u32 host_id, const Fvector& pos, u32 lvid, u16 gvid)
{
    for (auto& entry : m_pending_spawns)
        if (entry.host_id == host_id && entry.planner_state != XRR_PLANNER_PLAYER_DUMMY)
        {
            entry.pos  = pos;
            entry.lvid = lvid;
            entry.gvid = gvid;
        }
}

// drop_avatars: a true release takes a still-queued avatar with it; the offline
// edge must not, because the host keeps the entity.
void MirrorRegistry::queued_spawn_released(u32 host_id, bool drop_avatars)
{
    const auto doomed = [host_id, drop_avatars](const PendingMirrorSpawn& entry)
    { return entry.host_id == host_id && (drop_avatars || entry.planner_state != XRR_PLANNER_PLAYER_DUMMY); };

    for (const auto& entry : m_pending_spawns)
        if (doomed(entry))
            Msg("[xrRazom][rel] DROP queued mirror spawn host=%u sec=%s "
                "(release beat the drain)", host_id, entry.section.c_str());

    m_pending_spawns.erase(
        std::remove_if(m_pending_spawns.begin(), m_pending_spawns.end(), doomed),
        m_pending_spawns.end());
}

void MirrorRegistry::enqueue_spawn(PendingMirrorSpawn entry)
{
    m_pending_spawns.erase(
        std::remove_if(m_pending_spawns.begin(), m_pending_spawns.end(),
            [&entry](const PendingMirrorSpawn& queued) { return queued.host_id == entry.host_id; }),
        m_pending_spawns.end());

    // Item facts follow on the same stream, and only an existing CSE takes them in
    // order.
    if (entry.planner_state != XRR_PLANNER_PLAYER_DUMMY && register_mirror(entry) == MirrorClaim::Drop)
        return;
    m_pending_spawns.push_back(std::move(entry));
}

bool MirrorRegistry::awaiting_online(u16 id) const
{
    for (const auto& entry : m_pending_spawns)
        if (entry.host_id == id && entry.planner_state != XRR_PLANNER_PLAYER_DUMMY)
            return true;
    return false;
}

void MirrorRegistry::mark_pending_setup_dead(u16 id)
{
    for (auto& pending_setup : m_pending_setups)
        if (pending_setup.id == id)
            pending_setup.alive = 0;
}

void MirrorRegistry::note_invulnerable(u16 id, bool on)
{
    for (auto& entry : m_pending_spawns)
        if (entry.host_id == id && entry.planner_state != XRR_PLANNER_PLAYER_DUMMY)
            entry.invulnerable = on ? 1 : 0;
    for (auto& pending_setup : m_pending_setups)
        if (pending_setup.id == id)
            pending_setup.invulnerable = on ? 1 : 0;
}

void MirrorRegistry::drop_pending_setup(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    m_pending_setups.erase(
        std::remove_if(m_pending_setups.begin(), m_pending_setups.end(),
            [mgr, id](const PendingMirrorSetup& pending_setup)
            {
                if (pending_setup.id != id) return false;
                // A stranded avatar deferral would replay over a later setup
                // for the same netid.
                if (pending_setup.planner_state == XRR_PLANNER_PLAYER_DUMMY && pending_setup.netid != 0 && mgr)
                    mgr->dummies().clear_deferred_equipped(pending_setup.netid);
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
    // A play_cycle carries no 0x01.
    if (!clear && (!(flags & 0x01u) || !name || !name[0]))
        return;

    const char* anim  = clear ? "" : name;
    const u8    aflag = clear ? 0 : flags;
    // A queued record overwrites the mirror's clip when it drains, so it takes the edge too.
    for (auto& entry : m_pending_spawns)
        if (entry.host_id == id && entry.planner_state != XRR_PLANNER_PLAYER_DUMMY)
        {
            entry.script_anim       = anim;
            entry.script_anim_flags = aflag;
        }

    // A one-shot with clips queued behind it pops on the host with no edge, so keeping
    // it would replay it stale.
    if (xrr_live_host_creature_at(id) && (clear || (flags & XRR_SCRIPT_ANIM_LOOPED)))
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
        [this, now](const SpawnedMirror& spawned)
        {
            if (now <= spawned.frame) return false;

            const auto clip = m_script_anims.find(spawned.id);
            if (clip == m_script_anims.end()) return true;

            // A queued clip is an edge applied since the spawn, which is newer.
            CAI_Stalker* st = smart_cast<CAI_Stalker*>(Level().Objects.net_Find(spawned.id));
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

void MirrorRegistry::drain_pending_mirror_spawns(XrrNetManager& net, u64 inbound_source_netid,
                                                  const PlayerDummyCallback& on_player_dummy)
{
    if (!g_pGameLevel || m_pending_spawns.empty()) return;

    // A CObject onlined during precache is never registered by the renderer, so
    // it is never drawn.
    if (Device.dwPrecacheFrame > 0) return;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    // Stamped here, past the precache gate, which can hold the drain for seconds.
    const u32 now = Device.dwTimeGlobal;
    const auto keep_retrying = [now](PendingMirrorSpawn& entry)
    {
        if (!entry.claim_retry_since_ms)
        {
            entry.claim_retry_since_ms = now;
            Msg("[xrRazom][idspace] mirror claim waiting: host=%u sec=%s — the local occupant is still being released",
                entry.host_id, entry.section.c_str());
            return true;
        }
        if (now - entry.claim_retry_since_ms < MIRROR_CLAIM_RETRY_MS)
            return true;

        const CSE_Abstract* occ = xrr_server_entity(u16(entry.host_id));
        Msg("![xrRazom][idspace] mirror claim gave up: host=%u sec=%s — id still being freed after "
            "%u ms (occupant %s), entry dropped", entry.host_id, entry.section.c_str(),
            now - entry.claim_retry_since_ms, occ ? occ->s_name.c_str() : "none");
        return false;
    };

    u32 online_budget = MIRROR_ONLINES_PER_DRAIN;

    // False while an old client object of this id or a child is still registered:
    // net_Spawn refuses a spawn over it. A GE_DESTROY to a parented object is
    // ignored, so past the deadline the online goes ahead as it did before the wait.
    const auto slots_ready = [now](PendingMirrorSpawn& entry)
    {
        if (xrr_client_slots_clear(u16(entry.host_id)))
        {
            entry.slots_wait_since_ms = 0;
            return true;
        }
        if (!entry.slots_wait_since_ms)
        {
            entry.slots_wait_since_ms    = now;
            entry.slots_wait_since_frame = Device.dwFrame;
            Msg("[xrRazom][Client] mirror online waiting: host=%u sec=%s — an old client object "
                "still holds the id or a child id", entry.host_id, entry.section.c_str());
            return false;
        }
        if (now - entry.slots_wait_since_ms < MIRROR_CLAIM_RETRY_MS
            || Device.dwFrame - entry.slots_wait_since_frame < MIRROR_SLOTS_WAIT_FRAMES)
            return false;
        Msg("![xrRazom][Client] mirror online stopped waiting: host=%u sec=%s — an old client object "
            "still holds the id or a child id after %u ms, %u frames; onlining anyway",
            entry.host_id, entry.section.c_str(), now - entry.slots_wait_since_ms,
            Device.dwFrame - entry.slots_wait_since_frame);
        return true;
    };

    // False = the entry waits a frame.
    const auto online_mirror = [this, alife, inbound_source_netid, &online_budget, &slots_ready]
        (PendingMirrorSpawn& entry)
    {
        if (!online_budget)
            return false;
        // Its own live object fills the slots; reonline_mirror only refreshes the clip.
        const auto* dyn = smart_cast<const CSE_ALifeDynamicObject*>(
            static_cast<const CALifeSimulator*>(alife)->objects().object(u16(entry.host_id), true));
        if (dyn && dyn->m_bOnline)
        {
            reonline_mirror(entry, alife, inbound_source_netid);
            return true;
        }
        if (!slots_ready(entry))
            return false;
        if (reonline_mirror(entry, alife, inbound_source_netid))
            --online_budget;
        return true;
    };

    auto it = std::remove_if(m_pending_spawns.begin(), m_pending_spawns.end(),
        [this, alife, &net, inbound_source_netid, &on_player_dummy, &keep_retrying, &online_mirror, &slots_ready]
        (PendingMirrorSpawn& entry)
        {
            if (holds_entity(entry))
            {
                // Re-onlining an avatar would clear its pin.
                if (entry.planner_state == XRR_PLANNER_PLAYER_DUMMY)
                    return true;
                return online_mirror(entry);
            }

            // Registered even when the online must wait: the sets and facts behind
            // this entry on the stream need the CSE, and it creates no client object.
            if (entry.planner_state != XRR_PLANNER_PLAYER_DUMMY)
            {
                const MirrorClaim claim = register_mirror(entry);
                if (claim == MirrorClaim::Retry)
                    return !keep_retrying(entry);
                if (claim == MirrorClaim::Drop)
                    return true;
                return online_mirror(entry);
            }

            // Avatars skip the online cap: one per peer, queued behind every NPC of
            // the bulk, and each PLAYER_STATE before it exists is dropped.
            // The bulk sender is always the host, so the owner comes from owner_netid.
            const u64 owner = entry.owner_netid != 0 ? entry.owner_netid : inbound_source_netid;
            // A dropped entry pushes no setup, which is what clears its deferred equip.
            auto drop = [&net, owner]
            {
                net.dummies().clear_deferred_equipped(owner);
                return true;
            };

            const MirrorClaim claim = claim_host_id(entry);
            if (claim == MirrorClaim::Retry)
                return keep_retrying(entry) ? false : drop();
            if (claim != MirrorClaim::Adopted)
                return drop();
            if (!slots_ready(entry))
                return false;

            CSE_Abstract* se = create_mirror_cse(entry, alife);
            if (!se)
                return drop();
            const u16 id = static_cast<u16>(se->ID);

            on_player_dummy(owner, id);
            Msg("[xrRazom][Client] PlayerDummySpawn: owner_netid=%llu id=%u sec=%s",
                owner, id, entry.section.c_str());

            // After registration, so the first net_Spawn is already gated.
            if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
            {
                alife->switch_online(dyn);
                dyn->can_switch_offline(false);
                dyn->can_switch_online(false);
            }

            push_mirror_setup(entry, id, inbound_source_netid);

            Msg("[xrRazom][Client] MirrorSpawn: host=%u sec=%s", entry.host_id, entry.section.c_str());
            return true;
        });

    m_pending_spawns.erase(it, m_pending_spawns.end());
}

bool MirrorRegistry::holds_id(u16 id) const
{
    XrrNetManager* mgr = XrrNetManager::get();
    return xrr_host_creature_at(id) || (mgr && mgr->dummies().is_dummy(id));
}

bool MirrorRegistry::holds_entity(const PendingMirrorSpawn& entry) const
{
    if (entry.host_id >= 0xFFFFu || !holds_id(u16(entry.host_id)))
        return false;
    const CSE_Abstract* se = xrr_server_entity(u16(entry.host_id));
    if (!se || 0 != xr_strcmp(se->s_name.c_str(), entry.section.c_str()))
        return false;

    // Every avatar shares one section.
    if (entry.planner_state == XRR_PLANNER_PLAYER_DUMMY && entry.owner_netid != 0)
    {
        XrrNetManager* mgr = XrrNetManager::get();
        return mgr && mgr->dummies().peer_netid(entry.host_id) == entry.owner_netid;
    }
    return true;
}

// One eviction step per call; whatever it frees is re-probed before the adopt.
MirrorClaim MirrorRegistry::claim_host_id(const PendingMirrorSpawn& entry)
{
    pcstr sec = entry.section.c_str();
    if (entry.host_id >= 0xFFFFu)
    {
        Msg("![xrRazom][idspace] mirror claim refused: host=%u sec=%s — not a valid id, entry dropped",
            entry.host_id, sec);
        return MirrorClaim::Drop;
    }

    const u16 id = u16(entry.host_id);
    if (holds_id(id))
    {
        if (holds_entity(entry))
            return MirrorClaim::Present;
        // The host releases an id before re-minting it, so a different
        // registered entity here is a release this peer missed.
        const CSE_Abstract* stale = xrr_server_entity(id);
        Msg("![xrRazom][idspace] mirror stale teardown: host=%u sec=%s — registered %s torn down",
            entry.host_id, sec, stale ? stale->s_name.c_str() : "(no entity)");
        teardown_registered(id);
    }

    // Not spawns_online: the online waits in slots_ready, which can go ahead anyway.
    switch (xrr_claim_host_id(id, sec, "mirror", /*spawns_online=*/false))
    {
    case XrrIdClaim::Claimed: return MirrorClaim::Adopted;
    case XrrIdClaim::Wait:    return MirrorClaim::Retry;
    case XrrIdClaim::Refused: break;
    }
    Msg("![xrRazom][idspace] mirror claim refused: host=%u sec=%s — entry dropped", entry.host_id, sec);
    return MirrorClaim::Drop;
}

CSE_Abstract* MirrorRegistry::create_mirror_cse(const PendingMirrorSpawn& entry, CALifeSimulator* alife)
{
    CSE_Abstract* se = alife->spawn_item(entry.section.c_str(), entry.pos, entry.lvid, entry.gvid,
                                     u16(-1), true, u16(entry.host_id));
    if (!se)
    {
        Msg("![xrRazom][Client] MirrorSpawn failed: host=%u sec=%s", entry.host_id, entry.section.c_str());
        return nullptr;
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
    return se;
}

MirrorClaim MirrorRegistry::register_mirror(const PendingMirrorSpawn& entry)
{
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife)
        return MirrorClaim::Retry;

    const MirrorClaim claim = claim_host_id(entry);
    if (claim != MirrorClaim::Adopted)
        return claim;

    CSE_Abstract* se = create_mirror_cse(entry, alife);
    if (!se)
        return MirrorClaim::Drop;

    set_script_anim(u16(se->ID), entry.script_anim.c_str(), entry.script_anim_flags);

    // Mirrors are exempt from the peer's creature online block, so this flag
    // alone keeps a-life from onlining it before the drain does.
    if (auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
        dyn->can_switch_online(false);
    xrr::squadrows::peer_member_registered(u16(se->ID));
    return MirrorClaim::Adopted;
}

namespace
{
    constexpr u32 ROW_DROP_LINES = 32;
    u32 s_row_drop_lines = 0;

    bool on_this_level(GameGraph::_GRAPH_ID gvid)
    {
        const CGameGraph& gg = ai().game_graph();
        return gg.valid_vertex_id(gvid) && gg.vertex(gvid)->level_id() == ai().level_graph().level_id();
    }
}

void MirrorRegistry::adopt_row(CSE_ALifeDynamicObject* se)
{
    se->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
    se->can_switch_online(false);
    if (auto* mon = smart_cast<CSE_ALifeMonsterAbstract*>(se))
        mon->m_smart_terrain_id = 0xffff;
}

pcstr MirrorRegistry::register_row(CALifeSimulator* alife, CSE_ALifeDynamicObject* obj, bool root)
{
    if (pcstr why = xrr_host_row_claim_id(alife, obj)) return why;
    if (root)
        adopt_row(obj);
    xrr_host_row_register(alife, obj);
    return nullptr;
}

XrrRowsApply MirrorRegistry::apply_creature_rows(XrrReader& rd, PendingMirrorSpawn& out)
{
    const u16 count = rd.r_u16();
    // A row is at least 8 bytes: a garbage count must not size the allocation.
    if (!count || count > rd.remaining() / 8) return XrrRowsApply::Malformed;
    xr_vector<XrrHostRow> rows(count);
    // Each row's first byte, then the last row's end.
    xr_vector<const u8*> row_bytes(count + 1u);
    for (size_t i = 0; i < count; ++i)
    {
        row_bytes[i] = rd.cursor;
        if (!xrr_host_row_read(rd, rows[i])) return XrrRowsApply::Malformed;
    }
    row_bytes[count] = rd.cursor;
    if (!out.read_tail(rd)) return XrrRowsApply::Malformed;

    const CALifeSimulator* ca = ai().get_alife();
    if (!ca || !g_pGameLevel)
    {
        Msg("![xrRazom][rows] creature row id=%u arrived with no a-life — dropped", u32(rows[0].id));
        return XrrRowsApply::Skip;
    }
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ca);

    CSE_ALifeDynamicObject* root = xrr_host_row_create(rows[0]);
    if (!root)
    {
        Msg("![xrRazom][rows] creature row id=%u unreadable — dropped", u32(rows[0].id));
        return XrrRowsApply::Skip;
    }

    const u16 id = static_cast<u16>(root->ID);
    const auto* cr = smart_cast<CSE_ALifeCreatureAbstract*>(root);
    const bool alive = !cr || cr->g_Alive();
    out.host_id       = id;
    out.section       = root->s_name.c_str();
    out.pos           = root->o_Position;
    out.gvid          = root->m_tGraphID;
    out.lvid          = root->m_tNodeID;
    out.alive         = alive ? 1 : 0;
    out.planner_state = XRR_PLANNER_NPC;
    // For the create path, when the row cannot be registered.
    if (auto* vis = smart_cast<CSE_Visual*>(root))
        out.visual = vis->get_visual();
    if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(root))
    {
        out.char_name = trader->m_character_name_str.c_str();
        if (trader->m_community_index >= 0)
            out.community = *CHARACTER_COMMUNITY::IndexToId(trader->m_community_index);
    }

    if (!on_this_level(root->m_tGraphID))
    {
        Msg("![xrRazom][rows] creature row id=%u sec=%s is on another level — dropped", u32(id), out.section.c_str());
        xrr_host_row_discard(root);
        return XrrRowsApply::Skip;
    }

    // Kept offline since its last online here: refresh it in place.
    if (auto* rec = smart_cast<CSE_ALifeDynamicObject*>(ca->objects().object(id, true)))
    {
        if (holds_id(id))
        {
            // A record whose story id clashed here was registered without it. A name
            // is no identity: mods rename NPCs.
            const bool same = rec->s_name == root->s_name
                           && (rec->m_story_id == root->m_story_id || rec->m_story_id == INVALID_STORY_ID)
                           && !(alive && xrr_host_creature_at(id) && !xrr_live_host_creature_at(id));
            if (same)
            {
                xrr_host_row_discard(root);
                if (!rec->m_bOnline)
                    refresh_from_rows(alife, rec, rows, row_bytes, alive);
                return XrrRowsApply::Enqueue;
            }
            Msg("![xrRazom][rows] creature row id=%u sec=%s: the record here is another creature (%s) — torn down",
                u32(id), out.section.c_str(), rec->s_name.c_str());
            teardown_registered(id);
        }
    }

    if (pcstr why = register_row(alife, root, /*root*/ true))
    {
        Msg("![xrRazom][rows] creature row id=%u sec=%s not registered — %s; it mirrors through the create path",
            u32(id), out.section.c_str(), why);
        xrr_host_row_discard(root);
        return XrrRowsApply::Enqueue;
    }

    xr_set<u16> kept;
    kept.insert(id);
    const ChildRowCounts children = register_child_rows(alife, id, rows, row_bytes, kept);
    Msg("[xrRazom][rows] creature created: id=%u sec=%s %s, %u children (%u dropped, %u parked)",
        u32(id), out.section.c_str(), alive ? "alive" : "dead", children.registered, children.dropped,
        children.parked);
    xrr::squadrows::peer_member_registered(id);
    return XrrRowsApply::Enqueue;
}

MirrorRegistry::ChildRowCounts MirrorRegistry::register_child_rows(CALifeSimulator* alife, u16 creature,
    const xr_vector<XrrHostRow>& rows, const xr_vector<const u8*>& row_bytes, xr_set<u16>& held)
{
    ChildRowCounts counts;
    xr_vector<xr_vector<size_t>> parked;   // row indices, the waiting child first
    xr_map<u16, size_t> parked_under;      // row id -> its entry in `parked`
    for (size_t i = 1; i < rows.size(); ++i)
    {
        if (held.count(rows[i].id)) continue;
        CSE_ALifeDynamicObject* child = xrr_host_row_create(rows[i]);
        const auto under = child ? parked_under.find(static_cast<u16>(child->ID_Parent)) : parked_under.end();
        if (under != parked_under.end())
        {
            parked[under->second].push_back(i);
            parked_under[rows[i].id] = under->second;
            xrr_host_row_discard(child);
            continue;
        }
        pcstr why = !child ? "unreadable"
                  : !held.count(static_cast<u16>(child->ID_Parent)) ? "parent not registered"
                  : register_row(alife, child, /*root*/ false);
        if (!why)
        {
            held.insert(rows[i].id);
            xrr_host_row_store_blob(rows[i].id, rows[i].blob);
            xrr_queue_row_flags(rows[i].id, rows[i].flags, rows[i].scope_section);
            ++counts.registered;
            continue;
        }
        const bool waits = child && xrr_host_row_claim_waits(why);
        if (s_row_drop_lines++ < ROW_DROP_LINES)
            Msg("![xrRazom][rows] creature %u: child row id=%u %s not registered — %s%s", u32(creature),
                u32(rows[i].id), child ? child->s_name.c_str() : "?", why,
                waits ? "; parked as a creation row" : "");
        if (child) xrr_host_row_discard(child);
        if (!waits)
        {
            ++counts.dropped;
            continue;
        }
        parked_under[rows[i].id] = parked.size();
        parked.emplace_back();
        parked.back().push_back(i);
    }
    if (parked.empty()) return counts;

    // The creation-row park lands each into this creature whether it is offline or
    // online by then, holds the item facts naming it, and ends it with a release.
    XrrWriter entries;
    entries.w_u16(u16(parked.size()));
    for (const xr_vector<size_t>& subtree : parked)
    {
        entries.w_u16(u16(subtree.size()));
        for (const size_t i : subtree)
            entries.buf.insert(entries.buf.end(), row_bytes[i], row_bytes[i + 1]);
        counts.parked += u32(subtree.size());
    }
    XrrReader rd(entries.buf.data(), entries.buf.size());
    xrr::creationrows::peer_handle(rd);
    return counts;
}

void MirrorRegistry::refresh_from_rows(CALifeSimulator* alife, CSE_ALifeDynamicObject* rec,
                                       const xr_vector<XrrHostRow>& rows,
                                       const xr_vector<const u8*>& row_bytes, bool alive)
{
    const u16 id = static_cast<u16>(rec->ID);
    // The vertex stays the registry's; reonline_mirror teleports to the row's pose.
    if (!xrr_host_row_read_in_place(rows[0], rec))
    {
        Msg("![xrRazom][rows] creature %u: row unreadable onto its record — kept as it was", u32(id));
        return;
    }
    rec->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
    rec->can_switch_online(false);
    if (auto* mon = smart_cast<CSE_ALifeMonsterAbstract*>(rec))
        mon->m_smart_terrain_id = 0xffff;

    xr_map<u16, const XrrHostRow*> wanted;
    for (size_t i = 1; i < rows.size(); ++i)
        wanted[rows[i].id] = &rows[i];

    const CALifeSimulator* ca = alife;
    u32 kept_n = 0, released = 0;
    xr_set<u16> present;
    present.insert(id);
    const xr_vector<ALife::_OBJECT_ID> had = rec->children;
    for (const ALife::_OBJECT_ID child_id : had)
    {
        auto* child = smart_cast<CSE_ALifeDynamicObject*>(ca->objects().object(child_id, true));
        const auto it = wanted.find(static_cast<u16>(child_id));
        if (child && it != wanted.end() && xrr_host_row_read_in_place(*it->second, child))
        {
            present.insert(static_cast<u16>(child_id));
            xrr_host_row_store_blob(static_cast<u16>(child_id), it->second->blob);
            xrr_queue_row_flags(static_cast<u16>(child_id), it->second->flags, it->second->scope_section);
            ++kept_n;
            continue;
        }
        // The record is offline, so this release is synchronous.
        xrr_release_entity(static_cast<u16>(child_id));
        ++released;
    }
    const ChildRowCounts children = register_child_rows(alife, id, rows, row_bytes, present);

    if (!alive)
        on_mirror_died(id);

    Msg("[xrRazom][rows] creature refreshed: id=%u sec=%s %s, children kept=%u registered=%u released=%u "
        "dropped=%u parked=%u", u32(id), rec->s_name.c_str(), alive ? "alive" : "dead", kept_n,
        children.registered, released, children.dropped, children.parked);
}

void MirrorRegistry::push_mirror_setup(const PendingMirrorSpawn& entry, u16 id, u64 inbound_netid)
{
    PendingMirrorSetup setup;
    setup.id            = id;
    setup.weap_slot     = entry.weap_slot;
    setup.weap_sec      = entry.weap_sec;
    setup.body_state    = entry.body_state;
    setup.mental_state  = entry.mental_state;
    setup.movement_type = entry.movement_type;
    setup.flags         = entry.flags;
    setup.planner_state = entry.planner_state;
    setup.invulnerable  = entry.invulnerable;
    setup.alive         = entry.alive;
    if (entry.planner_state == XRR_PLANNER_PLAYER_DUMMY)
        setup.netid = entry.owner_netid != 0 ? entry.owner_netid : inbound_netid;

    // Newest wins: a stale setup must not replay pre-offline state over a re-online.
    for (auto& pending_setup : m_pending_setups)
        if (pending_setup.id == id)
        {
            pending_setup = std::move(setup);
            return;
        }
    m_pending_setups.push_back(std::move(setup));
}

bool MirrorRegistry::reonline_mirror(const PendingMirrorSpawn& entry, CALifeSimulator* alife,
                                     u64 inbound_netid)
{
    const u16 id = u16(entry.host_id);
    auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(
        static_cast<const CALifeSimulator*>(alife)->objects().object(id, true));
    if (!dyn) return false;

    set_script_anim(id, entry.script_anim.c_str(), entry.script_anim_flags);

    dyn->can_switch_online(true);   // cleared on the host's offline edge and when the record is pinned

    if (dyn->m_bOnline)
        return false;

    // add_online requires the entity on the level being played; onlining a foreign
    // level's vertex would corrupt this level's registries.
    const CGameGraph& gg = ai().game_graph();
    if (!gg.valid_vertex_id(entry.gvid)
        || gg.vertex(entry.gvid)->level_id() != ai().level_graph().level_id())
    {
        dyn->can_switch_online(false);
        Msg("![xrRazom][Client] MirrorOnline: host=%u gvid=%u not on this level — left offline",
            entry.host_id, entry.gvid);
        return false;
    }

    // Not a field write: the graph registry buckets by m_tGraphID. Also undoes the
    // peer's own offline a-life drift while the mirror was held.
    alife->teleport_object(id, entry.gvid, entry.lvid, entry.pos);
    // The CSE stores the negated body yaw, as create_mirror_cse writes it.
    dyn->o_Angle.y = -entry.yaw;
    if (auto* cr = smart_cast<CSE_ALifeCreatureAbstract*>(dyn))
        cr->o_torso.yaw = -entry.yaw;

    alife->switch_online(dyn);
    // Only the host's offline edge takes it offline again.
    dyn->can_switch_offline(false);

    // A setup push into a corpse would re-mint into the loadout its rows already carry.
    const auto* cr = smart_cast<const CSE_ALifeCreatureAbstract*>(dyn);
    if (!cr || cr->g_Alive())
        push_mirror_setup(entry, id, inbound_netid);

    ++xrr_stats().mir_on;
    Msg("[xrRazom][Client] MirrorOnline: host=%u sec=%s", entry.host_id, entry.section.c_str());
    return true;
}

void MirrorRegistry::drain_pending_mirror_setups(XrrNetManager& net)
{
    if (!g_pGameLevel || m_pending_setups.empty()) return;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    auto it = std::remove_if(m_pending_setups.begin(), m_pending_setups.end(),
        [this, alife, &net](PendingMirrorSetup& entry)
        {
            // No timeout: the state is sent once and unrecoverable.
            CObject* obj = Level().Objects.net_Find(entry.id);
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
                            on_mirror_died(entry.id);
                            XrrHostDeathScope host_death(entry.id);
                            ent->Die(ent);
                            Msg("[xrRazom][Client] MirrorSetup crow corpse: id=%u",
                                entry.id);
                        }
                    }
                }
                Msg("[xrRazom][Client] MirrorSetup crow done: client=%u", entry.id);
                return true;
            }

            if (entry.planner_state == XRR_PLANNER_PLAYER_DUMMY)
            {
                if (CXrrPeerAvatar* av = smart_cast<CXrrPeerAvatar*>(obj))
                    av->on_mirror_setup(entry.netid, entry.weap_slot, entry.weap_sec.c_str());
                else
                {
                    net.dummies().clear_deferred_equipped(entry.netid);
                    Msg("![xrRazom][Client] MirrorSetup: client=%u is not an avatar — dropped",
                        entry.id);
                }
                apply_actor_goodwill(entry.id);
                return true;
            }

            if (!entry.weap_sec.empty() && entry.weap_slot > 0)
                ensure_weapon(entry.id, entry.weap_slot, entry.weap_sec.c_str());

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

                // From the next frame UpdateCL derives movement_type from velocity.
                st->movement().set_body_state(body);
                st->movement().set_movement_type(mtype);

                // Free+Crouch is an invalid combination.
                if (!(mental == eMentalStateFree && body == eBodyStateCrouch))
                    st->movement().set_mental_state(mental);

                if (entry.planner_state != u8(-1))
                    st->animation().set_mirror_planner_state(static_cast<u32>(entry.planner_state));
            }

            // The _direct setter, because invulnerable() refuses writes on mirrors.
            if (auto* mon = smart_cast<CCustomMonster*>(obj))
                mon->set_invulnerable_direct(entry.invulnerable != 0);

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
            if (entry.alive == 0)
            {
                if (CEntityAlive* ea = smart_cast<CEntityAlive*>(obj))
                {
                    if (ea->g_Alive())
                    {
                        on_mirror_died(entry.id);
                        XrrHostDeathScope host_death(entry.id);
                        ea->Die(ea);
                        Msg("[xrRazom][Client] MirrorSetup corpse: id=%u",
                            entry.id);
                    }
                }
            }

            apply_actor_goodwill(entry.id);

            return true;
        });

    m_pending_setups.erase(it, m_pending_setups.end());
}

void MirrorRegistry::drain_grenades(const std::function<void(CObject* obj, u16 id)>& on_thrown,
                                    xr_vector<u16>& expired)
{
    if (!g_pGameLevel || m_pending_grenades.empty()) return;

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    const auto waited_out = [](const PendingPeerGrenade& grenade)
    {
        return Device.dwTimeGlobal - grenade.since_ms > GRENADE_WAIT_MS
            && Device.dwFrame - grenade.since_frame > GRENADE_WAIT_FRAMES;
    };
    // The host releases a detonated missile without a word to peers, so its fuse is the
    // only sign that the host's id is free to re-mint. Real time: the fuse ignores frames.
    const auto past_fuse = [](const PendingPeerGrenade& grenade)
    {
        const u32 fuse_ms = READ_IF_EXISTS(pSettings, r_u32, grenade.section.c_str(), "destroy_time", GRENADE_WAIT_MS);
        return Device.dwTimeGlobal - grenade.since_ms >= fuse_ms;
    };

    auto it = std::remove_if(m_pending_grenades.begin(), m_pending_grenades.end(),
        [this, alife, &expired, &on_thrown, &waited_out, &past_fuse](PendingPeerGrenade& grenade)
        {
            // Peers only (the host pre-fills entity_id). The copy flies at the host's
            // id or not at all: its damage is the host's either way.
            if (grenade.entity_id == 0)
            {
                const u16 id = u16(grenade.host_grenade_id);
                const bool named = grenade.host_grenade_id != 0 && grenade.host_grenade_id < 0xFFFFu;
                // The first try's occupant left inline, so one found on a retry arrived
                // since, maybe the host's re-mint: the claim would evict it as stale.
                const CSE_Abstract* arrival = grenade.since_ms ? xrr_server_entity(id) : nullptr;
                if (arrival && !xrr_release_in_flight(id))
                {
                    Msg("![xrRazom][grenade] host id %u (%s) taken here by %s while waiting — no visual",
                        grenade.host_grenade_id, grenade.section.c_str(), arrival->s_name.c_str());
                    return true;
                }
                const XrrIdClaim claim = named
                    ? xrr_claim_host_id(id, grenade.section.c_str(), "grenade", /*spawns_online=*/true)
                    : XrrIdClaim::Refused;
                if (claim == XrrIdClaim::Wait)
                {
                    if (!grenade.since_ms)
                    {
                        grenade.since_ms    = Device.dwTimeGlobal;
                        grenade.since_frame = Device.dwFrame;
                        Msg("[xrRazom][grenade] host id %u (%s) still being freed here — waiting",
                            grenade.host_grenade_id, grenade.section.c_str());
                        return false;
                    }
                    if (!waited_out(grenade) && !past_fuse(grenade))
                        return false;
                }
                if (claim != XrrIdClaim::Claimed)
                {
                    Msg("![xrRazom][grenade] host id %u (%s) not claimed here%s — no visual",
                        grenade.host_grenade_id, grenade.section.c_str(),
                        claim == XrrIdClaim::Wait ? " in time" : "");
                    return true;
                }
                CSE_Abstract* se = alife->spawn_item(grenade.section.c_str(), grenade.pos, grenade.lvid, grenade.gvid, u16(-1), true, id);
                if (!se)
                {
                    Msg("![xrRazom] PeerGrenade spawn failed: sec=%s", grenade.section.c_str());
                    return true;
                }
                grenade.entity_id   = se->ID;
                grenade.since_ms    = Device.dwTimeGlobal;
                grenade.since_frame = Device.dwFrame;
                if (auto* ao = smart_cast<CSE_ALifeObject*>(se))
                    ao->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
                return false;
            }

            CObject* obj = Level().Objects.net_Find(grenade.entity_id);
            if (!obj)
            {
                // The section guards against the id's release and re-mint.
                const CSE_Abstract* se = xrr_server_entity(grenade.entity_id);
                if (!se || 0 != xr_strcmp(se->s_name.c_str(), grenade.section.c_str()))
                {
                    Msg("![xrRazom] PeerGrenade entity=%u sec=%s released before its object came",
                        grenade.entity_id, grenade.section.c_str());
                    return true;
                }
                if (xrr_client_spawn_queued(grenade.entity_id)) return false;
                if (waited_out(grenade))
                {
                    Msg("![xrRazom] PeerGrenade timeout: entity=%u sec=%s — released",
                        grenade.entity_id, grenade.section.c_str());
                    expired.push_back(grenade.entity_id);
                    return true;
                }
                return false;
            }

            CMissile* missile = smart_cast<CMissile*>(obj);
            if (missile)
            {
                missile->peer_activate_throw(grenade.pos, grenade.vel, grenade.initiator_id);
                // Else Initiator() is the grenade itself and Explode's mirror gate
                // stops suppressing the local damage.
                if (CExplosive* explosive = smart_cast<CExplosive*>(obj))
                    explosive->SetInitiator(grenade.initiator_id);

                on_thrown(obj, grenade.entity_id);
            }
            return true;
        });

    m_pending_grenades.erase(it, m_pending_grenades.end());
}

void MirrorRegistry::drop_waiting_grenade(u32 host_id)
{
    m_pending_grenades.erase(std::remove_if(m_pending_grenades.begin(), m_pending_grenades.end(),
        [host_id](const PendingPeerGrenade& grenade)
        {
            return grenade.entity_id == 0 && grenade.host_grenade_id == host_id;
        }),
        m_pending_grenades.end());
}

void MirrorRegistry::drain_pending_grenades(XrrHost& host)
{
    xr_vector<u16> expired;
    drain_grenades([&host](CObject*, u16 id)
        {
            // Only once the CObject exists, or on_host_tick erases the mark.
            host.net.phys_broadcast().mark_interesting(id);
        }, expired);

    for (const u16 id : expired)
        xrr_release_entity(id);
}

void MirrorRegistry::drain_pending_grenades(XrrPeer& peer)
{
    xr_vector<u16> expired;
    drain_grenades([&peer](CObject* obj, u16 id)
        {
            // Seeding Disable()s the body so host snapshots drive it, not
            // local ODE.
            CPhysicsShellHolder* psh =
                smart_cast<CGameObject*>(obj)->cast_physics_shell_holder();
            if (psh && psh->PPhysicsShell() && psh->PPhysicsShell()->isActive())
                peer.net.phys_broadcast().seed_kinematic(id, psh->PPhysicsShell());
        }, expired);

    // After the erase: the GE_DESTROY dispatches inline.
    for (const u16 id : expired)
        xrr_release_ground_item_copy(id);
}
