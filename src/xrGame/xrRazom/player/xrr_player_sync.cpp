#include "stdafx.h"
#include "pch_script.h"
#include "xrr_player_sync.h"
#include "xrr_emote.h"
#include "entity_alive.h"
#include "../mirror/xrr_mirror_helpers.h"
#include "../ai/xrr_ai_flags.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../net/xrr_send.h"
#include "../net/xrr_rpc_player_sync.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_perf_stats.h"
#include "../core/xrr_roles.h"
#include "../sync/xrr_item_snapshot.h"
#include "../sync/xrr_item_se_data.h"
#include "../sync/xrr_possession.h"
#include "../sync/xrr_wounded.h"
#include "Actor.h"
#include "actor_defs.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "holder_custom.h"
#include "Inventory.h"
#include "Weapon.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include "WeaponKnife.h"
#include "Missile.h"
#include "WeaponAmmo.h"
#include "CustomDevice.h"
#include "Flashlight.h"
#include "PDA.h"
#include "Torch.h"
#include "eatable_item.h"
#include "Level.h"
#include "xr_level_controller.h"
#include "../xrEngine/CameraBase.h"
#include "../Include/xrRender/KinematicsAnimated.h"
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

// send_full's join seed differs deliberately: + AI_WEAPON_STATE, - PLAYER_PHYS.
static const u16 XRR_PLAYER_FULL_STATE_MASK =
      AI_POS | AI_YAW | AI_AIM | AI_HEALTH | AI_FLAGS
    | PLAYER_RADIATION | PLAYER_LEAN | PLAYER_VEL | PLAYER_PHYS;

XrrPlayerSyncState& xrr_player_sync_state() { return s_player_sync; }

