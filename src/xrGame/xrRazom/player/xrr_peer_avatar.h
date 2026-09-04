#pragma once
#include "../../actor_mp_client.h"
#include "../mirror/xrr_device_torso.h"   // detector/PDA torso clip selector

struct SHit;

// CXrrPeerAvatar — CActor-derived client entity for peer player avatars.
//
// Rides the engine's own remote-player machinery rather than replicating
// player-ness by hand: for a non-CurrentControlEntity actor, shedule_Update's
// remote branch (Actor.cpp) runs make_Interpolation → g_sv_Orientate →
// g_SetAnimation once NET/NET_A are fed.
//
// Invariants:
//  - The spawn NEVER carries M_SPAWN_OBJECT_ASPLAYER (force-stripped in
//    net_Spawn): g_actor, Level().SetEntity and the alife graph actor all key
//    on that flag — without it this is an actor-shaped entity, never THE player.
//  - Section [xrr_avatar] (mod_system_xrr_proxy.ltx) points script_binding at
//    xrr_core.bind_avatar, never vanilla's — bind_stalker.actor_init on a
//    second actor would clobber db.actor.
//  - flCanSave = FALSE, online-pinned, registered as a player dummy — all done
//    by the class-agnostic spawn sites (xrr_proxy_spawn / mirror spawn drain).
class CXrrPeerAvatar : public CActorMP
{
    typedef CActorMP inherited;
    typedef CActor   actor_inherited;

public:
    BOOL net_Spawn(CSE_Abstract* DC) override;

    // ── Stage 1: owner-authoritative state application ───────────────────────
    // Feeds the native remote-actor pipeline from a PLAYER_STATE delta: builds
    // a net_update (+ net_update_A when the PLAYER_PHYS slice is present) and
    // hands it to CActorMP's process_packet/postprocess_packet fan-out —
    // NET/NET_A push, m_bInterpolate, CrPr registration. From there the engine
    // runs everything itself: shedule_Update's non-control branch does
    // make_Interpolation → g_sv_Orientate → g_SetAnimation(mstate_real).
    void apply_player_state(u16 mask,
                            const Fvector& pos, float body_yaw,
                            float torso_yaw, float torso_pitch, float torso_roll,
                            float health, u32 mstate_bits, u8 flags, u8 active_slot,
                            bool have_vel, const Fvector& vel,
                            bool have_phys, const Fquaternion& phys_quat,
                            const Fvector& phys_lin_vel, u32 lag_ms);

    // Per-frame interpolation sampling. CActor only calls make_Interpolation
    // from shedule_Update (scheduler cadence) — vanilla MP smoothness relied on
    // frequent net updates; we sample the spline every render frame instead.
    void UpdateCL() override;

    // PLAYER_EQUIPPED: full-body visual swap + active weapon via the
    // class-agnostic mirror weapon channel + fire-mode / underbarrel-GL-mode
    // on the active weapon (proxy parity — GL mode makes the ACTOR_SHOTS
    // replay launch a real local grenade instead of firing the rifle barrel).
    // detector carries the sender's detector/binoc/PDA-in-hand section:
    // ensure_detector's mesh-attach half is class-agnostic (its stalker half
    // no-ops on actors); note_detector_section drives the avatar's OWN
    // XrrDeviceTorso selector, which g_SetAnimation consults via
    // xrr_device_torso_motion. torch_sec/torch_on drive ensure_torch — the
    // same mirror head-torch channel the proxy used (the sender collapses
    // head + hand light into one canonical device_torch).
    // weapon_item_id: the sender's id for the equipped item, 0xFFFF when
    // unknown. An avatar holds a REAL inventory, so two items of one section
    // in one avatar is an ordinary state and section-keyed activation is
    // genuinely ambiguous — the id disambiguates it.
    void apply_equipped(pcstr visual, pcstr weapon, u8 active_slot, u8 addon_state,
                        u8 fire_mode, u8 gl_mode, pcstr detector,
                        pcstr torch_sec, u8 torch_on, u16 weapon_item_id = u16(-1));

