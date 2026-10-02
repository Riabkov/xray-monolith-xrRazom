#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "xrr_alife_send.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "xrr_pda_sync.h"
#include "xrr_artifact_sync.h"
#include "xrr_container_sync.h"
#include "xrr_item_facts_host.h"
#include "xrr_mirror_map.h"
#include "xrr_world_objects.h"
#include "xrr_world_seed.h"
#include "xrr_destroyable_sync.h"
#include "xrr_entity_release.h"
#include "xrr_relation_sync.h"
#include "xrr_wounded.h"
#include "../player/xrr_player_sync.h"
#include "xrr_npc_lock.h"
#include "xrr_zone_state_sync.h"
#include "Level.h"
#include "ai/stalker/ai_stalker.h"
#include "ai/trader/ai_trader.h"
#include "ai_object_location.h"
#include "Inventory.h"
#include "Actor.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "CustomMonster.h"
#include "InventoryOwner.h"
#include "InventoryBox.h"
#include "GameObject.h"
#include "ai/crow/ai_crow.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "../../xrEngine/SkeletonMotions.h"
#include <algorithm>
#include <cstring>

extern bool g_xrr_trace_prop_sync;

// A-Life entity mirroring: host -> peer broadcasts and the engine seams that fire them.

static void send_entity_online(XrrNetManager* mgr, const PendingMirrorSpawn& e)
{
    XrrWriter w;
    e.write(w);
    mgr->send_rpc_all(XrrMsgType::ALIFE_ENTITY_ONLINE, w.buf);
}

void xrr_alife_send_entity_released(XrrNetManager* mgr, u32 host_id)
{
    xrr_npc_flags_forget(static_cast<u16>(host_id));
    XrrWriter w;
    w.w_u32(host_id);
    mgr->send_rpc_all(XrrMsgType::ENTITY_RELEASED, w.buf);
}

// NPC flags are kept, unlike on release: the host keeps the entity, and a
// re-online with default flags would strip e.g. a trader mirror's TRADER.
static void send_entity_offline(XrrNetManager* mgr, u32 host_id)
{
    if (mgr->get_player_manager()->peers().empty()) return;
    XrrWriter w;
    w.w_u32(host_id);
    // Bypasses the is_ready gate: a peer mid-rejoin may already hold this entity
    // from the (equally ungated) join snapshot.
    for (const auto& p : mgr->get_player_manager()->peers())
        mgr->send_rpc_to_conn(p.conn, XrrMsgType::ENTITY_OFFLINE, w.buf);
}

// id 0 names each machine's own actor, so the host actor travels as
// XRR_PARENT_HOST_ACTOR. Keyed on the id, not CurrentEntity(): possession can repoint that.
static u16 wire_killer_id(CGameObject* killer)
{
    if (!killer) return u16(-1);
    const u16 kid = static_cast<u16>(killer->ID());
    return (kid == 0) ? XRR_PARENT_HOST_ACTOR : kid;
}

// A peer has no mirror of its own avatar, so the killing peer gets XRR_ITEM_DEST_SELF.
// The position lets a peer holding the victim offline online the corpse where it fell.
static void send_npc_died(XrrNetManager* mgr, CGameObject* victim, u16 killer_id, u64 self_netid)
{
    const Fvector pos = victim->Position();
    auto build = [&](u16 kid)
    {
        XrrWriter w;
        w.w_u32(victim->ID());
        w.w_u16(kid);
        w.w_vec3(pos);
        w.w_u32(victim->ai_location().level_vertex_id());
        w.w_u16(victim->ai_location().game_vertex_id());
        return w.buf;
    };

    if (!self_netid)
    {
        mgr->send_rpc_all(XrrMsgType::NPC_DIED, build(killer_id));
        return;
    }

    const xr_vector<u8> self_buf  = build(XRR_ITEM_DEST_SELF);
    const xr_vector<u8> other_buf = build(killer_id);
    auto* pm = mgr->get_player_manager();
    for (const auto& p : pm->peers())
    {
        if (!pm->is_ready(p.netid)) continue;   // matches send_rpc_all's ready gate
        mgr->send_rpc_to_conn(p.conn, XrrMsgType::NPC_DIED,
                              p.netid == self_netid ? self_buf : other_buf);
    }
}

