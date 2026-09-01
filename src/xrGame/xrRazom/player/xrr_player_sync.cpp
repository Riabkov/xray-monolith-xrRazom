#include "stdafx.h"
#include "pch_script.h"
#include "xrr_player_sync.h"
#include "entity_alive.h"
#include "../mirror/xrr_mirror_helpers.h"
#include "../ai/xrr_ai_flags.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_net_rpc.h"
#include "../core/xrr_buf.h"
#include "../core/xrr_lua_call.h"
#include "../core/xrr_engine_bridge.h"  // xrr_on_actor_item_use declaration
#include "../core/xrr_perf_stats.h"     // equipped-poll counter (plan 5)
#include "../sync/xrr_item_se_data.h"  // xrr_write_se_blob_field
#include "../sync/xrr_item_snapshot.h" // XrrItemSnapshot::from_item (canonical capture)
#include "../sync/xrr_wounded.h"       // xrr_wounded_local (XRR_MSTATE_WOUNDED bit)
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
#include "Flashlight.h"
#include "eatable_item.h"
#include "Level.h"
#include "xr_level_controller.h"
#include "../xrEngine/CameraBase.h"
#include "../net/xrr_transport.h"  // forwards SteamNetworkingSockets() to active transport

// ── Constants ─────────────────────────────────────────────────────────────────

// Send-rate cap, ms — console cvar "xrr_player_sync_ms". Rationale for the
// default lives in the cvar block at the top of xrr_player_sync.h; read it
// before changing this.
int g_xrr_player_sync_ms = 60;
// Heartbeat interval: every 8th tick ships the full absolute instead of the
// delta. Pose ships every tick regardless, so what the heartbeat still buys is
// a periodic re-statement of the threshold-gated scalars — health, radiation,
// lean, velocity — which a dropped packet otherwise leaves wrong on the
// receiver until they next change. Costs ~24 B over a pose packet.
static const u32  HEARTBEAT_TICKS = 8;
static const float YAW_THRESH     = 0.035f; // ~2 deg in radians
static const float HEALTH_THRESH  = 0.01f;  // normalized 0..1 health (1.0f made the delta unreachable)
static const float RADIATION_THRESH = 0.05f;

// The outbound baseline. Its storage lasts the process, so the session
// boundary is xrr_player_sync_reset() (end_session / level reload), never
// construction. See xrr_player_sync.h for the struct definition.
static XrrPlayerSyncState s_player_sync;

XrrPlayerSyncState& xrr_player_sync_state() { return s_player_sync; }

// ── Helper: derive vtier from actor input intent ────────────────────────────
// vtier on the wire is informational for player proxies — receivers derive
// movement_type locally from a NET-deque velocity window in CAI_Stalker::
// UpdateCL so animation cadence tracks body ground speed exactly. Sender
// still ships intent so AI broadcast / wire format stays consistent and
// future receivers (HUD indicators, etc.) have access to player intent.
//
// Anomaly's mstate semantics: mcAccel toggled by AF_WALK_TOGGLE — vanilla
// has it CLEAR for run, SET for walk. isActorAccelerated() resolves the
// inversion + handles aim/lookout overrides.

extern bool isActorAccelerated(u32 mstate, bool ZoomMode);

// Anomaly has two distinct flashlight classes:
//   • Head torch — CTorch (TORCH_SLOT). NVG also lives in TORCH_SLOT but isn't
//     a CTorch, so smart_cast filters NVG-only out.
//   • Hand torch — CFlashlight, CCustomDevice-derived (DETECTOR_SLOT, shared
//     with detectors which aren't CFlashlight either).
// Either or both can be active; mirror torch state is on if either is on.
static bool xrr_actor_torch_on(CActor* actor)
{
    if (!actor) return false;
    auto slot_active = [actor](u8 slot) -> bool {
        if (PIItem item = actor->inventory().ItemFromSlot(slot))
        {
            if (CTorch* t = smart_cast<CTorch*>(item))
                return t->torch_active();
            if (CFlashlight* fl = smart_cast<CFlashlight*>(item))
                return fl->torch_active();
        }
        return false;
    };
    return slot_active(TORCH_SLOT) || slot_active(DETECTOR_SLOT);
}

// vtier byte layout:
//   bits 0-1: movement tier (0=Stand, 1=Walk, 2=Run, 3=Sprint)
//   bits 2-3: airborne state (0=ground, 1=jump_begin, 2=falling, 3=landing)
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

// ── Helper: body yaw for the wire ─────────────────────────────────────────────
// Wire convention is the NEGATION of the actor-native r_model_yaw (the XFORM is
// built with rotateY(-r_model_yaw); the receiver flips it back).
//
// Deliberately NOT taken from Direction()/XFORM: that already carries
// g_Orientate's r_model_yaw_delta strafe lean, and the receiving avatar's own
// g_Orientate adds its own delta on top from the synced mstate — a strafing peer
// came out rotated by twice the actor_animation strafe yaw. Normalized because
// the vehicle-exit path seeds r_model_yaw from the holder camera's unbounded yaw
// accumulator (Actor.cpp, use_HolderEx detach).
static float derive_body_yaw(CActor* actor)
{
    return -angle_normalize_signed(actor->xrr_model_yaw());
}

