#pragma once

#include "xrCore/_vector3d.h"      // Fvector
#include "xrCore/_stl_extensions.h" // xr_string
#include <unordered_map>

class XrrNetManager;

// Sender's PLAYER_STATE send-rate cap.
//
// Historical tuning basis (proxy era, retired at the Stage-4 unhook):
// matched to CRemotePhysSync's predicted-state curve duration
// (ConstTime ~= (fixed_step - FrameTime) * 1000 + GetInterpolationSteps()
// * fixed_step * 1000 ~= 64 ms at default GetInterpolationSteps()=3) so a
// 60 ms send period let each curve complete before the next sample
// restarted it — shorter periods produced visible locomotion-clip flicker
// via SpeedVector discontinuities. The avatar's native CrPr prediction
// (CActorMP) may have different timing characteristics; this cadence has
// NOT been re-derived for it and is left unchanged pending measurement.
//
// Trade-off: ~40 ms more input-to-visual latency on peers vs a 20 ms
// regime. Matches vanilla MP's 10-15 Hz cadence in spirit.
static const u32 XRR_PLAYER_SYNC_PERIOD_MS = 60;  // ~17 Hz

// Local actor's last-broadcast snapshot. Owned by XrrNetManager::m_player_sync so it's
// reset cleanly on end_session and persists for the session's lifetime; mutated only
// from xrr_player_sync.cpp.
struct XrrPlayerSyncState
{
    // Outbound delta-compression baseline (PLAYER_STATE)
    Fvector pos {0, 0, 0};
    Fvector vel {0, 0, 0};  // CPHMovementControl::GetCharacterVelocity baseline

    // PLAYER_PHYS payload: previous position (for SPHNetState.previous_position),
    // full 3D linear velocity (SPHNetState.linear_vel), quaternion (body rotation).
    // Cached one tick back so the receiver's predicted-state pipeline gets a
    // (position, previous_position) pair to derive instantaneous velocity from
    // when linear_vel is zero. Consumed by CXrrPeerAvatar::apply_player_state's
    // net_update_A (CActorMP's native NET_A/CrPr pipeline).
    Fvector prev_phys_pos {0, 0, 0};
    bool    phys_baseline_valid { false };
    float   body_yaw    { 0 };
    float   torso_yaw   { 0 };
    float   torso_pitch { 0 };
    float   torso_roll  { 0 };
    float   health      { 0 };
    float   radiation   { 0 };
    u8      flags       { 0 };
    u8      slot        { 0xFF };
    u8      vtier       { 0 };
    u32     mstate      { 0 };     // full actor Moving() bitfield — drives the proxy's
                                   // ported g_SetAnimation body selector (legs/torso/head)
    u8      last_inhand_slot { 0 };// slot of the last weapon held in hand (0 = NO_ACTIVE_SLOT).
                                   // On holster the proxy slings THIS weapon (strap in place,
                                   // no switch/draw) — see resolve_proxy_weapon.
    u32     tick_count  { 0 };
    u32     send_accum_ms { 0 };      // send-rate accumulator (Device.dwTimeDelta sum,
                                      // gated at XRR_PLAYER_SYNC_PERIOD_MS ≈ 17 Hz)
    bool    baseline_valid{ false };  // first send forces full snapshot

    // Equipment-poll baseline (PLAYER_EQUIPPED). Single C++ poller covers all
    // transitions — outfit swap, weapon section/slot change, and same-weapon addon
    // attach/detach (scope/silencer/GL).
    u8        last_addon_state { 0 };
    xr_string last_weapon_sec;
    xr_string last_outfit_sec;
    xr_string last_visual;
    xr_string last_helmet_sec;
    xr_string last_detector_sec;  // "" = no detector showing
    u8        last_slot { 0xFF };  // 0xFF = uninitialized; first valid poll forces a send
    bool      equipped_baseline_valid { false };
    // Equipment changes at human speed — poll at 4 Hz, not per frame (plan 5).
    // 250 ms also matches the async slot/ActiveItem race guard inside the poll.
    u32       equipped_next_poll_ms { 0 };
    // One-shot: peer fires send_full to host once after receiving host's first
    // PLAYER_STATE. The host's reliable send_full arrives only after host's
    // mirror for the peer is registered, so this guarantees host's dispatcher
    // is ready when peer's full state lands. Eliminates peer→host TP at start.
    bool      sent_initial_full_to_host { false };

    // false init: first tick sets it true without firing PLAYER_DIED spuriously.
    bool      last_alive { false };

    // Inventory snapshot send state (peer side).
    // Demoted to recovery / rekey only since the delta-arch landed: set true
    // by post-restore (XrrPendingRestore) and by the REQUEST_INVENTORY
    // handler. No periodic heartbeat — INV_ITEM_OP carries live changes.
    bool inv_force_send{ true };  // initial join: fires the first snapshot

    // Weapon state-machine baseline (PLAYER_STATE, AI_WEAPON_STATE bit). Drives
    // the proxy's reload-animation puppet: the proxy holds the host's reload
    // substate so multi-phase (shotgun) reloads match the real reload's length
    // instead of running the proxy weapon's own (mistimed) reload machine.
    u8        prev_weapon_state { 0 };
    u8        prev_weapon_substate { 0 };

    // Fire mode index for the active magazined weapon. Sent in PLAYER_EQUIPPED so
    // the proxy weapon gets SetFireMode() to match the peer's current mode.
    // -1 = uninitialized; forces a send on the first valid poll.
    s8        last_fire_mode_index { -1 };

