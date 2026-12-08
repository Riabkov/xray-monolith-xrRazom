# Voice chat: proximity, radio, interference

**Status: in progress.** Stages 0 to 4 are built, run in-game with a host and one peer, and
committed; the three-player relay has not been run; §7.4 lists where stage 4 departs from §7.
Stage 5 and a louder plain radio chain are implemented and type-checked, not built or run in-game;
§8.1 lists where stage 5 departs from §8. The mechanism as built is in
[voice_chat.md](../../guides/voice_chat.md), which also lists where the code differs from this
design. Behavioural claims beyond what stages 0 to 4 ran are †. Engine facts were read from source.

What the finished feature includes:

- proximity voice heard from the speaker's avatar, with the avatar's mouth moving;
- a talking icon on each player's party-panel slot and nameplate, and the local mic state;
- push-to-talk or open mic, a mic mute toggle, device, volume and range settings, per-player mute;
- noise suppression;
- a radio path: a voice too quiet to hear directly is heard as a radio transmission;
- radio interference: static and dropouts in a radiation field, near electric anomalies and
  during an emission.

Six stages, each built and tested in-game on its own (§10). Host NPCs hearing players is
sketched in §9 only far enough to show the stages do not block it.

## 1. Facts the design stands on

**Sound**

- One image, one OpenAL. `xrSound`, `xrGame`, `xrRazom` and `OpenAL-new` are `StaticLibrary`
  projects linked into `xrEngine`; the vendored OpenAL-soft is 1.23.1 with the WASAPI,
  DirectSound and WinMM backends, so capture and its resampling are compiled in. Nothing in the
  tree calls `alcCaptureOpenDevice`, and `ALDeviceList::Enumerate` lists render devices only.
- `xrRazom.vcxproj` has no OpenAL include directory and no `AL_LIBTYPE_STATIC`; without the
  define `al.h` declares the functions `dllimport`. Both go into xrRazom's own project.
- **The engine takes every AL source.** `CSoundRender_CoreA::_initialize` creates targets until
  it reaches `psSoundTargets` (`snd_targets`, default 1024) or `alGenSources` fails, and
  `switch_device` re-creates the same count in the new context. OpenAL-soft's default ceiling is
  256 sources (255 mono), not 1024, so with the default `snd_targets` the loop ends on the
  failure. A foreign
  `alGenSources` fails unless sources are reserved.
- The sound update is not on the main tick while `mt_sound` is on (the default).
  `CApplication::CApplication` (`x_ray.cpp`) registers `_SoundProcessor::OnFrame` on
  `seqFrameMT` with `mtSound`, otherwise on `seqFrame`. `XRay::Engine::GameThread` processes
  `seqFrameMT`; `CRenderDevice::on_idle` launches that task after `FrameMove` and joins it
  before the frame ends ([threads-timing.md](../../engine/threads-timing.md)). `xrr_tick` runs
  from `CLevel::OnFrame`, inside `FrameMove`, so neither registration overlaps it. So `al*` calls on the voice module's own sources never overlap the emitter
  update or `get_occlusion`'s other callers. xrSound has no lock; OpenAL-soft serialises `al*`
  per context, and the context is process-global.
- `CSoundRender_CoreA::switch_device` creates the new context, makes it current and destroys the
  old one, which invalidates every AL name a foreign owner holds. Two triggers: the pending
  flags the WASAPI notification client raises, acted on in `CSoundRender_Core::update`, and the
  `snd_device` console command (`CCC_soundDevice::Execute`). `snd_restart` does not touch the
  context. No generation counter or callback exists.
- EFX is initialised (`_initialize`, `LoadEffect`: one EAX reverb on one aux slot); contexts get
  the default two sends per source. `slot` keeps a stale name when EFX init fails in a new
  context, and `m_is_supported`, never initialised, stays `true` then too (fixed as row X41 of
  [upstream-divergence.md](../../engine/upstream-divergence.md)). No filter is created anywhere and emitters apply no low-pass for occlusion.
- Emitter gain has two attenuation stages. `CSoundRender_Emitter::update_culling` computes a
  linear `(max − dist) / (max − min)`, × `psSoundVEffects × psSoundVFactor`, × the lerped
  `get_occlusion`, × fade. On top of that, xrSound never calls `alDistanceModel`, so OpenAL's
  default inverse-clamped model applies with the parameters
  `CSoundRender_TargetA::fill_parameters` sets (`AL_REFERENCE_DISTANCE`, `AL_MAX_DISTANCE`,
  `AL_ROLLOFF_FACTOR = psSoundRolloff`). The audible level is the product of both.
- `CSoundRender_Core::get_occlusion` is close to binary: any hit on the level's collision
  geometry returns the one constant `psSoundOcclusionScale`; graded material factors come only
  from a level's sound-occlusion model where it has one. The ray end is jittered within the
  given radius, so the value flips near openings; emitters smooth it with `volume_lerp`.
- A target that underruns is stopped by OpenAL and the engine re-plays it
  (`CSoundRender_TargetA::update`). `alSourcePlay` on a playing source restarts its queue.
- xrSound plays `.ogg` sources only; `CSound_stream_interface` is empty. There is no supported
  way to feed it PCM.

**Network**

- A table row is `XRR_MSG(name, jf, dir, reach, scope, short_name)` (`net/xrr_msg_table.h`).
  Reliability is the call site's choice; lanes do not exist. `reach` `NONE` is for a type the
  host never fans out ([code_architecture.md](../../guides/code_architecture.md), "Adding a
  message"). A new row changes the HELLO message-table fingerprint, so a build without it is
  refused at the handshake; no protocol bump. A payload change does not move the fingerprint.
- Unreliable sends (`net/xrr_send.h`): `xrr_send_unreliable(XrrPeer&, …)` to the host;
  `xrr_send_to_conn_unreliable(conn, type, payload)` builds a new packet from a payload;
  `xrr_relay_unreliable` forwards a received packet as it is, with `link().send_raw`, to
  everyone but the originator. No relay in the tree filters per listener, and out-stats are
  keyed by type, not by connection.
- `XrrNetManager::service_session` pulls inbound messages every frame, but
  `XrrRpcDispatcher::dispatch_pending` runs only while the world is live, so a backlog
  accumulates across a save hitch or a load and is dispatched in one frame. `PLAYER_STATE`
  (coalesced) and `JOIN_PRE_COMPLETE` are dispatched ahead of the time budget; everything else
  can be deferred. Each queued message carries its receive time (`XrrRawMessage::recv_ms`).
- `add_send_opts` (`net/xrr_net_sockets.cpp`) sets a 16 MB send buffer and a 256 KiB/s–4 MiB/s
  send rate. An unreliable message that fragments is lost whole if one fragment drops;
  `XRR_BULK_CHUNK_BYTES` (1100) is the one-packet size the AI stream keeps to.
- The frame polls run only while the world is live, and not at all during a level load. A live
  co-op session does not pause on alt-tab.
- Every player is on the host's level ([session_lifecycle.md](../../guides/session_lifecycle.md),
  "Moving the party"). A joining peer sits behind a load screen while the others play.
