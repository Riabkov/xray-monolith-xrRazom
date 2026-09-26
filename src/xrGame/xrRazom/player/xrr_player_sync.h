#pragma once

#include "xrCore/_vector3d.h"
#include "xrCore/_stl_extensions.h"
#include <unordered_map>

class XrrNetManager;

// Local actor's last-broadcast snapshot.
struct XrrPlayerSyncState
{
    // PLAYER_STATE delta baseline
    Fvector vel {0, 0, 0};  // commanded acceleration (NET_SavedAccel), not velocity
    float   torso_roll  { 0 };
    float   health      { 0 };
    float   radiation   { 0 };
    u8      flags       { 0 };
    u8      slot        { 0xFF };
    u8      vtier       { 0 };
    u32     mstate      { 0 };     // full actor Moving() bitfield
    u8      last_inhand_slot { 0 };// 0 = NO_ACTIVE_SLOT; the weapon slung on holster
    u32     tick_count  { 0 };
    u32     send_accum_ms { 0 };      // keeps a sub-period remainder across ticks
    u32     tick_elapsed_ms { 0 };    // real ms since the previous tick body ran
    bool    baseline_valid{ false };

    // PLAYER_EQUIPPED poll baseline
    u8        last_addon_state { 0 };
    xr_string last_weapon_sec;
    u16       last_outfit_id { u16(-1) };   // by id: swapping two alike still sends
    xr_string last_visual;
    u16       last_helmet_id { u16(-1) };
    xr_string last_detector_sec;  // "" = no detector showing
    u8        last_slot { 0xFF };  // 0xFF = uninitialized
    bool      equipped_baseline_valid { false };
    // The equip poll is suppressed during a restore, so without this one-shot the
    // baseline seeds the dressed state and the equip never ships.
    bool      equipped_force_send { false };
    u32       equipped_next_poll_ms { 0 };
    // Waits for the host's first PLAYER_STATE: by then the host has registered
    // this peer's avatar and can apply the full state.
    bool      sent_initial_full_to_host { false };

    // false init: PLAYER_DIED fires only once a tick has announced this life.
    bool      last_alive { false };

    bool inv_force_send{ true };  // initial join: fires the first snapshot

    s8        last_fire_mode_index { -1 };  // -1 = uninitialized

    bool      last_torch_on { false };
    xr_string last_torch_sec;

    xr_string last_quick_slots[4];
    bool      quick_slots_baseline_valid { false };

    // Counts only input idleness, not position drift: an inbound push must not
    // re-arm the AFK window.
    u32 afk_ms { 0 };

    struct PushTargetState
    {
        u32 contact_ms { 0 };
        u32 cooldown_ms { 0 };
    };
    std::unordered_map<u64, PushTargetState> push_targets;  // keyed by target peer netid

    // ApplyAcceleration normalises a single AddControlVel down to ~1 cm/frame, so
    // a received push is re-applied every tick for push_residual_ms.
    Fvector push_residual_dir { 0, 0, 0 };
    u32     push_residual_ms { 0 };
};

class CActor;
u8 derive_player_flags(CActor* actor);

// Every channel that ships the actor's weapon must resolve it here: raw
// ActiveItem() diverges (mid-switch, holstered sling, PDA).
bool xrr_resolve_avatar_weapon_view(CActor* actor, xr_string& weapon_sec, u8& slot);

void xrr_player_sync_tick(XrrNetManager* mgr);

void xrr_player_sync_on_local_death(XrrNetManager* mgr);

void xrr_player_sync_poll_equipped(XrrNetManager* mgr);

void xrr_player_sync_send_full(XrrNetManager* mgr, u64 to_netid);

// Everything but the weapon is read live from the local actor. weapon_item_id
// 0xFFFF = none.
void xrr_player_sync_send_equipped(XrrNetManager* mgr,
                                   pcstr weapon_section, u8 slot,
                                   u16 weapon_item_id = u16(-1));

// Peer side; sends only while inv_force_send is armed.
void xrr_player_inventory_tick(XrrNetManager* mgr);

void xrr_tick_pending_parts_resync();

void xrr_enqueue_parts_resync(u16 item_id);

void xrr_player_inventory_send_now(XrrNetManager* mgr);

void xrr_player_quickslots_poll(XrrNetManager* mgr);

XrrPlayerSyncState& xrr_player_sync_state();

void xrr_player_sync_reset();

// No movement input for XRR_PUSH_AFK_MS: inbound PEER_PUSH is accepted.
bool xrr_player_sync_is_afk();
