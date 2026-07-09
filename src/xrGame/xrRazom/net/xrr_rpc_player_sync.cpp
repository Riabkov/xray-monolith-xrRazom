#include "stdafx.h"
#include "pch_script.h"
#include "xrr_net_rpc.h"
#include "xrr_net_manager.h"
#include "../core/xrr_buf.h"
#include "../mirror/xrr_mirror_helpers.h"
#include "../mirror/xrr_mirror_registry.h"
#include "../player/xrr_proxy_stalker.h"
#include "../player/xrr_peer_avatar.h"   // avatar pivot: silence expected resolve_proxy miss (Stage 0)
#include "../physics/xrr_remote_phys_sync.h"
#include "../player/xrr_player_sync.h"  // xrr_player_sync_send_full, xrr_player_inventory_send_now
#include "../core/xrr_lua_call.h"
#include "../player/xrr_player_lean.h"  // xrr_install_player_lean
#include "../sync/xrr_world_items.h"
#include "../sync/xrr_tag_sync.h"
#include "../sync/xrr_chat.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_mirror_map.h"
#include "../sync/xrr_entity_release.h"
#include "../sync/xrr_physics_sync.h"
#include "Missile.h"
#include "PhysicsShellHolder.h"
#include "GameObject.h"
#include "../../xrphysics/PhysicsShell.h"
#include "../../xrServerEntities/PHSynchronize.h"
#include "Actor.h"
#include "actor_defs.h"                 // mcClimb
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "Level.h"
#include "ai_object_location.h"
#include "Inventory.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "level_graph.h"
#include "xrServer_Objects_ALife_Items.h"
#include <steam/isteamnetworkingsockets.h>

// ── Player-sync RPC handlers (PLAYER_STATE, PLAYER_EQUIPPED, etc.) ───────────
// Extracted from xrr_dispatch_player_sync_msg switch cases.

// ── helpers ──────────────────────────────────────────────────────────────────

static void relay_reliable_to_others(XrrNetManager* mgr, HSteamNetConnection sender,
                                     const xr_vector<u8>& raw)
{
    mgr->relay_raw_reliable_except(sender, raw);
}

// One-way lag estimate from the GNS connection ping (round-trip / 2), clamped.
// Mirrors the proxy path's inline computation in handle_player_state's
// PLAYER_PHYS block; the avatar branch uses it to size CrPr prediction steps.
static u32 gns_lag_ms(HSteamNetConnection sender)
{
    SteamNetConnectionRealTimeStatus_t status{};
    if (SteamNetworkingSockets()->GetConnectionRealTimeStatus(sender, &status, 0, nullptr) == k_EResultOK
        && status.m_nPing > 0)
    {
        int ping = status.m_nPing;
        if (ping > 400) ping = 400;
        return u32(ping) / 2u;
    }
    return 0;
}

// Sender netid → this process's live CObject for that player's avatar
// (CProxyStalker or CXrrPeerAvatar — callers class-dispatch).
static CObject* resolve_dummy_object(XrrNetManager* mgr, u64 sender_netid, const char* tag)
{
    u16 client_id;
    if (mgr->is_host())
    {
        u32 host_id = mgr->player_dummy_host_id(sender_netid);
        if (host_id == 0)
        {
            Msg("![xrRazom][player-sync] %s: no dummy for peer=%llu", tag, sender_netid);
            return nullptr;
        }
        client_id = mgr->get_local_id_by_server_id(u16(host_id));
        if (client_id == u16(-1))
        {
            Msg("![xrRazom][player-sync] %s: no client_id for host=%u", tag, host_id);
            return nullptr;
        }
    }
    else
    {
        client_id = mgr->player_dummy_client_id(sender_netid);
        if (client_id == u16(-1))
        {
            Msg("![xrRazom][player-sync] %s: no mirror for peer=%llu", tag, sender_netid);
            return nullptr;
        }
    }

    return Level().Objects.net_Find(client_id);
}

static CProxyStalker* resolve_proxy(XrrNetManager* mgr, u64 sender_netid, const char* tag)
{
    CObject* obj = resolve_dummy_object(mgr, sender_netid, tag);
    if (!obj) return nullptr;
    CProxyStalker* proxy = smart_cast<CProxyStalker*>(obj);
    // Avatar pivot: the remaining proxy-only channel (peer anim) resolves a
    // CXrrPeerAvatar to null BY DESIGN until its stage lands — don't spam the
    // log for the expected case.
    if (!proxy && !smart_cast<CXrrPeerAvatar*>(obj))
        Msg("![xrRazom][player-sync] %s: client=%u not a CProxyStalker", tag, obj->ID());
    return proxy;
}

// ── PLAYER_STATE ─────────────────────────────────────────────────────────────

// Common PLAYER_STATE epilogue (proxy and avatar paths): host relay + PeerDb
// capture, and the peer's one-shot initial full-state reply to the host.
static void finish_player_state(XrrNetManager* mgr, HSteamNetConnection sender,
                                const xr_vector<u8>& raw, u64 sender_netid,
                                u16 mask, const Fvector& pos, float body_yaw,
                                float torso_yaw, float health, float radiation)
{
    if (mgr->is_host())
    {
        mgr->relay_player_state_to_all_except(sender, raw);

        xr_string nick = mgr->get_player_manager()->peer_nickname(sender_netid);
        mgr->peer_db().capture_player_state(nick.c_str(), mask,
            pos, body_yaw, torso_yaw, health, radiation);
    }

    // Peer-side: on first PLAYER_STATE received from host, send our own
    // full state back reliably. Defer while inventory restore is pending —
    // sending now would report empty equipment and wipe the host's PeerDb.
    if (!mgr->is_host() && !mgr->m_player_sync.sent_initial_full_to_host)
    {
        if (!mgr->has_pending_restore())
        {
            mgr->m_player_sync.sent_initial_full_to_host = true;
            xrr_player_sync_send_full(mgr, /*to_netid (unused on peer)*/ 0);
        }
    }
}

