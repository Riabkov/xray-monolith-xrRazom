#pragma once

// The radio voice: per 20 ms frame of decoded speech, a 300–3000 Hz band-pass, drive into a
// soft clip with make-up gain, a low noise floor, and a squelch burst where armed. One state
// per speaker; main tick only.

struct XrrVoiceBiquadState
{
    float in1 = 0.f, in2 = 0.f, out1 = 0.f, out2 = 0.f;
};

struct XrrVoiceRadio
{
    XrrVoiceBiquadState high_pass;
    XrrVoiceBiquadState low_pass;
    u32 noise_seed    = 0x9e3779b9u;
    u32 squelch_delay = 0;   // samples before the armed burst starts
    u32 squelch_left  = 0;
};

// Clears the filters and arms the opening squelch squelch_delay samples into what follows.
void xrr_voice_radio_begin(XrrVoiceRadio& radio, u32 squelch_delay);
// Arms a squelch burst at the start of the next frame.
void xrr_voice_radio_arm_squelch(XrrVoiceRadio& radio);
// XRR_VOICE_FRAME_SAMPLES in, the same out; input null is a silent frame.
void xrr_voice_radio_process(XrrVoiceRadio& radio, const s16* input, s16* output);
