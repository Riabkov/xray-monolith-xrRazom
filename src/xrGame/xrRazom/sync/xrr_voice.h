#pragma once

// Proximity voice chat. Every speaker's packet goes to the host, which validates it
// and forwards the received bytes to the listeners it chooses; each listener decodes
// and plays it from the speaker's avatar, or as radio when that is too quiet to hear.
// Main tick only, except the readers marked "any thread".

struct XrrHost;
struct XrrPeer;
struct XrrUp;
struct XrrDown;
class XrrNetManager;

// PLAYER_VOICE payload: u64 speaker_netid (0 = the host), u16 seq, u8 flags,
// u8 loudness, u8 interference, u8 frame_count, then frame_count × { u8 len; len bytes }
// of Opus, 48 kHz mono, 20 ms per frame.
constexpr u32 XRR_VOICE_SAMPLE_RATE        = 48000;
constexpr u32 XRR_VOICE_FRAME_SAMPLES      = 960;
constexpr u32 XRR_VOICE_FRAMES_PER_PACKET  = 2;
constexpr u32 XRR_VOICE_MAX_FRAMES         = 6;
constexpr u32 XRR_VOICE_MAX_PAYLOAD_BYTES  = 600;   // the payload, type byte excluded
constexpr u8  XRR_VOICE_FLAG_END           = 1u << 0;   // bit 1 is reserved for in-band FEC

// No packet for this long ends a speaker's utterance; one arriving after the restart
// silence starts a new stream whatever its seq.
constexpr u32 XRR_VOICE_STREAM_END_MS      = 300;
constexpr u32 XRR_VOICE_STREAM_RESTART_MS  = 1000;
// A packet that waited longer in the inbound queue is dropped, on the host and on peers.
constexpr u32 XRR_VOICE_MAX_QUEUE_AGE_MS   = 300;
// Per sender; voice is exempt from the dispatch budget.
constexpr u32 XRR_VOICE_HOST_MAX_PACKETS_PER_S = 60;

// The loudness byte: 0 below the floor, else the RMS in dBFS mapped linearly from the
// floor..0 onto 1..255.
constexpr float XRR_VOICE_LOUDNESS_FLOOR_DBFS = -60.f;
constexpr u8 xrr_voice_loudness(float dbfs)
{
    return dbfs < XRR_VOICE_LOUDNESS_FLOOR_DBFS ? u8(0)
         : dbfs >= 0.f                          ? u8(255)
         : u8(1 + int((dbfs - XRR_VOICE_LOUDNESS_FLOOR_DBFS) / -XRR_VOICE_LOUDNESS_FLOOR_DBFS * 254.f + 0.5f));
}
// A packet at least this loud shows its speaker as talking.
constexpr u8 XRR_VOICE_TALK_LOUDNESS = xrr_voice_loudness(-45.f);

// A validated packet. The frame pointers point into the parsed buffer and live only as
// long as it does.
struct XrrVoicePacket
{
    u64       speaker_netid = 0;
    u16       seq           = 0;
    u8        flags         = 0;
    u8        loudness      = 0;
    u8        interference  = 0;
    u8        frame_count   = 0;
    const u8* frame_data[XRR_VOICE_MAX_FRAMES] = {};
    u8        frame_len[XRR_VOICE_MAX_FRAMES]  = {};
};

// Speaker keys below are the avatar registry's netids (dummies()): on a peer the host is
// keyed by its own wire id, never 0. The PLAYER_VOICE handler maps a wire 0 to that key.

void xrr_voice_tick(XrrHost& host);
void xrr_voice_tick(XrrPeer& peer);
// Every XrrNetManager::update: runs a microphone self-test on a frame no role tick served
// (no session, the solo ESC menu).
void xrr_voice_selftest_tick(XrrNetManager& net);
// Session end and application exit: capture closed, every AL name and decoder freed.
void xrr_voice_end_session();
void xrr_voice_on_peer_left(u64 netid);

// The PLAYER_VOICE reader cases.
void xrr_voice_handle_packet(XrrUp& up);
void xrr_voice_handle_packet(XrrDown& down);

// payload is the packet past its type byte. False drops the packet.
bool xrr_voice_parse(const u8* payload, u32 size, XrrVoicePacket& packet);

// Host, for a peer's packet and for its own: forwards raw_packet (type byte at [0], as
// XrrUp::raw) to the chosen listeners, never back to the speaker, and plays it here
// unless the host is the speaker.
void xrr_voice_relay(XrrHost& host, const XrrVoicePacket& packet, const xr_vector<u8>& raw_packet);

// A muted speaker's packet is dropped here, so its talking state can still show muted.
void xrr_voice_play_packet(u64 speaker_key, const XrrVoicePacket& packet);

enum XrrVoiceTalk : u8
{
    XRR_VTALK_NONE   = 0,
    XRR_VTALK_DIRECT = 1,
    XRR_VTALK_RADIO  = 2,
    XRR_VTALK_MUTED  = 3,   // talking, muted by the local player
};

enum XrrVoiceMic : u8
{
    XRR_VMIC_IDLE         = 0,
    XRR_VMIC_TRANSMITTING = 1,
    XRR_VMIC_MUTED        = 2,   // open mic, muted with the talk key; nothing is sent
};

// Any thread: written on the main tick, read from the render slot and the GameThread task.
XrrVoiceTalk xrr_voice_talk_state(u64 speaker_key);
XrrVoiceMic  xrr_voice_mic_state();
bool         xrr_voice_is_muted(u64 speaker_key);

// On this machine, for the session: a leaving player stays muted if they rejoin.
void xrr_voice_set_muted(u64 speaker_key, bool muted);

// Plays this machine's microphone back to it through capture, encode and decode, at the
// listener and the voice volume; nothing is sent. Runs only while the main menu is up and
// ends by itself on a session edge, voice off, or a lost capture device. A refused start
// returns the reason's string-table id, otherwise null.
pcstr xrr_voice_selftest(bool on);
bool xrr_voice_selftest_running();

// This machine's capture and playback only: a host with voice off still relays.
bool  xrr_voice_enabled();
float xrr_voice_volume();       // 0..2
float xrr_voice_radio_volume(); // 0..1
float xrr_voice_radio_noise();  // 0..1
float xrr_voice_mic_volume();   // 0..3
// Metres the direct voice carries. A session rule: the host's value on a peer once it has arrived.
float xrr_voice_range();
// A session rule, read like the range. On: every packet reaches every live listener, and a voice
// too quiet to hear directly plays as radio. Off: only listeners within the range hear, directly.
bool  xrr_voice_radio();
// A session rule, read like the range. Off: radio interference is 0 on this machine and in
// every packet it hears.
bool  xrr_voice_interference();
// From every EMISSION the host sends (host) or receives (peer); each carries the current state.
void  xrr_voice_set_emission(bool psi_storm, bool active);
// "" = the system default capture device.
pcstr xrr_voice_device_name();
// In the console's encoding, as xrr_voice_device stores them; OpenAL's are UTF-8.
void  xrr_voice_capture_device_names(xr_vector<xr_string>& names);