static void handle_player_state(XrrReader& rd, HSteamNetConnection sender,
                                const xr_vector<u8>& raw)
{
    u64 sender_netid = rd.r_u64();
    u16 mask = rd.r_u16();

    Fvector pos{ 0, 0, 0 };
    Fvector vel{ 0, 0, 0 };
    float body_yaw = 0, torso_yaw = 0, torso_pitch = 0, torso_roll = 0;
    float health = 0, radiation = 0;
    u8 flags = 0, slot = 0, vtier = 0;
    u32 mstate = 0;
    u8 weapon_state = 0, weapon_substate = 0;
    bool have_vel = false;

    // PLAYER_PHYS slice (consumed by CRemotePhysSync).
    Fvector     phys_prev_pos{ 0, 0, 0 };
    Fvector     phys_lin_vel { 0, 0, 0 };
    Fquaternion phys_quat;   phys_quat.x = phys_quat.y = phys_quat.z = 0.f; phys_quat.w = 1.f;
    bool        have_phys = false;

    if (mask & AI_POS)
    {
        pos.x = rd.r_f32();
        pos.y = rd.r_f32();
        pos.z = rd.r_f32();
    }
    if (mask & AI_YAW)
        body_yaw = rd.r_f32();
    if (mask & AI_AIM)
    {
        torso_yaw = rd.r_f32();
        torso_pitch = rd.r_f32();
    }
    if (mask & AI_HEALTH)
        health = rd.r_f32();
    if (mask & AI_FLAGS)
    {
        flags  = rd.r_u8();
        slot   = rd.r_u8();
        vtier  = rd.r_u8();
        mstate = rd.r_u32();   // PLAYER_STATE-only slice extension (see AiStateMask::AI_FLAGS)
    }
    if (mask & AI_WEAPON_STATE)
    {
        weapon_state    = rd.r_u8();
        weapon_substate = rd.r_u8();
    }
    if (mask & PLAYER_RADIATION)
        radiation = rd.r_f32();
    if (mask & PLAYER_LEAN)
        torso_roll = rd.r_f32();
    // PLAYER_SHOTS retired from PLAYER_STATE — player fire is on the reliable
    // ACTOR_SHOTS channel now (handle_actor_shots). Nothing to read here.
    if (mask & PLAYER_VEL)
    {
        vel.x = rd.r_f32();
        vel.y = rd.r_f32();
        vel.z = rd.r_f32();
        have_vel = true;
    }
    if (mask & PLAYER_PHYS)
    {
        phys_prev_pos.x = rd.r_f32(); phys_prev_pos.y = rd.r_f32(); phys_prev_pos.z = rd.r_f32();
        phys_lin_vel.x  = rd.r_f32(); phys_lin_vel.y  = rd.r_f32(); phys_lin_vel.z  = rd.r_f32();
        phys_quat.x     = rd.r_f32(); phys_quat.y     = rd.r_f32();
        phys_quat.z     = rd.r_f32(); phys_quat.w     = rd.r_f32();
        have_phys = true;
    }
    (void)radiation;  // not yet applied to proxy — sync wire-format only

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    CObject* dummy_obj = resolve_dummy_object(mgr, sender_netid, "PLAYER_STATE");

    // Actor-avatar pivot: CXrrPeerAvatar consumes the same delta through the
    // native remote-actor pipeline (NET/NET_A → interpolation → g_SetAnimation).
    // The flags byte drives safemode + zoom natively (m_bSafemode / IsZoomed —
    // the exact inputs g_SetAnimation reads); lean install / weapon-state
    // puppeting below remain proxy-only until their avatar stages land
    // (docs/plans/xrr_actor_avatar_pivot.md).
    if (CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(dummy_obj))
    {
        if (!avatar->g_Alive()) return;
        avatar->apply_player_state(mask, pos, body_yaw, torso_yaw, torso_pitch,
                                   torso_roll, health, mstate, flags, slot,
                                   have_vel, vel,
                                   have_phys, phys_quat, phys_lin_vel,
                                   gns_lag_ms(sender));
        // Reload puppet (same channel the proxy consumes): hold the sender's
        // eReload + substate so multi-phase reloads match the real length.
        if (mask & AI_WEAPON_STATE)
            avatar->apply_weapon_state(weapon_state, weapon_substate);
        finish_player_state(mgr, sender, raw, sender_netid, mask, pos, body_yaw,
                            torso_yaw, health, radiation);
        return;
    }

    CProxyStalker* proxy = smart_cast<CProxyStalker*>(dummy_obj);
    if (!proxy || !proxy->g_Alive()) return;

    // Proxy is always invulnerable to local damage — its health is host-
    // authoritative (applied via SetfHealth below). Re-assert idempotently in case
    // a local script cleared it. set_invulnerable_direct: the regular setter now
    // blocks local writes on player-dummy proxies (host-authoritative flag — see
    // CCustomMonster::invulnerable).
    proxy->set_invulnerable_direct(true);

    u32 local_ts = Level().timeServer();
    if (!proxy->NET.empty() && local_ts <= proxy->NET.back().dwTimeStamp)
        local_ts = proxy->NET.back().dwTimeStamp + 1;

    apply_net_update(proxy, mask, pos, body_yaw, torso_yaw, torso_pitch, torso_roll, health, local_ts);

    // Single source of truth for proxy health: drive the entity condition from the
    // replicated value so every GetfHealth() consumer (HUD roster, engine) sees live
    // damage instead of spawn-time max. NPC mirrors do the same (xrr_mirror_apply.cpp).
    // Clamp strictly >0: the proxy is a Local() CAI_Stalker, so the per-frame
    // `Local() && !g_Alive()` auto-kill (entity_alive.cpp) would locally KillEntity it
    // if a streamed 0 landed here — invulnerable() gates Hit(), NOT SetfHealth. Death
    // stays exclusively on the reliable PLAYER_DIED edge (apply_death).
    if ((mask & AI_HEALTH) && proxy->g_Alive())
        proxy->SetfHealth(_max(health, EPS));

    if (have_vel)
        proxy->apply_remote_velocity(vel);

    // PLAYER_PHYS → feed the predicted-state pipeline.  AI_POS provides the
    // authoritative current position; PLAYER_PHYS adds the rest of the
    // SPHNetState slice needed by CRemotePhysSync.
    if (have_phys && (mask & AI_POS))
    {
        SPHNetState state{};
        state.position           = pos;
        // Match vanilla MP (Actor_Network.cpp:476) and PHYS_STATE_BULK:
        // collapse previous_position to position on receive. INVARIANT: never
        // feed the ~60ms-old wire phys_prev_pos here — set_State's body
        // interpolation divides (pos - prev_pos) by fixed_step (~16ms), so the
        // inflated tangent lets ODE sink the proxy into terrain.
        state.previous_position  = pos;
        state.linear_vel         = phys_lin_vel;
        state.quaternion         = phys_quat;
        state.previous_quaternion= phys_quat;
        state.enabled            = true;

        // camDir from peer's torso yaw/pitch — vanilla CActor uses
        // cameras[cam_active]->vDirection; we mirror what the previous
        // per-frame proxy drive did (ai_stalker.cpp:1206-1208).
        Fvector cam_dir;
        cam_dir.setHP(torso_yaw, -torso_pitch);

        // Query GNS for the connection's current ping (round-trip).  One-way
        // lag estimate ≈ ping/2.  Matches vanilla MP M_CL_UPDATE handler's
        // dTime semantics (Level_network_messages.cpp:187-198): the
        // predicted-state pipeline uses this to run NumSteps ODE steps
        // forward, "catching up" to current host time from peer's reported
        // (lag_ms-old) state.  On LAN ping≈0 → NumSteps=0 (degenerates to
        // unconditional set_State, no prediction).  On internet the
        // NumSteps>0 prediction restores push strength by giving control_force
        // headroom to ramp body velocity instead of re-clamping every 50ms.
        u32 lag_ms = 0;
        {
            SteamNetConnectionRealTimeStatus_t status{};
            if (SteamNetworkingSockets()->GetConnectionRealTimeStatus(sender, &status, 0, nullptr) == k_EResultOK
                && status.m_nPing > 0)
            {
                // Clamp absurdly-high ping reports — Level.cpp caps m_dwNumSteps
                // at 10 anyway but we'd rather not feed CalcNumSteps junk.
                int ping = status.m_nPing;
                if (ping > 400) ping = 400;
                lag_ms = u32(ping) / 2u;
            }
        }

        proxy->remote_phys_sync().on_net_physic(state, /*p_accel*/vel, cam_dir, local_ts, lag_ms);
    }

    xrr_install_player_lean(proxy);

    if (mask & AI_FLAGS)
        proxy->apply_flags(flags, slot, vtier, mstate);

    // Reload-animation puppet: hold the host's reload phase/substate so multi-
    // phase (shotgun) reloads match the real reload's length. Runs after
    // apply_flags so the FLAG_RELOAD edge (which sets eReload) lands first; also
    // fires standalone when only the substate advanced (FLAG_RELOAD unchanged).
    if (mask & AI_WEAPON_STATE)
        proxy->apply_weapon_state(weapon_state, weapon_substate);

    finish_player_state(mgr, sender, raw, sender_netid, mask, pos, body_yaw,
                        torso_yaw, health, radiation);
}

