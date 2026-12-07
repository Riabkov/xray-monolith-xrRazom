# Engine reference

How the X-Ray engine and vanilla Anomaly behave, with what xrRazom adds, by subject. Every fact
names the code it describes. Read the matching doc before changing that area.

| Doc | What it covers |
|---|---|
| [actor-and-avatar.md](actor-and-avatar.md) | The actor's movement and health, the peer avatar and how code and Lua see it, hits |
| [mirror-npcs.md](mirror-npcs.md) | What a mirror NPC still runs, monster abilities on mirrors, NPC refresh and interpolation |
| [npcs-against-players.md](npcs-against-players.md) | How host NPCs choose, see, aim at and shoot a player; GAMMA stealth |
| [alife-objects-ids.md](alife-objects-ids.md) | Ids, spawning and registering, release, online/offline, saving, items, deferred queues |
| [lua-script-env.md](lua-script-env.md) | The Lua VM, globals, luabind binding rules, callbacks, monkey-patching, lifecycle from Lua |
| [networking.md](networking.md) | Network threads, dispatch pumps, sending and reach, clock and weather sync, wire traps |
| [threads-timing.md](threads-timing.md) | The MT frame, what runs on which thread, threading console variables, the level loader |
| [rendering.md](rendering.md) | Objects never drawn after a load-time spawn, outfit visuals, attachments, the first-person camera |
| [animation.md](animation.md) | The actor's torso hold clips, full-body gestures, HUD hand animations |
| [sound.md](sound.md) | One OpenAL in the image, the AL sources the engine takes, device switches and the generation, EFX, the sound update's thread, occlusion, emitter gain |
| [physics.md](physics.md) | Corpse and grab physics, ragdolls, throws, the creature capsule, collision damage |
| [ui.md](ui.md) | Script windows, the Lua inventory and trade windows, the main menu, map spots, fonts |
| [config-loading.md](config-loading.md) | DXML and XML loading, string tables, ltx and DLTX, system ini reloads |
| [options-store.md](options-store.md) | The options store and console variables |
| [vanilla-game-logic.md](vanilla-game-logic.md) | Info portions, the encyclopedia, relations and goodwill, level-transition seams, time events |
| [build-configs.md](build-configs.md) | Which builds evaluate `VERIFY`, what the shipping build skips, the vanilla 1.5.3 commit |
| [profiling.md](profiling.md) | The `rs_stats` frame profiler, Optick threads in ProfiledDX11 |
| [upstream-divergence.md](upstream-divergence.md) | Every ungated change from upstream, the gates still owed, the upstream-merge checklist |

Upstream's own engine docs sit one level up: [axr_main.md](../axr_main.md) (callback ordering),
[DXML.md](../DXML.md), [shader_bus.md](../shader_bus.md).
