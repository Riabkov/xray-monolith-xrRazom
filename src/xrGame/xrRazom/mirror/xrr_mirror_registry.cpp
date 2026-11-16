#include "stdafx.h"
#include "pch_script.h"
#include "xrr_mirror_registry.h"
#include "xrr_mirror_apply.h"
#include "../net/xrr_net_manager.h"
#include "../sync/xrr_alife_send.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_perf_stats.h"
#include "../core/xrr_id_space.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_npc_lock.h"
#include "../ai/xrr_ai_broadcast.h"
#include "../player/xrr_peer_proxy.h"
#include "../net/xrr_net_level_change.h"
#include "../net/xrr_world_entry.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_vehicle_sync.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "../../xrEngine/vis_common.h"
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

// Per-id state of peer-side mirror NPCs, plus the engine-bridge entry points.
// Mirrors are gated by the peer-world flag and their class, never by
// Local()/Remote(), which gate dormant vanilla MP paths.

void PendingMirrorSpawn::write(XrrWriter& w) const
{
    w.w_u32(host_id);
    w.w_str(section.c_str());
    w.w_vec3(pos);
    w.w_f32(yaw);
    w.w_u16(gvid);
    w.w_u32(lvid);
    w.w_u8(alive);
    w.w_str(weap_sec.c_str());
    w.w_u8(weap_slot);
    w.w_str(visual.c_str());
    w.w_str(char_name.c_str());
    w.w_u8(body_state);
    w.w_u8(mental_state);
    w.w_u8(movement_type);
    w.w_u8(flags);
    w.w_u8(planner_state);
    w.w_u8(invulnerable);
    w.w_u64(owner_netid);
    w.w_str(community.c_str());
    // Live host state derived from the id, so no sender can ship a stale default.
    w.w_u8(xrr_npc_flags_get(static_cast<u16>(host_id)));
    w.w_str(script_anim.c_str());
    w.w_u8(script_anim_flags);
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

void PendingMirrorSpawn::write_tail(XrrWriter& w) const
{
    w.w_f32(yaw);
    w.w_u8(weap_slot);
    w.w_str(weap_sec.c_str());
    w.w_u8(body_state);
    w.w_u8(mental_state);
    w.w_u8(movement_type);
    w.w_u8(flags);
    w.w_u8(invulnerable);
    w.w_u8(xrr_npc_flags_get(static_cast<u16>(host_id)));
    w.w_str(script_anim.c_str());
    w.w_u8(script_anim_flags);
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
    CObject* o = Level().Objects.net_Find(id);
    return xrr_is_remote_authored_or_corpse(o) ? o : nullptr;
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
    XrrPerfStats& s = xrr_stats();
    s.mirrors_online = 0;
    s.mirrors_live   = 0;
    if (!g_pGameLevel) return;
    const u32 n = Level().Objects.o_count();
    for (u32 i = 0; i < n; ++i)
    {
        CObject* o = Level().Objects.o_get_by_iterator(i);
        if (!xrr_is_npc_mirror(o)) continue;
        ++s.mirrors_online;
        if (xrr_peer_world_live(o->cast_entity()))
            ++s.mirrors_live;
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

bool xrr_is_player_dummy(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->dummies().is_dummy(id);
}

bool xrr_is_remote_actor(const CActor* a)
{
    return a != g_actor;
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
    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a || !section || !section[0]) return u16(-1);
    // Disarmed on every exit: left armed, the next host creature to register
    // would be taken for a shadow.
    struct Armed
    {
        Armed()  { s_shadow_create_armed = true; }
        ~Armed() { s_shadow_create_armed = false; }
    } armed;
    CSE_Abstract* se = a->spawn_item(section, pos, lvid, gvid, u16(-1));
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

bool xrr_peer_world_live(const CEntity* e)
{
    return s_peer_world && e && e->g_Alive() && s_host_death_id != e->ID();
}

// The object side of xrr_creature_is_mirrored: the peer creates no creature of
// these classes itself.
bool xrr_is_npc_mirror(const CObject* o)
{
    if (!s_peer_world || !o) return false;
    if (o->CLS_ID == CLSID_AI_CROW) return true;
    CGameObject* go = const_cast<CObject*>(o)->cast_game_object();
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
    if (CObject* o = g_pGameLevel ? Level().Objects.net_Find(id) : nullptr)
        return xrr_peer_world_live(o->cast_entity());
    const auto* cr = smart_cast<const CSE_ALifeCreatureAbstract*>(se);
    return cr && cr->g_Alive();
}

bool xrr_is_remote_authored(const CObject* o)
{
    if (!o) return false;
    if (o->CLS_ID == CLSID_XRR_PEER_AVATAR) return true;
    return xrr_is_npc_mirror(o) && xrr_peer_world_live(const_cast<CObject*>(o)->cast_entity());
}

bool xrr_is_remote_authored_or_corpse(const CObject* o)
{
    return o && (o->CLS_ID == CLSID_XRR_PEER_AVATAR || xrr_is_npc_mirror(o));
}

bool xrr_is_remote_authored_or_corpse_se(const CSE_Abstract* se)
{
    return se && (se->m_tClassID == CLSID_XRR_PEER_AVATAR || xrr_is_host_creature_se(se));
}

bool xrr_is_remote_authored_or_corpse_at(u16 id)
{
    if (CObject* o = g_pGameLevel ? Level().Objects.net_Find(id) : nullptr)
        return xrr_is_remote_authored_or_corpse(o);
    return xrr_is_remote_authored_or_corpse_se(xrr_server_entity(id));
}

bool xrr_script_health_write_refused(u16 id)
{
    if (!xrr_is_remote_authored_or_corpse(g_pGameLevel ? Level().Objects.net_Find(id) : nullptr))
        return false;
    static u32 s_last_ms = 0;
    if (Device.dwTimeGlobal - s_last_ms >= 1000)
    {
        s_last_ms = Device.dwTimeGlobal;
        Msg("[xrRazom] script health write on %u refused: its health is streamed from the owner", id);
    }
    return true;
}

void xrr_on_level_objects_removed()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->on_level_objects_removed();
}

bool xrr_friendly_fire()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->friendly_fire();
}

bool xrr_is_peer_session()
{
    return xrr_peer() != nullptr;
}

bool xrr_is_host_session()
{
    return xrr_host() != nullptr;
}

// Client-side alife-spawn gate. A VM restart doesn't reset this static, so the
// gate also checks for a live peer session.
static bool s_client_create_gate = false;

void xrr_set_client_alife_create_gate(bool armed)
{
    s_client_create_gate = armed;
}

// A mod's new-game initializer creates by the hundred in one frame: name the
// first few, count the rest.
static constexpr u32 CREATE_BLK_NAMED = 3;
static u32 s_create_blk_frame = 0;
static u32 s_create_blk_count = 0;

bool xrr_client_alife_create_blocked(const char* what)
{
    if (!s_client_create_gate)  return false;
    if (!xrr_is_peer_session()) return false;
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->peer_chain_window()) return false;

    if (s_create_blk_frame != Device.dwFrame)
    {
        if (s_create_blk_count > CREATE_BLK_NAMED)
            Msg("!XRR: ... %u further alife() creates blocked that frame",
                s_create_blk_count - CREATE_BLK_NAMED);
        s_create_blk_frame = Device.dwFrame;
        s_create_blk_count = 0;
    }
    if (++s_create_blk_count <= CREATE_BLK_NAMED)
        Msg("!XRR: alife():%s blocked on client", what ? what : "create");
    return true;
}