// ── PLAYER_EQUIPPED ──────────────────────────────────────────────────────────

static void handle_player_equipped(XrrReader& rd, HSteamNetConnection sender,
                                   const xr_vector<u8>& raw)
{
    u64        sender_netid    = rd.r_u64();
    XrrStrView visual_sv       = rd.r_str();
    XrrStrView armor_sv        = rd.r_str();
    XrrStrView weapon_sv       = rd.r_str();
    u8         active_slot     = rd.r_u8();
    u8         addon_state     = rd.r_u8();
    XrrStrView detector_sv     = rd.r_str();
    u8         fire_mode_index = rd.r_u8();
    u8         gl_mode         = rd.r_u8();
    u8         torch_on        = rd.r_u8();
    XrrStrView torch_sv        = rd.r_str();

    u32 peer_money = 0;
    if (rd.end - rd.p >= 4)
        peer_money = rd.r_u32();

    xr_string helmet;
    if (rd.good())
    {
        XrrStrView helmet_sv = rd.r_str();
        helmet.assign(helmet_sv.ptr, helmet_sv.len);
    }

    xr_string visual  (visual_sv.ptr,    visual_sv.len);
    xr_string armor   (armor_sv.ptr,     armor_sv.len);
    xr_string weapon  (weapon_sv.ptr,    weapon_sv.len);
    xr_string detector(detector_sv.ptr,  detector_sv.len);
    xr_string torch_sec(torch_sv.ptr,    torch_sv.len);

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    u16 client_id = mgr->player_dummy_client_id(sender_netid);
    if (client_id != u16(-1))
    {
        if (CObject* obj = Level().Objects.net_Find(client_id))
        {
            if (CProxyStalker* proxy = smart_cast<CProxyStalker*>(obj))
                proxy->apply_equipped(visual.c_str(), weapon.c_str(), active_slot,
                                      addon_state, fire_mode_index, gl_mode,
                                      detector.c_str(), torch_sec.c_str(), torch_on);
            else if (CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(obj))
                // Visual + active weapon/addons + fire/GL mode + detector/
                // binoc/PDA (mesh attach + PDA device pose). Torch puppeting
                // for the avatar is still Stage 3 (ensure_torch's fresh-spawn
                // path is CCustomMonster-gated).
                avatar->apply_equipped(visual.c_str(), weapon.c_str(),
                                       active_slot, addon_state,
                                       fire_mode_index, gl_mode,
                                       detector.c_str());
            else
                Msg("![xrRazom] PLAYER_EQUIPPED: id %u (peer %llu) resolved to non-proxy '%s' — dropped",
                    client_id, sender_netid, obj->cNameSect().c_str());
        }
        else
        {
            mgr->mirrors().defer_player_equipped(sender_netid,
                torch_sec.c_str(), torch_on, detector.c_str(),
                addon_state, fire_mode_index, gl_mode);
        }
    }
    else if (!mgr->is_host())
    {
        mgr->mirrors().defer_player_equipped(sender_netid,
            torch_sec.c_str(), torch_on, detector.c_str(),
            addon_state, fire_mode_index, gl_mode);
    }

    if (mgr->is_host())
    {
        relay_reliable_to_others(mgr, sender, raw);

        xr_string nick = mgr->get_player_manager()->peer_nickname(sender_netid);
        mgr->peer_db().capture_player_equipped(nick.c_str(),
            visual.c_str(), armor.c_str(), helmet.c_str(),
            detector.c_str(), torch_sec.c_str(), weapon.c_str(),
            active_slot, addon_state, static_cast<s8>(fire_mode_index),
            gl_mode, peer_money);
    }
}

