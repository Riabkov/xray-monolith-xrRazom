# Project INVERNO (FabioConte)

A winter add-on for Anomaly and GAMMA, not in the GAMMA profile. It adds a body-temperature
mechanic (`inverno_freezing_mechanic`), scripted snowfall (`inverno_snowfall_system`) and an MCM
page (`project_inverno_mcm`). Read from version 1.09.1.12. Patch: `xrr_patch_inverno.script`.
The patch needs a build with the `XrrHosting` / `XrrPeering` globals (after v1.5); on v1.5 it is
inert. A tester confirmed the shared temperature on a dev build; the rest is †.

## What each machine does

Freezing runs on each machine for its own actor, from `actor_on_update`. Frost damage, stamina and
fatigue drain, the HUD and frozen liquids all stay local, which is correct: each player freezes on
their own. The frozen-liquid swap releases and creates items in the player's own inventory with
the actor as parent, which a peer is allowed to do †.

## What the patch makes the host's

- **The day's base temperature.** `update_ambient_temperature` seeds its roll with
  `time_global() + days`, so every machine rolls a different temperature for the same day. The
  host publishes `base_day_temp` in the world m_data key `xrr_inverno_world`. The peer wraps
  `update_ambient_temperature`: after the mod's own call, it puts the host's value back and
  recomputes. A peer's own reroll at its day turn holds only until the host's new value arrives.
  The daily curve then comes from the game hour, which is shared.
- **Snow state.** `process_dynamic_weather_logic` is an hourly chain that starts at each machine's
  first update, and its `select_weather` hook reads the peer's stale Lua `WeatherManager`. The
  host publishes `target_weather_state` and `is_manual_weather` in the same key. On a peer, the
  roll is replaced with the host's values: a dynamic state fades in through the mod's own
  interpolation, and a manual one snaps, as it does on the host. A manual state has to snap because
  `current_weather_state` also shrinks the campfire's radius and heat. The host's snow toggle
  drives everyone, summer included, and a peer's toggle key does nothing.
- **MCM.** `season_mode`, `enable_inverno_mechanics`, `freeze_speed` and `melt_speed` are
  host-authored. The visual options keep the peer's own values. But the mod has one MCM panel, and
  a connected peer's panel locks as a whole once any key on it is host-authored, so the peer
  cannot change those options mid-session. `season_mode` is a list control, which the lock does
  not disable ([lua_api.md](../../guides/lua_api.md#xrrmcm--host-authored-mcm-settings)).
- **The world key** `xrr_inverno_world` is written into the host's m_data, so it rides the host's
  saves. Nothing but the patch reads it, and a host overwrites it on its first update after a
  load.

## Per player across a rejoin

`inverno_freeze_level`, `inverno_heating_pad_active_time`, `inverno_alcohol_warmth_buffer` and
`inverno_hud_visible` are on the per-player m_data manifest, so rejoining no longer thaws a player.
The mod writes them only in `save_state`, so on a peer the patch calls that handler every 5 s.

## Open

- A `select_weather` call on the peer still sets `current_weather_state` from the stale cycle, so
  dynamic snow can jump and fade back to the host's state †.
- Not run: day turn, season change on the host, host snow toggle, rejoin while frozen,
  frozen-liquid swap on a peer.