    // Reload puppet — same mechanism as the proxy's apply_weapon_state: raw
    // SetState(eReload) + the sender's substate held so the weapon's own
    // (mistimed) reload machine never runs, while g_SetAnimation reads
    // GetState()/GetReloadState() and plays the reload torso phases natively.
    // A non-reload state releases the puppet. Driven by the WPN_STATE_EDGE
    // eReload/eIdle cases (live) and the AI_WEAPON_STATE join-seed absolute.
    void apply_weapon_state(u8 weapon_state, u8 substate);

    // WPN_STATE_EDGE receive — the consolidated state edge for the player's
    // held item. CWeapon edges route each allowlisted SwitchState to the landed
    // receive machinery: eReload/eIdle → apply_weapon_state (reload puppet /
    // release, incl. the tri-state-shotgun shim); eSwitch → GL-mode ABSOLUTE
    // (aux carries the sender's post-flip m_bGrenadeMode: native SwitchMode
    // when idle for sound+anim, silent SetGrenadeLauncherMode fallback so a
    // busy avatar never stays on the wrong barrel); eBore → OnStateSwitch
    // (idle fidget); eFire/eFire2 (knife-only on the sender) → the knife's
    // native attack machine (damage-less swing — SendHitAllowed gates
    // non-local actors). CMissile edges (substate == XRR_WSE_SUB_MISSILE, checked
    // first — the two enums collide numerically) replay eThrowStart/eThrow
    // through the held missile's native machine so the wind-up and swing start
    // when the sender's did; the projectile spawn stays on
    // PLAYER_GRENADE_THROW. Replaces the per-tick AI_WEAPON_STATE reload
    // trigger, the per-equip gl_mode apply, and the FLAG_RELOAD missile
    // wind-up repurpose as the LIVE driver. aux = the wire ammo_type byte,
    // repurposed per-state (currently only eSwitch reads it).
    void apply_weapon_edge(u8 weapon_state, u8 substate, u8 aux);

    // PLAYER_GRENADE_THROW: the spawn half (PendingPeerGrenade enqueue — the
    // grenade flies + explodes here, initiator set so Explode's mirror gates
    // suppress local damage) + the native throw pose via drive_throw_pose.
    void apply_grenade_throw(pcstr section, u32 host_grenade_id,
                             const Fvector& origin, const Fvector& velocity);

    // FALLBACK throw-arm swing for the PLAYER_GRENADE_THROW spawn: live throws
    // animate via the WPN_STATE_EDGE missile relay, so this no-ops when the
    // held missile is already in (or past) eThrow and only drives the swing
    // when the edges didn't run (slot switch in flight, late equip).
    // g_SetAnimation reads M->GetState() and plays the attack/all_attack_2
    // swing itself; the state machine self-advances on the NPC motion_length
    // path (eThrow → eThrowEnd → eShowing → eIdle), and CMissile::Throw /
    // CBolt::Throw early-out for mirror-registry members so no second
    // projectile spawns. Host and peer receive paths both call this.
    void drive_throw_pose(pcstr section);

    // PEER_ANIM (item-use / script gestures): play the wire motion as the
    // actor's native one-shot torso overlay (the m_bAnimTorsoPlayed mechanism
    // the drop animation uses) — NOT the stalker script-anim channel. Clips
    // missing from the avatar's OMF set are silently skipped via
    // ID_Cycle_Safe. The consumable prop (vodka bottle, medkit, …) attaches
    // through the shared MirrorRegistry::ensure_prop visual channel for the
    // anim's duration; flags bit 0x08 = cancel.
    void play_use_anim(pcstr motion, u8 flags, float duration_sec, pcstr item_section);

    // Record the sender's detector/PDA-in-hand section and drive the
    // XrrDeviceTorso phase FSM (draw/active/holster). Binoculars are excluded
    // — they arrive as a real weapon (native binocular pose). Called from
    // apply_equipped (live) and the deferred-equip drain (join).
    void note_detector_section(pcstr detector);

    // Reliable PLAYER_DIED edge — the ONLY way the avatar dies (streamed health
    // is clamped above zero in apply_player_state).
    void apply_death();

    // True when the peer's weapon is visually slung on its back (synced
    // FLAG_STRAPPED). Read by the xr_meet patch via XrrPlayers() so host NPCs
    // evaluate the PEER's posture (active_item() alone misreports "weapon in
    // hand" while strapped).
    bool xrr_weapon_strapped() const { return m_xrr_strapped; }

