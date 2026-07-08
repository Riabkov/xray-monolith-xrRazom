#include "stdafx.h"
#include "pch_script.h"
#include "../net/xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "xrr_pda_sync.h"
#include "xrr_container_sync.h"
#include "xrr_world_items.h"
#include "xrr_world_objects.h"
#include "xrr_destroyable_sync.h"  // xrr_destroyed_prune (id-recycle guard)
#include "xrr_sync_uid.h"          // never-recycled NPC identity (lifecycle wire key)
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

void XrrNetManager::rpc_alife_entity_online(u32 host_id, pcstr section,
                                             float x, float y, float z, u16 gvid, u32 lvid, u8 alive,
                                             pcstr weapon_section, u8 active_slot,
                                             pcstr visual_name, pcstr character_name,
                                             u8 body_state, u8 mental_state, u8 movement_type,
                                             u8 flags, u8 planner_state, u8 invulnerable,
                                             u64 owner_netid)
{
    XrrWriter w;
    w.w_u32(host_id);
    w.w_u32(xrr_uid_for_host_id(host_id));   // never-recycled identity (peer keys mirror map on this)
    w.w_str(section);
    w.w_f32(x); w.w_f32(y); w.w_f32(z);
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
    send_rpc_all(XrrMsgType::ALIFE_ENTITY_ONLINE, w.buf);
}

void XrrNetManager::rpc_entity_released(u32 host_id)
{
    // Carries both ids: the never-recycled uid drives teardown (survives host-id
    // reuse — a delayed release can't destroy a newer mirror that took the id),
    // host_id is the fallback for the "release beat the queued spawn" note.
    XrrWriter w;
    w.w_u32(host_id);
    w.w_u32(xrr_uid_for_host_id(host_id));
    send_rpc_all(XrrMsgType::ENTITY_RELEASED, w.buf);
}

void XrrNetManager::rpc_entity_offline(u32 host_id)
{
    // Same wire as rpc_entity_released (host_id + uid), but sent UNGATED to every
    // connected peer — including one still mid-rejoin. The is_ready-gated
    // send_rpc_all would drop this in exactly the window the bug lives in: a
    // save-load / transition offlines an entity that already rode the join snapshot
    // (ALIFE_ONLINE_BULK, itself sent ungated) onto a not-yet-ready peer. Routing it
    // the same ungated, reliable, in-order path as the snapshot lets the peer either
    // tear the live mirror down or — if its snapshot spawn hasn't drained yet —
    // cancel it via note_pending_released. The host does NOT release the uid: the
    // entity still exists offline, so a re-online re-mirrors through
    // ALIFE_ENTITY_ONLINE (uid release happens only on true release()).
    if (m_players.peers().empty()) return;
    XrrWriter w;
    w.w_u32(host_id);
    w.w_u32(xrr_uid_for_host_id(host_id));
    for (const auto& p : m_players.peers())
        m_rpc.send_reliable(p.conn, XrrMsgType::ENTITY_OFFLINE, w.buf);
}

void XrrNetManager::rpc_npc_died(u32 host_id)
{
    // Both ids: uid drives the recycle-safe client lookup on the peer; host_id
    // still feeds the (host-id-keyed) move_to_dead / pending-dead machinery,
    // which is re-keyed + the dead-table/TTL retired in the M7 cleanup.
    XrrWriter w;
    w.w_u32(host_id);
    w.w_u32(xrr_uid_for_host_id(host_id));
    send_rpc_all(XrrMsgType::NPC_DIED, w.buf);
}

void XrrNetManager::rpc_peer_npc_killed(u32 sync_uid)
{
    XrrWriter w;
    w.w_u64(get_my_snetid());  // sender netid → host resolves peer's proxy for kill attribution
    w.w_u32(sync_uid);         // never-recycled identity; host resolves to its current id
    if (!m_is_host && m_client.is_connected())
        m_rpc.send_reliable(m_client.connection(), XrrMsgType::PEER_NPC_KILLED, w.buf);
}

void XrrNetManager::send_npc_weapon_change(u32 host_id, pcstr section, u8 slot)
{
    XrrWriter w;
    w.w_u32(xrr_uid_for_host_id(host_id));   // never-recycled identity
    w.w_str(section);
    w.w_u8(slot);
    send_rpc_all(XrrMsgType::ALIFE_NPC_WEAPON_CHANGE, w.buf);
}

// ── Layer 3: NPC script animation replication ────────────────────────────────

