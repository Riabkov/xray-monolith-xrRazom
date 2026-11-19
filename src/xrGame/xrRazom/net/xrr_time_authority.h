#pragma once

// The clock authority's xrRazom-side calls; the engine's change_game_time
// chokepoint hooks are in the bridge.

// Lets the peer's authorized TIME_SYNC apply through the chokepoint. Nests.
class XrrTimeSyncApplyGuard
{
public:
    XrrTimeSyncApplyGuard();
    ~XrrTimeSyncApplyGuard();
private:
    bool m_prev;
};

// While armed, a peer's next blocked jump is forwarded to the host instead of
// dropped. Always disarm after the call.
void xrr_time_advance_arm(u8 reason);
void xrr_time_advance_disarm();

// change_game_time without its floor to whole minutes, which cannot close a
// sub-minute gap.
void xrr_apply_clock_delta_ms(u64 delta_ms);

// Bypasses the peer-local chokepoint like the delta apply.
void xrr_apply_time_factor(float tf);

// The alife clock as of this instant: game_time() samples dwTimeGlobal once per
// frame and reads stale inside a long frame. Zero with no alife.
u64 xrr_game_time_now_ms();

// True when applied; the caller then fires the Lua OnTimeAdvanced latches.
bool xrr_time_advance_host_apply(u32 sender_conn, u16 minutes, u8 reason);
