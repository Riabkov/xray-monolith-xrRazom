// Voice capture: the capture device, the PCM ring, the encoder, the transmit state and
// push-to-talk, and the PLAYER_VOICE writer.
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

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <opus.h>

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
constexpr u32 RING_SAMPLES  = STALL_SAMPLES + XRR_VOICE_FRAME_SAMPLES;

constexpr u32 DEVICE_RETRY_MS = 2000;

constexpr float FULL_SCALE = 32768.f;

// OpenAL-soft's backends prefix every device name with this.
constexpr char AL_NAME_PREFIX[] = "OpenAL Soft on ";

bool s_ptt_down = false;
std::atomic<XrrVoiceMic> s_mic_state{ XRR_VMIC_IDLE };

ALCdevice*   s_device  = nullptr;
OpusEncoder* s_encoder = nullptr;
bool         s_encoder_failed = false;
string256    s_device_setting = "";   // g_xrr_voice_device when s_device was opened
u32          s_retry_at_ms   = 0;
bool         s_open_failed   = false;
u32          s_last_tick_ms  = 0;
bool         s_transmitting  = false;
u16          s_seq           = 0;

s16 s_pcm[RING_SAMPLES];
u32 s_pcm_fill = 0;

u8     s_frames[XRR_VOICE_MAX_FRAMES][MAX_FRAME_BYTES];
u8     s_frame_len[XRR_VOICE_MAX_FRAMES];
u32    s_frame_count     = 0;
double s_sum_squares     = 0.0;
u32    s_samples_summed  = 0;

XrrWriter s_writer;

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

void close_device()
{
    alcCaptureCloseDevice(s_device);
    s_device = nullptr;
    Msg("[xrRazom][voice] capture device closed");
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
    s_pcm_fill        = 0;
    s_frame_count     = 0;
    s_sum_squares     = 0.0;
    s_samples_summed  = 0;
}

u8 loudness_byte()
{
    if (!s_samples_summed) return 0;
    const double rms = std::sqrt(s_sum_squares / s_samples_summed) / FULL_SCALE;
    if (rms <= 0.0) return 0;
    return xrr_voice_loudness(20.f * std::log10(float(rms)));
}