void XrrNetManager::send_npc_script_anim(u32 host_id, LPCSTR anim, u8 flags)
{
    if (!anim || !anim[0]) return;
    u8 name_len = static_cast<u8>(std::min(std::strlen(anim), size_t(255)));
    XrrWriter w;
    w.w_u32(xrr_uid_for_host_id(host_id));   // never-recycled identity
    w.w_u8(flags);
    w.w_u8(name_len);
    w.w_raw(anim, name_len);
    send_rpc_all(XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, w.buf);
}

void XrrNetManager::send_npc_script_anim_clear(u32 host_id)
{
    XrrWriter w;
    w.w_u32(xrr_uid_for_host_id(host_id));   // never-recycled identity
    w.w_u8(0xFFu);  // sentinel: clear all script animations
    w.w_u8(0u);     // name_len = 0
    send_rpc_all(XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, w.buf);
}

// Engine-bridge: self-gating wrappers for the script-anim senders. Gated on
// host + active session so SOLO play never mints uid-map entries
// (xrr_uid_for_host_id inserts into the never-recycled s_host_to_uid map on
// first use). Mirror/dummy filtering lives here so call sites carry no
// session logic.

void xrr_send_npc_script_anim(u16 npc_id, pcstr anim, u8 flags)
{
    XrrNetManager* nm = XrrNetManager::get();
    if (!nm || !nm->is_host() || !nm->is_session_active()) return;
    if (xrr_is_mirror_npc(npc_id)) return;   // covers player dummies (subset)
    nm->send_npc_script_anim(static_cast<u32>(npc_id), anim, flags);
}

void xrr_send_npc_script_anim_clear(u16 npc_id)
{
    XrrNetManager* nm = XrrNetManager::get();
    if (!nm || !nm->is_host() || !nm->is_session_active()) return;
    if (xrr_is_mirror_npc(npc_id)) return;
    nm->send_npc_script_anim_clear(static_cast<u32>(npc_id));
}

// Reuses the ALIFE_NPC_SCRIPT_ANIM wire shape with sentinel flags so the
// peer's existing reader path handles prop attach/detach via the same dispatch
// branch as regular script anims.  flags=0xFE = attach prop, 0xFD = detach prop;
// `name` field carries the prop section (e.g. "guitar_a", "vodka", "anim_binoc").
void XrrNetManager::send_npc_prop_attach(u32 host_id, LPCSTR section, bool attached)
{
    if (!section || !section[0]) return;
    u8 name_len = static_cast<u8>(std::min(std::strlen(section), size_t(255)));
    XrrWriter w;
    w.w_u32(xrr_uid_for_host_id(host_id));   // never-recycled identity
    w.w_u8(attached ? 0xFEu : 0xFDu);
    w.w_u8(name_len);
    w.w_raw(section, name_len);
    if (g_xrr_trace_prop_sync)
        Msg("[xrRazom][prop] HOST send npc=%u sec=%s %s", host_id, section,
            attached ? "ATTACH" : "DETACH");
    send_rpc_all(XrrMsgType::ALIFE_NPC_SCRIPT_ANIM, w.buf);
}

