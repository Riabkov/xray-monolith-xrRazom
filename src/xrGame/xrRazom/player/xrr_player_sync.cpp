#include "stdafx.h"
#include "pch_script.h"
#include "xrr_player_sync.h"
#include "entity_alive.h"
#include "../mirror/xrr_mirror_helpers.h"
#include "../ai/xrr_ai_flags.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_rpc_player_sync.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_perf_stats.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_wounded.h"
#include "Actor.h"
#include "actor_defs.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "Inventory.h"
#include "Weapon.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include "WeaponKnife.h"
#include "Missile.h"
#include "WeaponAmmo.h"
#include "CustomDevice.h"
#include "PDA.h"
#include "Torch.h"
#include "eatable_item.h"
#include "Level.h"
#include "xr_level_controller.h"
#include "../xrEngine/CameraBase.h"
#include "../net/xrr_transport.h"

// Sender-local PLAYER_STATE period, ms (cvar xrr_player_sync_ms). Paired with the
// avatar's ~100 ms interpolation window: shorter periods flicker its locomotion clips.
int g_xrr_player_sync_ms = 60;
// Re-states the threshold-gated scalars a dropped packet leaves stale.
static const u32  HEARTBEAT_TICKS = 8;
static const float YAW_THRESH     = 0.035f; // ~2 deg in radians
static const float HEALTH_THRESH  = 0.01f;  // health is normalized 0..1
static const float RADIATION_THRESH = 0.05f;

// Lives for the process: the session boundary is xrr_player_sync_reset().
static XrrPlayerSyncState s_player_sync;

XrrPlayerSyncState& xrr_player_sync_state() { return s_player_sync; }

// isActorAccelerated() resolves the inverted mcAccel (clear = run).
extern bool isActorAccelerated(u32 mstate, bool ZoomMode);

// The head torch only: a hand-held light is a CFlashlight on the detector channel.
static bool xrr_actor_torch_on(CActor* actor)
{
    if (!actor) return false;
    if (CTorch* t = smart_cast<CTorch*>(actor->inventory().ItemFromSlot(TORCH_SLOT)))
        return t->torch_active();
    return false;
}

// vtier bits 0-1: 0 Stand, 1 Walk, 2 Run, 3 Sprint.
// bits 2-3: 0 ground, 1 jump begin, 2 falling, 3 landing. Receivers ignore it for avatars.
static const u8 VTIER_MOVE_MASK     = 0x03;
static const u8 VTIER_AIRBORNE_SHIFT = 2;

static u8 derive_player_vtier_from_intent(CActor* actor)
{
    const u32 mstate = actor->MovingState();

    u8 move = 0;
    if (mstate & mcAnyMove)
    {
        if (mstate & mcSprint)
            move = 3;
        else if (isActorAccelerated(mstate, actor->IsZoomAimingMode()))
            move = 2;
        else
            move = 1;
    }

    u8 airborne = 0;
    if (mstate & mcJump)
        airborne = 1;
    else if (mstate & mcFall)
        airborne = 2;
    else if (mstate & (mcLanding | mcLanding2))
        airborne = 3;

    return move | (airborne << VTIER_AIRBORNE_SHIFT);
}

// Not from Direction()/XFORM: that carries g_Orientate's strafe-lean delta, which
// the receiver would apply twice. Normalized because vehicle exit leaves it unbounded.
static float derive_body_yaw(CActor* actor)
{
    return -angle_normalize_signed(actor->xrr_model_yaw());
}

struct AvatarWeaponView { CInventoryItem* item = nullptr; u8 slot = NO_ACTIVE_SLOT; bool strapped = false; };

static void remember_inhand_slot(u8 slot)
{
    s_player_sync.last_inhand_slot = slot;
}

static AvatarWeaponView resolve_avatar_weapon(CActor* actor)
{
    AvatarWeaponView v;
    CInventory& inv = actor->inventory();

    PIItem active = inv.ActiveItem();
    const bool in_hand = active && !smart_cast<CPda*>(active)
        && (smart_cast<CWeapon*>(active) || smart_cast<CMissile*>(active));
    if (in_hand)
    {
        v.item = active;
        v.slot = static_cast<u8>(inv.GetActiveSlot());
        CWeapon* w = smart_cast<CWeapon*>(active);
        v.strapped = w && w->strapped_mode();
        remember_inhand_slot(v.slot);
        return v;
    }

    // Mid-switch shows the incoming weapon unslung, avoiding a strap/draw dance.
    const u8 next = static_cast<u8>(inv.GetNextActiveSlot());
    if (next != NO_ACTIVE_SLOT)
    {
        PIItem ni = inv.ItemFromSlot(next);
        if (ni && (smart_cast<CWeapon*>(ni) || smart_cast<CMissile*>(ni)))
        {
            v.item = ni;
            v.slot = next;
            v.strapped = false;
            remember_inhand_slot(next);
            return v;
        }
    }

    // can_be_strapped() is mandatory: weapon_bones throws on a weapon without strap bones.
    const u8 last = s_player_sync.last_inhand_slot;
    if (last != NO_ACTIVE_SLOT)
    {
        CWeapon* w = smart_cast<CWeapon*>(inv.ItemFromSlot(last));
        if (w && w->can_be_strapped())
        {
            v.item = w;
            v.slot = last;
            v.strapped = true;
        }
    }
    return v;
}