// ── Helper: resolve the weapon the avatar should show ─────────────────────────
// The avatar slings its ACTIVE weapon via strapped_mode (object_handler.cpp
// weapon_bones: strapped → strap_bone0/1 = back). Three cases:
//
//   1. Weapon/grenade in hand → shown in hand (PDA/detector pose flows via
//      XrrDeviceTorso instead). Remember the slot as the last-held.
//   2. Mid weapon-switch → ActiveItem is briefly null while the next weapon is
//      drawn, but GetNextActiveSlot stays set for the whole switch. Show the
//      INCOMING weapon in hand — NEVER sling here, or the avatar does a spurious
//      strap/draw "dance" of a different weapon before the switch lands.
//   3. Genuinely holstered (no pending switch) → sling the LAST weapon held. The
//      avatar already has that weapon active, so it straps IN PLACE (no switch, no
//      draw). If the last-held can't be strapped (pistol/knife) nothing is shown —
//      we never switch to a *different* weapon just to sling it (that was the dance).
//
// can_be_strapped() is mandatory: weapon_bones THROW3s on a non-strappable weapon.
struct AvatarWeaponView { CInventoryItem* item = nullptr; u8 slot = NO_ACTIVE_SLOT; bool strapped = false; };

static void remember_inhand_slot(u8 slot)
{
    s_player_sync.last_inhand_slot = slot;
}

static AvatarWeaponView resolve_avatar_weapon(CActor* actor)
{
    AvatarWeaponView v;
    CInventory& inv = actor->inventory();

    // 1) In-hand weapon/grenade.
    PIItem active = inv.ActiveItem();
    const bool in_hand = active && !smart_cast<CPda*>(active)
        && (smart_cast<CWeapon*>(active) || smart_cast<CMissile*>(active));
    if (in_hand)
    {
        v.item = active;
        v.slot = static_cast<u8>(inv.GetActiveSlot());
        CWeapon* w = smart_cast<CWeapon*>(active);
        v.strapped = w && w->strapped_mode();   // normally false for the actor
        remember_inhand_slot(v.slot);
        return v;
    }

    // 2) Switch in flight → show the incoming weapon in hand, don't sling.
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

    // 3) Holstered → sling the last-held weapon in place (only if strappable).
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
    return v;  // nothing slingable → no weapon shown (fists), no switch/draw
}

// Exported wrapper — see xrr_player_sync.h. Keeps resolve_avatar_weapon static
// (AvatarWeaponView stays file-local) while letting the join-bulk dummy entry
// use the exact same resolution as the PLAYER_EQUIPPED poll baseline.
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

// ── Helper: derive flags from actor state ──────────────────────────────────────

u8 derive_player_flags(CActor* actor)
{
    u8 flags = 0;

    // Crouch state - use public MovingState() accessor
    if (actor->MovingState() & mcCrouch)
        flags |= FLAG_CROUCH;

    // Mental state encoding for the proxy stalker's pose selector. Actors don't
    // have a real mental state — Free vs Danger here only switches between relaxed
    // and weapon-ready torso animations on the mirror. Panic is unused.
    PIItem active = actor->inventory().ActiveItem();
    // PDA in hand: torso overlay drives the pose; keep proxy in Free so the
    // body is relaxed while the player browses the PDA. Detect by class, not
    // slot — a PDA looted from the ruck is ActiveItem() but never sits in
    // PDA_SLOT (the equipped PDA holds it), so a slot check would miss it.
    if (smart_cast<CPda*>(active))
        active = nullptr;
    if (CWeapon* w = smart_cast<CWeapon*>(active))
    {
        // CWeaponKnife::FireStart() never calls CShootingObject::FireStart() so
        // bWorking stays false during melee attacks — use GetState() for knives.
        // Ranged weapons must NOT use GetState()==eFire: the eFire state persists
        // for the full fire-animation duration after the trigger is released
        // (~100 ms for MP5 @ 600 RPM), which causes FLAG_FIRING to stay set too
        // long and turns a single tap on the peer into a short burst on the proxy.
        bool is_knife = smart_cast<CWeaponKnife*>(w) != nullptr;
        if (w->IsWorking() || (is_knife && (w->GetState() == CWeapon::eFire || w->GetState() == CWeapon::eFire2)))
            flags |= FLAG_FIRING;
        if (w->GetState() == CWeapon::eReload)
            flags |= FLAG_RELOAD;
        if (Actor()->is_safemode())
            flags |= FLAG_SAFE;              // lowered weapon (B key) → proxy plays the
                                             // weapon's relaxed _torso_X_idle_1 + idle legs
        else
        {
            flags |= FLAG_MENTAL_LO;         // weapon in hand → Danger (ready pose)
            if (w->IsZoomed())
                flags |= FLAG_AIM;           // scoped/RMB-aimed → proxy shows aim_0 pose
        }
    }
    else if (smart_cast<CMissile*>(active))
    {
        // Grenade/bolt in hand — ready pose. Wind-up/swing state no longer
        // rides this sampled stream: CMissile::SwitchState relays the
        // eThrowStart/eThrow edges on the reliable, ordered WPN_STATE_EDGE
        // (XRR_WSE_SUB_MISSILE sentinel), which the avatar replays through its
        // own native missile machine in real time.
        flags |= FLAG_MENTAL_LO;
    }
    else if (active)
    {
        // Other non-weapon item in hand (knife, detector, etc.) — ready pose.
        flags |= FLAG_MENTAL_LO;
    }
    // else: nothing in hand → Free mental state (default, bits stay 00)

    // Weapon slung on the back: holstered (or a PDA/detector in hand) while the
    // last-held weapon is strappable. On the receiver, FLAG_STRAPPED drives the
    // avatar's apply_strap_transition (holster gesture, then sling) and the body
    // driver shows the relaxed torso. Replaces the actor's never-set strapped_mode().
    if (resolve_avatar_weapon(actor).strapped)
        flags |= FLAG_STRAPPED;

    return flags;
}

// Player bullet fire no longer rides PLAYER_STATE as a sampled shot_delta — it
// moved to the reliable per-shell ACTOR_SHOTS channel (CWeaponMagazined::OnShot →
// xrr_on_weapon_shot → flush_actor_shots), matching the NPC NPC_SHOTS path.

