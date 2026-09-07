#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "xrr_alife_send.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"   // xrr_lua_collect_table (artifact-path collector)
#include "../core/xrr_engine_bridge.h"
#include "xrr_pda_sync.h"
#include "xrr_container_sync.h"
#include "xrr_world_items.h"
#include "xrr_mirror_map.h"       // adopt probe + released-id diag
#include "xrr_world_objects.h"
#include "xrr_world_seed.h"        // xrr_is_static_world_seed_se (STATIC_RELEASED widening)
#include "xrr_destroyable_sync.h"  // xrr_destroyed_prune (id-recycle guard); released-statics decls
#include "xrr_entity_release.h"    // xrr_release_entity (STATIC_RELEASED peer apply)
#include "xrr_relation_sync.h"     // xrr_send_npc_goodwill_on_online (crosshair parity)
#include "xrr_wounded.h"           // wounded cleanup on local-actor death
#include "../player/xrr_player_sync.h"  // xrr_player_sync_on_local_death (PLAYER_DIED)
#include "xrr_npc_lock.h"          // xrr_npc_flags_get/_forget (NPC_FLAGS)
#include "xrr_zone_state_sync.h"   // ZONE_STATE cache: spawn apply + release purge
#include "Level.h"
#include "ai/stalker/ai_stalker.h"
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
#include "ai/monsters/basemonster/base_monster.h"
#include "ai/monsters/control_animation_base.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/crow/ai_crow.h"
#include "../ai/xrr_ai_flags.h"
#include <algorithm>
#include <cstring>

// Defined in xrr_mirror_prop.cpp; gates per-attach diagnostic Msg lines.
extern bool g_xrr_trace_prop_sync;

// ── A-Life entity mirroring: host → peer broadcasts ───────────────────────────
// Runtime deltas (entity online/released, NPC died, weapon change), Layer-3
// script anim replication, and engine-side bridges (net_Spawn / Die) that
// gate when these fire. Bulk-accumulator state and methods live in
// sync/xrr_online_bulk.{h,cpp}.

static void send_entity_online(XrrNetManager* mgr, u32 host_id, pcstr section,
                               float x, float y, float z, float yaw, u16 gvid, u32 lvid, u8 alive,
                               pcstr weapon_section, u8 active_slot,
                               pcstr visual_name, pcstr character_name,
                               u8 body_state, u8 mental_state, u8 movement_type,
                               u8 flags, u8 planner_state, u8 invulnerable = 0,
                               u64 owner_netid = 0, pcstr community = "")
{
    XrrWriter w;
    w.w_u32(host_id);
    w.w_str(section);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
    w.w_f32(yaw);   // body yaw, rotateY convention (same as the AI bulk's AI_YAW)
    w.w_u16(gvid);
    w.w_u32(lvid);
    w.w_u8(alive);
    w.w_str(weapon_section);
    w.w_u8(active_slot);
    w.w_str(visual_name);
    w.w_str(character_name);
    // Initial AI state
    w.w_u8(body_state);
    w.w_u8(mental_state);
    w.w_u8(movement_type);
    w.w_u8(flags);
    w.w_u8(planner_state);
    w.w_u8(invulnerable);
    // Owner netid — non-zero only for player-dummy entries (planner_state == 254).
    w.w_u64(owner_netid);
    // Live community for stalker NPCs ("" elsewhere) — see OnlineBulkAccumulator.
    w.w_str(community);
    // Current capability flags (talkable / trader); flips after this ride
    // NPC_FLAGS edges.
    w.w_u8(xrr_npc_flags_get(static_cast<u16>(host_id)));
    mgr->send_rpc_all(XrrMsgType::ALIFE_ENTITY_ONLINE, w.buf);
}

void xrr_alife_send_entity_released(XrrNetManager* mgr, u32 host_id)
{
    xrr_npc_flags_forget(static_cast<u16>(host_id));
    XrrWriter w;
    w.w_u32(host_id);
    mgr->send_rpc_all(XrrMsgType::ENTITY_RELEASED, w.buf);
}

