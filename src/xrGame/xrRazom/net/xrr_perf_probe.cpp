#include "stdafx.h"
#include "pch_script.h"
#include "xrr_perf_probe.h"
#include "../core/xrr_engine_bridge.h"
#include "../../../xrEngine/device.h"
#include "../../../xrEngine/defines.h"

int g_xrr_perf_probe      = 0;
// Absolute stutter threshold in ms; 0 = relative-only.
int g_xrr_perf_stutter_ms = 33;

namespace
{
constexpr u32   HIST_N         = 512;    // 1 ms buckets; LOAD_FRAME_MS < HIST_N so no clamping
constexpr u32   LOAD_FRAME_MS  = 500;    // level load / streaming stall, kept out of the window stats
constexpr float FRESH_MARGIN   = 5.f;    // ms over dt past which a timer's .result is a stale decay tail
constexpr u32   JUMP_MS        = 15;     // frame-to-frame rise that counts as a hitch
constexpr u32   STUTTER_GAP_MS = 250;    // min wall-clock between [xrr-stutter] log lines
constexpr u32   WINDOW_MS      = 10000;  // [xrr-frame] report cadence
constexpr u32   BASE_MIN_N     = 30;     // samples before the relative baseline is trusted
constexpr u32   BASE_RECALC_F  = 30;     // frames between baseline-median recomputes
constexpr float REL_MULT       = 2.5f;   // dt > REL_MULT * rolling-median → stutter

// Engine timers expose only a smoothed .result, whose p99 is its max anyway.
struct Acc
{
    double sum = 0.0;
    float  mn  = 0.f;
    float  mx  = 0.f;
    u32    count   = 0;
    void add(float value)
    {
        if (count == 0) { mn = mx = value; }
        else { if (value < mn) mn = value; if (value > mx) mx = value; }
        sum += value;
        ++count;
    }
    float mean() const { return count ? float(sum / count) : 0.f; }
};

struct ProbeState
{
    u32 last_frame          = 0;   // Device.dwFrame at the previous probe tick
    u32 prev_dt             = 0;   // previous frame's dt (for the jump test)
    u32 base_median         = 0;   // cached rolling median (ms); sticky across window resets
    u32 frames_since_recalc = 0;

    u32  hist[HIST_N] = {0};
    u32  win_count    = 0;
    u64  win_sum      = 0;
    u32  win_min      = 0;
    u32  win_max      = 0;
    u32  win_stutters = 0;
    u32  win_start_ms = 0;
    bool win_started  = false;

    u32 rsstat_frames = 0;
    Acc ai_ms, ai_cnt, eng, ucl, shed, rend;

    // zone_start/zone_accum are per-frame QPC state; zone[] is windowed.
    u64 zone_start[XPZ_COUNT] = {0};
    u64 zone_accum[XPZ_COUNT] = {0};
    Acc zone[XPZ_COUNT];
    u32 zone_frames = 0;

    u32 last_stutter_log_ms = 0;

