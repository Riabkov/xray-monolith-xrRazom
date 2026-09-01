#pragma once

#include "xrCore/_vector3d.h"      // Fvector
#include "xrCore/_stl_extensions.h" // xr_string
#include <unordered_map>

class XrrNetManager;

// ── PLAYER_STATE send rate: g_xrr_player_sync_ms ─────────────────────────────
// The sender's send-rate cap, live as console cvar "xrr_player_sync_ms" so a
// rate can be A/B'd in-game without a rebuild. Declared in xrr_engine_bridge.h,
// defined in xrr_player_sync.cpp, registered in console_commands.cpp — the
// default is the variable's initialiser and the range is the CMD4 registration,
// so neither is restated anywhere. This block is the sole home of the why.
//
// Receiver pairing: the avatar's make_Interpolation blend window is
// ConstTime = (fixed_step - FrameTime)*1000 + GetInterpolationSteps() *
// fixed_step*1000, and apply_player_state feeds CLevel::UpdateDeltaUpd so
// lvInterpSteps tracks g_cl_lvInterp (net_cl_interpolation, default 0.1 s ->
// window ~100 ms, i.e. each correction blends across one-to-two send
// periods). Before that feed lvInterpSteps was 0 and every correction was a
// near-snap. The default cadence has NOT been re-derived against the restored
// window — shorter periods historically produced locomotion-clip flicker via
// SpeedVector discontinuities; re-measure before changing the default.
//
// Trade-off at the default: ~40 ms more input-to-visual latency on peers vs a
// 20 ms regime. NOT a match for vanilla MP, which ran 30 Hz in both directions
// (psNET_ClientUpdate / psNET_ServerUpdate both default 30 — 33 ms; see
// xrNetServer/NET_Client.cpp net_HasBandwidth and xrServer.cpp Update) —
// roughly half that cadence.
//
// Purely sender-local: receivers are cadence-agnostic (the blend window follows
// g_cl_lvInterp, not arrival spacing), so host and peer may run different values
// and nothing on the wire changes.

// Local actor's last-broadcast snapshot. Defined in xrr_player_sync.cpp,
// reached from other TUs through xrr_player_sync_state(), and cleared by
// xrr_player_sync_reset() — which end_session calls.
struct XrrPlayerSyncState
{
    // Outbound delta-compression baseline (PLAYER_STATE)
    Fvector vel {0, 0, 0};  // CActor::GetMovementSpeed() baseline — commanded
                            // ACCELERATION (NET_SavedAccel), not velocity; the
                            // wire field keeps the legacy name. See the Path C
                            // note at the sampler in xrr_player_sync.cpp.
    float   torso_roll  { 0 };
    float   health      { 0 };
    float   radiation   { 0 };
    u8      flags       { 0 };
    u8      slot        { 0xFF };
    u8      vtier       { 0 };
    u32     mstate      { 0 };     // full actor Moving() bitfield — drives the proxy's
                                   // ported g_SetAnimation body selector (legs/torso/head)
    u8      last_inhand_slot { 0 };// slot of the last weapon held in hand (0 = NO_ACTIVE_SLOT).
                                   // On holster the avatar slings THIS weapon (strap in place,
                                   // no switch/draw) — see resolve_avatar_weapon.
    u32     tick_count  { 0 };
    u32     send_accum_ms { 0 };      // send-rate accumulator (Device.dwTimeDelta
                                      // sum, gated at g_xrr_player_sync_ms)
    u32     tick_elapsed_ms { 0 };    // real ms since the previous tick BODY ran.
                                      // Separate from send_accum_ms because that
                                      // one keeps a sub-period remainder across
                                      // invocations — see xrr_player_sync_tick.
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
    // One-shot: post-restore resend (XrrPendingRestore sets it when the holster
    // window ends). The equip poll is suppressed for the whole restore, so when
    // the baseline seeds AFTER the restore it seeds the already-dressed state and
    // the no-change early-out would swallow the equip — while the only snapshot
    // ever sent (send_full's, fired pre-restore) carried the naked spawn visual.
    // Forcing one send after every restore guarantees the dressed state ships.
    bool      equipped_force_send { false };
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
    // handler. No periodic heartbeat — ITEM_INTENT carries live changes.
    bool inv_force_send{ true };  // initial join: fires the first snapshot

    // (Weapon state-machine baseline retired: reload/GL-toggle/bore moved off the
    // PLAYER_STATE AI_WEAPON_STATE delta and the PLAYER_EQUIPPED gl_mode absolute
    // onto the reliable WPN_STATE_EDGE. The active weapon's current state is now
    // sampled live in send_full for the join seed; no per-tick baseline needed.)