// ── Helper: wire copy of the actor's movement word ───────────────────────────
// MovingState() plus xrRazom's own high-bit extensions. BOTH PLAYER_STATE
// writers must go through this — the delta poll and send_full's join-time
// absolute — or a joiner receives the extensions cleared and only converges on
// the next delta that happens to carry AI_FLAGS.
static u32 derive_player_mstate(CActor* actor)
{
    u32 mstate = actor->MovingState();
    // Wounded is body state, so it rides the stream that already replicates
    // body state; compute_player_delta_mask's `mstate != st.mstate` test ships
    // the transition on the very next tick.
    if (xrr_wounded_local())
        mstate |= XRR_MSTATE_WOUNDED;
    return mstate;
}

// ── Helper: compute delta mask (which fields changed vs baseline) ────────────

// The full steady-state snapshot: heartbeat, first send, and the change-linger
// tail all ship exactly this. (send_full's join-seed differs deliberately:
// + AI_WEAPON_STATE, − PLAYER_PHYS.)
static const u16 XRR_PLAYER_FULL_STATE_MASK =
      AI_POS | AI_YAW | AI_AIM | AI_HEALTH | AI_FLAGS
    | PLAYER_RADIATION | PLAYER_LEAN | PLAYER_VEL | PLAYER_PHYS;

static u16 compute_player_delta_mask(const XrrPlayerSyncState& st, bool is_heartbeat,
    const Fvector& vel, float torso_roll, float health, float radiation,
    u8 flags, u8 slot, u8 vtier, u32 mstate)
{
    // AI_WEAPON_STATE retired from the steady-state stream (heartbeat included) —
    // live reload edges ride the reliable WPN_STATE_EDGE now; the current reload
    // state is re-seeded on late join by xrr_player_sync_send_full's absolute.
    if (is_heartbeat || !st.baseline_valid)
        return XRR_PLAYER_FULL_STATE_MASK;

    u16 mask = 0;

    // Pose ships every tick, moving or not. The receiver's interpolation
    // pipeline (postprocess_packet → Objects4CrPr → PH_*_CrPr →
    // make_Interpolation) arms off the PLAYER_PHYS slice, and PHYS is only
    // coherent paired with AI_POS — so delta-gating position on a threshold
    // left a STANDING avatar with no interpolation at all, its torso tracking
    // the camera in raw 60 ms steps. Vanilla MP shipped position in every
    // update for the same reason. An idle actor now streams the full 70 B pose
    // packet every tick (~1.2 KB/s at the default period) instead of falling
    // silent.
    //
    // Known gap this does NOT close: make_Interpolation never lerps o_model
    // (Actor_Network.cpp leaves that line commented out), so a standing turn's
    // legs still step at send cadence.
    mask |= AI_POS | AI_YAW | AI_AIM | PLAYER_PHYS;

    if (std::fabsf(health - st.health) > HEALTH_THRESH)
        mask |= AI_HEALTH;
    if (flags != st.flags || slot != st.slot || vtier != st.vtier || mstate != st.mstate)
        mask |= AI_FLAGS;
    if (std::fabsf(radiation - st.radiation) > RADIATION_THRESH)
        mask |= PLAYER_RADIATION;
    if (std::fabsf(torso_roll - st.torso_roll) > YAW_THRESH)
        mask |= PLAYER_LEAN;

    // Send velocity whenever actor is moving (>0.05 m/s) OR baseline was non-zero
    // (capture stop event), OR significant velocity change.  Pairs with AI_POS so
    // the receiver gets matching pose+velocity samples for ODE momentum feed.
    static const float VEL_THRESH_SQ      = 0.05f * 0.05f;
    static const float VEL_DELTA_SQ       = 0.3f * 0.3f;  // 0.3 m/s change
    const float cur_sq  = vel.square_magnitude();
    const float base_sq = st.vel.square_magnitude();
    Fvector dv; dv.sub(vel, st.vel);
    if (cur_sq > VEL_THRESH_SQ || base_sq > VEL_THRESH_SQ || dv.square_magnitude() > VEL_DELTA_SQ)
        mask |= PLAYER_VEL;

    return mask;
}

// ── AFK push detection ───────────────────────────────────────────────────────
// Local actor walks into another peer's proxy capsule → if contact is sustained
// for PUSH_CONTACT_MS, send PEER_PUSH(target, dx, dz) so the target peer can
// nudge its own actor via AddControlVel.  The target's next PLAYER_STATE
// broadcasts the displacement to everyone naturally.  Receiver-side AFK gate
// (XRR_PUSH_AFK_MS) lives in the PEER_PUSH handler.

static constexpr u32   XRR_PUSH_AFK_MS       = 30000;   // 30 s
static constexpr float PUSH_DIST_MAX         = 1.2f;    // m (actor + stalker capsule radii + slop)
static constexpr float PUSH_DY_MAX           = 2.0f;    // m (skip if on a different floor)
static constexpr float PUSH_DIR_DOT_MIN      = 0.3f;    // cos ~72° — strafe-walking still triggers
static constexpr u32   PUSH_CONTACT_MS       = 150;     // sustained contact before firing
static constexpr u32   PUSH_COOLDOWN_MS      = 250;     // between sends to the same target

// Refresh AFK counter: clear on any movement input; otherwise accumulate dt_ms.
// Deliberately ignores position drift — the push itself displaces the actor a
// few cm, and we don't want that to reset the AFK window and reject subsequent
// pushes from the same shover.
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
    // Only meaningful while the local actor is actually walking into something.
    const bool actor_moving = (actor->MovingState() & mcAnyMove) != 0;

    // Horizontal forward direction (xray Direction() is already body/camera-forward).
    Fvector fwd = actor->Direction();
    fwd.y = 0.f;
    if (fwd.square_magnitude() < 1e-6f) return;
    fwd.normalize_safe();

    const Fvector apos = actor->Position();

    // Per-tick "touched this target" set lets us decay contact_ms on misses.
    // Map is small (one entry per nearby proxy) so a flat scan is fine.
    for (auto it = st.push_targets.begin(); it != st.push_targets.end();)
    {
        if (it->second.cooldown_ms > dt_ms) it->second.cooldown_ms -= dt_ms;
        else                                it->second.cooldown_ms = 0;
        ++it;
    }

    // Iterate the dummy registry directly — XrrPlayerManager::peers() is only
    // populated on the host (its HELLO handler is the sole add_peer caller),
    // so peer-side pushes would otherwise loop over an empty list.
    for (const auto& kv : mgr->player_dummy_netid_to_client())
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

        // Fire push.  Direction is unit horiz vector from actor toward proxy.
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

