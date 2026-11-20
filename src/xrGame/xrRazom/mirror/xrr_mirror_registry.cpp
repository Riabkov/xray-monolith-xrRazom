#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "xrr_mirror_apply.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_perf_stats.h"
#include "../sync/xrr_npc_lock.h"
#include "../sync/xrr_entity_release.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "Actor.h"
#include "relation_registry.h"
#include "clsid_game.h"
#include "xrServer_Object_Base.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "Entity.h"
#include "../sync/xrr_online_bulk.h"
#include "../sync/xrr_squad_rows.h"

// Per-id state of peer-side mirror NPCs, the peer-world flag, task shadows and the
// mirror predicates built on them. Mirrors are gated by the peer-world flag and
// their class, never by Local()/Remote(), which gate dormant vanilla MP paths.

void PendingMirrorSpawn::write(XrrWriter& writer) const
{
    writer.w_u32(host_id);
    writer.w_str(section.c_str());
    writer.w_vec3(pos);
    writer.w_f32(yaw);
    writer.w_u16(gvid);
    writer.w_u32(lvid);
    writer.w_u8(alive);
    writer.w_str(weap_sec.c_str());
    writer.w_u8(weap_slot);
    writer.w_str(visual.c_str());
    writer.w_str(char_name.c_str());
    writer.w_u8(body_state);
    writer.w_u8(mental_state);
    writer.w_u8(movement_type);
    writer.w_u8(flags);
    writer.w_u8(planner_state);
    writer.w_u8(invulnerable);
    writer.w_u64(owner_netid);
    writer.w_str(community.c_str());
    // Live host state derived from the id, so no sender can ship a stale default.
    writer.w_u8(xrr_npc_flags_get(static_cast<u16>(host_id)));
    writer.w_str(script_anim.c_str());
    writer.w_u8(script_anim_flags);
}

// Field for field against write().
bool PendingMirrorSpawn::read(XrrReader& rd)
{
    host_id = rd.r_u32();
    XrrStrView sec = rd.r_str();   section.assign(sec.ptr, sec.len);
    pos = rd.r_vec3();
    yaw = rd.r_f32();
    gvid = rd.r_u16();
    lvid = rd.r_u32();
    alive = rd.r_u8();
    XrrStrView weap = rd.r_str();  weap_sec.assign(weap.ptr, weap.len);
    weap_slot = rd.r_u8();
    XrrStrView vis = rd.r_str();   visual.assign(vis.ptr, vis.len);
    XrrStrView chr = rd.r_str();   char_name.assign(chr.ptr, chr.len);
    body_state    = rd.r_u8();
    mental_state  = rd.r_u8();
    movement_type = rd.r_u8();
    flags         = rd.r_u8();
    planner_state = rd.r_u8();
    invulnerable  = rd.r_u8();
    owner_netid   = rd.r_u64();
    XrrStrView comm = rd.r_str();  community.assign(comm.ptr, comm.len);
    npc_flags     = rd.r_u8();
    XrrStrView anim = rd.r_str();  script_anim.assign(anim.ptr, anim.len);
    script_anim_flags = rd.r_u8();
    return rd.good();
}

void PendingMirrorSpawn::write_tail(XrrWriter& writer) const
{
    writer.w_f32(yaw);
    writer.w_u8(weap_slot);
    writer.w_str(weap_sec.c_str());
    writer.w_u8(body_state);
    writer.w_u8(mental_state);
    writer.w_u8(movement_type);
    writer.w_u8(flags);
    writer.w_u8(invulnerable);
    writer.w_u8(xrr_npc_flags_get(static_cast<u16>(host_id)));
    writer.w_str(script_anim.c_str());
    writer.w_u8(script_anim_flags);
}

bool PendingMirrorSpawn::read_tail(XrrReader& rd)
{
    yaw = rd.r_f32();
    weap_slot = rd.r_u8();
    XrrStrView weap = rd.r_str();  weap_sec.assign(weap.ptr, weap.len);
    body_state    = rd.r_u8();
    mental_state  = rd.r_u8();
    movement_type = rd.r_u8();
    flags         = rd.r_u8();
    invulnerable  = rd.r_u8();
    npc_flags     = rd.r_u8();
    XrrStrView anim = rd.r_str();  script_anim.assign(anim.ptr, anim.len);
    script_anim_flags = rd.r_u8();
    return rd.good();
}

CObject* MirrorRegistry::resolve_obj(u16 id) const
{
    if (!g_pGameLevel) return nullptr;
    CObject* obj = Level().Objects.net_Find(id);
    return xrr_is_remote_authored_or_corpse(obj) ? obj : nullptr;
}