    // Relay to the owning peer, then SWALLOW local application: avatar health
    // is owner-authoritative, CActor has no invulnerable() gate, and letting
    // CActor::Hit run would drift conditions and fire player-only hit
    // machinery on a remote body.
    void Hit(SHit* pHDS) override;

    // CActor::Die is written for THE player: it flips the death camera, hides
    // the game UI and starts the "game_over" tutorial (IsGameTypeSingle is
    // always true here). Route around it — grand-parent CEntityAlive::Die
    // still triggers the ragdoll (character_physics_support()->in_Die()).
    void Die(CObject* who) override;

    // CActorMP's net_Export/net_Import speak the MP wire format
    // (actor_mp_state_holder), but our server entity is a plain
    // CSE_ALifeCreatureActor whose UPDATE_Read/Write expect CActor's format —
    // route past CActorMP so the SP update path parses correctly. Stage 1
    // applies peer state directly (PLAYER_STATE → snapshot), not through these.
    void net_Export(NET_Packet& P) override { actor_inherited::net_Export(P); }
    void net_Import(NET_Packet& P) override { actor_inherited::net_Import(P); }
    BOOL net_Relevant() override { return actor_inherited::net_Relevant(); }

    // GEG_PLAYER_USE_BOOSTER is the vanilla-MP game-event path — dead in our
    // sessions; everything else goes through CActor as usual.
    void OnEvent(NET_Packet& P, u16 type) override { actor_inherited::OnEvent(P, type); }

protected:
    // CActorMP pins cam_active to eacFirstEye, which routes renderable_Render
    // into the first-person body specialisation (legs/shadow only). The avatar
    // must render as a full third-person body, so pin eacLookAt instead.
    void cam_Set(EActorCameras style) override;

    // Interpolation-velocity backstop. The primary fix for inflated body
    // velocity is the per-frame body→Position() anchor in UpdateCL (stale
    // IStart widened the spline bracket — see the comment there); this
    // override additionally clamps the SetVelocity(SpeedVector) the vanilla
    // make_Interpolation writes to the peer's true reported body speed
    // (m_xrr_wire_speed + headroom), so catch-up teleports (join seed,
    // blocked-body divergence) can't ram fracture-grade velocity into prop
    // contacts — box damage is ~½·μ·v² (E_NLD, Physics.cpp), threshold 5
    // vs box health 1.0 makes any single spike a break.
    void make_Interpolation() override;

    // Detector/PDA torso pose: g_SetAnimation calls this after its vanilla
    // torso selection and takes the returned clip when valid — the SAME
    // XrrDeviceTorso selector (and grafted overlay clips) the proxy's stalker
    // torso driver used, fed from native actor state instead of stalker
    // movement/mental machinery.
    MotionID xrr_device_torso_motion(u32 mstate_rl, u32 moving_idx) override;

    // Full-body scripted gesture (guitar/harmonica/eat/sleep/... — PEER_ANIM
    // motions authored for the whole skeleton, not the torso-only overlay
    // partition). Active while m_xrr_full_body_end_ms hasn't elapsed;
    // g_SetAnimation then plays it on legs+torso+head simultaneously (see
    // Actor.h's xrr_full_body_motion / the all_attack_X vanilla precedent).
    MotionID xrr_full_body_motion() override;

    // Spine/shoulder pitch-bend gate (proxy parity — see Actor.h's
    // xrr_torso_pitch_active). False (arms stay neutral regardless of
    // camera pitch) unless the peer is holding a weapon/missile AND isn't in
    // safemode — mirrors xrr_device_torso_motion's eMentalStateDanger check.
    // Lowered (unzoomed) binoculars also stay neutral, matching the relaxed
    // legs/torso they get from g_SetAnimation's xrr_binoc_lowered gate.
    bool xrr_torso_pitch_active() override;

    // Weapon bone selection. CActor::g_WeaponBones (Actor_Weapon.cpp:130) always
    // returns the fixed hand bones with no strap branch. Add the CAI_Stalker →
    // CObjectHandler::weapon_bones (object_handler.cpp:168) back-sling: when the
    // active weapon is strapped, return the LTX strap bones so the weapon's render
    // transform re-parents to the back; fall back to the vanilla hand bones (via
    // inherited) otherwise. Every weapon-render consumer reads these
    // (Weapon.cpp:214, inventory_item.cpp:1301, Missile, CharacterPhysicsSupport).
    void g_WeaponBones(int& L, int& R1, int& R2) override;