// ── PLAYER_GRENADE_THROW ─────────────────────────────────────────────────────
//
// Wire (always): u64 sender_netid + u32 grenade_id + str section +
//                f32×3 origin + f32×3 velocity.
//
// Semantics of grenade_id depends on direction:
//   peer → host         : peer-local id (the thrower's own m_fake_missile).
//   host → other peers  : host-canonical id (host rewrites the field before relay).
//
// Host applies → spawns its own grenade → echoes PLAYER_GRENADE_LINK back to
// the originator (so the originator can record host_id ↔ peer_local_id) →
// broadcasts a re-stamped packet to the other peers (so they record
// host_id ↔ their_local_id after their own mirror spawn).

static void handle_player_grenade_throw(XrrReader& rd, HSteamNetConnection sender,
                                        const xr_vector<u8>& raw)
{
    u64        sender_netid = rd.r_u64();
    u32        grenade_id   = rd.r_u32();
    XrrStrView section      = rd.r_str();
    float ox = rd.r_f32(), oy = rd.r_f32(), oz = rd.r_f32();
    float vx = rd.r_f32(), vy = rd.r_f32(), vz = rd.r_f32();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    // Class-agnostic dummy resolve: the grenade-spawn half is shared by proxy
    // and actor-class avatar; only the stalker throw animation is proxy-bound.
    CGameObject* dummy = smart_cast<CGameObject*>(
        resolve_dummy_object(mgr, sender_netid, "PLAYER_GRENADE_THROW"));
    if (!dummy) return;
    CProxyStalker*  proxy  = smart_cast<CProxyStalker*>(dummy);
    CXrrPeerAvatar* avatar = proxy ? nullptr : smart_cast<CXrrPeerAvatar*>(dummy);
    if (!proxy && !avatar) return;

    char sec_buf[128];
    xrr_copy_strview(sec_buf, section);

    const Fvector origin{ox, oy, oz};
    const Fvector velocity{vx, vy, vz};

    if (!mgr->is_host())
    {
        // Peer receiving relayed payload: grenade_id IS the host's canonical id.
        // Drain registers the mirror_map(host_id → peer_local_id) entry after
        // spawn so PHYS_STATE_BULK and TELE_GRAB land correctly.
        if (proxy)
            proxy->apply_grenade_throw(sec_buf, grenade_id, origin, velocity);
        else
            avatar->apply_grenade_throw(sec_buf, grenade_id, origin, velocity);
        return;
    }

    // ── Host path ──────────────────────────────────────────────────────────
    // grenade_id is the originator's peer-local id.  Spawn the host-side
    // grenade synchronously so we know its host-canonical id for the LINK
    // echo + relay re-stamp.  Enqueue a Phase-2-only PendingPeerGrenade so
    // the drain activates the physics shell once net_Find resolves the new
    // entity.  Throw animation drives independently: stalker torso puppet for
    // the proxy, native missile-state pose for the avatar.

    if (proxy)
        proxy->drive_throw_animation(sec_buf);
    else
        avatar->drive_throw_pose(sec_buf);

    CALifeSimulator* a = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!a) return;

    CSE_Abstract* se = a->spawn_item(sec_buf, origin,
                                     dummy->ai_location().level_vertex_id(),
                                     dummy->ai_location().game_vertex_id(),
                                     u16(-1), true);
    if (!se) return;

    const u32 host_grenade_id = se->ID;
    xrr_suppress_world_item(se->ID);

    // Force the alife entity online so the CObject materialises and drain
    // Phase 2 can finish in the next tick instead of waiting on the alife
    // update scheduler.  Same pattern as world-items drop spawn.
    if (CSE_ALifeDynamicObject* dyn = smart_cast<CSE_ALifeDynamicObject*>(se))
        if (!dyn->m_bOnline)
            a->add_online(dyn, true);

    // Phase-2-only drain entry: entity_id pre-filled so drain skips spawn and
    // jumps straight to peer_activate_throw once the CObject comes online.
    // host_grenade_id == 0 because on host the canonical id IS the local id;
    // no xrr_mirror_map entry needed.
    PendingPeerGrenade e;
    e.section         = sec_buf;
    e.pos             = origin;
    e.vel             = velocity;
    e.lvid            = dummy->ai_location().level_vertex_id();
    e.gvid            = dummy->ai_location().game_vertex_id();
    e.entity_id       = u16(host_grenade_id);
    e.initiator_id    = dummy->ID();
    e.host_grenade_id = 0;
    e.deadline_ms     = Device.dwTimeGlobal + 500u;
    mgr->mirrors().enqueue_grenade(std::move(e));

    // Echo the host-assigned id back to the originating peer so it records
    // host_id ↔ peer_local_id in xrr_mirror_map.
    {
        XrrWriter link;
        link.w_u32(host_grenade_id);
        link.w_u32(grenade_id);  // peer_local_id from the inbound payload
        XrrRpcDispatcher::send_reliable(sender, XrrMsgType::PLAYER_GRENADE_LINK,
                                        link.buf);
    }

    // Re-stamp the payload's grenade_id field with the host's id, then relay
    // to all peers except the originator.  raw layout:
    //   [type:u8][netid:u64][grenade_id:u32][...]
    {
        xr_vector<u8> relay = raw;
        if (relay.size() >= 1 + 8 + 4)
        {
            u8* p = relay.data() + 1 + 8;
            p[0] = u8((host_grenade_id      ) & 0xFF);
            p[1] = u8((host_grenade_id >>  8) & 0xFF);
            p[2] = u8((host_grenade_id >> 16) & 0xFF);
            p[3] = u8((host_grenade_id >> 24) & 0xFF);
        }
        relay_reliable_to_others(mgr, sender, relay);
    }
    // mark_interesting deferred to drain Phase 2 — at this point spawn_item has
    // created the alife record but the CObject hasn't materialized yet (alife
    // update brings it online on a later tick).  mark_interesting'ing now would
    // immediately get erased by the on_host_tick broadcast loop because
    // net_Find returns nullptr.  Drain Phase 2 runs after the CObject is
    // online + shell active, the correct moment to begin tracking.
}