// ── Shared PLAYER_STATE wire serializer ───────────────────────────────────────
// Single writer for the per-tick sender AND the join-time send_full so the two
// can never drift again (send_full used to re-implement this by hand and had
// already diverged on the velocity source). Writes snetid + mask, then each
// mask-gated field in canonical wire order — symmetric with the reader in
// xrr_rpc_player_sync.cpp (handle_player_state).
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
    {
        w.w_f32(s.pos.x);
        w.w_f32(s.pos.y);
        w.w_f32(s.pos.z);
    }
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
        w.w_u32(s.mstate);   // PLAYER_STATE-only slice extension (see AiStateMask::AI_FLAGS)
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
    {
        w.w_f32(s.vel.x);
        w.w_f32(s.vel.y);
        w.w_f32(s.vel.z);
    }
    // PLAYER_PHYS slice: body linear velocity + quaternion. Consumed by
    // CXrrPeerAvatar::apply_player_state's net_update_A (CActorMP's native
    // NET_A/CrPr pipeline), which takes SPHNetState.position from AI_POS and
    // collapses previous_position onto it — so no previous position ships.
    if (mask & PLAYER_PHYS)
    {
        w.w_f32(s.phys_lin_vel.x);  w.w_f32(s.phys_lin_vel.y);  w.w_f32(s.phys_lin_vel.z);
        w.w_f32(s.phys_quat.x);     w.w_f32(s.phys_quat.y);     w.w_f32(s.phys_quat.z);     w.w_f32(s.phys_quat.w);
    }
}

// ── Main tick: read actor state and send PLAYER_STATE ──────────────────────────