bool xrr_session_active()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->is_session_active();
}

bool xrr_has_active_peers()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->has_active_peers();
}

u32 xrr_player_dummy_ids(u16* out, u32 cap)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return 0;
    u32 n = 0;
    for (u32 host_id : mgr->dummies().ids())
    {
        if (n >= cap) break;
        out[n++] = u16(host_id);
    }
    return n;
}

void xrr_mirror_forget(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (xrr_host_creature_at(id))
        mgr->mirrors().remove(id);
}

void xrr_send_entity_released(u16 host_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->is_session_active() && mgr->is_host())
        xrr_alife_send_entity_released(mgr, host_id);
}

void xrr_tick(lua_State* L)
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->update(L);
}

void xrr_menu_tick()
{
    // tick() resolves the Lua state itself — the menu has no actor to hand one in.
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->tick();
}

void xrr_on_local_actor_net_spawned()
{
    if (XrrNetManager* mgr = XrrNetManager::get())
        mgr->on_local_actor_net_spawned();
}

void xrr_on_alife_save(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    // Otherwise PeerDb saves the relations snapshot from the last disconnect.
    xrr_proxy_snapshot_all_relations(mgr);
    const u64 now = xrr_game_time_now_ms();
    for (auto& kv : mgr->peer_db())
        if (kv.second.connected)
            kv.second.last_seen = now;
    // Noted on a peer too: its transition reloads its own save, which has no sidecar.
    u16 car_id;
    u8  seat;
    xrr_vehicle_note_saved_seat(car_id, seat);
    mgr->peer_db().save(save_name, car_id, mgr->is_host() ? seat : u8(0));
}

