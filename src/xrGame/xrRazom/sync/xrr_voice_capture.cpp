// Voice capture: the capture device, the PCM ring, noise suppression and the open-mic
// gate, the encoder, the transmit state, push-to-talk and the mic toggle, and the
// PLAYER_VOICE writer.
#include "stdafx.h"
#include "xrr_voice.h"
#include "xrr_voice_detail.h"

#include "../core/xrr_buf.h"
#include "../core/xrr_engine_bridge.h"
#include "../core/xrr_roles.h"
#include "../core/xrr_settings.h"
#include "../net/xrr_net_manager.h"
#include "../net/xrr_send.h"
#include "../player/xrr_player_manager.h"

#include "Actor.h"
#include "UIGameCustom.h"
#include "xr_level_controller.h"
#include "../xrEngine/IGame_Persistent.h"
#include "../xrEngine/xr_input.h"
#include "../../xrSound/Sound.h"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <opus.h>
#include <rnnoise.h>

#include <atomic>
#include <cmath>

namespace {

// u64 speaker_netid, u16 seq, u8 flags, u8 loudness, u8 interference, u8 frame_count.
constexpr u32 HEADER_BYTES = 8 + 2 + 1 + 1 + 1 + 1;
// Six frames, each with its length byte, must fit the payload cap.
constexpr u32 MAX_FRAME_BYTES = (XRR_VOICE_MAX_PAYLOAD_BYTES - HEADER_BYTES) / XRR_VOICE_MAX_FRAMES - 1;
static_assert(MAX_FRAME_BYTES <= 255, "a frame's length is a u8");
static_assert(HEADER_BYTES + XRR_VOICE_MAX_FRAMES * (1 + MAX_FRAME_BYTES) <= XRR_VOICE_MAX_PAYLOAD_BYTES,
              "six full frames overflow the payload cap");

constexpr int ENCODER_BITRATE    = 24000;
constexpr int ENCODER_COMPLEXITY = 5;

// One second of OpenAL-side buffering, as requested at open.
constexpr int CAPTURE_BUFFER_SAMPLES = XRR_VOICE_SAMPLE_RATE;
// A tick gap or a backlog this long is a stall: what was captured meanwhile is discarded.
constexpr u32 STALL_MS      = 250;
constexpr u32 STALL_SAMPLES = XRR_VOICE_SAMPLE_RATE * STALL_MS / 1000;
// At most this much audio is processed in one tick (120 ms); the rest waits in OpenAL's
// buffer. Below about 8 fps a tick brings more than that and the backlog runs into the stall.
constexpr u32 MAX_DRAIN_FRAMES = 6;
constexpr u32 RING_SAMPLES     = MAX_DRAIN_FRAMES * XRR_VOICE_FRAME_SAMPLES;
static_assert(RING_SAMPLES < STALL_SAMPLES, "a capped tick must leave room to catch up before the stall");

constexpr u32 DEVICE_RETRY_MS = 2000;

constexpr float FULL_SCALE = 32768.f;

constexpr u32 DENOISE_FRAME_SAMPLES = 480;
static_assert(2 * DENOISE_FRAME_SAMPLES == XRR_VOICE_FRAME_SAMPLES, "two RNNoise frames make an Opus frame");

// The open-mic gate, counted in RNNoise frames (10 ms). The thresholds are those at the default
// sensitivity; each step from it moves the open threshold by GATE_OPEN_SPAN / GATE_SENSITIVITY_MID,
// down for a higher sensitivity, and the close threshold stays the open one × GATE_CLOSE_RATIO.
constexpr float GATE_OPEN_PROBABILITY  = 0.6f;
constexpr float GATE_OPEN_SPAN         = 0.3f;
constexpr float GATE_CLOSE_RATIO       = 0.5f;
constexpr int   GATE_SENSITIVITY_MID   = 50;
constexpr u32   GATE_OPEN_FRAMES       = 2;
constexpr u32   GATE_HANGOVER_FRAMES   = 400 / 10;
// Opus frames kept while the gate is closed and sent ahead of the one that opens it. With
// that one they stay within a listener's minimum depth plus its backlog slack.
constexpr u32   PREROLL_FRAMES         = 2;

// OpenAL-soft's backends prefix every device name with this.
constexpr char AL_NAME_PREFIX[] = "OpenAL Soft on ";

// Why the microphone is open; a self-test is heard only here and outranks the talk key.
enum class TransmitReason : u8
{
    NONE,
    TALK_KEY,
    OPEN_MIC,   // capture runs while armed; only what the gate passes is sent
    SELFTEST,
};

bool s_ptt_down = false;
bool s_mic_muted = false;   // open mic only
std::atomic<XrrVoiceMic> s_mic_state{ XRR_VMIC_IDLE };

ALCdevice*   s_device  = nullptr;
OpusEncoder* s_encoder = nullptr;
bool         s_encoder_failed = false;
string256    s_device_setting = "";   // g_xrr_voice_device when s_device was opened
u32          s_retry_at_ms   = 0;
bool         s_open_failed   = false;
u32          s_last_tick_ms  = 0;
// The running transmission's reason, NONE between transmissions.
TransmitReason s_reason      = TransmitReason::NONE;
u16          s_seq           = 0;
u16          s_selftest_seq  = 0;
bool         s_selftest      = false;
bool         s_selftest_in_session = false;

DenoiseState* s_denoiser        = nullptr;
bool          s_denoiser_failed = false;

// Whether the running transmission sends only what the gate passes.
bool s_gated         = false;
bool s_gate_open     = false;
u32  s_speech_frames = 0;   // consecutive RNNoise frames above the open threshold
u32  s_quiet_frames  = 0;   // consecutive RNNoise frames below the close threshold
s16  s_preroll[PREROLL_FRAMES][XRR_VOICE_FRAME_SAMPLES];
u32  s_preroll_count = 0;

s16 s_pcm[RING_SAMPLES];
u32 s_pcm_fill = 0;

u8     s_frames[XRR_VOICE_MAX_FRAMES][MAX_FRAME_BYTES];
u8     s_frame_len[XRR_VOICE_MAX_FRAMES];
u32    s_frame_count     = 0;
double s_sum_squares     = 0.0;
u32    s_samples_summed  = 0;

XrrWriter s_writer;

bool open_mic() { return g_xrr_voice_mode == XRR_VOICE_MODE_OPEN; }

struct VoiceSink
{
    XrrHost* host;
    XrrPeer* peer;
};

xr_string display_name(pcstr al_name)
{
    xr_string name = UTF8_to_CP1251(al_name);
    if (0 == name.compare(0, sizeof(AL_NAME_PREFIX) - 1, AL_NAME_PREFIX))
        name.erase(0, sizeof(AL_NAME_PREFIX) - 1);
    return name;
}

// The AL (UTF-8) name whose display form is the setting; null for the default device
// and for a saved device that no longer exists.
pcstr find_al_name(pcstr setting)
{
    if (!setting[0]) return nullptr;
    for (pcstr entry = alcGetString(nullptr, ALC_CAPTURE_DEVICE_SPECIFIER); entry && *entry;
         entry += xr_strlen(entry) + 1)
    {
        if (display_name(entry) == setting) return entry;
    }
    Msg("[xrRazom][voice] capture device \"%s\" not found, using the default", setting);
    return nullptr;
}

bool open_device(u32 now)
{
    s_device = alcCaptureOpenDevice(find_al_name(g_xrr_voice_device), XRR_VOICE_SAMPLE_RATE,
                                    AL_FORMAT_MONO16, CAPTURE_BUFFER_SAMPLES);
    if (!s_device)
    {
        if (!s_open_failed)
            Msg("![xrRazom][voice] capture device failed to open, retrying every %u ms", DEVICE_RETRY_MS);
        s_open_failed = true;
        s_retry_at_ms = now + DEVICE_RETRY_MS;
        return false;
    }
    s_open_failed = false;
    xr_strcpy(s_device_setting, g_xrr_voice_device);
    Msg("[xrRazom][voice] capture device opened: %s",
        display_name(alcGetString(s_device, ALC_CAPTURE_DEVICE_SPECIFIER)).c_str());
    return true;
}

// A failure is not retried this session, as for a decoder.
bool ensure_encoder()
{
    if (s_encoder) return true;
    if (s_encoder_failed) return false;
    int error = OPUS_OK;
    s_encoder = opus_encoder_create(XRR_VOICE_SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &error);
    if (!s_encoder)
    {
        Msg("![xrRazom][voice] Opus encoder failed: %d; this machine does not transmit", error);
        s_encoder_failed = true;
        return false;
    }
    opus_encoder_ctl(s_encoder, OPUS_SET_BITRATE(ENCODER_BITRATE));
    opus_encoder_ctl(s_encoder, OPUS_SET_VBR(1));
    opus_encoder_ctl(s_encoder, OPUS_SET_VBR_CONSTRAINT(1));
    opus_encoder_ctl(s_encoder, OPUS_SET_COMPLEXITY(ENCODER_COMPLEXITY));
    opus_encoder_ctl(s_encoder, OPUS_SET_DTX(0));
    opus_encoder_ctl(s_encoder, OPUS_SET_INBAND_FEC(0));
    return true;
}

// Created on first use; a failure is not retried this session and passes audio through,
// which leaves open mic with no speech probability to open its gate.
DenoiseState* denoiser()
{
    if (s_denoiser || s_denoiser_failed) return s_denoiser;
    s_denoiser = rnnoise_create(nullptr);
    if (!s_denoiser)
    {
        Msg("![xrRazom][voice] RNNoise failed to start; audio is sent unfiltered and open mic stays closed");
        s_denoiser_failed = true;
    }
    return s_denoiser;
}

void free_denoiser()
{
    if (s_denoiser) rnnoise_destroy(s_denoiser);
    s_denoiser = nullptr;
}

void close_device()
{
    alcCaptureCloseDevice(s_device);
    s_device = nullptr;
    free_denoiser();
    Msg("[xrRazom][voice] capture device closed");
}

// The denoiser is reset with the rest: its overlap memory would replay the old audio.
void clear_pending()
{
    s_pcm_fill        = 0;
    s_frame_count     = 0;
    s_sum_squares     = 0.0;
    s_samples_summed  = 0;
    s_preroll_count   = 0;
    s_gate_open       = false;
    s_speech_frames   = 0;
    s_quiet_frames    = 0;
    if (s_denoiser) rnnoise_init(s_denoiser, nullptr);
}

void discard_captured()
{
    ALCint available = 0;
    alcGetIntegerv(s_device, ALC_CAPTURE_SAMPLES, 1, &available);
    while (available > 0)
    {
        const ALCint chunk = available < ALCint(RING_SAMPLES) ? available : ALCint(RING_SAMPLES);
        alcCaptureSamples(s_device, s_pcm, chunk);
        available -= chunk;
    }
    clear_pending();
}

u8 loudness_byte()
{
    if (!s_samples_summed) return 0;
    const double rms = std::sqrt(s_sum_squares / s_samples_summed) / FULL_SCALE;
    if (rms <= 0.0) return 0;
    return xrr_voice_loudness(20.f * std::log10(float(rms)));
}

// The route follows s_reason: a self-test plays here alone, with a seq of its own so the
// session stream's numbering has no holes.
void send_packet(const VoiceSink& sink, u8 flags)
{
    const bool selftest = s_reason == TransmitReason::SELFTEST;
    const bool typed    = sink.host && !selftest;
    s_writer.buf.clear();
    if (typed) s_writer.w_u8(static_cast<u8>(XrrMsgType::PLAYER_VOICE));
    s_writer.w_u64(sink.peer && !selftest ? sink.peer->net.get_my_snetid() : 0);
    s_writer.w_u16(selftest ? s_selftest_seq++ : s_seq++);
    s_writer.w_u8(flags);
    s_writer.w_u8(loudness_byte());
    s_writer.w_u8(selftest ? u8(0) : u8(xrr_voice_own_interference() * 255.f + 0.5f));
    s_writer.w_u8(u8(s_frame_count));
    for (u32 frame = 0; frame < s_frame_count; ++frame)
    {
        s_writer.w_u8(s_frame_len[frame]);
        s_writer.w_raw(s_frames[frame], s_frame_len[frame]);
    }
    s_frame_count    = 0;
    s_sum_squares    = 0.0;
    s_samples_summed = 0;

    if (sink.peer && !selftest)
    {
        xrr_send_unreliable(*sink.peer, XrrMsgType::PLAYER_VOICE, s_writer.buf);
        return;
    }
    if (!typed && !selftest) return;
    const u32 skip = typed ? 1 : 0;
    XrrVoicePacket packet;
    if (!xrr_voice_parse(s_writer.buf.data() + skip, u32(s_writer.buf.size() - skip), packet)) return;
    if (selftest)
        xrr_voice_play_packet(XRR_VOICE_SELFTEST_KEY, packet);
    else
        xrr_voice_relay(*sink.host, packet, s_writer.buf);
}

// A full packet is sent before the next frame rather than after the last one, so the
// final frame of a transmission is always left for the END packet.
void encode_frame(const VoiceSink& sink, const s16* pcm)
{
    if (s_frame_count == XRR_VOICE_MAX_FRAMES)
        send_packet(sink, 0);

    for (u32 sample = 0; sample < XRR_VOICE_FRAME_SAMPLES; ++sample)
        s_sum_squares += double(pcm[sample]) * pcm[sample];
    s_samples_summed += XRR_VOICE_FRAME_SAMPLES;

    const opus_int32 len = opus_encode(s_encoder, pcm, XRR_VOICE_FRAME_SAMPLES,
                                       s_frames[s_frame_count], MAX_FRAME_BYTES);
    if (len > 0) s_frame_len[s_frame_count++] = u8(len);
}

void update_gate(float speech_probability)
{
    const float open_at  = GATE_OPEN_PROBABILITY + GATE_OPEN_SPAN *
                           float(GATE_SENSITIVITY_MID - g_xrr_voice_sensitivity) / float(GATE_SENSITIVITY_MID);
    const float close_at = open_at * GATE_CLOSE_RATIO;
    s_speech_frames = speech_probability > open_at  ? s_speech_frames + 1 : 0;
    s_quiet_frames  = speech_probability < close_at ? s_quiet_frames + 1 : 0;
    if (!s_gate_open)
        s_gate_open = s_speech_frames >= GATE_OPEN_FRAMES;
    else if (s_quiet_frames >= GATE_HANGOVER_FRAMES)
        s_gate_open = false;
}

void keep_preroll(const s16* pcm)
{
    if (s_preroll_count == PREROLL_FRAMES)
    {
        memmove(s_preroll[0], s_preroll[1], (PREROLL_FRAMES - 1) * sizeof(s_preroll[0]));
        --s_preroll_count;
    }
    memcpy(s_preroll[s_preroll_count++], pcm, sizeof(s_preroll[0]));
}

// RNNoise runs on the level it was trained on, so the mic gain comes after it and the
// 16-bit saturation last. With denoise off, open mic still runs it for the probability.
void process_frame(const VoiceSink& sink, const s16* captured)
{
    float raw[XRR_VOICE_FRAME_SAMPLES];
    float denoised[XRR_VOICE_FRAME_SAMPLES];
    for (u32 sample = 0; sample < XRR_VOICE_FRAME_SAMPLES; ++sample)
        raw[sample] = captured[sample];

    const bool denoise = xrr_setting(XRR_SET_VOICE_DENOISE);
    DenoiseState* state = denoise || s_gated ? denoiser() : nullptr;
    const bool was_open = s_gate_open;
    for (u32 offset = 0; offset < XRR_VOICE_FRAME_SAMPLES; offset += DENOISE_FRAME_SAMPLES)
    {
        const float speech_probability =
            state ? rnnoise_process_frame(state, denoised + offset, raw + offset) : 0.f;
        if (s_gated) update_gate(speech_probability);
    }

    const float* source = state && denoise ? denoised : raw;
    const float  gain   = xrr_voice_mic_volume();
    s16 pcm[XRR_VOICE_FRAME_SAMPLES];
    for (u32 sample = 0; sample < XRR_VOICE_FRAME_SAMPLES; ++sample)
    {
        float scaled = source[sample] * gain;
        clamp(scaled, -32768.f, 32767.f);
        pcm[sample] = s16(scaled);
    }

    if (!s_gated)
    {
        encode_frame(sink, pcm);
        return;
    }
    if (!was_open && !s_gate_open)
    {
        keep_preroll(pcm);
        return;
    }
    if (!was_open)
    {
        opus_encoder_ctl(s_encoder, OPUS_RESET_STATE);
        for (u32 frame = 0; frame < s_preroll_count; ++frame)
            encode_frame(sink, s_preroll[frame]);
        s_preroll_count = 0;
    }
    encode_frame(sink, pcm);
    if (!s_gate_open && s_frame_count) send_packet(sink, XRR_VOICE_FLAG_END);
}

void process_complete_frames(const VoiceSink& sink)
{
    u32 offset = 0;
    for (; offset + XRR_VOICE_FRAME_SAMPLES <= s_pcm_fill; offset += XRR_VOICE_FRAME_SAMPLES)
        process_frame(sink, s_pcm + offset);
    s_pcm_fill -= offset;
    memmove(s_pcm, s_pcm + offset, s_pcm_fill * sizeof(s16));
}

// A stall drops the audio; an open gate first ends its utterance, so the listener resets
// its decoder before the encoder's reset at the next opening.
void drain(const VoiceSink& sink, bool stalled)
{
    ALCint available = 0;
    alcGetIntegerv(s_device, ALC_CAPTURE_SAMPLES, 1, &available);
    if (stalled || u32(available) > STALL_SAMPLES)
    {
        if (s_gated && s_gate_open)
        {
            if (!s_frame_count)
            {
                const s16 silence[XRR_VOICE_FRAME_SAMPLES] = {};
                encode_frame(sink, silence);
            }
            if (s_frame_count) send_packet(sink, XRR_VOICE_FLAG_END);
        }
        discard_captured();
        return;
    }
    const u32 take = _min(u32(_max(available, 0)), RING_SAMPLES - s_pcm_fill);
    if (take)
    {
        alcCaptureSamples(s_device, s_pcm + s_pcm_fill, ALCsizei(take));
        s_pcm_fill += take;
    }
    process_complete_frames(sink);
}

// A self-test in open-mic mode is gated too, so it sounds as the others would hear it.
void start_transmission(TransmitReason reason)
{
    alcCaptureStart(s_device);
    opus_encoder_ctl(s_encoder, OPUS_RESET_STATE);
    discard_captured();
    s_reason = reason;
    s_gated  = reason == TransmitReason::OPEN_MIC ||
               (reason == TransmitReason::SELFTEST && open_mic());
}

// The partial frame is padded with silence, so the END packet always carries a frame. A
// closed gate has sent nothing since its own END, so there is nothing to end.
void finish_transmission(const VoiceSink& sink, bool device_usable)
{
    if (device_usable)
    {
        drain(sink, false);
        alcCaptureStop(s_device);
    }
    if (!s_gated || s_gate_open)
    {
        memset(s_pcm + s_pcm_fill, 0, (XRR_VOICE_FRAME_SAMPLES - s_pcm_fill) * sizeof(s16));
        s_pcm_fill = XRR_VOICE_FRAME_SAMPLES;
        process_complete_frames(sink);
        if (s_frame_count) send_packet(sink, XRR_VOICE_FLAG_END);
    }
    clear_pending();
    s_reason = TransmitReason::NONE;
}

bool ptt_key_down()
{
    for (int binding = 0; binding < 2; ++binding)
    {
        const int dik = get_action_dik(kXRR_VOICE_PTT, binding);
        if (dik && pInput->iGetAsyncKeyState(dik)) return true;
    }
    return false;
}

// Push-to-talk while the key's latch is set, open mic unless muted; the same rules gate both.
bool wants_to_transmit(const VoiceSink& sink)
{
    if (!ptt_key_down()) s_ptt_down = false;
    const bool asked = s_ptt_down || open_mic();
    if (!asked || !xrr_session_active() || !xrr_voice_enabled()) return false;

    // These force a release: a key held through them must be pressed again.
    CActor* actor = Actor();
    if (!actor || actor->AlreadyDie() ||
        (g_pGamePersistent->m_pMainMenu && g_pGamePersistent->m_pMainMenu->IsActive()) ||
        (CurrentGameUI() && CurrentGameUI()->IsTextInputFocused()))
    {
        s_ptt_down = false;
        return false;
    }
    if (s_mic_muted) return false;
    return !sink.host || !sink.host->net.get_player_manager()->peers().empty();
}

// A string-table id, shown by the options on a refused start. Options are reachable only
// under the main menu, so a closed menu means they closed.
pcstr selftest_blocker()
{
    if (!xrr_voice_enabled()) return "ui_xrr_selftest_voice_off";
    if (s_encoder_failed) return "ui_xrr_selftest_failed";
    if (!::Sound || !::Sound->device_generation()) return "ui_xrr_selftest_no_sound";
    if (!g_pGamePersistent->m_pMainMenu || !g_pGamePersistent->m_pMainMenu->IsActive())
        return "ui_xrr_selftest_failed";
    return nullptr;
}

// Nothing was sent, so nothing is finished: the pending audio and the playback slot go.
void stop_selftest(pcstr why)
{
    s_selftest = false;
    if (s_reason == TransmitReason::SELFTEST)
    {
        s_reason = TransmitReason::NONE;
        clear_pending();
    }
    if (s_device && s_reason == TransmitReason::NONE) close_device();
    xrr_voice_release_selftest_speaker();
    Msg("[xrRazom][voice] microphone self-test stopped: %s", why);
}

// The talk key is reconciled every role tick, a self-test running or not.
TransmitReason transmit_reason(const VoiceSink& sink)
{
    const bool wanted = (sink.host || sink.peer) && wants_to_transmit(sink);
    if (s_selftest) return TransmitReason::SELFTEST;
    if (!wanted) return TransmitReason::NONE;
    return open_mic() ? TransmitReason::OPEN_MIC : TransmitReason::TALK_KEY;
}

XrrVoiceMic mic_state()
{
    if (s_mic_muted && xrr_voice_enabled()) return XRR_VMIC_MUTED;
    const bool sending = s_reason == TransmitReason::TALK_KEY ||
                         (s_reason == TransmitReason::OPEN_MIC && s_gate_open);
    return sending ? XRR_VMIC_TRANSMITTING : XRR_VMIC_IDLE;
}

void capture_tick(const VoiceSink& sink)
{
    const u32 now = Device.dwTimeContinual;
    const bool stalled = s_last_tick_ms && now - s_last_tick_ms > STALL_MS;
    s_last_tick_ms = now;
    // The talk key cannot unmute in push-to-talk, so a mute must not outlive open mic.
    if (!open_mic()) s_mic_muted = false;

    if (s_selftest)
    {
        pcstr blocker = selftest_blocker();
        if (!blocker && xrr_session_active() != s_selftest_in_session)
            blocker = "a session started or ended";
        if (blocker) stop_selftest(blocker);
    }

    if (s_device && xr_strcmp(s_device_setting, g_xrr_voice_device))
    {
        if (s_reason != TransmitReason::NONE) finish_transmission(sink, true);
        close_device();
    }
    if (s_device)
    {
        ALCint connected = ALC_TRUE;
        alcGetIntegerv(s_device, ALC_CONNECTED, 1, &connected);
        if (!connected)
        {
            Msg("![xrRazom][voice] capture device lost");
            if (s_reason != TransmitReason::NONE) finish_transmission(sink, false);
            close_device();
            s_retry_at_ms = now + DEVICE_RETRY_MS;
            if (s_selftest) stop_selftest("the capture device was lost");
        }
    }

    TransmitReason reason = transmit_reason(sink);
    if (reason != TransmitReason::NONE && !ensure_encoder())
        reason = TransmitReason::NONE;

    // Through the old route: no frame of one transmission reaches the other's listeners. A
    // self-test restarts when the voice mode is switched under it, so it follows the new mode.
    const bool regated = s_reason == TransmitReason::SELFTEST &&
                         s_gated != open_mic();
    if (s_reason != TransmitReason::NONE && (reason != s_reason || regated))
        finish_transmission(sink, true);

    if (reason != TransmitReason::NONE && !s_device && int(now - s_retry_at_ms) >= 0 &&
        !open_device(now) && reason == TransmitReason::SELFTEST)
        stop_selftest("the capture device failed to open");

    if (reason != TransmitReason::NONE && s_device)
    {
        if (s_reason == TransmitReason::NONE) start_transmission(reason);
        else drain(sink, stalled);
        if (s_frame_count >= XRR_VOICE_FRAMES_PER_PACKET) send_packet(sink, 0);
    }

    s_mic_state.store(mic_state(), std::memory_order_relaxed);
}

} // namespace