static u8 xrr_actor_lights(CActor* actor)
{
    u8 lights = 0;
    if (CTorch* torch = smart_cast<CTorch*>(actor->inventory().ItemFromSlot(TORCH_SLOT)))
        if (torch->torch_active()) lights |= XRR_LIGHT_HEAD_TORCH;
    if (CFlashlight* flashlight = smart_cast<CFlashlight*>(actor->inventory().ItemFromSlot(DETECTOR_SLOT)))
        if (flashlight->IsWorking()) lights |= XRR_LIGHT_HAND_LIGHT;
    return lights;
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

// A PDA's pose rides the detector channel. Wearable Devices' empty hands (an
// anim_item WP_BINOC) reach the avatar's inventory, so only anim_item keeps them
// undrawn; the bolt is anim_item too, which is why missiles skip the check.
static bool avatar_can_hold(PIItem item)
{
    if (!item || smart_cast<CPda*>(item)) return false;
    if (smart_cast<CMissile*>(item)) return true;
    if (!smart_cast<CWeapon*>(item)) return false;
    return !xrr_section_is_anim_item(item->object().cNameSect().c_str());
}

u8 xrr_avatar_hand_slot(CActor* actor)
{
    CInventory& inv = actor->inventory();
    return avatar_can_hold(inv.ActiveItem()) ? static_cast<u8>(inv.GetActiveSlot()) : NO_ACTIVE_SLOT;
}

static AvatarWeaponView resolve_avatar_weapon(CActor* actor)
{
    AvatarWeaponView view;
    CInventory& inv = actor->inventory();

    PIItem active = inv.ActiveItem();
    if (avatar_can_hold(active))
    {
        view.item = active;
        view.slot = static_cast<u8>(inv.GetActiveSlot());
        CWeapon* weapon = smart_cast<CWeapon*>(active);
        view.strapped = weapon && weapon->strapped_mode();
        remember_inhand_slot(view.slot);
        return view;
    }

    // Mid-switch shows the incoming weapon unslung, avoiding a strap/draw dance.
    const u8 next = static_cast<u8>(inv.GetNextActiveSlot());
    if (next != NO_ACTIVE_SLOT)
    {
        PIItem ni = inv.ItemFromSlot(next);
        if (avatar_can_hold(ni))
        {
            view.item = ni;
            view.slot = next;
            view.strapped = false;
            remember_inhand_slot(next);
            return view;
        }
    }

    // can_be_strapped() is mandatory: weapon_bones throws on a weapon without strap bones.
    const u8 last = s_player_sync.last_inhand_slot;
    if (last != NO_ACTIVE_SLOT)
    {
        CWeapon* weapon = smart_cast<CWeapon*>(inv.ItemFromSlot(last));
        if (weapon && weapon->can_be_strapped())
        {
            view.item = weapon;
            view.slot = last;
            view.strapped = true;
        }
    }
    return view;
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
    if (CWeapon* weapon = smart_cast<CWeapon*>(active))
    {
        // A knife never sets bWorking, so it reads GetState(). Ranged weapons must
        // not: eFire lingers ~100 ms after release and turns a tap into a burst.
        bool is_knife = smart_cast<CWeaponKnife*>(weapon) != nullptr;
        if (weapon->IsWorking() || (is_knife && (weapon->GetState() == CWeapon::eFire || weapon->GetState() == CWeapon::eFire2)))
            flags |= FLAG_FIRING;
        if (weapon->GetState() == CWeapon::eReload)
            flags |= FLAG_RELOAD;
        if (Actor()->is_safemode())
            flags |= FLAG_SAFE;              // lowered weapon
        else
        {
            flags |= FLAG_MENTAL_LO;
            if (weapon->IsZoomed())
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

// Both PLAYER_STATE writers use this, so the join seed carries the high-bit extensions too.
static u32 derive_player_mstate(CActor* actor)
{
    u32 mstate = actor->MovingState();
    if (xrr_wounded_local())
        mstate |= XRR_MSTATE_WOUNDED;
    if (actor->Holder() && actor->Holder()->cast_car())
        mstate |= XRR_MSTATE_SEATED;
    return mstate;
}

static u16 compute_player_delta_mask(const XrrPlayerSyncState& st, bool is_heartbeat,
    const Fvector& vel, float torso_roll, float health, float radiation,
    u8 flags, u8 slot, u32 mstate)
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
    if (flags != st.flags || slot != st.slot || mstate != st.mstate)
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

// Played torso only, so the legs keep walking through it.
static constexpr pcstr OUTFIT_GESTURE = "xrr_leer_outfit";

// FDDA (and FDDA Redone) spawn this hidden dummy into the actor as the use clip
// starts, and eat it right after the real item to swallow the vanilla use sound.
static constexpr pcstr XRR_USE_ANIM_DUMMY = "items_anm_dummy";

// A use-animation mod's own wait for the hands to free up precedes its dummy.
static constexpr u32 XRR_VETOED_USE_TTL_MS   = 5000;
// Outlives the longest clip, in case the dummy's eat never comes.
static constexpr u32 XRR_GESTURED_USE_TTL_MS = 20000;

static void update_afk_counter(CActor* actor, XrrPlayerSyncState& st, u32 dt_ms)
{
    if (actor->MovingState() & mcAnyMove)
        st.afk_ms = 0;
    else
        st.afk_ms += dt_ms;
}

static void send_push(XrrHost& host, u64 target_netid, const xr_vector<u8>& payload)
{
    xrr_send_to(host, target_netid, XrrMsgType::PEER_PUSH, payload);
}

static void send_push(XrrPeer& peer, u64, const xr_vector<u8>& payload)
{
    xrr_send(peer, XrrMsgType::PEER_PUSH, payload);
}

template <class Role>
static void push_detection_tick(CActor* actor, Role& role, XrrPlayerSyncState& st, u32 dt_ms)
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
    for (const auto& kv : role.net.dummies().netid_to_id())
    {
        const u64 target_netid = kv.first;
        const u16 avatar_id    = kv.second;

        CObject* obj = Level().Objects.net_Find(avatar_id);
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
        XrrWriter writer;
        writer.w_u64(target_netid);
        writer.w_f32(dir.x);
        writer.w_f32(dir.z);
        send_push(role, target_netid, writer.buf);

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
    u8      flags{ 0 }, slot{ 0 };
    u32     mstate{ 0 };
    u8      weapon_state{ 0 }, weapon_substate{ 0 };
    Fvector     phys_lin_vel{ 0, 0, 0 };
    Fquaternion phys_quat{};
};

static void write_player_state(XrrWriter& writer, u64 snetid, u16 mask, const XrrPlayerStateWire& state)
{
    writer.w_u64(snetid);
    writer.w_u16(++s_player_sync.state_seq);
    writer.w_u16(mask);

    if (mask & AI_POS)
        writer.w_vec3(state.pos);
    if (mask & AI_YAW)
        writer.w_f32(state.body_yaw);
    if (mask & AI_AIM)
    {
        writer.w_f32(state.torso_yaw);
        writer.w_f32(state.torso_pitch);
    }
    if (mask & AI_HEALTH)
        writer.w_f32(state.health);
    if (mask & AI_FLAGS)
    {
        writer.w_u8(state.flags);
        writer.w_u8(state.slot);
        writer.w_u32(state.mstate);   // PLAYER_STATE-only extension of the AI_FLAGS slice
    }
    if (mask & AI_WEAPON_STATE)
    {
        writer.w_u8(state.weapon_state);
        writer.w_u8(state.weapon_substate);
    }
    if (mask & PLAYER_RADIATION)
        writer.w_f32(state.radiation);
    if (mask & PLAYER_LEAN)
        writer.w_f32(state.torso_roll);
    if (mask & PLAYER_VEL)
        writer.w_vec3(state.vel);
    // No position here: the receiver takes it from AI_POS and collapses
    // previous_position onto it.
    if (mask & PLAYER_PHYS)
    {
        writer.w_vec3(state.phys_lin_vel);
        writer.w_quat(state.phys_quat);
    }
    // Upstream lag, last so the host's relay can restate it in place: none from the owner.
    writer.w_u16(0);
}

// last_alive clears only once the edge went out, so the dead-actor tick retries it.
static void on_local_death(XrrHost& host)
{
    if (!s_player_sync.last_alive) return;
    XrrWriter writer;
    writer.w_u64(host.net.get_my_snetid());
    if (xrr_send(host, XrrMsgType::PLAYER_DIED, writer.buf))
        s_player_sync.last_alive = false;
}

static void on_local_death(XrrPeer& peer)
{
    if (!s_player_sync.last_alive) return;
    XrrWriter writer;
    writer.w_u64(peer.net.get_my_snetid());
    if (xrr_send(peer, XrrMsgType::PLAYER_DIED, writer.buf))
        s_player_sync.last_alive = false;
}

void xrr_player_sync_on_local_death()
{
    if (XrrHost* host = xrr_host())
        on_local_death(*host);
    else if (XrrPeer* peer = xrr_peer())
        on_local_death(*peer);
}

static void send_player_state(XrrHost& host, const xr_vector<u8>& payload)
{
    xrr_send_unreliable(host, XrrMsgType::PLAYER_STATE, payload);
}

static void send_player_state(XrrPeer& peer, const xr_vector<u8>& payload)
{
    xrr_send_unreliable(peer, XrrMsgType::PLAYER_STATE, payload);
}

template <class Role>
static void player_sync_tick(Role& role)
{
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
        if (actor)
            on_local_death(role);
        st.afk_ms = 0;
        st.push_targets.clear();
        return;
    }
    st.last_alive = true;

    update_afk_counter(actor, st, tick_dt_ms);

    // Seated, the character is destroyed and the car owns the body.
    const bool seated = actor->Holder() && actor->Holder()->cast_car();
    if (seated)
        st.push_residual_ms = 0;
    else
        push_detection_tick(actor, role, st, tick_dt_ms);

    if (st.push_residual_ms > 0)
    {
        // Only sets the SetMaximumVelocity(accel/10) cap (~15 m/s), which must
        // exceed the pusher's ~5 m/s or the shove is invisible.
        constexpr float PUSH_VEL_CAP = 150.f;
        Fvector velocity = st.push_residual_dir;
        velocity.mul(PUSH_VEL_CAP);
        actor->character_physics_support()->movement()->AddControlVel(velocity);
        if (st.push_residual_ms > tick_dt_ms) st.push_residual_ms -= tick_dt_ms;
        else                                  st.push_residual_ms = 0;
    }

    Fvector pos = actor->Position();
    // Commanded acceleration, not achieved velocity: that reads ~0 while the actor
    // is locally blocked yet still pressing forward.
    Fvector vel = actor->GetMovementSpeed();

    float body_yaw = derive_body_yaw(actor);

    // Free-look orbits independently of the body; sending it twists the avatar's torso.
    CCameraBase* cam = (actor->active_cam() == eacFreeLook) ? actor->cam_FirstEye() : actor->cam_Active();
    float torso_yaw = cam ? cam->yaw : body_yaw;
    float torso_pitch = cam ? cam->pitch : 0.f;
    float torso_roll = actor->Orientation().roll;  // lean

    float health = actor->GetfHealth();
    float radiation = actor->g_Radiation();
    u8 flags = derive_player_flags(actor);
    u8 slot = xrr_avatar_hand_slot(actor);

    u32 mstate = derive_player_mstate(actor);

    st.tick_count++;
    bool is_heartbeat = (st.tick_count % HEARTBEAT_TICKS == 0);
    u16 mask = compute_player_delta_mask(st, is_heartbeat, vel, torso_roll, health,
                                         radiation, flags, slot, mstate);

    // Always re-stated (6 B) so a dropped movement edge heals on the next packet;
    // the receiver is edge-guarded.
    mask |= AI_FLAGS;
    if (seated)
        mask &= ~u16(PLAYER_PHYS);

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
    ws.mstate          = mstate;
    ws.phys_quat.x = ws.phys_quat.y = ws.phys_quat.z = 0.f; ws.phys_quat.w = 1.f;
    if (mask & PLAYER_PHYS)
    {
        if (CPHSynchronize* sync = actor->PHGetSyncItem(0))
        {
            SPHNetState state;
            sync->get_State(state);
            ws.phys_lin_vel = state.linear_vel;
            ws.phys_quat    = state.quaternion;
        }
    }

    XrrWriter writer;
    write_player_state(writer, role.net.get_my_snetid(), mask, ws);
    send_player_state(role, writer.buf);

    st.vel = vel;
    st.torso_roll = torso_roll;
    st.health = health;
    st.radiation = radiation;
    st.flags = flags;
    st.slot = slot;
    st.mstate = mstate;
    st.baseline_valid = true;
}

void xrr_player_sync_host_tick(XrrHost& host) { player_sync_tick(host); }
void xrr_player_sync_peer_tick(XrrPeer& peer) { player_sync_tick(peer); }

// Everything but the weapon is read live from the local actor. weapon_item_id
// 0xFFFF = none.
static bool host_seed_equipped(XrrHost& host, u64 to_netid, pcstr weapon_section, u8 slot,
                               u16 weapon_item_id);
static bool send_equipped(XrrPeer& peer, pcstr weapon_section, u8 slot, u16 weapon_item_id);

bool xrr_player_sync_send_full(u64 to_netid)
{
    XrrHost* const host = xrr_host();
    XrrPeer* const peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return false;

    CActor* actor = Actor();
    if (!actor) return false;

    XrrPlayerStateWire ws;
    ws.pos = actor->Position();
    ws.vel = actor->GetMovementSpeed();

    ws.body_yaw = derive_body_yaw(actor);

    CCameraBase* cam = (actor->active_cam() == eacFreeLook) ? actor->cam_FirstEye() : actor->cam_Active();
    ws.torso_yaw   = cam ? cam->yaw : ws.body_yaw;
    ws.torso_pitch = cam ? cam->pitch : 0.f;
    ws.torso_roll  = actor->Orientation().roll;

    ws.health    = actor->GetfHealth();
    ws.radiation = actor->g_Radiation();
    ws.flags     = derive_player_flags(actor);
    ws.slot      = xrr_avatar_hand_slot(actor);
    ws.mstate    = derive_player_mstate(actor);

    // The only AI_WEAPON_STATE ever sent: a joiner arriving mid-reload needs it.
    ws.weapon_state = ws.weapon_substate = 0;
    if (CWeapon* aw = smart_cast<CWeapon*>(actor->inventory().ActiveItem()))
    {
        ws.weapon_state    = static_cast<u8>(aw->GetState() & 0xFF);
        ws.weapon_substate = static_cast<u8>(aw->GetReloadState() & 0xFF);
    }

    const u16 mask = AI_POS | AI_YAW | AI_AIM | AI_HEALTH | AI_FLAGS | AI_WEAPON_STATE
                   | PLAYER_RADIATION | PLAYER_LEAN | PLAYER_VEL;

    XrrNetManager& net = host ? host->net : peer->net;
    XrrWriter writer;
    write_player_state(writer, net.get_my_snetid(), mask, ws);

    const bool state_sent = host ? xrr_send_to(*host, to_netid, XrrMsgType::PLAYER_STATE, writer.buf)
                                 : xrr_send(*peer, XrrMsgType::PLAYER_STATE, writer.buf);
    if (!state_sent) return false;

    // poll_equipped sends only on change, so a joiner needs the full set now.
    xr_string        weapon_sec;
    AvatarWeaponView wv          = resolve_avatar_weapon(actor);
    u8               active_slot = wv.slot;
    if (wv.item)
        weapon_sec = wv.item->object().cNameSect().c_str();

    const u16  weapon_id     = wv.item ? static_cast<u16>(wv.item->object().ID()) : u16(-1);
    const bool equipped_sent = host
        ? host_seed_equipped(*host, to_netid, weapon_sec.c_str(), active_slot, weapon_id)
        : send_equipped(*peer, weapon_sec.c_str(), active_slot, weapon_id);
    if (!equipped_sent) return false;

    if (host) Msg("[xrRazom][player-sync] send_full to peer=%llu", to_netid);
    else      Msg("[xrRazom][player-sync] send_full to host (reliable)");
    return true;
}

void xrr_player_sync_reset()
{
    xrr_emote_reset();
    s_player_sync = XrrPlayerSyncState{};
    Msg("[xrRazom][player-sync] reset");
}

void xrr_player_local_gesture_edge(pcstr base, u8 flags)
{
    CActor* actor = Actor();
    if (!actor || !actor->g_Alive()) return;
    s_player_sync.local_gesture.on_edge(smart_cast<IKinematicsAnimated*>(actor->Visual()),
                                        actor->ID(), base, flags, derive_player_mstate(actor));
}

MotionID xrr_local_full_body_motion(CActor* actor, const MotionID& current_legs)
{
    XrrPhasedGesture& gesture = s_player_sync.local_gesture;
    if (!gesture.active() || actor != Actor())
        return MotionID();
    if (!xrr_session_active() || !actor->g_Alive())
    {
        gesture.reset();
        return MotionID();
    }
    return gesture.resolve(smart_cast<IKinematicsAnimated*>(actor->Visual()), current_legs,
                           derive_player_mstate(actor));
}

bool xrr_player_sync_is_afk()
{
    return s_player_sync.afk_ms >= XRR_PUSH_AFK_MS;
}

static u16 read_active_device_id(CActor* actor)
{
    if (PIItem det = actor->inventory().ItemFromSlot(DETECTOR_SLOT))
    {
        CCustomDevice* dev = smart_cast<CCustomDevice*>(det);
        if (dev && dev->GetState() != CHUDState::eHidden)
            return static_cast<u16>(det->object().ID());
    }
    if (PIItem binoc = actor->inventory().ItemFromSlot(BINOCULAR_SLOT))
    {
        CHudItemObject* hud = smart_cast<CHudItemObject*>(binoc);
        if (hud && hud->GetState() != CHUDState::eHidden)
            return static_cast<u16>(binoc->object().ID());
    }
    // ActiveItem(), not PDA_SLOT: a PDA looted from the ruck never occupies the slot.
    if (PIItem active = actor->inventory().ActiveItem())
    {
        // Id via active->object(): CPda::object() is ambiguous.
        CPda* pda = smart_cast<CPda*>(active);
        if (pda && pda->GetState() != CHUDState::eHidden)
            return static_cast<u16>(active->object().ID());
    }
    return u16(-1);
}

static u16 slot_item_id(CActor* actor, u16 slot)
{
    PIItem item = actor->inventory().ItemFromSlot(slot);
    return item ? static_cast<u16>(item->object().ID()) : u16(-1);
}

struct WeaponModes
{
    u8 addon_state{ 0 };
    u8 fire_mode{ XRR_WPN_MODE_UNSTATED };
    u8 gl_mode{ 0 };
};

// m_iCurFireMode is never initialised on a weapon without fire_modes.
static WeaponModes read_weapon_modes(CObject* obj)
{
    WeaponModes modes;
    CWeapon* wpn = smart_cast<CWeapon*>(obj);
    if (!wpn) return modes;
    modes.addon_state = wpn->GetAddonsState();
    if (CWeaponMagazined* mag = smart_cast<CWeaponMagazined*>(wpn))
        if (mag->HasFireModes())
            modes.fire_mode = static_cast<u8>(mag->GetFireModeIndex());
    if (CWeaponMagazinedWGrenade* gl = smart_cast<CWeaponMagazinedWGrenade*>(wpn))
        modes.gl_mode = gl->GetGrenadeLauncherMode() ? 1 : 0;
    return modes;
}

static bool write_equipped(XrrWriter& writer, XrrNetManager& net,
                           pcstr weapon_section, u8 slot, u16 weapon_item_id)
{
    if (!g_pGameLevel) return false;
    // Never send without an actor: blanks on this channel wipe the host's PeerDb gear.
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor) return false;

    pcstr     visual_pc = actor->cNameVisual().c_str();
    xr_string visual    = visual_pc ? visual_pc : "";
    xr_string armor_sec;
    if (PIItem outfit = actor->inventory().ItemFromSlot(OUTFIT_SLOT))
        armor_sec = outfit->object().cNameSect().c_str();

    // From the weapon the message names, not ActiveItem(): the host files the modes
    // under that id, and a device in hand is not the avatar's weapon.
    const WeaponModes modes = read_weapon_modes(
        weapon_item_id != u16(-1) ? Level().Objects.net_Find(weapon_item_id) : nullptr);

    xr_string helmet_sec;
    if (PIItem helm = actor->inventory().ItemFromSlot(HELMET_SLOT))
        helmet_sec = helm->object().cNameSect().c_str();

    writer.w_u64(net.get_my_snetid());
    writer.w_str(visual.c_str());
    writer.w_str(armor_sec.c_str());
    writer.w_str(weapon_section ? weapon_section : "");
    writer.w_u8(slot);
    writer.w_u8(modes.addon_state);
    writer.w_u16(read_active_device_id(actor));
    writer.w_u8(modes.fire_mode);
    writer.w_u8(modes.gl_mode);
    writer.w_u8(xrr_actor_lights(actor));
    writer.w_str(helmet_sec.c_str());
    // Ids, because a section cannot tell two alike items apart.
    writer.w_u16(weapon_item_id);
    writer.w_u16(slot_item_id(actor, OUTFIT_SLOT));
    writer.w_u16(slot_item_id(actor, HELMET_SLOT));
    writer.w_u16(slot_item_id(actor, TORCH_SLOT));
    writer.w_u16(s_player_sync.worn_light_id);
    return true;
}

// False also when nothing could be written: the set is still owed.
static bool send_equipped(XrrHost& host, pcstr weapon_section, u8 slot, u16 weapon_item_id)
{
    XrrWriter writer;
    return write_equipped(writer, host.net, weapon_section, slot, weapon_item_id)
        && xrr_send(host, XrrMsgType::PLAYER_EQUIPPED, writer.buf);
}

// The other peers already hold this set from the poll.
static bool host_seed_equipped(XrrHost& host, u64 to_netid, pcstr weapon_section, u8 slot,
                               u16 weapon_item_id)
{
    XrrWriter writer;
    return write_equipped(writer, host.net, weapon_section, slot, weapon_item_id)
        && xrr_send_to(host, to_netid, XrrMsgType::PLAYER_EQUIPPED, writer.buf);
}

static bool send_equipped(XrrPeer& peer, pcstr weapon_section, u8 slot, u16 weapon_item_id)
{
    XrrWriter writer;
    return write_equipped(writer, peer.net, weapon_section, slot, weapon_item_id)
        && xrr_send(peer, XrrMsgType::PLAYER_EQUIPPED, writer.buf);
}

void xrr_player_set_worn_light(u16 item_id)
{
    s_player_sync.worn_light_id = item_id;
}

// Invalid when the actor's OMF set lacks the clip.
static MotionID outfit_gesture_motion(CActor* actor, float& duration)
{
    IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(actor->Visual());
    const MotionID motion = ka ? ka->ID_Cycle_Safe(OUTFIT_GESTURE) : MotionID();
    if (motion.valid())
        duration = ka->LL_GetRootMotion(motion)->GetLength() / ka->LL_GetMotionDef(motion)->Speed();
    return motion;
}

void xrr_on_outfit_worn_changed(CActor* actor)
{
    if (actor != Actor() || !actor->g_Alive() || actor->Holder()) return;
    // A join restore re-wearing the saved gear is no change of outfit.
    if (XrrNetManager* mgr = XrrNetManager::get())
        if (mgr->pending_restore().has_pending()) return;

    float duration = 0.f;
    const MotionID motion = outfit_gesture_motion(actor, duration);
    if (!motion.valid()) return;
    // A non-phased gesture replaces a phased one, as it does on the avatar.
    s_player_sync.local_gesture.reset();
    actor->xrr_play_torso_overlay(motion, true, duration);
}

template <class Role>
static void poll_equipped(Role& role)
{
    if (!g_pGameLevel) return;
    XrrNetManager& net = role.net;

    // 4 Hz: last state wins, so the throttle costs only latency.
    {
        auto& stt = s_player_sync;
        const u32 now = Device.dwTimeGlobal;
        if (now < stt.equipped_next_poll_ms) return;
        stt.equipped_next_poll_ms = now + 250;
        ++xrr_stats().equipped_polls;
    }

    // Mid-restore state would wipe the host's PeerDb gear.
    if (net.pending_restore().has_pending()) return;

    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor) return;

    auto& st = s_player_sync;

    pcstr visual_pc = actor->cNameVisual().c_str();
    xr_string visual = visual_pc ? visual_pc : "";

    const u16 outfit_id = slot_item_id(actor, OUTFIT_SLOT);
    const u16 helmet_id = slot_item_id(actor, HELMET_SLOT);
    const u16 torch_id  = slot_item_id(actor, TORCH_SLOT);

    AvatarWeaponView wv = resolve_avatar_weapon(actor);
    CInventoryItem* witem = wv.item;
    u8              slot  = wv.slot;

    xr_string weapon_sec;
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
    }
    const WeaponModes modes       = read_weapon_modes(witem ? &witem->object() : nullptr);
    const u8          addon_state = modes.addon_state;
    const s8          fire_mode_index = static_cast<s8>(modes.fire_mode);
    const u8          gl_mode     = modes.gl_mode;

    const u16 device_id = read_active_device_id(actor);

    u8        lights    = xrr_actor_lights(actor);

    // Seeds silently: send_full already shipped the initial state.
    if (!st.equipped_baseline_valid)
    {
        st.last_visual           = visual;
        st.last_outfit_id        = outfit_id;
        st.last_helmet_id        = helmet_id;
        st.last_torch_id         = torch_id;
        st.last_weapon_sec       = weapon_sec;
        st.last_slot             = slot;
        st.last_addon_state      = addon_state;
        st.last_device_id        = device_id;
        st.last_fire_mode_index  = fire_mode_index;
        st.last_gl_mode          = gl_mode;
        st.last_lights           = lights;
        // Not seeded: Lua may state it after send_full shipped the old value.
        st.equipped_baseline_valid = true;
        if (!st.equipped_force_send)
            return;
    }

    bool visual_changed     = (st.last_visual           != visual);
    bool outfit_changed     = (st.last_outfit_id        != outfit_id);
    bool helmet_changed     = (st.last_helmet_id        != helmet_id);
    bool torch_changed      = (st.last_torch_id         != torch_id);
    bool weapon_changed     = (st.last_weapon_sec       != weapon_sec);
    bool slot_changed       = (st.last_slot             != slot);
    bool addon_changed      = (st.last_addon_state      != addon_state);
    bool detector_changed   = (st.last_device_id        != device_id);
    bool fire_mode_changed  = (st.last_fire_mode_index  != fire_mode_index);
    bool gl_mode_changed    = (st.last_gl_mode          != gl_mode);
    bool lights_changed     = (st.last_lights           != lights);
    bool worn_light_changed = (st.last_worn_light_id    != st.worn_light_id);

    // The avatar's GL toggle rides WPN_STATE_EDGE; gl_mode is a trigger for the
    // host's per-weapon record.
    if (!st.equipped_force_send
        && !visual_changed && !outfit_changed && !helmet_changed && !torch_changed
        && !weapon_changed && !slot_changed && !addon_changed && !detector_changed
        && !fire_mode_changed && !gl_mode_changed && !lights_changed
        && !worn_light_changed)
        return;
    const u16 weapon_id = witem ? static_cast<u16>(witem->object().ID()) : u16(-1);
    // Baseline, force flag and gesture all wait for a sent report: a failure resends
    // next poll and the gesture still plays once.
    if (!send_equipped(role, weapon_sec.c_str(), slot, weapon_id)) return;
    const bool resync = st.equipped_force_send;
    st.equipped_force_send = false;

    // Behind PLAYER_EQUIPPED on the same ordered channel: receivers resolve the clip
    // against the new outfit's visual. The local body played it at the slot change.
    float outfit_duration = 0.f;
    if (outfit_changed && !resync && actor->g_Alive() && !actor->Holder()
        && outfit_gesture_motion(actor, outfit_duration).valid())
        xrr_player_send_anim_torso_item(&net, OUTFIT_GESTURE, outfit_duration, "", "");

    st.last_visual           = visual;
    st.last_outfit_id        = outfit_id;
    st.last_helmet_id        = helmet_id;
    st.last_torch_id         = torch_id;
    st.last_weapon_sec       = weapon_sec;
    st.last_slot             = slot;
    st.last_addon_state      = addon_state;
    st.last_device_id        = device_id;
    st.last_fire_mode_index  = fire_mode_index;
    st.last_gl_mode          = gl_mode;
    st.last_lights           = lights;
    st.last_worn_light_id    = st.worn_light_id;
}