// Every reservation the replaced generator held is re-taken here: a fresh mint
// from on_register() onwards takes the lowest free id, leased or not.
void xrr_on_alife_ids_restored(const char* save_name, bool loaded_from_save)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    xrr_level_on_alife_load(mgr, save_name, loaded_from_save);

    // The marks belong to the replaced generator, and a keep-live transition
    // carries PeerDb across it.
    xrr_forget_gear_reservations();

    R_ASSERT2(!g_pGameLevel || !Level().Server || Level().Server == &ai().alife().server(),
              "xrRazom: the alife restored its ids into another server's generator");

    // Gated on world history: the load that starts a hosting session runs
    // before the session does.
    if (!xrr_is_peer_session() && mgr->peer_db().has_any_character())
        xrr_reserve_gear_ids_after_load();

    // After the gear: losing a lease id is cheap, losing a gear id re-keys an item.
    if (mgr->is_host() && mgr->is_session_active())
    {
        xrr::idspace::host_reserve_wire_sentinels("after load");
        xrr::idspace::host_reserve_lease_records_after_load();
    }
}

void xrr_on_alife_load(const char* game_name, bool loaded_from_save)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    // Before any host creature can arrive.
    if (xrr_is_peer_session())
        xrr_peer_world_begin();

    if (mgr->is_host() && mgr->is_session_active())
    {
        // A bare reservation of the replaced generator; the next join mints a fresh one.
        xrr_proxy_drop_host_actor_wire_id("alife load");
        xrr::idspace::host_audit_lease_records("alife load");
    }

    // Only now: the bundle is served from this world's generator and sidecar.
    if (mgr->is_host())
        xrr_level_flush_save_load_notify(mgr);
}

bool xrr_peer_blocks_online(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || mgr->is_host())
        return false;
    // Corpses too: the host never re-onlines what it still has online, so a
    // corpse the peer offlined by distance has no other way back.
    if (xrr_host_creature_at(id))
        return false;
    if (mgr->dummies().is_dummy(id))
        return false;
    return true;
}

bool xrr_should_hold_load()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !xrr_world_entry().pending_world_sync())
        return false;
    if (mgr->world_sync_ready())
    {
        xrr_world_entry().set_pending_world_sync(false);
        // Here rather than in shroud_reconcile a tick later: this runs inside the
        // game_loaded() call that creates the prompt, so input returns this frame.
        mgr->shroud_release("world ready");
        return false;
    }
    return true;
}

void xrr_on_host_save_load(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr) xrr_level_on_host_save_load(mgr, save_name);
}

void xrr_broadcast_game_saved(const char* save_name)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->is_host())
        mgr->broadcast_game_saved(save_name);
}

void xrr_send_peer_load_last_save_request()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr) mgr->send_peer_load_last_save_request();
}

void xrr_send_peer_quicksave_request()
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr) mgr->send_peer_quicksave_request();
}

#include "entity_alive.h"
#include "actor_memory.h"
#include "visual_memory_manager.h"

CEntityAlive* xrr_find_nearest_proxy(const Fvector& pos, float max_dist)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return nullptr;

    const auto& ids = mgr->dummies().ids();
    if (ids.empty()) return nullptr;

    CEntityAlive* best = nullptr;
    float best_dist_sq = max_dist * max_dist;

    for (u32 host_id : ids)
    {
        CObject* obj = Level().Objects.net_Find(u16(host_id));
        if (!obj) continue;
        CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
        if (!ea || !ea->g_Alive()) continue;
        float d_sq = pos.distance_to_sqr(ea->Position());
        if (d_sq < best_dist_sq)
        {
            best_dist_sq = d_sq;
            best = ea;
        }
    }
    return best;
}

// The local actor, and on the host every live avatar: a peer's mirrors never pick the
// host's avatar themselves.
static u32 live_players(CEntityAlive** out, u32 cap)
{
    u32 n = 0;
    if (g_actor && g_actor->g_Alive() && n < cap) out[n++] = g_actor;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return n;
    for (u32 host_id : mgr->dummies().ids())
    {
        if (n >= cap) break;
        CEntityAlive* ea = smart_cast<CEntityAlive*>(Level().Objects.net_Find(u16(host_id)));
        if (ea && ea->g_Alive()) out[n++] = ea;
    }
    return n;
}

static const u32 XRR_MAX_PLAYERS = 17;