// Flags are NOT forgotten here, unlike the released path: the host keeps the entity,
// so a re-online carrying defaults would overwrite the peer's still-correct copy —
// that is how a trader mirror loses TRADER.
static void send_entity_offline(XrrNetManager* mgr, u32 host_id)
{
    if (mgr->get_player_manager()->peers().empty()) return;
    XrrWriter w;
    w.w_u32(host_id);
    // Same wire as the released path but UNGATED, so it reaches a peer still
    // mid-rejoin: the is_ready gate drops it in exactly the window where a transition
    // offlines an entity that already rode the (equally ungated) join snapshot. The
    // peer then offlines the live mirror or cancels an undrained snapshot spawn.
    for (const auto& p : mgr->get_player_manager()->peers())
        mgr->send_rpc_to_conn(p.conn, XrrMsgType::ENTITY_OFFLINE, w.buf);
}

// The killer as the PEER must address it. Mirrors and avatars wear a shared id,
// but the host's own actor does not: id 0 is RELATIVE, naming each machine's own
// actor, so it travels as XRR_PARENT_HOST_ACTOR like every other host-actor
// reference on the wire. u16(-1) means the engine had no killer.
static u16 wire_killer_id(CGameObject* killer)
{
    if (!killer) return u16(-1);
    const u16 kid = static_cast<u16>(killer->ID());
    // Keyed on the id, not on CurrentEntity(): possession paths can point that
    // elsewhere, and every other host-actor encoding in the layer keys on 0.
    return (kid == 0) ? XRR_PARENT_HOST_ACTOR : kid;
}