void MirrorRegistry::remove(u16 id)
{
    const CALifeSimulator* ca = ai().get_alife();
    if (ca)
    {
        CSE_Abstract* se = ca->objects().object(id, true);
        if (se)
        {
            // Copy: the release path mutates se->children in place.
            const xr_vector<u16> children_copy = se->children;
            for (u16 child_id : children_copy)
                xrr_release_entity(child_id);
        }
    }

    cancel_pending_arm(id);

    m_weapons.erase(id);
    m_actor_goodwill.erase(id);
    m_script_anims.erase(id);
    m_npc_torches.erase(id);
    m_last_flags.erase(id);
    xrr_erase_monster_ability_state(id);
}

void MirrorRegistry::teardown_registered(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Unconditional: a weapon change can be queued for an id whose mirror is
    // still only queued.
    cancel_pending_arm(id);

    const u64 avatar_netid = mgr->dummies().peer_netid(id);
    if (!avatar_netid && !xrr_host_creature_at(id))
        return;

    // An avatar's per-id state goes with its registration, which removes it here.
    if (avatar_netid)
        mgr->release_player_dummy(avatar_netid);
    else
        remove(id);
    drop_pending_setup(id);
    xrr_release_entity(id);
}

void MirrorRegistry::forget_attachments(u16 id)
{
    m_npc_torches.erase(id);
}

void MirrorRegistry::sample_stats() const
{
    XrrPerfStats& stats = xrr_stats();
    stats.mirrors_online = 0;
    stats.mirrors_live   = 0;
    if (!g_pGameLevel) return;
    const u32 count = Level().Objects.o_count();
    for (u32 i = 0; i < count; ++i)
    {
        CObject* obj = Level().Objects.o_get_by_iterator(i);
        if (!xrr_is_npc_mirror(obj)) continue;
        ++stats.mirrors_online;
        if (xrr_peer_world_live(obj->cast_entity()))
            ++stats.mirrors_live;
    }
}

void MirrorRegistry::on_mirror_died(u16 id)
{
    // The inventory stays: the host's item facts own corpse loot, the torch
    // included; only its light goes.
    put_out_npc_torch(id);

    // Tracking only, no destroy: the weapon stays on the corpse.
    m_weapons.erase(id);

    m_script_anims.erase(id);
    m_last_flags.erase(id);
    xrr_erase_monster_ability_state(id);
}

void MirrorRegistry::begin_level_teardown()
{
    // Tracking only: the engine's unload destroys the weapons parent-last.
    m_weapons.clear();

    // No NPC release: releasing online entities mid-frame crashes, and mirrors
    // spawn flCanSave=FALSE, so net_Stop's unload is all the cleanup they need.
    m_pending_slot_activations.clear();
    m_pending_weapon_changes.clear();
    m_pending_spawns.clear();
    m_pending_setups.clear();
    m_pending_grenades.clear();
    m_spawned_script_anims.clear();
}

void MirrorRegistry::clear()
{
    begin_level_teardown();

    m_last_flags.clear();
    xrr_clear_monster_ability_state();
    m_weapons.clear();
    m_npc_torches.clear();
    m_actor_goodwill.clear();
    m_script_anims.clear();
}

// Set, not Change: the host sends the absolute value, so a replay is idempotent.
static void apply_mirror_goodwill_toward_actor(u16 id, s32 goodwill)
{
    CActor* actor = Actor();
    if (!actor) return;
    RELATION_REGISTRY().SetGoodwill(id, actor->ID(), goodwill);
}

void MirrorRegistry::set_actor_goodwill(u16 id, s32 goodwill)
{
    m_actor_goodwill[id] = goodwill;
    if (xrr_host_creature_at(id))
        apply_mirror_goodwill_toward_actor(id, goodwill);
}

void MirrorRegistry::apply_actor_goodwill(u16 id)
{
    auto it = m_actor_goodwill.find(id);
    if (it != m_actor_goodwill.end())
        apply_mirror_goodwill_toward_actor(id, it->second);
}

static bool s_peer_world = false;
static std::unordered_set<u16> s_task_shadows;
// Armed by xrr_create_task_shadow for the one creature its spawn_item registers.
static bool s_shadow_create_armed = false;
static u16  s_host_death_id = u16(-1);

void xrr_peer_world_begin()
{
    s_peer_world = true;
    xrr::squadrows::clear();
}

void xrr_peer_world_end()
{
    s_peer_world = false;
    s_task_shadows.clear();
}

