#include "stdafx.h"
#include "pch_script.h"
#include "../core/xrr_lua_call.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../mirror/xrr_mirror_apply.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_world_objects.h"
#include "../sync/xrr_artifact_sync.h"
#include "../sync/xrr_entity_release.h"
#include "../player/xrr_peer_proxy.h"   // XRR_PARENT_HOST_ACTOR → host avatar resolution
#include "../sync/xrr_npc_lock.h"     // xrr_npc_flags_apply (spawn-entry initial value)
#include "../core/xrr_perf_stats.h"
#include "Level.h"
#include "ai/stalker/ai_stalker.h"
#include "ai_object_location.h"
#include "entity_alive.h"
#include "CustomMonster.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"   // CSE_ALifeCreatureAbstract::set_health (dead-on-offline)

void xrr_handle_peer_npc_hit(XrrReader& rd);
void xrr_handle_peer_actor_hit(XrrReader& rd);

// ── ALife / NPC mirror handlers ───────────────────────────────────────────────

static void read_mirror_spawn_entry(XrrReader& rd, PendingMirrorSpawn& e)
{
    e.host_id = rd.r_u32();
    XrrStrView sec = rd.r_str();  e.section.assign(sec.ptr, sec.len);
    e.x = rd.r_f32(); e.y = rd.r_f32(); e.z = rd.r_f32();
    e.yaw = rd.r_f32();
    e.gvid = rd.r_u16();
    e.lvid = rd.r_u32();
    e.alive = rd.r_u8();
    XrrStrView weap = rd.r_str();  e.weap_sec.assign(weap.ptr, weap.len);
    e.weap_slot = rd.r_u8();
    XrrStrView vis = rd.r_str();   e.visual.assign(vis.ptr, vis.len);
    XrrStrView chr = rd.r_str();   e.char_name.assign(chr.ptr, chr.len);
    e.body_state    = rd.r_u8();
    e.mental_state  = rd.r_u8();
    e.movement_type = rd.r_u8();
    e.flags         = rd.r_u8();
    e.planner_state = rd.r_u8();
    e.invulnerable  = rd.r_u8();
    e.owner_netid   = rd.r_u64();
    XrrStrView comm = rd.r_str();  e.community.assign(comm.ptr, comm.len);
    e.npc_flags     = rd.r_u8();
}

static void skip_mirror_spawn_entry(XrrReader& rd)
{
    rd.r_u32(); rd.r_str();   // host_id, section
    rd.r_f32(); rd.r_f32(); rd.r_f32(); rd.r_f32();   // x, y, z, yaw
    rd.r_u16(); rd.r_u32(); rd.r_u8();
    rd.r_str(); rd.r_u8();
    rd.r_str(); rd.r_str();
    rd.r_u8(); rd.r_u8(); rd.r_u8(); rd.r_u8(); rd.r_u8(); rd.r_u8();
    rd.r_u64();
    rd.r_str();   // community
    rd.r_u8();    // npc flags
}

// Mirror teardown for the host-authoritative TRUE release (ENTITY_RELEASED).
// The a-life offline edge does NOT come here — see xrr_offline_mirror below.
//
// This is also the invalidation edge for every deferred structure still keyed on
// this id: it rides the ordered reliable stream ahead of any re-mint, so after it
// runs nothing addressed to the old entity survives to meet a new one.
static void xrr_teardown_mirror(u32 host_id)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel || host_id > 0xFFFFu) return;

    const u16 id = u16(host_id);
    mgr->drop_npc_inventory(id);
    // Unconditional: a weapon change can be queued for an id whose mirror is
    // still only queued — the branch below then never runs for it.
    mgr->mirrors().cancel_pending_arm(id);

    if (mgr->mirrors().is_mirror_or_corpse(id))
    {
        mgr->mirrors().remove(id);           // GE_DESTROYs children + drops sub-state
        mgr->mirrors().drop_pending_setup(id);  // cancel setup if still pending
        xrr_release_entity(id);              // online → GE_DESTROY, offline → release
        Msg("[xrRazom] EntityReleased: host=%u", host_id);
    }
    else
    {
        // Despawn beat the mirror's queued spawn — drop the queued entry rather
        // than letting an already-despawned NPC mirror appear. Avatars too: one
        // draining after this comes up pinned, with nothing left to release it.
        mgr->mirrors().queued_spawn_released(host_id, true);
    }

    // The only edge that tells a remaining peer a player left. Must run after the
    // branch above: release_player_dummy drops the mirror entry, so going first
    // would leave the object alive. Host-id keyed — under an xrr_adopt_host_id
    // fallback the local id differs.
    if (const u64 netid = mgr->dummies().peer_netid(host_id))
    {
        Msg("[xrRazom] EntityReleased: avatar host=%u peer=%llu — dropping registration",
            host_id, netid);
        mgr->release_player_dummy(netid);
    }
}

