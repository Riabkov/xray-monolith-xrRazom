# Proximity voice chat

**Status: design of record, not started.** Grounded on `develop` @ 500ea9e40 (2026-09-19).
Three stages, each shipped and tested in-game on its own; a fourth item (NPCs hear players)
is sketched only far enough to show the first three don't block it.

1. Proximity voice, push-to-talk: mic → Opus → GNS → decode → jitter buffer → positional
   playback at the speaker's body, distance falloff, geometry occlusion, PTT bind, settings,
   per-player mute.
2. Mouth movement: a talking body plays the head track NPCs use when they speak.
3. Noise suppression and open mic (voice activity detection).

## 0. Premises the code corrected

The design prompt carried four assumptions the tree disagrees with. The design below is built on
what the code does.

- **There is one binary, and one OpenAL.** `xrSound`, `xrGame`, `xrRazom` and `OpenAL-new` are
  all `StaticLibrary` projects (`xrSound.vcxproj:32`, `xrGame.vcxproj:32`,
  `xrRazom/xrRazom.vcxproj:32`, `OpenAL-new.vcxproj:33`); the only `Application` is `xrEngine`
  (`xrEngine.vcxproj:88`), which links `OpenAL32.lib` (`xrEngine.vcxproj:318`) once, for the
  whole image. A voice module in `xrRazom` calling `al*`/`alc*` directly does **not** get a
  second copy of the library: it calls the same OpenAL-soft, in the same device and context
  `xrSound` opened. The "second copy" premise was false, so option (b) (own device + context)
  has no reason to exist and option (a) (an xrSound interface) can shrink to one counter. The
  `soft_oal.dll` in the install `bin` is a base-Anomaly leftover the build never references.
- **The unreliable path is already its own stream.** Per `docs/designs/architecture/xrr_gns_lane_separation.md`
  §2, unreliable messages ride a second, unordered stream independent of the reliable FIFO.
  Voice shares only bandwidth and the 4 MB send buffer (`xrr_net_sockets.cpp:11`) with
  `ALIFE_NPC_STATE_BULK`; there is no head-of-line to separate. Lanes stay unbuilt (§6 of that
  doc).
- **Capture enumeration does not exist.** `ALDeviceList` enumerates render devices only
  (`OpenALDeviceList.cpp:107-115`, `ALC_ALL_DEVICES_SPECIFIER`); nothing in the tree calls
  `alcCaptureOpenDevice` or reads `ALC_CAPTURE_DEVICE_SPECIFIER` (grep of `src/` outside
  `3rd party`). The vendored OpenAL-soft is 1.23.1 (`OpenAL-new/version.h:2`) with WASAPI,
  DirectSound and WinMM backends compiled in (`OpenAL-new/config.h:47,50,53`), so capture is
  available; the enumeration is ours to write.
- **`CActor::IR_OnKeyboardPress` is the wrong home for a hold-to-talk bind.** The press path
  returns before its switch while an NPC dialog is open (`ActorInput.cpp:50`, `IsTalking()`),
  and the release path runs its switch only while `g_Alive()` (`ActorInput.cpp:323`), so a
  player who dies, or opens a dialog, while holding the key would never deliver the release
  and would stay transmitting. The tag and chat binds live there (`ActorInput.cpp:181-190`)
  because they are single-shot toggles; PTT needs both edges and a safety net (§3.5).

## 1. Decisions

