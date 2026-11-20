#pragma once
#include "xrCore/xrCore.h"

// Peer: maps local Device.dwTimeGlobal onto the host's, from the host stamps on
// unreliable streams, so snapshot playback is spaced by when the host sampled
// rather than by when packets happened to arrive.
class XrrHostClock
{
public:
    void observe(u32 host_ms);
    bool valid() const { return m_valid; }
    // The host's clock at local_ms, less the minimum recent transit time.
    u32  host_now(u32 local_ms) const { return local_ms - static_cast<u32>(m_offset); }
    void reset();

private:
    s32  m_offset{ 0 };       // local minus host, at the least-delayed recent packet
    s32  m_cur_min{ 0 };
    s32  m_prev_min{ 0 };
    u32  m_window_ms{ 0 };
    bool m_valid{ false };
};

XrrHostClock& xrr_host_clock();

inline s32 xrr_ms_diff(u32 a, u32 b) { return static_cast<s32>(a - b); }

struct XrrBracket
{
    u8    from{ 0 };
    u8    to{ 0 };
    float fraction{ 0.f };
    bool  hold() const { return from == to; }
};

// stamp(i) is snapshot i's host ms, strictly ascending over [0, n), n >= 1.
// Outside the buffered span it holds the nearer end: no extrapolation.
template <class StampFn>
XrrBracket xrr_bracket_playback(u32 render_ms, u8 n, StampFn stamp)
{
    XrrBracket r;
    if (xrr_ms_diff(render_ms, stamp(n - 1)) >= 0)
    {
        r.from = r.to = static_cast<u8>(n - 1);
        return r;
    }
    if (xrr_ms_diff(render_ms, stamp(0)) <= 0) return r;

    while (xrr_ms_diff(render_ms, stamp(r.from + 1)) >= 0) ++r.from;
    r.to = static_cast<u8>(r.from + 1);
    r.fraction = float(xrr_ms_diff(render_ms, stamp(r.from))) / float(xrr_ms_diff(stamp(r.to), stamp(r.from)));
    return r;
}