bool xrr_any_player_sees(const CGameObject* obj)
{
    CEntityAlive* players[XRR_MAX_PLAYERS];
    const u32 n = live_players(players, XRR_MAX_PLAYERS);
    for (u32 i = 0; i < n; ++i)
    {
        const CActor* a = smart_cast<const CActor*>(players[i]);
        if (a && a->memory().visual().visible_now(obj)) return true;
    }
    return false;
}

const CEntityAlive* xrr_pick_player_target(const CEntityAlive* current_enemy, const Fvector& from,
                                           bool (*qualifies)(const CEntityAlive*, void*), void* ctx)
{
    CEntityAlive* players[XRR_MAX_PLAYERS];
    const u32 n = live_players(players, XRR_MAX_PLAYERS);

    for (u32 i = 0; i < n; ++i)
        if (players[i] == current_enemy && !xrr_is_player_downed(players[i]) && qualifies(players[i], ctx))
            return current_enemy;

    const CEntityAlive* standing = nullptr;
    const CEntityAlive* downed = nullptr;
    float standing_d = flt_max, downed_d = flt_max;
    for (u32 i = 0; i < n; ++i)
    {
        if (!qualifies(players[i], ctx)) continue;
        const float d = from.distance_to_sqr(players[i]->Position());
        if (xrr_is_player_downed(players[i]))
        {
            if (d < downed_d) { downed_d = d; downed = players[i]; }
        }
        else if (d < standing_d)
        {
            standing_d = d;
            standing = players[i];
        }
    }
    return standing ? standing : downed;
}

float xrr_nearest_peer_dist_sq(const Fvector& pos)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return -1.f;

    const xr_vector<XrrNetManager::PeerView>& pv = mgr->sched_peer_views();
    if (pv.empty()) return -1.f;

    float best = pv[0].pos.distance_to_sqr(pos);
    for (size_t i = 1; i < pv.size(); ++i)
    {
        const float d = pv[i].pos.distance_to_sqr(pos);
        if (d < best) best = d;
    }
    return best;
}

u32 xrr_peer_anchors(XrrPeerAnchor* out, u32 max_count)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return 0;   // host-only, matches xrr_nearest_peer_dist_sq

    const xr_vector<XrrNetManager::PeerView>& pv = mgr->sched_peer_views();
    u32 n = 0;
    for (size_t i = 0; i < pv.size() && n < max_count; ++i)
    {
        out[n].pos    = pv[i].pos;
        out[n].fwd    = pv[i].fwd;
        out[n].scoped = pv[i].scoped;
        ++n;
    }
    return n;
}

float xrr_nearest_actor_distance(const Fvector& obj_pos, float host_actor_dist)
{
    const float peer_sq = xrr_nearest_peer_dist_sq(obj_pos);
    if (peer_sq < 0.f)
        return host_actor_dist;
    const float peer_dist = _sqrt(peer_sq);
    return (peer_dist < host_actor_dist) ? peer_dist : host_actor_dist;
}

// The wedge (on the proxy's body facing) reaches XRR_TX_RADIUS_SQ: a sent NPC the host
// moves only at schedule rate gives the peer nothing new. CalculateBonesThread's
// XRR_PEER_BONES_WEDGE_* must cover it.
static const float XRR_PEER_CROW_CORE_SQ   =  25.f *  25.f;
static const float XRR_PEER_CROW_RADIUS_SQ = 200.f * 200.f;
static const float XRR_PEER_CROW_COS2      = 0.117f;   // cos(70 deg)^2 → ~140 deg wedge (max FOV)
// Unknown facing falls back to a sphere; at the wedge's reach it would crow every direction.
static const float XRR_PEER_CROW_SPHERE_RADIUS_SQ = 100.f * 100.f;

// Scope tier: a long thin sightline while a peer is scoped. Keep in sync with
// XRR_SCOPE_TX_* in xrr_ai_broadcast.h.
static const float XRR_PEER_SCOPE_CROW_RADIUS_SQ = 600.f * 600.f;
static const float XRR_PEER_SCOPE_CROW_COS2      = 0.933f;   // cos(15 deg)^2 → ~30 deg wedge

enum class CrowVerdict : u8 { None, Core, Wedge, Scope };