// ── PLAYER_GRENADE_LINK ──────────────────────────────────────────────────────
// Host echoes this back to the originating peer right after spawning the
// host-side grenade in handle_player_grenade_throw.  Originator records
// host_id ↔ peer_local_id so subsequent PHYS_STATE_BULK / TELE_GRAB about
// this grenade resolve to its existing flying entity instead of failing
// the host-id lookup in xrr_resolve_host_id.
//
// **Seed kin_snapshot at LINK time.**  Until this point, the originator's
// local grenade has been running its own ODE simulation (started by the
// standard CMissile::Throw → activate_physic_shell path).  Once mirror_map
// is set, the next inbound PHYS_STATE_BULK will hit push_kinematic_snapshot
// and the body will be Disable()'d — but kinematic interpolation needs *two*
// snapshots before it produces frames.  Seeding here with the body's current
// state means:
//   1. The body is Disable()'d immediately (no more local ODE drift).
//   2. The first inbound PHYS_STATE_BULK becomes the second snapshot,
//      so apply_kinematic_interp starts producing frames after just one
//      network round of host broadcast.
//   3. Interpolation begins at the originator's *local* position rather
//      than snapping back to host's RTT-delayed initial snapshot — which
//      is what produced the "behaves independently" jitter when LINK
//      arrived late.

static void handle_player_grenade_link(XrrReader& rd)
{
    const u32 host_grenade_id  = rd.r_u32();
    const u32 peer_local_id    = rd.r_u32();
    if (!rd.good()) return;

    if (!g_pGameLevel) return;

    // Validate BEFORE recording: peer_local_id must still be our own in-flight
    // grenade (CMissile). It may have exploded (id freed / recycled) before the
    // LINK round-tripped — recording an unvalidated id would feed an arbitrary
    // object into the mirror_map / kinematic pipeline.
    CObject* obj = Level().Objects.net_Find(u16(peer_local_id));
    CMissile* missile = obj ? smart_cast<CMissile*>(obj) : nullptr;
    if (!missile)
    {
        Msg("![xrRazom] PLAYER_GRENADE_LINK: local id %u is not a live grenade — link dropped",
            peer_local_id);
        return;
    }

    xrr_mirror_map_record(host_grenade_id, u16(peer_local_id));

    CGameObject* go = smart_cast<CGameObject*>(obj);
    if (!go) return;
    CPhysicsShellHolder* psh = go->cast_physics_shell_holder();
    if (!psh) return;
    CPhysicsShell* shell = psh->PPhysicsShell();
    if (!shell || !shell->isActive()) return;
    CPHSynchronize* sync = psh->PHGetSyncItem(0);
    if (!sync) return;

    SPHNetState st;
    sync->get_State(st);

    auto* mgr = XrrNetManager::get();
    if (!mgr) return;
    mgr->phys_broadcast().push_kinematic_snapshot(
        u16(peer_local_id), st.position, st.quaternion, shell);
}

// ── PLAYER_DIED ──────────────────────────────────────────────────────────────

static void handle_player_died(XrrReader& rd, HSteamNetConnection sender,
                               const xr_vector<u8>& raw)
{
    u64 sender_netid = rd.r_u64();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    CObject* dummy_obj = resolve_dummy_object(mgr, sender_netid, "PLAYER_DIED");
    if (CProxyStalker* proxy = smart_cast<CProxyStalker*>(dummy_obj))
        proxy->apply_death();
    else if (CXrrPeerAvatar* avatar = smart_cast<CXrrPeerAvatar*>(dummy_obj))
        avatar->apply_death();
    else
        return;

    if (mgr->is_host())
        mgr->relay_player_state_to_all_except(sender, raw);
}

// ── PLAYER_ITEM_DROP ─────────────────────────────────────────────────────────
// Post-delta-arch: pure world-item-spawn channel.  PeerDb tracking moved to
// INV_ITEM_OP REMOVE (handle_inv_item_op).  Kept because the host alife needs
// to materialize the dropped item so the rest of the lobby can see and pick
// it up — INV_ITEM_OP carries no position/condition for that spawn.

static void handle_player_item_drop(XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView section_sv = rd.r_str();
    float x = rd.r_f32(), y = rd.r_f32(), z = rd.r_f32();
    u32   lvid          = rd.r_u32();
    u16   gvid          = rd.r_u16();
    float condition     = rd.r_f32();
    u32   peer_local_id = rd.r_u32();

    char sec_buf[128];
    xrr_copy_strview(sec_buf, section_sv);

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (alife)
    {
        Fvector pos{x, y, z};

        CSE_Abstract* se = alife->spawn_item(sec_buf, pos, lvid, gvid, u16(-1));
        if (se)
        {
            CSE_ALifeInventoryItem* inv = smart_cast<CSE_ALifeInventoryItem*>(se);
            if (inv)
                inv->m_fCondition = condition;

            // Apply the dropper's per-item se_object blob to the CSE now (before
            // it comes online + the host re-broadcasts via write_item_fields), so
            // parts/PDA-info/… survive the peer→host→peer hop.
            xrr_read_item_se_data(rd, static_cast<u16>(se->ID));

            xrr_suppress_world_item(se->ID, static_cast<u32>(sender));

            // Echo the host-assigned ID back to the dropper so it can map
            // host_id → peer_local_id in its world-items tracking and resolve
            // a later WORLD_ITEM_REMOVE for this same item (e.g. host picks
            // up the peer-dropped item).
            XrrWriter link;
            link.w_u32(static_cast<u32>(se->ID));
            link.w_u32(peer_local_id);
            XrrRpcDispatcher::send_reliable(sender, XrrMsgType::WORLD_ITEM_LINK_LOCAL, link.buf);
        }
    }
}

// ── PLAYER_ITEM_PICKUP ───────────────────────────────────────────────────────
// Post-delta-arch: pure world-item-release channel.  PeerDb tracking moved to
// INV_ITEM_OP ADD (handle_inv_item_op).  Kept because the host alife needs to
// destroy the picked-up item so it disappears for the rest of the lobby.