    u32  inb_total    = 0;
    u32  inb_deferred = 0;
    char inb_desc[96] = {0};
};

ProbeState g_probe;

u32 hist_percentile(const u32* hist, u32 total, float pct)
{
    if (total == 0) return 0;
    const u32 target = u32(pct * float(total));
    u32 cum = 0;
    for (u32 bucket = 0; bucket < HIST_N; ++bucket)
    {
        cum += hist[bucket];
        if (cum > target) return bucket;
    }
    return HIST_N - 1;
}

void window_reset(u32 now_ms)
{
    ProbeState& probe = g_probe;
    memset(probe.hist, 0, sizeof(probe.hist));
    probe.win_count = 0;
    probe.win_sum = 0;
    probe.win_min = 0;
    probe.win_max = 0;
    probe.win_stutters = 0;
    probe.win_start_ms = now_ms;
    probe.rsstat_frames = 0;
    probe.ai_ms = probe.ai_cnt = probe.eng = probe.ucl = probe.shed = probe.rend = Acc{};
    for (int zone = 0; zone < XPZ_COUNT; ++zone) probe.zone[zone] = Acc{};
    probe.zone_frames = 0;
}

void emit_window_report()
{
    ProbeState& probe = g_probe;
    const u32   med  = hist_percentile(probe.hist, probe.win_count, 0.50f);
    const u32   p99  = hist_percentile(probe.hist, probe.win_count, 0.99f);
    const float mean = probe.win_count ? float(double(probe.win_sum) / probe.win_count) : 0.f;
    const float low1 = p99 ? (1000.f / float(p99)) : 0.f;

    char zbuf[512];
    xr_sprintf(zbuf, "xrr: disp=%.2f/%.2f drain=%.2f/%.2f poll=%.2f/%.2f crow=%.2f/%.2f "
                     "bcast=%.2f/%.2f psync=%.2f/%.2f squad=%.2f/%.2f",
               probe.zone[XPZ_DISPATCH].mean(),  probe.zone[XPZ_DISPATCH].mx,
               probe.zone[XPZ_DRAINS].mean(),    probe.zone[XPZ_DRAINS].mx,
               probe.zone[XPZ_POLLS].mean(),     probe.zone[XPZ_POLLS].mx,
               probe.zone[XPZ_CROW].mean(),      probe.zone[XPZ_CROW].mx,
               probe.zone[XPZ_BROADCAST].mean(), probe.zone[XPZ_BROADCAST].mx,
               probe.zone[XPZ_PLAYER_SYNC].mean(), probe.zone[XPZ_PLAYER_SYNC].mx,
               probe.zone[XPZ_SQUAD].mean(),     probe.zone[XPZ_SQUAD].mx);

    // CStatTimer.result is a max-hold envelope, so the phase timers report
    // min/max (typical/peak); aiThink's avg is the co-op-vs-solo think cost.
    if (probe.rsstat_frames > 0)
        Msg("[xrr-frame] win=%uf dt: min=%u mean=%.1f median=%u p99=%u max=%u 1%%low=%.0ffps stutters=%u | %s | "
            "rs_stats(%uf): aiThink=%.1f/%.1fms(n~%.0f) engineTOTAL=%.1f/%.1f updateCL=%.1f/%.1f "
            "sheduler=%.1f/%.1f render=%.1f/%.1f",
            probe.win_count, probe.win_min, mean, med, p99, probe.win_max, low1, probe.win_stutters, zbuf,
            probe.rsstat_frames,
            probe.ai_ms.mean(), probe.ai_ms.mx, probe.ai_cnt.mean(),
            probe.eng.mn, probe.eng.mx, probe.ucl.mn, probe.ucl.mx, probe.shed.mn, probe.shed.mx, probe.rend.mn, probe.rend.mx);
    else
        Msg("[xrr-frame] win=%uf dt: min=%u mean=%.1f median=%u p99=%u max=%u 1%%low=%.0ffps stutters=%u | %s | rs_stats off",
            probe.win_count, probe.win_min, mean, med, p99, probe.win_max, low1, probe.win_stutters, zbuf);
}
} // namespace

void xrr_probe_note_inbound(u32 total, const char* top_desc, u32 deferred)
{
    ProbeState& probe = g_probe;
    probe.inb_total    = total;
    probe.inb_deferred = deferred;
    xr_sprintf(probe.inb_desc, "%s", top_desc ? top_desc : "");
}

void xrr_probe_zone_begin(int zone)
{
    if (g_xrr_perf_probe && zone >= 0 && zone < XPZ_COUNT)
        g_probe.zone_start[zone] = CPU::QPC();
}

void xrr_probe_zone_end(int zone)
{
    if (g_xrr_perf_probe && zone >= 0 && zone < XPZ_COUNT)
        g_probe.zone_accum[zone] += CPU::QPC() - g_probe.zone_start[zone];
}