bool xrr_resolve_avatar_weapon_view(CActor* actor, xr_string& weapon_sec, u8& slot)
{
    weapon_sec.clear();
    slot = NO_ACTIVE_SLOT;
    if (!actor) return false;

    AvatarWeaponView wv = resolve_avatar_weapon(actor);
    if (!wv.item) return false;

    weapon_sec = wv.item->object().cNameSect().c_str();
    slot       = wv.slot;
    return true;
}

u8 derive_player_flags(CActor* actor)
{
    u8 flags = 0;

    if (actor->MovingState() & mcCrouch)
        flags |= FLAG_CROUCH;

    PIItem active = actor->inventory().ActiveItem();
    // By class, not PDA_SLOT: a PDA looted from the ruck is active without
    // occupying the slot.
    if (smart_cast<CPda*>(active))
        active = nullptr;
    if (CWeapon* w = smart_cast<CWeapon*>(active))
    {
        // A knife never sets bWorking, so it reads GetState(). Ranged weapons must
        // not: eFire lingers ~100 ms after release and turns a tap into a burst.
        bool is_knife = smart_cast<CWeaponKnife*>(w) != nullptr;
        if (w->IsWorking() || (is_knife && (w->GetState() == CWeapon::eFire || w->GetState() == CWeapon::eFire2)))
            flags |= FLAG_FIRING;
        if (w->GetState() == CWeapon::eReload)
            flags |= FLAG_RELOAD;
        if (Actor()->is_safemode())
            flags |= FLAG_SAFE;              // lowered weapon
        else
        {
            flags |= FLAG_MENTAL_LO;
            if (w->IsZoomed())
                flags |= FLAG_AIM;
        }
    }
    else if (smart_cast<CMissile*>(active))
    {
        // Throw wind-up and swing ride the reliable WPN_STATE_EDGE, not this sample.
        flags |= FLAG_MENTAL_LO;
    }
    else if (active)
    {
        flags |= FLAG_MENTAL_LO;
    }

    // The actor's own strapped_mode() is never set; the sling is derived.
    if (resolve_avatar_weapon(actor).strapped)
        flags |= FLAG_STRAPPED;

    return flags;
}

// Both PLAYER_STATE writers must use this, or a joiner loses the high-bit
// extensions until a delta happens to carry AI_FLAGS.
static u32 derive_player_mstate(CActor* actor)
{
    u32 mstate = actor->MovingState();
    if (xrr_wounded_local())
        mstate |= XRR_MSTATE_WOUNDED;
    return mstate;
}

// send_full's join seed differs deliberately: + AI_WEAPON_STATE, - PLAYER_PHYS.
static const u16 XRR_PLAYER_FULL_STATE_MASK =
      AI_POS | AI_YAW | AI_AIM | AI_HEALTH | AI_FLAGS
    | PLAYER_RADIATION | PLAYER_LEAN | PLAYER_VEL | PLAYER_PHYS;

static u16 compute_player_delta_mask(const XrrPlayerSyncState& st, bool is_heartbeat,
    const Fvector& vel, float torso_roll, float health, float radiation,
    u8 flags, u8 slot, u8 vtier, u32 mstate)
{
    // No AI_WEAPON_STATE even on a heartbeat: reload edges ride WPN_STATE_EDGE.
    if (is_heartbeat || !st.baseline_valid)
        return XRR_PLAYER_FULL_STATE_MASK;

    u16 mask = 0;

    // Pose ships every tick: the receiver's interpolation arms off PLAYER_PHYS and
    // is coherent only paired with AI_POS. Known gap: make_Interpolation never lerps
    // o_model, so a standing turn's legs still step.
    mask |= AI_POS | AI_YAW | AI_AIM | PLAYER_PHYS;

    if (std::fabsf(health - st.health) > HEALTH_THRESH)
        mask |= AI_HEALTH;
    if (flags != st.flags || slot != st.slot || vtier != st.vtier || mstate != st.mstate)
        mask |= AI_FLAGS;
    if (std::fabsf(radiation - st.radiation) > RADIATION_THRESH)
        mask |= PLAYER_RADIATION;
    if (std::fabsf(torso_roll - st.torso_roll) > YAW_THRESH)
        mask |= PLAYER_LEAN;

    // The baseline test ships the stop sample.
    static const float VEL_THRESH_SQ      = 0.05f * 0.05f;
    static const float VEL_DELTA_SQ       = 0.3f * 0.3f;
    const float cur_sq  = vel.square_magnitude();
    const float base_sq = st.vel.square_magnitude();
    Fvector dv; dv.sub(vel, st.vel);
    if (cur_sq > VEL_THRESH_SQ || base_sq > VEL_THRESH_SQ || dv.square_magnitude() > VEL_DELTA_SQ)
        mask |= PLAYER_VEL;

    return mask;
}

