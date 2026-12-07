#pragma once

// Wounded / rescue-teammate state. Owner-authoritative: each machine owns its own
// actor's wounded state, rescue grants included; everything remote is presentation.
// Engine seams reach this module only through bridge/xrr_bridge_player.h.

#include "../core/xrr_buf.h"
#include "../net/xrr_net_rpc.h"

class CActor;
class CGameObject;
struct XrrUp;
struct XrrDown;
struct XrrHost;
struct XrrPeer;

// PLAYER_STATE carries the wound episode. Reliable death and subsequent ENTER
// delimit the interval in which the peer cannot be a rescue target.
enum XrrWoundedSub : u8
{
    XRR_WND_ENTER          = 0,  // u64 snetid, u8 cause
    XRR_WND_EXIT           = 1,  // u64 snetid, u8 reason, u64 rescuer_snetid (0 = none), optional str scripted rescuer
    XRR_WND_RESCUE_REQUEST = 2,  // u64 rescuer_snetid, u64 target_snetid, str medkit_section, u64 episode
    XRR_WND_RESCUE_RESULT  = 3,  // u64 target_snetid, u64 rescuer_snetid, u8 granted, str medkit_section
    XRR_WND_SCRIPT_RESCUE  = 4,  // host -> owner only: u64 episode, str rescuer_name
};

// ENTER cause (log only) / EXIT reason (news + log) bytes.
enum XrrWoundedCause  : u8 { XRR_WCAUSE_THRESHOLD = 0, XRR_WCAUSE_LETHAL_CLAMP = 1 };
enum XrrWoundedReason : u8 { XRR_WREASON_RESCUED = 0, XRR_WREASON_SELF = 1,
                             XRR_WREASON_DIED = 2, XRR_WREASON_GATE = 3 };

bool xrr_wounded_local();
u64 xrr_wounded_episode(u64 netid); // 0 selects the local actor
u32 xrr_wounded_rescue_hold_ms();
bool xrr_wounded_script_rescue(u64 target, u64 episode, pcstr name);

// Any player, self included.
bool xrr_wounded_is_netid(u64 netid);

// Session rules xrr_rescue / xrr_rescue_medkit: the host's value on a connected
// peer, the local setting otherwise.
bool xrr_wounded_rule_rescue();
bool xrr_wounded_rule_medkit();

// Local-actor death: clears wounded state, leaving camera and weapons to the death flow.
void xrr_wounded_notify_death(CGameObject* victim);

// Exits a local wounded state at current HP: no heal, no death.
void xrr_wounded_end_session();

// The wounded hint and the hold-to-rescue prompt, in the UI render phase.
void xrr_render_wounded();

// The local actor was (re)created: its wounded state is forgotten, not undone.
void xrr_wounded_on_local_actor_spawn();

void xrr_wounded_on_peer_left(u64 netid);

// Observe a remote PLAYER_STATE sample. A confirmed death takes precedence.
void xrr_wounded_observe(u64 netid, u64 episode);

void xrr_wounded_host_frame(XrrHost& host);
void xrr_wounded_peer_frame(XrrPeer& peer);

void xrr_wounded_handle_msg(XrrUp& up);
void xrr_wounded_handle_msg(XrrDown& down);

// Rescue prompt state for the HUD: valid_target = crosshair on a wounded teammate in
// range; progress = 0..1 hold completion.
struct XrrRescueHud
{
    bool  valid_target = false;
    bool  has_medkit   = false;
    float progress     = 0.f;
};
XrrRescueHud xrr_wounded_rescue_hud();

// kUSE intercept: true when the press started a rescue hold and must be swallowed.
// key_up is always safe to call.
bool xrr_wounded_rescue_key_down();
void xrr_wounded_rescue_key_up();

// "xrr_wounded_debug <on|off|enter|exit>"
void xrr_wounded_debug_cmd(const char* args);