static void send_peer_npc_killed(XrrNetManager* mgr, u16 npc_id)
{
    if (mgr->is_host()) return;
    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_u16(npc_id);
    mgr->send_to_host_reliable(XrrMsgType::PEER_NPC_KILLED, w.buf);
}

void xrr_alife_send_artifact_paths(XrrNetManager* mgr)
{
    if (!mgr->is_host() || mgr->get_player_manager()->peers().empty()) return;
    lua_State* const L = mgr->lua_state();
    if (!L) return;

    if (!xrr_lua_collect_table(L, "xrr_collect_artifact_paths",
                               "xrr_alife_send_artifact_paths: xrr_collect_artifact_paths()"))
        return;

    int idx = 1;

    lua_rawgeti(L, -1, idx++);
    const u16 count = static_cast<u16>(lua_tointeger(L, -1));
    lua_pop(L, 1);

    XrrWriter w;
    w.w_u16(count);

    for (u16 i = 0; i < count; ++i)
        xrr_write_artifact_path_entry(L, idx, w);

    lua_pop(L, 1);  // result table

    mgr->send_rpc_all(XrrMsgType::JOIN_ARTIFACT_PATHS, w.buf);
}

void xrr_alife_send_npc_weapon_change(XrrNetManager* mgr, u32 host_id, pcstr section, u8 slot)
{
    XrrWriter w;
    w.w_u16(static_cast<u16>(host_id));
    w.w_str(section);
    w.w_u8(slot);
    mgr->ai_broadcast().queue_edge(XrrMsgType::ALIFE_NPC_WEAPON_CHANGE, w.buf);
}

// NPC script animation replication

void xrr_send_npc_script_anim(u16 npc_id, pcstr anim, u8 flags)
{
    XrrNetManager* nm = XrrNetManager::get();
    if (!nm || !nm->is_host() || !nm->is_session_active()) return;
    if (xrr_is_mirror_npc(npc_id)) return;   // covers player dummies (subset)
    if (!anim || !anim[0]) return;

    if ((flags & 0x01u) && g_pGameLevel)
    {
        CObject* obj = Level().Objects.net_Find(npc_id);
        auto* ka = obj ? smart_cast<IKinematicsAnimated*>(obj->Visual()) : nullptr;
        const MotionID m = ka ? ka->ID_Cycle_Safe(anim) : MotionID();
        if (m.valid() && !ka->LL_GetMotionDef(m)->StopAtEnd())
            flags |= XRR_SCRIPT_ANIM_LOOPED;
    }

    u8 name_len = static_cast<u8>(std::min(std::strlen(anim), size_t(255)));
    XrrWriter w;
    w.w_u16(npc_id);
    w.w_u8(flags);
    w.w_u8(name_len);
    w.w_raw(anim, name_len);
    nm->send_rpc_all(XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, w.buf);
}

void xrr_send_npc_script_anim_clear(u16 npc_id)
{
    XrrNetManager* nm = XrrNetManager::get();
    if (!nm || !nm->is_host() || !nm->is_session_active()) return;
    if (xrr_is_mirror_npc(npc_id)) return;

    XrrWriter w;
    w.w_u16(npc_id);
    w.w_u8(0xFFu);  // sentinel: clear all script animations
    w.w_u8(0u);
    nm->send_rpc_all(XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, w.buf);
}