// Engine-bridge: called from CScriptGameObject::enable_attachable_item when
// state_mgr_animation's {a=...}/{d=...} directive runs.  Host-only.  Filters
// out actor-owned items (player anims handled by PEER_ANIM/PEER_EQUIPPED) and
// mirror-NPC-owned items (peer-side loopback prevention).
void xrr_on_npc_prop_attach(u16 owner_id, pcstr section, bool attached)
{
    if (!section || !section[0]) return;
    XrrNetManager* nm = XrrNetManager::get();
    // Session gate (not just is_host): SOLO must not mint uid-map entries for
    // every campfire prop — see xrr_send_npc_script_anim above.
    if (!nm || !nm->is_host() || !nm->is_session_active()) return;
    if (xrr_is_mirror_npc(owner_id) || xrr_is_player_dummy(owner_id)) return;

    // Resolve owner — must be an online stalker NPC (not actor, not monster
    // — only stalkers go through state_mgr_animation's prop directives).
    if (!g_pGameLevel) return;
    CObject* obj = Level().Objects.net_Find(owner_id);
    if (!obj) return;
    if (!smart_cast<CAI_Stalker*>(obj)) return;

    nm->send_npc_prop_attach(static_cast<u32>(owner_id), section, attached);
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

    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;

    // Player-dummy proxy came online on host — handled BEFORE the CActor bail
    // and the CCustomMonster routing below: under avatar_use_actor_class the
    // dummy is CActor-derived (CXrrPeerAvatar), which the actor check would
    // silently drop (peers would never spawn the avatar's mirror) and the
    // non-monster branch would misroute into the world-item channels.
    // Broadcast ALIFE_ENTITY_ONLINE with PLANNER_PLAYER_DUMMY + owner_netid so
    // each peer spawns a mirror keyed to the correct peer. The receiving peer
    // skips entries whose owner_netid matches its own snetid (self-mirror guard).
    {
        const u16 dummy_id = obj->ID();
        const bool is_dummy =
            mgr->is_player_dummy(dummy_id) ||
            std::strncmp(obj->cNameSect().c_str(), "stalker_xrr_proxy", 17) == 0 ||
            std::strcmp(obj->cNameSect().c_str(), "xrr_avatar") == 0;

        if (is_dummy)
        {
            const u64 owner_netid = mgr->player_dummy_peer_netid(dummy_id);
            if (owner_netid != 0)
            {
                // Class-agnostic reads: CProxyStalker and CXrrPeerAvatar are
                // both CGameObject + CInventoryOwner.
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
                            char_name = trader->m_character_name.c_str();
                    }
                    const Fvector& pos = obj->Position();
                    mgr->rpc_alife_entity_online(
                        dummy_id, obj->cNameSect().c_str(),
                        pos.x, pos.y, pos.z,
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

            // Queued initial weapon equip (formerly Path 1 — preserved).
            u8        qslot = 0;
            xr_string qsec;
            if (mgr->consume_proxy_spawn_weapon(dummy_id, qslot, qsec))
                mgr->mirrors().ensure_weapon(dummy_id, qslot, qsec.c_str());
            return;
        }
    }

    if (smart_cast<CActor*>(obj)) return;

    // Crows: CEntity, not CCustomMonster — broadcast as entity, not world item.
    if (smart_cast<CAI_Crow*>(obj))
    {
        const Fvector& pos = obj->Position();
        u32 lvid = 0;
        u16 gvid = 0;
        if (CActor* a = smart_cast<CActor*>(Level().CurrentEntity()))
        {
            lvid = a->ai_location().level_vertex_id();
            gvid = a->ai_location().game_vertex_id();
        }
        mgr->rpc_alife_entity_online(obj->ID(), obj->cNameSect().c_str(),
                                     pos.x, pos.y, pos.z,
                                     gvid, lvid, /*alive=*/1,
                                     "", 0, "", "", 0, 0, 0, 0, 0);
        return;
    }

    // Non-monsters: route through both world-item (items) and world-object
    // (non-item dynamic visuals — debris, lamps, generic phys props) channels.
    // Each filters by SE type so only the right channel emits.
    // Host: world treasure stashes (inventory boxes) generate their loot lazily
    // on open, which races a peer's first CONTAINER_REQUEST. Queue the box when it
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

    u8 flags = 0;

    if (CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(obj))
    {
        if (PIItem item = stalker->inventory().ActiveItem())
            weapon_sec = item->object().cNameSect().c_str();
        active_slot = static_cast<u8>(stalker->inventory().GetActiveSlot());
        visual_name = obj->cNameVisual().c_str();

        if (const CALifeSimulator* alife = ai().get_alife())
        {
            CSE_Abstract* se = alife->objects().object(host_id, true);
            if (auto* trader = smart_cast<CSE_ALifeTraderAbstract*>(se))
                char_name = trader->m_character_name.c_str();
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

    mgr->rpc_alife_entity_online(host_id, section_name,
                                 pos.x, pos.y, pos.z,
                                 gvid, lvid, /*alive=*/1,
                                 weapon_sec, active_slot,
                                 visual_name, char_name,
                                 /*body_state*/0, /*mental_state*/0, /*movement_type*/0,
                                 flags, /*planner_state*/0);
}

// ── Engine bridge: a-life entity switched offline (host) ─────────────────────
// Symmetric counterpart to xrr_on_object_net_spawn. Called from
// CALifeSwitchManager::remove_online when the host's a-life switches an NPC /
// monster / crow offline — which, with the per-player bubble, only happens once
// it has left EVERY player's online radius.
//
// Host-authoritative offline edge: stops the per-tick broadcast AND sends
// ENTITY_OFFLINE so each peer drops its mirror. The old peer-autonomous model sent
// NOTHING here, betting that the host offlines an NPC only once it has left EVERY
// player's bubble — so each peer's actor would be far from its own mirror and the
// peer engine would offline it by distance too. That bet loses on save-load /
// level-transition: the engine's a-life reconciliation offlines entities INSIDE the
// shared bubble (host + peer standing on them), and a mirror is an AI-gated
// host-driven visual the peer cannot self-simulate, so it strands as a frozen,
// unkillable orphan. The host_id↔uid pair is NOT released here — the entity still
// exists offline, so its uid stays stable for a re-online; true teardown + uid
// release happen only on real release() via xrr_on_alife_entity_release below.
//
// Player dummies are excluded (proxy teardown owns their lifecycle); items/boxes
// flow through xrr_on_world_item_offline.
void xrr_on_alife_npc_offline(u16 id)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    if (mgr->is_player_dummy_local(id)) return;

    if (!g_pGameLevel) return;
    CObject* obj = Level().Objects.net_Find(id);
    if (!obj) return;
    if (!smart_cast<CCustomMonster*>(obj) && !smart_cast<CAI_Crow*>(obj)) return;

    // Stop the per-tick state broadcast for an entity that no longer has a live
    // CObject (paired with the add_alive_npc on the online edge).
    mgr->ai_broadcast().prune_entity(static_cast<u32>(id));

    // Drop the mirror on every peer (host-authoritative offline — see header note).
    mgr->rpc_entity_offline(static_cast<u32>(id));
}

// ── Engine bridge: a-life entity truly released (host) ───────────────────────
// Called from CALifeSimulatorBase::release for every alife object about to be
// destroyed (corpse cleanup, scripted despawn / release_object, squad-member
// removal, GE_DESTROY event processing). This is the REAL teardown — distinct
// from offline (above), which keeps the entity. Filters to creatures (stalkers /
// monsters / crows) via the CSE-side cast_creature_abstract() helper, so item /
// physics / world-object releases (which have their own channels) are untouched.
//
// Broadcasts ENTITY_RELEASED so each peer drops the mirror's record + GE_DESTROYs
// it, then releases the host_id ↔ uid pair (the entity is gone — a future NPC that
// recycles this host id mints a fresh uid, so a stale message can never resolve to
// the new one). No-op on peer / outside a session / for player dummies (their
// teardown is the proxy path, which sends ENTITY_RELEASED itself).
//
// NOTE: `se` is the CSE_Abstract (server entity) being released — passed instead
// of just the id so we can test cast_creature_abstract() without a live CObject
// (the entity may be offline, so net_Find would miss it).
void xrr_on_alife_entity_release(class CSE_Abstract* se)
{
    if (!se) return;
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active() || !mgr->is_host()) return;
    // Guard against a release flood during level-unload teardown (g_pGameLevel
    // goes null first), matching xrr_on_alife_npc_offline. Real in-game releases
    // (corpse cleanup, scripted despawn) always run with the level up.
    if (!g_pGameLevel) return;

    // Creatures only — items/physics/world objects release through their own
    // channels. cast_creature_abstract() returns null for everything else.
    if (!se->cast_creature_abstract()) return;

    const u16 id = static_cast<u16>(se->ID);
    if (mgr->is_player_dummy_local(id)) return;   // proxy teardown owns dummy release

    mgr->ai_broadcast().prune_entity(static_cast<u32>(id));
    mgr->corpse_broadcast().on_object_removed(static_cast<u16>(id));  // stop streaming a released corpse
    mgr->rpc_entity_released(static_cast<u32>(id));   // writes the uid before we drop it
    xrr_release_uid_for_host_id(static_cast<u32>(id));
}

// Defined below; forward-declared so xrr_on_entity_die can take the immediate
// path for empty-handed dead NPCs without going via the pending-death-drop map.
void xrr_finalize_corpse(u16 npc_id);

// ── Engine bridge: entity died ────────────────────────────────────────────────
// Replaces RegisterScriptCallback("npc_on_death_callback", on_npc_death) from
// xrr_net_server.script. Fires for every CEntityAlive::Die — actor death is
// excluded so vanilla single-player flow is untouched.

void xrr_on_entity_die(CGameObject* victim)
{
    if (!victim) return;
    if (smart_cast<CActor*>(victim)) return;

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
        if (mgr->is_player_dummy_local(victim->ID())) return;

        // Loot generation + corpse broadcast must wait until CStalkerActionDead
        // has physically dropped the active-slot weapon (up to ~500 ms death-grip
        // burst + 1 tick for SetDropManual → DropItem). Broadcasting earlier
        // sends a snapshot with the weapon still in the corpse's inventory; a
        // later snapshot then says it's gone, and the peer's reconcile destroys
        // the lingering child item — same id can ride two destroy pipelines in
        // consecutive ticks and trigger a physics use-after-free
        // (physics_game.cpp:192). If the NPC has an active-slot item we defer
        // and let xrr_on_inventory_owner_item_drop (or the 1.5 s fallback)
        // finalize; otherwise we finalize immediately.
        if (CAI_Stalker* st = smart_cast<CAI_Stalker*>(victim))
        {
            const bool has_active_item =
                st->inventory().GetActiveSlot() != NO_ACTIVE_SLOT
                && st->inventory().ActiveItem() != nullptr;

            if (has_active_item)
                mgr->mark_pending_death_drop(victim->ID());
            else
                xrr_finalize_corpse(victim->ID());
        }

        mgr->rpc_npc_died(victim->ID());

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
    u32 hid = mgr->mirrors().host_id(victim->ID());
    if (hid == 0) return;
    if (mgr->is_player_dummy(hid)) return;
    mgr->rpc_peer_npc_killed(mgr->mirrors().uid_of_client(victim->ID()));
}

// ── Corpse finalize ──────────────────────────────────────────────────────────
// Runs the Lua side of corpse-loot generation (create_release_item +
// actor_on_loot_money) via the xrr_corpse_finalize functor, then schedules the
// deferred container broadcast. The 250 ms delay inside
// xrr_schedule_corpse_broadcast covers the alife spawn-tick + ItemProcessor
// condition pass for newly-created items. Called from two sites:
//   1. xrr_on_inventory_owner_item_drop — canonical post-drop signal for NPCs
//      with an active-slot item.
//   2. xrr_on_entity_die immediate branch — empty-handed NPCs.
//   3. XrrNetManager::tick_pending_death_drops — 1.5 s deadline fallback.

void xrr_finalize_corpse(u16 npc_id)
{
    luabind::functor<void> fn;
    if (ai().script_engine().functor("xrr_corpse_finalize", fn))
        fn(static_cast<u32>(npc_id));
    xrr_schedule_corpse_broadcast(npc_id);
}

// ── Engine bridge: inventory-owner item drop ─────────────────────────────────
// Engine fires this for every DropItem detach (CInventory::DropItem →
// m_pOwner->OnItemDrop). We only care about the post-death drop on the host:
// the active-slot weapon physically leaving a dead NPC's inventory. Filters:
//   - host-only
//   - !just_before_destroy (excludes our own xrr_force_destroy_object orphan
//     path which calls DropItem(true, true))
//   - owner is a dead CEntityAlive (excludes alive actor / NPC inventory ops)
//   - owner is not a mirror (defensive; mirrors never run on host anyway)
//   - owner is in the pending-death-drop set (excludes loot-step ammo releases
//     that fire OnItemDrop as side effects of xrr_finalize_corpse itself)
// On pass: clear the pending entry FIRST so the subsequent
// create_release_item's own DropItem callbacks short-circuit, then finalize.

void xrr_on_inventory_owner_item_drop(CInventoryOwner* owner,
                                      CInventoryItem* /*item*/,
                                      bool just_before_destroy)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;
    if (just_before_destroy) return;

    CGameObject* go = smart_cast<CGameObject*>(owner);
    if (!go) return;
    if (xrr_is_mirror_npc(go->ID())) return;

    CEntityAlive* alive = smart_cast<CEntityAlive*>(go);
    if (!alive || alive->g_Alive()) return;

    if (!mgr->is_pending_death_drop(go->ID())) return;
    mgr->clear_pending_death_drop(go->ID());

    Msg("[xrRazom] death-drop hook: finalizing corpse id=%u after active-item drop",
        go->ID());
    xrr_finalize_corpse(go->ID());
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
        mgr->rpc_npc_died(crow->ID());
    }
    else
    {
        if (!mgr->mirrors().is_mirror(crow->ID())) return;

        u32 hid = mgr->mirrors().host_id(crow->ID());
        if (hid == 0) return;

        // Move to dead table first so the NPC_DIED that bounces back
        // from host doesn't re-fire Die() or echo PEER_NPC_KILLED.
        mgr->mirrors().move_to_dead(hid);
        mgr->rpc_peer_npc_killed(mgr->mirrors().uid_of_client(crow->ID()));
    }
}