- The lobby is the host plus up to four peers (`xrr_max_players` 1..4). A netid is stable
  across a rejoin.
- `peer_nickname` is filled on the host only. A peer learns a nick from the avatar's
  `CInventoryOwner::Name()`. On a peer the host's avatar is keyed by the host's own wire id,
  not 0 (`xrr_proxy_host_avatar_host_id`).
- Per-module leave hooks run from `XrrNetManager::release_player_dummy`
  (`xrr_wounded_on_peer_left` and others).
- `XrrMcmSync::overlay_number` returns 0 for a path that was never pushed. `xrr_wounded.cpp`
  reads a session rule safely: the host reads its own variable, a peer reads the overlay only
  once it has arrived.

**Input and UI**

- `CActor::IR_OnKeyboardPress` returns early while `IsTalking()`, and
  `CActor::IR_OnKeyboardRelease` runs its switch only while alive. `CLevel::IR_OnKeyboardPress`
  / `IR_OnKeyboardRelease` see every key first, before the `level_input` script functors and
  the UI receivers. While a text field has the keyboard, they divert a keyboard press, and its
  release, to the UI ahead of every bind (row X39 of
  [upstream-divergence.md](../../engine/upstream-divergence.md)), so a bind no longer fires
  while typing.
- `CInput::iGetAsyncKeyState` gives the physical key state per tick; `get_action_dik(action)`
  returns the primary binding only, and takes an index for the secondary. Opening the console
  releases every held key through `IR_OnDeactivate`.
- The two existing binds, tag and chat, are listed in a solo game's controls too, and are
  recorded as an accepted divergence (row E11 of
  [upstream-divergence.md](../../engine/upstream-divergence.md)).
- The party panel (`xrr_peer_hud.script`, `UIPeerList`) has one slot per remote player whose
  avatar exists: portrait, name, health. Its window is an `XrrTickWnd`, a C++ `CUIWindow` whose
  children update in C++ every frame and which calls Lua every 500 ms. `Repaint` fills slots in
  order of the players shown, peer indices shift when a player leaves, and it returns early
  with `xrr_show_players_hp` off. On the host the panel exists only once a peer's avatar has
  spawned (`refresh_party`).
- Nameplates (`xrr_render_nameplates`) draw in the render slot for an on-screen, living avatar.
  Render-slot code must not enter Lua.
- No chat command exists; `ChatBox:Send` hands the raw text to `xrr_chat_send`. A nick may
  contain spaces.
- "Dead" for a mod-safe test is `AlreadyDie()`, not `g_Alive()`: a mod writing absolute health
  can leave a downed player below zero for a tick (`owner_grants_rescue`, `xrr_wounded.cpp`).

**Mouth**

- `head_names` holds `head_idle_0` and `head_talk_0` only. NPCs pick the talk clip in
  `CStalkerAnimationManager::assign_head_animation`. `CActor::g_SetAnimation` resolves
  `head_idle_0` once per visual, falls back to it when nothing chose a head motion, and plays
  the head part on its own cycle; a full-body motion overrides all three parts. An avatar's
  `g_SetAnimation` runs from `shedule_Update`, which can be on the `GameThread` task. An outfit
  change calls `ChangeVisual`, and `CActor::OnChangeVisual` rebuilds the motion ids. Whether
  `head_talk_0` resolves on the hero skeleton is †.

**Environment**

- `CCustomZone::Power(dist, radius)` is the zone's hit power at a distance, zero outside its
  effective radius; base radiation fields have `max_start_power` 0.011–0.061
  (`zone_field_radioactive.ltx`). `CActorCondition::GetInjuriousMaterialDamage()` is the
  radioactive-ground term and `GetZoneMaxPower(infl_rad)` the scale the HUD divides it by.
- The HUD's own value (`CUIHudStatesWnd::get_zone_cur_power`) is the maximum of the scaled
  ground term and the unscaled zone power, two scales in one number, and for electric zones it
  is zero until the player is inside the anomaly. It is not used.
- `Level().hud_zones_list` is a `Feel::Touch` list owned by `CLevel`; such a list asserts
  without a level and cannot be held across levels.
- Zones are online on peers and tick there
  ([world_sync_objects.md](../../guides/world_sync_objects.md), "Anomaly zones").
- The "electronics aura" near electric anomalies is not base game or engine: it is the GAMMA
  Dynamic Anomalies Overhaul's script global `pda_glitch_value`.
- Emission and psi-storm state is Lua; the host sends `EMISSION` on the start and end edges,
  and the message carries both (`core/xrr_emission_wire.h`).

## 2. Decisions

| Area | Decision | Reason |
|---|---|---|
| OpenAL ownership | The voice module in `xrRazom` owns its AL sources and buffers in xrSound's context. Three engine additions on the sound core: nine reserved sources, a device generation counter, the reverb slot accessor. | xrSound cannot play PCM, and a second context has nothing to offer in a one-OpenAL image. Without the reservation there is no source to get; the counter is the only reliable signal that AL names died. |
| Threading | No new thread. Capture drain, denoise, encode, send, decode, radio processing and buffer feed run on the main tick. | Main-tick `al*` is safe by frame structure (§1); OpenAL-soft's capture and mixer threads are the real-time edges. The cost is frame-quantised jitter on three hops, which the playback buffer is sized for (§4.3). |
| Wire | One row, `PLAYER_VOICE`, unreliable, reach `NONE`. Peer → host; the host validates the packet and forwards the received bytes to the listeners it chooses. Dispatched ahead of the budget, dropped by age. | The host chooses the listeners of each packet, so no fan-out by reach is wanted; forwarding the bytes as received needs a one-connection raw forward the tree lacks (§4.1). |
| Direct path | The emitter's gain copied: linear falloff × the voice's own volume (the effects volume does not apply) × lerped `get_occlusion`, with the same three AL distance parameters. | A voice at 20 m sounds like an NPC line at 20 m, with no third attenuation model. |
| Radio path | A second, listener-relative source per speaker carrying the same speech after a software radio chain. The path switches, with hysteresis and a short crossfade, on the direct voice's real level (§7.2). | One rule covers distance, walls and a missing avatar: what is too quiet to hear directly arrives by radio. A steady blend of the two sources would comb-filter: they cannot be kept sample-aligned. |
| Radio processing | Software, on the decoded PCM, not EFX. | Per 20 ms frame it is two biquads, a `tanh` and a noise generator. EFX objects die with the context on every device switch, the static would need a noise asset xrRazom does not ship, and interference is a multiply in software. |
| Interference input | One stateless zone query four times a second, no Lua and no HUD value; an emission flag latched in C++ from the existing `EMISSION` edges. | The DAO glitch value exists only with that mod and only in Lua; the HUD's value mixes scales and misses electric zones (§1). |
| Talker UI | A self-updating C++ icon on each party-panel slot, plus a nameplate marker. No separate list. | The panel already shows every remote player with an avatar; its Lua repaint is too slow for speech, so the icon updates in C++. |
| Mouth | A `virtual MotionID xrr_head_motion()` on `CActor` beside `xrr_full_body_motion`; the avatar returns `head_talk_0` while its speaker is talking. No wire traffic. | The head part is already driven per tick with an idle fallback; the hook has the shape of the existing ones. |
| Noise suppression and open mic | RNNoise; its speech probability drives the open-mic gate. | 48 kHz / 10 ms frames divide Opus's 20 ms; one library gives denoise and the gate signal. Open mic without a gate is not offered, so it lands with denoise. |
| Vendoring | libopus and RNNoise as `StaticLibrary` projects under `src/3rd party/`, built like `OpenAL-new` (`MultiThreadedDLL`), from pinned release tarballs, with their licence texts. | Every project in the solution is static; nothing new lands in `bin`. RNNoise's weights are generated and absent from its git tree. |
| Mute | Session-only, keyed by netid, in the voice module, on every machine. | `XrrPeerDb` is host-only and world-scoped; mute is a listener's preference. |