// A peer has no mirror of its OWN avatar, so the killing peer cannot resolve the
// id everyone else uses — it gets XRR_ITEM_DEST_SELF and maps it to its own
// actor. Same per-recipient rewrite ITEM_MOVE does for a gift destination.
static void send_npc_died(XrrNetManager* mgr, u32 host_id, u16 killer_id, u64 self_netid)
{
    auto build = [&](u16 kid)
    {
        XrrWriter w;
        w.w_u32(host_id);
        w.w_u16(kid);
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
    w.w_u64(mgr->get_my_snetid());  // sender netid → host resolves peer's proxy for kill attribution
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
    {
        lua_rawgeti(L, -1, idx++);
        w.w_u32(static_cast<u32>(lua_tointeger(L, -1)));
        lua_pop(L, 1);

        lua_rawgeti(L, -1, idx++);
        const char* path = lua_tostring(L, -1);
        w.w_str(path ? path : "");
        lua_pop(L, 1);

        lua_rawgeti(L, -1, idx++);
        w.w_u16(static_cast<u16>(lua_tointeger(L, -1)));
        lua_pop(L, 1);

        lua_rawgeti(L, -1, idx++);
        w.w_f32(static_cast<float>(lua_tonumber(L, -1)));
        lua_pop(L, 1);

        lua_rawgeti(L, -1, idx++);
        w.w_f32(static_cast<float>(lua_tonumber(L, -1)));
        lua_pop(L, 1);
    }

    lua_pop(L, 1);  // result table

    mgr->send_rpc_all(XrrMsgType::JOIN_ARTIFACT_PATHS, w.buf);
}

void xrr_alife_send_npc_weapon_change(XrrNetManager* mgr, u32 host_id, pcstr section, u8 slot)
{
    XrrWriter w;
    w.w_u16(static_cast<u16>(host_id));
    w.w_str(section);
    w.w_u8(slot);
    // NPC_EDGE_BATCH (audit item 11): coalesced with MONSTER_CONTROL_EDGE /
    // STALKER_PLANNER_EDGE instead of its own per-change reliable send.
    mgr->ai_broadcast().queue_edge(XrrMsgType::ALIFE_NPC_WEAPON_CHANGE, w.buf);
}

// ── Layer 3: NPC script animation replication ────────────────────────────────

// Engine-bridge: self-gating entry points for the script-anim wire. Gated on
// host + active session so SOLO play never broadcasts. Mirror/dummy filtering
// lives here so call sites carry no session logic.

void xrr_send_npc_script_anim(u16 npc_id, pcstr anim, u8 flags)
{
    XrrNetManager* nm = XrrNetManager::get();
    if (!nm || !nm->is_host() || !nm->is_session_active()) return;
    if (xrr_is_mirror_npc(npc_id)) return;   // covers player dummies (subset)
    if (!anim || !anim[0]) return;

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
    w.w_u8(0u);     // name_len = 0
    nm->send_rpc_all(XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, w.buf);
}

// Engine-bridge: called from CScriptGameObject::enable_attachable_item when
// state_mgr_animation's {a=...}/{d=...} directive runs.  Host-only.  Filters
// out actor-owned items (player anims handled by PEER_ANIM/PLAYER_EQUIPPED) and
// mirror-NPC-owned items (peer-side loopback prevention).
void xrr_on_npc_prop_attach(u16 owner_id, pcstr section, bool attached)
{
    if (!section || !section[0]) return;
    XrrNetManager* nm = XrrNetManager::get();
    // Session gate (not just is_host): SOLO must not broadcast — see
    // xrr_send_npc_script_anim above.
    if (!nm || !nm->is_host() || !nm->is_session_active()) return;
    if (xrr_is_mirror_npc(owner_id) || xrr_is_player_dummy(owner_id)) return;

    // Resolve owner — must be an online stalker NPC (not actor, not monster
    // — only stalkers go through state_mgr_animation's prop directives).
    if (!g_pGameLevel) return;
    CObject* obj = Level().Objects.net_Find(owner_id);
    if (!obj) return;
    if (!smart_cast<CAI_Stalker*>(obj)) return;

    // Reuses the ALIFE_NPC_SCRIPT_ANIM wire shape with sentinel flags so the
    // peer's existing reader path handles prop attach/detach via the same
    // dispatch branch as regular script anims. flags=0xFE = attach prop,
    // 0xFD = detach; the `name` field carries the prop section.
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

// ── Engine bridge: object came online ─────────────────────────────────────────
// Replaces RegisterScriptCallback("game_object_on_net_spawn", on_entity_net_spawn)
// from xrr_net_server.script. Three filtering paths:
//   1. queued proxy weapon → equip via ensure_mirror_weapon, do not broadcast
//   2. peer-proxy stalker  → already known to the peer, do not broadcast
//   3. real NPC / monster  → broadcast ALIFE_ENTITY_ONLINE so peers mirror

void xrr_on_object_net_spawn(CGameObject* obj)
{
    if (!obj) return;

    // A spawn on an id present in the destroyed-objects set means the engine
    // recycled that id — the set entry no longer describes this object. Prune
    // before any session gating so the stale entry can't reach a late joiner's
    // JOIN_DESTROYED_OBJECTS replay. (Destroyed DestroyablePhysicsObjects and
    // exploded explosives release their CSE, freeing the id for re-mint.)
    xrr_destroyed_prune(obj->ID());

    // The LOCAL actor was just (re)created — CActor::net_Spawn assigns g_actor
    // before it reaches this seam. Before any session gating: the debug gate
    // arms the feature solo too, and a save load leaves the session live.
    if (obj == static_cast<CGameObject*>(g_actor))
        xrr_wounded_on_local_actor_spawn();

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    // Peer: world mirrors spawn flCanSave=FALSE on the SE for save exclusion,
    // but net_Spawn copies that into the CObject's m_server_flags cache — whose
    // flCanSave bit CGrenade::Useful reads live for pickup gating and
    // grenade-danger reactions. Repair the cached bit so ground mirrors behave
    // like vanilla items; the save writer reads the SE, never this cache.
    // Narrowed to inventory items because Useful is its only live consumer, and
    // not gated on H_Parent() because writing a held item's cache is harmless.
    if (!mgr->is_host() && smart_cast<CInventoryItem*>(obj)
        && !obj->TestServerFlag(CSE_ALifeObject::flCanSave))
        obj->SetServerFlag(CSE_ALifeObject::flCanSave, TRUE);

    // Peer: pin an item the host declared static, here rather than from a
    // deferred queue — this runs inside net_Spawn, so the shell is fixed before
    // the physics world ever steps it. Anything later is a race with gravity.
    if (!mgr->is_host())
        xrr_apply_item_spawn_fixed(obj);

    // Peer: a zone whose host state arrived before the peer had the object —
    // the join bulk races the seed's world-create apply. Cheap: the cache is
    // empty outside that window and the lookup is by id, before any cast.
    if (!mgr->is_host())
        XrrZoneStateSync::apply_pending(obj);

    if (!mgr->is_host()) return;

    // Player-dummy proxy came online on host — handled BEFORE the CActor bail
    // and the CCustomMonster routing below: the dummy is CActor-derived
    // (CXrrPeerAvatar), which the actor check would
    // silently drop (peers would never spawn the avatar's mirror) and the
    // non-monster branch would misroute into the world-item channels.
    // Broadcast ALIFE_ENTITY_ONLINE with PLANNER_PLAYER_DUMMY + owner_netid so
    // each peer spawns a mirror keyed to the correct peer. The receiving peer
    // skips entries whose owner_netid matches its own snetid (self-mirror guard).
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
                    const Fvector& pos = obj->Position();
                    send_entity_online(mgr,
                        dummy_id, obj->cNameSect().c_str(),
                        pos.x, pos.y, pos.z, xrr_spawn_body_yaw(obj),
                        obj->ai_location().game_vertex_id(),
                        obj->ai_location().level_vertex_id(),
                        /*alive=*/1,
                        weapon_sec, active_slot,
                        visual_name, char_name,
                        /*body*/1, /*mental*/1, /*movement*/2,
                        /*flags*/0, /*planner_state*/254,
                        /*invulnerable*/0, owner_netid);
                }
            }

            // Queued initial weapon equip.
            u8        qslot = 0;
            xr_string qsec;
            if (mgr->dummies().consume_proxy_weapon(dummy_id, qslot, qsec))
                mgr->mirrors().ensure_weapon(dummy_id, qslot, qsec.c_str());
            return;
        }
    }

    if (smart_cast<CActor*>(obj)) return;

    // Crows: CEntity, not CCustomMonster — broadcast as entity, not world item.
    if (CAI_Crow* crow = smart_cast<CAI_Crow*>(obj))
    {
        // The crow's own location, like every other entity here — the host
        // actor's would file the mirror under a vertex that has nothing to do
        // with where the bird is.
        const Fvector& pos = obj->Position();
        const u32 lvid = crow->ai_location().level_vertex_id();
        const u16 gvid = crow->ai_location().game_vertex_id();
        send_entity_online(mgr, obj->ID(), obj->cNameSect().c_str(),
                                     pos.x, pos.y, pos.z, xrr_spawn_body_yaw(obj),
                                     gvid, lvid, u8(crow->g_Alive() ? 1 : 0),
                                     "", 0, "", "", 0, 0, 0, 0, 0);
        return;
    }

    // Non-monsters: route through both world-item (items) and world-object
    // (non-item dynamic visuals — debris, lamps, generic phys props) channels.
    // Each filters by SE type so only the right channel emits.
    // Host: world treasure stashes (inventory boxes) generate their loot lazily
    // on open, which races a peer's first CONTAINER_OPEN. Queue the box when it
    // comes online so loot is pre-generated (drained next tick — never spawn
    // children inside net_Spawn) before anyone asks. Additive: the box still flows
    // through the world-item / world-object channels below unchanged.
    if (smart_cast<CInventoryBox*>(obj))
        xrr_mark_box_pending_loot(obj->ID());

    if (!smart_cast<CCustomMonster*>(obj))
    {
        xrr_on_world_item_online(obj->ID());
        xrr_on_world_object_online(obj->ID());
        return;
    }
    CCustomMonster* mon = smart_cast<CCustomMonster*>(obj);

    const u16 host_id = obj->ID();

    // Register host-local NPCs (stalkers + monsters) into the AI broadcast
    // scan registry.  Replaces the per-tick Level().Objects walk in
    // XrrAiBroadcast::on_host_tick — pruning is paired in xrr_on_entity_die's
    // prune_entity call.
    mgr->ai_broadcast().add_alive_npc(static_cast<u32>(host_id));

    // Regular NPC — collect data and broadcast.
    const Fvector& pos = mon->Position();
    u32 lvid = mon->ai_location().level_vertex_id();
    u16 gvid = mon->ai_location().game_vertex_id();

    pcstr section_name = obj->cNameSect().c_str();

    pcstr   weapon_sec  = "";
    u8      active_slot = 0;
    pcstr   visual_name = "";
    pcstr   char_name   = "";
    pcstr   community   = "";

    u8 flags = 0;

    if (CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(obj))
    {
        if (PIItem item = stalker->inventory().ActiveItem())
            weapon_sec = item->object().cNameSect().c_str();
        active_slot = static_cast<u8>(stalker->inventory().GetActiveSlot());
        visual_name = obj->cNameVisual().c_str();
        // LIVE community, not the section profile — a story faction swap
        // (agent-rescue join) must survive into the mirror.
        community   = *stalker->CharacterInfo().Community().id();

        if (const CALifeSimulator* alife = ai().get_alife())
        {
            CSE_Abstract* se = alife->objects().object(host_id, true);
            // Raw name key (string ID / "first:lname" pair), NOT the translated
            // m_character_name — the mirror-spawn apply TranslateName()s it, so
            // each peer resolves the name in its own locale.
            if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                char_name = trader->m_character_name_str.c_str();
        }
    }
    else if (auto* bm = smart_cast<CBaseMonster*>(obj))
    {
        if (bm->anim().is_attacking())
            flags |= FLAG_MONSTER_MELEE;
        if (auto* bs = smart_cast<CAI_Bloodsucker*>(bm))
        {
            auto vis = bs->get_visibility_state();
            if (vis == CAI_Bloodsucker::partial_visibility)
                flags |= FLAG_MONSTER_VIS_PARTIAL;
            else if (vis == CAI_Bloodsucker::no_visibility)
                flags |= FLAG_MONSTER_VIS_NONE;
        }
    }

    send_entity_online(mgr, host_id, section_name,
                                 pos.x, pos.y, pos.z, xrr_spawn_body_yaw(mon),
                                 gvid, lvid, u8(mon->g_Alive() ? 1 : 0),
                                 weapon_sec, active_slot,
                                 visual_name, char_name,
                                 /*body_state*/0, /*mental_state*/0, /*movement_type*/0,
                                 flags, /*planner_state*/0, /*invulnerable*/0,
                                 /*owner_netid*/0, community);

    // Runtime mirrors got no inventory while alive: EmitJoinSync phase 2 covers
    // only NPCs online at join. Schedule the same kind=Npc full-list snapshot for
    // this one — the drain broadcasts once its items materialize (they are not
    // online inside this net_Spawn).
    if (smart_cast<CAI_Stalker*>(obj))
    {
        xrr_schedule_npc_snapshot(host_id);
        // Same coverage gap for relations: the proxy-spawn RELATION_SYNC walked
        // only then-online stalkers, so push this one's npc→proxy goodwill now —
        // the peer's crosshair over the fresh mirror matches the host's attitude.
        xrr_send_npc_goodwill_on_online(host_id);
    }
}

