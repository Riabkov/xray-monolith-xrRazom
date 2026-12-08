#include "stdafx.h"
#include "xrr_voice_radio.h"
#include "xrr_voice.h"

#include <cmath>

namespace {

// Every level is on the 0..1 full scale, applied before the band-pass and the clip, and each
// pair gives the value with no interference and at full interference.
constexpr float LOW_CUT_HZ              = 400.f;
constexpr float LOW_CUT_HZ_FULL         = 800.f;
constexpr float HIGH_CUT_HZ             = 2600.f;
constexpr float HIGH_CUT_HZ_FULL        = 1700.f;
// Above Butterworth's 0.707: a slight peak at both edges.
constexpr float FILTER_Q                = 0.9f;
// Small-signal gain DRIVE × MAKEUP_GAIN; peaks flatten towards MAKEUP_GAIN of full scale, so
// the output never reaches the 16-bit limit.
constexpr float DRIVE                   = 6.f;
constexpr float MAKEUP_GAIN             = 0.55f;
// The player's radio noise scales HISS_LEVEL and the squelch; what interference adds above
// HISS_LEVEL stays at full strength.
constexpr float HISS_LEVEL              = 0.05f;
constexpr float HISS_LEVEL_FULL         = 0.35f;
// Keeps the filter state off denormals when nothing else is added; below one output LSB.
constexpr float DENORMAL_DITHER         = 1e-6f;
// The speech's own level falls by this fraction at full interference.
constexpr float SPEECH_FADE_FULL        = 0.5f;
// Single-sample clicks; none without interference.
constexpr float CRACKLE_PER_SECOND_FULL = 30.f;
constexpr float CRACKLE_LEVEL           = 0.6f;
// A dropout attenuates the speech, not the hiss, to DROPOUT_DEPTH, ramped over a few ms.
// Above DROPOUT_FROM_LEVEL a frame starts one with a chance rising to DROPOUT_CHANCE_FULL,
// lasting up to a length that rises from DROPOUT_SHORTEST_MS to DROPOUT_LONGEST_MS.
constexpr float DROPOUT_FROM_LEVEL      = 0.2f;
constexpr float DROPOUT_CHANCE_FULL     = 0.12f;
constexpr float DROPOUT_SHORTEST_MS     = 40.f;
constexpr float DROPOUT_LONGEST_MS      = 300.f;
constexpr float DROPOUT_DEPTH           = 0.08f;
constexpr float DROPOUT_RAMP            = 0.007f;   // per sample: about 3 ms
// Per frame: a time constant of about 200 ms, so a change settles within a second.
constexpr float INTERFERENCE_SMOOTHING  = 0.1f;
constexpr float SQUELCH_LEVEL           = 0.4f;
constexpr u32   SQUELCH_OPEN_MS         = 40;
constexpr u32   SQUELCH_CLOSE_MS        = 130;

constexpr u32   SQUELCH_OPEN_SAMPLES    = XRR_VOICE_SAMPLE_RATE * SQUELCH_OPEN_MS / 1000;
constexpr u32   SQUELCH_CLOSE_SAMPLES   = XRR_VOICE_SAMPLE_RATE * SQUELCH_CLOSE_MS / 1000;

struct BiquadCoefficients
{
    float b0, b1, b2, a1, a2;
};

// The RBJ cookbook's second-order high- or low-pass, normalised by a0.
BiquadCoefficients biquad(float cutoff_hz, bool high_pass)
{
    const float omega  = 2.f * PI * cutoff_hz / float(XRR_VOICE_SAMPLE_RATE);
    const float cosine = std::cos(omega);
    const float alpha  = std::sin(omega) / (2.f * FILTER_Q);
    const float norm   = 1.f / (1.f + alpha);
    const float edge   = (high_pass ? 1.f + cosine : 1.f - cosine) * 0.5f * norm;
    return { edge, (high_pass ? -2.f : 2.f) * edge, edge, -2.f * cosine * norm, (1.f - alpha) * norm };
}

float filter(XrrVoiceBiquadState& state, const BiquadCoefficients& coeff, float sample)
{
    const float out = coeff.b0 * sample + coeff.b1 * state.in1 + coeff.b2 * state.in2
                    - coeff.a1 * state.out1 - coeff.a2 * state.out2;
    state.in2  = state.in1;
    state.in1  = sample;
    state.out2 = state.out1;
    state.out1 = out;
    return out;
}

// xorshift32, uniform in [-1, 1).
float noise(u32& seed)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return float(s32(seed)) * (1.f / 2147483648.f);
}