// Pushing an AFK player: sustained contact with an avatar sends PEER_PUSH; the
// target's own PLAYER_STATE carries the resulting move.

static constexpr u32   XRR_PUSH_AFK_MS       = 30000;
static constexpr float PUSH_DIST_MAX         = 1.2f;    // m, both capsule radii plus slop
static constexpr float PUSH_DY_MAX           = 2.0f;    // m, skips other floors
static constexpr float PUSH_DIR_DOT_MIN      = 0.3f;    // cos ~72 deg: strafe-walking still pushes
static constexpr u32   PUSH_CONTACT_MS       = 150;
static constexpr u32   PUSH_COOLDOWN_MS      = 250;

static void update_afk_counter(CActor* actor, XrrPlayerSyncState& st, u32 dt_ms)
{
    if (actor->MovingState() & mcAnyMove)
        st.afk_ms = 0;
    else
        st.afk_ms += dt_ms;
}

static void push_detection_tick(CActor* actor, XrrNetManager* mgr,
                                XrrPlayerSyncState& st, u32 dt_ms)
{
    const bool actor_moving = (actor->MovingState() & mcAnyMove) != 0;

    Fvector fwd = actor->Direction();
    fwd.y = 0.f;
    if (fwd.square_magnitude() < 1e-6f) return;
    fwd.normalize_safe();

    const Fvector apos = actor->Position();

    for (auto it = st.push_targets.begin(); it != st.push_targets.end();)
    {
        if (it->second.cooldown_ms > dt_ms) it->second.cooldown_ms -= dt_ms;
        else                                it->second.cooldown_ms = 0;
        ++it;
    }

    // The dummy registry, not XrrPlayerManager::peers(): that is empty on a peer.
    for (const auto& kv : mgr->dummies().netid_to_client())
    {
        const u64 target_netid = kv.first;
        const u16 client_id    = kv.second;

        CObject* obj = Level().Objects.net_Find(client_id);
        CEntityAlive* dummy = smart_cast<CEntityAlive*>(obj);
        if (!dummy || !dummy->g_Alive()) continue;

        const Fvector ppos = dummy->Position();
        Fvector delta;  delta.sub(ppos, apos);
        if (std::fabsf(delta.y) > PUSH_DY_MAX) continue;

        Fvector horiz = delta;  horiz.y = 0.f;
        const float dist = horiz.magnitude();
        if (dist >= PUSH_DIST_MAX) continue;

        auto& ts = st.push_targets[target_netid];

        bool contact = actor_moving;
        if (contact && dist > 0.001f)
        {
            Fvector to_proxy = horiz;  to_proxy.mul(1.f / dist);
            if (fwd.dotproduct(to_proxy) < PUSH_DIR_DOT_MIN)
                contact = false;
        }

        if (!contact)
        {
            ts.contact_ms = 0;
            continue;
        }

        ts.contact_ms += dt_ms;
        if (ts.contact_ms < PUSH_CONTACT_MS || ts.cooldown_ms > 0)
            continue;

        Fvector dir = horiz;  dir.mul(dist > 0.001f ? (1.f / dist) : 0.f);
        XrrWriter w;
        w.w_u64(target_netid);
        w.w_f32(dir.x);
        w.w_f32(dir.z);
        if (mgr->is_host())
            mgr->send_rpc_to(target_netid, XrrMsgType::PEER_PUSH, w.buf);
        else
            mgr->send_to_host_reliable(XrrMsgType::PEER_PUSH, w.buf);

        ts.contact_ms  = 0;
        ts.cooldown_ms = PUSH_COOLDOWN_MS;
    }
}

// The one PLAYER_STATE writer, shared by the tick sender and send_full.
struct XrrPlayerStateWire
{
    Fvector pos{ 0, 0, 0 };
    Fvector vel{ 0, 0, 0 };
    float   body_yaw{ 0 }, torso_yaw{ 0 }, torso_pitch{ 0 }, torso_roll{ 0 };
    float   health{ 0 }, radiation{ 0 };
    u8      flags{ 0 }, slot{ 0 }, vtier{ 0 };
    u32     mstate{ 0 };
    u8      weapon_state{ 0 }, weapon_substate{ 0 };
    Fvector     phys_lin_vel{ 0, 0, 0 };
    Fquaternion phys_quat{};
};

