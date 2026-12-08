// Voice playback: per-speaker decoders and sources, talker state, mute, and the module's
// tick and lifecycle hooks.
#include "stdafx.h"
#include "xrr_voice.h"
#include "xrr_voice_detail.h"

#include "../core/xrr_roles.h"
#include "../core/xrr_settings.h"
#include "../net/xrr_net_manager.h"
#include "xrr_mcm_sync.h"

#include "Level.h"
#include "../Include/xrRender/Kinematics.h"
#include "../../xrSound/Sound.h"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/efx.h>
#include <opus.h>

#include <atomic>

namespace {

constexpr pcstr XRR_RULE_VOICE_RANGE = "options/xrrazom/xrr_session/voice_range";

constexpr u32   MAX_SPEAKERS           = 4;
// One slot past the remote speakers, so a self-test never takes a player's.
constexpr u32   SELFTEST_SLOT          = MAX_SPEAKERS;
constexpr u32   MAX_MUTED              = 16;
constexpr u32   REORDER_WINDOW         = 4;
constexpr u32   FRAME_MS               = 20;
constexpr u32   AL_BUFFER_COUNT        = 300 / FRAME_MS;
constexpr u32   TARGET_MIN_MS          = 80;
constexpr u32   TARGET_MAX_MS          = 240;
constexpr u32   MAX_CONCEALED_FRAMES   = 3;
constexpr u32   BACKLOG_SLACK_FRAMES   = 2;
constexpr u32   TALK_HOLD_MS           = 150;
constexpr float REFERENCE_DISTANCE     = 2.f;
constexpr float HEAD_FALLBACK_HEIGHT   = 1.6f;
constexpr float OCCLUSION_RADIUS       = 0.2f;
constexpr u32   OCCLUSION_RAY_PERIOD   = 3;
// xrr_voice_volume's 200%: AL clamps a source's gain to its AL_MAX_GAIN.
constexpr float MAX_GAIN               = 2.f;

struct ReorderedPacket
{
    bool used        = false;
    bool end         = false;
    u16  seq         = 0;
    u8   frame_count = 0;
    u8   frame_len[XRR_VOICE_MAX_FRAMES]    = {};
    u8   bytes[XRR_VOICE_MAX_PAYLOAD_BYTES] = {};
};

struct Speaker
{
    u64          key            = 0;
    OpusDecoder* decoder        = nullptr;
    bool         decoder_failed = false;

    bool stream_open    = false;
    bool in_utterance   = false;
    bool ending         = false;
    bool seq_known      = false;   // next_seq holds for the stream, across utterances
    u16  next_seq       = 0;
    u32  last_packet_ms = 0;
    u8   loudness       = 0;

    // One slot more than the window: the packet being decoded keeps its slot.
    ReorderedPacket reorder[REORDER_WINDOW + 1];
    s32  current        = -1;
    u8   current_frame  = 0;
    u8   concealed_left = 0;
    u32  lost_frames    = 0;
    bool gap_pending    = false;
    u32  gap_frame      = 0;

    u32   last_arrival_ms     = 0;
    u16   last_arrival_seq    = 0;
    float jitter_ms           = 0.f;
    u32   target_frames       = TARGET_MIN_MS / FRAME_MS;

    ALuint source         = 0;
    ALuint buffers[AL_BUFFER_COUNT]      = {};
    ALuint free_buffers[AL_BUFFER_COUNT] = {};
    u32    free_count     = 0;
    bool   play_requested = false;

    Fvector              position{};
    u16                  bone_object = u16(-1);
    const IRenderVisual* bone_visual = nullptr;
    u16                  head_bone   = BI_NONE;
    Fvector              occluder[3]{};
    float                occlusion        = 1.f;
    float                occlusion_target = 1.f;
    bool                 occlusion_fresh  = false;
    u32                  occlusion_ticks  = 0;