| Area | Decision | Reason |
|---|---|---|
| OpenAL ownership (A) | **(c)** The voice module in `xrRazom` uses the `xrSound` device/context directly; the one engine-side addition is a *device generation* counter on the sound core, bumped wherever the context is recreated, so voice sources are rebuilt after a hot-swap. | One process image, one OpenAL (§0). `set_master_volume` already calls `alListenerf` from the main thread (`device.cpp:117,133`, `xrr_net_manager.cpp:490,508`) against the global current context; voice sources are ordinary AL sources under the same listener, so master volume applies by construction and effects volume is a multiplier we read (`Sound.h:34-35`). |
| Threading (B) | **No new thread.** Capture drain, encode, send, decode and AL buffer feed all run on the main tick inside `XrrNetManager::update` → `run_host_frame_polls` / `run_peer_frame_polls` (`net/xrr_net_manager.cpp`). OpenAL-soft's own capture and mixer threads provide the real-time edges; ours only has to keep queues deep enough for one slow frame. | The sound thread runs in lockstep *during render* (`device.cpp:502-560`) and is idle throughout `FrameMove`, so main-tick `al*` calls never race `switch_device` (`SoundRender_CoreA.cpp:298`) or the emitter targets. A voice thread would need a mutex against code we don't own and a hand-off for every main-thread lookup (objects, registry, settings) it needs anyway. Voice touches no Lua at all, which is the `engine-mt-thread-lua-race` rule satisfied trivially. |
| Wire and relay (C) | One row, `PLAYER_VOICE`, unreliable. Peer → host via `send_to_host_unreliable`; host forwards the received bytes per listener with `send_rpc_to_conn_unreliable` after a distance test, never decoding. Budget-exempt in `dispatch_pending` like `PLAYER_STATE`, but never coalesced. | The reliable any↔any helper `route_any_to_any` (`xrr_net_manager.cpp:1228`) is the wrong shape three times over: reliable, un-filtered, and relayed to joining peers. Per-listener filtering is the whole point, so the relay is a loop in the handler over existing primitives; no new manager method, no generalisation. |
| Falloff and occlusion (D) | The emitter's own pipeline, copied: linear `(max − d) / (max − min)` gain (`SoundRender_Emitter_FSM.cpp:360-362`) × effects volume × `get_occlusion` lerped (`:375-377`), written to `AL_GAIN`, with `AL_REFERENCE_DISTANCE` / `AL_MAX_DISTANCE` / `AL_ROLLOFF_FACTOR` set exactly as `CSoundRender_TargetA::fill_parameters` does (`SoundRender_TargetA.cpp:166-181`). `max` is the host's `xrr_voice_range`, which is also the host's culling radius. | A voice at 20 m should sound like an NPC line at 20 m. Copying the emitter formula gives that for free and keeps the two attenuation stages (manual gain + OpenAL's distance model) identical to vanilla instead of inventing a third. |
| Codec / capture / transport | Given: libopus; OpenAL-soft capture; no Steam voice; no `xrSound` emitters. | The emitter path only plays `.ogg` sources (`SoundRender_Source_loader.cpp`), confirmed. |
| Mouth (F) | A `virtual MotionID xrr_head_motion()` hook on `CActor` next to the two existing ones (`Actor.h:307,316`); the avatar returns `head_talk_0` while its speaker is talking. Signal = local decoder state, no wire traffic. | `head_talk_0` lives in the base `stalker_animation.omf` the avatar's `stalker_hero_1.ogf` loads, and the avatar's head part is already driven per tick (`ActorAnimation.cpp:841-846`). |
| Denoise / VAD (G) | RNNoise; its per-frame VAD probability drives the gate with hysteresis and a hangover. speexdsp not vendored. | 48 kHz / 10 ms frames map 2:1 onto Opus 20 ms frames; one library, stronger denoise. Revisit only if echo cancellation becomes a requirement. |
| Vendoring (H) | libopus (and later RNNoise) as `StaticLibrary` projects under `src/3rd party/`, referenced from `xrEngine.vcxproj` the way `libogg_static` is (`xrEngine.vcxproj:1102`). No DLL. | Every project in the solution is static; a DLL would be the first and would need the `$XrrRuntimeFiles` list (`lib/xrr-common.ps1:70`) and the release zips touched. |
| Mute | Session-only, keyed by netid, stored in the voice module; not in `XrrPeerDb`. | The peer DB is host-only and world-scoped (`xrr_peer_db.h:58`, `xrr_nameplates.cpp:128-129`); mute is a per-listener preference that exists on every machine. |

## 2. Architecture

### 2.1 Pipeline

```
 sender (any machine)                          host                          listener (any machine)
 ┌────────────────────┐                ┌──────────────────┐          ┌───────────────────────────┐
 │ alcCaptureSamples  │  PLAYER_VOICE  │ handler:         │ per conn │ handler: verify, reorder, │
 │ 48 kHz mono s16    │ ─unreliable──▶ │  verify sender   │ ───────▶ │ opus_decode (+PLC)        │
 │ RMS → loudness     │  to host       │  range test per  │  same    │ AL source at head bone    │
 │ opus_encode 20 ms  │                │  listener, fwd   │  bytes   │ gain = emitter formula    │
 │ 2 frames / packet  │                │  raw (no decode) │          │ ≥ 4 × 20 ms queued        │
 └────────────────────┘                └──────────────────┘          └───────────────────────────┘
```

The host is a sender and a listener like any peer; its own packets skip the network and go
straight to the per-listener forward loop. The local player is never a source on its own
machine.

### 2.2 Where it runs

One call, `xrr_voice_tick()`, added to `XrrNetManager::run_host_frame_polls` and `run_peer_frame_polls`
(`net/xrr_net_manager.cpp`) next to the other per-frame polls. It:

1. Reconciles PTT (§3.5), opens/closes the capture device lazily.
2. Drains capture: `alcGetIntegerv(ALC_CAPTURE_SAMPLES)` → `alcCaptureSamples` into a PCM
   ring; encodes every complete 20 ms frame; sends a packet when ≥ 2 frames are ready (cap 6).
3. Per remote speaker: pulls packets from its reorder queue, decodes into AL buffers until the
   source holds ≥ 4 queued buffers; decodes a PLC frame instead when the queue is below 2 and
   no packet is available; updates position, gain, occlusion; stops the source once the
   end-of-utterance flag has drained or 500 ms pass without a packet.
4. Rebuilds every source if `Sound->device_generation()` changed (§2.3).

Inbound packets reach the handler through `dispatch_pending` on the same tick, so decode
happens at most one frame after arrival. What is *not* on this path: level loads.
`update()` does not run from the loading pump (`pump_join_flow` does, `xrr_net_manager.h:148`),
so voice pauses for the duration of a load on that machine. The capture ring holds one second
(`alcCaptureOpenDevice` buffer argument, `alc.h:235`); on resume anything older than 200 ms is
discarded so a stall never replays stale speech.

### 2.3 Device hot-swap