static void write_player_state(XrrWriter& w, u64 snetid, u16 mask, const XrrPlayerStateWire& s)
{
    w.w_u64(snetid);
    w.w_u16(mask);

    if (mask & AI_POS)
        w.w_vec3(s.pos);
    if (mask & AI_YAW)
        w.w_f32(s.body_yaw);
    if (mask & AI_AIM)
    {
        w.w_f32(s.torso_yaw);
        w.w_f32(s.torso_pitch);
    }
    if (mask & AI_HEALTH)
        w.w_f32(s.health);
    if (mask & AI_FLAGS)
    {
        w.w_u8(s.flags);
        w.w_u8(s.slot);
        w.w_u8(s.vtier);
        w.w_u32(s.mstate);   // PLAYER_STATE-only extension of the AI_FLAGS slice
    }
    if (mask & AI_WEAPON_STATE)
    {
        w.w_u8(s.weapon_state);
        w.w_u8(s.weapon_substate);
    }
    if (mask & PLAYER_RADIATION)
        w.w_f32(s.radiation);
    if (mask & PLAYER_LEAN)
        w.w_f32(s.torso_roll);
    if (mask & PLAYER_VEL)
        w.w_vec3(s.vel);
    // No position here: the receiver takes it from AI_POS and collapses
    // previous_position onto it.
    if (mask & PLAYER_PHYS)
    {
        w.w_vec3(s.phys_lin_vel);
        w.w_quat(s.phys_quat);
    }
}

void xrr_player_sync_on_local_death(XrrNetManager* mgr)
{
    auto& st = s_player_sync;
    if (!mgr || !mgr->is_session_active() || !st.last_alive) return;
    st.last_alive = false;
    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    mgr->send_up_or_fanout(XrrMsgType::PLAYER_DIED, w.buf);
}

void xrr_player_sync_tick(XrrNetManager* mgr)
{
    if (!mgr) return;
    if (!mgr->is_session_active()) return;
    if (!mgr->is_host() && !mgr->is_connected_to_host()) return;
    // Can fire from main_menu:Update after level teardown, before the session ends.
    if (!g_pGameLevel) return;

    auto& st = s_player_sync;

    // The cvar's registered range floor keeps the modulo below well-defined.
    const u32 send_period_ms = u32(g_xrr_player_sync_ms);
    st.send_accum_ms   += Device.dwTimeDelta;
    st.tick_elapsed_ms += Device.dwTimeDelta;
    if (st.baseline_valid && st.send_accum_ms < send_period_ms) return;
    const u32 tick_dt_ms = st.tick_elapsed_ms;
    st.tick_elapsed_ms = 0;
    // Modulo, not a subtraction: with frames longer than the period the
    // accumulator would grow without bound and hold the gate open for good.
    st.send_accum_ms %= send_period_ms;

    // Actor(), not CurrentViewEntity(): a cutscene SetViewEntity would read as a
    // dead actor. Dead means Die() ran, never a health sample: scripts hold
    // health at or below zero for whole frames before the wounded seam restores it.
    CActor* actor = Actor();
    if (!actor || actor->AlreadyDie())
    {
        // KillEntity latches AlreadyDie a frame or more before GE_DIE reaches
        // Die(), and skips Die() on an actor already being destroyed; the edge
        // must fire when the stream freezes.
        if (actor) xrr_player_sync_on_local_death(mgr);
        st.afk_ms = 0;
        st.push_targets.clear();
        return;
    }
    st.last_alive = true;

    update_afk_counter(actor, st, tick_dt_ms);
    push_detection_tick(actor, mgr, st, tick_dt_ms);

    if (st.push_residual_ms > 0)
    {
        // Only sets the SetMaximumVelocity(accel/10) cap (~15 m/s), which must
        // exceed the pusher's ~5 m/s or the shove is invisible.
        constexpr float PUSH_VEL_CAP = 150.f;
        Fvector v = st.push_residual_dir;
        v.mul(PUSH_VEL_CAP);
        actor->character_physics_support()->movement()->AddControlVel(v);
        if (st.push_residual_ms > tick_dt_ms) st.push_residual_ms -= tick_dt_ms;
        else                                  st.push_residual_ms = 0;
    }

    Fvector pos = actor->Position();
    // Commanded acceleration, not achieved velocity: that reads ~0 while the actor
    // is locally blocked yet still pressing forward.
    Fvector vel = actor->GetMovementSpeed();

    float body_yaw = derive_body_yaw(actor);

    CCameraBase* cam = actor->cam_Active();
    float torso_yaw = cam ? cam->yaw : body_yaw;
    float torso_pitch = cam ? cam->pitch : 0.f;
    float torso_roll = actor->Orientation().roll;  // lean

    float health = actor->GetfHealth();
    float radiation = actor->g_Radiation();
    u8 flags = derive_player_flags(actor);
    u8 slot = static_cast<u8>(actor->inventory().GetActiveSlot());
    // A held PDA's pose rides the detector channel.
    if (smart_cast<CPda*>(actor->inventory().ActiveItem()))
        slot = NO_ACTIVE_SLOT;
    u8 vtier = derive_player_vtier_from_intent(actor);

    u32 mstate = derive_player_mstate(actor);

    st.tick_count++;
    bool is_heartbeat = (st.tick_count % HEARTBEAT_TICKS == 0);
    u16 mask = compute_player_delta_mask(st, is_heartbeat, vel, torso_roll, health,
                                         radiation, flags, slot, vtier, mstate);

    // Always re-stated (7 B) so a dropped movement edge heals on the next packet;
    // the receiver is edge-guarded.
    mask |= AI_FLAGS;

    XrrPlayerStateWire ws;
    ws.pos             = pos;
    ws.vel             = vel;
    ws.body_yaw        = body_yaw;
    ws.torso_yaw       = torso_yaw;
    ws.torso_pitch     = torso_pitch;
    ws.torso_roll      = torso_roll;
    ws.health          = health;
    ws.radiation       = radiation;
    ws.flags           = flags;
    ws.slot            = slot;
    ws.vtier           = vtier;
    ws.mstate          = mstate;
    ws.phys_quat.x = ws.phys_quat.y = ws.phys_quat.z = 0.f; ws.phys_quat.w = 1.f;
    if (mask & PLAYER_PHYS)
    {
        if (CPHSynchronize* sync = actor->PHGetSyncItem(0))
        {
            SPHNetState s;
            sync->get_State(s);
            ws.phys_lin_vel = s.linear_vel;
            ws.phys_quat    = s.quaternion;
        }
    }

    XrrWriter w;
    write_player_state(w, mgr->get_my_snetid(), mask, ws);

    if (mgr->is_host())
    {
        mgr->send_rpc_all_unreliable(XrrMsgType::PLAYER_STATE, w.buf);
    }
    else
    {
        mgr->send_to_host_unreliable(XrrMsgType::PLAYER_STATE, w.buf);
    }

    st.vel = vel;
    st.torso_roll = torso_roll;
    st.health = health;
    st.radiation = radiation;
    st.flags = flags;
    st.slot = slot;
    st.vtier = vtier;
    st.mstate = mstate;
    st.baseline_valid = true;
}