Not included: echo cancellation (open mic assumes headphones, said in the option text),
automatic gain control, per-player volume, a mic level meter, a separate radio key (decided
against, §11), a loudness meter on the talking icon.

## 3. Architecture

```
 speaker                                  host                         listener
 capture 48 kHz mono                      PLAYER_VOICE handler         PLAYER_VOICE handler
 [denoise + gate]        PLAYER_VOICE     drop by age, validate,       drop by age, validate,
 loudness, interference  ─unreliable──▶   verify sender, rate cap      reorder, opus_decode (+PLC)
 opus_encode 20 ms                        per chosen listener:   ───▶  ├─ direct source at the head bone
 2 frames per packet                      forward the raw bytes        └─ radio source, listener-relative
                                                                            (band-pass, clip, noise)
```

The host is a speaker and a listener like any peer. One function, `relay(speaker, raw, origin)`,
serves both a packet received from a peer and the host's own: it forwards to the chosen
listeners and, unless the host is the speaker, plays the packet locally. The host never decodes
in order to forward. The local player is never a source on its own machine.

`xrr_voice_tick()` is called from `run_host_frame_polls` and `run_peer_frame_polls`. Per tick:

1. If `Sound->device_generation()` moved, drop every AL name and rebuild sources and buffers.
2. Reconcile the transmit state (§4.4); open or close the capture device; poll its connection.
3. Drain capture into a PCM ring; per complete 20 ms frame: denoise and gate (stage 3), measure
   loudness, encode. Send when two frames are ready (cap six).
4. Per remote speaker: end the utterance if no packet came for 300 ms; decode in order into AL
   buffers up to the target depth; re-play a source that underran; update position and gains;
   stop the sources when the utterance has drained.

The polls do not run during a level load, so voice pauses on a loading machine; on resume
everything in the capture ring is discarded.

Module, under `src/xrGame/xrRazom/sync/`:

| File | Owns |
|---|---|
| `xrr_voice.h` | Wire constants, `xrr_voice_tick`, the lifecycle hooks, mute, the read-only talker state the UI and the mouth use |
| `xrr_voice_capture.cpp` | Capture device, PCM ring, encoder, loudness, transmit state, denoise and gate, the writer |
| `xrr_voice_play.cpp` | Per-speaker decoder, reorder queue, the two sources, gains, device-generation rebuild |
| `xrr_voice_relay.cpp` | Validation, sender check, rate cap, listener loop |
| `xrr_voice_radio.cpp` | The radio chain, and what interference does to it (stages 4–5) |
| `xrr_voice_interference.cpp` | The interference inputs: the zone pass, the emission latch (stage 5) |
| `ui/xrr_voice_icon.cpp` | `XrrVoiceIcon`, the party-panel icon |

No Lua handler, and no Lua on any per-frame voice path.

### 3.1 Sound core additions (engine feature)

All three are what a foreign owner of AL sources needs and are correct with no co-op session,
so they are ungated, in their own commit, with a row in
[upstream-divergence.md](../../engine/upstream-divergence.md).

- **Reserved sources.** `_initialize` stops creating targets nine short of the device's source
  limit (`ALC_MONO_SOURCES`), so nine stay free in the first context and in every one
  `switch_device` builds: two per remote speaker and one for the microphone self-test (eight at
  stage 0, raised at stage 4).
- **Device generation.** A `u32` on `CSoundRender_Core` incremented wherever a context is made
  current or destroyed (`_initialize`, `switch_device`, `_clear`), exposed as
  `CSound_manager_interface::device_generation()`.
- **Reverb slot.** `CSound_manager_interface::reverb_slot()`, implemented in
  `CSoundRender_CoreA`: the aux slot while EFX is supported in the current context, else
  `u32(-1)`. It must test the support flag, not the stored name.

The notification client ignores capture devices; the voice module handles capture loss itself
(§4.3).

## 4. Stage 1: proximity voice, push-to-talk, talker UI

### 4.1 Wire

`net/xrr_msg_table.h`, player-sync section:

```
XRR_MSG( PLAYER_VOICE, 0, ANY, NONE, LEVEL, "PLAYER_VOICE" )  // Opus frames; host forwards the raw bytes per listener
```

| Field | Type | Meaning |
|---|---|---|
| `speaker_netid` | u64 | 0 = host, as chat sends it. The host refuses a peer packet through `xrr_sent_by`. A peer maps 0 to the host avatar's registry key before the avatar lookup and the mute table. |
| `seq` | u16 | Per-speaker packet counter, wraps |
| `flags` | u8 | bit0 = end of utterance; bit1 reserved for in-band FEC |
| `loudness` | u8 | RMS of the packet's PCM, dBFS mapped, 0 = silence. Read without decoding by the UI, the mouth and §9. |
| `interference` | u8 | The speaker's own interference level (§8). Sent as 0 until stage 5, so that stage changes no payload. |
| `frame_count` | u8 | 1..6 |
| `frame_count ×` `{ u8 len; u8 data[len] }` | | Opus, 48 kHz mono, 20 ms each |