// ── Engine bridge: a-life entity switched offline (host) ─────────────────────
// Counterpart to xrr_on_object_net_spawn, from CALifeSwitchManager::remove_online
// — with the per-player bubble, only once the entity has left EVERY player's
// radius. Stops the per-tick broadcast AND sends ENTITY_OFFLINE: leaving each
// peer to offline by distance fails on save-load / transition, where a-life
// offlines entities INSIDE the shared bubble and a host-driven mirror the peer
// cannot self-simulate strands as a frozen, unkillable orphan. The entity is NOT
// released — teardown is xrr_on_alife_entity_release.
void xrr_on_alife_npc_offline(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    if (mgr->dummies().is_dummy_local(id)) return;

    if (!g_pGameLevel) return;
    CObject* obj = Level().Objects.net_Find(id);
    if (!obj) return;
    if (!smart_cast<CCustomMonster*>(obj) && !smart_cast<CAI_Crow*>(obj)) return;

    // Stop the per-tick state broadcast for an entity that no longer has a live
    // CObject (paired with the add_alive_npc on the online edge).
    mgr->ai_broadcast().prune_entity(static_cast<u32>(id));

    // Offline the mirror on every peer (host-authoritative offline — see header note).
    send_entity_offline(mgr, static_cast<u32>(id));
}