bool xrr_peer_world()
{
    return s_peer_world;
}

bool xrr_host_death_in_flight(u16 id)
{
    return s_host_death_id == id;
}

XrrHostDeathScope::XrrHostDeathScope(u16 id) : m_prev(s_host_death_id)
{
    s_host_death_id = id;
}

XrrHostDeathScope::~XrrHostDeathScope()
{
    s_host_death_id = m_prev;
}

u16 xrr_create_task_shadow(pcstr section, const Fvector& pos, u32 lvid, u16 gvid)
{
    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife || !section || !section[0]) return u16(-1);
    // Disarmed on every exit: left armed, the next host creature to register
    // would be taken for a shadow.
    struct Armed
    {
        Armed()  { s_shadow_create_armed = true; }
        ~Armed() { s_shadow_create_armed = false; }
    } armed;
    CSE_Abstract* se = alife->spawn_item(section, pos, lvid, gvid, u16(-1));
    return se ? se->ID : u16(-1);
}

// Inside register_object, before on_register: no registration callback sees the
// shadow as a host record, or as one that may go online or be saved. spawn_item
// registers the shadow before its supplies, so it is the first record here; a
// target can be any class, an item or a box as well as a creature.
void xrr_task_shadow_on_added(u16 id)
{
    if (!s_shadow_create_armed) return;
    s_shadow_create_armed = false;
    CSE_ALifeDynamicObject* se = ai().alife().objects().object(id, true);
    if (!se) return;
    se->can_switch_online(false);
    se->m_flags.set(CSE_ALifeObject::flCanSave, FALSE);
    s_task_shadows.insert(id);
}

void xrr_task_shadow_forget(u16 id)
{
    s_task_shadows.erase(id);
}

bool xrr_peer_world_live(const CEntity* entity)
{
    return s_peer_world && entity && entity->g_Alive() && s_host_death_id != entity->ID();
}

// The object side of xrr_creature_is_mirrored: the peer creates no creature of
// these classes itself.
bool xrr_is_npc_mirror(const CObject* obj)
{
    if (!s_peer_world || !obj) return false;
    if (obj->CLS_ID == CLSID_AI_CROW) return true;
    CGameObject* go = const_cast<CObject*>(obj)->cast_game_object();
    return go && go->cast_custom_monster();
}

bool xrr_is_host_creature_se(const CSE_Abstract* se)
{
    return s_peer_world && se && xrr_creature_is_mirrored(se) && !s_task_shadows.count(se->ID);
}

bool xrr_is_host_squad_se(const CSE_Abstract* se)
{
    return s_peer_world && se && smart_cast<const CSE_ALifeOnlineOfflineGroup*>(se)
        && !s_task_shadows.count(se->ID);
}

bool xrr_host_creature_at(u16 id)
{
    return xrr_is_host_creature_se(xrr_server_entity(id));
}

bool xrr_live_host_creature_at(u16 id)
{
    CSE_Abstract* se = xrr_server_entity(id);
    if (!xrr_is_host_creature_se(se)) return false;
    if (CObject* obj = g_pGameLevel ? Level().Objects.net_Find(id) : nullptr)
        return xrr_peer_world_live(obj->cast_entity());
    const auto* cr = smart_cast<const CSE_ALifeCreatureAbstract*>(se);
    return cr && cr->g_Alive();
}

bool xrr_is_remote_authored(const CObject* obj)
{
    if (!obj) return false;
    if (obj->CLS_ID == CLSID_XRR_PEER_AVATAR) return true;
    return xrr_is_npc_mirror(obj) && xrr_peer_world_live(const_cast<CObject*>(obj)->cast_entity());
}

bool xrr_is_remote_authored_or_corpse(const CObject* obj)
{
    return obj && (obj->CLS_ID == CLSID_XRR_PEER_AVATAR || xrr_is_npc_mirror(obj));
}

bool xrr_is_remote_authored_or_corpse_se(const CSE_Abstract* se)
{
    return se && (se->m_tClassID == CLSID_XRR_PEER_AVATAR || xrr_is_host_creature_se(se));
}

bool xrr_is_remote_authored_or_corpse_at(u16 id)
{
    if (CObject* obj = g_pGameLevel ? Level().Objects.net_Find(id) : nullptr)
        return xrr_is_remote_authored_or_corpse(obj);
    return xrr_is_remote_authored_or_corpse_se(xrr_server_entity(id));
}

void xrr_mirror_forget(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (xrr_host_creature_at(id))
        mgr->mirrors().remove(id);
}
