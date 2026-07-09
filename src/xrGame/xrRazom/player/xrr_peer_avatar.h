#pragma once
#include "../../actor_mp_client.h"

struct SHit;

// CXrrPeerAvatar — CActor-derived client entity for peer player avatars
// (actor-avatar pivot, docs/plans/xrr_actor_avatar_pivot.md).
//
// Replaces CProxyStalker's hand-rolled replication of player-ness with the
// engine's own remote-player machinery: for a non-CurrentControlEntity actor,
// shedule_Update's remote branch (Actor.cpp) runs make_Interpolation →
// g_sv_Orientate → g_SetAnimation once NET/NET_A are fed (Stage 1). Stage 0
// only makes the class spawnable behind the [xrrazom] avatar_use_actor_class
// switch; CProxyStalker remains the default path.
//
// Invariants:
//  - The spawn NEVER carries M_SPAWN_OBJECT_ASPLAYER (force-stripped in
//    net_Spawn): g_actor, Level().SetEntity and the alife graph actor all key
//    on that flag — without it this is an actor-shaped entity, never THE player.
//  - Section [xrr_avatar] (mod_system_xrr_proxy.ltx) blanks script_binding —
//    bind_stalker.actor_init on a second actor would clobber db.actor.
//  - flCanSave = FALSE, online-pinned, registered as a player dummy — all done
//    by the class-agnostic spawn sites (spawn_peer_proxy / mirror spawn drain).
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
    // frequent net updates; we sample the spline every render frame instead,
    // same as CProxyStalker::UpdateCL does for its adapted pipeline.
    void UpdateCL() override;

    // PLAYER_EQUIPPED: full-body visual swap + active weapon via the
    // class-agnostic mirror weapon channel + fire-mode / underbarrel-GL-mode
    // on the active weapon (proxy parity — GL mode makes the ACTOR_SHOTS
    // replay launch a real local grenade instead of firing the rifle barrel).
    // Torch/detector puppeting is Stage 3.
    void apply_equipped(pcstr visual, pcstr weapon, u8 active_slot, u8 addon_state,
                        u8 fire_mode, u8 gl_mode);

    // AI_WEAPON_STATE reload puppet — same mechanism as the proxy's
    // apply_weapon_state: raw SetState(eReload) + the sender's substate held
    // so the weapon's own (mistimed) reload machine never runs, while
    // g_SetAnimation reads GetState()/GetReloadState() and plays the reload
    // torso phases natively. A non-reload state releases the puppet.
    void apply_weapon_state(u8 weapon_state, u8 substate);

    // PLAYER_GRENADE_THROW: the spawn half of CProxyStalker::apply_grenade_throw
    // (PendingPeerGrenade enqueue — the grenade flies + explodes here, initiator
    // set so Explode's mirror gates suppress local damage). The stalker
    // throw-animation half doesn't apply; avatar missile puppeting is a
    // Stage-1 accepted gap.
    void apply_grenade_throw(pcstr section, u32 host_grenade_id,
                             const Fvector& origin, const Fvector& velocity);

    // Reliable PLAYER_DIED edge — the ONLY way the avatar dies (streamed health
    // is clamped above zero in apply_player_state).
    void apply_death();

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
};