void xrr_player_sync_send_full(XrrNetManager* mgr, u64 to_netid)
{
    if (!mgr) return;
    if (!mgr->is_session_active()) return;

    CActor* actor = Actor();
    if (!actor) return;

    XrrPlayerStateWire ws;
    ws.pos = actor->Position();
    ws.vel = actor->GetMovementSpeed();

    ws.body_yaw = derive_body_yaw(actor);

    CCameraBase* cam = actor->cam_Active();
    ws.torso_yaw   = cam ? cam->yaw : ws.body_yaw;
    ws.torso_pitch = cam ? cam->pitch : 0.f;
    ws.torso_roll  = actor->Orientation().roll;

    ws.health    = actor->GetfHealth();
    ws.radiation = actor->g_Radiation();
    ws.flags     = derive_player_flags(actor);
    ws.slot      = static_cast<u8>(actor->inventory().GetActiveSlot());
    ws.vtier  = s_player_sync.vtier;
    ws.mstate = derive_player_mstate(actor);

    // The only AI_WEAPON_STATE ever sent: a joiner arriving mid-reload needs it.
    ws.weapon_state = ws.weapon_substate = 0;
    if (CWeapon* aw = smart_cast<CWeapon*>(actor->inventory().ActiveItem()))
    {
        ws.weapon_state    = static_cast<u8>(aw->GetState() & 0xFF);
        ws.weapon_substate = static_cast<u8>(aw->GetReloadState() & 0xFF);
    }

    const u16 mask = AI_POS | AI_YAW | AI_AIM | AI_HEALTH | AI_FLAGS | AI_WEAPON_STATE
                   | PLAYER_RADIATION | PLAYER_LEAN | PLAYER_VEL;

    XrrWriter w;
    write_player_state(w, mgr->get_my_snetid(), mask, ws);

    if (mgr->is_host())
    {
        HSteamNetConnection conn = k_HSteamNetConnection_Invalid;
        for (const auto& peer : mgr->get_player_manager()->peers())
        {
            if (peer.netid == to_netid)
            {
                conn = peer.conn;
                break;
            }
        }

        if (conn != k_HSteamNetConnection_Invalid)
        {
            xr_vector<u8> pkt;
            pkt.push_back(static_cast<u8>(XrrMsgType::PLAYER_STATE));
            pkt.insert(pkt.end(), w.buf.begin(), w.buf.end());

            SteamNetworkingSockets()->SendMessageToConnection(
                conn,
                pkt.data(), pkt.size(),
                k_nSteamNetworkingSend_Reliable,
                nullptr);

            Msg("[xrRazom][player-sync] send_full to peer=%llu", to_netid);
        }
    }
    else
    {
        mgr->send_to_host_reliable(XrrMsgType::PLAYER_STATE, w.buf);
        Msg("[xrRazom][player-sync] send_full to host (reliable)");
    }

    // poll_equipped sends only on change, so a joiner needs the full set now.
    {
        xr_string        weapon_sec;
        AvatarWeaponView wv          = resolve_avatar_weapon(actor);
        u8               active_slot = wv.slot;
        if (wv.item)
            weapon_sec = wv.item->object().cNameSect().c_str();

        xrr_player_sync_send_equipped(mgr, weapon_sec.c_str(), active_slot,
                                      wv.item ? static_cast<u16>(wv.item->object().ID())
                                              : u16(-1));
    }
}