    // Fire origin for replayed ACTOR_SHOTS shells. CActor::g_fireParams
    // (Actor_Weapon.cpp:114) reads g_player_hud / HUD().GetPick() — the LOCAL
    // player's first-person pick globals — so the avatar's bullets spawned on
    // the OBSERVER's own camera ray (phantom tracers/ricochets past every
    // player's head, wherever the shooter was). Return the weapon's world-space
    // fire bone instead — the same source CAI_Stalker::g_fireParams gives
    // mirror NPCs.
    void g_fireParams(const CHudItem* pHudItem, Fvector& P, Fvector& D) override;

private:
    // Animated holster/draw gesture for the strapped weapon. On the
    // FLAG_STRAPPED edge, plays TW->holster (raw SetState(eHiding), weapon still
    // in hand) then slings via strapped_mode when the window elapses; mirror for
    // draw (strapped_mode off + TW->draw). Deferred/released on a real slot switch
    // in flight (the swap double-draw fix). apply_ is edge-driven from
    // apply_player_state; update_ re-asserts / completes the gesture each UpdateCL.
    void apply_strap_transition(bool want_strapped);
    void update_strap_transition();

    // Detector/PDA torso clip selector + draw/holster phase FSM. Driven by
    // note_detector_section; read every g_SetAnimation pass.
    XrrDeviceTorso m_xrr_device_torso;

    // Last detector section applied — note_detector_section edge detection.
    xr_string m_xrr_detector_sec;

    // Use-item prop teardown deadline (0 = none). ensure_prop visual removed
    // in UpdateCL once expired.
    u32 m_xrr_prop_end_ms{ 0 };

    // Use-anim release deadline + the held motion (0/invalid = none). The
    // xrr_use_* clips are authored for the proxy's duration-driven script
    // channel, not stop-at-end — CBlend fires the end callback ONLY for
    // stop-at-end clips (animation_blend.h update_play), so
    // AnimTorsoPlayCallBack never clears m_bAnimTorsoPlayed for them and the
    // pose would hold forever. UpdateCL releases at the wire duration, like
    // the proxy's m_anim_deadline_ms → cancel_peer_anim.
    u32      m_xrr_use_end_ms{ 0 };
    MotionID m_xrr_use_motion;

    // Full-body gesture state (guitar/harmonica/eat/sleep/dinamit) — the
    // motion routed to xrr_full_body_motion() instead of the torso overlay
    // above. Released at the wire duration in UpdateCL, same deadline
    // pattern as m_xrr_use_end_ms; 0 = no gesture playing.
    MotionID m_xrr_full_body_motion;
    u32      m_xrr_full_body_end_ms{ 0 };

    // Set from FLAG_STRAPPED in apply_player_state; see xrr_weapon_strapped().
    bool m_xrr_strapped{ false };

    // |phys_lin_vel| of the last PLAYER_PHYS slice — the peer's TRUE body
    // speed, cached for the make_Interpolation velocity backstop. (The wire
    // "vel" field is NOT usable for this: it carries GetMovementSpeed() =
    // NET_SavedAccel, the control acceleration, ~10x the speed.)
    float m_xrr_wire_speed{ 0.f };

    // Holster/draw gesture state (apply_/update_strap_transition). kind: 0 = none,
    // 1 = holstering (→ sling at deadline), 2 = drawing (→ idle at deadline).
    u8  m_strap_anim_kind{ 0 };
    u32 m_strap_anim_until_ms{ 0 };

    // Strap bone-ID cache for g_WeaponBones — the mutable m_strap_* cache in
    // CObjectHandler (object_handler.h:38-40), ported: LL_BoneID is a string
    // lookup and g_WeaponBones runs every render frame, so resolve strap_bone0/1
    // once per weapon ID. BI_NONE = bone absent on this avatar's outfit skeleton
    // (→ hand-bone fallback). u16(-1) object id = cache empty.
    int m_xrr_strap_bone0{ BI_NONE };
    int m_xrr_strap_bone1{ BI_NONE };
    u16 m_xrr_strap_object_id{ u16(-1) };
};