static void handle_player_item_pickup(XrrReader& rd, HSteamNetConnection sender)
{
    XrrStrView section_sv = rd.r_str();
    float x = rd.r_f32(), y = rd.r_f32(), z = rd.r_f32();
    u32 host_item_id = rd.r_u32();

    CALifeSimulator* alife = const_cast<CALifeSimulator*>(ai().get_alife());
    if (!alife) return;

    char sec_buf[128];
    xrr_copy_strview(sec_buf, section_sv);

    CSE_ALifeDynamicObject* best = nullptr;

    if (host_item_id != 0)
    {
        CSE_Abstract* se = ai().alife().objects().object(host_item_id, true);
        if (se)
            best = smart_cast<CSE_ALifeDynamicObject*>(se);
    }

    if (!best)
    {
        shared_str target_section(sec_buf);
        Fvector pickup_pos{x, y, z};
        const float MATCH_DIST_SQ = 4.f * 4.f;
        float best_dist_sq = MATCH_DIST_SQ;

        const auto& objects = ai().alife().objects().objects();
        for (const auto& kv : objects)
        {
            CSE_ALifeDynamicObject* obj = kv.second;
            if (!obj || obj->s_name != target_section) continue;
            if (obj->ID_Parent != u16(-1)) continue;

            Fvector obj_pos = obj->o_Position;
            if (obj->m_bOnline)
            {
                if (CObject* eng = Level().Objects.net_Find(obj->ID))
                    obj_pos = eng->Position();
            }

            float d2 = pickup_pos.distance_to_sqr(obj_pos);
            if (d2 < best_dist_sq)
            {
                best_dist_sq = d2;
                best = obj;
            }
        }
    }

    if (!best) return;

    xrr_suppress_world_item(best->ID, static_cast<u32>(sender));
    xrr_release_entity(best->ID);   // online → GE_DESTROY, offline → release
}

// ── PLAYER_INVENTORY ─────────────────────────────────────────────────────────

static void handle_player_inventory(XrrReader& rd, HSteamNetConnection sender)
{
    u32 money      = rd.r_u32();
    u16 item_count = rd.r_u16();
    xr_vector<PeerInventoryItem> items;
    items.reserve(item_count);
    for (u16 i = 0; i < item_count && rd.good(); ++i)
    {
        PeerInventoryItem item;
        item.peer_item_id = rd.r_u32();   // v4: peer-side CGameObject::ID()
        XrrStrView sec = rd.r_str();
        item.section.assign(sec.ptr, sec.len);
        item.count          = rd.r_u16();
        item.condition      = rd.r_f32();
        item.ammo_elapsed   = rd.r_u16();
        item.ammo_type      = rd.r_u8();
        item.gl_grenades    = rd.r_u8();  // underbarrel GL packed byte
        item.addon_state    = rd.r_u8();
        item.slot           = rd.r_u8();
        item.place          = rd.r_u8();
        item.remaining_uses = rd.r_u8();  // v4
        u8 upg_count = rd.good() ? rd.r_u8() : 0;
        for (u8 ui = 0; ui < upg_count && rd.good(); ++ui)
        {
            XrrStrView sv = rd.r_str();
            item.upgrades.emplace_back(sv.ptr, sv.len);
        }
        xrr_read_se_blob_field(rd, item.se_data_blob);
        items.push_back(std::move(item));
    }
    xr_string qslots[4];
    for (int i = 0; i < 4 && rd.good(); ++i)
    {
        XrrStrView sv = rd.r_str();
        qslots[i].assign(sv.ptr, sv.len);
    }

    if (auto* mgr = XrrNetManager::get())
    {
        if (mgr->is_host())
        {
            xr_string nick = mgr->get_player_manager()->peer_nickname_by_conn(sender);
            if (!nick.empty())
            {
                mgr->peer_db().store_inventory(nick.c_str(), money, items);
                mgr->peer_db().capture_quickslots(nick.c_str(), qslots);
            }
        }
    }
}

// ── REQUEST_INVENTORY ────────────────────────────────────────────────────────

static void handle_request_inventory()
{
    if (auto* mgr = XrrNetManager::get())
    {
        if (!mgr->is_host())
            xrr_player_inventory_send_now(mgr);
    }
}

// ── INV_ITEM_OP (delta inventory) ────────────────────────────────────────────
// Peer-originated per-item ADD / REMOVE / MUTATE.  Replaces the
// PLAYER_ITEM_DROP/PICKUP pair (still alive in Commit 3 — retired in Commit 4)
// and lets host track magazine / addon / upgrade / condition / uses mutations
// the snapshot heartbeat can't reach in time.
//
// Wire layout:
//   u8  op                          // 0=ADD, 1=REMOVE, 2=MUTATE
//   u32 peer_item_id                // peer-side CGameObject::ID(), opaque to host
//   ADD:    XrrItemSnapshot + u8 slot + u8 place
//   REMOVE: (nothing)
//   MUTATE: u16 field_mask + per-bit fields in InvFieldMask order
static void handle_inv_item_op(XrrReader& rd, HSteamNetConnection sender)
{
    const u8  op  = rd.r_u8();
    const u32 pid = rd.r_u32();
    if (!rd.good()) return;

    auto* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_host()) return;

    xr_string nick = mgr->get_player_manager()->peer_nickname_by_conn(sender);
    if (nick.empty()) return;

    switch (op)
    {
    case 0:  // ADD
    {
        XrrItemSnapshot snap;
        if (!snap.read(rd)) return;
        const u8 slot  = rd.r_u8();
        const u8 place = rd.r_u8();
        if (!rd.good()) return;

        PeerInventoryItem it;
        it.peer_item_id   = pid;
        it.section        = snap.section;
        it.condition      = snap.condition;
        it.count          = snap.ammo_count;       // CWeaponAmmo box stack
        it.ammo_elapsed   = snap.ammo_elapsed;     // CWeaponMagazined mag
        it.ammo_type      = snap.ammo_type;        // loaded ammo index
        it.gl_grenades    = snap.gl_grenades;      // underbarrel GL packed byte
        it.addon_state    = snap.addon_state;
        it.remaining_uses = snap.remaining_uses;
        it.upgrades       = snap.upgrades;
        it.se_data_blob   = snap.se_data_blob;   // per-item Lua se_object data
        it.slot           = slot;
        it.place          = place;
        mgr->peer_db().on_item_add(nick.c_str(), pid, it);
        break;
    }
    case 1:  // REMOVE
        mgr->peer_db().on_item_remove(nick.c_str(), pid);
        break;
    case 2:  // MUTATE
    {
        const u16 mask = rd.r_u16();
        if (!rd.good()) return;

        PeerInventoryItem diff{};
        if (mask & INV_F_CONDITION)      diff.condition      = rd.r_f32();
        if (mask & INV_F_COUNT)          diff.count          = rd.r_u16();
        if (mask & INV_F_AMMO_ELAPSED)   diff.ammo_elapsed   = rd.r_u16();
        if (mask & INV_F_ADDON_STATE)    diff.addon_state    = rd.r_u8();
        if (mask & INV_F_SLOT)           diff.slot           = rd.r_u8();
        if (mask & INV_F_PLACE)          diff.place          = rd.r_u8();
        if (mask & INV_F_REMAINING_USES) diff.remaining_uses = rd.r_u8();
        if (mask & INV_F_UPGRADES)
        {
            const u8 n = rd.r_u8();
            diff.upgrades.reserve(n);
            for (u8 i = 0; i < n && rd.good(); ++i)
            {
                XrrStrView sv = rd.r_str();
                diff.upgrades.emplace_back(sv.ptr, sv.len);
            }
        }
        if (mask & INV_F_AMMO_TYPE)      diff.ammo_type      = rd.r_u8();
        // INV_F_GL_GRENADES is read here (after AMMO_TYPE, before the SE blob) even
        // though its bit (0x400) is higher than SE_DATA (0x200): no message combines
        // the two, and the variable-length blob must stay last.
        if (mask & INV_F_GL_GRENADES)    diff.gl_grenades    = rd.r_u8();
        // INV_F_SE_DATA is read LAST — flag-gated blob field.
        if (mask & INV_F_SE_DATA)
        {
            if (!xrr_read_se_blob_field(rd, diff.se_data_blob)) return;
        }
        if (!rd.good()) return;

        // Drift recovery: MUTATE for an unknown id means peer and host disagree
        // on which items exist. Demand a fresh snapshot, but rate-limit so a
        // burst of stale MUTATEs (e.g. just after a remove race) doesn't storm.
        PeerPlayerData* pd = mgr->peer_db().find(nick.c_str());
        const bool unknown = pd && pd->inventory.find(pid) == pd->inventory.end();
        if (unknown)
        {
            static std::unordered_map<HSteamNetConnection, u32> s_last_recover_ms;
            const u32 now = Device.dwTimeGlobal;
            u32& last = s_last_recover_ms[sender];
            if (last == 0 || (now - last) >= 5000)
            {
                last = now;
                mgr->send_rpc_to_conn(sender, XrrMsgType::REQUEST_INVENTORY, xr_vector<u8>{});
                Msg("[xrRazom][INV] MUTATE for unknown pid=%u from '%s' — REQUEST_INVENTORY (drift recovery)",
                    pid, nick.c_str());
            }
            return;
        }

        mgr->peer_db().on_item_mutate(nick.c_str(), pid, mask, diff);
        break;
    }
    default:
        Msg("! [xrRazom][INV] INV_ITEM_OP from '%s' with unknown op=%u pid=%u",
            nick.c_str(), (u32)op, pid);
        break;
    }
}

