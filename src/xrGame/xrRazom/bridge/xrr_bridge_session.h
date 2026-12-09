#pragma once

// Session: the frame tick and script registration, level change and join, the boot
// hold, save / load, time authority, weather FX and the load-time script rewrite.

#include <string>

class CSE_ALifeObject;
struct lua_State;

// Call at the end of CLevel::remove_objects, after every CObject is destroyed:
// the mirror predicates must keep gating UpdateCL until then.
void xrr_on_level_objects_removed();

// From CCC_RegisterCommands, ahead of the user.ltx replay.
void xrr_register_console_commands();

// Display only; never gates compatibility.
pcstr xrr_mod_version();

// From CLevel::OnFrame, paused frames included.
void xrr_tick();

// From CMainMenu::OnFrame while the menu is active. It runs behind CLevel::OnFrame in
// seqFrame, so it pumps only a frame whose level is absent or unframed (the solo ESC menu).
void xrr_menu_tick();

// Local player actor only.
void xrr_on_local_actor_net_spawned();

// Around each scheduler pass that runs the real-time queue, on its thread: the main thread
// in CGamePersistent::OnFrame, GameThread under mt_schedulerRT. Not session-gated: the
// local actor's world goes live behind the first pass after its net_Spawn, solo too.
void xrr_on_world_pass_begin();
void xrr_on_world_pass_end();

void xrr_script_register(lua_State* L);

// Host in a session: true = abort the transition, a peer is still loading. Ahead of the
// on_before_change_level hook, which would already have moved and broadcast fixtures.
bool xrr_level_change_refused();

// Call before the vanilla transition; true = the caller must abort it (the host
// answers with LOAD_LEVEL).
bool xrr_intercept_level_change(u16 gvid, u32 lvid,
                                const Fvector& pos, const Fvector& angles);

// Brackets the Lua on_before_change_level hook, whose fixture teleports a peer must not
// turn into requests that move the host's copies.
void xrr_set_level_change_hook_active(bool active);

// The car a level change carries, just stamped at the destination from stood_at. In a
// session its saved bones move with it, so it spawns there with its parts' state.
void xrr_on_level_change_holder(CSE_ALifeObject* holder, const Fvector& stood_at);

// Call from CLevel::xrr_net_start_world, before SLS_Default: seeds the join health,
// then applies what WORLD_CREATE stashed — clock, world modes, m_data, and the gear
// as offline children so add_online brings it up with the actor.
void xrr_apply_join_world();

// Releases any device pause, timer and sound, while a level exists.
void xrr_net_unpause_for_multiplayer();

// True while the host's world-start gate holds the world paused; CanBePaused lets that pause
// through with peers connected.
bool xrr_start_gate_holds_pause();

// From both places the load screen is dismissed (the prompt's key press, or no prompt):
// on the host, the gate's start — unpause and WORLD_START to every live peer.
void xrr_on_load_screen_dismissed();

// A peer's load screen drops without the "Press Any Key" prompt: the host started its world,
// unless the host's WORLD_START asked for the peer's own prompt (a world already running).
bool xrr_peer_skips_load_prompt();

// Poll every frame from game_loaded; while true, do not show the "Press Any Key"
// prompt and keep the world simulating behind the load screen.
bool xrr_should_hold_load();

// WAIT = re-run next frame with the load screen up; ABORT = fail the load like
// a refused connection.
enum XrrBootHold : u8 { XRR_BOOT_PROCEED, XRR_BOOT_WAIT, XRR_BOOT_ABORT };
XrrBootHold xrr_boot_hold();

// Before net_start1: a peer booting for a host world waits here for WORLD_CREATE's
// head and the world cut the build needs. Dispatches only the cut, into pure C++.
// PROCEED at once on the host, solo, and with no bundle expected; a peer session
// with no LOAD_LEVEL boot in progress is ended first.
XrrBootHold xrr_await_world_cut();

// Call before M_LOAD_GAME / M_RELOAD_GAME processing begins. True = refuse this
// save load; otherwise a non-empty save_name is noted as the host's load.
bool xrr_host_save_load_refused(const char* save_name);

void xrr_broadcast_game_saved(const char* save_name);

// Call after the save file is written.
void xrr_on_alife_save(const char* save_name);

// Call once the rebuilt id generator holds every entity the world starts with
// (saved ids restored / all.spawn statics minted) and before any on_register().
void xrr_on_alife_ids_restored(const char* save_name, bool loaded_from_save);

// Call after the world exists, on both the save-load and new_game branches.
void xrr_on_alife_load(const char* game_name, bool loaded_from_save);

void xrr_send_peer_load_last_save_request();

// Call from the `save` command, after the on_before_save_input chain allowed it.
void xrr_send_peer_quicksave_request();

// While armed, CMainMenu::Activate(true) is a no-op on the host: a menu page
// created mid-VM-reset dangles. Cleared in game_loaded.
void xrr_arm_host_menu_block();
void xrr_clear_host_menu_block();
bool xrr_host_menu_blocked();

// Time authority
// change_game_time is the chokepoint every Lua clock jump goes through: the host
// owns the clock, peer jumps no-op.

// Call before the vanilla apply; true = block.
bool xrr_time_advance_blocked(u32 days, u32 hours, u32 mins);

// Call after the vanilla apply.
void xrr_on_engine_time_advanced();

// Call before the vanilla apply; true = block.
bool xrr_time_factor_blocked(float tf);

// Call after the vanilla apply; prev = the factor before it.
void xrr_on_engine_time_factor_changed(float prev);

// Engine slow-mo is refused during a session; restoring 1.0 always passes.
bool xrr_device_time_factor_blocked(float requested);

// Call after a script-started weather FX took; host-only scripts start them.
void xrr_on_weather_fx_started(pcstr name);

// Load-time source rewrites from $game_config$\xrr_rewrites\*.ltx; no-ops
// without that folder.
// True with the rewritten source in `out`.
bool xrr_rewrite_script_source(const char* ns_name, const char* src, size_t len, std::string& out);
// Call after the package library opens.
void xrr_install_lua_rewrite_searcher(lua_State* L);