void xrr_voice_ptt(bool down)
{
    const bool live = xrr_session_active() && xrr_voice_enabled();
    s_ptt_down = down && live && !open_mic();
    if (down && live && open_mic())
    {
        s_mic_muted = !s_mic_muted;
        Msg("[xrRazom][voice] microphone %s", s_mic_muted ? "muted" : "unmuted");
    }
}

void xrr_voice_capture_tick(XrrHost& host) { capture_tick(VoiceSink{ &host, nullptr }); }
void xrr_voice_capture_tick(XrrPeer& peer) { capture_tick(VoiceSink{ nullptr, &peer }); }
// A session transmission is left to its role tick: finishing it here has no route for its END.
void xrr_voice_capture_tick_selftest()
{
    if (s_reason == TransmitReason::TALK_KEY || s_reason == TransmitReason::OPEN_MIC) return;
    capture_tick(VoiceSink{ nullptr, nullptr });
}

void xrr_voice_capture_end_session()
{
    if (s_device) close_device();
    if (s_encoder) opus_encoder_destroy(s_encoder);
    s_encoder        = nullptr;
    s_encoder_failed = false;
    s_device_setting[0] = 0;
    s_retry_at_ms    = 0;
    s_open_failed    = false;
    s_last_tick_ms   = 0;
    s_reason         = TransmitReason::NONE;
    s_seq            = 0;
    s_selftest_seq   = 0;
    s_selftest       = false;
    s_selftest_in_session = false;
    clear_pending();
    free_denoiser();
    s_denoiser_failed = false;
    s_gated          = false;
    s_ptt_down       = false;
    s_mic_muted      = false;
    s_mic_state.store(XRR_VMIC_IDLE, std::memory_order_relaxed);
}