// Peer side of the host's ordinary a-life OFFLINE edge. Not a teardown: the host
// keeps the entity, so only the CObject goes — which is all the frozen-orphan bug
// this message was added for ever needed. Releasing here destroyed the loadout.
static void xrr_offline_mirror(u32 host_id)
{
    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel || host_id > 0xFFFFu) return;

    const u16 id = u16(host_id);

    // A dead creature never offlines by distance (can_switch_offline is health-
    // gated); forcing one offline makes try_switch_online bounce it back and lets
    // redundant() release a body the host still holds.
    if (mgr->mirrors().is_corpse(id)) return;

    // Above the branch, not inside it: either way nothing queued against this id
    // can land — the mirror is losing its CObject, or below never gets one. The
    // setup goes too: it waits on net_Find with no deadline, so left behind it
    // would fire pre-offline state at whatever next onlines under this id.
    mgr->drop_npc_inventory(id);
    mgr->mirrors().cancel_pending_arm(id);
    mgr->mirrors().drop_pending_setup(id);

    if (!mgr->mirrors().is_mirror(id))
    {
        // offline beat the spawn; avatars stay queued — the host keeps the entity
        mgr->mirrors().queued_spawn_released(host_id, false);
        return;
    }

    mgr->mirrors().forget_attachments(id);

    // objects() is only reachable via the const overload (the non-const path is
    // protected through the virtual base); the returned CSE is still mutable.
    const CALifeSimulator* ca = ai().get_alife();
    if (!ca) return;
    auto* dyn = smart_cast<CSE_ALifeDynamicObject*>(ca->objects().object(id, true));
    if (!dyn) return;

    if (dyn->m_bOnline)
    {
        const_cast<CALifeSimulator*>(ca)->switch_offline(dyn);
        ++xrr_stats().mir_off;
    }

    // Mirrors are exempt from the peer's native-creature online block, so without
    // this the peer's a-life re-onlines an entity the host stopped broadcasting —
    // a frozen orphan. drain_pending_mirror_spawns clears it on re-online.
    dyn->can_switch_online(false);

    Msg("[xrRazom] EntityOffline: host=%u (mirror kept)", host_id);
}

