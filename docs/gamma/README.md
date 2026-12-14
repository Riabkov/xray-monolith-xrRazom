# GAMMA support

How xrRazom co-op runs on the G.A.M.M.A. mod pack (~577 mods): what works, what was patched, and
how a mod problem is triaged. Start with [SUPPORT_STATUS.md](SUPPORT_STATUS.md).

Status: `in-progress`, `implemented` (patched or fixed), `superseded`, or `reference` (an
investigation or inventory, no lifecycle). **†** = not confirmed in-game. When a doc's state
changes, update its row here.

| Doc | Status | What it is |
|---|---|---|
| [SUPPORT_STATUS.md](SUPPORT_STATUS.md) | in-progress | Per-mod co-op support matrix, with status and open findings |
| [HOOK_SURFACE.md](HOOK_SURFACE.md) | reference | How xrRazom wraps, rewrites and replaces vanilla and mod scripts, where GAMMA collides with it, and a first-pass triage for a new mod |
| [PEER_PERSISTENCE.md](PEER_PERSISTENCE.md) | reference | Which GAMMA mods save per-player state, and whether a peer keeps each key across a rejoin |
| [gamma_0951_triage.md](gamma_0951_triage.md) | in-progress | What GAMMA 0.9.5.1 changes for co-op: two broken fixes, new gaps, five of its seven external mods (Prone Fix's `dorn_prone` restored under the xrMPE add-on by a GAMMA overlay), what was not covered; the patch for each gap, none run in-game † |
| [nito_pack_triage_2026-09-21.md](nito_pack_triage_2026-09-21.md) | implemented | A third-party 18-package GAMMA fix collection: what was imported or adapted; 14 and 15 left external |

## mods/

One note per mod that needed a look. A note says what the mod does in co-op and what, if
anything, patches it.

| Mod | Status | Co-op outcome |
|---|---|---|
| [3dss.md](mods/3dss.md) | implemented † | Sight and magnifier state travels with the weapon; the engine no longer leaks a magnifier's zoom into other weapons; magnifier carry untested, a peer reticle-pass crash unpinned |
| [body_health_system.md](mods/body_health_system.md) | implemented | Its lethal latch no longer re-downs a rescued player |
| [dark_signal_footsteps.md](mods/dark_signal_footsteps.md) | implemented | Its scripted footstep layer is ported onto avatars; verified on the full profile, not alone † |
| [dynamic_anomalies_overhaul.md](mods/dynamic_anomalies_overhaul.md) | implemented | The anomaly-zone lifecycle runs on the host only; peer pickups and moving artefacts reach it |
| [dynamic_reload_speeds.md](mods/dynamic_reload_speeds.md) | reference | No patch needed; a peer's script ammo writes on its own gear are not voiced (shared with Mags Reloaded) |
| [experience_framework.md](mods/experience_framework.md) | implemented † | Player XP persists per player; NPC levels roll per machine (mod off in the profile) |
| [fair_autocomplete_tasks.md](mods/fair_autocomplete_tasks.md) | implemented † | Only the host judges its task outcomes and a peer's kills count as the party's; peer half verified, kill credit untested |
| [fair_fast_travel.md](mods/fair_fast_travel.md) | implemented † | Travel and guide items on a map mark's menu, replacing PAW pin travel |
| [gamma_economy.md](mods/gamma_economy.md) | reference | Which co-op rank credit passes through its Lua scaling and which does not |
| [hideout_furniture.md](mods/hideout_furniture.md) | implemented | Its co-op crashes root-caused; furniture rides world rows, and peers place and pick up through host verbs |
| [immersive_sleep.md](mods/immersive_sleep.md) | implemented | The tiredness veto is party-wide |
| [mags_redux.md](mods/mags_redux.md) | implemented † | Peer crash fixed, container verbs as use intents; run only by testers, the owner-scoped vest flag and the review fixes untested |
| [mags_reloaded.md](mods/mags_reloaded.md) | implemented † | A Mags Redux fork the same patch covers; pouches and speed loaders ride the item carrier; not run in-game |
| [new_storylines.md](mods/new_storylines.md) | implemented | Its story scanner no longer crashes a peer, and sees the party's inventory |
| [new_tasks_itheon.md](mods/new_tasks_itheon.md) | implemented | Its quest stages are party-aware, and a peer's kills count |
| [pda_taskboard.md](mods/pda_taskboard.md) | implemented | A peer's board shows the host's tasks for nearby NPCs |
| [perk_based_artefacts.md](mods/perk_based_artefacts.md) | implemented | Peer hit and death perks work; the Cell crash is open |
| [powered_exos.md](mods/powered_exos.md) | implemented | Recipe books unlock through the shared encyclopedia |
| [project_inverno.md](mods/project_inverno.md) | implemented † | Day temperature, snow and difficulty settings are the host's; frostbite persists per player; shared temperature confirmed by a tester, the rest untested |
| [psy_rework.md](mods/psy_rework.md) | implemented | Its psy-health latch no longer re-downs a rescued player |
| [quick_action_wheel.md](mods/quick_action_wheel.md) | implemented | Wheel layout carried per player, ids checked at first update |
| [streamlined_upgrades.md](mods/streamlined_upgrades.md) | reference | Its upgrade-part releases replicate as item facts; no patch needed |
| [tacticoolness.md](mods/tacticoolness.md) | implemented † | A gun's rail set travels with it and is rebuilt on every machine; only the author hands parts back; run by eye with two players, open cases not |
| [useful_idiots.md](mods/useful_idiots.md) | implemented | NPCs react to a peer's gunfire, and its enemy filter treats a peer like the host |
| [warfare.md](mods/warfare.md) | in-progress | Its second simulation is muted on a peer; its state is not replicated yet |
| [zcp.md](mods/zcp.md) | implemented | Box loot is generated on the host; no peer crash on opening a box |