void xrr_player_sync_tick(XrrNetManager* mgr)
{
    if (!mgr) return;
    if (!mgr->is_session_active()) return;
    if (!mgr->is_host() && !mgr->get_client()->is_connected()) return;
    // Tick may fire from main_menu:Update after the level is torn down but
    // before is_session_active() flips on quit/disconnect. Level() would
    // dereference a null g_pGameLevel.
    if (!g_pGameLevel) return;

    auto& st = s_player_sync;

    // Send-rate cap (g_xrr_player_sync_ms). First send bypasses the cap so a
    // fresh-spawned actor pushes its initial snapshot immediately. The cvar's
    // registered range floor is what keeps the modulo below well-defined.
    const u32 send_period_ms = u32(g_xrr_player_sync_ms);
    st.send_accum_ms   += Device.dwTimeDelta;
    st.tick_elapsed_ms += Device.dwTimeDelta;
    if (st.baseline_valid && st.send_accum_ms < send_period_ms) return;
    // Elapsed since the previous body invocation — used by AFK + push-detection
    // timers so they advance in real time rather than ticks-since-last. Read off
    // its own accumulator, NOT send_accum_ms: that one carries a sub-period
    // remainder forward, which would be double-counted here.
    const u32 tick_dt_ms = st.tick_elapsed_ms;
    st.tick_elapsed_ms = 0;
    // Modulo, not one subtraction: whenever a frame is longer than the period a
    // single subtraction leaves a whole period behind every frame, so the
    // accumulator grows without bound and holds the gate open for good once the
    // framerate recovers.
    st.send_accum_ms %= send_period_ms;

    // Get local actor. Actor(), NOT CurrentViewEntity(): a script SetViewEntity
    // (cutscene camera) nulls the cast and used to fire a spurious reliable
    // PLAYER_DIED (no revive counterpart) while also freezing the state stream.
    CActor* actor = Actor();
    bool is_alive = actor && actor->g_Alive();

    if (!is_alive)
    {
        // Detect alive→dead transition: send PLAYER_DIED once so remote clients
        // call Die() on the proxy and play the ragdoll animation.
        if (st.last_alive)
        {
            st.last_alive = false;
            XrrWriter w;
            w.w_u64(mgr->get_my_snetid());
            mgr->send_up_or_fanout(XrrMsgType::PLAYER_DIED, w.buf);
        }
        st.afk_ms = 0;
        st.push_targets.clear();
        return;
    }
    st.last_alive = true;

    update_afk_counter(actor, st, tick_dt_ms);
    push_detection_tick(actor, mgr, st, tick_dt_ms);

    // Per-tick application of inbound push residual.  PHSimpleCharacter's
    // ApplyAcceleration normalises the magnitude into one frame of standard
    // walking force.  The vAccel magnitude only matters for PHMovementControl::
    // Calculate where it sets SetMaximumVelocity(mAccel / 10) — a cap on the
    // physics body's speed.  We need this cap to exceed the pusher's walking
    // speed (~5 m/s) so the target actually outruns the pusher; otherwise both
    // move forward at walking pace, collision-locked, and the shove is invisible
    // from the pusher's POV.  PUSH_VEL_CAP=150 → SetMaximumVelocity≈15 m/s.
    if (st.push_residual_ms > 0)
    {
        constexpr float PUSH_VEL_CAP = 150.f;
        Fvector v = st.push_residual_dir;
        v.mul(PUSH_VEL_CAP);
        actor->character_physics_support()->movement()->AddControlVel(v);
        if (st.push_residual_ms > tick_dt_ms) st.push_residual_ms -= tick_dt_ms;
        else                                  st.push_residual_ms = 0;
    }

    // Read current state
    Fvector pos = actor->Position();
    // Path C (vanilla-MP pattern): transmit peer's COMMANDED ACCELERATION,
    // not achieved velocity.  NET_SavedAccel is populated each frame by
    // g_cl_CheckControls — world-space accel vector derived from input
    // (mstate_wishful) + camera direction + walk/run/sprint LTX magnitudes.
    // It is the same accel the local actor feeds to g_Physics → Calculate.
    //
    // Why not velocity: when peer's actor is locally blocked (e.g. against
    // a kinematic mirror crate copy), GetCharacterVelocity collapses to ~0
    // even though the player is pressing W.  Mirror would receive 0 and have
    // no force to push host's prop.  Acceleration reflects intent regardless
    // of whether peer is currently blocked — control_force is constant.
    //
    // Wire field name stays "vel" for legacy wire format compatibility; the
    // receiver (apply_remote_velocity / ai_stalker drive) treats this vector
    // as ACCELERATION and feeds it directly into CPHMovementControl::Calculate.
    // Public accessor — NET_SavedAccel is protected.
    Fvector vel = actor->GetMovementSpeed();

    float body_yaw = derive_body_yaw(actor);

    // Get torso orientation from active camera
    CCameraBase* cam = actor->cam_Active();
    float torso_yaw = cam ? cam->yaw : body_yaw;
    float torso_pitch = cam ? cam->pitch : 0.f;
    // Lean (Q/E peek) — actor's r_torso.roll is the live lean state, applied
    // by the engine's torso bones (see ActorAnimation.cpp r_torso.roll usage).
    float torso_roll = actor->Orientation().roll;

    float health = actor->GetfHealth();
    float radiation = actor->g_Radiation();
    u8 flags = derive_player_flags(actor);
    u8 slot = static_cast<u8>(actor->inventory().GetActiveSlot());
    // PDA in hand (equipped or looted-from-ruck): the proxy's pose comes via the
    // detector/torso channel, so the active weapon slot must read inactive.
    if (smart_cast<CPda*>(actor->inventory().ActiveItem()))
        slot = NO_ACTIVE_SLOT;
    // Receiver derives movement_type from NET deque velocity (see
    // CAI_Stalker::UpdateCL speed-derive). Sender ships intent-based vtier
    // for AI-broadcast wire compatibility and diagnostics; receiver ignores
    // it for player proxies.
    u8 vtier = derive_player_vtier_from_intent(actor);

    // Full actor movement bitfield — drives the proxy's ported g_SetAnimation
    // body selector (legs/torso/head). Carries direction (fwd/back/strafe/turn),
    // crouch, sprint, and airborne bits the 2-bit vtier collapses away.
    u32 mstate = derive_player_mstate(actor);

    // Weapon state-machine (reload/GL-toggle/bore) no longer rides this per-tick
    // stream — it moved to the reliable, ordered WPN_STATE_EDGE (fired from
    // CWeapon::SwitchState). The current reload state is still carried as a
    // one-shot join-seed absolute by xrr_player_sync_send_full for late join.

    // Compute delta mask
    st.tick_count++;
    bool is_heartbeat = (st.tick_count % HEARTBEAT_TICKS == 0);
    u16 mask = compute_player_delta_mask(st, is_heartbeat, vel, torso_roll, health,
                                         radiation, flags, slot, vtier, mstate);

    // Loss armor for the unreliable delta stream: every packet re-states the
    // animation word (AI_FLAGS: flags/slot/vtier/mstate, 7 bytes), so a dropped
    // movement edge heals on the NEXT packet instead of waiting out the
    // heartbeat with the avatar sliding or running in place. The receive side is
    // edge-guarded throughout (apply_strap_transition state checks, slot-compare
    // before Activate), so re-stating is idempotent. Unconditional now:
    // compute_player_delta_mask ships pose every tick, so the mask is never
    // empty and there is no quiet stream left to arm against.
    mask |= AI_FLAGS;

    // Serialize via the shared writer (see write_player_state above).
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
    // ws.weapon_state / weapon_substate stay 0 here (steady-state never sets
    // AI_WEAPON_STATE now, so write_player_state skips them) — only send_full's
    // join-seed absolute populates them.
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

    // Update baseline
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

// ── Force-send full state to specific peer (join-time) ─────────────────────────

void xrr_player_sync_send_full(XrrNetManager* mgr, u64 to_netid)
{
    if (!mgr) return;
    if (!mgr->is_session_active()) return;

    // Actor(), not CurrentViewEntity(): a scripted SetViewEntity/cutscene active at
    // the join instant would otherwise cast to null (snapshot silently skipped) or a
    // non-actor. Matches the tick sender's convention (Wave-2 death-edge fix).
    CActor* actor = Actor();
    if (!actor) return;

    XrrPlayerStateWire ws;
    ws.pos = actor->Position();
    // Same source as the tick sender (GetMovementSpeed = commanded acceleration,
    // see the Path C comment there). send_full used to read GetCharacterVelocity
    // here — a semantic divergence on the same wire field, fixed by sharing the
    // sampler with the tick's convention.
    ws.vel = actor->GetMovementSpeed();

    ws.body_yaw = derive_body_yaw(actor);

    // Get torso orientation from active camera
    CCameraBase* cam = actor->cam_Active();
    ws.torso_yaw   = cam ? cam->yaw : ws.body_yaw;
    ws.torso_pitch = cam ? cam->pitch : 0.f;
    ws.torso_roll  = actor->Orientation().roll;

    ws.health    = actor->GetfHealth();
    ws.radiation = actor->g_Radiation();
    ws.flags     = derive_player_flags(actor);
    ws.slot      = static_cast<u8>(actor->inventory().GetActiveSlot());
    // send_full ships at session-join; no time history yet, so use last known
    // vtier verbatim (typically 0 = Stand for a just-joined peer).
    ws.vtier  = s_player_sync.vtier;
    ws.mstate = derive_player_mstate(actor);

    // Weapon-state join-seed absolute: the steady-state stream no longer carries
    // AI_WEAPON_STATE (it moved to the reliable WPN_STATE_EDGE), so a peer joining
    // while this actor is mid-reload / in a non-idle weapon state needs the current
    // GetState()+GetReloadState() here as a one-shot. The receiver applies it via
    // apply_weapon_state; a non-reload state is a harmless no-op on the fresh avatar.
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
        // Host → specific peer.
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
        // Peer → host. to_netid is unused; we always send to the one host.
        mgr->send_to_host_reliable(XrrMsgType::PLAYER_STATE, w.buf);
        Msg("[xrRazom][player-sync] send_full to host (reliable)");
    }

    // Join-time equipped sync — fire a full PLAYER_EQUIPPED so the receiver
    // gets visual/outfit/weapon/slot AND the bitfield-style state (addon_state,
    // fire_mode_index, gl_mode, detector_sec, torch_on/torch_sec) that
    // poll_equipped only emits on change. Without this, a peer joining with
    // any of those already non-default would never broadcast the initial state.
    {
        // Same resolution as poll_equipped: the in-hand weapon/grenade, or the
        // slung weapon when holstered / holding a PDA (so a join-while-holstered
        // shows the weapon on the back immediately, not weaponless). PDAs are
        // filtered out by resolve (their pose flows through detector_sec).
        // visual/armor are read live inside send_equipped.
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

// ── Reset baseline ─────────────────────────────────────────────────────────────

void xrr_player_sync_reset()
{
    s_player_sync = XrrPlayerSyncState{};
    Msg("[xrRazom][player-sync] reset");
}

bool xrr_player_sync_is_afk()
{
    return s_player_sync.afk_ms >= XRR_PUSH_AFK_MS;
}

// ── Helper: read active detector/PDA section from actor ──────────────────────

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
    // PDA pose source for the torso machine. Detect via ActiveItem() rather than
    // ItemFromSlot(PDA_SLOT): the equipped PDA is the active item when open, and a
    // PDA looted from the ruck is also ActiveItem() but never occupies PDA_SLOT
    // (the equipped PDA holds it). ensure_detector maps any "pda" section to
    // XrrDeviceTorso::ePDA — left-hand dev_pda model + pda torso anims.
    if (PIItem active = actor->inventory().ActiveItem())
    {
        // Read the section off the CInventoryItem (active->object() is
        // unambiguous; CPda::object() is not, via CHudItemObject + Feel::Touch).
        CPda* pda = smart_cast<CPda*>(active);
        if (pda && pda->GetState() != CHUDState::eHidden)
            return active->object().cNameSect().c_str();
    }
    return xr_string();
}

// ── PLAYER_EQUIPPED send (visual/armor/weapon/slot + addon state) ──────────────

void xrr_player_sync_send_equipped(XrrNetManager* mgr,
                                   pcstr weapon_section, u8 slot,
                                   u16 weapon_item_id)
{
    if (!mgr || !mgr->is_session_active()) return;
    if (!g_pGameLevel) return;
    // No resolvable actor (cutscene SetViewEntity) → skip the send entirely.
    // Sending blanks here is what used to wipe the host's PeerDb gear.
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor) return;

    // visual/armor are read live (like helmet/detector/torch below) so a
    // light-only change (torch/fire-mode/GL/addon) never ships stale blanks.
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
    // Proxy spawns a single canonical CTorch regardless of which actor light
    // is on — head torch (TORCH_SLOT) and/or hand torch (DETECTOR_SLOT) both
    // resolve to the same proxy bone-mounted light. Constant section avoids
    // respawn churn when the actor toggles between the two.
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
    // Trailing field: the equipped item's own id (§0.2). Readers that predate
    // it fall back to section binding, so the field is additive.
    w.w_u16(weapon_item_id);

    mgr->send_up_or_fanout(XrrMsgType::PLAYER_EQUIPPED, w.buf);
}