void xrr_player_sync_host_poll_equipped(XrrHost& host) { poll_equipped(host); }
void xrr_player_sync_peer_poll_equipped(XrrPeer& peer) { poll_equipped(peer); }

// Recovery only: ITEM_INTENT carries live changes. False only for a failed send:
// with no live actor there is no snapshot to owe.
static bool send_inventory_snapshot(XrrPeer& peer)
{
    if (!g_pGameLevel) return true;
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor || !actor->g_Alive()) return true;

    XrrWriter writer;
    size_t count_pos = writer.buf.size();
    writer.w_u16(0);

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
        it.write_entry(writer);
        ++item_count;
    }

    std::memcpy(&writer.buf[count_pos], &item_count, sizeof(u16));

    for (int i = 0; i < 4; ++i)
        writer.w_str(ACTOR_DEFS::g_quick_use_slots[i]);

    return xrr_send(peer, XrrMsgType::PLAYER_INVENTORY, writer.buf);
}

void xrr_player_inventory_tick(XrrPeer& peer)
{
    if (!peer.net.is_game_loaded()) return;
    if (peer.net.pending_restore().has_pending()) return;

    XrrPlayerSyncState& st = s_player_sync;
    if (!st.inv_force_send) return;
    // The host replaces its whole record with this snapshot; before the rider
    // prime every item would reach it without its m_data riders.
    if (!xrr_item_mdata_ready()) return;

    if (send_inventory_snapshot(peer))
        st.inv_force_send = false;
}