void send_packet(const VoiceSink& sink, u8 flags)
{
    s_writer.buf.clear();
    if (sink.host) s_writer.w_u8(static_cast<u8>(XrrMsgType::PLAYER_VOICE));
    s_writer.w_u64(sink.host ? 0 : sink.peer->net.get_my_snetid());
    s_writer.w_u16(s_seq++);
    s_writer.w_u8(flags);
    s_writer.w_u8(loudness_byte());
    s_writer.w_u8(0);   // interference
    s_writer.w_u8(u8(s_frame_count));
    for (u32 frame = 0; frame < s_frame_count; ++frame)
    {
        s_writer.w_u8(s_frame_len[frame]);
        s_writer.w_raw(s_frames[frame], s_frame_len[frame]);
    }
    s_frame_count    = 0;
    s_sum_squares    = 0.0;
    s_samples_summed = 0;

    if (sink.peer)
    {
        xrr_send_unreliable(*sink.peer, XrrMsgType::PLAYER_VOICE, s_writer.buf);
        return;
    }
    XrrVoicePacket packet;
    if (xrr_voice_parse(s_writer.buf.data() + 1, u32(s_writer.buf.size() - 1), packet))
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

void encode_complete_frames(const VoiceSink& sink)
{
    u32 offset = 0;
    for (; offset + XRR_VOICE_FRAME_SAMPLES <= s_pcm_fill; offset += XRR_VOICE_FRAME_SAMPLES)
        encode_frame(sink, s_pcm + offset);
    s_pcm_fill -= offset;
    memmove(s_pcm, s_pcm + offset, s_pcm_fill * sizeof(s16));
}

void drain(const VoiceSink& sink, bool stalled)
{
    ALCint available = 0;
    alcGetIntegerv(s_device, ALC_CAPTURE_SAMPLES, 1, &available);
    if (stalled || u32(available) > STALL_SAMPLES)
    {
        discard_captured();
        return;
    }
    if (available > 0)
    {
        alcCaptureSamples(s_device, s_pcm + s_pcm_fill, available);
        s_pcm_fill += u32(available);
    }
    encode_complete_frames(sink);
}

void start_transmission()
{
    alcCaptureStart(s_device);
    opus_encoder_ctl(s_encoder, OPUS_RESET_STATE);
    discard_captured();
    s_transmitting = true;
}

// The partial frame is padded with silence, so the END packet always carries a frame.
void finish_transmission(const VoiceSink& sink, bool device_usable)
{
    if (device_usable)
    {
        drain(sink, false);
        alcCaptureStop(s_device);
    }
    memset(s_pcm + s_pcm_fill, 0, (XRR_VOICE_FRAME_SAMPLES - s_pcm_fill) * sizeof(s16));
    s_pcm_fill = XRR_VOICE_FRAME_SAMPLES;
    encode_complete_frames(sink);
    if (s_frame_count) send_packet(sink, XRR_VOICE_FLAG_END);
    s_transmitting = false;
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

bool wants_to_transmit(const VoiceSink& sink)
{
    if (!ptt_key_down()) s_ptt_down = false;
    if (!s_ptt_down || !xrr_session_active() || !xrr_voice_enabled()) return false;

    // These force a release: a key held through them must be pressed again.
    CActor* actor = Actor();
    if (!actor || actor->AlreadyDie() ||
        (g_pGamePersistent->m_pMainMenu && g_pGamePersistent->m_pMainMenu->IsActive()) ||
        (CurrentGameUI() && CurrentGameUI()->IsTextInputFocused()))
    {
        s_ptt_down = false;
        return false;
    }
    return !sink.host || !sink.host->net.get_player_manager()->peers().empty();
}

void capture_tick(const VoiceSink& sink)
{
    const u32 now = Device.dwTimeContinual;
    const bool stalled = s_last_tick_ms && now - s_last_tick_ms > STALL_MS;
    s_last_tick_ms = now;

    if (s_device && xr_strcmp(s_device_setting, g_xrr_voice_device))
    {
        if (s_transmitting) finish_transmission(sink, true);
        close_device();
    }
    if (s_device)
    {
        ALCint connected = ALC_TRUE;
        alcGetIntegerv(s_device, ALC_CONNECTED, 1, &connected);
        if (!connected)
        {
            Msg("![xrRazom][voice] capture device lost");
            if (s_transmitting) finish_transmission(sink, false);
            close_device();
            s_retry_at_ms = now + DEVICE_RETRY_MS;
        }
    }

    const bool want = wants_to_transmit(sink) && ensure_encoder();
    if (want && !s_device && int(now - s_retry_at_ms) >= 0)
        open_device(now);

    if (want && s_device)
    {
        if (!s_transmitting) start_transmission();
        else drain(sink, stalled);
        if (s_frame_count >= XRR_VOICE_FRAMES_PER_PACKET) send_packet(sink, 0);
    }
    else if (s_transmitting)
        finish_transmission(sink, true);

    s_mic_state.store(s_transmitting ? XRR_VMIC_TRANSMITTING : XRR_VMIC_IDLE, std::memory_order_relaxed);
}

} // namespace

void xrr_voice_ptt(bool down)
{
    s_ptt_down = down && xrr_session_active() && xrr_voice_enabled();
}

void xrr_voice_capture_tick(XrrHost& host) { capture_tick(VoiceSink{ &host, nullptr }); }
void xrr_voice_capture_tick(XrrPeer& peer) { capture_tick(VoiceSink{ nullptr, &peer }); }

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
    s_transmitting   = false;
    s_seq            = 0;
    s_pcm_fill       = 0;
    s_frame_count    = 0;
    s_sum_squares    = 0.0;
    s_samples_summed = 0;
    s_ptt_down       = false;
    s_mic_state.store(XRR_VMIC_IDLE, std::memory_order_relaxed);
}

XrrVoiceMic xrr_voice_mic_state() { return s_mic_state.load(std::memory_order_relaxed); }

pcstr xrr_voice_device_name() { return g_xrr_voice_device; }

void xrr_voice_capture_device_names(xr_vector<xr_string>& names)
{
    for (pcstr entry = alcGetString(nullptr, ALC_CAPTURE_DEVICE_SPECIFIER); entry && *entry;
         entry += xr_strlen(entry) + 1)
        names.push_back(display_name(entry));
}