// Fires from state_mgr_animation's {a=...}/{d=...} prop directives.
void xrr_on_npc_prop_attach(u16 owner_id, pcstr section, bool attached)
{
    if (!section || !section[0]) return;
    XrrNetManager* nm = XrrNetManager::get();
    if (!nm || !nm->is_host() || !nm->is_session_active()) return;
    if (xrr_is_mirror_npc(owner_id) || xrr_is_player_dummy(owner_id)) return;

    if (!g_pGameLevel) return;
    CObject* obj = Level().Objects.net_Find(owner_id);
    if (!obj) return;
    if (!smart_cast<CAI_Stalker*>(obj)) return;

    // ALIFE_NPC_SCRIPT_ANIM sentinels: flags 0xFE = attach prop, 0xFD = detach;
    // `name` carries the prop section.
    u8 name_len = static_cast<u8>(std::min(std::strlen(section), size_t(255)));
    XrrWriter w;
    w.w_u16(owner_id);
    w.w_u8(attached ? 0xFEu : 0xFDu);
    w.w_u8(name_len);
    w.w_raw(section, name_len);
    if (g_xrr_trace_prop_sync)
        Msg("[xrRazom][prop] HOST send npc=%u sec=%s %s", owner_id, section,
            attached ? "ATTACH" : "DETACH");
    nm->send_rpc_all(XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, w.buf);
}