// The same generator, uniform in [0, 1).
float chance(u32& seed)
{
    noise(seed);
    return float(seed >> 8) * (1.f / 16777216.f);
}

// A Padé approximation of tanh; it reaches ±1 at ±3 and stays there.
float soft_clip(float value)
{
    if (value >= 3.f) return 1.f;
    if (value <= -3.f) return -1.f;
    const float square = value * value;
    return value * (27.f + square) / (27.f + 9.f * square);
}

float by_interference(float clean, float full, float level)
{
    return clean + (full - clean) * level;
}

void maybe_start_dropout(XrrVoiceRadio& radio, float level)
{
    if (radio.dropout_left || level <= DROPOUT_FROM_LEVEL) return;
    const float strength = (level - DROPOUT_FROM_LEVEL) / (1.f - DROPOUT_FROM_LEVEL);
    if (chance(radio.noise_seed) >= DROPOUT_CHANCE_FULL * strength) return;
    const float length_ms = DROPOUT_SHORTEST_MS +
                            (DROPOUT_LONGEST_MS - DROPOUT_SHORTEST_MS) * strength * chance(radio.noise_seed);
    radio.dropout_left = u32(length_ms * float(XRR_VOICE_SAMPLE_RATE) / 1000.f);
}

} // namespace

void xrr_voice_radio_begin(XrrVoiceRadio& radio, u32 squelch_delay)
{
    radio.high_pass      = {};
    radio.low_pass       = {};
    radio.squelch_delay  = squelch_delay;
    radio.squelch_left   = SQUELCH_OPEN_SAMPLES;
    radio.squelch_length = SQUELCH_OPEN_SAMPLES;
    radio.primed         = false;
    radio.dropout_left   = 0;
    radio.speech_gain    = 1.f;
}

void xrr_voice_radio_arm_close(XrrVoiceRadio& radio)
{
    radio.squelch_delay  = 0;
    radio.squelch_left   = SQUELCH_CLOSE_SAMPLES;
    radio.squelch_length = SQUELCH_CLOSE_SAMPLES;
}

bool xrr_voice_radio_squelching(const XrrVoiceRadio& radio) { return radio.squelch_left != 0; }

void xrr_voice_radio_process(XrrVoiceRadio& radio, const s16* input, s16* output, float interference,
                             float noise_scale)
{
    clamp(interference, 0.f, 1.f);
    clamp(noise_scale, 0.f, 1.f);
    radio.interference = radio.primed ? radio.interference + (interference - radio.interference) * INTERFERENCE_SMOOTHING
                                      : interference;
    radio.primed = true;
    const float level = radio.interference;

    const BiquadCoefficients high_pass = biquad(by_interference(LOW_CUT_HZ, LOW_CUT_HZ_FULL, level), true);
    const BiquadCoefficients low_pass  = biquad(by_interference(HIGH_CUT_HZ, HIGH_CUT_HZ_FULL, level), false);
    const float hiss           = _max(HISS_LEVEL * noise_scale + (HISS_LEVEL_FULL - HISS_LEVEL) * level,
                                      DENORMAL_DITHER);
    const float squelch_level  = SQUELCH_LEVEL * noise_scale;
    const float speech_level   = 1.f - SPEECH_FADE_FULL * level;
    const float crackle_chance = CRACKLE_PER_SECOND_FULL * level / float(XRR_VOICE_SAMPLE_RATE);
    maybe_start_dropout(radio, level);

    constexpr float FROM_S16 = 1.f / 32768.f;
    for (u32 i = 0; i < XRR_VOICE_FRAME_SAMPLES; ++i)
    {
        const float dropout_target = radio.dropout_left ? DROPOUT_DEPTH : 1.f;
        if (radio.dropout_left)
            --radio.dropout_left;
        radio.speech_gain += (dropout_target - radio.speech_gain) * DROPOUT_RAMP;

        float sample = (input ? float(input[i]) * FROM_S16 * speech_level * radio.speech_gain : 0.f)
                     + hiss * noise(radio.noise_seed);
        if (crackle_chance > 0.f && chance(radio.noise_seed) < crackle_chance)
            sample += CRACKLE_LEVEL * noise(radio.noise_seed);
        if (radio.squelch_delay)
            --radio.squelch_delay;
        else if (radio.squelch_left)
        {
            sample += squelch_level * noise(radio.noise_seed) * (float(radio.squelch_left) / float(radio.squelch_length));
            --radio.squelch_left;
        }
        sample = filter(radio.low_pass, low_pass, filter(radio.high_pass, high_pass, sample));
        output[i] = s16(MAKEUP_GAIN * soft_clip(DRIVE * sample) * 32767.f);
    }
}