Encoder: `OPUS_APPLICATION_VOIP`, 24 kbit/s constrained VBR, complexity 5, DTX and FEC off;
with two frames in a packet, in-band FEC would recover half of a lost packet at best. The
nominal two-frame packet is about 135 B and the six-frame cap about 440 B, under
`XRR_BULK_CHUNK_BYTES`.

Validation, on the host before forwarding and again on every listener before decoding:
`frame_count` in 1..6, every `len` at least 1, the frames end exactly at the packet's end, the
whole packet no larger than 600 B. A packet that fails is dropped. The host also caps each
sender at 60 packets a second and drops the excess; voice is exempt from the dispatch budget,
so without a cap a flood is unbounded main-thread work multiplied by the listener count.

Dispatch: in `dispatch_pending`, a pass beside the `JOIN_PRE_COMPLETE` one handles every
`PLAYER_VOICE` ahead of the budget; a deferred voice packet would be a gap. That pass drops a
packet that waited more than 300 ms in the queue (`recv_ms`), on the host and on peers, so the
backlog a hitch or a load builds up is never played or forwarded as live speech.

Sending: writer `xrr_voice_send_packet` in `xrr_voice_capture.cpp`, unreliable with
`no_nagle`. Reader cases in `xrr_dispatch_player_sync_up` / `_down` calling
`handle_player_voice`. Forwarding needs one addition to `net/xrr_send.*`: a raw unreliable
send of a received packet to one connection, the single-listener form of
`xrr_relay_unreliable`. The voice module counts forwards per listener itself and prints them
with `xrr_rpc_stats`, since the dispatcher's out-stats are per type.

### 4.2 Relay and lifecycle