// ── Engine bridge: a-life entity truly released (host) ───────────────────────
// From CALifeSimulatorBase::release — the REAL teardown, distinct from offline
// above, which keeps the entity. Creatures only, so item / physics /
// world-object releases keep their own channels. ENTITY_RELEASED has each peer
// drop the mirror's record and GE_DESTROY it, and doubles as the invalidation
// edge for everything queued against the id, riding the ordered stream ahead of
// any re-mint. `se` rather than the id, so the creature test works offline.

// ── STATIC_RELEASED: session-scoped list + broadcast ─────────────────────────
// Generic statics — non-creature spawn-registry objects (boxes, campfires,
// physic objects, restrictors) — released host-side, so peers keep no ghost
// copies squatting freed host ids. Entries carry the section as a fingerprint,
// so a stale id can never kill an unrelated successor. Session-scoped for join
// replay: cleared at session end and on a host save load, whose timeline never
// saw these releases, but NOT on a level change, which continues one timeline.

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

// ── STATIC_LIVE_SET: dead-statics reconciliation ─────────────────────────────
// The join-time counterpart of STATIC_RELEASED for PRE-SESSION history: a peer's
// fresh world carries every all.spawn static, including ones the host released
// before any co-op session — ghosts squatting freed host ids. The host sends its
// live spawn-registry ids as a bitset and the peer releases the non-creature
// spawn-registry objects missing from it. Keyed on m_tSpawnID, so the two alife
// id spaces are never compared and no section fingerprint is needed.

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