void xrr_player_sync_reset()
{
    s_player_sync = XrrPlayerSyncState{};
    Msg("[xrRazom][player-sync] reset");
}

bool xrr_player_sync_is_afk()
{
    return s_player_sync.afk_ms >= XRR_PUSH_AFK_MS;
}

static xr_string read_active_detector_section(CActor* actor)
{
    if (PIItem det = actor->inventory().ItemFromSlot(DETECTOR_SLOT))
    {
        CCustomDevice* dev = smart_cast<CCustomDevice*>(det);
        if (dev && dev->GetState() != CHUDState::eHidden)
            return det->object().cNameSect().c_str();
    }
    if (PIItem binoc = actor->inventory().ItemFromSlot(BINOCULAR_SLOT))
    {
        CHudItemObject* hud = smart_cast<CHudItemObject*>(binoc);
        if (hud && hud->GetState() != CHUDState::eHidden)
            return binoc->object().cNameSect().c_str();
    }
    // ActiveItem(), not PDA_SLOT: a PDA looted from the ruck never occupies the slot.
    if (PIItem active = actor->inventory().ActiveItem())
    {
        // Section via active->object(): CPda::object() is ambiguous.
        CPda* pda = smart_cast<CPda*>(active);
        if (pda && pda->GetState() != CHUDState::eHidden)
            return active->object().cNameSect().c_str();
    }
    return xr_string();
}

static u16 slot_item_id(CActor* actor, u16 slot)
{
    PIItem item = actor->inventory().ItemFromSlot(slot);
    return item ? static_cast<u16>(item->object().ID()) : u16(-1);
}

void xrr_player_sync_send_equipped(XrrNetManager* mgr,
                                   pcstr weapon_section, u8 slot,
                                   u16 weapon_item_id)
{
    if (!mgr || !mgr->is_session_active()) return;
    if (!g_pGameLevel) return;
    // Never send without an actor: blanks on this channel wipe the host's PeerDb gear.
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor) return;

    pcstr     visual_pc = actor->cNameVisual().c_str();
    xr_string visual    = visual_pc ? visual_pc : "";
    xr_string armor_sec;
    if (PIItem outfit = actor->inventory().ItemFromSlot(OUTFIT_SLOT))
        armor_sec = outfit->object().cNameSect().c_str();

    u8 addon_state = 0;
    u8 fire_mode_index = 0;
    u8 gl_mode = 0;
    u8 torch_on = 0;
    xr_string detector_sec;
    // Constant, so a torch upgrade never respawns the avatar's torch.
    xr_string torch_sec = "device_torch";
    if (CWeaponMagazined* wpn = smart_cast<CWeaponMagazined*>(actor->inventory().ActiveItem()))
    {
        addon_state     = wpn->GetAddonsState();
        fire_mode_index = static_cast<u8>(wpn->GetFireModeIndex());
        if (CWeaponMagazinedWGrenade* gl = smart_cast<CWeaponMagazinedWGrenade*>(wpn))
            gl_mode = gl->GetGrenadeLauncherMode() ? 1 : 0;
    }
    detector_sec = read_active_detector_section(actor);
    if (xrr_actor_torch_on(actor))
        torch_on = 1;

    xr_string helmet_sec;
    if (PIItem helm = actor->inventory().ItemFromSlot(HELMET_SLOT))
        helmet_sec = helm->object().cNameSect().c_str();

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());
    w.w_str(visual.c_str());
    w.w_str(armor_sec.c_str());
    w.w_str(weapon_section ? weapon_section : "");
    w.w_u8(slot);
    w.w_u8(addon_state);
    w.w_str(detector_sec.c_str());
    w.w_u8(fire_mode_index);
    w.w_u8(gl_mode);
    w.w_u8(torch_on);
    w.w_str(torch_sec.c_str());
    w.w_u32(actor->get_money());
    w.w_str(helmet_sec.c_str());
    // Ids, because a section cannot tell two alike items apart.
    w.w_u16(weapon_item_id);
    w.w_u16(slot_item_id(actor, OUTFIT_SLOT));
    w.w_u16(slot_item_id(actor, HELMET_SLOT));

    mgr->send_up_or_fanout(XrrMsgType::PLAYER_EQUIPPED, w.buf);
}