    // Underbarrel-GL mode for the active CWeaponMagazinedWGrenade. Sent in
    // PLAYER_EQUIPPED so the proxy weapon enters GL mode (visual grenade
    // attached, mag swap) and the proxy's fire path emits the GL effects
    // instead of a regular bullet shot.
    bool      last_gl_mode { false };

    // Slot-10 torch (device_torch and variants). Sent in PLAYER_EQUIPPED so the
    // proxy stalker spawns/toggles a matching CTorch — gives the peer-side view
    // the same flashlight beam the local actor sees.
    bool      last_torch_on { false };
    xr_string last_torch_sec;

    // Consumable quickslots (section names, g_quick_use_slots mirror).
    xr_string last_quick_slots[4];
    bool      quick_slots_baseline_valid { false };

    // ── AFK push state ───────────────────────────────────────────────────────
    // Local actor's idle counter (PEER_PUSH receive-gate): incremented when
    // both MovingState lacks mcAnyMove and position delta is below POS_THRESH.
    // Cleared as soon as either condition fails.  Reaches XRR_PUSH_AFK_MS to
    // arm acceptance.
    u32 afk_ms { 0 };

    // Per-target push-detection state.  Keyed by target peer snetid (the
    // proxy stalker we're pushing into).  contact_ms accumulates while the
    // contact-gate holds continuously; cooldown_ms counts down between sends.
    struct PushTargetState
    {
        u32 contact_ms { 0 };
        u32 cooldown_ms { 0 };
    };
    std::unordered_map<u64, PushTargetState> push_targets;

    // Receive-side push residual.  AddControlVel feeds vExternalImpulse, but
    // ApplyAcceleration normalises the magnitude away (it becomes one frame of
    // "walk in this direction" = ~1 cm displacement).  To get a visible nudge
    // we keep calling AddControlVel each tick for push_residual_ms after a
    // PEER_PUSH arrives.  push_residual_dir is the horizontal unit vector.
    Fvector push_residual_dir { 0, 0, 0 };
    u32     push_residual_ms { 0 };
};

// Derive flag byte from actor state (crouch, mental, strapped, aim, firing).
class CActor;
u8 derive_player_flags(CActor* actor);

// Resolve the weapon the local actor's proxy should show (resolve_proxy_weapon):
// the in-hand weapon/grenade, the incoming weapon mid-switch, or — when
// holstered — the last-held strappable weapon (slung on the back). PDAs are
// filtered out (their pose flows through the detector channel). Fills
// weapon_sec/slot and returns true when a weapon should be shown; leaves
// weapon_sec empty and slot = NO_ACTIVE_SLOT (0) otherwise. Every channel that
// ships the actor's weapon (PLAYER_EQUIPPED poll, join-time send_full, the
// join-bulk dummy entry) MUST use this same resolution — a channel reading
// ActiveItem() raw diverges from the poll baseline and the change never sends.
bool xrr_resolve_proxy_weapon_view(CActor* actor, xr_string& weapon_sec, u8& slot);

// Per-tick send: read local actor state, send PLAYER_STATE delta if changed.
void xrr_player_sync_tick(XrrNetManager* mgr);

// Per-tick poll: detect any equipment change on the local actor (outfit swap,
// weapon section/slot change, same-weapon addon attach/detach) and send
// PLAYER_EQUIPPED. Replaces the former Lua actor_on_item_take/drop/to_slot/update
// hooks in xrr_player_sync.script.
void xrr_player_sync_poll_equipped(XrrNetManager* mgr);

// Force-send full PLAYER_STATE snapshot to a specific peer (join-time).
void xrr_player_sync_send_full(XrrNetManager* mgr, u64 to_netid);

// Send PLAYER_EQUIPPED. visual/armor/helmet/detector/torch/addon state are read
// live from the local actor — callers supply only the resolved weapon view
// (resolve_proxy_weapon output), which they may have race-guarded. Never sends
// when the actor can't be resolved (cutscene view-entity swap) — a blank
// visual/armor on the wire wipes the host's PeerDb gear.
// Routes via the host (broadcast to peers) or to-host (peers only).
void xrr_player_sync_send_equipped(XrrNetManager* mgr,
                                   pcstr weapon_section, u8 slot);

// Peer-side: full inventory snapshot to host. Recovery/rekey only — fires when
// inv_force_send is armed (post-restore, REQUEST_INVENTORY); no periodic heartbeat.
void xrr_player_inventory_tick(XrrNetManager* mgr);

// Peer-side: drain deferred per-item parts (se_object) resyncs queued by a
// discrete condition write (workshop / field repair). Defined in
// xrr_net_manager_send.cpp; no-op on host / outside a session.
void xrr_tick_pending_parts_resync();

// Peer-side: force-send full inventory to host immediately.
void xrr_player_inventory_send_now(XrrNetManager* mgr);

// Per-tick poll: detect quickslot changes and send PLAYER_QUICKSLOTS to host.
void xrr_player_quickslots_poll(XrrNetManager* mgr);

// Reset baseline (on session end / level transition).
void xrr_player_sync_reset();

// True when the local actor has been AFK long enough to accept inbound PEER_PUSH
// nudges (no movement input and no position drift for XRR_PUSH_AFK_MS).
bool xrr_player_sync_is_afk();
