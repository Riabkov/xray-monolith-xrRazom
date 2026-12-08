#include "stdafx.h"
#include "xrr_voice_radio.h"
#include "xrr_voice.h"

#include <cmath>

namespace {

constexpr float LOW_CUT_HZ    = 300.f;
constexpr float HIGH_CUT_HZ   = 3000.f;
constexpr float BUTTERWORTH_Q = 0.7071f;
// Small-signal gain DRIVE × MAKEUP_GAIN; peaks flatten towards MAKEUP_GAIN of full scale.
constexpr float DRIVE         = 4.f;
constexpr float MAKEUP_GAIN   = 0.6f;
// Full scale = 1, before the band-pass and the drive. The floor also keeps the filter
// state off denormals through silence.
constexpr float NOISE_FLOOR   = 0.004f;
constexpr float SQUELCH_LEVEL = 0.35f;
constexpr u32   SQUELCH_SAMPLES = XRR_VOICE_FRAME_SAMPLES;

struct BiquadCoefficients
{
    float b0, b1, b2, a1, a2;
};

// The RBJ cookbook's second-order high- or low-pass, normalised by a0.
BiquadCoefficients butterworth(float cutoff_hz, bool high_pass)
{
    const float omega  = 2.f * PI * cutoff_hz / float(XRR_VOICE_SAMPLE_RATE);
    const float cosine = std::cos(omega);
    const float alpha  = std::sin(omega) / (2.f * BUTTERWORTH_Q);
    const float norm   = 1.f / (1.f + alpha);
    const float edge   = (high_pass ? 1.f + cosine : 1.f - cosine) * 0.5f * norm;
    return { edge, (high_pass ? -2.f : 2.f) * edge, edge, -2.f * cosine * norm, (1.f - alpha) * norm };
}

const BiquadCoefficients HIGH_PASS = butterworth(LOW_CUT_HZ, true);
const BiquadCoefficients LOW_PASS  = butterworth(HIGH_CUT_HZ, false);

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

// A Padé approximation of tanh; it reaches ±1 at ±3 and stays there.
float soft_clip(float value)
{
    if (value >= 3.f) return 1.f;
    if (value <= -3.f) return -1.f;
    const float square = value * value;
    return value * (27.f + square) / (27.f + 9.f * square);
}

} // namespace

void xrr_voice_radio_begin(XrrVoiceRadio& radio, u32 squelch_delay)
{
    radio.high_pass     = {};
    radio.low_pass      = {};
    radio.squelch_delay = squelch_delay;
    radio.squelch_left  = SQUELCH_SAMPLES;
}

void xrr_voice_radio_arm_squelch(XrrVoiceRadio& radio)
{
    radio.squelch_delay = 0;
    radio.squelch_left  = SQUELCH_SAMPLES;
}

void xrr_voice_radio_process(XrrVoiceRadio& radio, const s16* input, s16* output)
{
    constexpr float FROM_S16 = 1.f / 32768.f;
    for (u32 i = 0; i < XRR_VOICE_FRAME_SAMPLES; ++i)
    {
        float sample = (input ? float(input[i]) * FROM_S16 : 0.f) + NOISE_FLOOR * noise(radio.noise_seed);
        if (radio.squelch_delay)
            --radio.squelch_delay;
        else if (radio.squelch_left)
        {
            sample += SQUELCH_LEVEL * noise(radio.noise_seed) * (float(radio.squelch_left) / float(SQUELCH_SAMPLES));
            --radio.squelch_left;
        }
        sample = filter(radio.low_pass, LOW_PASS, filter(radio.high_pass, HIGH_PASS, sample));
        output[i] = s16(MAKEUP_GAIN * soft_clip(DRIVE * sample) * 32767.f);
    }
}