// Peer sweep core, shared by two run sites. At world-create
// (xrr_inject_peer_gear) every static is registered but none online, so each
// release is a synchronous offline alife release — no GE_DESTROY, no doomed
// CObject for a later adopt to collide with. The Phase-B STATIC_LIVE_SET
// handler is the catch-up: normally 0 left, load-bearing on the
// save-load-rejoin path where the stash is dropped against a live world.
// Releases run synchronously either way — the adopt-heavy join sweeps ride
// the same reliable stream right behind the message.
void xrr_apply_static_live_set(const u8* bits, u32 bit_count, const char* site)
{
    if (!bits || !bit_count) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host()) return;
    const CALifeSimulator* alife = ai().get_alife();
    if (!alife) return;

    // Collect first — the releases mutate the registry being walked.
    // out_of_range: peer spawn ids the host's bitset cannot even express —
    // i.e. the peer's all.spawn has MORE spawn points than the host's. They are
    // released like any ghost (correct hygiene), but a non-zero count means the
    // two installs' world files differ, which deserves its own number instead
    // of disappearing into the ghost total.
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
        // Re-validate per release: a ghost parent (box) may already have taken
        // its ghost children down with it.
        CSE_Abstract* g = alife->objects().object(id, true);
        if (!g) continue;

        // XRR_DIAG (box-2011 CTD): an ONLINE ghost's GE_DESTROY frees the id
        // synchronously server-side but destroys the client object only when
        // the broadcast drains a frame later — the queued destroy can land on
        // whatever adopted the id in the meantime (watch for container items
        // vanishing between the join sweep and the first box open).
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
            // Log a few offline ones too, for composition alongside the online ones above.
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

    // ── [spawn]-children sweep ───────────────────────────────────────────────
    // spawn_supplies children are minted at world creation with m_tSpawnID = -1,
    // invisible to the reconcile above, and squat exactly the ids a mature host
    // has recycled. Their contents are never authoritative on a peer — the
    // container channel overwrites them box by box — so release them all here;
    // contents refill on first open via CONTAINER_OPEN.
    // Excluded by construction: creature-parented inventories, free-standing
    // items, and runtime stashes (spawn_id -1 parent fails the registry-parent test).
    xr_vector<u16> children;
    for (const auto& kv : alife->objects().objects())
    {
        CSE_ALifeDynamicObject* o = kv.second;
        if (!o) continue;
        if (o->m_tSpawnID != ALife::_SPAWN_ID(-1)) continue;   // registry static: handled above
        if (o->ID_Parent == ALife::_OBJECT_ID(-1)) continue;   // free-standing
        if (o->cast_creature_abstract()) continue;
        // all.spawn residue only. Replicated container content carries
        // flCanSave=FALSE (the same save-path exclusion every other mirror class
        // uses); spawn_supplies keep the CSE ctor's all-bits default. This sweep
        // runs on every world entry, but a registry that survived a cross-level
        // transition has no residue left — without this test the only thing
        // still matching the filter is the container channel's own work.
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
        // Re-validate per release, same as the ghost drain above.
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
    // tiny byte_count and defeat the length guard (same overflow class
    // r_str_raw defends against in xrr_buf.h).
    const u64 byte_count = (static_cast<u64>(bit_count) + 7) / 8;
    if (!rd.good() || static_cast<u64>(rd.end - rd.p) < byte_count)
    {
        Msg("![xrRazom][idspace] STATIC_LIVE_SET: malformed payload — ignored");
        return;
    }
    xrr_apply_static_live_set(rd.p, bit_count, "catch-up");
}