void xrr_player_inventory_send_now(XrrPeer& peer)
{
    s_player_sync.inv_force_send = true;
    xrr_player_inventory_tick(peer);
}

void xrr_player_quickslots_poll(XrrPeer& peer)
{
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

    XrrWriter writer;
    for (int i = 0; i < 4; ++i)
        writer.w_str(ACTOR_DEFS::g_quick_use_slots[i]);
    if (!xrr_send(peer, XrrMsgType::PLAYER_QUICKSLOTS, writer.buf)) return;

    for (int i = 0; i < 4; ++i)
        st.last_quick_slots[i] = ACTOR_DEFS::g_quick_use_slots[i];
}

// Branch order is load-bearing: tablets first among i_medical, cigars before drinks.
static void send_use_gesture(XrrNetManager& net, pcstr section)
{
    if (!pSettings->line_exist(section, "kind")) return;
    pcstr kind = pSettings->r_string(section, "kind");
    if (!kind) return;

    auto has = [section](pcstr sub) { return strstr(section, sub) != nullptr; };
    auto isk = [kind](pcstr other_kind)      { return 0 == xr_strcmp(kind, other_kind); };
    auto iss = [section](pcstr other_section)   { return 0 == xr_strcmp(section, other_section); };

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
        xrr_player_send_anim_torso_item(&net, motion, dur, "", section);
    else
        xrr_player_send_anim_item(&net, motion, dur, "", section);
}