void xrr_player_sync_poll_equipped(XrrNetManager* mgr)
{
    if (!mgr || !mgr->is_session_active()) return;
    if (!g_pGameLevel) return;

    // 4 Hz: last state wins, so the throttle costs only latency.
    {
        auto& stt = s_player_sync;
        const u32 now = Device.dwTimeGlobal;
        if (now < stt.equipped_next_poll_ms) return;
        stt.equipped_next_poll_ms = now + 250;
        ++xrr_stats().equipped_polls;
    }

    // Mid-restore state would wipe the host's PeerDb gear.
    if (mgr->pending_restore().has_pending()) return;

    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor) return;

    auto& st = s_player_sync;

    pcstr visual_pc = actor->cNameVisual().c_str();
    xr_string visual = visual_pc ? visual_pc : "";

    const u16 outfit_id = slot_item_id(actor, OUTFIT_SLOT);
    const u16 helmet_id = slot_item_id(actor, HELMET_SLOT);

    AvatarWeaponView wv = resolve_avatar_weapon(actor);
    CInventoryItem* witem = wv.item;
    u8              slot  = wv.slot;

    xr_string weapon_sec;
    u8        addon_state = 0;
    s8        fire_mode_index = 0;
    if (witem)
    {
        weapon_sec = witem->object().cNameSect().c_str();

        // Holster/equip is async: the active slot and ActiveItem() can disagree
        // for a tick, and that pair is one the receiver can't satisfy.
        if (slot > 0)
        {
            PIItem slot_item = actor->inventory().ItemFromSlot(slot);
            if (!slot_item || slot_item->object_id() != witem->object_id())
                return;
        }

        if (CWeaponMagazined* wpn = smart_cast<CWeaponMagazined*>(witem))
        {
            addon_state = wpn->GetAddonsState();
            fire_mode_index = static_cast<s8>(wpn->GetFireModeIndex());
        }
        else if (CWeapon* wpn = smart_cast<CWeapon*>(witem))
        {
            addon_state = wpn->GetAddonsState();
        }
    }

    xr_string detector_sec = read_active_detector_section(actor);

    bool      torch_on  = xrr_actor_torch_on(actor);
    xr_string torch_sec = "device_torch";

    // Seeds silently: send_full already shipped the initial state.
    if (!st.equipped_baseline_valid)
    {
        st.last_visual           = visual;
        st.last_outfit_id        = outfit_id;
        st.last_helmet_id        = helmet_id;
        st.last_weapon_sec       = weapon_sec;
        st.last_slot             = slot;
        st.last_addon_state      = addon_state;
        st.last_detector_sec     = detector_sec;
        st.last_fire_mode_index  = fire_mode_index;
        st.last_torch_on         = torch_on;
        st.last_torch_sec        = torch_sec;
        st.equipped_baseline_valid = true;
        if (!st.equipped_force_send)
            return;
    }

    bool visual_changed     = (st.last_visual           != visual);
    bool outfit_changed     = (st.last_outfit_id        != outfit_id);
    bool helmet_changed     = (st.last_helmet_id        != helmet_id);
    bool weapon_changed     = (st.last_weapon_sec       != weapon_sec);
    bool slot_changed       = (st.last_slot             != slot);
    bool addon_changed      = (st.last_addon_state      != addon_state);
    bool detector_changed   = (st.last_detector_sec     != detector_sec);
    bool fire_mode_changed  = (st.last_fire_mode_index  != fire_mode_index);
    bool torch_changed      = (st.last_torch_on         != torch_on)
                           || (st.last_torch_sec        != torch_sec);

    // gl_mode is not a trigger: a GL toggle rides WPN_STATE_EDGE.
    if (!st.equipped_force_send
        && !visual_changed && !outfit_changed && !helmet_changed && !weapon_changed
        && !slot_changed && !addon_changed && !detector_changed
        && !fire_mode_changed && !torch_changed)
        return;
    st.equipped_force_send = false;

    xrr_player_sync_send_equipped(mgr, weapon_sec.c_str(), slot,
                                  witem ? static_cast<u16>(witem->object().ID()) : u16(-1));

    st.last_visual           = visual;
    st.last_outfit_id        = outfit_id;
    st.last_helmet_id        = helmet_id;
    st.last_weapon_sec       = weapon_sec;
    st.last_slot             = slot;
    st.last_addon_state      = addon_state;
    st.last_detector_sec     = detector_sec;
    st.last_fire_mode_index  = fire_mode_index;
    st.last_torch_on         = torch_on;
    st.last_torch_sec        = torch_sec;
}

// Recovery only: ITEM_INTENT carries live changes.
static void send_inventory_snapshot(XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor || !actor->g_Alive()) return;

    XrrWriter w;
    w.w_u32(actor->get_money());

    size_t count_pos = w.buf.size();
    w.w_u16(0);

    u16 item_count = 0;
    for (PIItem pi : actor->inventory().m_all)
    {
        if (!pi) continue;
        pcstr sec = pi->object().cNameSect().c_str();
        if (!sec || !sec[0]) continue;

        const u8 slot  = static_cast<u8>(std::min(pi->CurrSlot(), u16(0xFE)));
        const u8 place = static_cast<u8>(pi->CurrPlace());

        PeerInventoryItem it = xrr_peer_item_from_snapshot(
            static_cast<u32>(pi->object().ID()), XrrItemSnapshot::from_item(pi), slot, place);
        // count is the box stack and is read back only through cast_item_ammo;
        // for anything else it is 1, not the snapshot's zero.
        if (!smart_cast<CWeaponAmmo*>(&pi->object()))
            it.count = 1;
        it.write_entry(w);
        ++item_count;
    }

    std::memcpy(&w.buf[count_pos], &item_count, sizeof(u16));

    for (int i = 0; i < 4; ++i)
        w.w_str(ACTOR_DEFS::g_quick_use_slots[i]);

    mgr->send_to_host_reliable(XrrMsgType::PLAYER_INVENTORY, w.buf);
}

