#pragma once

// The radio voice: per 20 ms frame of decoded speech, a band-pass, drive into a soft clip with
// make-up gain, a hiss floor, and squelch bursts where armed. Interference (0..1) narrows the
// band, raises the hiss, adds crackle and drops the speech out at random. One state per
// speaker; main tick only.

struct XrrVoiceBiquadState
{
    float in1 = 0.f, in2 = 0.f, out1 = 0.f, out2 = 0.f;
};

struct XrrVoiceRadio
{
    XrrVoiceBiquadState high_pass;
    XrrVoiceBiquadState low_pass;
    u32   noise_seed     = 0x9e3779b9u;
    u32   squelch_delay  = 0;   // samples before the armed burst starts
    u32   squelch_left   = 0;
    u32   squelch_length = 0;   // the armed burst's whole length, which its fade runs over
    float interference   = 0.f; // smoothed towards each frame's target
    bool  primed         = false;
    u32   dropout_left   = 0;   // samples
    float speech_gain    = 1.f; // ramps between 1 and the dropout depth
};

// Clears the filters, the interference and any dropout, and arms the opening squelch
// squelch_delay samples into what follows.
void xrr_voice_radio_begin(XrrVoiceRadio& radio, u32 squelch_delay);
// Arms the closing squelch at the start of the next frame.
void xrr_voice_radio_arm_close(XrrVoiceRadio& radio);
// An armed burst has samples left to process.
bool xrr_voice_radio_squelching(const XrrVoiceRadio& radio);
// XRR_VOICE_FRAME_SAMPLES in, the same out; input null is a silent frame. interference is the
// frame's target, 0..1; the first frame after a begin takes it as is. noise_scale, 0..1, scales
// the squelch and the hiss heard without interference.
void xrr_voice_radio_process(XrrVoiceRadio& radio, const s16* input, s16* output, float interference,
                             float noise_scale);