void xrr_on_object_net_spawn(CGameObject* obj)
{
    if (!obj) return;

    // A spawn on a destroyed-objects id means the id was recycled; prune before
    // any session gate so a late joiner's replay never sees the stale entry.
    xrr_destroyed_prune(obj->ID());

    // CActor::net_Spawn assigns g_actor before this seam. Ahead of the session
    // gate: the wounded debug gate arms the feature solo too.
    if (obj == static_cast<CGameObject*>(g_actor))
        xrr_wounded_on_local_actor_spawn();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Mirrors spawn flCanSave=FALSE on the SE; net_Spawn copies it into the cached
    // server flags CGrenade::Useful reads live. Only the cache is repaired: saves read the SE.
    // Held items too: a later drop does not re-run net_Spawn.
    if (!mgr->is_host() && smart_cast<CInventoryItem*>(obj)
        && !obj->TestServerFlag(CSE_ALifeObject::flCanSave))
        obj->SetServerFlag(CSE_ALifeObject::flCanSave, TRUE);

    // Zone state can arrive before its object: the join bulk races the seed's world-create apply.
    if (!mgr->is_host())
    {
        XrrZoneStateSync::apply_pending(obj);
        mgr->mirrors().on_mirror_net_spawn(obj->ID());
    }

    if (!mgr->is_host()) return;

    // Before the CActor bail below: the dummy is CActor-derived (CXrrPeerAvatar).
    {
        const u16 dummy_id = obj->ID();
        const bool is_dummy =
            mgr->dummies().is_dummy(dummy_id) ||
            std::strncmp(obj->cNameSect().c_str(), "stalker_xrr_proxy", 17) == 0 ||
            std::strcmp(obj->cNameSect().c_str(), "xrr_avatar") == 0;

        if (is_dummy)
        {
            const u64 owner_netid = mgr->dummies().peer_netid(dummy_id);
            if (owner_netid != 0)
            {
                if (auto* iown = smart_cast<CInventoryOwner*>(obj))
                {
                    pcstr weapon_sec  = "";
                    if (PIItem item = iown->inventory().ActiveItem())
                        weapon_sec = item->object().cNameSect().c_str();
                    const u8 active_slot = static_cast<u8>(iown->inventory().GetActiveSlot());
                    pcstr visual_name = obj->cNameVisual().c_str();
                    pcstr char_name   = "";
                    if (const CALifeSimulator* alife = ai().get_alife())
                    {
                        CSE_Abstract* se = alife->objects().object(dummy_id, true);
                        if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                            char_name = trader->m_character_name_str.c_str();
                    }
                    PendingMirrorSpawn e;
                    e.host_id       = dummy_id;
                    e.section       = xrr_wire_str(obj->cNameSect().c_str());
                    e.pos           = obj->Position();
                    e.yaw           = xrr_spawn_body_yaw(obj);
                    e.gvid          = obj->ai_location().game_vertex_id();
                    e.lvid          = obj->ai_location().level_vertex_id();
                    e.alive         = 1;
                    e.weap_sec      = xrr_wire_str(weapon_sec);
                    e.weap_slot     = active_slot;
                    e.visual        = xrr_wire_str(visual_name);
                    e.char_name     = xrr_wire_str(char_name);
                    e.body_state    = 1;
                    e.mental_state  = 1;
                    e.movement_type = 2;
                    e.planner_state = XRR_PLANNER_PLAYER_DUMMY;
                    e.owner_netid   = owner_netid;
                    send_entity_online(mgr, e);
                }
            }

            u8        qslot = 0;
            xr_string qsec;
            if (mgr->dummies().consume_proxy_weapon(dummy_id, qslot, qsec))
                mgr->mirrors().ensure_weapon(dummy_id, qslot, qsec.c_str());
            return;
        }
    }

    if (smart_cast<CActor*>(obj)) return;

    // A crow is a CEntity, not a CCustomMonster, yet mirrors as an entity.
    if (CAI_Crow* crow = smart_cast<CAI_Crow*>(obj))
    {
        PendingMirrorSpawn e;
        e.host_id = obj->ID();
        e.section = xrr_wire_str(obj->cNameSect().c_str());
        e.pos     = obj->Position();
        e.yaw     = xrr_spawn_body_yaw(obj);
        e.gvid    = crow->ai_location().game_vertex_id();
        e.lvid    = crow->ai_location().level_vertex_id();
        e.alive   = crow->g_Alive() ? 1 : 0;
        send_entity_online(mgr, e);
        return;
    }

    // Box loot generates lazily on open, racing a peer's first CONTAINER_OPEN.
    // Queued, not generated here: never spawn children inside net_Spawn.
    if (smart_cast<CInventoryBox*>(obj))
        xrr_mark_box_pending_loot(obj->ID());

    // Both channels filter by SE type; only the matching one emits.
    if (!smart_cast<CCustomMonster*>(obj))
    {
        xrr_on_world_item_online(obj->ID());
        xrr_on_world_object_online(obj->ID());
        // A static trader is seeded like a stalker: its item facts land only on
        // items the peer already has.
        if (smart_cast<CAI_Trader*>(obj))
            xrr_schedule_npc_snapshot(obj->ID());
        return;
    }
    CCustomMonster* mon = smart_cast<CCustomMonster*>(obj);

    const u16 host_id = obj->ID();

    mgr->ai_broadcast().add_alive_npc(static_cast<u32>(host_id));

    PendingMirrorSpawn e;
    // Derived-class spawn work and the script binder run after this seam: no pose yet.
    xrr_fill_creature_record(e, mon, /*pose_observable=*/false);
    send_entity_online(mgr, e);

    // The join snapshot covered only NPCs online at join, and this one's items are
    // not online yet inside net_Spawn; the scheduled snapshot sends them later.
    if (smart_cast<CAI_Stalker*>(obj))
    {
        xrr_schedule_npc_snapshot(host_id);
        // Same gap for goodwill: RELATION_SYNC covered only then-online stalkers.
        xrr_send_npc_goodwill_on_online(host_id);
    }
}

// ENTITY_OFFLINE is explicit: save-load and transitions offline entities inside
// the bubble, where peer-side distance offlining would strand a frozen mirror.
void xrr_on_alife_npc_offline(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    if (mgr->dummies().is_dummy_local(id)) return;

    if (!g_pGameLevel) return;
    CObject* obj = Level().Objects.net_Find(id);
    if (!obj) return;
    if (!smart_cast<CCustomMonster*>(obj) && !smart_cast<CAI_Crow*>(obj)) return;

    mgr->ai_broadcast().prune_entity(static_cast<u32>(id));
    send_entity_offline(mgr, static_cast<u32>(id));
}