void xrr_player_inventory_tick(XrrNetManager* mgr)
{
    if (mgr->is_host()) return;
    if (!mgr->is_game_loaded()) return;
    if (mgr->pending_restore().has_pending()) return;

    XrrPlayerSyncState& st = s_player_sync;
    if (!st.inv_force_send) return;

    send_inventory_snapshot(mgr);
    st.inv_force_send = false;
}

void xrr_player_inventory_send_now(XrrNetManager* mgr)
{
    s_player_sync.inv_force_send = true;
    xrr_player_inventory_tick(mgr);
}

void xrr_player_quickslots_poll(XrrNetManager* mgr)
{
    if (!mgr || mgr->is_host()) return;
    if (!mgr->is_session_active() || !mgr->is_game_loaded()) return;

    auto& st = s_player_sync;

    if (!st.quick_slots_baseline_valid)
    {
        for (int i = 0; i < 4; ++i)
            st.last_quick_slots[i] = ACTOR_DEFS::g_quick_use_slots[i];
        st.quick_slots_baseline_valid = true;
        return;
    }

    bool changed = false;
    for (int i = 0; i < 4; ++i)
    {
        if (st.last_quick_slots[i] != ACTOR_DEFS::g_quick_use_slots[i])
        {
            changed = true;
            break;
        }
    }
    if (!changed) return;

    XrrWriter w;
    for (int i = 0; i < 4; ++i)
    {
        w.w_str(ACTOR_DEFS::g_quick_use_slots[i]);
        st.last_quick_slots[i] = ACTOR_DEFS::g_quick_use_slots[i];
    }

    mgr->send_to_host_reliable(XrrMsgType::PLAYER_QUICKSLOTS, w.buf);
}

// The local actor ate an item: mirror it as an avatar gesture. Branch order is
// load-bearing: tablets first among i_medical, cigars before drinks.
void xrr_on_actor_item_use(pcstr section)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || !mgr->is_session_active()) return;
    if (!section || !section[0]) return;

    // FDDA eats this hidden dummy after every real item to swallow the use sound.
    if (0 == xr_strcmp(section, "items_anm_dummy")) return;

    if (!pSettings->line_exist(section, "kind")) return;
    pcstr kind = pSettings->r_string(section, "kind");
    if (!kind) return;

    auto has = [section](pcstr sub) { return strstr(section, sub) != nullptr; };
    auto isk = [kind](pcstr k)      { return 0 == xr_strcmp(kind, k); };
    auto iss = [section](pcstr s)   { return 0 == xr_strcmp(section, s); };

    const bool medical = isk("i_medical");
    const bool cigar   = has("cigar");

    pcstr motion = nullptr;
    float dur    = 0.f;
    bool  stock_torso = false;   // full-body stock clip, forced onto the torso (wire flag 0x10)

    if (medical && (has("drug_") || iss("antirad_kalium") || iss("yadylin") || iss("akvatab")))
    {                                                               // IsTablets
        motion = "xrr_use_tablets"; dur = 2.0f;
    }
    else if ((isk("i_food") || isk("i_drink")) && cigar)            // IsCigar: smokables are i_drink
    {
        // dur matches the clip (199 frames at 30 fps) so the hold releases with it.
        motion = "stoya_kurit_in2"; dur = 6.6f; stock_torso = true;
    }
    else if (isk("i_drink"))                                         // IsDrink
    {
        motion = "xrr_use_drink"; dur = 2.0f;
    }
    else if (isk("i_food") || isk("i_mutant_cooked"))               // IsFood
    {
        motion = "xrr_use_eat"; dur = 2.0f;
    }
    else if (medical && (has("glucose") || has("morphine") || has("analgetic")
             || has("rebirth") || has("adrenaline") || has("stimpack") || has("salicidic")))
    {                                                               // IsDrugs
        motion = "xrr_use_drug"; dur = 3.5f;
    }
    else if (medical && (has("bandage") || has("jgut")))            // IsBandages
    {
        motion = "xrr_use_bandage"; dur = 4.0f;
    }
    else if (medical && has("medkit"))                              // IsMedKit
    {
        motion = "xrr_use_medkit"; dur = 5.0f;
    }
    else if (medical)                                               // IsMedical (catch-all)
    {
        motion = "xrr_use_drug"; dur = 3.5f;
    }

    if (!motion) return;
    if (stock_torso)
        xrr_player_send_anim_torso_item(mgr, motion, dur, "", section);
    else
        xrr_player_send_anim_item(mgr, motion, dur, "", section);
}
