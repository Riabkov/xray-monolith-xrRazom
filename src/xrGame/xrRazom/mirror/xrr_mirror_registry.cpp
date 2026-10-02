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
#include "xrr_mirror_lean.h"
#include "../sync/xrr_entity_release.h"
#include "Level.h"
#include "../../xrEngine/xr_object_list.h"
#include "../../xrEngine/vis_common.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "Actor.h"
#include "relation_registry.h"

// Registration / lookup for peer-side mirror NPCs, plus the engine-bridge entry
// points that query it. Mirrors are gated by xrr_is_mirror_npc(), never by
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

bool MirrorRegistry::is_mirror(u16 id) const
{
    return m_client_ids.count(id) != 0;
}

bool MirrorRegistry::is_corpse(u16 id) const
{
    return m_corpse_ids.count(id) != 0;
}

// `id` is the id the entity came up at, which differs from the host's when the
// adopt fell back: registering it keeps the live CObject gated; host-keyed
// channels then miss it.
void MirrorRegistry::add(u16 id)
{
    m_client_ids.insert(id);
}

CObject* MirrorRegistry::resolve_obj(u16 id) const
{
    if (!g_pGameLevel || !is_mirror_or_corpse(id)) return nullptr;
    return Level().Objects.net_Find(id);
}

void MirrorRegistry::remove_client(u16 client_id)
{
    // GE_DESTROY is async, so se->children still lists the weapon and an avatar's
    // registry torch after their release; a second GE_DESTROY would free the id
    // twice under a live CObject.
    const auto wit = m_weapons.find(client_id);
    const u16  weapon_item = (wit != m_weapons.end()) ? wit->second.item_id : u16(-1);
    const auto tit = m_torches.find(client_id);
    const u16  torch_item  = (tit != m_torches.end()) ? tit->second.item_id : u16(-1);

    release_weapon(client_id);
    release_torch(client_id);
    release_prop(client_id);

    const CALifeSimulator* ca = ai().get_alife();
    if (ca)
    {
        CSE_Abstract* se = ca->objects().object(client_id, true);
        if (se)
        {
            // Copy: the release path mutates se->children in place.
            const xr_vector<u16> children_copy = se->children;
            for (u16 child_id : children_copy)
            {
                if (child_id == weapon_item || child_id == torch_item)
                    continue;
                xrr_release_entity(child_id);
            }
        }
    }

    xrr_invalidate_mirror_lean(client_id);
    cancel_pending_arm(client_id);

    m_client_ids.erase(client_id);
    m_corpse_ids.erase(client_id);
    m_actor_goodwill.erase(client_id);
    m_script_anims.erase(client_id);
    m_npc_torches.erase(client_id);
    m_last_flags.erase(client_id);
    m_last_body_state.erase(client_id);
    m_last_mental_state.erase(client_id);
    xrr_erase_monster_ability_state(client_id);
}

void MirrorRegistry::remove(u16 id)
{
    if (is_mirror_or_corpse(id))
        remove_client(id);
}

void MirrorRegistry::forget_attachments(u16 client_id)
{
    // An avatar's registry torch survives offline and returns at the same id, so it
    // stays tracked; only the attachment link goes, or CAttachmentOwner::net_Destroy R_ASSERTs.
    detach_torch_attachment(client_id);
    m_npc_torches.erase(client_id);
    m_props.erase(client_id);
    m_detector_sections.erase(client_id);
}

void MirrorRegistry::sample_stats() const
{
    XrrPerfStats& s = xrr_stats();
    s.mirrors_tracked = static_cast<u32>(m_client_ids.size() + m_corpse_ids.size());
    s.mirrors_live    = 0;
    if (!g_pGameLevel) return;
    for (u16 id : m_client_ids)
        if (Level().Objects.net_Find(id))
            ++s.mirrors_live;
    for (u16 id : m_corpse_ids)
        if (Level().Objects.net_Find(id))
            ++s.mirrors_live;
}

void MirrorRegistry::move_to_dead(u16 client_id)
{
    if (!is_mirror(client_id))
        return;

    // The inventory stays: the host's corpse CONTAINER_SNAPSHOT reconcile owns
    // corpse loot, the torch included; only its light goes. The prop is a visual.
    put_out_npc_torch(client_id);
    release_prop(client_id);

    // Tracking only, no destroy: the weapon stays on the corpse for reconcile.
    m_weapons.erase(client_id);

    // xrr_on_entity_die must see is_mirror()==false during Die(), or it reports
    // the peer as the killer.
    xrr_invalidate_mirror_lean(client_id);
    m_client_ids.erase(client_id);
    m_script_anims.erase(client_id);
    m_last_flags.erase(client_id);
    m_last_body_state.erase(client_id);
    m_last_mental_state.erase(client_id);
    xrr_erase_monster_ability_state(client_id);

    m_corpse_ids.insert(client_id);
}

