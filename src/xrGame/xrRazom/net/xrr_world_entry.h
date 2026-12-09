#pragma once
#include "xrr_net_rpc.h"
#include "xrCore/_stl_extensions.h"

// A peer's progress into a world. Superseded: a boot overtaken by a newer LOAD_LEVEL;
// Resetting: a SESSION_RESET mid-boot; LiveUnjoined: a world no join completed for
// (after a teardown or a refused ChangeLevel); AwaitStart: the world is in, still behind the
// load screen until the host's WORLD_START. The host and solo stay Idle.
enum class XrrEntryPhase : u8
{
    Idle, Booting, Superseded, Resetting, Hold, HoldJoined, HoldBulk, Live, LiveUnjoined, AwaitStart
};

// How the last LOAD_LEVEL boots: a new game from the menu (also the reset value),
// a vanilla ChangeLevel that keeps the peer's own world, or a disconnect and rejoin.
enum class XrrBootShape : u8 { Fresh, ChangeLevel, Rejoin };

// One peer's entry into a world, from asking the engine for it to the join bulk landed.
// Session and boot state; fields that survive reset() say so. end_session calls reset();
// no other seam resets it: the LOAD_LEVEL and SESSION_RESET handlers enter() a phase.
struct XrrWorldEntry
{
    // Pending join

    // Not in XrrPendingJoin: the connect consumes that before WORLD_CREATE lands
    // in the boot hold.
    void  set_join_health(float value) { m_join_health = value; }
    float join_health() const      { return m_join_health; }

    // Keeps the health seed to builds that relocated a join actor.
    void arm_join_relocated()  { m_join_relocated = true; }
    bool take_join_relocated() { const bool value = m_join_relocated; m_join_relocated = false; return value; }

    // Latched: the pending join is cleared before the kill seam, and the actor
    // spawns alive and is killed once the world is live.
    void set_join_died(bool value) { m_join_died = value; }
    bool join_died() const     { return m_join_died; }

    pcstr pending_faction() const        { return m_pending_faction.c_str(); }
    void  set_pending_faction(pcstr faction)   { m_pending_faction = faction ? faction : ""; }
    void  clear_pending_faction()        { m_pending_faction.clear(); }

    // Host's new-game modes from WORLD_CREATE, applied at the world step.
    void set_pending_world_modes(u8 modes) noexcept { m_pending_world_modes = modes; }
    void clear_pending_world_modes() noexcept   { m_pending_world_modes = -1; }
    bool take_pending_world_modes(u8& modes) noexcept
         {
             if (m_pending_world_modes < 0) return false;
             modes = u8(m_pending_world_modes);
             m_pending_world_modes = -1;
             return true;
         }

    // Host's economy tier from SHOW_START; 1 = easiest.
    u8   host_eco_tier() const   { return m_host_eco_tier; }
    void set_host_eco_tier(u8 tier) { m_host_eco_tier = tier ? tier : u8(1); }

    // Applied at the world step, before scripts stamp a game-time baseline;
    // Phase B's TIME_SYNC is too late. recv_ms is Device.TimerAsync().
    void set_pending_clock(u64 game_time_ms, float tf, u32 recv_ms) noexcept
         { m_pending_clock_ms = game_time_ms; m_pending_clock_tf = tf; m_pending_clock_recv_ms = recv_ms; }
    bool take_pending_clock(u64& game_time_ms, float& tf, u32& recv_ms) noexcept
         {
             if (!m_pending_clock_ms) return false;
             game_time_ms = m_pending_clock_ms; tf = m_pending_clock_tf; recv_ms = m_pending_clock_recv_ms;
             m_pending_clock_ms = 0;
             return true;
         }
    // The build reads it before the world step takes it.
    bool peek_pending_clock(u64& game_time_ms, float& tf, u32& recv_ms) const noexcept
         {
             if (!m_pending_clock_ms) return false;
             game_time_ms = m_pending_clock_ms; tf = m_pending_clock_tf; recv_ms = m_pending_clock_recv_ms;
             return true;
         }