// STATIC_RELEASED entries carry the section so a stale id can't kill an unrelated
// successor. Cleared at session end and host save-load, not on a level change.

static xr_vector<std::pair<u16, xr_string>> s_released_statics;

void xrr_released_statics_clear() { s_released_statics.clear(); }

static void xrr_broadcast_static_released(u16 id, pcstr section)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;

    s_released_statics.emplace_back(id, xr_string(section));

    if (!mgr->has_active_peers()) return;
    XrrWriter w;
    w.w_u16(1);
    w.w_u16(id);
    w.w_str(section);
    mgr->send_rpc_all(XrrMsgType::STATIC_RELEASED, w.buf);
    Msg("[xrRazom][idspace] STATIC_RELEASED: id=%u section=%s", u32(id), section);
}

void xrr_send_join_released_statics(HSteamNetConnection conn, u64 netid)
{
    if (s_released_statics.empty()) return;
    XrrWriter w;
    w.w_u16(static_cast<u16>(s_released_statics.size()));
    for (const auto& e : s_released_statics)
    {
        w.w_u16(e.first);
        w.w_str(e.second.c_str());
    }
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::STATIC_RELEASED, w.buf);
    Msg("[xrRazom][idspace] join replay: %u released statics -> peer %llu",
        (u32)s_released_statics.size(), netid);
}

// STATIC_LIVE_SET covers statics released before the session: the peer releases
// those missing from this bitset. Keyed on m_tSpawnID, so ids never need a fingerprint.

u32 xrr_build_static_live_bitset(xr_vector<u8>& out_bits, u32& out_live)
{
    out_bits.clear();
    out_live = 0;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return 0;

    const auto& objs = alife->objects().objects();
    u32 max_sid = 0, live = 0;
    for (const auto& kv : objs)
    {
        CSE_ALifeDynamicObject* o = kv.second;
        if (!o || o->m_tSpawnID == ALife::_SPAWN_ID(-1)) continue;
        const u32 sid = static_cast<u32>(o->m_tSpawnID);
        if (sid > max_sid) max_sid = sid;
        ++live;
    }
    if (!live) return 0;   // degenerate host state — never reconcile against an empty set

    const u32 bit_count = max_sid + 1;
    out_bits.assign((bit_count + 7) / 8, 0);
    for (const auto& kv : objs)
    {
        CSE_ALifeDynamicObject* o = kv.second;
        if (!o || o->m_tSpawnID == ALife::_SPAWN_ID(-1)) continue;
        const u32 sid = static_cast<u32>(o->m_tSpawnID);
        out_bits[sid >> 3] |= static_cast<u8>(1u << (sid & 7));
    }
    out_live = live;
    return bit_count;
}

void xrr_send_static_live_set(HSteamNetConnection conn, u64 netid)
{
    xr_vector<u8> bits;
    u32 live = 0;
    const u32 bit_count = xrr_build_static_live_bitset(bits, live);
    if (!bit_count) return;

    XrrWriter w;
    w.w_u32(bit_count);
    w.buf.insert(w.buf.end(), bits.begin(), bits.end());
    XrrRpcDispatcher::send_reliable(conn, XrrMsgType::STATIC_LIVE_SET, w.buf);
    Msg("[xrRazom][idspace] STATIC_LIVE_SET: %u live spawn ids (bitset %u bytes) -> peer %llu",
        live, static_cast<u32>(bits.size()), netid);
}