void MirrorRegistry::begin_level_teardown()
{
    // Tracking only: the engine's unload destroys the weapons parent-last.
    m_weapons.clear();

    for (const auto& kv : m_torches)
        detach_torch_attachment(kv.first);
    m_torches.clear();

    {
        xr_vector<u16> clients;
        clients.reserve(m_props.size());
        for (const auto& kv : m_props)
            clients.push_back(kv.first);
        for (u16 cid : clients)
            release_prop(cid);
    }

    // No NPC release: releasing online entities mid-frame crashes, and mirrors
    // spawn flCanSave=FALSE, so net_Stop's unload is all the cleanup they need.
    m_pending_slot_activations.clear();
    m_pending_weapon_changes.clear();
    m_pending_torch_switches.clear();
    m_pending_spawns.clear();
    m_pending_setups.clear();
    m_pending_grenades.clear();
    m_deferred_equipped.clear();
    m_spawned_script_anims.clear();
}

void MirrorRegistry::clear()
{
    begin_level_teardown();

    for (u16 cid : m_client_ids)
        xrr_invalidate_mirror_lean(cid);

    m_client_ids.clear();
    m_corpse_ids.clear();
    m_last_flags.clear();
    m_last_body_state.clear();
    m_last_mental_state.clear();
    xrr_clear_monster_ability_state();
    m_weapons.clear();
    m_detector_sections.clear();
    m_torches.clear();
    m_npc_torches.clear();
    m_props.clear();
    m_actor_goodwill.clear();
    m_script_anims.clear();
}

// Set, not Change: the host sends the absolute value, so a replay is idempotent.
static void apply_mirror_goodwill_toward_actor(u16 client_id, s32 goodwill)
{
    CActor* actor = Actor();
    if (!actor) return;
    RELATION_REGISTRY().SetGoodwill(client_id, actor->ID(), goodwill);
}

void MirrorRegistry::set_actor_goodwill(u16 id, s32 goodwill)
{
    m_actor_goodwill[id] = goodwill;
    if (is_mirror_or_corpse(id))
        apply_mirror_goodwill_toward_actor(id, goodwill);
}

void MirrorRegistry::apply_actor_goodwill(u16 client_id)
{
    auto it = m_actor_goodwill.find(client_id);
    if (it != m_actor_goodwill.end())
        apply_mirror_goodwill_toward_actor(client_id, it->second);
}

bool xrr_is_mirror_npc(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->mirrors().is_mirror(id);
}

bool xrr_is_player_dummy(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->dummies().is_dummy_local(id);
}

bool xrr_is_mirror_or_corpse(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->mirrors().is_mirror_or_corpse(id);
}

bool xrr_script_health_write_refused(u16 id)
{
    if (!xrr_is_mirror_or_corpse(id)) return false;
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

bool xrr_is_mirror_corpse(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return false;
    return mgr->mirrors().is_corpse(id);
}

bool xrr_friendly_fire()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->friendly_fire();
}

bool xrr_is_host()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return !mgr || mgr->is_host();
}

bool xrr_is_peer_session()
{
    XrrNetManager* mgr = XrrNetManager::get();
    return mgr && mgr->is_session_active() && !mgr->is_host();
}

// Client-side alife-spawn gate. A VM restart doesn't reset this static, so the
// gate also checks for a live peer session.
static bool s_client_create_gate = false;

void xrr_set_client_alife_create_gate(bool armed)
{
    s_client_create_gate = armed;
}

bool xrr_client_alife_create_blocked(const char* what)
{
    if (!s_client_create_gate)  return false;
    if (!xrr_is_peer_session()) return false;
    XrrNetManager* mgr = XrrNetManager::get();
    if (mgr && mgr->peer_chain_window()) return false;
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
    for (u32 host_id : mgr->dummies().host_ids())
    {
        if (n >= cap) break;
        out[n++] = u16(host_id);
    }
    return n;
}

void xrr_mirror_forget(u16 local_id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (mgr->mirrors().is_mirror(local_id))
        mgr->mirrors().remove(local_id);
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
    mgr->peer_db().save(save_name);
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

    if (mgr->is_host() && mgr->is_session_active())
    {
        // A bare reservation of the replaced generator; the next join mints a fresh one.
        xrr_proxy_drop_host_actor_wire_id("alife load");
        xrr::idspace::host_audit_lease_records("alife load");
        xrr::idspace::host_reset_static_watermark();   // describes the world that just died
    }

    // Only a fresh new game resets the peer's frontier capture.
    xrr::idspace::peer_on_world_created(loaded_from_save);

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
    if (mgr->mirrors().is_mirror_or_corpse(id))
        return false;
    if (mgr->dummies().is_dummy_local(id))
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

CEntityAlive* xrr_find_nearest_proxy(const Fvector& pos, float max_dist)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return nullptr;

    const auto& ids = mgr->dummies().host_ids();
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

// Host force-crows (full-rate UpdateCL) NPCs in any peer's core sphere, or in its
// view wedge centered on the proxy's BODY facing, which trails a fast camera turn.
static const float XRR_PEER_CROW_CORE_SQ   =  25.f *  25.f;
static const float XRR_PEER_CROW_RADIUS_SQ = 100.f * 100.f;
static const float XRR_PEER_CROW_COS2      = 0.117f;   // cos(70 deg)^2 → ~140 deg wedge (max FOV)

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

    // Unknown facing: sphere fallback, never omnidirectionally over the scope range.
    if (v.fwd.x == 0.f && v.fwd.z == 0.f)
        return within_normal ? CrowVerdict::Wedge : CrowVerdict::None;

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
    for (u32 hid : mgr->dummies().host_ids())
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