    // The three boot shapes

    // Peer: a same-level reload needs a disconnect and a fresh start.
    void set_pending_auto_rejoin(bool value) { m_pending_auto_rejoin = value; }
    bool consume_pending_auto_rejoin()
         {
             bool value = m_pending_auto_rejoin;
             m_pending_auto_rejoin = false;
             // The menu calls StartGame the moment this returns true.
             if (value)
             {
                 if (!booting())
                     enter(m_phase == XrrEntryPhase::LiveUnjoined ? XrrEntryPhase::Resetting
                                                                  : XrrEntryPhase::Booting, "menu rejoin");
                 arm_coop_boot_latch();
             }
             return value;
         }

    // Peer: holds the world step until WORLD_CREATE and the actor-state group
    // land, or the actor spawns with no gear or m_data. One real-time ceiling
    // for the pair: dwTimeGlobal is frozen inside the pump.
    void arm_await_bundle();
    void clear_await_bundle() noexcept { m_await_bundle = false; settle_await(); }
    void clear_await_group()  noexcept { m_await_group  = false; settle_await(); }
    bool awaiting_bundle() const noexcept { return m_await_bundle || m_await_group; }
    bool awaiting_world_create() const noexcept { return m_await_bundle; }
    bool await_bundle_expired() const;
    // Non-consuming, so a LOAD_LEVEL at the menu with an auto-rejoin queued
    // does not start a second server.
    bool auto_rejoin_pending() const { return m_pending_auto_rejoin; }

    void set_boot_shape(XrrBootShape shape) noexcept { m_boot_shape = shape; }
    // A ChangeLevel reloads the peer's own save, refused or not, so its actor pstor
    // is newer than the RESTORE minted beside LOAD_LEVEL.
    bool keeps_own_world() const noexcept { return m_boot_shape == XrrBootShape::ChangeLevel; }

    // The only writer of the phase; an edge to the phase it is in is silent.
    void enter(XrrEntryPhase next, pcstr why);

    // A boot from LOAD_LEVEL (any of the three shapes) until its first update.
    bool booting() const noexcept
         { return m_phase == XrrEntryPhase::Booting || m_phase == XrrEntryPhase::Resetting; }

    // Survives reset() once booted: a session dying mid-boot is what it catches.
    void arm_coop_boot_latch() noexcept { m_coop_boot_latch = true; }
    bool consume_coop_boot_latch()
         { const bool value = m_coop_boot_latch; m_coop_boot_latch = false; return value; }

    // Re-armed only on a fresh net_Spawn, not reset(): a mid-game disconnect
    // must not re-host and block its own reconnect.
    bool host_auto_attempted() const { return m_host_auto_attempted; }
    void mark_host_auto_attempted()  { m_host_auto_attempted = true; }
    void rearm_host_auto()           { m_host_auto_attempted = false; }

    void arm_show_connecting()  { m_pending_show_connecting = true; }
    bool consume_show_connecting()
         { const bool value = m_pending_show_connecting; m_pending_show_connecting = false; return value; }

    // LOAD_LEVEL held across a world build, replayed once the world is live.
    // Cleared in reset(), not by a level teardown, which runs inside the boot it
    // outlives. seq lets the replay drop the backlog that preceded it.
    void defer_load_level(HSteamNetConnection conn, const xr_vector<u8>& raw, u32 seq)
         { m_deferred_load_level.push_back(XrrRawMessage{ conn, raw, 0, seq }); }
    bool has_deferred_load_level() const { return !m_deferred_load_level.empty(); }
    // Takes the whole queue, so a failure part-way leaves none half-drained.
    void take_deferred_load_level(xr_vector<XrrRawMessage>& out)
         { out.swap(m_deferred_load_level); }

    // Actor-state group held until the world's first scheduler pass replays it, ahead
    // of every actor_on_first_update reader. Lifetime as above; dropped by every
    // dispatched LOAD_LEVEL, whose snapshot covers it.
    void hold_actor_state(HSteamNetConnection conn, const xr_vector<u8>& raw)
         { m_held_actor_state.push_back(XrrRawMessage{ conn, raw }); }
    void take_held_actor_state(xr_vector<XrrRawMessage>& out)
         { out.swap(m_held_actor_state); }
    void drop_held_actor_state(pcstr reason);