// Runs at world-create and as the Phase-B catch-up. Releases are synchronous so the
// join sweeps queued behind it on the same stream see a settled registry.
void xrr_apply_static_live_set(const u8* bits, u32 bit_count, const char* site)
{
    if (!bits || !bit_count) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // Collected first: each release mutates the registry being walked.
    // out_of_range > 0 means the two installs' world files differ.
    xr_vector<u16> ghosts;
    u32 out_of_range = 0;
    for (const auto& kv : alife->objects().objects())
    {
        CSE_ALifeDynamicObject* o = kv.second;
        if (!o) continue;
        if (o->m_tSpawnID == ALife::_SPAWN_ID(-1)) continue;   // runtime mint
        if (o->cast_creature_abstract()) continue;             // creatures: own channels
        const u32 sid = static_cast<u32>(o->m_tSpawnID);
        if (sid >= bit_count) ++out_of_range;
        const bool host_has = sid < bit_count
            && (bits[sid >> 3] & (1u << (sid & 7))) != 0;
        if (!host_has)
            ghosts.push_back(static_cast<u16>(o->ID));
    }

    u32 released = 0, online_released = 0;
    for (u16 id : ghosts)
    {
        // A released ghost box may already have taken its ghost children with it.
        CSE_Abstract* g = alife->objects().object(id, true);
        if (!g) continue;

        // XRR_DIAG: an ONLINE ghost's id frees at once but its client object dies a
        // frame later, so the queued destroy can land on whatever adopted the id.
        const bool live = (g_pGameLevel && Level().Objects.net_Find(id) != nullptr);
        if (live)
        {
            ++online_released;
            if (online_released <= 64)
                Msg("[xrRazom][idspace]   ghost ONLINE: id=%u spawn_id=%d %s parent=%u",
                    u32(id), int(g->m_tSpawnID), g->s_name.c_str(), u32(g->ID_Parent));
        }
        else if (released - online_released < 8)
        {
            Msg("[xrRazom][idspace]   ghost offline: id=%u spawn_id=%d %s parent=%u",
                u32(id), int(g->m_tSpawnID), g->s_name.c_str(), u32(g->ID_Parent));
        }

        xrr_diag_note_released_id(id, live);   // XRR_DIAG: arms the adopt-side tap
        xrr_release_entity(id);
        ++released;
    }
    Msg("[xrRazom][idspace] static live set (%s): released %u ghost statics "
        "(%u ONLINE / %u offline, %u candidates, %u beyond host bitset, host set %u bits)",
        site, released, online_released, released - online_released,
        static_cast<u32>(ghosts.size()), out_of_range, bit_count);

    // [spawn] children mint with m_tSpawnID=-1, invisible to the reconcile above, and
    // squat ids the host recycled. Never authoritative here; CONTAINER_OPEN refills them.
    xr_vector<u16> children;
    for (const auto& kv : alife->objects().objects())
    {
        CSE_ALifeDynamicObject* o = kv.second;
        if (!o) continue;
        if (o->m_tSpawnID != ALife::_SPAWN_ID(-1)) continue;   // registry static: handled above
        if (o->ID_Parent == ALife::_OBJECT_ID(-1)) continue;   // free-standing
        if (o->cast_creature_abstract()) continue;
        // Replicated container content spawns flCanSave=FALSE; all.spawn residue does not.
        if (!o->can_save()) continue;
        CSE_ALifeDynamicObject* p = alife->objects().object(o->ID_Parent, true);
        if (!p) continue;
        if (p->m_tSpawnID == ALife::_SPAWN_ID(-1)) continue;   // runtime parent (stash, ...)
        if (p->cast_creature_abstract()) continue;             // actor/avatar/NPC inventory
        children.push_back(o->ID);
    }

    u32 swept = 0, swept_online = 0;
    for (u16 id : children)
    {
        CSE_Abstract* c = alife->objects().object(id, true);
        if (!c) continue;

        const bool live = (g_pGameLevel && Level().Objects.net_Find(id) != nullptr);
        if (swept < 32)
            Msg("[xrRazom][idspace]   swept child: id=%u %s parent=%u%s",
                u32(id), c->s_name.c_str(), u32(c->ID_Parent), live ? " (ONLINE)" : "");

        xrr_diag_note_released_id(id, live);   // XRR_DIAG: arms the adopt-side tap
        xrr_release_entity(id);
        ++swept;
        if (live) ++swept_online;
    }
    if (!children.empty())
        Msg("[xrRazom][idspace] static live set (%s): swept %u [spawn]-children of live statics "
            "(%u ONLINE, %u candidates)",
            site, swept, swept_online, static_cast<u32>(children.size()));
}