`switch_device` (`SoundRender_CoreA.cpp:298-366`) is the only context-recreating path in a
running game. It is *requested* from the WASAPI notification thread, which only sets a flag
(`NotificationClient.cpp:75,81`), and *executed* inside `CSoundRender_Core::update`
(`SoundRender_Core_Processor.cpp:27-36`), i.e. on the sound thread while the main thread
renders, or on the main thread when the secondary thread missed its slot (`device.cpp:564-571`).
It destroys the old context after making the new one current (`:349-351`), which invalidates
every AL name the voice module holds. Engine edit, behaviour-neutral:

- `CSoundRender_Core`: `u32 m_device_generation` incremented next to `alcMakeContextCurrent`
  in `_initialize` (`SoundRender_CoreA.cpp:422`) and `switch_device` (`:349`), and in `_clear`
  (`:531`).
- `CSound_manager_interface`: `virtual u32 device_generation() = 0` (`Sound.h`, beside
  `listener_position` at `:433`).

The voice tick compares the counter and regenerates sources and buffers when it moved. No
`xrr_*` guard needed: a counter increment is not a behaviour. Stale AL names between the swap
and the next tick are harmless because the two never overlap (lockstep, §1 B). Note the
notification client ignores capture devices (`NotificationClient.cpp:72`, `eRender` only);
capture-device loss is handled by the voice module itself (§3.4).

### 2.4 Module layout (all under `src/xrGame/xrRazom/sync/`)

| File | Owns |
|---|---|
| `xrr_voice.h` | Wire constants, `xrr_voice_tick`, `xrr_voice_send_*`, mute API, `xrr_voice_is_talking(u16 id)` for stage 2 |
| `xrr_voice_capture.cpp` | Capture device, PCM ring, Opus encoder, loudness, PTT/VAD state, packetiser, `xrr_voice_send_packet` (the writer, `xrr_voice_*` naming per the protocol rules) |
| `xrr_voice_play.cpp` | Per-speaker decoder + reorder queue + AL source; head-bone position; gain; occlusion; talking state; device-generation rebuild |
| `xrr_voice_relay.cpp` (host half of the handler) | Sender verification, range test, forward loop |

Reader: one `case XrrMsgType::PLAYER_VOICE` in `xrr_dispatch_player_sync_msg`
(`xrr_rpc_player_sync.cpp:1332-1357`) calling `xrr_voice_apply_wire(rd, sender, raw)`, which
relays on the host and plays everywhere. No Lua handler: nothing here needs the script side.

## 3. Stage 1: proximity voice, push-to-talk

### 3.1 Wire row

`net/xrr_msg_table.h`, Player-sync section, after `PLAYER_CHAT` (`:133`):

```
XRR_MSG( PLAYER_VOICE, 0, "VOICE" )  // any↔any, unreliable: Opus frames; host forwards raw, range-culled per listener
```

Payload (`XrrWriter`, no type byte):

| Field | Type | Meaning |
|---|---|---|
| `speaker_netid` | u64 | Sender's snetid; **0 = host** (the `PLAYER_CHAT` convention, `xrr_chat.cpp:88`). Host drops a peer packet whose netid ≠ `netid_by_conn(sender)`. |
| `seq` | u16 | Per-speaker packet counter, wraps |
| `flags` | u8 | bit0 = end of utterance (PTT released / VAD closed); bit1 = reserved for in-band FEC; rest 0 |
| `loudness` | u8 | RMS of the packet's PCM before encode, dBFS mapped: 0 = silence, 255 = 0 dBFS. Read by the host without decoding (relay decisions, NPC hearing) and by receivers (mouth, indicator). |
| `frame_count` | u8 | 1..6 |
| `frame_count ×` `{ u8 len; u8 data[len] }` | | Opus, 48 kHz mono, 20 ms each |

Opus encoder: `OPUS_APPLICATION_VOIP`, 24 kbit/s constrained VBR, complexity 5, DTX off (PTT/VAD
gate instead), FEC off in stage 1 (PLC covers single-packet loss; the flag bit is reserved so
enabling FEC later is a payload-compatible change).

Size: header 13 B; a 20 ms frame at 24 kbit/s is ~60 B, so the nominal 2-frame packet is
~135 B and the 6-frame cap is ~440 B, both well under the ~1200 B relay ceiling the AI stream
already respects (`xrr_ai_broadcast.h:7`) and GNS's 512 KB message limit
(`steamnetworkingtypes.h:826`).

Protocol: adding the row needs no `XRR_PROTOCOL_VERSION` bump (table fingerprint). Nothing else
in stages 1–3 changes an existing message or `HELLO`, so no bump anywhere.

### 3.2 Bandwidth budget

Per active speaker, per direction: 25 packets/s × (135 B + ~48 B UDP/IP/GNS) ≈ 4.6 kB/s
(≈ 37 kbit/s). Lobby is host + up to 4 peers (`xrr_max_players` 1..4,
`console_commands.cpp:2685`).

| Case | Rate |
|---|---|
| Peer downlink, everyone else talking, all in range | 4 × 4.6 ≈ 18 kB/s |
| Host uplink, worst case (4 peers talking to 3 others each + host to 4) | 16 × 4.6 ≈ 74 kB/s |
| For scale: `ALIFE_NPC_STATE_BULK` per peer at its ceiling | 1200 B × 60 Hz = 72 kB/s |