// ── PLAYER_QUICKSLOTS ────────────────────────────────────────────────────────

static void handle_player_quickslots(XrrReader& rd, HSteamNetConnection sender)
{
    xr_string slots[4];
    for (int i = 0; i < 4 && rd.good(); ++i)
    {
        XrrStrView sv = rd.r_str();
        slots[i].assign(sv.ptr, sv.len);
    }
    if (auto* mgr = XrrNetManager::get())
    {
        if (mgr->is_host())
        {
            xr_string nick = mgr->get_player_manager()->peer_nickname_by_conn(sender);
            if (!nick.empty())
            {
                mgr->peer_db().capture_quickslots(nick.c_str(), slots);
                Msg("[xrRazom] PLAYER_QUICKSLOTS from %s: [%s] [%s] [%s] [%s]",
                    nick.c_str(), slots[0].c_str(), slots[1].c_str(),
                    slots[2].c_str(), slots[3].c_str());
            }
        }
    }
}

// ── PEER_ANIM ────────────────────────────────────────────────────────────────

static void handle_peer_anim(lua_State* L, XrrReader& rd, HSteamNetConnection sender,
                             const xr_vector<u8>& raw)
{
    u64        sender_netid = rd.r_u64();
    XrrStrView motion      = rd.r_str();
    u8         flags        = rd.r_u8();
    float      duration     = rd.r_f32();
    XrrStrView sound        = rd.r_str();
    XrrStrView item_sv     = rd.r_str();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    // Class-agnostic resolve: item-use/gesture mirroring is shared. The proxy
    // plays the full stalker script-anim channel (body puppet + item prop);
    // the avatar plays the motion as its native one-shot torso overlay — clips
    // the actor OMF set lacks are silently skipped (sound still plays below).
    CGameObject* dummy = smart_cast<CGameObject*>(
        resolve_dummy_object(mgr, sender_netid, "PEER_ANIM"));
    CProxyStalker*  proxy  = smart_cast<CProxyStalker*>(dummy);
    CXrrPeerAvatar* avatar = proxy ? nullptr : smart_cast<CXrrPeerAvatar*>(dummy);
    if (!proxy && !avatar) return;
    if (proxy && !proxy->g_Alive()) return;
    if (avatar && !avatar->g_Alive()) return;

    char motion_buf[128];
    xrr_copy_strview(motion_buf, motion);

    char item_buf[128];
    xrr_copy_strview(item_buf, item_sv);

    if (proxy)
        proxy->play_peer_anim(motion_buf, flags, duration, item_buf);
    else
        avatar->play_use_anim(motion_buf, flags, duration, item_buf);

    if (sound.len > 0)
    {
        lua_pushlstring(L, sound.ptr, sound.len);
        Fvector p = dummy->Position();
        lua_createtable(L, 0, 3);
        lua_pushnumber(L, p.x); lua_setfield(L, -2, "x");
        lua_pushnumber(L, p.y); lua_setfield(L, -2, "y");
        lua_pushnumber(L, p.z); lua_setfield(L, -2, "z");
        lua_pushnumber(L, dummy->ID());
        xrr_lua_call_safe(L, "OnPlaySound", 3);
    }

    if (mgr->is_host())
        relay_reliable_to_others(mgr, sender, raw);
}

// ── PEER_PUSH ────────────────────────────────────────────────────────────────
// Host consumes locally if target == my snetid, otherwise relays to the target
// peer's connection (same routing pattern as PEER_GIVE_ITEM).  Target applies
// the push to its local actor only when AFK; the next PLAYER_STATE broadcasts
// the displacement.