void xrr_handle_static_live_set(XrrReader& rd)
{
    const u32 bit_count  = rd.r_u32();
    // 64-bit math: bit_count near UINT_MAX would wrap (bit_count+7)/8 to a
    // tiny byte_count and defeat the length guard.
    const u64 byte_count = (static_cast<u64>(bit_count) + 7) / 8;
    if (!rd.good() || static_cast<u64>(rd.end - rd.p) < byte_count)
    {
        Msg("![xrRazom][idspace] STATIC_LIVE_SET: malformed payload — ignored");
        return;
    }
    xrr_apply_static_live_set(rd.p, bit_count, "catch-up");
}

// The LOAD_LEVEL bitset is stashed because the RPC buffer is transient; swept at
// world-create, dropped at session end and on a LOAD_LEVEL that builds no world.

static xr_vector<u8> s_static_live_stash;
static u32           s_static_live_stash_bits = 0;

void xrr_peer_stash_static_live_set(const u8* bits, u32 bit_count)
{
    // bit_count 0 (a save-load DETACH) still overwrites: the previous stash
    // describes a world the host is discarding.
    s_static_live_stash.assign(bits, bits + (bit_count + 7) / 8);
    s_static_live_stash_bits = bit_count;
    if (bit_count)
        Msg("[xrRazom][idspace] static live set: %u bits stashed from LOAD_LEVEL — "
            "swept at world-create", bit_count);
}

void xrr_peer_apply_static_live_set()
{
    if (!s_static_live_stash_bits) return;
    xr_vector<u8> bits;
    bits.swap(s_static_live_stash);
    const u32 bit_count = s_static_live_stash_bits;
    s_static_live_stash_bits = 0;

    // Hundreds of releases, each running the Lua unregister chain inside the load screen.
    CTimer t;
    t.Start();
    xrr_apply_static_live_set(bits.data(), bit_count, "world-create");
    Msg("[xrRazom][idspace] static live set: world-create sweep took %u ms",
        t.GetElapsed_ms());
}

void xrr_peer_drop_static_live_set()
{
    if (s_static_live_stash_bits)
        Msg("[xrRazom][idspace] static live set: stash dropped unapplied");
    s_static_live_stash.clear();
    s_static_live_stash_bits = 0;
}

void xrr_handle_static_released(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    if (!ai().get_alife()) return;

    u16 applied = 0;
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const u16 id = rd.r_u16();
        XrrStrView section = rd.r_str();

        // Before the presence test: a seed fixture waits for retry precisely because it
        // has no local entity yet, and the retry would resurrect it.
        xrr::worldseed::forget_pending_retry(id);
        xrr::worldseed::forget_pending_mutation(id);
        XrrZoneStateSync::forget(id);

        CSE_Abstract* se = ai().alife().objects().object(id, true);
        if (!se) continue;
        if (0 != std::strncmp(se->s_name.c_str(), section.ptr, section.len)
            || se->s_name.size() != section.len)
        {
            Msg("![xrRazom][idspace] STATIC_RELEASED id=%u section mismatch (local=%s wire=%.*s) — skipped",
                u32(id), se->s_name.c_str(), (int)section.len, section.ptr);
            continue;
        }
        xrr_release_entity(id);
        ++applied;
    }
    if (count > 1 || applied)
        Msg("[xrRazom][idspace] STATIC_RELEASED: %u/%u applied", applied, count);
}