// ── Per-tick equipment poll ───────────────────────────────────────────────────
// Single C++ poller for everything PLAYER_EQUIPPED carries: visual, outfit
// section, weapon section, active slot, and addon-state bitfield. Replaces the
// former Lua actor_on_item_take/drop/to_slot/update hooks.

void xrr_player_sync_poll_equipped(XrrNetManager* mgr)
{
    if (!mgr || !mgr->is_session_active()) return;
    if (!g_pGameLevel) return;  // session may be active before/after a level

    // 4 Hz throttle (plan 5): the poll builds half a dozen section strings and
    // runs several smart_casts — per-frame was pure waste for changes that
    // happen at human speed. Poll-based = last-state-wins, so the throttle
    // changes detection latency (≤250 ms, imperceptible on a REMOTE avatar),
    // never correctness.
    {
        auto& stt = s_player_sync;
        const u32 now = Device.dwTimeGlobal;
        if (now < stt.equipped_next_poll_ms) return;
        stt.equipped_next_poll_ms = now + 250;
        ++xrr_stats().equipped_polls;
    }

    // Suppress during inventory restore — sending empty state would wipe host PeerDb.
    if (mgr->has_pending_restore()) return;

    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor) return;

    auto& st = s_player_sync;

    // Read current state.
    pcstr visual_pc = actor->cNameVisual().c_str();
    xr_string visual = visual_pc ? visual_pc : "";

    xr_string outfit_sec;
    if (PIItem outfit = actor->inventory().ItemFromSlot(OUTFIT_SLOT))
        outfit_sec = outfit->object().cNameSect().c_str();

    xr_string helmet_sec;
    if (PIItem helm = actor->inventory().ItemFromSlot(HELMET_SLOT))
        helmet_sec = helm->object().cNameSect().c_str();

    // The weapon channel shows the in-hand weapon/grenade, OR — when the peer is
    // holstered or holding a PDA/detector — the weapon slung on the back (see
    // resolve_avatar_weapon). The PDA's own left-hand pose still flows through
    // detector_sec → XrrDeviceTorso::ePDA independently. A stalker can't hold a
    // PDA as a weapon, so PDAs are never routed here (resolve filters them out).
    AvatarWeaponView wv = resolve_avatar_weapon(actor);
    CInventoryItem* witem = wv.item;
    u8              slot  = wv.slot;

    xr_string weapon_sec;
    u8        addon_state = 0;
    s8        fire_mode_index = 0;
    // gl_mode is intentionally not polled here — a pure GL toggle rides
    // WPN_STATE_EDGE, not a PLAYER_EQUIPPED resend. send_equipped still reads the
    // live gl_mode into every snapshot it sends (join-seed + reconcile absolute).
    if (witem)
    {
        weapon_sec = witem->object().cNameSect().c_str();

        // Slot/active-item race guard: holster/equip is async, so GetActiveSlot()
        // can update before ActiveItem() catches up (or vice versa). Sending now
        // produces (weapon, slot) pairs the peer can't satisfy. Wait for the next
        // tick when they're consistent. (Slung weapons come from ItemFromSlot(slot)
        // so this holds for them by construction.)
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

    // Section sent is constant — proxy spawns one canonical device_torch
    // regardless of which actor light is the source (head torch / hand torch /
    // both), avoiding respawn churn when the actor toggles between them.
    bool      torch_on  = xrr_actor_torch_on(actor);
    xr_string torch_sec = "device_torch";

    // First valid poll seeds the baseline without sending — actor spawn already
    // pushes initial state through xrr_player_sync_send_full. A pending
    // equipped_force_send (post-restore) falls through to the send below:
    // send_full's snapshot predates the restore, so seeding silently here
    // would leave the pre-restore (naked) state as the last one on the wire.
    if (!st.equipped_baseline_valid)
    {
        st.last_visual           = visual;
        st.last_outfit_sec       = outfit_sec;
        st.last_helmet_sec       = helmet_sec;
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
    bool outfit_changed     = (st.last_outfit_sec       != outfit_sec);
    bool helmet_changed     = (st.last_helmet_sec       != helmet_sec);
    bool weapon_changed     = (st.last_weapon_sec       != weapon_sec);
    bool slot_changed       = (st.last_slot             != slot);
    bool addon_changed      = (st.last_addon_state      != addon_state);
    bool detector_changed   = (st.last_detector_sec     != detector_sec);
    bool fire_mode_changed  = (st.last_fire_mode_index  != fire_mode_index);
    bool torch_changed      = (st.last_torch_on         != torch_on)
                           || (st.last_torch_sec        != torch_sec);

    // gl_mode is deliberately NOT a send trigger: a pure GL toggle rides the
    // reliable WPN_STATE_EDGE (eSwitch) now, not a PLAYER_EQUIPPED resend — that
    // per-equip gl_mode absolute retired to avoid two channels for one event. The
    // current gl_mode is still WRITTEN into every equip snapshot send_equipped
    // builds (join-seed + reconcile absolute); it just no longer triggers one.
    if (!st.equipped_force_send
        && !visual_changed && !outfit_changed && !helmet_changed && !weapon_changed
        && !slot_changed && !addon_changed && !detector_changed
        && !fire_mode_changed && !torch_changed)
        return;
    st.equipped_force_send = false;

    // send_equipped reads visual/armor live from the actor, so a light-only
    // change (torch/addon/fire-mode/GL) carries the SAME worn gear as any
    // other change — the old only_light_change ""/"" fast path wiped the
    // host's PeerDb outfit on every torch toggle.
    xrr_player_sync_send_equipped(mgr, weapon_sec.c_str(), slot,
                                  witem ? static_cast<u16>(witem->object().ID()) : u16(-1));

    st.last_visual           = visual;
    st.last_outfit_sec       = outfit_sec;
    st.last_helmet_sec       = helmet_sec;
    st.last_weapon_sec       = weapon_sec;
    st.last_slot             = slot;
    st.last_addon_state      = addon_state;
    st.last_detector_sec     = detector_sec;
    st.last_fire_mode_index  = fire_mode_index;
    st.last_torch_on         = torch_on;
    st.last_torch_sec        = torch_sec;
}

// ── Inventory snapshot (peer → host) ────────────────────────────────────────
// Recovery / rekey channel only after the delta-arch landed: fires once
// post-restore (XrrPendingRestore flips inv_force_send) and on host's
// REQUEST_INVENTORY when MUTATE for an unknown pid is detected.  No
// periodic heartbeat — ITEM_INTENT carries every per-item change live.

static void send_inventory_snapshot(XrrNetManager* mgr)
{
    if (!g_pGameLevel) return;
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (!actor || !actor->g_Alive()) return;

    XrrWriter w;
    w.w_u32(actor->get_money());

    // Reserve space for item count, fill in after iteration.
    size_t count_pos = w.buf.size();
    w.w_u16(0);

    u16 item_count = 0;
    for (PIItem pi : actor->inventory().m_all)
    {
        if (!pi) continue;
        pcstr sec = pi->object().cNameSect().c_str();
        if (!sec || !sec[0]) continue;

        // Canonical capture — XrrItemSnapshot::from_item owns the per-field
        // semantics (incl. the GL/primary magazine swap re-read and the
        // se_object blob). Only the wire ORDER here is PLAYER_INVENTORY-
        // specific (v4 layout: id + count + slot/place inline), so fields are
        // written manually from the snapshot.
        const XrrItemSnapshot snap = XrrItemSnapshot::from_item(pi);
        const bool is_ammo = smart_cast<CWeaponAmmo*>(&pi->object()) != nullptr;
        const u16  count   = is_ammo ? snap.ammo_count : u16(1);
        const u8   slot    = static_cast<u8>(std::min(pi->CurrSlot(), u16(0xFE)));
        const u8   place   = static_cast<u8>(pi->CurrPlace());

        w.w_u32(static_cast<u32>(pi->object().ID()));   // v4: peer-side stable key
        w.w_str(sec);
        w.w_u16(count);
        w.w_f32(snap.condition);
        w.w_u16(snap.ammo_elapsed);
        w.w_u8(snap.ammo_type);
        w.w_u8(snap.gl_grenades);
        w.w_u8(snap.addon_state);
        w.w_u8(slot);
        w.w_u8(place);
        w.w_u8(snap.remaining_uses);    // v4
        const u8 upg_count = snap.upgrades.size() < 255
            ? static_cast<u8>(snap.upgrades.size()) : u8(255);
        w.w_u8(upg_count);
        for (u8 ui = 0; ui < upg_count; ++ui)
            w.w_str(snap.upgrades[ui].c_str());

        // Per-item Lua se_object blob (parts/PDA-info/…). The recovery snapshot
        // wipes + rebuilds host PeerDb, so it must carry it or it'd be lost.
        xrr_write_se_blob_field(w, snap.se_data_blob);
        ++item_count;
    }

    // Patch item count at the reserved position.
    std::memcpy(&w.buf[count_pos], &item_count, sizeof(u16));

    for (int i = 0; i < 4; ++i)
        w.w_str(ACTOR_DEFS::g_quick_use_slots[i]);

    mgr->send_to_host_reliable(XrrMsgType::PLAYER_INVENTORY, w.buf);
}

void xrr_player_inventory_tick(XrrNetManager* mgr)
{
    if (mgr->is_host()) return;
    if (!mgr->is_game_loaded()) return;
    if (mgr->has_pending_restore()) return;  // restore in progress — wait

    XrrPlayerSyncState& st = s_player_sync;
    if (!st.inv_force_send) return;          // recovery-only — no periodic heartbeat

    send_inventory_snapshot(mgr);
    st.inv_force_send = false;
}

void xrr_player_inventory_send_now(XrrNetManager* mgr)
{
    s_player_sync.inv_force_send = true;
    xrr_player_inventory_tick(mgr);
}

// ── Quickslot sync (peer → host) ────────────────────────────────────────────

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

// ── Engine bridge: local actor consumed an item → mirror as a peer animation ──
// Called from CInventory::Eat, right after the Actor()->callback(eUseObject)
// dispatch — the sole engine emitter of the actor_on_item_use script callback.
// Fires for the LOCAL actor only (Eat gates on Actor()->m_inventory == this),
// on both host and peer; rpc_peer_anim_item fans the played torso animation out
// to every peer's proxy of this player (byte-identical to the former Lua
// XrrPlayers():SendPeerAnimItem path).
//
// Verbatim promotion of the former Lua actor_on_item_use handler
// (xrr_callbacks.script) plus its IsFood/IsTablets/… classifier helpers
// (xrr_core.script) — both single-use for this feature and now deleted. The
// classification reads the config "kind" field + section-name substrings; each
// substring is metacharacter-free, so strstr faithfully ports Lua's
// string.find/match. The if/else order is load-bearing: IsTablets precedes
// the other i_medical branches, and the bare i_medical branch is the
// catch-all last. ONE deliberate departure from the Lua chain: IsCigar now
// precedes IsDrink — every vanilla smokable (cigar*, cigarettes*) is
// kind=i_drink, so the ported drink-first order meant the smoke anim never
// actually played.
void xrr_on_actor_item_use(pcstr section)
{
    XrrNetManager* mgr = XrrNetManager::get();
    // == Lua gate (XrrIsHosted() or XrrIsConnected()); no-op solo → vanilla unchanged.
    if (!mgr || !mgr->is_session_active()) return;
    if (!section || !section[0]) return;

    // FDDA (Food/Drug/Drinks Animations) eats a hidden "items_anm_dummy" food
    // item after the real one only to swallow the default use-sound; that eat
    // routes through CInventory::Eat too and, being kind=i_food, would mirror as
    // eating a sausage on top of every consumable. Never a real player action.
    if (0 == xr_strcmp(section, "items_anm_dummy")) return;

    // Guard line_exist: every CEatableItem defines "kind", but r_string asserts
    // on a missing line — the Lua r_string would have errored here instead.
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
    bool  stock_torso = false;   // full-body-authored stock clip → wire flag 0x10 (torso-only)

    if (medical && (has("drug_") || iss("antirad_kalium") || iss("yadylin") || iss("akvatab")))
    {                                                               // IsTablets
        motion = "xrr_use_tablets"; dur = 2.0f;
    }
    else if ((isk("i_food") || isk("i_drink")) && cigar)            // IsCigar — must precede IsDrink:
    {                                                               // every vanilla smokable is kind=i_drink
        // Stock stalker smoking drag (stalker_animation.omf): authored
        // full-body + StopAtEnd, 199 frames ≈ 6.6 s @30fps. Forced onto the
        // torso partition on the receiver (flag 0x10) so the legs keep
        // locomoting; duration matches the clip so the hold releases with it.
        motion = "stoya_kurit_in2"; dur = 6.6f; stock_torso = true;
    }
    else if (isk("i_drink"))                                         // IsDrink
    {
        motion = "xrr_use_drink"; dur = 2.0f;
    }
    else if (isk("i_food") || isk("i_mutant_cooked"))               // IsFood (cigars already claimed)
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
        mgr->rpc_peer_anim_torso_item(motion, dur, "", section);
    else
        mgr->rpc_peer_anim_item(motion, dur, "", section);
}