    // Set once this world's progress restore has landed; until then the restore's absolute
    // values would overwrite a credit, so the credit messages are parked. The list outlives
    // a LOAD_LEVEL: a redirect can deliver a second one before the restore.
    bool progress_restored() const noexcept { return m_progress_restored; }
    void set_progress_restored(bool value, pcstr why);
    void park_credit(HSteamNetConnection conn, const xr_vector<u8>& raw)
         { m_parked_credits.push_back(XrrRawMessage{ conn, raw }); }
    u32  parked_credits() const noexcept { return (u32)m_parked_credits.size(); }
    void take_parked_credits(xr_vector<XrrRawMessage>& out)
         { out.swap(m_parked_credits); }
    void drop_parked_credits(pcstr reason);

    // The load-screen hold

    bool behind_load_screen() const noexcept
         {
             return m_phase == XrrEntryPhase::Booting || m_phase == XrrEntryPhase::Superseded
                 || m_phase == XrrEntryPhase::Hold || m_phase == XrrEntryPhase::HoldJoined
                 || m_phase == XrrEntryPhase::HoldBulk || m_phase == XrrEntryPhase::AwaitStart;
         }

    // Read it through XrrNetManager::is_join_complete(), true for solo/host.
    bool joined() const noexcept
         {
             return m_phase == XrrEntryPhase::HoldJoined || m_phase == XrrEntryPhase::HoldBulk
                 || m_phase == XrrEntryPhase::AwaitStart || m_phase == XrrEntryPhase::Live;
         }

    // Only half the question: XrrNetManager::world_sync_ready() also asks the
    // mirror registry.
    bool bulk_landed() const noexcept
         {
             return m_phase == XrrEntryPhase::HoldBulk || m_phase == XrrEntryPhase::AwaitStart
                 || m_phase == XrrEntryPhase::Live;
         }

    // In: held only for the host's WORLD_START.
    bool awaiting_start() const noexcept { return m_phase == XrrEntryPhase::AwaitStart; }

    // The applied state of the hold shroud, not the request.
    bool shroud_on() const   { return m_shroud_on; }
    void set_shroud_on(bool value) { m_shroud_on = value; }

    void reset();

private:
    float     m_join_health{ 1.f };
    bool      m_join_relocated{ false };
    bool      m_join_died{ false };
    xr_string m_pending_faction;
    u8        m_host_eco_tier{ 1 };
    s16       m_pending_world_modes{ -1 };  // -1 = none stashed
    u64       m_pending_clock_ms{ 0 };      // 0 = none stashed
    float     m_pending_clock_tf{ 1.f };
    u32       m_pending_clock_recv_ms{ 0 };

    bool m_pending_auto_rejoin{ false };
    XrrBootShape m_boot_shape{ XrrBootShape::Fresh };
    void settle_await() noexcept { if (!m_await_bundle && !m_await_group) m_await_bundle_since = 0; }
    u32  m_await_bundle_since{ 0 };   // Device.TimerAsync() at the arm; 0 = not waiting
    bool m_await_bundle{ false };     // cleared by WORLD_CREATE
    bool m_await_group{ false };      // cleared when SNAPSHOT_END is held
    bool m_pending_show_connecting{ false };
    bool m_coop_boot_latch{ false };
    bool m_host_auto_attempted{ false };

    XrrEntryPhase m_phase{ XrrEntryPhase::Idle };
    bool m_shroud_on{ false };

    xr_vector<XrrRawMessage> m_deferred_load_level;
    xr_vector<XrrRawMessage> m_held_actor_state;
    bool m_progress_restored{ false };
    xr_vector<XrrRawMessage> m_parked_credits;
};

XrrWorldEntry& xrr_world_entry();

void xrr_world_entry_end_session();