// ENTITY_RELEASED also invalidates everything queued against the id, ahead of any
// re-mint. Takes the SE, not the id, so the creature test works offline.
void xrr_on_alife_entity_release(class CSE_Abstract* se)
{
    if (!se) return;
    XrrNetManager* mgr = XrrNetManager::get();

    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    // An offline release never reaches Process_event_destroy's forget. Before the
    // level-unload guard: a recycled id must not inherit the suppression.
    xrr_world_seed_forget(static_cast<u16>(se->ID));

    // g_pGameLevel goes null first in level unload; skip that release flood.
    if (!g_pGameLevel) return;

    // Other non-creatures have their own channels. Seed fixtures can't use
    // WORLD_OBJECT_REMOVE: peers ignore it for seed-owned copies, and most fixture
    // classes have no remove message at all.
    if (!se->cast_creature_abstract())
    {
        if (se->m_tSpawnID != ALife::_SPAWN_ID(-1) || xrr_is_static_world_seed_se(se))
            xrr_broadcast_static_released(static_cast<u16>(se->ID), se->s_name.c_str());
        return;
    }

    const u16 id = static_cast<u16>(se->ID);
    if (mgr->dummies().is_dummy_local(id)) return;   // proxy teardown owns dummy release

    mgr->ai_broadcast().prune_entity(static_cast<u32>(id));
    mgr->corpse_broadcast().on_object_removed(static_cast<u16>(id));
    xrr_alife_send_entity_released(mgr, static_cast<u32>(id));
}

void xrr_on_entity_die(CGameObject* victim, CGameObject* killer)
{
    if (!victim) return;
    xrr_wounded_notify_death(victim);
    if (smart_cast<CActor*>(victim))
    {
        // Avatars are CActor too; only the local player's death goes out.
        if (victim == static_cast<CGameObject*>(g_actor))
            xrr_player_sync_on_local_death(XrrNetManager::get());
        return;
    }

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    mgr->phys_broadcast().on_object_destroyed(victim->ID());

    XrrPdaSync::on_entity_died(victim->ID());

    if (mgr->is_host())
    {
        Msg("[xrRazom] xrr_on_entity_die HOST: id=%u section=%s",
            victim->ID(), victim->cNameSect().c_str());

        mgr->ai_broadcast().prune_entity(static_cast<u32>(victim->ID()));

        // A dummy's death rides PLAYER_DIED; NPC_DIED too would Die() it twice on peers.
        if (mgr->dummies().is_dummy_local(victim->ID())) return;

        // An avatar killer is the one case the recipient cannot address itself.
        const u16 kid = killer ? static_cast<u16>(killer->ID()) : u16(-1);
        const u64 self_netid = (killer && mgr->dummies().is_dummy_local(kid))
                               ? mgr->dummies().peer_netid(kid) : 0;
        send_npc_died(mgr, victim, wire_killer_id(killer), self_netid);

        // Safe before the ragdoll shell is active: the tick re-validates.
        mgr->corpse_broadcast().register_corpse(victim->ID());
        return;
    }

    // A mirror that died locally. No echo: a host-driven death calls move_to_dead()
    // before Die(), so is_mirror() is already false for it.
    if (!mgr->mirrors().is_mirror(victim->ID())) return;
    if (mgr->dummies().is_dummy_local(victim->ID())) return;   // avatar death is PLAYER_DIED
    send_peer_npc_killed(mgr, victim->ID());
}

// CAI_Crow is not a CEntityAlive, so xrr_on_entity_die never fires for it.
void xrr_on_crow_die(CGameObject* crow)
{
    if (!crow) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    if (mgr->is_host())
    {
        // No killer: CAI_Crow::Die's caller is not on this seam, and nothing reads it.
        send_npc_died(mgr, crow, u16(-1), 0);
    }
    else
    {
        if (!mgr->mirrors().is_mirror(crow->ID())) return;

        // Corpse set first, so the host's NPC_DIED neither re-fires Die() nor echoes.
        mgr->mirrors().move_to_dead(crow->ID());
        send_peer_npc_killed(mgr, crow->ID());
    }
}