    // Fire mode index for the active magazined weapon. Sent in PLAYER_EQUIPPED so
    // the proxy weapon gets SetFireMode() to match the peer's current mode.
    // -1 = uninitialized; forces a send on the first valid poll.
    s8        last_fire_mode_index { -1 };

    // Slot-10 torch (device_torch and variants). Sent in PLAYER_EQUIPPED so the
    // proxy stalker spawns/toggles a matching CTorch — gives the peer-side view
    // the same flashlight beam the local actor sees.
    bool      last_torch_on { false };
    xr_string last_torch_sec;

    // Consumable quickslots (section names, g_quick_use_slots mirror).
    xr_string last_quick_slots[4];
    bool      quick_slots_baseline_valid { false };

    // ── AFK push state ───────────────────────────────────────────────────────
    // Local actor's idle counter (PEER_PUSH receive-gate): accumulates while
    // MovingState lacks mcAnyMove, cleared the moment it doesn't.  Position
    // drift is deliberately ignored (see update_afk_counter) — an inbound push
    // displaces the actor a few cm and must not re-arm the window.  Reaches
    // XRR_PUSH_AFK_MS to arm acceptance.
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

// Resolve the weapon the local actor's avatar should show (resolve_avatar_weapon):
// the in-hand weapon/grenade, the incoming weapon mid-switch, or — when
// holstered — the last-held strappable weapon (slung on the back). PDAs are
// filtered out (their pose flows through the detector channel). Fills
// weapon_sec/slot and returns true when a weapon should be shown; leaves
// weapon_sec empty and slot = NO_ACTIVE_SLOT (0) otherwise. Every channel that
// ships the actor's weapon (PLAYER_EQUIPPED poll, join-time send_full, the
// join-bulk dummy entry) MUST use this same resolution — a channel reading
// ActiveItem() raw diverges from the poll baseline and the change never sends.
bool xrr_resolve_avatar_weapon_view(CActor* actor, xr_string& weapon_sec, u8& slot);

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
// (resolve_avatar_weapon output), which they may have race-guarded. Never sends
// when the actor can't be resolved (cutscene view-entity swap) — a blank
// visual/armor on the wire wipes the host's PeerDb gear.
// Routes via the host (broadcast to peers) or to-host (peers only).
// weapon_item_id is the sender's id for that item, 0xFFFF when there is none —
// the receiver activates BY ID, which a section alone can no longer
// disambiguate now that avatar mirrors carry real inventories (§0.2).
void xrr_player_sync_send_equipped(XrrNetManager* mgr,
                                   pcstr weapon_section, u8 slot,
                                   u16 weapon_item_id = u16(-1));

// Peer-side: full inventory snapshot to host. Recovery/rekey only — fires when
// inv_force_send is armed (post-restore, REQUEST_INVENTORY); no periodic heartbeat.
void xrr_player_inventory_tick(XrrNetManager* mgr);

// Drain deferred per-item se_object (parts) resyncs. Ownership decides the
// voice: host states its own AND box/corpse items with ITEM_STATE(SE_DATA),
// a peer states only its own with MUTATE(SE_DATA). Defined in
// xrr_net_manager_send.cpp; no-op outside a session.
void xrr_tick_pending_parts_resync();

// Queue one item's se_object table for the resync above. Called from
// xrr_mark_se_object_dirty, i.e. for every se_save_var write on an item —
// whatever wrote it (a repair's set_parts_con, evaluate_parts minting or
// re-rolling, any mod key). Design: docs/plans/xrr_parts_ownership.md.
void xrr_enqueue_parts_resync(u16 item_id);

// Peer-side: force-send full inventory to host immediately.
void xrr_player_inventory_send_now(XrrNetManager* mgr);

// Per-tick poll: detect quickslot changes and send PLAYER_QUICKSLOTS to host.
void xrr_player_quickslots_poll(XrrNetManager* mgr);

// The module's single instance of the state above. Non-const: several inbound
// handlers write it (see xrr_rpc_player_sync.cpp, xrr_pending_restore.cpp).
XrrPlayerSyncState& xrr_player_sync_state();

// Reset baseline (on session end / level transition).
void xrr_player_sync_reset();

// True when the local actor has been AFK long enough to accept inbound PEER_PUSH
// nudges (no movement input and no position drift for XRR_PUSH_AFK_MS).
bool xrr_player_sync_is_afk();
