# Voice chat: proximity voice, radio, interference, push-to-talk, open mic, talker icons

How a player's voice reaches the others: capture, noise suppression and encoding on the speaker,
the one wire message, the host's check and relay, and playback on each listener from the speaker's
avatar or as radio, with interference on the radio; then the voice modes, the talk key and the mic
toggle, the talker icons, the mouth movement, `/mute`, the settings and the lifecycle hooks.
The design is [xrr_proximity_voice_chat.md](../designs/features/xrr_proximity_voice_chat.md). The
sound core it builds on is [sound.md](../engine/sound.md); frame threading is
[threads-timing.md](../engine/threads-timing.md).

**Status: proximity voice, push-to-talk, open mic, noise suppression, the talker icons, the
mouth and the radio path are built and run in-game with a host and one peer.** The three-player
relay has not been run; failure paths a normal run does not reach, and the CPU cost, keep their †.
The radio path's individual gates are not recorded as passed, so its claims keep their †. The
radio chain's present levels ([Radio](#radio)) and the interference
([Interference](#interference)) are type-checked only, never built or run: all of it is †.

Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise. Engine files are under
`src/xrGame/` and `src/xrSound/`. Lua scripts are in `xrRazom/gamedata/scripts/`.

**In short:** while the talk key is held, or with open mic while a speech gate is open, the
speaker's main tick drains the microphone, runs RNNoise over it, encodes 20 ms Opus frames and
sends them unreliably as `PLAYER_VOICE`, two frames to a packet at normal frame rates. The host checks that the packet is well formed and really from its claimed speaker,
caps each sender's rate, and forwards the received bytes to every live player (with the `voice_radio`
rule off, only to those whose avatar is within the voice range), playing it itself too. Each
listener decodes the speaker's stream into a queued OpenAL source of its own, placed at the
speaker's head, with the same distance falloff, occlusion and reverb as an NPC line; when that
direct voice is too quiet to understand, it crossfades to a second source at the listener that
carries the same speech through a radio filter. In a radiation field, near an electric anomaly or
during an emission that radio hisses, crackles and drops out, from either end of the link. The
speaker's mouth moves while they talk.
Everything runs
on the main tick. The talker icons read an atomic per-speaker state the tick writes.

## Contents

- [Code and engine hooks](#code-and-engine-hooks)
- [The wire](#the-wire)
- [Capture and sending](#capture-and-sending)
- [Noise suppression and the open-mic gate](#noise-suppression-and-the-open-mic-gate)
- [Host: check and relay](#host-check-and-relay)
- [Dispatch](#dispatch)
- [Playback](#playback)
- [Position, gain, occlusion and reverb](#position-gain-occlusion-and-reverb)
- [Radio](#radio)
- [Interference](#interference)
- [Threading](#threading)
- [AL sources and the device generation](#al-sources-and-the-device-generation)
- [The transmit rules](#the-transmit-rules)
- [Mic toggle](#mic-toggle)
- [Talker state and the icons](#talker-state-and-the-icons)
- [Mouth movement](#mouth-movement)
- [Mute](#mute)
- [Microphone self-test](#microphone-self-test)
- [Settings](#settings)
- [Lifecycle](#lifecycle)
- [Where the code differs from the design](#where-the-code-differs-from-the-design)
- [Known gaps](#known-gaps)

## Code and engine hooks

| File | Owns |
|---|---|
| `sync/xrr_voice.h` | Wire constants, the loudness scale (`xrr_voice_loudness`) and talking threshold, `XrrVoicePacket`, the tick, lifecycle hooks, the talker and mic state readers, mute, settings readers |
| `sync/xrr_voice_detail.h` | The module's internal split: the capture and relay halves `xrr_voice_play.cpp` calls |
| `sync/xrr_voice_capture.cpp` | Capture device, PCM ring, the denoiser and the open-mic gate (`process_frame`), encoder, loudness, the talk key latch, the mic toggle, the transmit reason, the self-test switch, the writer (`send_packet`) |
| `sync/xrr_voice_relay.cpp` | `xrr_voice_parse`, the reader cases `xrr_voice_handle_packet`, the host's rate cap and `xrr_voice_relay`, the forward counters |
| `sync/xrr_voice_play.cpp` | Per-speaker decoder, reorder buffer, the direct and radio outputs (AL source and buffers each), gain, the path choice and crossfade, talker state, mute, the session-rule readers; owns `xrr_voice_tick` and the lifecycle hooks |
| `sync/xrr_voice_radio.h` / `.cpp` | The radio chain and its tuning constants: band-pass, soft clip, hiss, squelch, and what interference does to them (`xrr_voice_radio_process`) |
| `sync/xrr_voice_interference.cpp` | This machine's interference level (the zone pass, `xrr_voice_interference_tick`), the emission latch (`xrr_voice_set_emission`), the `voice_interference` rule reader |
| `ui/xrr_voice_icon.cpp` | `XrrVoiceIcon`, the self-updating icon, and the glyph table `xrr_voice_talk_glyph` |
| `src/3rd party/opus/` | libopus 1.5.2, vendored ([upstream-divergence.md](../engine/upstream-divergence.md) R9) |
| `src/3rd party/rnnoise/` | RNNoise 0.2 with its built-in model, vendored (R11); xrRazom includes only `<rnnoise.h>` |

Hooks outside the module:

| Site | Call |
|---|---|
| `XrrNetManager::run_host_frame_polls` / `run_peer_frame_polls` | `xrr_voice_tick(host)` / `xrr_voice_tick(peer)` |
| `XrrNetManager::update`, every frame | `xrr_voice_selftest_tick(*this)` ([Microphone self-test](#microphone-self-test)) |
| `xrr_register_console_commands` (`core/xrr_console_commands.cpp`) | `xrr_voice_selftest` (`CCC_XrrVoiceSelftest`) → `xrr_voice_selftest(on)` |
| `XrrNetManager::reset_session_modules` | `xrr_voice_end_session` |
| `XrrNetManager::release_player_dummy` | `xrr_voice_on_peer_left(netid)`, both roles |
| `xrr_net_global_shutdown` (`net/xrr_net_init.cpp`) | `xrr_voice_end_session` |
| `xrr_dispatch_player_sync_up` / `_down` (`net/xrr_rpc_player_sync.cpp`) | `xrr_voice_handle_packet` |
| `XrrRpcDispatcher::dispatch_pending` (`net/xrr_net_rpc.cpp`) | the budget-exempt voice pass ([Dispatch](#dispatch)) |
| `CLevel::IR_OnKeyboardPress` / `IR_OnKeyboardRelease` (`Level_input.cpp`) | `xrr_voice_ptt(down)`, declared in `bridge/xrr_bridge_player.h` |
| `xrr_render_nameplates` (`ui/xrr_nameplates.cpp`) | collects the nameplate markers; `xrr_render_hud` (`ui/xrr_tag_render.cpp`) draws them with `xrr_render_nameplate_voice` |
| `xrr_chat_send` (`sync/xrr_chat.cpp`) | `/mute` and `/unmute` |
| `xrr_world_send_emission_psy` (host) and `handle_emission` (peer, also for `EMISSION_SYNC_WITH`), `net/xrr_rpc_world.cpp` | `xrr_voice_set_emission(is_psy, active)` ([Interference](#interference)) |
| `xrr_script_register` (`net/xrr_net_script.cpp`) | `xrr_voice_icon_script_register` |

The sound core gained what a foreign owner of AL sources needs: nine sources left free, a device
generation counter and the reverb slot accessor (row E14 of
[upstream-divergence.md](../engine/upstream-divergence.md), mechanism in [sound.md](../engine/sound.md)).
The bind `kXRR_VOICE_PTT` (`xr_level_controller.h` / `.cpp`) is row E11.

## The wire

One row in `net/xrr_msg_table.h`, beside chat:

```
XRR_MSG( PLAYER_VOICE, 0, ANY, NONE, LEVEL, "PLAYER_VOICE" )
```

Reach `NONE`: the host never fans it out by reach; `xrr_voice_relay` picks each listener. The row
changes the HELLO message-table fingerprint ([code_architecture.md](code_architecture.md#the-message-table)).

| Field | Type | Meaning |
|---|---|---|
| `speaker_netid` | u64 | The peer's own netid (`get_my_snetid`); 0 from the host |
| `seq` | u16 | Per sending machine, from 0 at session start, wraps; not reset between transmissions |
| `flags` | u8 | bit 0 `XRR_VOICE_FLAG_END`, the last packet of a transmission; bit 1 reserved for in-band FEC, never set |
| `loudness` | u8 | RMS of the packet's PCM: 0 below −60 dBFS (`XRR_VOICE_LOUDNESS_FLOOR_DBFS`), else −60..0 dBFS mapped linearly onto 1..255 (`xrr_voice_loudness`) |
| `interference` | u8 | The speaker's own interference level at the send, 0..1 mapped onto 0..255 ([Interference](#interference)); 0 from a self-test and with the `voice_interference` rule off |
| `frame_count` | u8 | 1..6 |
| `frame_count ×` `{ u8 len; u8 data[len] }` | | Opus, 48 kHz mono, 20 ms (960 samples) a frame |

`xrr_voice_parse` takes the payload past the type byte and refuses one over
`XRR_VOICE_MAX_PAYLOAD_BYTES` (600, type byte excluded), a short header, a `frame_count` outside 1..6,
a zero or overrunning `len`, and bytes left over after the last frame. A frame is at most 96 bytes
(`MAX_FRAME_BYTES`: six frames with their length bytes and the 14-byte header fit 600).

| Constant (`xrr_voice.h`) | Value | Use |
|---|---|---|
| `XRR_VOICE_FRAMES_PER_PACKET` | 2 | Frames pending before a send; a lost packet is assumed to have carried this many |
| `XRR_VOICE_MAX_FRAMES` | 6 | Frames in one packet |
| `XRR_VOICE_STREAM_END_MS` | 300 | No packet this long ends the speaker's utterance |
| `XRR_VOICE_STREAM_RESTART_MS` | 1000 | A packet after this much silence starts a new stream whatever its `seq` |
| `XRR_VOICE_MAX_QUEUE_AGE_MS` | 300 | Older inbound packets are dropped, host and peers |
| `XRR_VOICE_HOST_MAX_PACKETS_PER_S` | 60 | The host's cap per sender |

## Capture and sending

`xrr_voice_capture_tick` runs first in each voice tick.

- **Device.** Opened on the first tick that wants to transmit, with
  `alcCaptureOpenDevice(name, 48000, AL_FORMAT_MONO16, 48000)`, so OpenAL holds up to one second.
  `name` is the `xrr_voice_device` setting resolved against `ALC_CAPTURE_DEVICE_SPECIFIER` in its
  display form (`display_name`); an empty setting, or a name no longer listed (logged), opens the
  default device. A failed open logs once and retries every 2 s while the key is held (with open
  mic, while it is armed). The device stays open between transmissions and closes at session end,
  when a self-test stops, when the setting changes, or when
  `ALC_CONNECTED` reads false (logged; reopened after 2 s by the next transmission). †
- **Encoder.** Created by `ensure_encoder` on the first tick that wants to transmit, before the
  device is opened, and kept until session end: `OPUS_APPLICATION_VOIP`, 24 kbit/s, constrained VBR,
  complexity 5, DTX and in-band FEC off. A failed `opus_encoder_create` logs once and is not retried
  that session: the machine never opens the microphone or transmits, and still hears. A frame
  `opus_encode` fails on is skipped. †
- **A transmission** starts with `alcCaptureStart`, an encoder reset and the discard of whatever the
  device already held. Each tick drains the available samples into the PCM ring and passes every
  complete 960-sample frame through `process_frame`: RNNoise, the mic gain, and the encoder
  ([Noise suppression and the open-mic gate](#noise-suppression-and-the-open-mic-gate)).
- **The per-tick cap.** `drain` reads at most enough to fill the ring to six frames
  (`MAX_DRAIN_FRAMES`, 120 ms); the rest stays in OpenAL's capture buffer for the next tick. A tick
  therefore processes at most six Opus frames and twelve RNNoise frames, and a backlog under the
  stall limit shrinks by 120 ms minus the tick's length each tick. That keeps up down to about
  8 fps (ticks up to 120 ms); below it the backlog grows until the stall rule discards it. †
- **A stall** is a tick more than 250 ms after the last one, or more than 250 ms waiting in the
  capture buffer: everything captured is discarded instead, and the denoiser and the gate are
  reset. A capped catch-up never reaches that limit above the fps floor, since after one capped
  tick at most 130 ms remain. A stall while an open-mic gate is open first sends the pending frames
  (or one frame of silence) with `XRR_VOICE_FLAG_END`, so the listener resets its decoder before
  the encoder reset that the next opening does. A talk-key transmission carries on through a stall
  with its encoder unreset, and the listener sees lost frames. †
- **Packets.** When two or more frames are pending at the end of the tick they go out as one
  packet; a seventh frame in one tick first flushes a packet of six. So a packet carries two frames
  at normal frame rates and more after a slow tick.
- **Stopping** drains the rest (one capped read: after a hitch, the backlog beyond it is dropped), calls `alcCaptureStop`, pads the partial frame with silence and sends
  it with `XRR_VOICE_FLAG_END`, so the last packet always carries at least one frame. A lost device
  skips the drain and still sends the END packet. An open-mic transmission whose gate is closed has
  already ended its utterance, so stopping it sends nothing.
- **Sending.** A peer sends with `xrr_send_unreliable` to the host. `XrrRpcDispatcher::send_unreliable`
  sends a `PLAYER_VOICE` with `k_nSteamNetworkingSend_UnreliableNoNagle` whatever the caller asks.
  The host's own packet never touches the network: `send_packet` writes it with its type byte,
  parses it back and hands it to `xrr_voice_relay`, which is not rate-capped for the host.

## Noise suppression and the open-mic gate

`process_frame` (`xrr_voice_capture.cpp`) takes each captured 20 ms frame through, in this order:

1. **RNNoise**, `rnnoise_process_frame`, on the two 480-sample halves in turn, at the captured level
   (floats on the 16-bit scale). Each half yields a speech probability. It runs when
   `xrr_voice_denoise` is on, or when the transmission is gated; with denoise off and a gate, its
   output is thrown away and only the probability is used.
2. **Mic gain** (`xrr_voice_mic_volume`) on the denoised samples, or on the raw ones with denoise
   off, then saturation to 16 bits. The gain comes after RNNoise so the model sees the level it
   was trained on and a boost does not clip what it has to analyse; only the final 16-bit write
   clips.
3. **Encode** (`encode_frame`): loudness sum and `opus_encode`, as before. In a gated transmission
   only while the gate is open.

**The denoiser** (`DenoiseState`, `rnnoise_create(NULL)`, the built-in model) is created on the
first frame that needs it and freed when the capture device closes, at session end and at
application exit (`xrr_voice_capture_end_session`, through the same exit path as the
encoder). It is reset in place (`rnnoise_init`) wherever the pending audio is cleared
(`clear_pending`: a transmission's start and end, a stall), so its overlap memory never carries
audio across a gap. RNNoise's output lags its input by 10 ms; the first output after a reset is
the window fading in from silence and is kept, which keeps the 960-sample framing. A creation
failure logs once and is not retried that session: audio passes through unfiltered, and an open
mic, having no probability, never opens its gate. †

**The gate** (`update_gate`) runs only in a gated transmission: open mic, or a self-test with
`xrr_voice_mode open`, so the test sounds as the others would hear it. Per 10 ms half:

- It opens when the probability is above the open threshold on two consecutive halves
  (`GATE_OPEN_FRAMES`).
- It closes once the probability has been below the close threshold for 40 consecutive halves, a
  400 ms hangover (`GATE_HANGOVER_FRAMES`). A value between the two thresholds keeps it as it is.
- **Sensitivity.** The player's `xrr_voice_sensitivity` (0..100) sets both thresholds, read on every
  half, so a slider moved mid-utterance applies at once: open = `GATE_OPEN_PROBABILITY` (0.6) +
  `GATE_OPEN_SPAN` (0.3) × (50 − sensitivity) / 50, close = open × `GATE_CLOSE_RATIO` (0.5). That is
  0.9 / 0.45 at 0, exactly 0.6 / 0.3 at the default 50, and 0.3 / 0.15 at 100; open always stays
  twice close and both stay inside 0..1. Since RNNoise runs for every gated transmission, the
  slider works the same with denoise off. Push-to-talk has no gate, so the slider does nothing
  there; the options grey its row out unless `xrr_voice_mode` is `open`. †
- **Pre-roll.** While it is closed the last two processed frames are kept (`PREROLL_FRAMES`,
  40 ms), after the gain. The frame that opens it resets the encoder and is sent after them, so the
  first packet of an utterance carries up to three frames: the onset that tripped the gate is not
  clipped. Three frames sit inside a listener's minimum depth target (80 ms) plus its backlog slack
  of two, so the backlog rule ([Playback](#playback)) does not trim them.
- The frame on which it closes is encoded and sent at once with `XRR_VOICE_FLAG_END`; the close
  therefore lands on a 20 ms boundary. Until it opens again nothing is encoded or sent.

**Cost.** RNNoise runs only on audio actually captured: never with voice off, in push-to-talk
only while the key transmits (and not at all with denoise off), and in a self-test while it runs.
Open mic pays it for every 10 ms of the session while armed. It runs in pairs, one per complete
960-sample frame, so a tick at 60 fps runs zero, two or four RNNoise frames (1.7 on average) and
one Opus encode per pair; a catch-up tick after a hitch is capped at twelve
([Capture and sending](#capture-and-sending)). Each RNNoise frame runs the v0.2 model (two convolutions and three 384-unit GRUs, about 2.9
million multiply-adds over 1.4 MB of int8 weights) on the SSE2 int8 path, since the build sets
neither SSSE3 nor AVX2. That is estimated, not measured, at roughly 0.1–0.4 ms per frame: about
0.2–0.8 ms on a two-frame tick and up to about 1.2–4.8 ms on a capped catch-up tick. The design's 0.5 ms
gate may not hold and is owed an Optick run. †

## Host: check and relay

`xrr_voice_handle_packet(XrrUp&)`, for a peer's packet:

1. `xrr_voice_parse`; a failure is counted (`invalid`).
2. `xrr_sent_by(up, speaker_netid, "PLAYER_VOICE")`: the claimed speaker must be the sending
   connection's netid. A sender is never 0, so a peer claiming to be the host is refused too.
3. The sender must be live (`XrrPlayerManager::is_live`): a peer still joining is not relayed.
4. The rate cap: a one-second window per sender (`take_rate_slot`, `GetTickCount`); past 60 packets
   the rest of the window is dropped and counted (`capped`).
5. `xrr_voice_relay(host, packet, up.raw)`.

`xrr_voice_relay` resolves the speaker (the host's actor for netid 0, else the avatar through
`dummies().avatar_id` and `net_Find`, not being destroyed). What follows depends on the `voice_radio`
session rule (`xrr_voice_radio()`, [Settings](#settings)): †

- **On** (the default): every other player in the player manager that is not departing and
  `is_live` gets the packet, with no avatar lookup and no range test, even when the speaker does not
  resolve. The host plays it itself unless it is the speaker.
- **Off:** a speaker that does not resolve drops the packet. A listener gets it only when its avatar
  resolves within the voice range of the speaker (object positions, squared distance), and the host
  plays it only when its own actor is within that range.

Each forward is the received bytes through `xrr_relay_unreliable_to(conn, raw)` (`net/xrr_send.cpp`,
NoNagle), counted for that listener. The host never decodes to forward. The `interference` byte is
not checked: every value is a level in 0..1, and a sender can only degrade its own voice with it. A host with voice switched
off still relays. A player behind its load screen is not `is_live`, so it neither receives nor, as a
sender, is relayed. †

With `xrr_rpc_stats` on, `xrr_voice_relay_tick` prints every 5 s, when anything was counted:
`[xrRazom][RPC-voice] local:<plays> capped:<n> invalid:<n> fwd <netid>:<forwards> …`.

A peer's `xrr_voice_handle_packet(XrrDown&)` parses the packet and maps a `speaker_netid` of 0 to
`online_bulk().inbound_source_netid()`, the host's wire id under which `dummies()` keys the host's
avatar on a peer. With `voice_radio` off it drops the packet when that key has no avatar here
(`dummies().avatar_id`); with it on such a speaker is heard as radio. A wire 0 before the host's id
is known maps to key 0, which `claim_speaker` refuses. Every speaker key in playback, mute and the
talker state is that avatar-registry netid. †

## Dispatch

`XrrRpcDispatcher::dispatch_pending`, after the `JOIN_PRE_COMPLETE` pass, dispatches every
`PLAYER_VOICE` of the frame's batch ahead of the time budget, on both roles: a deferred voice packet
is a gap in speech. A packet whose transport receive time (`recv_ms`) is more than 300 ms old is
dropped instead, and counted in the RPC stats' `coalesced` column, which for this type means those
age drops, so the backlog a hitch or a load
builds up is never played or forwarded as live speech. `PLAYER_VOICE` is also an
`is_stream_sample`, so the host's drop of a discarded world's message does not report it.

## Playback

Four `Speaker` slots (`MAX_SPEAKERS`, the most remote players a lobby of five gives any machine),
claimed by speaker key on the first packet; with `voice_radio` off only for a speaker whose avatar
exists here, since both callers of `xrr_voice_play_packet` then drop a packet without one. With every slot taken, `claim_speaker`
evicts one that is not in an utterance and whose speaker has no avatar here any more
(`evict_idle_speaker`); with none such, the packet is dropped. A slot is otherwise freed when the
player leaves (`xrr_voice_on_peer_left`) or the session ends. Mute is not held in a slot
([Mute](#mute)). Each holds an Opus decoder (created on the first packet; a failure logs once and
leaves that speaker silent), a reorder buffer of four packets plus the one being decoded, and two
outputs (`Output`), direct and radio, each an AL source with 15 AL buffers of one frame each
(300 ms); the radio output is created the first time it is needed ([Radio](#radio)). The steps
below act on the output of the speaker's current path. A fifth slot past these (`SELFTEST_SLOT`) is
the [self-test](#microphone-self-test)'s alone, so it never takes or evicts a player's. †

**Arrival** (`xrr_voice_play_packet`), with voice enabled:

- A packet with no stream open, or 1 s after the last one, starts a new stream: the expected `seq`
  is forgotten.
- Between consecutive `seq`s, the arrival gap's deviation from the audio the packet carries updates
  a smoothed jitter estimate (weight 1/8).
- A muted speaker, a machine with no sound context (generation 0) or a failed decoder only keeps
  the utterance alive, which shows a muted speaker as talking; nothing is decoded.
- Older than the expected `seq`, or a duplicate: dropped. The first packet of an utterance resets
  the reorder buffer and the decoder and sets the depth target.
- Four or more ahead of the expected `seq`: dropped while the expected packet is held or being
  decoded; otherwise the expected one is taken as lost, the stream resets and jumps to this packet.

**Depth target.** At each utterance start: 80 ms + the jitter estimate + two of this machine's
smoothed frame times (weight 1/16), clamped to 80–240 ms and rounded up to whole frames. The AL
queue is the jitter buffer.

**Per tick** (`tick_speaker`): †

1. No packet for 300 ms marks the utterance as ending.
2. The direct source is created when an utterance needs one ([AL sources](#al-sources-and-the-device-generation)).
3. Processed buffers are unqueued, and the number still queued is noted.
4. **Backlog:** while the queued and pending frames exceed the target by more than two, one frame
   per tick is decoded and thrown away, which keeps the decoder state continuous and absorbs drift
   between the speaker's capture clock and this machine's output clock.
5. Frames are decoded into free buffers until the queue reaches the target.
6. The source state is read after the feed. `AL_STOPPED` means it ran dry during this tick, possibly
   between the unqueue and the queueing. A stopped OpenAL-soft source counts every queued buffer as
   processed, the fresh ones too, and `alSourcePlay` would restart it from the queue's head
   (`alSourceUnqueueBuffers` and `StartSources`, `al/source.cpp` in OpenAL-soft), so the buffers noted in step 3, all played, are unqueued and the source is
   rewound to `AL_INITIAL`, keeping the fresh ones queued.
7. The path is chosen and the gains applied ([Radio](#radio)); an ending utterance on the radio
   path with nothing left to decode queues the closing squelch, over as many ticks as it takes.
8. A source that is not playing starts once the queue reaches the target, or with whatever is
   queued once the utterance is ending. The same rule re-plays a source that underran: it waits
   for the target depth again.
9. An ending utterance with nothing queued or pending stops both outputs and reclaims their
   buffers.

A crossfade's outgoing output is unqueued in step 3 and fed in step 5 like the path's, but never
started or re-played; it is stopped when the crossfade ends (`end_fade`, at the top of the tick).

**Loss** (`decode_next_frame`). A missing `seq` is waited for while no later packet is held. Once a
later one is held, it waits one more engine frame; then the first lost packet is concealed with two
PLC frames (`opus_decode` with no data) and skipped. A second lost packet in a row, with no real
frame between, resets the decoder and jumps to the oldest held packet; audio already queued plays
on. A frame `opus_decode` fails on is replaced by a PLC frame.

**END.** Decoding the last frame of a packet flagged `XRR_VOICE_FLAG_END` marks the utterance as
ending and resets the decoder: the speaker resets its encoder before any frame after an END (a
new transmission, or the open-mic gate reopening), and a packet that follows quickly continues the
same utterance here, with no `begin_utterance` to reset it.

## Position, gain, occlusion and reverb

The direct source, each tick during an utterance (`place_source`, then `apply_gains`), whichever
path is current, since the path choice needs its level: †

- **Position:** the `bip01_head` bone of the speaker's avatar, its id cached per object and visual;
  the avatar's position + 1.6 m when the visual has no such bone. Written with the engine's z-flip.
  With no avatar the source keeps its last position and its gain is 0.
- **Occlusion:** `::Sound->get_occlusion(head, 0.2, occluder)` with a per-speaker occluder cache, as
  an emitter calls it. The first value of an utterance is taken as is; after that a new ray every
  third tick, followed at the emitter's `volume_lerp` speed of 1 per second.
- **Gain:** `AL_GAIN = xrr_voice_volume × psSoundVFactor × lin × occ × w`, clamped to 0..2
  (`MAX_GAIN`, also the source's `AL_MAX_GAIN`, set in `create_output`), where `lin = (range − dist) / (range − 2)` clamped to 0..1, `dist` is from the sound
  listener's position, and `w` is the direct output's crossfade weight: 1 on the direct path, 0 on
  the radio path, in between during a crossfade.
- **AL distance:** `AL_REFERENCE_DISTANCE` 2 m, `AL_MAX_DISTANCE` the range, `AL_ROLLOFF_FACTOR`
  `psSoundRolloff`, so OpenAL's inverse-clamped model applies on top of `lin`, as it does for an
  emitter ([sound.md](../engine/sound.md#emitter-gain)). The master volume is the listener gain
  and applies to every source. The effects volume (`psSoundVEffects`) does not apply: the voice
  has its own slider, and above 100 % it is louder than an NPC line at the same distance.
- **Doppler:** `AL_DOPPLER_FACTOR` 0 on the source and velocity zero, so a walking speaker's voice
  does not shift in pitch.
- **Reverb:** send 0 goes to `::Sound->reverb_slot()`, read when the source is created, or to
  `AL_EFFECTSLOT_NULL` without EFX.

## Radio

With the `voice_radio` rule on, a speaker whose direct voice is too quiet to understand is heard
on a second output, at the listener, through a radio filter. The listener decides per speaker; the
host only forwards ([Host: check and relay](#host-check-and-relay)). Nothing on the wire changes. †

**The direct level** (`place_source`), what the listener hears of the direct voice before any volume
setting: `d = lin × inv × occ`, with `lin` and `occ` as above and `inv = 2 / (2 + psSoundRolloff ×
(dist − 2))`, `dist` clamped to 2..range: OpenAL's inverse-clamped model with the parameters the
direct source carries. Without an avatar here (`locate_head` fails) the speaker is *not located*. †

**The path** (`choose_path`), once per tick in an utterance, not during a crossfade, not once the
closing squelch is armed, never for the self-test, and only while something is left to carry (frames queued on the path's output or still
to decode), so an utterance that has played out never switches into a lone squelch: †

- The radio path is wanted when the rule is on and the speaker is not located, or, from the direct
  path, `d < 0.12` (`RADIO_ENTER_LEVEL`); from the radio path the wish holds until `d > 0.20`
  (`RADIO_LEAVE_LEVEL`). With the rule off the direct path is wanted.
- A wish that differs from the path switches after it has held for 300 ms
  (`PATH_SWITCH_DWELL_MS`), and at once when the path's output is not playing (an utterance's
  start, an underrun), the speaker is not located, or the rule is off. So an utterance starts on
  its path, and an avatar's disappearance or the host turning the rule off does not leave 300 ms of
  silence.

**The switch** (`switch_path`). The path's output's queue is mirrored by a ring of the PCM of its
queued frames (`history`, pushed by `deliver`, popped by `unqueue`). The other output is rewound to
`AL_INITIAL`, since a source stopped in an earlier utterance counts every queued buffer as
processed, and filled with those frames (through the radio chain when it is the radio output), so it carries what the
listener has not heard yet. When the old output is playing, its `AL_SAMPLE_OFFSET`, which OpenAL
counts from the queue's head, is copied to the new one before `alSourcePlay`, so both play the same
sample within a mixer update; the new output starts at gain 0 and a 200 ms crossfade
(`CROSSFADE_MS`) moves the weight linearly from the old to the new. During it each decoded frame is
queued on both. When it ends (`end_fade`) the old output is stopped and its buffers reclaimed. When
the old output is not playing yet, the new one simply takes the queue over and the old is stopped.
A radio output that cannot be created (`create_radio_source`; logged once, then not retried until
the next device generation) leaves the speaker on the direct path. †

**The radio output** (`create_output` with `at_listener`): `AL_SOURCE_RELATIVE`, position zero,
rolloff 0, no reverb send, doppler 0, the self-test's settings. `AL_GAIN = xrr_voice_volume ×
xrr_voice_radio_volume × psSoundVFactor × w`, clamped to 0..2 like the direct gain, `w` its
crossfade weight. It is fed only while it is the path or fading out, so the chain does not run on
the direct path. †

**The chain** (`xrr_voice_radio_process`, `sync/xrr_voice_radio.cpp`), per 960-sample frame, on
every frame queued on the radio output, PLC frames included, with the frame's interference level
`level` ([Interference](#interference)); at `level` 0 it is the plain radio: †

1. The speech, scaled by `1 − SPEECH_FADE_FULL × level` and by the dropout gain, plus hiss
   (xorshift32), crackle, and the squelch burst where armed. Everything is added before the filters,
   so one filter pair band-limits it all. The hiss never drops below `DENORMAL_DITHER` (1e-6, under
   one output LSB, so the 16-bit write truncates it to 0), which keeps the filter state off
   denormals through silence and dropouts even with no hiss and no interference.
2. A high-pass and a low-pass biquad (RBJ, `FILTER_Q` 0.9, a slight peak at each edge), their
   cutoffs moved by `level` and recomputed once per frame.
3. Drive into a Padé `tanh` (flat beyond ±3), then make-up, written back to 16 bits. The clip is
   last, so the output peaks at `MAKEUP_GAIN` of full scale whatever goes in, and never saturates
   16 bits.

Every level is a named constant at the top of `xrr_voice_radio.cpp`, on the 0..1 full scale before
the filters; each `…_FULL` constant is its value at `level` 1, and the value in between is linear
(the hiss and the squelch at full Radio noise; see below the table): †

| Constant | Value | Controls |
|---|---|---|
| `LOW_CUT_HZ` / `_FULL` | 400 / 800 Hz | The high-pass cutoff: the band's lower edge |
| `HIGH_CUT_HZ` / `_FULL` | 2600 / 1700 Hz | The low-pass cutoff: the band's upper edge |
| `FILTER_Q` | 0.9 | Both biquads' Q |
| `DRIVE` | 6 | Gain into the clip: how hard speech is compressed and distorted |
| `MAKEUP_GAIN` | 0.55 | Gain after the clip; the output's peak, and with `DRIVE` the small-signal gain (3.3) |
| `HISS_LEVEL` / `_FULL` | 0.05 / 0.35 | The hiss under speech, about −31 dBFS at the output at `level` 0 and full radio noise |
| `DENORMAL_DITHER` | 1e-6 | The hiss's floor, inaudible; keeps the biquads off denormals |
| `SPEECH_FADE_FULL` | 0.5 | The fraction the speech loses at `level` 1 |
| `CRACKLE_PER_SECOND_FULL`, `CRACKLE_LEVEL` | 30 /s, 0.6 | Single-sample clicks, at `level` × that rate |
| `DROPOUT_FROM_LEVEL` | 0.2 | No dropouts at or below this `level` |
| `DROPOUT_CHANCE_FULL` | 0.12 | The chance per frame that a dropout starts, at `level` 1 |
| `DROPOUT_SHORTEST_MS` / `DROPOUT_LONGEST_MS` | 40 / 300 ms | The longest a dropout can last rises from the first to the second with `level` |
| `DROPOUT_DEPTH` | 0.08 | The speech's gain inside a dropout |
| `DROPOUT_RAMP` | 0.007 | Per sample: the dropout gain's ramp, about 3 ms |
| `INTERFERENCE_SMOOTHING` | 0.1 | Per frame: how fast `level` follows its target, a time constant of about 200 ms |
| `SQUELCH_LEVEL` | 0.4 | The squelch bursts' peak, fading linearly over each burst |
| `SQUELCH_OPEN_MS` / `SQUELCH_CLOSE_MS` | 40 / 130 ms | The opening and the closing burst |

**Radio noise.** The listener's `xrr_voice_radio_noise` (0..100 %, `noise_scale` 0..1, passed by
`queue_on` and read every frame, so a slider moved mid-utterance applies from the next frame) scales
the radio's own noise and nothing interference adds:

- the squelch: `SQUELCH_LEVEL × noise_scale`, both bursts;
- the hiss: `HISS_LEVEL × noise_scale + (HISS_LEVEL_FULL − HISS_LEVEL) × level`, so only the
  baseline at `level` 0 is scaled and the hiss interference adds above it stays whole;
- unscaled: crackle, dropouts, the band's narrowing and the speech fade.

At 0 the plain radio is band-passed, driven speech with no hiss and no squelch. The closing tail
still queues its seven frames, then silent (dither only, or interference's hiss), so `close_radio`,
`radio_closing` and the talker hold run exactly as at any other setting. †

The state (`XrrVoiceRadio`: two biquads, the noise seed, the squelch counters, the smoothed level,
the dropout counter and gain) is per speaker and reset (`xrr_voice_radio_begin`) whenever the radio
output starts carrying audio: on a switch to radio, and on the first frame after a closing squelch.
The reset arms the opening squelch, which starts at the copied play offset, so it is heard where
the radio becomes audible, and clears any dropout; the first frame after it takes its level as is.

**The closing squelch** (`close_radio`). When an utterance on the radio path ends and nothing is
left to decode (after the END frame, or after the 300 ms timeout), the closing burst is armed once
(`xrr_voice_radio_arm_close`, `radio_closing`) and silent frames go through the chain behind the last
speech frame until the burst is spent: seven frames for 130 ms. They are queued only while the
radio output holds fewer than the depth target, so over several ticks as the queue plays down; a
quick re-key then finds no more queued than the target and is not delayed behind the whole tail, and
the backlog rule does not trim its onset. The chain stays open (`radio_open`) until the last one is
queued, so none of them reopens it with an opening burst. An ending utterance whose last packet is
1 s old or more (`XRR_VOICE_STREAM_RESTART_MS`; the tick did not run through a load, a transition or
a long hitch) is stopped in `tick_speaker` with whatever is left, so no stray squelch plays after
the world resumes; a normal end and its tail drain in well under that. † Once it is armed the path no
longer switches, until the output stops. A packet that continues the utterance (`cancel_close`, ahead
of the feed) drops the tail not yet queued and opens the chain anew with its own opening squelch,
but only on the radio path (`queue_on`): a radio output fading out gets the frames through the chain
with no new squelch. A switch from radio to direct fades out without a closing squelch. †

**Cost.** Per sample two biquads, one or two noise draws (one more while interference is above 0,
one during a squelch), the dropout ramp and a rational clip, over 960 samples, on the main tick;
per frame two sets of biquad coefficients (a `cos` and a `sin` each). A switch to radio runs the
chain over the up to 15 queued frames at once. No allocation. †

## Interference

Each machine computes its own player's interference level, 0..1, four times a second; the speaker
stamps it into each packet, and a listener applies the larger of its own level and the packet's to
that speaker's radio chain. The direct voice is never affected. †

**The level** (`xrr_voice_interference_tick`, `sync/xrr_voice_interference.cpp`), from both role
ticks ahead of capture, every 250 ms (`PASS_PERIOD_MS`): 0 with the `voice_interference` rule off;
1 while an emission or a psi-storm is latched; otherwise the larger of a radiation and an electric
term from one stateless pass (`zone_level`), clamped to 1. No actor, or an actor being destroyed,
gives 0. Nothing is held between passes: the object list is cleared at the end of each, so no
`CObject*` outlives it into a level change. †

- **Zones:** `Level().ObjectSpace.GetNearest(list, actor position, 15 m, nullptr)`, then every object
  whose `cast_custom_zone()` is a `CCustomZone`, not being destroyed, enabled (`IsEnabled`, so not
  `eZoneStateDisabled`), with a collision form. `CalcDistanceTo` gives the distance to the zone's
  nearest shape and that shape's radius.
- **Radiation:** `scale` is the actor's `GetZoneMaxPower(infl_rad)` (`radio_zone_max_power`, 0.055
  in vanilla). The ground term is `GetInjuriousMaterialDamage() / scale`, the HUD's radiation scale
  for it, taken only while the actor is alive and not in a vehicle; each zone with
  `eHitTypeRadiation` gives `Power(distance, radius) / scale`, the same divisor, where the HUD
  (`CUIHudStatesWnd::UpdateZones`) shows zone power undivided. The larger counts. A field whose
  bounding sphere reaches the player is found however far its centre is.
- **Electric:** `1 − distance / 15` to the nearest zone with `eHitTypeShock`.
- **Emission:** two flags, surge and psi-storm (`xrr_voice_set_emission`), set from every `EMISSION`
  the host sends (`xrr_world_send_emission_psy`) and every `EMISSION` or `EMISSION_SYNC_WITH` a peer
  applies (`handle_emission`). Each such message carries the manager's whole state, not only an edge:
  the host's `sched_host_push` (`xrr_patch_weather.script`) sends it on the first 1 Hz manager update
  of a session and of every Lua VM, since `_sched_sent` starts empty, so a save loaded mid-emission
  sets the host's flag within a second of hosting. A joining peer gets it in its join sync
  (`XrrPlayerManager::sync_join_all`), which runs again after every transition and host save load
  (`clear_ready`), so an emission that ends while a peer loads does not stay latched there. A
  psi-storm's end leaves a running surge set. Both clear at session end
  (`xrr_voice_interference_end_session`). The peer takes the host's end: its own afterglow, which
  its local timer plays out, does not hold the flag.

**Stamping.** `send_packet` writes `xrr_voice_own_interference()` × 255, rounded; a self-test packet
carries 0. The level is the raw pass value: smoothing happens at the listener.

**Applying.** `queue_on` gives each radio frame the target `max(own level, the speaker's newest
packet byte / 255)`, or 0 when this machine reads the rule off, whatever the packet carries. The chain
smooths the target per frame (`INTERFERENCE_SMOOTHING`, about 200 ms), so the effect fades out within
about a second of leaving a field: up to 250 ms until the next pass, then the smoothing. The first
frame after a chain reset takes the target as is, so an utterance during an emission starts degraded
rather than ramping in. As the smoothed level rises: †

- the hiss rises by `HISS_LEVEL_FULL − HISS_LEVEL` over the listener's Radio-noise-scaled
  baseline (from `HISS_LEVEL` to `HISS_LEVEL_FULL` at full Radio noise) and crackle appears;
- the band narrows from 400–2600 Hz to 800–1700 Hz;
- the speech itself falls by up to half;
- above 0.2, dropouts: at the start of a frame with no dropout running, one starts with a chance
  rising to 0.12 per frame at full level, lasting a random time up to a cap that rises with the
  level to 300 ms; the speech, not the hiss, ramps down to 0.08 for it, so the static carries on
  through the gap. At full level about half the time is dropped out.

The level and every random draw come from the per-speaker xorshift state; nothing allocates. A
frame reaches the radio chain once only: `history` holds the dry PCM, a switch to radio replays it
through a chain the switch has just reset, and the radio output's own processed frames are never
replayed, so a path switch does not re-randomise anything already heard. †

**Not built:** the radio icon's flicker with the level ([the design](../designs/features/xrr_proximity_voice_chat.md)
§4.5): the icon shows the radio glyph as before.

## Threading

Everything runs on the main tick: `xrr_voice_tick` is a frame poll of `XrrNetManager::update`,
called from `CLevel::OnFrame` inside `FrameMove`; `xrr_voice_selftest_tick` runs at the end of the
same `update`, which `CMainMenu::OnFrame` (also in `seqFrame`) drives when no level is framed. The sound update runs on the `GameThread` worker
after `FrameMove` and is joined before the next frame (or on the main thread's `seqFrame` with
`mt_sound` off), so the voice module's `al*` calls and its `get_occlusion` rays never overlap the
emitter update, and a device switch from that update lands between two voice ticks. OpenAL-soft's
own mixer and capture threads are internal to it. No thread is added.

The state read from other threads is atomic: per speaker slot the key and the talk state
(`TalkSlot`), the mute table's netids, and the local mic state. A slot's talk value is cleared
before its key is released, and keys are stored with release and loaded with acquire, so a reader
that sees a new owner's key never reads the previous owner's state. `xrr_voice_talk_state`, `xrr_voice_is_muted` and
`xrr_voice_mic_state` read them from the render pass and from wherever a UI window updates.

## AL sources and the device generation

The voice module owns its sources and buffers in xrSound's context. The engine leaves nine sources
free for it: a direct and a radio source for each of four remote speakers, and the self-test's.
`create_output` makes
one source and 15 buffers; if `alGenSources` or `alGenBuffers` fails it logs, and `create_source`
(direct) or `create_radio_source` stops trying until the next device generation (`s_create_failed`,
`s_radio_create_failed`, apart, so a failed radio source never blocks a direct one). †

`::Sound->device_generation()` moves whenever the context is replaced, and every AL name made in
the old one dies with it. `sync_generation`, at the start of each playback tick, forgets every
source and buffer name without deleting them (logged once when any were held) and clears the
failure flags, and puts every speaker back on the direct path with no crossfade. A speaker in the
middle of an utterance gets a new direct source on the same tick, and a new radio source when the
path choice wants one, at once since nothing plays; its decoder, reorder buffer and talker state
survive, so speech continues after a device switch.
`delete_al` deletes names only while the generation is unchanged and a context is current. The
radio half of this is †.

At generation 0 (`-nosound`, or a failed sound init) nothing is decoded or played. Capture opens
its own device and does not need the context, so such a machine can still talk. †

## The transmit rules

One key, `kXRR_VOICE_PTT`, serves both voice modes (`xrr_voice_mode`, [Settings](#settings)). In
push-to-talk, `xrr_voice_ptt(down)` sets or clears a latch, `s_ptt_down` (`xrr_voice_capture.cpp`),
from the key edges; in open mic it leaves the latch clear and a press toggles the mute
([Mic toggle](#mic-toggle)). The press edge sits in
`CLevel::IR_OnKeyboardPress` below the text-field divert and above the `level_input` functors and
the UI receivers, with no `return`; it acts only in a session with voice enabled. The
release edge is the first line of `CLevel::IR_OnKeyboardRelease`, above its `bReady` test. Mouse
buttons reach the same function through `CLevel::IR_OnMousePress`. The talk key ships unbound.

Each tick `transmit_reason` names why the microphone is open: `TALK_KEY`, `OPEN_MIC`, `SELFTEST`
(which outranks both) or `NONE`; the running transmission keeps its reason in `s_reason`, and a
change of reason first finishes the old transmission through its own route, so no frame of one
reaches the other's listeners. With `xrr_voice_mode open` the reason is `OPEN_MIC` whenever the
rules below allow a transmission; with `ptt` it is `TALK_KEY` while the latch is set. An `OPEN_MIC` transmission keeps capture running (the device open and started) for
as long as it lasts and sends only what the gate passes
([Noise suppression and the open-mic gate](#noise-suppression-and-the-open-mic-gate)), so with
open mic the microphone is live for the whole session whenever a world is live, voice is on, the
player is alive and not typing or in the main menu, the mic is not toggled off, and (on a host) a
peer is connected. `wants_to_transmit` reconciles every role tick, a self-test running or not:

- The latch clears when neither binding of `kXRR_VOICE_PTT` (`get_action_dik(action, 0)` and `1`) is
  physically down (`iGetAsyncKeyState`, mouse buttons included), so a swallowed release stops the
  transmission within a tick.
- Transmission needs a session, voice enabled, a local actor that is not `AlreadyDie()`, no active
  main menu, and no text field with the keyboard (`IsTextInputFocused`). A missing or dead actor,
  the main menu and a focused text field also clear the latch: a key held through them transmits
  again only when pressed again, so a dead player's held key does not resume on its own after a
  respawn or a revive. The same three stop open mic; it resumes by itself once they pass.
- The mic toggle ([Mic toggle](#mic-toggle)) blocks open mic; push-to-talk never sees it set.
- Open mic never sets the latch, so a key held through a switch to push-to-talk transmits only
  once pressed again. A latch left set by a switch to open mic is ignored there and clears on release.
- A host also needs at least one peer in its player manager (`peers()`), so a host alone never
  opens the microphone or encodes. A peer always has the host.
- A failed encoder blocks transmission for the session ([Capture and sending](#capture-and-sending)).
- A keyboard press made while a text field has the keyboard is diverted to the UI and never sets the
  latch, so typing the talk key's letter in chat sends nothing.
- Inventory, PDA and dialogs do not block. A downed player is alive and talks; a dead one does not
  talk and still hears.

## Mic toggle

In open mic, a press of the talk key flips `s_mic_muted` (`xrr_voice_ptt`, `xrr_voice_capture.cpp`,
logged as `[xrRazom][voice] microphone muted` / `unmuted`), only in a session with voice enabled.
The press edge is below the text-field divert, so it works while dead or in a dialog and a press
typed into a text field never reaches it.

- While set, `wants_to_transmit` returns false: a running open-mic transmission ends with its END
  packet on the next tick and capture stops.
- It exists only in open mic: `capture_tick` clears it on every tick in push-to-talk, where the
  key cannot unset it. Switching back to open mic starts unmuted.
- The self-test ignores it.
- It lasts the session: `xrr_voice_capture_end_session` clears it.
- The local mic state reads `XRR_VMIC_MUTED` while it is set and voice is on, ahead of
  `XRR_VMIC_TRANSMITTING`.

## Talker state and the icons

**Talker state** (`publish_talk`), per speaker: talking while the source plays in an utterance (for a
muted speaker, while the utterance lasts) and the newest packet's `loudness` is at least
`XRR_VOICE_TALK_LOUDNESS`, −45 dBFS on the wire scale (65), held 150 ms after. An unmuted speaker
that cannot be played (no sound context, a failed decoder, no AL source) reads not talking. The value is `XRR_VTALK_MUTED` for a muted speaker, else
`XRR_VTALK_RADIO` while the speaker's path is radio (from the switch, so during a crossfade the
incoming path shows) and `XRR_VTALK_DIRECT` otherwise. With voice off every speaker reads
`XRR_VTALK_NONE`. The local mic (`mic_state`, `xrr_voice_capture.cpp`) reads `XRR_VMIC_MUTED`
while the mic toggle is on, else `XRR_VMIC_TRANSMITTING` during a talk-key transmission or while
an open mic's gate is open, never during a self-test. The radio state is †.

**`XrrVoiceIcon`** (`ui/xrr_voice_icon.cpp`) is a `CUIStatic` subclass exported to Lua with
`SetPeer(netid_string)` and `SetSelf()`. Its `Update()` reads the state and switches its texture
and tint; it hides by switching the texture off, never with `Show(false)`, since a hidden window's
`Update` is skipped. It is auto-delete, so the window it is attached to owns it. No Lua runs per
frame.

**Party panel** (`xrr_peer_hud.script`, [coop_ui.md](coop_ui.md#the-party-panel)):

- `UIPeerList:InitControls` attaches one icon to each slot's `base`, placed by `talker_rect`. On a
  slot whose role marker and portrait both have an area (vanilla's) it is 1.5 times the marker's
  size, left of the marker at the portrait's top edge. On a slot lacking either (a slimmed HUD
  restyle) it sits `GAP_PX` outside the slot's left edge, as high as the slot's visible extent and
  square in pixels †. The visible extent (`slot_extent`) spans the shown pieces with an area, so a
  restyle that shrinks `background` or zero-sizes the portrait does not shrink it.
- `UIPeerList:Repaint` binds it by netid from `XrrPlayers():GetPeerNetidAt(i)` only when the slot's
  player changed, and unbinds the unused slots; an index would name another player after someone
  leaves.
- One more icon in self mode, a child of the panel's `dialog`, sits under the bottom slot in the
  icons' column, at the slot talker's size, and shows the local mic. It is as far below the bottom
  slot's visible extent as the talker icon is below its top; on the slimmed layout that leaves no
  gap †. Being the dialog's child, it shows with no slot shown. `Repaint` sets its visibility from the session and the
  main HUD before the `xrr_show_players_hp` early return, so that option does not hide it. The
  window is shown whenever the HUD is, and the glyph alone follows the state, so a muted mic stays
  visible while nothing is sent.
- Slots exist only for players whose avatar exists here, and on the host the panel exists only once
  a peer does (`refresh_party`).

**Nameplate marker:** `xrr_render_nameplates` collects, for each nameplate it draws, a square one
text line high a quarter line left of the nick, showing the muted glyph for as long as that player
is muted and the talk glyph otherwise. `xrr_render_nameplate_voice` draws the collected squares from
`xrr_render_hud`, in the UI phase, so they do not land under ReShade or in a scope's second
viewport. Nameplate rules apply: no marker with nameplates off or for a dead avatar.

| Glyph | Texture id | Tint | Shown for |
|---|---|---|---|
| Speaker | `ui_xrr_voice_speaker` | white | `XRR_VTALK_DIRECT` |
| Radio | `ui_xrr_voice_radio` | `0xffffe060`, the chat's nick amber | `XRR_VTALK_RADIO` |
| Crossed speaker | `ui_xrr_voice_speaker_muted` | `0xff6e6e6e`, the panel's dead tint | `XRR_VTALK_MUTED`; on the nameplate, any muted player |
| Microphone | `ui_xrr_voice_mic` | `0xff60e060` | the local mic transmitting |
| Microphone, red | `ui_xrr_voice_mic` | `0xffe04040` | the local mic toggled off (`XRR_VMIC_MUTED`) |

The four ids (`configs/ui/textures_descr/ui_xrrazom.xml`, file `ui\ui_xrr_voice`) are the cells of
`textures/ui/ui_xrr_voice.dds`: 256×64, four 64×64 cells in the table's order, uncompressed
A8R8G8B8, white on alpha. `XrrVoiceIcon` supplies the colour through the tint.

## Mouth movement

A talking avatar plays the `head_talk_0` clip on its head part; silent, the head idle. No wire
traffic: the clip follows the talker state above, which the listener's own playback publishes.

- **Hook:** `CActor::xrr_head_motion()` (`Actor.h`, invalid for the real player), consulted in
  `CActor::g_SetAnimation` (`ActorAnimation.cpp`) after a full-body motion and before the
  `m_head_idle` fallback, so a gesture still wins.
- **Avatar:** `CXrrPeerAvatar::OnChangeVisual` resolves `head_talk_0` and `head_idle_0` with
  `ID_Cycle_Safe` against the new visual, so an outfit change refreshes them; a visual without
  `head_talk_0` logs `[voice] avatar visual '…' has no head_talk_0` once. `xrr_head_motion` returns
  the talk clip while `xrr_voice_talk_state(netid)` is not `XRR_VTALK_NONE`, and the head idle for
  the one tick after, because the climb state has no head idle of its own and would keep looping
  the talk clip. `UpdateCL` caches the netid from `dummies().peer_netid` (the registry is
  main-tick state, `g_SetAnimation` is not).
- **Seated:** `CActor::shedule_Update` returns early while the avatar is in a holder, so
  `g_SetAnimation` does not run. `UpdateCL` then plays the head clip itself, only on a change
  (`m_current_head`). Silent, a driver's head plays `head_idle_0` and a passenger's head plays the
  passenger seat clip (`xrr_leer_steering_idle_passenger`) on the head part alone. That clip
  covers every part, so `m_current_head` is invalidated on every seat edge (enter and leave, in
  `UpdateCL`) and after `restore_seated_pose` replays the seat pose, and the next update replays
  the right head clip.
- **Hold:** the flag stays 150 ms past the last packet at or above `XRR_VOICE_TALK_LOUDNESS`
  (`TALK_HOLD_MS`), so the mouth stops about that long after the speech.
- **Muted speakers** still move their mouth: the state reads `XRR_VTALK_MUTED`, not none, while
  their packets arrive.

Limits: the mouth does not move when the listener has voice off or, with `voice_radio` off, the
speaker is out of the voice range (no packet arrives, so no state). Heard by radio, a speaker in
view still moves their mouth. The flag follows the newest packet's loudness, so
it can flicker on a quiet passage. A speaker who dies mid-sentence may keep the talk loop, since
the avatar's animation update may not run again to swap it back. †

## Mute

`/mute <nick>` and `/unmute <nick>` are recognised at the top of `xrr_chat_send`
(`run_mute_command`) and never go on the wire. The command word is case-insensitive and must end at
a space or the line's end; the rest, trimmed, is the nick, spaces allowed. It is matched with
`_stricmp`, which folds ASCII only, against `CInventoryOwner::Name()` of every avatar in
`dummies()`, so a player with no avatar here cannot be muted and a Cyrillic nick must be typed in
its own case. The result is a local chat line with no nick (`st_xrr_voice_muted`,
`st_xrr_voice_unmuted`, `st_xrr_voice_no_such_player`); `xrr_render_chat` draws a line with an
empty nick without the `nick: ` prefix.

`xrr_voice_set_muted` is per machine and lasts the session. Mutes live in their own table of 16
netids (`s_muted`, `xrr_voice_play.cpp`), apart from the speaker slots, so muting never needs a free
slot and an avatar teardown or a slot eviction never un-mutes anyone. A 17th mute overwrites the
oldest. Only `/unmute` and session end (`xrr_voice_end_session`, on every path through
`XrrNetManager::end_session`, a lost link included) clear an entry: a player who leaves and rejoins
stays muted.
A muted speaker's packets are not decoded, its talker state reads `XRR_VTALK_MUTED` while they
arrive, and either edge restarts its stream.

## Microphone self-test

The **Test microphone** button at the bottom of the Sound page plays the local microphone back to
the local player through the whole path a listener's copy takes: capture, RNNoise, mic volume, the
open-mic gate when `xrr_voice_mode` is `open`, Opus encode, `xrr_voice_parse`,
`xrr_voice_play_packet`, the jitter buffer and decode. Nothing goes on the wire. The mic toggle
does not silence it.

- **Switch.** The console command `xrr_voice_selftest on|off` (`CCC_XrrVoiceSelftest`, never saved
  to `user.ltx`) calls `xrr_voice_selftest(on)` (`xrr_voice_capture.cpp`); its status reads `on` or
  `off`. A start is refused, and logged, with voice off, a failed encoder, no sound device
  (generation 0), the main menu closed, or no capture device listed by
  `ALC_CAPTURE_DEVICE_SPECIFIER`. The start then creates the encoder and opens the capture device
  at once, not on the next tick, reopening it if it is open on a stale `xrr_voice_device`. A failure
  of either refuses the start too, so a microphone that will not open is reported while the options
  can still show it. `xrr_voice_selftest` returns the reason as a string-table id
  (`ui_xrr_selftest_voice_off`, `_no_sound`, `_no_mic`, `_mic_open_failed`, `_failed`), and the
  command's status reads `off <id>` until its next call.
- **Route.** While it runs the transmit reason is `SELFTEST`: `send_packet` writes no type byte,
  numbers the packets with a sequence of its own (`s_selftest_seq`, so the session stream has no
  holes) and hands them to `xrr_voice_play_packet` under `XRR_VOICE_SELFTEST_KEY` (all ones,
  `xrr_voice_detail.h`). The talk key and open mic are ignored and the mic state never reads
  transmitting, so the local mic icon does not light green; other speakers keep playing.
- **Playback.** The self-test slot's source is created source-relative with no reverb send
  (`create_source`), and `place_selftest_source` puts it at the listener with rolloff 0 and
  `AL_GAIN = xrr_voice_volume × psSoundVFactor`, clamped to 0..2: no falloff, occlusion or room. The
  depth target is the normal one, so the delay is the 80–240 ms jitter buffer plus capture. It never
  goes through the radio chain, so Radio noise and Radio volume are not heard in it; Open
  microphone sensitivity is, since in open-mic mode only what the gate passes is encoded. †
- **Where it ticks.** A role tick runs it with everything else. `xrr_voice_selftest_tick`, called at
  the end of every `XrrNetManager::update`, covers the frames no role tick served: the main menu
  with no level, the solo ESC menu (whose level frame is removed, so `xrr_menu_tick` drives
  `update`) and in-game with no session. It runs capture with no session sink and ticks the
  self-test slot only, after `sync_generation`, and does nothing while the test is off.
  `xrr_voice_capture_tick_selftest` also does nothing while a talk-key or open-mic transmission is
  running: finishing that one with no session sink would lose its END packet, so it is left to the
  next role tick.
- **Switching the voice mode** while the test runs finishes the test's transmission and starts a new one
  on the same tick (`capture_tick`, when `s_gated` no longer matches the setting), so the gate is
  applied or dropped at once. In a session the same switch changes the reason between `OPEN_MIC`
  and `TALK_KEY`, which already finishes one transmission and starts the other.
- **Stops** at the top of the next capture tick when voice is off, the encoder failed, the sound
  device went to generation 0, the main menu closed (Options exists only under it), or
  `xrr_session_active()` differs from its value at the start (a session started or ended); and
  when the capture device fails to open or is lost. `stop_selftest` drops the pending audio, closes
  the capture device unless a key transmission holds it, and releases the self-test slot
  (`xrr_voice_release_selftest_speaker`). Session end and application exit clear it with the rest
  in `xrr_voice_capture_end_session`.
- **Options.** The button is a `type = "button"` row whose `functor_ui` (`toggle_selftest`,
  `modxml_xrr_options.script`) flips the command and sets the caption to
  `ui_mm_xrrazom_xrr_sound_voice_selftest` or its `_stop` form from the command's status; the
  wrapped `Reset_opt` refreshes it when the page is rebuilt. A test that ended on its own (a lost
  device) is caught by the wrapped `UIOptions.Update`, which, only while the stop caption is shown,
  reads the command's status each frame and refreshes the caption once it reads off; a click under
  a stale caption still only refreshes it. A refused start shows its reason in the
  dialog's own `message_box` (`message_box_ok`, whose click is not the Discard callback's
  `MESSAGE_BOX_YES_CLICKED`).
- **Live values.** The options normally hold a change until Accept, which closes Settings. The
  wrapped `UIOptions.CacheValue` therefore applies a change to Microphone, Voice volume, Radio
  volume, Radio noise, Microphone volume, Voice mode, Open microphone sensitivity or Noise
  suppression (`LIVE_ROWS`) through its console command at once,
  test running or not, and first keeps the command's value from before the dialog changed it
  (`live_restore`). A list caches its entry's value, the token string the command takes and its
  status returns; a checkbox caches a boolean, which goes to its mask command as `on` / `off`. The
  capture tick already closes and reopens the device when `xrr_voice_device` changes, reads both
  volumes and the denoise flag every frame, `update_gate` reads the sensitivity every 10 ms half,
  and the test restarts when the voice mode changes, so a running test follows. Restoring the mode
  does not restore a mute the switch to push-to-talk cleared. After a Voice mode change, and when
  the page is rebuilt, `sync_sensitivity_row` enables the sensitivity slider only while the console
  reads `open`. †
- **Closing.** Accept, Cancel, Discard and Esc all leave through `UIOptions.On_Cancel`; the wrapper
  turns the test off and puts the kept values back (`restore_live_rows`). The wrapped `On_Accept`
  empties `live_restore` first, so Accept keeps the new values (it also applies and saves them as
  usual). The Reset button on the Sound page restores them before the page is rebuilt, since the
  rows read the console.

## Settings

| Variable | Kind | Default | Where |
|---|---|---|---|
| `xrr_voice_enable` | `CCC_XrrMask`, `XRR_SET_VOICE_ENABLE` | on | Sound page. Off: the talk key does nothing, packets are ignored, talker state clears; a host still relays |
| `xrr_voice_device` | `CCC_XrrVoiceDevice` (`core/xrr_console_commands.cpp`) | `default`, stored as empty | Sound page, a `list` whose content functor (`cont_voice_device`, `modxml_xrr_options.script`) reads `get_token_list` when the list is built |
| `xrr_voice_volume` | `CCC_Integer` 0..200 % | 100 | Sound page; playback gain, master volume applies but the effects volume does not |
| `xrr_voice_radio_volume` | `CCC_Integer` 0..100 % | 80 | Sound page, after Voice volume; multiplies the radio output's gain on top of `xrr_voice_volume` ([Radio](#radio)) |
| `xrr_voice_radio_noise` | `CCC_Integer` 0..100 % | 100 | Sound page, after Radio volume; scales the squelch bursts and the hiss at interference 0, on this machine's playback, never what interference adds ([Radio](#radio)) † |
| `xrr_voice_mic_volume` | `CCC_Integer` 0..300 % | 100 | Sound page; `process_frame` (`xrr_voice_capture.cpp`) scales the PCM after RNNoise, clamped to 16 bits, before the loudness byte and the encoder, so it also moves the talking threshold; the open-mic gate is decided before it, so it does not move the gate |
| `xrr_voice_mode` | `CCC_Token` `ptt` \| `open` over `g_xrr_voice_mode` (`XrrVoiceMode`, `core/xrr_settings.h`) | `ptt` | Sound page, the Voice mode list (Push to talk, Open microphone). `open`: the transmit reason is `OPEN_MIC` and the talk key toggles the mute ([The transmit rules](#the-transmit-rules), [Mic toggle](#mic-toggle)) |
| `xrr_voice_sensitivity` | `CCC_Integer` 0..100 | 50 | Sound page, after Voice mode, greyed out unless `open`; sets the open-mic gate's thresholds, 0.9 / 0.45 at 0, 0.6 / 0.3 at 50, 0.3 / 0.15 at 100 ([Noise suppression and the open-mic gate](#noise-suppression-and-the-open-mic-gate)) † |
| `xrr_voice_denoise` | `CCC_XrrMask`, `XRR_SET_VOICE_DENOISE` | on | Sound page. Off: the sent audio is not denoised; open mic still runs RNNoise for the gate |
| `xrr_voice_range` | `CCC_Integer` 5..100 m | 30 | Session page; the `voice_range` session rule |
| `xrr_voice_radio` | `CCC_XrrMask`, `XRR_SET_VOICE_RADIO` | on | Session page, after Voice range; the `voice_radio` session rule ([Host: check and relay](#host-check-and-relay), [Radio](#radio)) |
| `xrr_voice_interference` | `CCC_XrrMask`, `XRR_SET_VOICE_INTERFERENCE` | on | Session page, after Radio; the `voice_interference` session rule ([Interference](#interference)) |

The Sound page (`xrr_sound`, `build_page`) holds text chat, chat sound and the nine voice rows,
then the self-test button. Every row is console-backed with a `curr` and no `def`, so nothing is
stored under its options path and the values in `user.ltx` follow the rows to any page.

`CCC_XrrVoiceDevice` stores any name, since `user.ltx` replays before devices are enumerated, and
enumerates the capture devices afresh on every token read. Names are shown and stored in the
console's encoding: OpenAL's UTF-8 converted with `UTF8_to_CP1251`, the `OpenAL Soft on ` prefix
removed. A saved device that is no longer listed falls back to the default at open. †

The range, the radio and the interference are session rules (`SESSION_RULES` in
`xrr_travel_settings_authority.script`), locked on a peer like the others. `xrr_voice_range`,
`xrr_voice_radio` and `xrr_voice_interference` read them the way `xrr_wounded.cpp` reads its rules: the host its own variable, a
peer the host's pushed value once it has arrived (`XrrMcmSync::overlay_tag`), its own variable
before. A joining peer has the host's values before it can receive voice: the snapshot is the
first message of an accepted join, and voice reaches only live peers. A peer needs the radio rule too: with it off, a listener in range stays on the direct path
however quiet the voice. Every machine needs the interference rule: it decides both the level it
stamps and whether it applies the bytes it hears. The bind is `kb_xrr_voice_ptt` ("Co-op voice chat (talk / mute)") in the mod's keybind
group (`KB_GROUP`). Strings are in `ui_xrrazom.xml` in eng, rus and ukr.

## Lifecycle

- **Session end:** `xrr_voice_end_session` from `reset_session_modules` closes the capture device,
  frees the encoder and the denoiser and resets the capture state, the mic toggle included, clears the relay's windows and counters, the interference level and both emission flags, and
  releases every speaker: AL names deleted where still valid, decoder freed, talker state cleared;
  then it empties the mute table.
- **A player leaves:** `xrr_voice_on_peer_left(netid)` from `release_player_dummy`, on both roles,
  drops that sender's rate window and forward counter and releases its speaker slot; the mute stays.
  A rejoining player keeps its netid, so stale stream state would otherwise swallow its packets. On
  a peer `release_player_dummy` also runs when the host releases a player's avatar entity
  (`MirrorRegistry::teardown_registered`). A path that drops avatars without it, such as the registry
  clear in `XrrNetManager::end_objects` (`net/xrr_net_level_change.cpp`), leaves the slot to
  `evict_idle_speaker`. †
- **Application exit:** `xrr_net_global_shutdown` calls `xrr_voice_end_session` right after
  `Device.Run` returns and before `destroySound`, so the names are deleted while the context still
  exists. The repeat call from `destroyEngine` finds nothing left.
- **A load or a transition:** the frame polls run only while the world is live, so a loading machine
  neither captures nor decodes. Queued AL audio plays out; on resume the tick gap discards what the
  microphone captured meanwhile, the 300 ms silence ends every utterance, and the age drop discards
  queued packets. While the host is between levels its avatar lookups fail and packets drop.

## Where the code differs from the design

- Underrun: a stopped source is re-played only once the queue is back at the target depth.
- Loss: concealment starts only once a later packet is held and one frame has passed; the second
  lost packet in a row resets the decoder and jumps ahead, rather than "more than three missing
  frames".
- A packet four or more ahead jumps the stream only when the expected packet is lost.
- Capture is started and stopped per transmission; a stall is a tick gap or backlog over 250 ms,
  discarded whole. An open-mic transmission spans the whole armed time; its utterances are the
  gate's openings.
- In open-mic mode the talk key toggles the mic mute instead of a separate key, and a self-test is
  gated as open mic is.
- The gate keeps a 40 ms pre-roll (two Opus frames) and closes on a 20 ms frame boundary.
- A failed `rnnoise_create` leaves open mic unable to open its gate rather than falling back to an
  energy threshold.
- The END packet always carries a frame, silence-padded.
- The 600-byte cap excludes the type byte.
- NoNagle is forced by type in `XrrRpcDispatcher::send_unreliable`, not by the caller.
- A mute lasts the session, not until the player leaves: a rejoining player stays muted. Mutes are
  their own table of 16 netids, not a property of a speaker slot.
- The panel icon sits left of the role marker at 1.5 times its size, not on the portrait's corner
  from `slot.icon`'s rectangle; a slot without a role marker or portrait puts it outside its left
  edge.
- The nameplate marker is drawn in the UI phase from `xrr_render_hud`, not in the render slot.
- Four glyph ids, not five: the muted mic is the mic glyph tinted red.
- The gain is not multiplied by the effects volume, and the volume slider reaches 200 %.
- Names: the writer is `send_packet`, the reader `xrr_voice_handle_packet`, the forward
  `xrr_relay_unreliable_to`; `xrr_voice_detail.h` is added.
- Radio: the engine reserves nine sources, not eight: two per remote speaker plus the self-test's.
- Radio: a switch replays the frames still queued on the old output onto the new one and starts it
  at the old one's play offset, so the crossfade begins at once and the two play the same speech
  within a mixer update; the design fed the new source only from the switch on.
- Radio: the path's dwell is waived when nothing is playing yet, the speaker has no avatar, or the
  rule is off, so an utterance starts on its path.
- Radio: the hiss, crackle and squelch are added before the band-pass and the clip rather than after
  them, which band-limits them with one filter pair. The closing squelch is 130 ms of silent frames
  queued after the last one; a switch from radio to direct fades out without it.
- Radio: the crossfade is linear in gain.
- Interference: a psi-storm counts as an emission. Disabled zones are skipped, and the radiation
  ground term is not taken in a vehicle or for a dead actor.
- Interference: smoothing is at the listener, per frame of audio, and the first frame of a chain
  takes the level as is; the speaker stamps the raw value.
- Interference: besides the noise, the band and the dropouts, the speech fades by up to half and
  crackle is added. The radio icon does not flicker with the level (§4.5 of the design).

## Known gaps

- **The three-player run is owed:** stages 0–3 ran with a host and one peer only, and this is the
  first per-listener relay in the tree.
- **Talking threshold.** −45 dBFS is a starting value on the shared scale, not tuned against real
  microphones.
- **Denoise cost** is estimated only ([Noise suppression and the open-mic gate](#noise-suppression-and-the-open-mic-gate)):
  open mic runs RNNoise for the whole armed session on the SSE2 int8 path, and the estimate brackets
  the design's 0.5 ms gate.
- **Denoise switched back on** mid-transmission resumes RNNoise from its state at the switch-off,
  so the first 10 ms may carry audio from before it.
- **A self-test under a stranded session transmission.** If role ticks stop while a talk-key or
  open-mic transmission is running and the player then starts a self-test, the self-test tick
  skips capture until a role tick ends that transmission; the test shows as running and is silent.
- **A hitch at the end of a transmission.** Stopping drains one capped read, so after a hitch the
  backlog beyond 120 ms is dropped rather than sent before the END packet.
- **Pre-roll on a quick reopen.** When the gate reopens while the listener still has the previous
  utterance queued, those queued frames plus the new burst can exceed the depth target plus two,
  and the backlog rule then decodes and discards the oldest pending frames, which are the pre-roll.
- **Gate thresholds** (0.6 / 0.3 at the default sensitivity, two frames, 400 ms) are the design's
  starting values, not tuned against real microphones; the sensitivity slider's range (0.9 / 0.45
  to 0.3 / 0.15) is unverified too. Speakers instead of headphones feed the other players' voices back
  into an open mic; no echo cancellation exists.
- **Interference is not built or run in-game:** none of its gates (static graded with a field's
  strength, clearing within a second, an emission degrading all radio and recovering, clean direct
  voice beside an anomaly, the electric input under GAMMA's Dynamic Anomalies Overhaul) has run, and
  neither has the louder plain radio (hiss, band, drive, the 130 ms closing squelch). Every chain
  constant is a starting value to tune by ear.
- **The ground term's scale is unverified.** It divides the material's `fInjuriousSpeed` by
  `radio_zone_max_power` (0.055), as the HUD's radiation bar does for the ground; no material value was read, so
  ordinary radioactive ground may already reach full interference.
- **Hit types decide the inputs.** A mod zone that hurts with radiation or electricity under another
  hit type is missed. Every vanilla zone with `hit_type = shock` counts as electric: the electric
  mines, `fireball_electric_zone`, `generator_electra`, `generator_dust_static`.
- **`zone_no_gravity` counts as electric:** its vanilla `hit_type` is `shock`; no other vanilla
  config names it.
- **Wide electric zones.** The electric term is `1 − distance / 15` to the centre of the zone's
  nearest shape (`CalcDistanceTo`), not to its edge, so off-centre inside a shock zone wider than
  15 m it is 0.
- **Emission flag edges.** The host latches only what Lua sends. `end_surge` / `finish` send the end,
  and vanilla's `skip_surge` moves the schedule, which the next update's push carries; a mod that
  clears `started` some other way leaves the flag set until the next schedule change or the
  session's end. A peer's flag follows the host's messages only.
- **The radio icon** does not flicker with the level.
- **Talking through the closing squelch.** The talker state holds while the source plays and the
  newest packet was loud, so a speaker on the radio shows talking, and their mouth moves, for the
  130 ms of the closing squelch as well, which is silent at Radio noise 0.
- **A re-key during the closing squelch** plays behind the tail frames already queued (up to the
  depth target), with the rest of the tail dropped and the new speech's own opening burst.
- **The radio path's gates** (the switch distance and the absence of chatter, the crossfade without
  doubling, a wall pulling the switch in, the icon, `voice_radio` off, three players with one near
  and one far, a speaker behind its load screen) are not recorded as passed. The thresholds and the
  crossfade length are starting values.
- **Radio switch alignment** relies on copying `AL_SAMPLE_OFFSET` between two sources; the
  direct source's HRTF delays each ear, so the two are close, not sample-aligned.
- **A disappearing avatar during a crossfade to direct** leaves the rest of the 200 ms with the
  direct gain at 0 and the radio fading out; the switch back to radio waits for the crossfade's end.
- **A radio source that cannot be created** leaves the speaker on the direct path, at whatever level
  it has, possibly silent, until the next device generation.
- **Speakers with no avatar here** are heard by radio but have no party-panel slot or nameplate, so
  nothing names them.
- **Capture loss** relies on `ALC_CONNECTED` turning false for an unplugged capture device; whether
  OpenAL-soft does that is unverified.
- **Device names** with non-ASCII characters go through `UTF8_to_CP1251`; untried with a
  Cyrillic-named microphone.
- **Mute** needs the player's avatar here to resolve the nick, and folds case for ASCII only.
- **Live option values outside On_Cancel.** A Settings dialog that closes without passing
  `UIOptions.On_Cancel` leaves the live Microphone and volume values applied but not accepted, and
  a later `cfg_save` from elsewhere would store them.
- **Underrun residuals.** Step 6 of the tick takes every buffer queued by the feed as unplayed. If
  the main thread is preempted for 20 ms or more between the queueing and the state read, the source
  can play them and stop in between, and they play twice. The opposite window is one mixer update
  wide: `Voice::mix` (`core/voice.cpp` in OpenAL-soft) finds no next buffer and only afterwards
  clears the voice's source id, so a queueing and a state read inside that window see `AL_PLAYING`;
  the next tick finds the source stopped, counts the never-played buffers as processed and discards
  them.