bool xrr_dispatch_alife_msg(lua_State* L, XrrMsgType type, XrrReader& rd)
{
    switch (type)
    {
    case XrrMsgType::ALIFE_ONLINE_BULK:
    {
        u16 count           = rd.r_u16();
        u64 bulk_sender     = rd.r_u64();  // host snetid — kept for backward-compat logging only
        if (auto* mgr = XrrNetManager::get())
        {
            mgr->online_bulk().set_inbound_source_netid(bulk_sender);
            const u64 my_netid = mgr->get_my_snetid();
            for (u16 i = 0; i < count; ++i)
            {
                PendingMirrorSpawn entry;
                read_mirror_spawn_entry(rd, entry);
                xrr_npc_flags_apply(static_cast<u16>(entry.host_id), entry.npc_flags);
                // Self-mirror guard: a player-dummy entry owned by this peer is
                // its own actor — never spawn a mirror of ourselves.
                if (entry.planner_state == 254 && entry.owner_netid == my_netid)
                    continue;
                mgr->mirrors().enqueue_spawn(std::move(entry));
            }
        }
        else
        {
            for (u16 i = 0; i < count; ++i)
                skip_mirror_spawn_entry(rd);
        }
        return true;
    }
    case XrrMsgType::ALIFE_ENTITY_ONLINE:
    {
        if (auto* mgr = XrrNetManager::get())
        {
            PendingMirrorSpawn entry;
            read_mirror_spawn_entry(rd, entry);
            xrr_npc_flags_apply(static_cast<u16>(entry.host_id), entry.npc_flags);
            // Self-mirror guard — see ALIFE_ONLINE_BULK above.
            if (entry.planner_state == 254 && entry.owner_netid == mgr->get_my_snetid())
                return true;
            mgr->mirrors().enqueue_spawn(std::move(entry));
        }
        else
        {
            skip_mirror_spawn_entry(rd);
        }
        return true;
    }
    case XrrMsgType::ENTITY_RELEASED:
    {
        xrr_teardown_mirror(rd.r_u32());
        return true;
    }
    case XrrMsgType::ENTITY_OFFLINE:
    {
        // Host a-life offlined an entity a peer may mirror (incl. the save-load /
        // transition "offline inside the bubble" case). The entity still exists on
        // the host, so the mirror is switched offline, not destroyed, and
        // ALIFE_ENTITY_ONLINE re-onlines it in place at the same id.
        xrr_offline_mirror(rd.r_u32());
        return true;
    }
    case XrrMsgType::NPC_DIED:
    {
        const u32 host_id   = rd.r_u32();   // the id the mirror wears
        const u16 killer_id = rd.r_u16();   // u16(-1) when the host had none
        auto* mgr = XrrNetManager::get();
        if (!mgr || !g_pGameLevel || host_id > 0xFFFFu) return true;

        const u16 client_id = u16(host_id);
        if (!mgr->mirrors().is_mirror_or_corpse(client_id))
        {
            // Death beat the mirror's queued spawn: flip the queued entry so it
            // comes up as a corpse, not a live NPC running in place.
            mgr->mirrors().queued_spawn_died(host_id);
            return true;
        }

        // Move to the corpse set BEFORE calling Die so the engine death
        // callback (xrr_on_entity_die peer path) doesn't route back through
        // PEER_NPC_KILLED (which would notify the host that the peer
        // killed an NPC the host already killed). The id stays registered, so
        // corpse container sync still resolves it.
        mgr->mirrors().move_to_dead(client_id);

        CObject* obj = Level().Objects.net_Find(client_id);
        // m_bOnline discriminates, not net_Find: a CObject switched offline this
        // frame still resolves until its GE_DESTROY drains, and Die() on that one
        // skips the health-zero branch below — the mirror re-onlines ALIVE.
        if (obj)
            if (const CALifeSimulator* ca = ai().get_alife())
                if (auto* ao = smart_cast<CSE_ALifeObject*>(ca->objects().object(client_id, true)))
                    if (!ao->m_bOnline)
                        obj = nullptr;

        // The host's killer, when the peer can resolve it. Everything downstream
        // of the death callback reads this attribution — db.storage.death_by_id,
        // corpse-claim bookkeeping, corpse-revenge danger — and a peer that
        // guesses gets it uniformly wrong. Falls back to the victim itself:
        // CEntityAlive::Die emits GE_ASSIGN_KILLER, which dereferences
        // who->ID(), so this must never be null. A self-kill is the benign
        // reading, but it is a guess, not the host's answer.
        //
        // A raw 0 is refused for the same reason PEER_NPC_KILLED refuses it
        // below: 0 names THIS machine's actor, so a malformed or truncated
        // payload (XrrReader returns 0 past the end) would otherwise credit this
        // peer with the kill and move its own faction standing.
        CObject* killer = nullptr;
        if (rd.good() && killer_id != u16(-1) && killer_id != 0)
        {
            if (killer_id == XRR_ITEM_DEST_SELF)
                killer = Level().CurrentEntity();               // we did it
            else if (killer_id == XRR_PARENT_HOST_ACTOR)
            {
                // 0 means "not resolvable yet" — a peer is marked ready before
                // it has drained the bulk that registers the host's avatar.
                // Decoding it would name this peer's OWN actor, so leave the
                // killer unknown instead (same refusal as the ITEM_MOVE parent
                // decode).
                const u16 host_avatar =
                    static_cast<u16>(xrr_proxy_host_avatar_host_id(mgr));
                if (host_avatar)
                    killer = Level().Objects.net_Find(host_avatar);
            }
            else
                killer = Level().Objects.net_Find(killer_id);
        }
        // The victim above gets an m_bOnline discriminator; the killer gets at
        // least the destroy check, so a resolved-but-dying object never reaches
        // CAI_Stalker::Die's notify_on_wounded_or_killed or the Lua callback.
        if (killer && killer->getDestroy())
            killer = nullptr;

        CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
        if (ea && ea->g_Alive())
        {
            // The other effects that matter here are character_physics::in_Die()'s
            // ragdoll trigger and the stalker/monster Die overrides.
            ea->Die(killer ? killer : ea);
        }
        else if (CEntity* ent = smart_cast<CEntity*>(obj))
        {
            // Crow path: CAI_Crow inherits CEntity, not CEntityAlive.
            // CEntity::Die + CAI_Crow::Die handle ragdoll via CreateSkeleton.
            if (ent->g_Alive())
                ent->Die(killer ? killer : ent);
        }
        else if (!obj)
        {
            // No live CObject — the mirror is either mid-spawn (setup pending) or the
            // peer-autonomous engine has offlined it (peer far). The Die() above was a
            // no-op; flip any queued setup to a corpse, and zero the CSE health so the
            // mirror onlines DEAD (not resurrected alive) whenever the peer next nears
            // it — that resurrect prevention is the critical part.
            //
            // It does NOT itself build a visible ragdoll for a death that landed while
            // the mirror was offline (the engine builds the ragdoll from the Die()
            // EVENT, not from a health-0 spawn). That missing-corpse-on-approach case
            // is a non-critical mid-rework gap, left for the full offline map
            // population (Stage D.2) to cover properly rather than band-aided here.
            // objects() is only reachable via the const overload (the non-const path
            // is protected through the virtual base); the returned CSE is still mutable.
            mgr->mirrors().mark_pending_setup_dead(client_id);
            if (const CALifeSimulator* ca = ai().get_alife())
            {
                CSE_Abstract* se = ca->objects().object(client_id, true);
                if (auto* cr = smart_cast<CSE_ALifeCreatureAbstract*>(se))
                    cr->set_health(0.f);
            }
        }
        return true;
    }
    case XrrMsgType::ALIFE_NPC_WEAPON_CHANGE:
    {
        u16        npc_id = rd.r_u16();
        XrrStrView sec    = rd.r_str();
        u8         slot   = rd.r_u8();
        if (auto* mgr = XrrNetManager::get())
        {
            xr_string sec_str(sec.ptr, sec.len);
            // Route through apply_weapon_change so a change that outruns the mirror
            // spawn (not registered yet / CObject offline) is deferred and replayed
            // rather than dropped.
            mgr->mirrors().apply_weapon_change(npc_id, slot, sec_str.c_str());
        }
        return true;
    }
    case XrrMsgType::GRENADE_THROW:
    {
        u16        thrower_id      = rd.r_u16();   // host id of the throwing mirror
        u32        host_grenade_id = rd.r_u32();   // grenade entity id (item-map, unchanged)
        XrrStrView section         = rd.r_str();
        float ox = rd.r_f32(), oy = rd.r_f32(), oz = rd.r_f32();
        float vx = rd.r_f32(), vy = rd.r_f32(), vz = rd.r_f32();

        auto* mgr = XrrNetManager::get();
        if (!mgr) return true;

        CAI_Stalker* st = smart_cast<CAI_Stalker*>(mgr->mirrors().resolve_obj(thrower_id));
        if (!st)
        {
            Msg("![xrRazom] GRENADE_THROW: no stalker mirror for thrower id=%u", thrower_id);
            return true;
        }

        char sec_buf[128];
        xrr_copy_strview(sec_buf, section);

        // Use origin + velocity sent by host — no need to recompute on peer.
        PendingPeerGrenade e;
        e.section         = sec_buf;
        e.pos             = Fvector{ox, oy, oz};
        e.vel             = Fvector{vx, vy, vz};
        e.lvid            = st->ai_location().level_vertex_id();
        e.gvid            = st->ai_location().game_vertex_id();
        e.entity_id       = 0;
        e.initiator_id    = st->ID();   // mirror stalker — xrr_is_mirror_npc gate in CExplosive::Explode
        e.host_grenade_id = host_grenade_id;
        e.deadline_ms     = 0;
        mgr->mirrors().enqueue_grenade(std::move(e));
        return true;
    }
    case XrrMsgType::PEER_NPC_KILLED:
    {
        u64 sender_netid = rd.r_u64();
        u16 npc_id       = rd.r_u16();

        // id 0 is the HOST's own actor — never a peer-killable NPC. Nothing
        // legitimate sends it (a peer's mirrors are all host-minted, non-zero);
        // refusing it keeps a malformed packet from killing the host.
        if (!g_pGameLevel || npc_id == 0) return true;

        CObject* obj = Level().Objects.net_Find(npc_id);
        CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
        if (!ea || !ea->g_Alive()) return true;

        // Respect host-side invulnerability — quest NPCs, scripted-immune targets.
        if (CCustomMonster* npc = smart_cast<CCustomMonster*>(obj))
            if (npc->invulnerable()) return true;

        // Resolve the peer's proxy as killer for faction goodwill cascade.
        CObject* killer_obj = nullptr;
        if (auto* mgr = XrrNetManager::get())
        {
            u32 killer_id = mgr->dummies().host_id(sender_netid);
            if (killer_id != 0)
                killer_obj = Level().Objects.net_Find(static_cast<u16>(killer_id));
        }
        if (!killer_obj)
            killer_obj = Level().CurrentControlEntity();

        ea->Die(killer_obj ? killer_obj : ea);
        return true;
    }
    case XrrMsgType::PEER_NPC_HIT:
        xrr_handle_peer_npc_hit(rd);
        return true;
    case XrrMsgType::PEER_ACTOR_HIT:
        xrr_handle_peer_actor_hit(rd);
        return true;
    case XrrMsgType::ALIFE_NPC_STATE_BULK:
        xrr_apply_npc_state_bulk(L, rd);
        return true;
    case XrrMsgType::ALIFE_NPC_SCRIPT_ANIM:
        xrr_apply_npc_script_anim(rd);
        return true;
    case XrrMsgType::NPC_SHOTS:
        xrr_apply_npc_shots(rd);
        return true;
    case XrrMsgType::ITEM_SPAWN:
        xrr_handle_item_spawn(rd);
        return true;
    case XrrMsgType::ITEM_MOVE:
        xrr_handle_item_move(rd);
        return true;
    case XrrMsgType::ITEM_REMOVE:
        xrr_handle_item_remove(rd);
        return true;
    case XrrMsgType::ITEM_STATE:
        xrr_handle_item_state(rd);
        return true;
    case XrrMsgType::JOIN_WORLD_ITEMS:
        xrr_handle_join_world_items(rd);
        return true;
    case XrrMsgType::JOIN_EXPLOSIVES_AUTH:
        xrr_handle_join_explosives_auth(rd);
        return true;
    case XrrMsgType::WORLD_OBJECT_SPAWN:
        xrr_handle_world_object_spawn(rd);
        return true;
    case XrrMsgType::WORLD_OBJECT_REMOVE:
        xrr_handle_world_object_remove(rd);
        return true;
        return true;
    case XrrMsgType::JOIN_ARTIFACT_PATHS:
    {
        const u16 count = rd.r_u16();
        for (u16 i = 0; i < count; ++i)
        {
            const u32  host_id = rd.r_u32();
            XrrStrView path    = rd.r_str();
            const u16  wp_idx  = rd.r_u16();
            const float fxz    = rd.r_f32();
            const float fy     = rd.r_f32();
            if (!rd.good()) break;   // truncated packet — don't replay zeroed entries

            // continue, not break: unmatched entries must still be consumed to
            // keep the rest of the bulk read aligned.
            if (host_id > 0xFFFF) continue;
            const u16 local_id = static_cast<u16>(host_id);
            if (!g_pGameLevel || !Level().Objects.net_Find(local_id)) continue;

            char path_buf[256];
            xrr_copy_strview(path_buf, path);

            lua_getglobal(L, "OnArtifactPath");
            if (lua_isfunction(L, -1))
            {
                lua_pushnumber(L, local_id);
                lua_pushstring(L, path_buf);
                lua_pushnumber(L, wp_idx);
                lua_pushnumber(L, fxz);
                lua_pushnumber(L, fy);
                xrr_lua_pcall(L, 5, 0, "OnArtifactPath");
            }
            else
                lua_pop(L, 1);
        }
        return true;
    }
    case XrrMsgType::ARTIFACT_POS:
        xrr_handle_artifact_pos(rd);
        return true;
    case XrrMsgType::ARTIFACT_REVEAL:
        xrr_handle_artifact_reveal(rd);
        return true;
    case XrrMsgType::DETECTOR_BEEP:
        xrr_handle_detector_beep(rd);
        return true;
    default:
        return false;
    }
}
