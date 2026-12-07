# Voice chat: proximity voice, push-to-talk, talker icons

How a player's voice reaches the others: capture and encoding on the speaker, the one wire message,
the host's check and relay by range, and playback from the speaker's avatar on each listener; then
the talk key, the talker icons, `/mute`, the settings and the lifecycle hooks. The design that
stages the rest of the feature (mouth, noise suppression and open mic, radio, interference) is
[xrr_proximity_voice_chat.md](../designs/features/xrr_proximity_voice_chat.md). The sound core it
builds on is [sound.md](../engine/sound.md); frame threading is
[threads-timing.md](../engine/threads-timing.md).

**Status: built, never compiled and never run in-game.** Every behavioural claim below is
therefore †; constants, the wire layout and call sites are read from the source.

Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise. Engine files are under
`src/xrGame/` and `src/xrSound/`. Lua scripts are in `xrRazom/gamedata/scripts/`.

**In short:** while the talk key is held, the speaker's main tick drains the microphone, encodes
20 ms Opus frames and sends them unreliably as `PLAYER_VOICE`, two frames to a packet at normal
frame rates. The host checks that the packet is well formed and really from its claimed speaker,
caps each sender's rate, and forwards the received bytes to every live player whose avatar is
within the voice range, playing it itself when its own actor is in range. Each listener decodes
the speaker's stream into a queued OpenAL source of its own, placed at the speaker's head, with
the same distance falloff, effects volume, occlusion and reverb as an NPC line. Everything runs
on the main tick. The talker icons read an atomic per-speaker state the tick writes.

## Contents