static void handle_peer_push(XrrReader& rd)
{
    const u64   target_netid = rd.r_u64();
    const float dx           = rd.r_f32();
    const float dz           = rd.r_f32();

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    if (target_netid != mgr->get_my_snetid())
    {
        // Relay only on the host — peers shouldn't forward.
        if (mgr->is_host())
        {
            XrrWriter w;
            w.w_u64(target_netid);
            w.w_f32(dx);
            w.w_f32(dz);
            mgr->send_rpc_to(target_netid, XrrMsgType::PEER_PUSH, w.buf);
        }
        return;
    }

    if (!xrr_player_sync_is_afk()) return;

    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor || !actor->g_Alive()) return;
    if (actor->Holder()) return;                                // in vehicle
    if (actor->MovingState() & (mcClimb | mcJump | mcFall)) return;

    // Wire is supposed to be a unit horizontal vector — clamp out anything wild.
    const float mag = std::sqrtf(dx * dx + dz * dz);
    if (mag < 0.01f || mag > 2.0f) return;

    // PHSimpleCharacter::ApplyAcceleration normalises AddControlVel's magnitude
    // into one frame of standard walking force, so a single call only shoves
    // the actor ~1 cm.  xrr_player_sync_tick re-feeds the direction every tick
    // for PUSH_RESIDUAL_MS to produce a sustained nudge.
    constexpr u32 PUSH_RESIDUAL_MS = 250;

    auto& st = mgr->m_player_sync;
    const float inv = 1.0f / mag;
    st.push_residual_dir.set(dx * inv, 0.f, dz * inv);
    st.push_residual_ms = PUSH_RESIDUAL_MS;
}

// ── ACTOR_SHOTS ──────────────────────────────────────────────────────────────
// Reliable per-shell fire for a player's dummy — the player counterpart to NPC
// mirror NPC_SHOTS. Routed like PLAYER_STATE: a peer's shells reach the host,
// which relays them to the other peers; the host's own shells fan out via
// send_rpc_all. Each receiver resolves the sender's dummy (CProxyStalker OR
// CXrrPeerAvatar — fire_mirror_shells is CInventoryOwner-level) and replays the
// exact count. For the avatar the whole chain is native: inventory Action →
// FireStart → state_Fire (muzzle flash / sound / shells / tracers), bullets
// damage-free via SendHitAllowed's non-control-actor gate, fire torso pose via
// g_SetAnimation's eFire case.
static void handle_actor_shots(XrrReader& rd, HSteamNetConnection sender,
                               const xr_vector<u8>& raw)
{
    u64 sender_netid = rd.r_u64();
    u8  shells       = rd.r_u8();
    if (!rd.good()) return;

    auto* mgr = XrrNetManager::get();
    if (!mgr || !g_pGameLevel) return;

    // Host fans the originating peer's shells out to the other peers (so their
    // dummy of that player fires too), then applies to its own dummy below.
    if (mgr->is_host())
        relay_reliable_to_others(mgr, sender, raw);

    CObject* dummy_obj = resolve_dummy_object(mgr, sender_netid, "ACTOR_SHOTS");
    CEntityAlive* ea = smart_cast<CEntityAlive*>(dummy_obj);
    if (!ea || !ea->g_Alive()) return;
    CInventoryOwner* io = smart_cast<CInventoryOwner*>(dummy_obj);
    if (!io) return;

    fire_mirror_shells(mgr, io, shells);
}

// Co-op ping/tag.  Parse + apply lives in xrr_tag_sync.cpp (one file owns the
// wire format for both directions); host relays the raw message to the other
// peers — same any↔any fan-out as PULSE_ANOMALY.
static void handle_player_tag(XrrReader& rd, HSteamNetConnection sender,
                              const xr_vector<u8>& raw)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (!xrr_tag_apply_wire(rd)) return;   // malformed — don't relay
    if (mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
        relay_reliable_to_others(mgr, sender, raw);
}

// Co-op text chat.  Parse + push lives in xrr_chat.cpp (one file owns the wire
// format for both directions); host relays the raw message to the other peers
// — same any↔any fan-out as PLAYER_TAG.
static void handle_player_chat(XrrReader& rd, HSteamNetConnection sender,
                               const xr_vector<u8>& raw)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr) return;
    if (!xrr_chat_apply_wire(rd)) return;  // malformed — don't relay
    if (mgr->is_host() && sender != k_HSteamNetConnection_Invalid)
        relay_reliable_to_others(mgr, sender, raw);
}

// ── Dispatch ─────────────────────────────────────────────────────────────────

bool xrr_dispatch_player_sync_msg(lua_State* L, XrrMsgType type, XrrReader& rd,
                                  HSteamNetConnection sender, const xr_vector<u8>& raw)
{
    switch (type)
    {
    case XrrMsgType::PLAYER_STATE:          handle_player_state(rd, sender, raw);    return true;
    case XrrMsgType::PLAYER_EQUIPPED:       handle_player_equipped(rd, sender, raw); return true;
    case XrrMsgType::PLAYER_GRENADE_THROW:  handle_player_grenade_throw(rd, sender, raw); return true;
    case XrrMsgType::PLAYER_GRENADE_LINK:   handle_player_grenade_link(rd);          return true;
    case XrrMsgType::PLAYER_DIED:           handle_player_died(rd, sender, raw);     return true;
    case XrrMsgType::PLAYER_ITEM_DROP:      handle_player_item_drop(rd, sender);     return true;
    case XrrMsgType::PLAYER_ITEM_PICKUP:    handle_player_item_pickup(rd, sender);   return true;
    case XrrMsgType::PLAYER_INVENTORY:      handle_player_inventory(rd, sender);     return true;
    case XrrMsgType::REQUEST_INVENTORY:     handle_request_inventory();              return true;
    case XrrMsgType::INV_ITEM_OP:           handle_inv_item_op(rd, sender);          return true;
    case XrrMsgType::PLAYER_QUICKSLOTS:     handle_player_quickslots(rd, sender);    return true;
    case XrrMsgType::PEER_ANIM:             handle_peer_anim(L, rd, sender, raw);    return true;
    case XrrMsgType::PEER_PUSH:             handle_peer_push(rd);                    return true;
    case XrrMsgType::ACTOR_SHOTS:           handle_actor_shots(rd, sender, raw);     return true;
    case XrrMsgType::PLAYER_TAG:            handle_player_tag(rd, sender, raw);      return true;
    case XrrMsgType::PLAYER_CHAT:           handle_player_chat(rd, sender, raw);     return true;
    default:                                return false;
    }
}