pcstr xrr_voice_selftest(bool on)
{
    if (on == s_selftest) return nullptr;
    if (!on)
    {
        stop_selftest("turned off");
        return nullptr;
    }
    pcstr blocker = selftest_blocker();
    const ALCchar* capture_devices = alcGetString(nullptr, ALC_CAPTURE_DEVICE_SPECIFIER);
    if (!blocker && (!capture_devices || !*capture_devices)) blocker = "ui_xrr_selftest_no_mic";
    if (!blocker && !ensure_encoder()) blocker = "ui_xrr_selftest_failed";
    // Opened here, not on the next tick, so a microphone that will not open is refused
    // while the options can still say why.
    if (!blocker && s_device && s_reason == TransmitReason::NONE &&
        xr_strcmp(s_device_setting, g_xrr_voice_device))
        close_device();
    if (!blocker && !s_device && !open_device(Device.dwTimeContinual))
        blocker = "ui_xrr_selftest_mic_open_failed";
    if (blocker)
    {
        Msg("![xrRazom][voice] microphone self-test refused: %s", blocker);
        return blocker;
    }
    s_selftest            = true;
    s_selftest_in_session = xrr_session_active();
    Msg("[xrRazom][voice] microphone self-test started");
    return nullptr;
}

bool xrr_voice_selftest_running() { return s_selftest; }

XrrVoiceMic xrr_voice_mic_state() { return s_mic_state.load(std::memory_order_relaxed); }

float xrr_voice_mic_volume() { return g_xrr_voice_mic_volume / 100.f; }

pcstr xrr_voice_device_name() { return g_xrr_voice_device; }

void xrr_voice_capture_device_names(xr_vector<xr_string>& names)
{
    for (pcstr entry = alcGetString(nullptr, ALC_CAPTURE_DEVICE_SPECIFIER); entry && *entry;
         entry += xr_strlen(entry) + 1)
        names.push_back(display_name(entry));
}