Host, per packet: for every other player that `is_live`, resolve both avatars
(`dummies().avatar_id` → `Level().Objects.net_Find`, the host's own actor for the host) and
forward when both exist, neither is being destroyed and the distance is within the voice range.
Stage 4 changes the test (§7.1).

- Joining peer: not live, so nothing is forwarded to it and it produces nothing.
- Level transition: lookups fail on the host and packets drop; a peer's dispatch is gated until
  it is live again, and the age drop discards what queued meanwhile.
- **A stream ends without its last packet.** No packet for 300 ms ends the utterance: the
  sources drain and stop, the talking state clears. This covers a disconnect, a lost
  end-of-utterance packet and a transition.
- **A stream restarts.** A `seq` that arrives after a second of silence starts a new stream
  whatever its value: decoder reset, reorder queue cleared. Within a stream, a packet older
  than the last decoded one is dropped.
- **A player leaves.** `xrr_voice_on_peer_left(netid)` from `release_player_dummy`, beside the
  other modules' hooks, on both roles: that speaker's decoder, sources and mute entry go. A
  rejoining player keeps its netid, so stale stream state would otherwise swallow its packets.
- A dead player does not talk, on either path: the transmit state is forced off while the
  local actor `AlreadyDie()` (§4.4). A dead player still hears. A downed player is alive and
  talks.
- Session end and application exit: `xrr_voice_end_session()` in `reset_session_modules` and
  from `xrr_net_global_shutdown`: capture closed, sources and buffers deleted, decoders freed.

Bandwidth, per active speaker and direction: 25 packets/s × (135 B + ~48 B of headers) ≈
4.6 kB/s. A peer's downlink with four others talking is ≈ 18 kB/s; the host's uplink with all
five talking to everyone is ≈ 73 kB/s, far under the 4 MiB/s send-rate ceiling.

### 4.3 Capture and playback

Capture: `alcCaptureOpenDevice(name_or_NULL, 48000, AL_FORMAT_MONO16, 48000)`, opened on the
first transmission of a session, closed at session end or when the device setting changes.
A lost device raises no error from `alcCaptureSamples`; the tick polls
`alcGetIntegerv(device, ALC_CONNECTED)`, closes a disconnected device and retries every 2 s.
A full capture ring drops the newest samples, so after any stall the ring's content is
discarded whole. Device names come from `alcGetString(NULL, ALC_CAPTURE_DEVICE_SPECIFIER)`.

Per remote speaker: one Opus decoder, a reorder queue of four packets, AL buffers for 300 ms.

- **Depth.** The AL queue is the jitter buffer. Its target is not fixed: a packet waits up to
  one frame on the speaker, one on the host and one on the listener, so the target is
  `80 ms + measured arrival jitter + two local frame times`, clamped to 80–240 ms and
  re-evaluated per utterance.
- **Underrun.** A source OpenAL stopped on an empty queue is re-played once buffers are queued
  again, as `CSoundRender_TargetA::update` does for a target.
- **Loss.** A missing packet waits one tick, then PLC frames stand in. More than three
  consecutive missing frames reset the decoder; audio already queued is kept.
- **Backlog and drift.** When the queue is more than two frames over target, one frame is
  dropped. That also absorbs the difference between the speaker's capture clock and the
  listener's output clock.
- Latency, mouth to ear: about 270 ms at 60 fps, more on a 30 fps host †. OpenAL's own
  mix-ahead is part of it and is the device's setting, not the module's.

Direct source, each tick while playing:

- Position: the avatar's `bip01_head` transform, the bone id cached per object as nameplates
  do; `Position() + 1.6 m` without a visual. Written with the engine's z-flip.
- `AL_REFERENCE_DISTANCE` 2 m, `AL_MAX_DISTANCE` = range, `AL_ROLLOFF_FACTOR` = `psSoundRolloff`.
- `AL_GAIN = voice_volume × psSoundVFactor × lin × occ` (0..2): `lin` the emitter's
  linear falloff, `occ` its lerped `get_occlusion` with a per-speaker occluder cache, the ray
  every third tick.
- Doppler off (`AL_DOPPLER_FACTOR` 0 on the source †): a walking speaker's voice must not
  shift in pitch.
- Reverb: the direct source sends to the engine's reverb slot on send 0,
  `alSource3i(source, AL_AUXILIARY_SEND_FILTER, slot, 0, AL_FILTER_NULL)`, exactly as
  `CSoundRender_TargetA::render` does for an emitter, so a voice in a tunnel rings like an NPC
  line there. The slot comes from `Sound->reverb_slot()` and is re-read on every source
  rebuild; without one the source sends to `AL_EFFECTSLOT_NULL`.

### 4.4 Input

- Bind `kXRR_VOICE_PTT` (`xr_level_controller.h/.cpp`, `{"xrr_voice_ptt", kXRR_VOICE_PTT, _sp}`)
  and `<command id="kb_xrr_voice_ptt" exe="xrr_voice_ptt"/>` in `KB_GROUP`
  (`modxml_xrr_options.script`). Like tag and chat, the row shows in a solo game's controls;
  the E11 row of upstream-divergence.md is extended in the same commit.
- Edges in `CLevel::IR_OnKeyboardPress` and `IR_OnKeyboardRelease`, below the text-field divert
  and above the script functors and UI receivers, with no `return`:
  `if (action == kXRR_VOICE_PTT) xrr_voice_ptt(down);` declared in `bridge/xrr_bridge_player.h`.
  A no-op without a session or with voice disabled.
- **Typing.** A keyboard press made while a text field has the keyboard never reaches the edge:
  the engine diverts it to the UI ([ui.md](../../engine/ui.md#script-windows)). Mouse buttons are
  not diverted, so a mouse-bound talk key still reaches the edge; the press edge can gate on
  `!IsTextInputFocused()` if mouse-bound PTT should not blip before the per-tick reconcile, which
  ends a transmission in progress when `CurrentGameUI()->IsTextInputFocused()` turns true.
- **Inventory, PDA, dialogs.** Transmission continues; talking while looting is the point of
  taking the edge in `CLevel`. The console releases every held key itself.
- Safety net: the tick reads the physical state of both bindings of the action
  (`get_action_dik(action, 0)` and `(action, 1)`) and forces release when neither is down, or
  when the main menu is active. Whatever edge was swallowed, transmission stops within a frame.
- The same reconcile blocks transmission, in push-to-talk and open mic alike, while the local
  actor `AlreadyDie()`; the last packet carries the end-of-utterance flag.

### 4.5 Talker UI

A speaker is *talking* while its source plays and the newest `loudness` is above a threshold,
held 150 ms. The voice module keeps, per speaker, that flag and the path (direct or radio),
written on the main tick.

**Party panel.** The talking state is shown on the party panel (`xrr_peer_hud.script`). The
panel's Lua repaint runs every 500 ms and cannot follow speech, so the icon is a C++ widget
that updates itself, the way `XrrTickWnd` exists to avoid a per-frame Lua `Update`:

- `XrrVoiceIcon` (`ui/xrr_voice_icon.cpp`), a `CUIStatic` subclass exported to Lua beside
  `XrrTickWnd`. Its `Update()` reads the voice state for the player it is bound to and sets its
  own texture, colour and visibility. No Lua runs per frame. `Update` runs with the HUD or on
  the `GameThread` task, both after the main tick wrote the state.
- `UIPeerList:InitControls` creates one per slot, attached to `slot.base` with `AttachChild`
  and auto-delete so the window owns it †, placed on the portrait's top-right corner from
  `slot.icon`'s own rectangle, so it follows a HUD restyle as the rest of the slot does †.
- `UIPeerList:Repaint` binds it by netid, `slot.voice:SetPeer(netid_string)`, from
  `GetPeerNetidAt`, only when the slot's player changed. A peer index would point at another
  player for up to a repaint after someone leaves.
- One more instance in self mode, a child of the panel's `dialog` placed under the bottom slot,
  shows the local mic state. The panel has no slot for the local player.

| State | Icon | Colour |
|---|---|---|
| Heard directly | speaker | white |
| Heard on the radio | radio | the chat's nick amber |
| Talking, muted by the local player | crossed speaker | the panel's dead-state grey |
| Local player transmitting | microphone | green |
| Local mic muted (stage 3) | crossed microphone | the panel's wounded red |

- The icon shows while the speaker is talking and through the 150 ms hangover.
- During interference (stage 5) the radio icon's alpha flickers with the level.
- The local icon is absent while idle; the muted state stays for as long as the mic is muted.
- The dead and wounded tints of the slot are unchanged.

Limits:

- A slot exists only for a player whose avatar exists on this machine. A speaker heard by
  radio with no avatar here has no slot and is not identified; with every player on one level
  that is a transient state.
- The slots, and their icons with them, are hidden by `xrr_show_players_hp` off or a hidden
  HUD.
- The local mic icon must show whenever the HUD is shown in a session. `Repaint` therefore
  sets its visibility before its early return for `xrr_show_players_hp`. On the host the panel
  does not exist before the first peer's avatar spawns; there is nobody to talk to then.

**Nameplate marker**, in `xrr_render_nameplates`: the same icon to the left of a talking
avatar's nick, the crossed speaker for as long as that player is muted. It follows the
nameplate's own rules, so it is absent with nameplates off or for a dead avatar. It reads the
same voice state, plain C++, in the render slot.

The icons are five white glyphs in one texture, tinted by colour; the art is a placeholder
until drawn.

### 4.6 Settings, mute, strings

| Variable | Kind | Default | Where |
|---|---|---|---|
| `xrr_voice_enable` | `CCC_XrrMask` | on | Sound page |
| `xrr_voice_device` | a string variable holding the device name, with a token list for the options, as `CCC_soundDevice` does | empty = default device | Sound page; a `list` row whose `content` functor is assigned after building, as `ui_options_modded_exes.script` does for `snd_device` |
| `xrr_voice_volume` | `CCC_Integer` 0..100 | 100 | Sound page |
| `xrr_voice_range` | `CCC_Integer` 5..100 m | 30 | Session page; a `SESSION_RULES` entry |

- A saved device that no longer exists falls back to the default device. OpenAL returns device
  names in UTF-8 and the options and `user.ltx` are cp1251 in practice, so a non-ASCII name
  needs conversion both ways †.
- The range is read in C++ the way `xrr_wounded.cpp` reads its rules: the host reads its own
  variable; a peer reads the overlay once it has arrived, its own variable before. A bare
  `overlay_number` would read 0 m before the first push.

Mute: `/mute <nick>` and `/unmute <nick>`, recognised at the top of `xrr_chat_send` so a command
never goes on the wire. The rest of the line is the nick. It resolves to a netid through the
avatars' names, so a player with no avatar here cannot be muted. A muted speaker's packets are
dropped at the receiver.

Strings in eng, rus and ukr (`ui_xrrazom.xml`, the cp1251 tables spliced, not edited):
`kb_xrr_voice_ptt`, the option captions and descriptions, `st_xrr_voice_muted`,
`st_xrr_voice_unmuted`, `st_xrr_voice_no_such_player`.

Options layout. Sound page, after Text chat and Chat sound, in this order: Voice chat, Microphone
(list), Voice volume, Radio volume, Radio noise, Microphone volume, Voice mode (drop-down: Push to
talk / Open microphone), Open microphone sensitivity (enabled only in open-microphone mode), Noise
suppression, the Test microphone button. Session page, after the other rows:
Voice range, Radio, Radio interference; locked on peers like the other session
rules. Controls: one key in the mod's keybind group, "Co-op voice chat (talk / mute)": held to talk
in push-to-talk mode, a toggle that mutes and unmutes the microphone in open-microphone mode.

### 4.7 Files

Add: the module files (§3), `src/3rd party/opus/` with its vcxproj and licence, the HUD icon
texture.

| File | Edit | Class |
|---|---|---|
| `xrSound/Sound.h`, `SoundRender_Core.h`, `SoundRender_CoreA.h/.cpp` | reserved sources, device generation, reverb slot accessor | engine feature, own commit, divergence row |
| `xrGame/xr_level_controller.h/.cpp` | bind row | ungated, shows in solo; E11 divergence row extended |
| `xrGame/Level_input.cpp` | two edge calls | co-op hook; the bridge function gates |
| `xrRazom/bridge/xrr_bridge_player.h` | `xrr_voice_ptt` | |
| `xrRazom/core/xrr_settings.*`, `xrr_console_commands.cpp` | flags, variables | |
| `xrRazom/net/xrr_msg_table.h`, `xrr_rpc_player_sync.cpp`, `xrr_net_rpc.cpp` | row, reader cases, exempt pass with the age drop | |
| `xrRazom/net/xrr_send.*` | raw unreliable forward to one connection | |
| `xrRazom/net/xrr_net_manager.cpp` | tick in both poll lists; end-session, peer-left and shutdown calls | |
| `xrRazom/ui/xrr_nameplates.cpp` | marker | |
| `xrr_peer_hud.script` | one `XrrVoiceIcon` per slot and one for the local mic; `Repaint` reordered | Lua binds it at repaint only |
| `xrRazom/sync/xrr_chat.cpp` | `/mute` | |
| `xrRazom/xrRazom.vcxproj` | OpenAL and opus include paths, `AL_LIBTYPE_STATIC` | |
| `xrEngine/xrEngine.vcxproj`, `src/engine.sln` | opus project reference | divergence row for the vendored library |
| `modxml_xrr_options.script`, `xrr_travel_settings_authority.script` | options, keybind, range rule | |

### 4.8 Test gates

Host and one peer unless stated.

1. Peer holds the key and talks: the host hears it from the avatar's head, the source follows
   the avatar, the icon on the peer's panel slot and the nameplate marker appear and clear,
   and the peer sees its own microphone icon. On GAMMA's restyled companion panel the icon
   still sits on the portrait.
2. Host talks: the peer hears it from the host's avatar.
3. Walk apart past the range: silence, and the voice module's forward count for that listener
   stops. Walk back: voice returns without a new press.
4. Speaker behind a wall: quieter, no cut-out.
5. Change the Windows default output device mid-session, and change `snd_device` from the
   options: voice continues within a second each time.
6. Master volume and `xrr_voice_volume` each scale the voice; the effects volume does not. A speaker in a
   tunnel or hall has the room's reverb, as an NPC line there does, and keeps it after a device
   switch.
7. `/mute nick` silences that speaker only and shows the crossed icon; `/unmute` restores. A
   nick with a space works.
8. Speaker dies mid-hold, opens the console mid-hold: transmission stops within a frame each
   time. Opening the inventory or the PDA mid-hold does not stop it. A dead player pressing the
   key sends nothing and still hears the others; a downed player talks.
9. With the talk key bound to a letter, typing that letter in the chat box transmits nothing;
   opening the chat box mid-hold ends the transmission.
10. The talk key on the secondary binding holds a transmission as the primary does.
11. Level transition while someone talks: voice resumes on the new level without a re-press,
    and nothing said during the load is played afterwards.
12. The host saves while a peer talks: the hitch is a short gap, not delayed speech.
13. A speaker disconnects mid-word: its voice, icon and mouth stop within half a second. It
    rejoins and talks: it is heard at once.
14. Solo game on the same build: no capture device opened, no voice log lines.
15. A machine at 15 fps as speaker and as listener: no gaps as speaker, occasional PLC but no
    restart as listener.
16. Unplug and replug a USB mic mid-session: capture recovers.
17. Three players: A talks, B in range hears, C out of range does not, and the forward counters
    show one forward per packet. This is the first per-listener relay in the tree.
18. With `snd_targets` at its maximum and a busy scene, voice still gets its sources.

## 5. Stage 2: mouth movement

- `Actor.h`: `virtual MotionID xrr_head_motion() { return MotionID(); }` beside
  `xrr_full_body_motion`.
- `CActor::g_SetAnimation`: `if (!M_head) M_head = xrr_head_motion();` before the idle
  fallback. The base returns invalid, so the local player's path is unchanged. A full-body
  motion still wins.
- `CXrrPeerAvatar::xrr_head_motion()` returns the talk clip while the voice module reports its
  speaker talking. The clip id is resolved with `ID_Cycle_Safe("head_talk_0")` in an
  `OnChangeVisual` override, so an outfit change refreshes it; a missing clip is logged once.
- The talking flag is one atomic word per speaker: `g_SetAnimation` can run on the
  `GameThread` task.
- The mouth follows speech on both paths: a player heard by radio who is in view still moves
  their mouth.

Gates: each side sees the other's mouth move while they talk and stop about 150 ms after; the
mouth still moves after the speaker changes outfit; the local player's own view is untouched;
talking during a gesture keeps the gesture; the log line for a missing clip does not appear on
the base game, with the XRMPE and xAGNA animation packs, or on GAMMA.

## 6. Stage 3: noise suppression, open mic, mic toggle

RNNoise over speexdsp: an RNN model that handles keyboards and fans, a per-frame speech
probability from the same pass, 480-sample frames that divide Opus's. speexdsp's one advantage
is an echo canceller, which is out of scope. Vendored as `src/3rd party/rnnoise/`.

Per 10 ms frame: denoise in place, take the speech probability `p`.

- The gate opens when `p > 0.6` on two consecutive frames and closes when `p < 0.3` for a
  400 ms hangover. The packet that closes it carries the end-of-utterance flag.
- As built, `p > 0.6` and `p < 0.3` are the thresholds at the default sensitivity. The player's
  `xrr_voice_sensitivity` (0..100, default 50) shifts them in `update_gate`
  (`xrr_voice_capture.cpp`): open = 0.6 + 0.3 × (50 − s) / 50, close = open × 0.5, so 50 gives
  0.6 / 0.3, 0 gives 0.9 / 0.45 and 100 gives 0.3 / 0.15. It has no effect in push-to-talk mode.
- Open mic transmits while the gate is open. Push-to-talk ignores the gate. Denoise runs in
  both modes.
- The typing and death rules of §4.4 apply to open mic as they do to the key.

Mic toggle: no second bind. In open mic a press of the talk key, through the same
`CLevel::IR_OnKeyboardPress` edge, flips a session-scoped *mic muted* state that blocks
transmission, so it works while dead or in a dialog and is ignored while a text field has the
keyboard; the local mic icon shows it. Mute exists only in open mic: push-to-talk clears it.

| Variable | Kind | Default |
|---|---|---|
| `xrr_voice_mode` | `CCC_Token`, `ptt` \| `open` | `ptt` |
| `xrr_voice_denoise` | `CCC_XrrMask` | on |
| `xrr_voice_sensitivity` | `CCC_Integer` 0..100 | 50 |

Strings: the talk key's caption names both uses; the Voice mode list's caption, description and
two entries; the denoise caption and description. The mode description says open mic assumes
headphones.

Gates: typing beside the mic does not open the gate; speech opens it within about 100 ms and
it closes about 400 ms after the last word; toggling denoise is audible on the listener; the
toggle silences an open mic and the local mic icon shows it; with denoise on, the voice tick
stays under 0.5 ms per frame on the host (Optick, `ProfiledDX11`).

## 7. Stage 4: radio

### 7.1 Who receives

A session rule, `voice_radio`, backed by `xrr_voice_radio` (`CCC_XrrMask`, default on). With it
on, the host forwards every packet to every live listener, with no range test, and also when
an avatar does not resolve. With it off, the stage-1 range test stands. The bandwidth worst
case of §4.2 becomes the ordinary case of a lobby where everyone talks; the figures do not
change.

The listener, not the host, decides how each packet is heard.

### 7.2 Choosing the path

`d` is the level the listener hears the direct voice at, before the volume settings: all three
attenuation stages of §1 multiplied.

```
d = lin × inv × occ
lin = (range − dist) / (range − 2)                       the emitter's linear falloff
inv = 2 / (2 + psSoundRolloff × (dist − 2)), dist ≥ 2    OpenAL's inverse-clamped model
occ = the lerped get_occlusion value
```

The path is a two-state switch with hysteresis, not a blend:

- direct → radio when `d` stays below 0.12 for 300 ms;
- radio → direct when `d` stays above 0.20 for 300 ms;
- each switch crossfades the two sources over 200 ms;
- no avatar for the speaker: radio.

With the default 30 m range in the open, 0.12 falls near 12 m and 0.20 near 9 m. A wall
multiplies `d` by the one occlusion constant, which pulls the switch in to about 7 m; walls are
not graded, so a thin partition and a bunker wall behave alike on a level without a
sound-occlusion model. The thresholds are tuned in testing: they are where direct speech stops
being intelligible, not where it becomes inaudible.

The two sources are never meant to play together for longer than the crossfade. They cannot be
sample-aligned: the direct source goes through HRTF, which delays each ear, and a restart of a
playing source replays its queue. The radio source is fed only from the moment it is needed and
starts with the frames of that moment.

### 7.3 Radio chain

On each decoded 20 ms frame, into the radio source's buffer:

1. Band-pass 300–3000 Hz: a high-pass and a low-pass biquad.
2. Drive and `tanh` soft clip, then gain make-up.
3. Add band-limited noise at a low floor.
4. A short noise burst on the first frame the radio carries and on the last: the squelch.

State per speaker: two biquads and a noise generator, reset when the radio path starts. PLC
frames go through the chain like decoded ones, so the filter state stays continuous. The radio
source is listener-relative (`AL_SOURCE_RELATIVE`, position zero, rolloff 0), with no reverb
send and no doppler, gain `voice_volume × radio_volume × psSoundVFactor`
times the crossfade weight. Static is heard only while someone transmits. The chain does not
run while the path is direct.

Settings: session rule `voice_radio`; player `xrr_voice_radio_volume` (0..100, default 80) and
`xrr_voice_radio_noise` (0..100, default 100; see §7.4).

Gates: walking away from a talking player, the voice switches to the radio while it is still
intelligible, with no silent stretch before the switch and no audible doubling longer than the
crossfade; walking back reverses it; standing at the switch distance, or beside a doorway, the
path does not chatter; a speaker behind a wall switches to radio closer than one in the open;
the panel icon switches with the path; `voice_radio` off restores stage-1 silence past the
range; a three-player run where one listener is near and one far hears direct and radio at
once; a speaker whose peer is behind its load screen is neither heard by it nor broken for the
others.

### 7.4 As built

Where the code departs from §7.1–7.3 (mechanism in
[voice_chat.md](../../guides/voice_chat.md#radio)):

- **Sources.** Four remote speakers with two sources each plus the self-test's need nine; the
  engine's reservation was raised from eight to nine (row E14).
- **The switch replays the queue.** The radio source is not fed "only from the moment it is
  needed": the frames still queued on the old source, which the listener has not heard, are kept as
  PCM and replayed on the new source, which starts at the old one's `AL_SAMPLE_OFFSET`. The
  crossfade then starts at once, with the same speech on both within a mixer update, instead of
  waiting for the new source to buffer. The radio chain runs over those frames at the switch.
- **No dwell when nothing is heard.** The 300 ms hold is waived when the path's source is not
  playing yet (an utterance's start), when the speaker has no avatar, and when the rule is off.
- **Noise before the filters.** The noise floor and the squelch are added before the band-pass and
  the clip, so one filter pair band-limits both.
- **Squelch.** The closing burst is an extra frame queued after the utterance's last frame, also
  after a 300 ms timeout; a switch from radio to direct fades out without it.
- **Radio noise.** The listener's `xrr_voice_radio_noise` (0..100, default 100, read through
  `xrr_voice_radio_noise()` in `xrr_voice_play.cpp`) scales the squelch bursts and the baseline hiss,
  the hiss at interference 0, in `xrr_voice_radio_process` (`xrr_voice_radio.cpp`). What interference
  adds (extra hiss, crackle, dropouts, band narrowing, speech fade) stays at full strength.
- **The peer reads the rule.** A listener in range with the rule off stays direct, so `voice_radio`
  is read on peers through the overlay as well as by the host's relay.
- **Wire.** Nothing on the wire changed; no protocol bump.

## 8. Stage 5: radio interference

An interference level `i` in 0..1, computed on each machine for its own player, 4 times a
second:

```
i = max( radiation, electric, emission )
```

Radiation and electric come from one stateless pass:
`Level().ObjectSpace.GetNearest(list, actor position, 15 m, nullptr)`, then every
`CCustomZone` in the list by hit type. Nothing is held between passes, so there is no list to
own across a level change. The query returns a large field whose centre is further than 15 m
(§8.1).

- `radiation` = the larger of two terms on one scale: the ground term
  `GetInjuriousMaterialDamage() / GetZoneMaxPower(infl_rad)`, and for each zone with
  `eHitTypeRadiation`, `Power(dist, radius) / GetZoneMaxPower(infl_rad)`; clamped to 1.
- `electric` = `1 − dist / 15` to the nearest zone with `eHitTypeShock`, from
  `CalcDistanceTo`. Mod-replaced electric zones that report another hit type are missed †.
- `emission` = 1 while a C++ flag latched from the `EMISSION` start and end edges is set, on
  the host where it sends them and on a peer where it applies them. A save loaded mid-emission
  and a peer joining during one are covered: every message carries the whole state (§8.1).

A listener applies `max(own i, the packet's interference byte)`: static comes from either end
of the link. Effect on the radio chain only; the direct voice is untouched:

- noise level rises with `i`;
- the band narrows;
- dropouts: frames attenuated at random, more often and longer as `i` rises;
- at `i` near 1 (an emission) speech is barely intelligible.

Session rule `voice_interference`, backed by `xrr_voice_interference` (`CCC_XrrMask`, default
on).

Gates: standing in a radiation field, on radioactive ground, or within a few metres of an
electric anomaly, adds audible static to incoming radio and to that player's outgoing radio as
heard by a clean listener, graded with the field's strength and never jumping to full on weak
ground; moving out clears it within a second; an emission degrades all radio and it recovers
at the end; direct voice next to an anomaly is clean; on GAMMA with Dynamic Anomalies Overhaul
the electric input still triggers.

### 8.1 As built

Mechanism in [voice_chat.md](../../guides/voice_chat.md#interference); all of it is †.

- **The † items, resolved by reading.** `CObjectSpace::GetNearest` (`xr_area.cpp`) keeps every
  collideable object whose bounding sphere intersects the query sphere, so a field whose centre is
  beyond 15 m but whose shape reaches the player is returned; the radius stays 15 m. Every
  `EMISSION` carries the manager's full state, not only an edge, and the host's schedule push sends
  one on the first manager update of every session and Lua VM, so the flag is latched from each
  message: a save loaded mid-emission seeds the host within a second of hosting, and a joining peer
  is seeded by `EMISSION_SYNC_WITH` in its join sync.
- **Psi-storms** count as an emission: two flags, one per manager, either sets the term.
- **Zones** that are disabled are skipped. The ground term is not taken in a vehicle, where the
  actor's movement character is destroyed and its material index stale, nor for a dead actor.
- **Smoothing** is at the listener, per 20 ms of audio with a time constant of about 200 ms, on
  `max(own, packet)`; the speaker stamps the raw value. The first frame after a chain reset takes the
  level as is.
- **Effects** beyond the noise, the band and the dropouts: crackle, and the speech fading by up to
  half at full level. Dropouts attenuate the speech, not the noise.
- **The plain radio is louder.** In-game feedback on stage 4 asked for more static: the hiss is
  about −31 dBFS at the output, the band is 400–2600 Hz with Q 0.9, the drive is ×6, and the
  squelch is a 40 ms opening and a 130 ms closing burst, the closing one queued as silent frames
  behind the last. An ending utterance whose last packet is a second old (the tick paused for a
  load or a hitch) is stopped with what is left, so no stray squelch plays after the world resumes.
- **Not built:** the radio icon's flicker with the level (§4.5).
- **Wire.** The `interference` byte was already in the payload; it is filled now. No protocol bump.

## 9. Follow-up: host NPCs hear players

`IGame_Level::SoundEvent_Register` needs a `ref_sound` with live feedback, which voice does not
have. A host-only function in the voice module repeats its loop with the values the relay
already holds: a `g_SpatialSpace` box query over `STYPE_REACTTOSOUND` within the voice range,
power from distance, the packet's `loudness` and `get_occlusion_to`, then
`feel_sound_new(who, SOUND_TYPE_MONSTER_TALKING, nullptr, pos, power)`, throttled per speaker.
`get_occlusion_to` is otherwise called on the `GameThread` task, so the call site must be
checked against it. Radio does not change this: NPCs hear the speaker's position, not the
listeners'.

## 10. Plan

| Stage | Delivers | Engine edits | Depends on |
|---|---|---|---|
| 0 | libopus vendored and linking; the three sound-core additions | reserved sources, device generation, reverb slot (engine feature, own commit) | — |
| 1 | Proximity voice, push-to-talk, party-panel talking icons, nameplate marker, settings, mute | bind, two input edges | 0 |
| 2 | Mouth | `xrr_head_motion` hook | 1 |
| 3 | RNNoise, open mic, mic toggle | second bind | 1 |
| 4 | Radio path | reserved sources 8 → 9 | 1 |
| 5 | Interference | none | 4 |

Stages 2, 3 and 4 are independent of one another. No stage changes the payload of an earlier
one. Each stage is its own commit set after its gates pass in-game; stages 1 and 4 also need
the three-player run and a GAMMA run. The guide for the shipped mechanism (`docs/guides/`) is
written with stage 1 and extended per stage.

## 11. Decisions and unknowns

Decided:

1. **One talk key.** Everything said goes to whoever cannot hear it directly; no separate
   radio key.
2. **Dead players** do not talk and still hear.
3. **Reverb.** The direct voice goes through the engine's reverb, the radio does not.
4. **Talker UI** lives on the party panel, not in a separate list.
5. **Inventory and PDA** do not interrupt a transmission.

This design's picks, open to change:

1. **Downed players** talk and hear.
2. **Default binds.** Both unbound, as the tag and chat binds are
   ([hosting_guide.md](../../guides/hosting_guide.md)); voice then does nothing until a key is
   chosen. Shipping a default for the hold key is the alternative.
3. **A muted speaker's mouth and icon.** The mouth still moves; the panel slot and the
   nameplate show the crossed speaker in grey, so the listener sees who is talking unheard.

Unknowns, each settled by the named gate:

| Unknown | Settled by |
|---|---|
| `ALC_CONNECTED` on a capture device after an unplug | Stage 1 gate 16; if it stays connected, add capture to the notification client |
| The test for "a text field has the keyboard" | Settled: `IsTextInputFocused` and the engine's text-field divert (X39); gate 9 still owed |
| Ownership of a Lua-created `XrrVoiceIcon` | Read how `XrrTickWnd`'s children are attached; no leak across `refresh_party` cycles |
| Per-source `AL_DOPPLER_FACTOR` in the vendored OpenAL-soft | Read `al/source.cpp` at stage 1 |
| Device names with non-ASCII characters | Stage 1, a Cyrillic-named microphone |
| `head_talk_0` on the hero skeleton and under animation packs | Stage 2 log line |
| Real latency and the buffer target's range | Two-machine clap test at stage 1 |
| The switch thresholds, and a doubled voice during the crossfade | Stage 4 gates |
| Whether `GetNearest` returns large radiation fields | Settled by reading: it tests bounding spheres (§8.1); a stage 5 gate still stands at a field's edge |
| Zone hit types under GAMMA anomaly mods | Stage 5 GAMMA gate |
| Where the emission flag is seeded on a mid-emission load or join | Settled by reading: from every `EMISSION`, which carries the whole state (§8.1) |
| The ground term's scale against real `fInjuriousSpeed` values | Stage 5, standing on radioactive ground |
| Opus and RNNoise build flags against the solution's CRT | Stage 0 build |
