# Sound

How the engine's sound core uses OpenAL, for code that owns AL objects beside it (co-op voice:
[voice_chat.md](../guides/voice_chat.md)). Paths are under `src/` unless stated otherwise.

## Contents

- [One OpenAL](#one-openal)
- [AL sources the engine takes](#al-sources-the-engine-takes)
- [Device switches and the generation](#device-switches-and-the-generation)
- [EFX and the reverb slot](#efx-and-the-reverb-slot)
- [Which thread runs the sound update](#which-thread-runs-the-sound-update)
- [Occlusion](#occlusion)
- [Emitter gain](#emitter-gain)

## One OpenAL

`xrSound`, `xrGame`, `xrRazom` and `OpenAL-new` are `StaticLibrary` projects linked into
`xrEngine`. `OpenAL-new` is OpenAL-soft 1.23.1 (`3rd party/OpenAL-new/version.h`). A project that
includes `al.h` must define `AL_LIBTYPE_STATIC`, as `xrSound.vcxproj` and `xrRazom.vcxproj` do;
without it `al.h` declares every function `__declspec(dllimport)`. So the image has one OpenAL and one
current context, the one `CSoundRender_CoreA` makes current, and any other `al*` caller works in it.

## AL sources the engine takes

`CSoundRender_CoreA::_initialize` (stage 1) pre-creates one target, an AL source with its buffers,
per slot up to `target_limit`: `min(snd_targets, ALC_MONO_SOURCES − reserved_al_sources)`, with
`reserved_al_sources` = 9: co-op voice holds a direct and a radio source for each of up to four
remote speakers and one for its microphone self-test. A device reporting nine mono sources or fewer
gets `snd_targets` alone.
If a target's `_initialize` fails first, the loop stops there and writes the count back with the
console command `snd_targets <n>`. `snd_targets` (`psSoundTargets`) defaults to 1024, range 32–1024
(`xr_ioc_cmd.cpp`).

OpenAL-soft sizes a device's sources in `UpdateDeviceParams` (`alc/alc.cpp`): 256 by default, one
of them stereo, so `ALC_MONO_SOURCES` is 255; an `alsoft.ini` `sources` value overrides it.
`alGenSources` (`al/source.cpp`) refuses past the device's total. With the default the engine makes
246 targets, no `alGenSources` fails, `snd_targets` is not written back, and ten sources stay free
for other owners.

`switch_device` re-creates `s_targets.size()` targets in the new context, so the reservation carries
into every later context unless the new device reports fewer sources.

## Device switches and the generation

`CSoundRender_CoreA::switch_device` opens the new device and context, destroys every target and the
EFX objects, makes the new context current, then destroys the old context and closes the old
device. Every AL name made in the old context, by anyone, is dead after it. Triggers:

- `CSoundRender_Core::update` acting on the flags `CNotificationClient` (WASAPI device
  notifications) raises: `bPendingDeviceListRefresh` (`refresh_devices`, which switches to the
  default device when the current one is gone) and `bPendingDefaultDeviceSwitch`
  (`default_device_changed`);
- the `snd_device` console command (`CCC_soundDevice::Execute`, `xr_ioc_cmd.cpp`) while the sound
  core is ready.

`CSound_manager_interface::device_generation()` (`Sound.h`, `CSoundRender_Core::m_device_generation`)
is the signal: it moves in `_initialize` when the context is made current, in `switch_device`, and in
`_clear` when the context is destroyed. A holder of AL names compares it each frame and drops its
names, without deleting them, when it moved. It stays 0 under `-nosound`, where
`CSound_manager_interface::_create` returns before `_initialize`, and when the device or context
fails to open; `_destroy` calls `_clear` regardless, so it moves at exit even then.

## EFX and the reverb slot

`CSoundRender_CoreA::LoadEffect`, run by `_initialize` and `switch_device`, creates one EAX reverb
effect and, when `snd_efx` (`ss_EFX`) is on and no AL error occurred, one auxiliary effect slot
(`slot`), setting `m_is_supported`. It is false otherwise, including when EFX fails in a context
`switch_device` built (row X41 of [upstream-divergence.md](upstream-divergence.md)); `slot` then
keeps the dead name from the old context. `reverb_slot()` on `CSound_manager_interface` returns
`slot` while `m_is_supported`, else `u32(-1)`, so it is the call to use, not the member. Targets
send to the slot on send 0 in `CSoundRender_TargetA::render`, to `AL_EFFECTSLOT_NULL` for an intro
sound or without a slot. Contexts are created with default attributes, so each source has
OpenAL-soft's default two auxiliary sends.

## Which thread runs the sound update

`CApplication::CApplication` (`xrEngine/x_ray.cpp`) registers `SoundProcessor` once: on
`seqFrameMT` when `mt_sound` (`mtSound` in `psDeviceFlags`, on by default, `defines.cpp`) is set,
else on `seqFrame`. `seqFrameMT` runs on the `GameThread` worker after `FrameMove` and is joined
before the next frame ([threads-timing.md](threads-timing.md#threads-and-what-runs-where)); `seqFrame`
runs on the main thread inside `FrameMove`. Either way the update, and a device switch it makes,
never overlaps main-thread code inside `FrameMove`. xrSound has no lock of its own.

## Occlusion

`get_occlusion(P, R, occ)` is public on `CSound_manager_interface` (`CSoundRender_Core::get_occlusion`,
`SoundRender_Core_Processor.cpp`). It casts one ray from the listener's position to `P` jittered
within radius `R`. A hit on the level's collision geometry, the cached triangle `occ` first, then
the nearest hit (cached into `occ`), returns the one constant `psSoundOcclusionScale`; the value is
then multiplied by the material factor of every hit on the level's sound-occlusion model, where the
level has one. So without such a model it is binary, and the jitter makes it flip near an opening.
Emitters call it with `R` = 0.2 and smooth it with `volume_lerp` at speed 1
(`CSoundRender_Emitter::update_culling`). `get_occlusion_to` is a separate query against the
sound-occlusion model only.

## Emitter gain

An emitter's audible level is the product of two attenuation stages:

1. `CSoundRender_Emitter::update_culling` computes `smooth_volume` = base volume ×
   `(max − dist) / (max − min)` × `psSoundVEffects × psSoundVFactor` (music:
   `psSoundVMusic × psSoundVMusicFactor`) × the lerped occlusion × the fade, which
   `CSoundRender_TargetA::fill_parameters` writes as `AL_GAIN`.
2. `fill_parameters` also sets `AL_REFERENCE_DISTANCE` (min), `AL_MAX_DISTANCE` (max) and
   `AL_ROLLOFF_FACTOR` (`psSoundRolloff`). xrSound never calls `alDistanceModel`, so OpenAL-soft's
   default inverse-clamped model (`DistanceModel::Default`, `core/context.h`) applies these on top.

The master volume is the listener's `AL_GAIN` (`CSoundRender_CoreA::set_master_volume`) and scales
every source in the context. A target that underruns is stopped by OpenAL;
`CSoundRender_TargetA::update` re-plays it.