- [Code and engine hooks](#code-and-engine-hooks)
- [The wire](#the-wire)
- [Capture and sending](#capture-and-sending)
- [Host: check and relay](#host-check-and-relay)
- [Dispatch](#dispatch)
- [Playback](#playback)
- [Position, gain, occlusion and reverb](#position-gain-occlusion-and-reverb)
- [Threading](#threading)
- [AL sources and the device generation](#al-sources-and-the-device-generation)
- [The transmit rules](#the-transmit-rules)
- [Talker state and the icons](#talker-state-and-the-icons)
- [Mute](#mute)
- [Settings](#settings)
- [Lifecycle](#lifecycle)
- [Where the code differs from the design](#where-the-code-differs-from-the-design)
- [Known gaps](#known-gaps)

## Code and engine hooks

| File | Owns |
|---|---|
| `sync/xrr_voice.h` | Wire constants, the loudness scale (`xrr_voice_loudness`) and talking threshold, `XrrVoicePacket`, the tick, lifecycle hooks, the talker and mic state readers, mute, settings readers |
| `sync/xrr_voice_detail.h` | The module's internal split: the capture and relay halves `xrr_voice_play.cpp` calls |
| `sync/xrr_voice_capture.cpp` | Capture device, PCM ring, encoder, loudness, the talk key latch, the writer (`send_packet`) |
| `sync/xrr_voice_relay.cpp` | `xrr_voice_parse`, the reader cases `xrr_voice_handle_packet`, the host's rate cap and `xrr_voice_relay`, the forward counters |
| `sync/xrr_voice_play.cpp` | Per-speaker decoder, reorder buffer, AL source and buffers, gain, talker state, mute; owns `xrr_voice_tick` and the lifecycle hooks |
| `ui/xrr_voice_icon.cpp` | `XrrVoiceIcon`, the self-updating icon, and the glyph table `xrr_voice_talk_glyph` |
| `src/3rd party/opus/` | libopus 1.5.2, vendored ([upstream-divergence.md](../engine/upstream-divergence.md) R9) |

Hooks outside the module:

| Site | Call |
|---|---|
| `XrrNetManager::run_host_frame_polls` / `run_peer_frame_polls` | `xrr_voice_tick(host)` / `xrr_voice_tick(peer)` |
| `XrrNetManager::reset_session_modules` | `xrr_voice_end_session` |
| `XrrNetManager::release_player_dummy` | `xrr_voice_on_peer_left(netid)`, both roles |
| `xrr_net_global_shutdown` (`net/xrr_net_init.cpp`) | `xrr_voice_end_session` |
| `xrr_dispatch_player_sync_up` / `_down` (`net/xrr_rpc_player_sync.cpp`) | `xrr_voice_handle_packet` |
| `XrrRpcDispatcher::dispatch_pending` (`net/xrr_net_rpc.cpp`) | the budget-exempt voice pass ([Dispatch](#dispatch)) |
| `CLevel::IR_OnKeyboardPress` / `IR_OnKeyboardRelease` (`Level_input.cpp`) | `xrr_voice_ptt(down)`, declared in `bridge/xrr_bridge_player.h` |
| `xrr_render_nameplates` (`ui/xrr_nameplates.cpp`) | collects the nameplate markers; `xrr_render_hud` (`ui/xrr_tag_render.cpp`) draws them with `xrr_render_nameplate_voice` |
| `xrr_chat_send` (`sync/xrr_chat.cpp`) | `/mute` and `/unmute` |
| `xrr_script_register` (`net/xrr_net_script.cpp`) | `xrr_voice_icon_script_register` |

The sound core gained what a foreign owner of AL sources needs: eight sources left free, a device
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
| `interference` | u8 | Always 0 (stage 5 fills it) |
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

`xrr_voice_capture_tick` runs first in each voice tick. †

- **Device.** Opened on the first tick that wants to transmit, with
  `alcCaptureOpenDevice(name, 48000, AL_FORMAT_MONO16, 48000)`, so OpenAL holds up to one second.
  `name` is the `xrr_voice_device` setting resolved against `ALC_CAPTURE_DEVICE_SPECIFIER` in its
  display form (`display_name`); an empty setting, or a name no longer listed (logged), opens the
  default device. A failed open logs once and retries every 2 s while the key is held. The device
  stays open between transmissions and closes at session end, when the setting changes, or when
  `ALC_CONNECTED` reads false (logged; reopened after 2 s by the next transmission). †
- **Encoder.** Created by `ensure_encoder` on the first tick that wants to transmit, before the
  device is opened, and kept until session end: `OPUS_APPLICATION_VOIP`, 24 kbit/s, constrained VBR,
  complexity 5, DTX and in-band FEC off. A failed `opus_encoder_create` logs once and is not retried
  that session: the machine never opens the microphone or transmits, and still hears. A frame
  `opus_encode` fails on is skipped. †
- **A transmission** starts with `alcCaptureStart`, an encoder reset and the discard of whatever the
  device already held. Each tick drains the available samples into the PCM ring and encodes every
  complete 960-sample frame. A tick more than 250 ms after the last one, or a backlog over 250 ms,
  is a stall: everything captured is discarded instead. When two or more frames are pending at the
  end of the tick they go out as one packet; a seventh frame in one tick first flushes a packet of
  six. So a packet carries two frames at normal frame rates and more after a slow tick. †
- **Stopping** drains the rest, calls `alcCaptureStop`, pads the partial frame with silence and sends
  it with `XRR_VOICE_FLAG_END`, so the last packet always carries at least one frame. A lost device
  skips the drain and still sends the END packet. †
- **Sending.** A peer sends with `xrr_send_unreliable` to the host. `XrrRpcDispatcher::send_unreliable`
  sends a `PLAYER_VOICE` with `k_nSteamNetworkingSend_UnreliableNoNagle` whatever the caller asks.
  The host's own packet never touches the network: `send_packet` writes it with its type byte,
  parses it back and hands it to `xrr_voice_relay`, which is not rate-capped for the host. †

## Host: check and relay

`xrr_voice_handle_packet(XrrUp&)`, for a peer's packet: †

1. `xrr_voice_parse`; a failure is counted (`invalid`).
2. `xrr_sent_by(up, speaker_netid, "PLAYER_VOICE")`: the claimed speaker must be the sending
   connection's netid. A sender is never 0, so a peer claiming to be the host is refused too.
3. The sender must be live (`XrrPlayerManager::is_live`): a peer still joining is not relayed.
4. The rate cap: a one-second window per sender (`take_rate_slot`, `GetTickCount`); past 60 packets
   the rest of the window is dropped and counted (`capped`).
5. `xrr_voice_relay(host, packet, up.raw)`.

`xrr_voice_relay` resolves the speaker (the host's actor for netid 0, else the avatar through
`dummies().avatar_id` and `net_Find`, not being destroyed) and drops the packet when it does not
resolve. For every other player in the player manager that is not departing, `is_live`, and whose
avatar resolves within the voice range of the speaker (object positions, squared distance), it
forwards the received bytes with `xrr_relay_unreliable_to(conn, raw)` (`net/xrr_send.cpp`, NoNagle)
and counts a forward for that listener. Then, unless the host is the speaker, it plays the packet
itself when its own actor is within range. The host never decodes to forward. A host with voice
switched off still relays. †

With `xrr_rpc_stats` on, `xrr_voice_relay_tick` prints every 5 s, when anything was counted:
`[xrRazom][RPC-voice] local:<plays> capped:<n> invalid:<n> fwd <netid>:<forwards> …`. †

A peer's `xrr_voice_handle_packet(XrrDown&)` parses the packet and maps a `speaker_netid` of 0 to
`online_bulk().inbound_source_netid()`, the host's wire id under which `dummies()` keys the host's
avatar on a peer. It drops the packet when that key has no avatar here (`dummies().avatar_id`), which
also covers a wire 0 before the host's id is known; the host's own local play is already gated on
the speaker's avatar in `xrr_voice_relay`. Every speaker key in playback, mute and the talker state
is that avatar-registry netid. †

## Dispatch

`XrrRpcDispatcher::dispatch_pending`, after the `JOIN_PRE_COMPLETE` pass, dispatches every
`PLAYER_VOICE` of the frame's batch ahead of the time budget, on both roles: a deferred voice packet
is a gap in speech. A packet whose transport receive time (`recv_ms`) is more than 300 ms old is
dropped instead, and counted in the RPC stats' `coalesced` column, which for this type means those
age drops, so the backlog a hitch or a load
builds up is never played or forwarded as live speech. `PLAYER_VOICE` is also an
`is_stream_sample`, so the host's drop of a discarded world's message does not report it. †

## Playback

Four `Speaker` slots (`MAX_SPEAKERS`, the most remote players a lobby of five gives any machine),
claimed by speaker key on the first packet, and only for a speaker whose avatar exists here: both
callers of `xrr_voice_play_packet` drop a packet without one. With every slot taken, `claim_speaker`
evicts one that is not in an utterance and whose speaker has no avatar here any more
(`evict_idle_speaker`); with none such, the packet is dropped. A slot is otherwise freed when the
player leaves (`xrr_voice_on_peer_left`) or the session ends. Mute is not held in a slot
([Mute](#mute)). Each holds an Opus decoder (created on the first packet; a failure logs once and
leaves that speaker silent), a reorder buffer of four packets plus the one being decoded, one AL
source and 15 AL buffers of one frame each (300 ms). †

**Arrival** (`xrr_voice_play_packet`), with voice enabled: †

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
queue is the jitter buffer. †

**Per tick** (`tick_speaker`): †

1. No packet for 300 ms marks the utterance as ending.
2. The source is created when an utterance needs one ([AL sources](#al-sources-and-the-device-generation)).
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
7. A source that is not playing starts once the queue reaches the target, or with whatever is
   queued once the utterance is ending. The same rule re-plays a source that underran: it waits
   for the target depth again.
8. An ending utterance with nothing queued or pending stops the source and reclaims its buffers.

**Loss** (`decode_next_frame`). A missing `seq` is waited for while no later packet is held. Once a
later one is held, it waits one more engine frame; then the first lost packet is concealed with two
PLC frames (`opus_decode` with no data) and skipped. A second lost packet in a row, with no real
frame between, resets the decoder and jumps to the oldest held packet; audio already queued plays
on. A frame `opus_decode` fails on is replaced by a PLC frame. †

## Position, gain, occlusion and reverb

Each tick during an utterance (`place_source`): †

- **Position:** the `bip01_head` bone of the speaker's avatar, its id cached per object and visual;
  the avatar's position + 1.6 m when the visual has no such bone. Written with the engine's z-flip.
  With no avatar the source keeps its last position and its gain is 0.
- **Occlusion:** `::Sound->get_occlusion(head, 0.2, occluder)` with a per-speaker occluder cache, as
  an emitter calls it. The first value of an utterance is taken as is; after that a new ray every
  third tick, followed at the emitter's `volume_lerp` speed of 1 per second.
- **Gain:** `AL_GAIN = xrr_voice_volume × psSoundVEffects × psSoundVFactor × lin × occ`, clamped to
  0..1, where `lin = (range − dist) / (range − 2)` clamped to 0..1 and `dist` is from the sound
  listener's position.
- **AL distance:** `AL_REFERENCE_DISTANCE` 2 m, `AL_MAX_DISTANCE` the range, `AL_ROLLOFF_FACTOR`
  `psSoundRolloff`, so OpenAL's inverse-clamped model applies on top of `lin`, as it does for an
  emitter ([sound.md](../engine/sound.md#emitter-gain)). The master volume is the listener gain
  and applies to every source.
- **Doppler:** `AL_DOPPLER_FACTOR` 0 on the source and velocity zero, so a walking speaker's voice
  does not shift in pitch.
- **Reverb:** send 0 goes to `::Sound->reverb_slot()`, read when the source is created, or to
  `AL_EFFECTSLOT_NULL` without EFX.

## Threading

Everything runs on the main tick: `xrr_voice_tick` is a frame poll of `XrrNetManager::update`,
called from `CLevel::OnFrame` inside `FrameMove`. The sound update runs on the `GameThread` worker
after `FrameMove` and is joined before the next frame (or on the main thread's `seqFrame` with
`mt_sound` off), so the voice module's `al*` calls and its `get_occlusion` rays never overlap the
emitter update, and a device switch from that update lands between two voice ticks. OpenAL-soft's
own mixer and capture threads are internal to it. No thread is added. †

The state read from other threads is atomic: per speaker slot the key and the talk state
(`TalkSlot`), the mute table's netids, and the local mic state. A slot's talk value is cleared
before its key is released, and keys are stored with release and loaded with acquire, so a reader
that sees a new owner's key never reads the previous owner's state. `xrr_voice_talk_state`, `xrr_voice_is_muted` and
`xrr_voice_mic_state` read them from the render pass and from wherever a UI window updates.

## AL sources and the device generation

The voice module owns its sources and buffers in xrSound's context. The engine leaves eight sources
free for it (two per speaker in the full design, one per speaker today). `create_source` makes
one source and 15 buffers; if `alGenSources` or `alGenBuffers` fails it logs and stops trying until
the next device generation (`s_create_failed`). †

`::Sound->device_generation()` moves whenever the context is replaced, and every AL name made in
the old one dies with it. `sync_generation`, at the start of each playback tick, forgets every
source and buffer name without deleting them (logged once when any were held) and clears the
failure flag. A speaker in the middle of an utterance gets a new source on the same tick; its
decoder, reorder buffer and talker state survive, so speech continues after a device switch.
`delete_al` deletes names only while the generation is unchanged and a context is current. †

At generation 0 (`-nosound`, or a failed sound init) nothing is decoded or played. Capture opens
its own device and does not need the context, so such a machine can still talk. †

## The transmit rules

`xrr_voice_ptt(down)` sets or clears a latch, `s_ptt_down` (`xrr_voice_capture.cpp`), from the
key edges. The press edge sits in
`CLevel::IR_OnKeyboardPress` below the text-field divert and above the `level_input` functors and
the UI receivers, with no `return`; it sets the latch only in a session with voice enabled. The
release edge is the first line of `CLevel::IR_OnKeyboardRelease`, above its `bReady` test. Mouse
buttons reach the same function through `CLevel::IR_OnMousePress`. The talk key ships unbound. †

Each tick `wants_to_transmit` reconciles: †

- The latch clears when neither binding of `kXRR_VOICE_PTT` (`get_action_dik(action, 0)` and `1`) is
  physically down (`iGetAsyncKeyState`, mouse buttons included), so a swallowed release stops the
  transmission within a tick.
- Transmission needs a session, voice enabled, a local actor that is not `AlreadyDie()`, no active
  main menu, and no text field with the keyboard (`IsTextInputFocused`). A missing or dead actor,
  the main menu and a focused text field also clear the latch: a key held through them transmits
  again only when pressed again, so a dead player's held key does not resume on its own after a
  respawn or a revive.
- A host also needs at least one peer in its player manager (`peers()`), so a host alone never
  opens the microphone or encodes. A peer always has the host.
- A failed encoder blocks transmission for the session ([Capture and sending](#capture-and-sending)).
- A keyboard press made while a text field has the keyboard is diverted to the UI and never sets the
  latch, so typing the talk key's letter in chat sends nothing.
- Inventory, PDA and dialogs do not block. A downed player is alive and talks; a dead one does not
  talk and still hears.

## Talker state and the icons

**Talker state** (`publish_talk`), per speaker: talking while the source plays in an utterance (for a
muted speaker, while the utterance lasts) and the newest packet's `loudness` is at least
`XRR_VOICE_TALK_LOUDNESS`, −45 dBFS on the wire scale (65), held 150 ms after. An unmuted speaker
that cannot be played (no sound context, a failed decoder, no AL source) reads not talking. The value is `XRR_VTALK_DIRECT`, or `XRR_VTALK_MUTED` for a muted speaker.
`XRR_VTALK_RADIO` exists for stage 4 and is never set. With voice off every speaker reads
`XRR_VTALK_NONE`. The local mic reads `XRR_VMIC_TRANSMITTING` during a transmission. †

**`XrrVoiceIcon`** (`ui/xrr_voice_icon.cpp`) is a `CUIStatic` subclass exported to Lua with
`SetPeer(netid_string)` and `SetSelf()`. Its `Update()` reads the state and switches its texture
and tint; it hides by switching the texture off, never with `Show(false)`, since a hidden window's
`Update` is skipped. It is auto-delete, so the window it is attached to owns it. No Lua runs per
frame. †

**Party panel** (`xrr_peer_hud.script`, [coop_ui.md](coop_ui.md#the-party-panel)): †

- `UIPeerList:InitControls` attaches one icon to each slot's `base`, 1.5 times the role marker's
  size, left of the marker at the portrait's top edge.
- `UIPeerList:Repaint` binds it by netid from `XrrPlayers():GetPeerNetidAt(i)` only when the slot's
  player changed, and unbinds the unused slots; an index would name another player after someone
  leaves.
- One more icon in self mode, a child of the panel's `dialog`, sits under the bottom slot in the
  icons' column and shows the local mic. `Repaint` sets its visibility from the session and the
  main HUD before the `xrr_show_players_hp` early return, so that option does not hide it.
- Slots exist only for players whose avatar exists here, and on the host the panel exists only once
  a peer does (`refresh_party`).

**Nameplate marker:** `xrr_render_nameplates` collects, for each nameplate it draws, a square one
text line high a quarter line left of the nick, showing the muted glyph for as long as that player
is muted and the talk glyph otherwise. `xrr_render_nameplate_voice` draws the collected squares from
`xrr_render_hud`, in the UI phase, so they do not land under ReShade or in a scope's second
viewport. Nameplate rules apply: no marker with nameplates off or for a dead avatar. †

| Glyph | Texture id | Tint | Shown for |
|---|---|---|---|
| Speaker | `ui_xrr_voice_speaker` | white | `XRR_VTALK_DIRECT` |
| Radio | `ui_xrr_voice_radio` | `0xffffe060`, the chat's nick amber | `XRR_VTALK_RADIO` (never set) |
| Crossed speaker | `ui_xrr_voice_speaker_muted` | `0xff6e6e6e`, the panel's dead tint | `XRR_VTALK_MUTED`; on the nameplate, any muted player |
| Microphone | `ui_xrr_voice_mic` | `0xff60e060` | the local mic transmitting |

The four ids (`configs/ui/textures_descr/ui_xrrazom.xml`, file `ui\ui_xrr_voice`) are the cells of
`textures/ui/ui_xrr_voice.dds`: 256×64, four 64×64 cells in the table's order, uncompressed
A8R8G8B8, white on alpha. `XrrVoiceIcon` supplies the colour through the tint.

## Mouth movement

A talking avatar plays the `head_talk_0` clip on its head part; silent, the head idle. No wire
traffic: the clip follows the talker state above, which the listener's own playback publishes. †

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

Limits: the mouth does not move when the listener has voice off or the speaker is out of the
voice range (no packet arrives, so no state). The flag follows the newest packet's loudness, so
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
empty nick without the `nick: ` prefix. †

`xrr_voice_set_muted` is per machine and lasts the session. Mutes live in their own table of 16
netids (`s_muted`, `xrr_voice_play.cpp`), apart from the speaker slots, so muting never needs a free
slot and an avatar teardown or a slot eviction never un-mutes anyone. A 17th mute overwrites the
oldest. Only `/unmute` and session end (`xrr_voice_end_session`, on every path through
`XrrNetManager::end_session`, a lost link included) clear an entry: a player who leaves and rejoins
stays muted.
A muted speaker's packets are not decoded, its talker state reads `XRR_VTALK_MUTED` while they
arrive, and either edge restarts its stream. †

## Settings

| Variable | Kind | Default | Where |
|---|---|---|---|
| `xrr_voice_enable` | `CCC_XrrMask`, `XRR_SET_VOICE_ENABLE` | on | Player page. Off: the talk key does nothing, packets are ignored, talker state clears; a host still relays |
| `xrr_voice_device` | `CCC_XrrVoiceDevice` (`core/xrr_console_commands.cpp`) | `default`, stored as empty | Player page, a `list` whose content functor (`cont_voice_device`, `modxml_xrr_options.script`) reads `get_token_list` when the list is built |
| `xrr_voice_volume` | `CCC_Integer` 0..100 | 100 | Player page |
| `xrr_voice_range` | `CCC_Integer` 5..100 m | 30 | Session page; the `voice_range` session rule |

`CCC_XrrVoiceDevice` stores any name, since `user.ltx` replays before devices are enumerated, and
enumerates the capture devices afresh on every token read. Names are shown and stored in the
console's encoding: OpenAL's UTF-8 converted with `UTF8_to_CP1251`, the `OpenAL Soft on ` prefix
removed. A saved device that is no longer listed falls back to the default at open. †

The range is a session rule (`SESSION_RULES` in `xrr_travel_settings_authority.script`).
`xrr_voice_range` reads it the way `xrr_wounded.cpp` reads its rules: the host its own variable, a
peer the host's pushed value once it has arrived (`XrrMcmSync::overlay_tag`), its own variable
before †. The bind is `kb_xrr_voice_ptt` in the mod's keybind group (`KB_GROUP`). Strings are in
`ui_xrrazom.xml` in eng, rus and ukr.

## Lifecycle

- **Session end:** `xrr_voice_end_session` from `reset_session_modules` closes the capture device,
  frees the encoder and resets the capture state, clears the relay's windows and counters, and
  releases every speaker: AL names deleted where still valid, decoder freed, talker state cleared;
  then it empties the mute table. †
- **A player leaves:** `xrr_voice_on_peer_left(netid)` from `release_player_dummy`, on both roles,
  drops that sender's rate window and forward counter and releases its speaker slot; the mute stays.
  A rejoining player keeps its netid, so stale stream state would otherwise swallow its packets. On
  a peer `release_player_dummy` also runs when the host releases a player's avatar entity
  (`MirrorRegistry::teardown_registered`). A path that drops avatars without it, such as the registry
  clear in `XrrNetManager::end_objects` (`net/xrr_net_level_change.cpp`), leaves the slot to
  `evict_idle_speaker`. †
- **Application exit:** `xrr_net_global_shutdown` calls `xrr_voice_end_session` right after
  `Device.Run` returns and before `destroySound`, so the names are deleted while the context still
  exists. The repeat call from `destroyEngine` finds nothing left. †
- **A load or a transition:** the frame polls run only while the world is live, so a loading machine
  neither captures nor decodes. Queued AL audio plays out; on resume the tick gap discards what the
  microphone captured meanwhile, the 300 ms silence ends every utterance, and the age drop discards
  queued packets. While the host is between levels its avatar lookups fail and packets drop. †

## Where the code differs from the design

- Underrun: a stopped source is re-played only once the queue is back at the target depth.
- Loss: concealment starts only once a later packet is held and one frame has passed; the second
  lost packet in a row resets the decoder and jumps ahead, rather than "more than three missing
  frames".
- A packet four or more ahead jumps the stream only when the expected packet is lost.
- Capture is started and stopped per transmission; a stall is a tick gap or backlog over 250 ms,
  discarded whole.
- The END packet always carries a frame, silence-padded.
- The 600-byte cap excludes the type byte.
- NoNagle is forced by type in `XrrRpcDispatcher::send_unreliable`, not by the caller.
- A mute lasts the session, not until the player leaves: a rejoining player stays muted. Mutes are
  their own table of 16 netids, not a property of a speaker slot.
- The panel icon sits left of the role marker at 1.5 times its size, not on the portrait's corner
  from `slot.icon`'s rectangle.
- The nameplate marker is drawn in the UI phase from `xrr_render_hud`, not in the render slot.
- Four glyph ids, not five (the muted mic is stage 3), all one placeholder square.
- Names: the writer is `send_packet`, the reader `xrr_voice_handle_packet`, the forward
  `xrr_relay_unreliable_to`; `xrr_voice_detail.h` is added.

## Known gaps

- **Nothing here has been compiled or run in-game.** Every stage-1 test gate the design lists is
  owed, including the three-player run: this is the first per-listener relay in the tree.
- **Placeholder art.** All four icon ids map to one white square.
- **Talking threshold.** −45 dBFS is a starting value on the shared scale, not tuned against real
  microphones.
- **Stages 2–5 are not built:** the avatar's mouth, noise suppression with open mic and the mic
  toggle, the radio path (`XRR_VTALK_RADIO` and its glyph are unused), and interference (the
  `interference` byte is always 0).
- **Capture loss** relies on `ALC_CONNECTED` turning false for an unplugged capture device; whether
  OpenAL-soft does that is unverified.
- **Device names** with non-ASCII characters go through `UTF8_to_CP1251`; untried with a
  Cyrillic-named microphone.
- **Mute** needs the player's avatar here to resolve the nick, and folds case for ASCII only.
- **Underrun residuals.** Step 6 of the tick takes every buffer queued by the feed as unplayed. If
  the main thread is preempted for 20 ms or more between the queueing and the state read, the source
  can play them and stop in between, and they play twice. The opposite window is one mixer update
  wide: `Voice::mix` (`core/voice.cpp` in OpenAL-soft) finds no next buffer and only afterwards
  clears the voice's source id, so a queueing and a state read inside that window see `AL_PLAYING`;
  the next tick finds the source stopped, counts the never-played buffers as processed and discards
  them.