void xrr_player_note_vetoed_use(pcstr section)
{
    auto& st = s_player_sync;
    st.vetoed_use_sec = section ? section : "";
    st.vetoed_use_ms  = Device.dwTimeGlobal;
}

void xrr_use_gesture_on_item_take(CInventoryItem* item)
{
    auto& st = s_player_sync;
    if (st.vetoed_use_sec.empty()) return;
    if (xr_strcmp(item->object().cNameSect().c_str(), XRR_USE_ANIM_DUMMY) != 0) return;

    CObject* parent = item->object().H_Parent();
    if (!parent || !Actor() || parent->ID() != Actor()->ID()) return;

    XrrHost* const host = xrr_host();
    XrrPeer* const peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;

    const u32 now = Device.dwTimeGlobal;
    if (now - st.vetoed_use_ms <= XRR_VETOED_USE_TTL_MS)
    {
        send_use_gesture(host ? host->net : peer->net, st.vetoed_use_sec.c_str());
        st.gestured_use_sec = st.vetoed_use_sec;
        st.gestured_use_ms  = now;
    }
    st.vetoed_use_sec.clear();
}

// The local actor ate an item: mirror it as an avatar gesture, unless its
// use-animation clip already sent one.
void xrr_on_actor_item_use(pcstr section)
{
    XrrHost* const host = xrr_host();
    XrrPeer* const peer = host ? nullptr : xrr_peer();
    if (!host && !peer) return;
    if (!section || !section[0]) return;

    auto& st = s_player_sync;
    if (0 == xr_strcmp(section, XRR_USE_ANIM_DUMMY))
    {
        st.gestured_use_sec.clear();
        return;
    }

    if (!st.gestured_use_sec.empty()
        && Device.dwTimeGlobal - st.gestured_use_ms <= XRR_GESTURED_USE_TTL_MS
        && st.gestured_use_sec == section)
    {
        st.gestured_use_sec.clear();
        return;
    }

    send_use_gesture(host ? host->net : peer->net, section);
}