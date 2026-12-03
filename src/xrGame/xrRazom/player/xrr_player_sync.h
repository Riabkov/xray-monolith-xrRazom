#pragma once

#include "xrCore/_vector3d.h"
#include "xrCore/_stl_extensions.h"
#include "xrr_phased_gesture.h"
#include <unordered_map>
#include <set>

class XrrNetManager;
class CInventoryItem;
struct XrrHost;
struct XrrPeer;

// PLAYER_EQUIPPED `lights` byte.
enum : u8
{
    XRR_LIGHT_HEAD_TORCH  = 1 << 0,
    XRR_LIGHT_HAND_LIGHT  = 1 << 1,   // slot-8 CFlashlight working: on, charged, not spent
};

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
    u32     mstate      { 0 };     // full actor Moving() bitfield
    u8      last_inhand_slot { 0 };// 0 = NO_ACTIVE_SLOT; the weapon slung on holster
    u32     tick_count  { 0 };
    u16     state_seq   { 0 };     // every PLAYER_STATE sent, the reliable join seed included
    u32     send_accum_ms { 0 };      // keeps a sub-period remainder across ticks
    u32     tick_elapsed_ms { 0 };    // real ms since the previous tick body ran
    bool    baseline_valid{ false };

    // PLAYER_EQUIPPED poll baseline
    u8        last_addon_state { 0 };
    xr_string last_weapon_sec;
    u16       last_outfit_id { u16(-1) };   // by id: swapping two alike still sends
    xr_string last_visual;
    u16       last_helmet_id { u16(-1) };
    u16       last_device_id { u16(-1) };  // the hand device showing; 0xFFFF = none
    u8        last_slot { 0xFF };  // 0xFF = uninitialized
    bool      equipped_baseline_valid { false };
    // The equip poll is suppressed during a restore, so without this one-shot the
    // baseline seeds the dressed state and the equip never ships.
    bool      equipped_force_send { false };
    u32       equipped_next_poll_ms { 0 };
    // Waits for the host's first PLAYER_STATE: by then the host has registered
    // this peer's avatar and can apply the full state. Set once send_full went.
    bool      sent_initial_full_to_host { false };

    // false init: PLAYER_DIED fires only once a tick has announced this life.
    bool      last_alive { false };

    // (sender, message tag) already logged as having no avatar; else every packet before
    // the avatar registers logs. Tags are string literals, compared by address.
    std::set<std::pair<u64, const char*>> no_avatar_logged;

    bool inv_force_send{ true };  // initial join: fires the first snapshot

    s8        last_fire_mode_index { -1 };
    u8        last_gl_mode { 0 };

    u8        last_lights { 0 };
    u16       last_torch_id { u16(-1) };

    // A lit body-worn light only a mod script knows of; 0xFFFF = none.
    u16       worn_light_id { u16(-1) };
    u16       last_worn_light_id { u16(-1) };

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

    // An animated use (FDDA): the section the use gate vetoed, then the one whose
    // gesture already went out at the clip's start and must not repeat on Eat.
    xr_string vetoed_use_sec;
    u32       vetoed_use_ms { 0 };
    xr_string gestured_use_sec;
    u32       gestured_use_ms { 0 };

    // The edges this player sends, played on their own third-person body.
    XrrPhasedGesture local_gesture;
};

class CActor;
u8 derive_player_flags(CActor* actor);

// Every channel that ships the actor's weapon must resolve it here: raw
// ActiveItem() diverges (mid-switch, holstered sling, PDA).
bool xrr_resolve_avatar_weapon_view(CActor* actor, xr_string& weapon_sec, u8& slot);

// The active slot as an avatar can mirror it; NO_ACTIVE_SLOT when the active
// item is one the avatar never holds.
u8 xrr_avatar_hand_slot(CActor* actor);

// PLAYER_STATE send period, ms.
extern int g_xrr_player_sync_ms;

void xrr_player_sync_host_tick(XrrHost& host);
void xrr_player_sync_peer_tick(XrrPeer& peer);

void xrr_player_sync_on_local_death();

void xrr_player_sync_host_poll_equipped(XrrHost& host);
void xrr_player_sync_peer_poll_equipped(XrrPeer& peer);

// True when the reliable state seed and the equipped set both went.
bool xrr_player_sync_send_full(u64 to_netid);

// Sends only while inv_force_send is armed.
void xrr_player_inventory_tick(XrrPeer& peer);

void xrr_parts_resync_host_tick(XrrHost& host);
void xrr_parts_resync_peer_tick(XrrPeer& peer);

void xrr_enqueue_parts_resync(u16 item_id);

// Host: sends the id's queued se data now, while the host still voices the item.
void xrr_flush_parts_resync(u16 item_id);

void xrr_player_inventory_send_now(XrrPeer& peer);

void xrr_player_quickslots_poll(XrrPeer& peer);

// The use gate (_G.CInventory__eat) refused `section`; a use-animation mod may
// consume it later, once its first-person clip is under way.
void xrr_player_note_vetoed_use(pcstr section);

// Lua states it every poll; the equip poll ships it when it changes.
void xrr_player_set_worn_light(u16 item_id);

// Local actor only; the use-animation prop marks the clip's start.
void xrr_use_gesture_on_item_take(CInventoryItem* item);

// Applies a phased-gesture edge to the local actor; flags as on PEER_ANIM.
void xrr_player_local_gesture_edge(pcstr base, u8 flags);

XrrPlayerSyncState& xrr_player_sync_state();

void xrr_player_sync_reset();

// No movement input for XRR_PUSH_AFK_MS: inbound PEER_PUSH is accepted.
bool xrr_player_sync_is_afk();