So a fully talking lobby costs the host about one extra peer's worth of AI stream, and range
culling only lowers it. GNS's send-rate clamp is unset here (`xrr_net_sockets.cpp` sets only
`SendBufferSize`); the default `SendRateMax` is 0 = no limit (`steamnetworkingtypes.h:1178`).
No lane, no shaping; the budget is the whole answer.

### 3.3 Relay, join phases, transitions, death, levels

Host handler, per packet: verify `speaker_netid`; for every other peer in
`XrrPlayerManager::peers()` that `is_live` (`xrr_player_manager.h:54`), resolve both avatars
(`dummies().avatar_id(netid)` → `Level().Objects.net_Find`, `player/xrr_player_dummy_registry.h`;
the host's own actor for the host) and forward when both objects exist, neither
`getDestroy()`, and the distance is ≤ `xrr_voice_range`. Forward = `send_rpc_to_conn_unreliable`
(`xrr_net_manager.h:246`) with the payload slice of `raw`. The host's own voice takes the same
loop with the network hop skipped.

- **Joining peer (Phase A/B):** not `is_live`, no avatar object on the host yet → never
  forwarded, never produced (the peer's `update()` is gated on `game_live`,
  `xrr_net_manager.cpp:575`). Nothing to hold, nothing to replay.
- **Level transition:** the party moves together (`xrr_host_transition.h`). During the load
  the host's objects are gone, `net_Find` fails, packets drop; peers' handlers are gated behind
  `game_live`, and the watermark drop discards anything queued before `LOAD_LEVEL`
  (`xrr_net_rpc.cpp:1030-1045`). A receiver additionally ignores packets more than 8 seq behind
  the newest seen from that speaker, so a queued backlog released at gate-open decodes only its
  tail. Voice resumes by itself; no session state to rebuild.
- **Dead speaker or listener:** voice is not gameplay; the dead keep talking and hearing.
  A ragdolled avatar still has `bip01_head`, so the source stays on the body.
- **Different level:** only transiently, during a transition, and covered above. The host never
  forwards between machines whose avatars it cannot both find.
- **Session end:** `xrr_voice_reset()` from `end_session`'s reset list
  (`xrr_net_manager.cpp:1524`): close capture, delete sources, drop decoders.

Dispatch: `PLAYER_VOICE` joins the budget-exempt pass (`xrr_net_rpc.cpp:1166-1190`,
where `PLAYER_STATE` and `JOIN_PRE_COMPLETE` are handled before the 4 ms budget) but is
**not** coalesced (pass 1 keeps only the last `PLAYER_STATE` per sender; voice must keep every
packet). This is the one edit to the dispatcher.

### 3.4 Playback

Per remote speaker (max 4): `opus_decoder_create(48000, 1)`, one AL source, 6 × 20 ms buffers,
a reorder queue of ≤ 4 packets sorted by seq. Policy:

- **Jitter:** target ≥ 4 buffers (80 ms) queued in AL; the per-tick refill adds every frame
  the reorder queue can supply in order. The AL queue *is* the jitter buffer; there is no
  second PCM buffer.
- **Loss:** a gap of one packet waits one tick for the straggler, then decodes PLC
  (`opus_decode(dec, NULL, 0, …)`) for the missing frames. Gaps > 2 packets are treated as a
  restart: decoder reset, queue flushed.
- **Reorder:** a packet older than the last decoded seq is dropped.
- **Latency estimate, mouth to ear:** capture frame period ≤ 16 ms + packetisation 40 ms +
  network one-way ~30 ms (+ one host tick) + AL target 80 ms + feed period ≤ 16 ms + mixer
  ~20 ms ≈ **200 ms at 60 fps**, ~300 ms on a 30 fps GAMMA host. Acceptable for co-op; the AL
  target is the knob if testers want it tighter.

Source parameters (each tick while playing):

- Position: `XFORM × LL_GetTransform(bip01_head)` as `xrr_nameplates.cpp:63-70` does, with the
  bone id cached per object (`:44-58`); fallback `Position() + 1.6 m` if no visual. Written as
  `AL_POSITION` with the engine's z-flip (`SoundRender_TargetA.cpp:172-173`).
- `AL_REFERENCE_DISTANCE = 2 m`, `AL_MAX_DISTANCE = range`, `AL_ROLLOFF_FACTOR = psSoundRolloff`
  (`SoundRender_TargetA.cpp:166-181`).
- `AL_GAIN = voice_volume × psSoundVEffects × psSoundVFactor × att × occ`, where `att` is the
  emitter's linear falloff (`SoundRender_Emitter_FSM.cpp:360-362`) and `occ` is
  `Sound->get_occlusion(pos, 0.2f, occluder)` (`Sound.h:430`) lerped exactly like `:375-377`,
  with a per-speaker `Fvector occluder[3]` cache. `get_occlusion` first tests the cached triangle
  and only then fires one nearest-hit ray against `geom_MODEL`
  (`SoundRender_Core_Processor.cpp:258+`); every emitter already pays this per frame, so four
  speakers at 20 Hz (every third tick, lerped) is noise. It is safe from the main tick because
  the shared collider (`geom_DB`) is only used by the sound thread during render (lockstep).
  `get_occlusion_to` (`Sound.h:429`, `geom_SOM`) is the *AI-hearing* variant used by
  `SoundEvent_Register` and is reserved for §6.
- Master volume: `alListenerf(AL_GAIN)` (`SoundRender_CoreA.cpp:515`) covers all sources,
  including the hold-shroud mute (`xrr_net_manager.cpp:490`). Nothing to do.
- Muffling: gain only, as vanilla emitters (they apply no low-pass). An EFX low-pass send is a
  later refinement, not stage 1.

Capture: `alcCaptureOpenDevice(name_or_NULL, 48000, AL_FORMAT_MONO16, 48000)`, opened on the
first PTT press of a session (or session start with open mic), closed at session end or when
`xrr_voice_device` changes; on an `alcGetError` on the device the module closes it and retries
every 2 s. Device names for the option come from `alcGetString(NULL,
ALC_CAPTURE_DEVICE_SPECIFIER)` (`alc.h:151`), a NUL-separated list like the render one
`ALDeviceList::Enumerate` walks (`OpenALDeviceList.cpp:84-105`).

### 3.5 Input

- Bind: `kXRR_VOICE_PTT` in `xr_level_controller.h` (next to `:115-116`) and the row
  `{"xrr_voice_ptt", kXRR_VOICE_PTT, _sp}` (next to `xr_level_controller.cpp:121-122`);
  `<command id="kb_xrr_voice_ptt" exe="xrr_voice_ptt"/>` in `KB_GROUP`
  (`modxml_xrr_options.script:106-111`). Unbound by default.
- Edges: two guarded lines in `CLevel`, not `CActor` (§0): at the top of
  `CLevel::IR_OnKeyboardPress` after the precache check (`Level_input.cpp:162-163`) and of
  `IR_OnKeyboardRelease` after `bReady` (`:575`):
  `if (get_binded_action(key) == kXRR_VOICE_PTT) xrr_voice_ptt(true / false);` with no
  `return`, so every vanilla path below is untouched. Placed above the script functors and UI
  receivers because those swallow keys (`:187-192`, `:285`, `:592-594`) and a swallowed release
  is a stuck mic. Mouse buttons arrive through the same functions (`:93,98`).
- Safety net: the voice tick also reads `pInput->iGetAsyncKeyState(get_action_dik(kXRR_VOICE_PTT))`
  (`xr_level_controller.h:172`; mouse DIKs handled at `xr_input.cpp:418-420`) and forces
  release when the key is physically up, or when the console or main menu is active. Whatever
  edge the UI ate, transmission stops within a frame.
- Bridge: `void xrr_voice_ptt(bool down);` in `xrr_engine_bridge.h` beside `xrr_chat_toggle_input`
  (`:1245-1248`). No-op without an active session or with `xrr_voice_enable` off, so the vanilla
  key path is byte-identical (the compare against an unbound action never matches anyway).

### 3.6 Settings and strings

Console variables (`core/xrr_settings.h`, registered in `console_commands.cpp:2681-2699`;
bools are `CCC_XrrMask` per the header's rule at `xrr_settings.h:17-19`):

| Variable | Kind | Default | Where |
|---|---|---|---|
| `xrr_voice_enable` | mask `XRR_SET_VOICE_ENABLE` | on | Player page |
| `xrr_voice_device` | token list (a `CCC_Token` subclass shaped like `CCC_soundDevice`, `xr_ioc_cmd.cpp:795-830`, tokens from the capture specifier) | "" = default | Player page, `ob.list` with a `content` functor as `ui_options_modded_exes.script:10-19` builds `snd_device`'s |
| `xrr_voice_volume` | `CCC_Integer` 0..100 | 100 | Player page, `ob.track` step 5 |
| `xrr_voice_range` | `CCC_Integer` 5..100 (m) | 30 | Session-rules page (host); pushed to peers as `options/xrrazom/xrr_session/voice_range` by `push_session_rules` (`xrr_travel_settings_authority.script:45-52`), read in C++ via `XrrMcmSync::overlay_number` (`xrr_mcm_sync.h:64`) with the local variable as fallback, the `gather_radius` pattern (`xrr_group_action.script:25-30`) |

Per-player mute: chat commands `/mute <nick>` and `/unmute <nick>` in the chat box, one
Lua → C++ call (`XrrNet():VoiceMute(nick, bool)`) that resolves the nick through the avatar's
`CInventoryOwner::Name()` (the peer-side source nameplates use, `xrr_nameplates.cpp:126-132`)
to a netid and drops that speaker's packets at the receiver. Session-scoped. A "muted" suffix
on that avatar's nameplate; a "talking" marker on any avatar whose source is playing, read from
the voice module at render time (plain C++ state, no Lua, so the render-thread rule holds).

Strings, all three locales (`configs/text/{eng,rus,ukr}/ui_xrrazom.xml`; rus/ukr are
cp1251 and are spliced, not edited, per `docs/engine/config-loading.md`, dxml and XML loading), following
the caption convention at `ui_xrrazom.xml:134`:

- `kb_xrr_voice_ptt`
- `ui_mm_xrrazom_xrr_player_voice_enable` (+`_desc`), `…_voice_device`, `…_voice_volume`
- `ui_mm_xrrazom_xrr_session_voice_range` (+`_desc`)
- `st_xrr_voice_muted`, `st_xrr_voice_unmuted`, `st_xrr_voice_no_such_player`

### 3.7 Files

Add: `sync/xrr_voice.h`, `sync/xrr_voice_capture.cpp`, `sync/xrr_voice_play.cpp`,
`sync/xrr_voice_relay.cpp`; `src/3rd party/opus/` (source + `opus.vcxproj`); the four locale
blocks.

Change (engine, each with its guard):

| File | Edit | Guard / why vanilla is unchanged |
|---|---|---|
| `xrSound/Sound.h`, `SoundRender_Core.h`, `SoundRender_CoreA.cpp:349,422,531` | device generation counter + accessor | counter only |
| `xrGame/xr_level_controller.h/.cpp` | bind row | unbound by default |
| `xrGame/Level_input.cpp:163,575` | two PTT edge calls | action compare + session no-op inside the bridge |
| `xrGame/console_commands.cpp` | four registrations | settings only |
| `xrRazom/core/xrr_engine_bridge.h`, `xrr_settings.h/.cpp` | `xrr_voice_ptt`, flags, externs, defaults | |
| `xrRazom/net/xrr_msg_table.h:133` | the row | |
| `xrRazom/net/xrr_rpc_player_sync.cpp:1353` | dispatch case | |
| `xrRazom/net/xrr_net_rpc.cpp:1166-1190` | budget-exempt, never coalesced | dispatcher-internal |
| `xrRazom/net/xrr_net_manager.cpp:831,1524` | `xrr_voice_tick()`, `xrr_voice_reset()` | inside the session tick |
| `xrRazom/xrRazom.vcxproj:133` | `+ 3rd party\OpenAL-new\include; 3rd party\opus\include` | |
| `xrEngine/xrEngine.vcxproj:1102` area, `src/engine.sln` | `ProjectReference` to `opus.vcxproj`, sln rows | |
| `xrRazom/gamedata/scripts/modxml_xrr_options.script`, `xrr_travel_settings_authority.script`, `xrr_chat.script` | options, range push, `/mute` | Lua: options page + keybind + one thin call |

`lib/xrr-stage.ps1` / `-pack` / `-deploy`: untouched. The exe carries opus statically; nothing
new lands in `bin`.

### 3.8 Test gates (host + one peer, both transport modes)

1. Peer holds PTT and talks: host hears it from the peer avatar's head; the source follows
   the avatar as it walks; nameplate shows the talking marker.
2. Host talks: peer hears it from the host's avatar.
3. Walk apart past `xrr_voice_range`: silence; `xrr_rpc_stats` on the host shows the forward
   count dropping for that listener. Walk back: voice returns without re-pressing.
4. Speaker behind a wall: audibly quieter, no cut-out.
5. Windows default output device changed mid-session: the engine switches
   (`SOUND: Switched to device` in the log) and voice continues within a second.
6. Master volume, effects volume and `xrr_voice_volume` each scale the voice.
7. `/mute nick` silences that speaker only; `/unmute` restores.
8. Speaker dies mid-hold, opens the inventory mid-hold, opens the console mid-hold: the
   transmission stops within a frame each time (listener hears silence, sender's RPC out stats
   stop).
9. Party level transition while someone talks: voice resumes on the new level without any
   re-press or reconnect.
10. Solo game with the same build: no capture device opened (no OpenAL capture log line), no
    `[xrRazom]` voice lines, options page renders.
11. `xrr_rpc_stats` per speaker ≈ 25 packets/s, ≈ 130–140 B each.
12. Peer at 15 fps (frame limiter): audio on the host has no gaps; listener at 15 fps hears
    the host with occasional PLC but no restart.

## 4. Stage 2: mouth movement

NPCs pick `head_talk_0` over `head_idle_0` while their sound player has an active sound
(`stalker_animation_head.cpp:27-47`, names at `stalker_animation_names.cpp:115-118`). The
avatar is actor-based, so it goes through `CActor::g_SetAnimation`, which resolves `head_idle_0`
once per skeleton (`ActorAnimation.cpp:254`), falls back to it when nothing else chose a head
motion (`:807-808`), and plays the head part on its own `PlayCycle` (`:841-846`).

Grounding (subagent scan, verified against the loader): neither of xrRazom's own OMFs
(`meshes/actors/modded_stalker_animations/xrr_proxy_player.omf`, `xrr_wounded.omf`) contains a
head clip, but that is irrelevant: `[xrr_avatar]` inherits `[actor]`'s visual
(`mod_system_xrr_proxy.ltx:8-11`), `stalker_hero_1.ogf` references `stalker_animation.omf`,
which contains both `head_idle_0` and `head_talk_0`, and the loader adds the
`modded_stalker_animations\*.omf` files *on top* of that base set
(`Layers/xrRender/SkeletonAnimated.cpp:836-851`). The XRMPE animation replacer in
`3rd party mods/` ships its own `stalker_animation.omf` that also carries both names. The
avatar's head part is therefore driven, and the clip is present.

Design:

- `Actor.h`, beside `:307` and `:316`: `virtual MotionID xrr_head_motion() { return MotionID(); }`.
- `ActorAnimation.cpp:807`: `if (!M_head) M_head = xrr_head_motion();` before the existing
  idle fallback. The real player's base implementation returns invalid, so the vanilla line runs
  unchanged; this is the same guard shape as the two existing hooks. A full-body gesture still
  wins (`:472` sets all three parts), which is right: you don't lip-flap through a guitar solo.
- `CXrrPeerAvatar::xrr_head_motion()` (`xrr_peer_avatar.h:193-200` area): returns
  `m_head_talk` while `xrr_voice_is_talking(ID())`, where `m_head_talk` is
  `ID_Cycle_Safe("head_talk_0")` resolved once at visual load with a log line if it is missing.
- Talking signal: local decoder state, no wire traffic. "Talking" = the speaker's AL source is
  playing **and** the newest packet's `loudness` ≥ 20/255, held for a 150 ms hangover so the
  head doesn't flicker between words. The same flag drives the nameplate marker from stage 1.
- Covers all three views the goal lists: the host's body on peers, each peer's avatar on the
  host, and each peer's avatar on the other peers, because all of them are `CXrrPeerAvatar`.

Test gates: peer sees the host's mouth move while the host talks and stop ~150 ms after; host
sees the peer's; the local player's own view is untouched; talking during a PEER_ANIM gesture
keeps the gesture; a muted speaker's mouth still moves (mute is playback, not receipt;
decide in testing whether that is wanted; the cheap alternative is to gate the flag on "not
muted").

## 5. Stage 3: noise suppression and open mic

### 5.1 Library choice

| | RNNoise | speexdsp preprocessor |
|---|---|---|
| Licence | BSD-3 | BSD-3 |
| Size | ~10 C files; the weights table is the bulk (a few hundred KB compiled) | ~15 C files, tiny |
| Sample rate | 48 kHz only, 10 ms (480-sample) float frames | any; 48 kHz with 960-sample frames |
| Fit with Opus 20 ms | exact 2:1 | exact 1:1 |
| Denoise quality | RNN, strong on non-stationary noise (keyboards, fans) | classical MMSE, weaker on non-stationary noise |
| VAD | per-frame speech probability from the same model | energy/spectral, cruder |
| Extras | none | AGC, dereverb, echo canceller |
| CPU | ~1–2 % of a core at 48 kHz | < 1 % |
| MSVC v143 / C++17 | plain C99, compiles as C in its own static lib; the x86 intrinsic paths are `#ifdef`-guarded and optional | plain C, needs a hand `config.h` (`FLOATING_POINT`, `USE_KISS_FFT`) |

Decision: RNNoise. One library gives denoise and the VAD input, its frame size divides Opus's,
and the quality gap matters more for a game mic than speexdsp's AGC. Vendored as
`src/3rd party/rnnoise/` with a `StaticLibrary` vcxproj like opus (§3.7). speexdsp is the
fallback only if echo cancellation is ever required (its AEC is the one thing RNNoise lacks).

### 5.2 Gate

Per 10 ms RNNoise frame: denoise in place, take `p = vad probability`. Gate state machine:

- **Open** when `p > 0.6` on 2 consecutive frames (20 ms attack).
- **Close** when `p < 0.3` for the whole **hangover** of 400 ms after the last open frame.
- Loudness byte stays RMS of the (denoised) PCM; the mouth in stage 2 follows it unchanged.
  The end-of-utterance flag (stage 1 `flags` bit0) is set on the packet that closes the gate,
  so receivers stop the source promptly instead of waiting the 500 ms timeout.
- Open mic transmits only while the gate is open (plus hangover); PTT mode ignores the VAD and
  keeps its edges. Denoise runs in both modes when `xrr_voice_denoise` is on.

Settings: `xrr_voice_open_mic` (mask, default off), `xrr_voice_denoise` (mask, default on).
Strings: `…_voice_open_mic` (+`_desc`), `…_voice_denoise` (+`_desc`), all three locales.

### 5.3 Headphones

There is no echo cancellation. Open mic on speakers feeds the other players back to
themselves. This is stated in the option's hover text (`…_voice_open_mic_desc`: "assumes
headphones; on speakers other players will hear themselves") and logged once when open mic
activates in a session. No modal, no detection: the user is told and decides.

Test gates: typing on a keyboard beside the mic does not open the gate; speech opens it within
~100 ms and closes ~400 ms after the last word; A/B of `xrr_voice_denoise` is audible on the
listener; `xrr::update` cost with denoise on stays under 0.5 ms per frame on the host (Optick
`ProfiledDX11`, `docs/engine/build-configs.md`).

## 6. Follow-up: host NPCs hear players

`IGame_Level::SoundEvent_Register` (`IGame_Level.cpp:264-326`) needs a `ref_sound_data_ptr` with
live feedback and queues delegates that `SoundEvent_Dispatch` (`:330-345`) turns into
`Feel::Sound::feel_sound_new(who, type, user_data, position, power)` (`Feel_Sound.h:10`). The
sibling is a host-only free function in the voice module, not a change to `IGame_Level`:

```
void xrr_voice_npc_hear(CObject* who, const Fvector& pos, float power);   // host, ≤ 4 Hz per speaker
```

It repeats the register loop with the values it already has: `g_SpatialSpace->q_box`
(`:292`) over `STYPE_REACTTOSOUND` within `xrr_voice_range`, per hit
`Power = (1 − dist/range) × power × get_occlusion_to(hit, pos)` (`:311-315`), then calls
`feel_sound_new(who, SOUND_TYPE_MONSTER_TALKING, nullptr, pos, Power)` directly.
`SOUND_TYPE_MONSTER_TALKING` is `ai_sounds.h:61`; a null `user_data` is checked before use
(`sound_memory_manager.cpp:140-141`). `who` is the speaker's avatar (or the host actor), which
monster AI already treats as a player via `xrr_player_dummy_ids` (`player/xrr_player_dummy_registry.h`).
`power` = `loudness / 255`, from the packet header the host reads without decoding, throttled to
one call per 250 ms per speaker. Stages 1–3 leave every input in place: the host has position,
loudness and object identity for every speaker at relay time.

## 7. Risks and unknowns

| # | Unknown | How to settle |
|---|---|---|
| 1 | OpenAL-soft WASAPI capture behaviour when the default mic is unplugged or changed (the engine's notification client ignores `eCapture`, `NotificationClient.cpp:72`). | Stage 1 test: unplug/replug a USB mic mid-session; the 2 s reopen loop must recover. If WASAPI holds a dead handle silently, add `eCapture` to the notification client as a second flag. |
| 2 | Main-thread `al*` relies on OpenAL-soft's process-global current context (no `alcSetThreadContext` user in the tree, grep). | `R_ASSERT(alcGetCurrentContext())` once per voice tick in debug; the existing main-thread `set_master_volume` calls are the precedent. |
| 3 | `head_talk_0` resolves on the hero skeleton through the additive loader. | `ID_Cycle_Safe` + log at avatar spawn (stage 2 first gate). |
| 4 | Real mouth-to-ear latency vs the ~200 ms estimate. | Two-machine clap test with the log timestamps; tune the AL target (80 ms) down if headroom exists. |
| 5 | Opus/RNNoise build flags: CRT must match `MultiThreadedDLL` (`xrRazom.vcxproj:209`); opus needs `OPUS_BUILD`, `USE_ALLOCA`, fixed-point off. | First `check-cpp` + one full build the user triggers; link errors show up immediately. |
| 6 | Stale `Level().Objects.net_Find` results during transitions. | Every lookup checks `getDestroy()`; the handler drops rather than plays. |
| 7 | Backlog burst at the peer's `game_live` gate opening. | Covered by the "8 seq behind newest" drop; verify with the 15 fps gate (test 12). |
| 8 | Whether a muted speaker's mouth should move (§4). | Decide in testing; both are one-line changes. |
| 9 | GNS relay path (Steam Datagram Relay) packet-size ceiling for unreliable, quoted as ~1200 B in `xrr_ai_broadcast.h:7`. | 6-frame cap is ~440 B; nothing to do unless the bitrate is raised past 48 kbit/s. |

## 8. Grounding notes (answers to the design prompt, by section)

**A. OpenAL ownership.** Static lib, one image, one OpenAL (§0). `switch_device` runs on the
thread that executes `CSoundRender_Core::update`: the secondary `mt_Thread` when `mtSound` is
set (default on, `defines.cpp:13-15`; `x_ray.cpp:1396`), else the main thread; either way
inside the render phase of the lockstep (`device.cpp:502-571`). The WASAPI callback thread only
raises flags (`NotificationClient.cpp:69-89`). `al*` callers today: `SoundRender_CoreA.cpp`,
`SoundRender_TargetA.cpp`, `OpenALDeviceList.cpp` (grep), plus the main-thread
`set_master_volume` calls above; nothing ever makes another context current. Volume: master =
listener gain (automatic); effects = `psSoundVEffects × psSoundVFactor` (`Sound.h:34-35`,
`xr_ioc_cmd.cpp:1129`), multiplied in. Capture enumeration: absent (§0).

**B. Threading.** Inbound is polled by `XrrLink`'s thread for callbacks (`xrr_link.h:147-149`)
but *received* and drained on the main tick (`pull_inbound_messages`,
`xrr_net_manager.cpp:392-432`; `dispatch_pending` at `:589`). Decision and reasons in §1;
jitter/loss/reorder policy in §3.4.

**C. Wire and relay.** Row, payload, framing, budget in §3.1–3.2; relay and lifecycle in §3.3.
Unreliable primitives used: `send_to_host_unreliable` (`xrr_net_manager.h:247`) and
`send_rpc_to_conn_unreliable` (`:246`). `route_any_to_any` untouched.

**D. Spatialisation.** Lookup: speaker netid → `XrrNetManager::dummies().avatar_id(netid)` on
either side (`u16(-1)` when unknown); netid 0 on a peer → the host avatar via
`xrr_proxy_host_avatar_host_id` (`xrr_peer_proxy.cpp:711-715`); then `Level().Objects.net_Find`.
Occlusion cost and cadence, falloff choice: §3.4.

**E. Input and settings.** §3.5, §3.6. The `IsTalking()` / `g_Alive()` gates that rule out
`CActor` are `ActorInput.cpp:50` and `:323`.

**F. Mouth.** §4.

**G. Denoise/VAD.** §5.

**H. Vendoring.** Static, referenced from `xrEngine.vcxproj` like `libogg_static`
(`:1102`; sln rows at `engine.sln:92-98`, `3rd party` folder pattern at `:21`). The only DLL
path in the deploy scripts is the hand-maintained `$XrrRuntimeFiles` list
(`lib/xrr-common.ps1:70`, consumed at `xrr-stage.ps1:44-50`, `xrr-gamma.ps1:145-150`,
mirrored by `xrr-deploy.ps1:102-108`); it stays as it is.