    u32 talk_until_ms = 0;
};

// Read from the render slot and the GameThread task; written on the main tick. A slot's
// talk value is cleared before its key is released, and the key is published with release,
// so a reader that acquires a new key never sees the previous owner's value.
struct TalkSlot
{
    std::atomic<u64> key{ 0 };
    std::atomic<u8>  talk{ XRR_VTALK_NONE };
};

Speaker    s_speakers[MAX_SPEAKERS + 1];
TalkSlot   s_talk[MAX_SPEAKERS + 1];
// Muted netids, 0 = free; any-thread readers like TalkSlot. Stamps are main tick only.
std::atomic<u64> s_muted[MAX_MUTED];
u32        s_mute_stamp[MAX_MUTED];
u32        s_mute_clock     = 0;
u32        s_generation     = 0;
u32        s_role_tick_frame = 0;
bool       s_create_failed  = false;
float      s_frame_ms       = 1000.f / 60.f;
opus_int16 s_pcm[XRR_VOICE_FRAME_SAMPLES];

TalkSlot& talk_slot(const Speaker& sp) { return s_talk[&sp - s_speakers]; }

Speaker* find_speaker(u64 key)
{
    for (Speaker& sp : s_speakers)
        if (sp.key == key)
            return &sp;
    return nullptr;
}

void forget_al(Speaker& sp)
{
    sp.source         = 0;
    sp.free_count     = 0;
    sp.play_requested = false;
}

void delete_al(Speaker& sp)
{
    if (!sp.source) return;
    if (::Sound && ::Sound->device_generation() == s_generation && alcGetCurrentContext())
    {
        alSourceStop(sp.source);
        alSourcei(sp.source, AL_BUFFER, 0);
        alDeleteSources(1, &sp.source);
        alDeleteBuffers(AL_BUFFER_COUNT, sp.buffers);
        alGetError();
    }
    forget_al(sp);
}

void release_speaker(Speaker& sp)
{
    TalkSlot& slot = talk_slot(sp);
    slot.talk.store(XRR_VTALK_NONE, std::memory_order_relaxed);
    slot.key.store(0, std::memory_order_release);

    delete_al(sp);
    if (sp.decoder)
        opus_decoder_destroy(sp.decoder);
    sp = Speaker{};
}

// A silent speaker with no avatar here can play nothing, so its slot is taken first.
Speaker* evict_idle_speaker()
{
    XrrNetManager* net = XrrNetManager::get();
    if (!net) return nullptr;
    for (u32 index = 0; index < MAX_SPEAKERS; ++index)
    {
        Speaker& sp = s_speakers[index];
        if (!sp.in_utterance && net->dummies().avatar_id(sp.key) == u16(-1))
        {
            release_speaker(sp);
            return &sp;
        }
    }
    return nullptr;
}

Speaker* free_remote_speaker()
{
    for (u32 index = 0; index < MAX_SPEAKERS; ++index)
        if (!s_speakers[index].key)
            return &s_speakers[index];
    return nullptr;
}

Speaker* claim_speaker(u64 key)
{
    if (!key) return nullptr;
    if (Speaker* sp = find_speaker(key)) return sp;
    Speaker* sp = key == XRR_VOICE_SELFTEST_KEY ? &s_speakers[SELFTEST_SLOT] : free_remote_speaker();
    if (!sp) sp = evict_idle_speaker();
    if (!sp) return nullptr;
    sp->key = key;
    talk_slot(*sp).key.store(key, std::memory_order_release);
    return sp;
}

void sync_generation()
{
    const u32 generation = ::Sound ? ::Sound->device_generation() : 0;
    if (generation == s_generation) return;

    bool held = false;
    for (Speaker& sp : s_speakers)
    {
        held |= sp.source != 0;
        forget_al(sp);
    }
    if (held)
        Msg("[xrRazom][voice] sound device changed; voice sources are rebuilt");
    s_generation    = generation;
    s_create_failed = false;
}

bool create_source(Speaker& sp)
{
    if (s_create_failed || !alcGetCurrentContext()) return false;

    alGetError();
    ALuint source = 0;
    alGenSources(1, &source);
    if (alGetError() != AL_NO_ERROR)
    {
        Msg("![xrRazom][voice] no free AL source for a speaker");
        s_create_failed = true;
        return false;
    }
    alGenBuffers(AL_BUFFER_COUNT, sp.buffers);
    if (alGetError() != AL_NO_ERROR)
    {
        alDeleteSources(1, &source);
        alGetError();
        Msg("![xrRazom][voice] AL buffers for a speaker could not be created");
        s_create_failed = true;
        return false;
    }

    // The self-test is heard at the listener, dry: no room, no distance.
    const bool selftest = sp.key == XRR_VOICE_SELFTEST_KEY;
    alSourcei(source, AL_LOOPING, AL_FALSE);
    alSourcei(source, AL_SOURCE_RELATIVE, selftest ? AL_TRUE : AL_FALSE);
    alSourcef(source, AL_MIN_GAIN, 0.f);
    alSourcef(source, AL_MAX_GAIN, MAX_GAIN);
    alSourcef(source, AL_GAIN, 0.f);
    alSourcef(source, AL_REFERENCE_DISTANCE, REFERENCE_DISTANCE);
    // A walking speaker's voice must not shift in pitch.
    alSourcef(source, AL_DOPPLER_FACTOR, 0.f);
    alSource3f(source, AL_VELOCITY, 0.f, 0.f, 0.f);
    const u32 slot = ::Sound->reverb_slot();
    alSource3i(source, AL_AUXILIARY_SEND_FILTER,
               slot != u32(-1) && !selftest ? ALint(slot) : AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
    alGetError();

    sp.source = source;
    for (u32 index = 0; index < AL_BUFFER_COUNT; ++index)
        sp.free_buffers[index] = sp.buffers[index];
    sp.free_count     = AL_BUFFER_COUNT;
    sp.play_requested = false;
    return true;
}

void stop_source(Speaker& sp)
{
    alSourceStop(sp.source);
    alSourcei(sp.source, AL_BUFFER, 0);
    for (u32 index = 0; index < AL_BUFFER_COUNT; ++index)
        sp.free_buffers[index] = sp.buffers[index];
    sp.free_count     = AL_BUFFER_COUNT;
    sp.play_requested = false;
}

bool ensure_decoder(Speaker& sp)
{
    if (sp.decoder) return true;
    if (sp.decoder_failed) return false;
    int error = OPUS_OK;
    sp.decoder = opus_decoder_create(XRR_VOICE_SAMPLE_RATE, 1, &error);
    if (sp.decoder) return true;
    Msg("![xrRazom][voice] Opus decoder for speaker %llu failed: %d", sp.key, error);
    sp.decoder_failed = true;
    return false;
}

void reset_stream(Speaker& sp)
{
    for (ReorderedPacket& packet : sp.reorder)
        packet.used = false;
    sp.current        = -1;
    sp.current_frame  = 0;
    sp.concealed_left = 0;
    sp.lost_frames    = 0;
    sp.gap_pending    = false;
    if (sp.decoder)
        opus_decoder_ctl(sp.decoder, OPUS_RESET_STATE);
}

// On either mute edge: muted audio is never decoded.
void restart_stream(u64 key)
{
    if (Speaker* sp = find_speaker(key))
    {
        reset_stream(*sp);
        sp->stream_open = false;
    }
}

void begin_utterance(Speaker& sp, u16 seq)
{
    reset_stream(sp);
    sp.in_utterance    = true;
    sp.ending          = false;
    sp.seq_known       = true;
    sp.next_seq        = seq;
    sp.occlusion_fresh = false;
    const float target_ms = float(TARGET_MIN_MS) + sp.jitter_ms + 2.f * s_frame_ms;
    const u32   clamped   = u32(_min(_max(target_ms, float(TARGET_MIN_MS)), float(TARGET_MAX_MS)));
    sp.target_frames = (clamped + FRAME_MS - 1) / FRAME_MS;
}

void conceal(Speaker& sp)
{
    if (opus_decode(sp.decoder, nullptr, 0, s_pcm, XRR_VOICE_FRAME_SAMPLES, 0) != int(XRR_VOICE_FRAME_SAMPLES))
        memset(s_pcm, 0, sizeof(s_pcm));
}

s32 find_seq(const Speaker& sp, u16 seq)
{
    for (u32 index = 0; index <= REORDER_WINDOW; ++index)
        if (sp.reorder[index].used && s32(index) != sp.current && sp.reorder[index].seq == seq)
            return s32(index);
    return -1;
}

s32 oldest_waiting(const Speaker& sp)
{
    s32 oldest = -1;
    for (u32 index = 0; index <= REORDER_WINDOW; ++index)
    {
        const ReorderedPacket& packet = sp.reorder[index];
        if (!packet.used || s32(index) == sp.current) continue;
        if (oldest < 0 || s16(packet.seq - sp.reorder[oldest].seq) < 0)
            oldest = s32(index);
    }
    return oldest;
}

u32 pending_frames(const Speaker& sp)
{
    u32 frames = sp.concealed_left;
    for (u32 index = 0; index <= REORDER_WINDOW; ++index)
    {
        const ReorderedPacket& packet = sp.reorder[index];
        if (!packet.used) continue;
        frames += s32(index) == sp.current ? packet.frame_count - sp.current_frame : packet.frame_count;
    }
    return frames;
}

// Into s_pcm. False when the next frame has not arrived yet.
bool decode_next_frame(Speaker& sp)
{
    for (;;)
    {
        if (sp.concealed_left)
        {
            --sp.concealed_left;
            conceal(sp);
            return true;
        }

        if (sp.current >= 0)
        {
            ReorderedPacket& packet = sp.reorder[sp.current];
            u32 offset = 0;
            for (u8 frame = 0; frame < sp.current_frame; ++frame)
                offset += packet.frame_len[frame];
            const int samples = opus_decode(sp.decoder, packet.bytes + offset, packet.frame_len[sp.current_frame],
                                            s_pcm, XRR_VOICE_FRAME_SAMPLES, 0);
            if (samples != int(XRR_VOICE_FRAME_SAMPLES))
                conceal(sp);
            if (++sp.current_frame == packet.frame_count)
            {
                // The speaker resets its encoder before the next frame after every END, and a
                // quick restart can arrive before this utterance has played out.
                if (packet.end)
                {
                    sp.ending = true;
                    opus_decoder_ctl(sp.decoder, OPUS_RESET_STATE);
                }
                packet.used = false;
                sp.current  = -1;
            }
            sp.lost_frames = 0;
            return true;
        }

        const s32 next = find_seq(sp, sp.next_seq);
        if (next >= 0)
        {
            sp.current       = next;
            sp.current_frame = 0;
            sp.gap_pending   = false;
            ++sp.next_seq;
            continue;
        }

        // Concealment only for a confirmed gap: a later packet is already here.
        const s32 later = oldest_waiting(sp);
        if (later < 0) return false;
        if (!sp.gap_pending)
        {
            sp.gap_pending = true;
            sp.gap_frame   = Device.dwFrame;
            return false;
        }
        if (sp.gap_frame == Device.dwFrame) return false;
        sp.gap_pending = false;

        // A lost packet is assumed to have carried the nominal frame count.
        if (sp.lost_frames + XRR_VOICE_FRAMES_PER_PACKET > MAX_CONCEALED_FRAMES)
        {
            opus_decoder_ctl(sp.decoder, OPUS_RESET_STATE);
            sp.lost_frames = 0;
            sp.next_seq    = sp.reorder[later].seq;
            continue;
        }
        sp.lost_frames   += XRR_VOICE_FRAMES_PER_PACKET;
        sp.concealed_left = u8(XRR_VOICE_FRAMES_PER_PACKET);
        ++sp.next_seq;
    }
}

void unqueue(Speaker& sp, ALint count)
{
    for (; count > 0; --count)
    {
        ALuint buffer = 0;
        alSourceUnqueueBuffers(sp.source, 1, &buffer);
        sp.free_buffers[sp.free_count++] = buffer;
    }
}

void queue_pcm(Speaker& sp)
{
    const ALuint buffer = sp.free_buffers[--sp.free_count];
    alBufferData(buffer, AL_FORMAT_MONO16, s_pcm, sizeof(s_pcm), XRR_VOICE_SAMPLE_RATE);
    alSourceQueueBuffers(sp.source, 1, &buffer);
}

void feed(Speaker& sp)
{
    const u32 queued = AL_BUFFER_COUNT - sp.free_count;
    // Decoded and discarded, so the decoder's state stays continuous.
    if (queued + pending_frames(sp) > sp.target_frames + BACKLOG_SLACK_FRAMES)
        decode_next_frame(sp);

    while (sp.free_count && AL_BUFFER_COUNT - sp.free_count < sp.target_frames && decode_next_frame(sp))
        queue_pcm(sp);
}

bool locate_head(Speaker& sp, XrrNetManager& net)
{
    const u16 avatar_id = net.dummies().avatar_id(sp.key);
    if (avatar_id == u16(-1)) return false;
    CObject* avatar = Level().Objects.net_Find(avatar_id);
    if (!avatar || avatar->getDestroy()) return false;

    IKinematics* kinematics = smart_cast<IKinematics*>(avatar->Visual());
    if (kinematics && (avatar->ID() != sp.bone_object || avatar->Visual() != sp.bone_visual))
    {
        sp.bone_object = avatar->ID();
        sp.bone_visual = avatar->Visual();
        sp.head_bone   = kinematics->LL_BoneID("bip01_head");
    }
    // The bound check covers a new visual allocated at the old one's address.
    if (!kinematics || sp.head_bone == BI_NONE || sp.head_bone >= kinematics->LL_BoneCount())
    {
        sp.position = avatar->Position();
        sp.position.y += HEAD_FALLBACK_HEIGHT;
        return true;
    }
    avatar->XFORM().transform_tiny(sp.position, kinematics->LL_GetTransform(sp.head_bone).c);
    return true;
}

// The emitter's volume_lerp at speed 1, as update_culling applies it to occlusion.
void occlusion_lerp(float& current, float target, float dt)
{
    const float diff = target - current;
    const float diff_abs = _abs(diff);
    if (diff_abs < EPS_S) return;
    current += (diff / diff_abs) * _min(dt, diff_abs);
}

void place_selftest_source(Speaker& sp)
{
    float gain = xrr_voice_volume() * psSoundVFactor;
    clamp(gain, 0.f, MAX_GAIN);
    alSource3f(sp.source, AL_POSITION, 0.f, 0.f, 0.f);
    alSourcef(sp.source, AL_ROLLOFF_FACTOR, 0.f);
    alSourcef(sp.source, AL_GAIN, gain);
}

void place_source(Speaker& sp, XrrNetManager& net)
{
    if (sp.key == XRR_VOICE_SELFTEST_KEY)
    {
        place_selftest_source(sp);
        return;
    }

    float gain = 0.f;
    const float range = xrr_voice_range();
    if (locate_head(sp, net))
    {
        Fvector probe = sp.position;
        if (!sp.occlusion_fresh)
        {
            sp.occlusion = sp.occlusion_target = ::Sound->get_occlusion(probe, OCCLUSION_RADIUS, sp.occluder);
            sp.occlusion_fresh = true;
            sp.occlusion_ticks = 0;
        }
        else if (++sp.occlusion_ticks % OCCLUSION_RAY_PERIOD == 0)
            sp.occlusion_target = ::Sound->get_occlusion(probe, OCCLUSION_RADIUS, sp.occluder);
        occlusion_lerp(sp.occlusion, sp.occlusion_target, Device.fTimeDelta);
        clamp(sp.occlusion, 0.f, 1.f);

        const float distance = ::Sound->listener_position().distance_to(sp.position);
        float linear = (range - distance) / (range - REFERENCE_DISTANCE);
        clamp(linear, 0.f, 1.f);
        gain = xrr_voice_volume() * psSoundVFactor * linear * sp.occlusion;
        clamp(gain, 0.f, MAX_GAIN);
    }

    alSource3f(sp.source, AL_POSITION, sp.position.x, sp.position.y, -sp.position.z);
    alSourcef(sp.source, AL_MAX_DISTANCE, range);
    alSourcef(sp.source, AL_ROLLOFF_FACTOR, psSoundRolloff);
    alSourcef(sp.source, AL_GAIN, gain);
}

void publish_talk(Speaker& sp, u32 now, bool sounding)
{
    if (sounding && sp.loudness >= XRR_VOICE_TALK_LOUDNESS)
        sp.talk_until_ms = now + TALK_HOLD_MS;
    const bool talking = s32(sp.talk_until_ms - now) > 0;
    const XrrVoiceTalk talk = !talking                     ? XRR_VTALK_NONE
                            : xrr_voice_is_muted(sp.key) ? XRR_VTALK_MUTED
                                                         : XRR_VTALK_DIRECT;
    talk_slot(sp).talk.store(u8(talk), std::memory_order_relaxed);
}

void tick_speaker(Speaker& sp, XrrNetManager& net, u32 now)
{
    if (sp.in_utterance && !sp.ending && now - sp.last_packet_ms >= XRR_VOICE_STREAM_END_MS)
        sp.ending = true;

    const bool muted   = xrr_voice_is_muted(sp.key);
    const bool audible = !muted && sp.decoder && s_generation != 0 &&
                         (sp.source || (sp.in_utterance && create_source(sp)));
    if (!audible)
    {
        if (sp.source && (sp.play_requested || sp.free_count != AL_BUFFER_COUNT))
            stop_source(sp);
        if (sp.ending)
            sp.in_utterance = false;
        publish_talk(sp, now, sp.in_utterance && muted);
        return;
    }

    if (!sp.in_utterance && !sp.play_requested && sp.free_count == AL_BUFFER_COUNT)
    {
        publish_talk(sp, now, false);
        return;
    }

    ALint processed = 0;
    alGetSourcei(sp.source, AL_BUFFERS_PROCESSED, &processed);
    unqueue(sp, processed);
    const u32 queued_before_feed = AL_BUFFER_COUNT - sp.free_count;
    if (sp.in_utterance)
    {
        feed(sp);
        place_source(sp, net);
    }

    ALint state = AL_INITIAL;
    alGetSourcei(sp.source, AL_SOURCE_STATE, &state);
    // Ran dry this tick. Stopped, it counts the fresh buffers processed too and would replay
    // from the queue's head, so only what it held before the feed goes, then the rewind.
    if (state == AL_STOPPED)
    {
        unqueue(sp, ALint(queued_before_feed));
        alSourceRewind(sp.source);
        sp.play_requested = false;
        state = AL_INITIAL;
    }

    const u32 queued = AL_BUFFER_COUNT - sp.free_count;
    // A start and a re-play after underrun both wait for the target depth.
    if (state != AL_PLAYING && queued && (queued >= sp.target_frames || sp.ending))
    {
        alSourcePlay(sp.source);
        sp.play_requested = true;
        state = AL_PLAYING;
    }

    if (sp.ending && !queued && !pending_frames(sp))
    {
        sp.in_utterance = false;
        stop_source(sp);
    }
    alGetError();

    publish_talk(sp, now, sp.in_utterance && state == AL_PLAYING);
}

void play_tick(XrrNetManager& net)
{
    sync_generation();
    s_frame_ms += (Device.fTimeDelta * 1000.f - s_frame_ms) / 16.f;
    const u32 now = Device.dwTimeContinual;

    if (!xrr_voice_enabled())
    {
        for (Speaker& sp : s_speakers)
        {
            if (!sp.key) continue;
            talk_slot(sp).talk.store(XRR_VTALK_NONE, std::memory_order_relaxed);
            sp.talk_until_ms = now;
            if (!sp.in_utterance) continue;
            if (sp.source) stop_source(sp);
            reset_stream(sp);
            sp.in_utterance = false;
            sp.stream_open  = false;
        }
        return;
    }

    for (Speaker& sp : s_speakers)
        if (sp.key)
            tick_speaker(sp, net, now);
}

} // namespace

void xrr_voice_tick(XrrHost& host)
{
    s_role_tick_frame = Device.dwFrame;
    xrr_voice_capture_tick(host);
    xrr_voice_relay_tick(host);
    play_tick(host.net);
}

void xrr_voice_tick(XrrPeer& peer)
{
    s_role_tick_frame = Device.dwFrame;
    xrr_voice_capture_tick(peer);
    play_tick(peer.net);
}

// Only the self-test slot is ticked: remote speakers need a live world to be placed.
void xrr_voice_selftest_tick(XrrNetManager& net)
{
    if (s_role_tick_frame == Device.dwFrame || !xrr_voice_selftest_running()) return;
    sync_generation();
    xrr_voice_capture_tick_selftest();
    Speaker& sp = s_speakers[SELFTEST_SLOT];
    if (sp.key)
        tick_speaker(sp, net, Device.dwTimeContinual);
}

void xrr_voice_release_selftest_speaker()
{
    Speaker& sp = s_speakers[SELFTEST_SLOT];
    if (sp.key)
        release_speaker(sp);
}

void xrr_voice_end_session()
{
    xrr_voice_capture_end_session();
    xrr_voice_relay_end_session();
    for (Speaker& sp : s_speakers)
        if (sp.key)
            release_speaker(sp);
    for (std::atomic<u64>& entry : s_muted)
        entry.store(0, std::memory_order_relaxed);
    s_create_failed = false;
}

void xrr_voice_on_peer_left(u64 netid)
{
    xrr_voice_relay_on_peer_left(netid);
    if (Speaker* sp = netid ? find_speaker(netid) : nullptr)
        release_speaker(*sp);
}

void xrr_voice_play_packet(u64 speaker_key, const XrrVoicePacket& packet)
{
    if (!xrr_voice_enabled()) return;
    Speaker* sp = claim_speaker(speaker_key);
    if (!sp) return;

    const u32  now     = Device.dwTimeContinual;
    const bool restart = !sp->stream_open || now - sp->last_packet_ms >= XRR_VOICE_STREAM_RESTART_MS;
    if (restart)
    {
        sp->stream_open  = true;
        sp->in_utterance = false;
        sp->seq_known    = false;
    }
    else if (u16(packet.seq - sp->last_arrival_seq) == 1)
    {
        // Smoothed deviation of the arrival gap from the audio the packet carries.
        const float gap      = float(now - sp->last_arrival_ms);
        const float expected = float(packet.frame_count * FRAME_MS);
        sp->jitter_ms += (_abs(gap - expected) - sp->jitter_ms) / 8.f;
    }
    sp->last_arrival_ms  = now;
    sp->last_arrival_seq = packet.seq;
    sp->last_packet_ms   = now;
    sp->loudness         = packet.loudness;

    const bool end = (packet.flags & XRR_VOICE_FLAG_END) != 0;
    if (xrr_voice_is_muted(speaker_key) || s_generation == 0 || !ensure_decoder(*sp))
    {
        sp->in_utterance = true;
        sp->ending       = end;
        return;
    }

    if (sp->seq_known && s16(packet.seq - sp->next_seq) < 0) return;
    if (!sp->in_utterance)
        begin_utterance(*sp, packet.seq);

    const s16 ahead = s16(packet.seq - sp->next_seq);
    if (ahead < 0 || find_seq(*sp, packet.seq) >= 0) return;
    if (ahead >= s16(REORDER_WINDOW))
    {
        // A burst behind a waiting head is trimmed by the backlog rule; only a lost head jumps.
        if (sp->current >= 0 || find_seq(*sp, sp->next_seq) >= 0) return;
        reset_stream(*sp);
        sp->next_seq = packet.seq;
    }
    sp->ending = false;

    ReorderedPacket* slot = nullptr;
    for (ReorderedPacket& candidate : sp->reorder)
        if (!candidate.used) { slot = &candidate; break; }
    if (!slot) return;

    slot->used        = true;
    slot->end         = end;
    slot->seq         = packet.seq;
    slot->frame_count = packet.frame_count;
    u32 offset = 0;
    for (u8 frame = 0; frame < packet.frame_count; ++frame)
    {
        memcpy(slot->bytes + offset, packet.frame_data[frame], packet.frame_len[frame]);
        slot->frame_len[frame] = packet.frame_len[frame];
        offset += packet.frame_len[frame];
    }
}

XrrVoiceTalk xrr_voice_talk_state(u64 speaker_key)
{
    if (!speaker_key) return XRR_VTALK_NONE;
    for (const TalkSlot& slot : s_talk)
        if (slot.key.load(std::memory_order_acquire) == speaker_key)
            return XrrVoiceTalk(slot.talk.load(std::memory_order_relaxed));
    return XRR_VTALK_NONE;
}

bool xrr_voice_is_muted(u64 speaker_key)
{
    if (!speaker_key) return false;
    for (const std::atomic<u64>& entry : s_muted)
        if (entry.load(std::memory_order_relaxed) == speaker_key)
            return true;
    return false;
}

void xrr_voice_set_muted(u64 speaker_key, bool muted)
{
    if (!speaker_key || xrr_voice_is_muted(speaker_key) == muted) return;
    if (!muted)
    {
        for (std::atomic<u64>& entry : s_muted)
            if (entry.load(std::memory_order_relaxed) == speaker_key)
                entry.store(0, std::memory_order_relaxed);
        restart_stream(speaker_key);
        return;
    }

    // A free entry, else the oldest mute is overwritten.
    u32 target = 0;
    for (u32 index = 0; index < MAX_MUTED; ++index)
    {
        if (!s_muted[index].load(std::memory_order_relaxed))
        {
            target = index;
            break;
        }
        if (s_mute_stamp[index] < s_mute_stamp[target])
            target = index;
    }
    if (const u64 unmuted = s_muted[target].load(std::memory_order_relaxed))
        restart_stream(unmuted);
    s_muted[target].store(speaker_key, std::memory_order_relaxed);
    s_mute_stamp[target] = ++s_mute_clock;
    restart_stream(speaker_key);
}

bool xrr_voice_enabled() { return xrr_setting(XRR_SET_VOICE_ENABLE); }

float xrr_voice_volume() { return g_xrr_voice_volume / 100.f; }

float xrr_voice_range()
{
    if (xrr_peer() && XrrMcmSync::overlay_tag(XRR_RULE_VOICE_RANGE) >= 0)
        return float(XrrMcmSync::overlay_number(XRR_RULE_VOICE_RANGE));
    return float(g_xrr_voice_range);
}