// ── LOAD_LEVEL-carried bitset stash ─────────────────────────────────────────
// Same lifecycle as the id lease's peer_stash_lease: stashed on receipt (the
// RPC buffer is transient and the current world is about to be torn down),
// swept at world-create by xrr_inject_peer_gear, dropped at session end and in
// the two LOAD_LEVEL branches that never lead to a world build.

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

    // ~985 releases each fire the Lua server_object_on_unregister chain inside
    // the load screen — keep the cost visible.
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

// Peer side: destroy the same-ID local copy of a host-released static. The
// section fingerprint guards against a stale entry (id since recycled locally)
// killing an unrelated object. Handles online (GE_DESTROY via
// xrr_release_entity) and offline (direct alife release) copies alike — the
// peer may be on a different level than the released object.
void xrr_handle_static_released(XrrReader& rd)
{
    const u16 count = rd.r_u16();
    if (!ai().get_alife()) return;

    u16 applied = 0;
    for (u16 i = 0; i < count && rd.good(); ++i)
    {
        const u16 id = rd.r_u16();
        XrrStrView section = rd.r_str();

        // Before the presence test, not after: a seed fixture can be sitting in
        // the retry queue exactly BECAUSE it has no local entity yet, and a
        // release the host issues while it waits must cancel it. Otherwise the
        // ghost sweep frees the id, the retry drain finds it free, and the
        // deleted fixture is resurrected on the peer.
        xrr::worldseed::forget_pending_retry(id);
        xrr::worldseed::forget_pending_mutation(id);
        XrrZoneStateSync::forget(id);

        CSE_Abstract* se = ai().alife().objects().object(id, true);
        if (!se) continue;   // already gone locally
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

void xrr_on_alife_entity_release(class CSE_Abstract* se)
{
    if (!se) return;
    XrrNetManager* mgr = XrrNetManager::get();

    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    // Guard against a release flood during level-unload teardown (g_pGameLevel
    // goes null first), matching xrr_on_alife_npc_offline. Real in-game releases
    // (corpse cleanup, scripted despawn) always run with the level up.
    if (!g_pGameLevel) return;

    // Creatures only below — items/physics/world objects release through their
    // own channels... except generic STATICS, which ride STATIC_RELEASED. Statics
    // are spawn-registry objects (m_tSpawnID != 0xffff; spawn_item dynamics set
    // 0xffff), discriminated here before the creature filter.
    if (!se->cast_creature_abstract())
    {
        // Runtime-mint fixtures are the m_tSpawnID==-1 complement, and
        // WORLD_OBJECT_REMOVE cannot carry their destroy: peers ignore it for
        // seed-owned identity copies, since it conflates offline with destroy,
        // and the non-PHSkeleton classes (boxes, zones, level changers) have no
        // remove voice at all. A runtime PHSkeleton destroy therefore
        // double-voices — the same fingerprinted no-op all.spawn ones already do.
        if (se->m_tSpawnID != ALife::_SPAWN_ID(-1) || xrr_is_static_world_seed_se(se))
            xrr_broadcast_static_released(static_cast<u16>(se->ID), se->s_name.c_str());
        return;
    }

    const u16 id = static_cast<u16>(se->ID);
    if (mgr->dummies().is_dummy_local(id)) return;   // proxy teardown owns dummy release

    mgr->ai_broadcast().prune_entity(static_cast<u32>(id));
    mgr->corpse_broadcast().on_object_removed(static_cast<u16>(id));  // stop streaming a released corpse
    xrr_alife_send_entity_released(mgr, static_cast<u32>(id));
}

// ── Engine bridge: entity died ────────────────────────────────────────────────
// Replaces RegisterScriptCallback("npc_on_death_callback", on_npc_death) from
// xrr_net_server.script. Fires for every CEntityAlive::Die — actor death is
// excluded so vanilla single-player flow is untouched.

void xrr_on_entity_die(CGameObject* victim, CGameObject* killer)
{
    if (!victim) return;
    // Wounded co-op cleanup for the LOCAL actor's real death (self-gating:
    // no-op unless the victim is the wounded local player).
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

    // PDA cleanup runs on both sides. Peer-side drops role_tracked entries
    // for the dying NPC and removes leftover map markers; host-side is a
    // no-op (engine cleans its own map locations on despawn).
    XrrPdaSync::on_entity_died(victim->ID());

    if (mgr->is_host())
    {
        Msg("[xrRazom] xrr_on_entity_die HOST: id=%u section=%s",
            victim->ID(), victim->cNameSect().c_str());

        mgr->ai_broadcast().prune_entity(static_cast<u32>(victim->ID()));

        // Player dummy death is driven by PLAYER_DIED, not NPC_DIED — skip to
        // avoid double-Die() on peers when the proxy is killed via PLAYER_DIED.
        if (mgr->dummies().is_dummy_local(victim->ID())) return;

        // An avatar killer is the one case the recipient cannot address itself.
        const u16 kid = killer ? static_cast<u16>(killer->ID()) : u16(-1);
        const u64 self_netid = (killer && mgr->dummies().is_dummy_local(kid))
                               ? mgr->dummies().peer_netid(kid) : 0;
        send_npc_died(mgr, victim->ID(), wire_killer_id(killer), self_netid);

        // Start streaming the corpse's ragdoll so peers see the same fall and
        // resting pose, and reactions (push/shot/grenade) echo back. Tolerant of
        // the ragdoll shell not being active yet — the tick re-validates and the
        // 1 Hz scan is the safety net. Player-dummy proxies are filtered inside
        // the corpse channel (their death is PLAYER_DIED).
        mgr->corpse_broadcast().register_corpse(victim->ID());
        return;
    }

    // Peer side: if a mirror NPC died locally (anomaly, friendly fire, etc.),
    // notify the host so it kills the authoritative copy. Replaces the Lua
    // on_mirrored_npc_death callback — all calls here are C++ (no Lua trip).
    // Echo prevention: when NPC_DIED arrives from host, its handler calls
    // move_to_dead() before Die(), so is_mirror() returns false here.
    if (!mgr->mirrors().is_mirror(victim->ID())) return;
    if (mgr->dummies().is_dummy_local(victim->ID())) return;   // avatar death is PLAYER_DIED
    send_peer_npc_killed(mgr, victim->ID());
}

// ── Engine bridge: crow died ─────────────────────────────────────────────────
// CAI_Crow inherits CEntity (not CEntityAlive), so xrr_on_entity_die never
// fires for crows. This dedicated bridge handles both sides:
//   Host: broadcast NPC_DIED so peers ragdoll the mirror crow.
//   Peer: send PEER_NPC_KILLED if this is a mirror crow we received from host.

void xrr_on_crow_die(CGameObject* crow)
{
    if (!crow) return;

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;

    if (mgr->is_host())
    {
        // No killer plumbed: CAI_Crow::Die's caller is not on this seam, and
        // nothing reads a crow's death attribution.
        send_npc_died(mgr, crow->ID(), u16(-1), 0);
    }
    else
    {
        if (!mgr->mirrors().is_mirror(crow->ID())) return;

        // Move to the corpse set first so the NPC_DIED that bounces back
        // from host doesn't re-fire Die() or echo PEER_NPC_KILLED.
        mgr->mirrors().move_to_dead(crow->ID());
        send_peer_npc_killed(mgr, crow->ID());
    }
}