void xrr_probe_frame()
{
    if (!g_xrr_perf_probe) return;

    ProbeState& probe = g_probe;
    const u32 frame = Device.dwFrame;
    if (frame == probe.last_frame) return;

    // Cleared before the suppression returns below, so a load frame's phase
    // work never carries into the window.
    float zone_ms[XPZ_COUNT];
    for (int zone = 0; zone < XPZ_COUNT; ++zone)
    {
        zone_ms[zone] = float(double(probe.zone_accum[zone]) * 1000.0 / double(CPU::qpc_freq));
        probe.zone_accum[zone] = 0;
    }

    const u32  dt       = Device.dwTimeDelta;    // raw ms; fTimeDelta is smoothed and hides spikes
    const u32  gap      = frame - probe.last_frame;
    const bool first    = (probe.last_frame == 0);
    const bool paused   = Device.Paused();
    const bool constfps = psDeviceFlags.test(rsConstantFPS);   // dt forced to 33, not a real frame
    // update() is skipped on paused frames while dwFrame advances, so a gap > 1
    // is a resume whose dt is a fake spike.
    const bool gap_skip = first || (gap > 1);
    const bool load_frame = (dt > LOAD_FRAME_MS);

    probe.last_frame = frame;

    if (paused || constfps)
    {
        probe.prev_dt = dt;
        return;
    }

    if (gap_skip || load_frame)
    {
        if (load_frame && (Device.dwTimeGlobal - probe.last_stutter_log_ms >= STUTTER_GAP_MS))
        {
            probe.last_stutter_log_ms = Device.dwTimeGlobal;
            Msg("[xrr-stutter] dt=%ums LOAD/STALL (window reset) | rpc-in=%u(%s) deferred=%u",
                dt, probe.inb_total, probe.inb_desc, probe.inb_deferred);
        }
        probe.prev_dt = dt;   // so the next frame's jump test can't fire off the gap
        window_reset(Device.dwTimeGlobal);
        probe.win_started = false;
        return;
    }

    if (!probe.win_started) { probe.win_start_ms = Device.dwTimeGlobal; probe.win_started = true; }

    probe.hist[dt < HIST_N ? dt : HIST_N - 1]++;
    if (probe.win_count == 0) { probe.win_min = probe.win_max = dt; }
    else { if (dt < probe.win_min) probe.win_min = dt; if (dt > probe.win_max) probe.win_max = dt; }
    ++probe.win_count;
    probe.win_sum += dt;

    if (++probe.frames_since_recalc >= BASE_RECALC_F && probe.win_count >= BASE_MIN_N)
    {
        probe.base_median = hist_percentile(probe.hist, probe.win_count, 0.50f);
        probe.frames_since_recalc = 0;
    }

    const bool warm    = (probe.base_median > 0);
    const u32  abs_thr = (g_xrr_perf_stutter_ms > 0) ? u32(g_xrr_perf_stutter_ms) : 0;
    const u32  rel_thr = warm ? u32(REL_MULT * float(probe.base_median)) : 0;
    const u32  thr     = abs_thr > rel_thr ? abs_thr : rel_thr;

    const bool spike_abs  = (thr > 0) && (dt > thr);
    const bool spike_jump = warm && (dt > probe.prev_dt) && ((dt - probe.prev_dt) > JUMP_MS);
    const bool spike      = spike_abs || spike_jump;

    if (spike)
    {
        ++probe.win_stutters;
        const u32 now = Device.dwTimeGlobal;
        if (now - probe.last_stutter_log_ms >= STUTTER_GAP_MS)   // rate-limit the log, not the count
        {
            probe.last_stutter_log_ms = now;
            const u32 med  = hist_percentile(probe.hist, probe.win_count, 0.50f);
            const u32 p99  = hist_percentile(probe.hist, probe.win_count, 0.99f);
            const int jump = int(dt) - int(probe.prev_dt);

            // CStatTimer reads 0 unless rs_stats is on.
            if (psDeviceFlags.test(rsStatistic) && Device.Statistic)
            {
                const CStats& st = *Device.Statistic;
                Msg("[xrr-stutter] dt=%ums (median %u, p99 %u) jump=%+d | rpc-in=%u(%s) deferred=%u "
                    "[aiThink=%.1f render=%.1f]",
                    dt, med, p99, jump, probe.inb_total, probe.inb_desc, probe.inb_deferred,
                    st.AI_Think.result, st.RenderTOTAL.result);
            }
            else
            {
                Msg("[xrr-stutter] dt=%ums (median %u, p99 %u) jump=%+d | rpc-in=%u(%s) deferred=%u",
                    dt, med, p99, jump, probe.inb_total, probe.inb_desc, probe.inb_deferred);
            }
        }
    }

    // A fresh .result is <= dt; one above it is the stale max-hold tail of a past
    // spike, skipped per metric. AI_Think.count is only partial at this hook,
    // hence "n~".
    if (psDeviceFlags.test(rsStatistic) && Device.Statistic)
    {
        const CStats& st = *Device.Statistic;
        ++probe.rsstat_frames;
        const float fresh = float(dt) + FRESH_MARGIN;
        if (st.AI_Think.result     <= fresh) { probe.ai_ms.add(st.AI_Think.result);
                                               probe.ai_cnt.add(float(st.AI_Think.count)); }
        if (st.EngineTOTAL.result  <= fresh)   probe.eng.add(st.EngineTOTAL.result);
        if (st.UpdateClient.result <= fresh)   probe.ucl.add(st.UpdateClient.result);
        if (st.Sheduler.result     <= fresh)   probe.shed.add(st.Sheduler.result);
        if (st.RenderTOTAL.result  <= fresh)   probe.rend.add(st.RenderTOTAL.result);
    }
    for (int zone = 0; zone < XPZ_COUNT; ++zone) probe.zone[zone].add(zone_ms[zone]);
    ++probe.zone_frames;

    probe.prev_dt = dt;

    const u32 now = Device.dwTimeGlobal;
    if (now - probe.win_start_ms >= WINDOW_MS && probe.win_count > 0)
    {
        emit_window_report();
        window_reset(now);
    }
}