static CrowVerdict crow_classify(const Fvector& pos, const XrrNetManager::PeerView& v)
{
    Fvector to;
    to.sub(pos, v.pos);
    const float d_sq = to.square_magnitude();
    if (d_sq < XRR_PEER_CROW_CORE_SQ) return CrowVerdict::Core;

    const bool within_normal = (d_sq <= XRR_PEER_CROW_RADIUS_SQ);
    const bool within_scope  = (v.scoped && d_sq <= XRR_PEER_SCOPE_CROW_RADIUS_SQ);
    if (!within_normal && !within_scope) return CrowVerdict::None;

    if (v.fwd.x == 0.f && v.fwd.z == 0.f)
        return (d_sq <= XRR_PEER_CROW_SPHERE_RADIUS_SQ) ? CrowVerdict::Wedge : CrowVerdict::None;

    // fwd is unit-length in XZ, so dot == horiz_dist * cos(angle): compare squared.
    const float dot = to.x * v.fwd.x + to.z * v.fwd.z;
    if (dot <= 0.f) return CrowVerdict::None;
    const float horiz_sq = to.x * to.x + to.z * to.z;

    if (within_normal && dot * dot >= XRR_PEER_CROW_COS2 * horiz_sq)
        return CrowVerdict::Wedge;
    if (within_scope && dot * dot >= XRR_PEER_SCOPE_CROW_COS2 * horiz_sq)
        return CrowVerdict::Scope;
    return CrowVerdict::None;
}

namespace {
    // Sorted vector, rebuilt per frame: keeps its capacity, so no allocations.
    xr_vector<u16> s_crow_set;
}

void xrr_crow_set_clear()
{
    if (!s_crow_set.empty()) s_crow_set.clear();
    XrrPerfStats& st = xrr_stats();
    st.crow_forced = 0;
    st.crow_core = st.crow_wedge = st.crow_scope = st.crow_dummy = 0;
    st.crow_vanilla = 0;
    st.crow_peak = st.crow_wedge_peak = 0;
}

void xrr_crow_set_rebuild()
{
    s_crow_set.clear();
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host() || !g_pGameLevel) return;
    const xr_vector<XrrNetManager::PeerView>& pv = mgr->sched_peer_views();
    if (pv.empty()) return;

    // Player dummies are always members; their held weapons crow via owner id.
    for (u32 hid : mgr->dummies().ids())
        s_crow_set.push_back(static_cast<u16>(hid));
    const u32 n_dummy = static_cast<u32>(s_crow_set.size());

    u32 n_core = 0, n_wedge = 0, n_scope = 0;
    u32 n_vanilla = 0;
    const size_t np = pv.size();

    for (const auto& kv : mgr->ai_broadcast().alive_npcs())
    {
        const u16 id = static_cast<u16>(kv.first);
        if (std::find(s_crow_set.begin(), s_crow_set.begin() + n_dummy, id)
            != s_crow_set.begin() + n_dummy) continue;
        CObject* obj = Level().Objects.net_Find(id);
        if (!obj) continue;
        const Fvector pos = obj->Position();

        // Diagnostic only: would vanilla's CROW_RADIUS / CROW_RADIUS2 rules crow it?
        if (g_xrr_perf_probe)
        {
            const float cam_sq = Device.vCameraPosition.distance_to_sqr(pos);
            if (cam_sq < 30.f * 30.f
                || (obj->Visual() && obj->Visual()->getVisData().hom_frame + 2 > Device.dwFrame
                    && cam_sq < 60.f * 60.f))
                ++n_vanilla;
        }

        for (size_t i = 0; i < np; ++i)
        {
            const CrowVerdict cv = crow_classify(pos, pv[i]);
            if (cv == CrowVerdict::None) continue;

            s_crow_set.push_back(id);
            if      (cv == CrowVerdict::Core)  ++n_core;
            else if (cv == CrowVerdict::Scope) ++n_scope;
            else                               ++n_wedge;
            break;
        }
    }
    std::sort(s_crow_set.begin(), s_crow_set.end());

    XrrPerfStats& st = xrr_stats();
    st.crow_forced = static_cast<u32>(s_crow_set.size());
    st.crow_core   = n_core;
    st.crow_wedge  = n_wedge;
    st.crow_scope  = n_scope;
    st.crow_vanilla = n_vanilla;
    st.crow_dummy  = n_dummy;
    if (st.crow_forced > st.crow_peak)       st.crow_peak = st.crow_forced;
    if (n_wedge        > st.crow_wedge_peak) st.crow_wedge_peak = n_wedge;
}

bool xrr_peer_wants_crow_id(u16 id)
{
    return !s_crow_set.empty()
        && std::binary_search(s_crow_set.begin(), s_crow_set.end(), id);
}

void xrr_stat_sched_bubble_hit()
{
    ++xrr_stats().sched_bubble_hits;
}
