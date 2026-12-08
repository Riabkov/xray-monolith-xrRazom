# Guides

How xrRazom works, for players, mod authors and contributors. Each subsystem guide covers the
mechanism, the decisions that stand, and the known gaps. **†** marks a guide with claims not
confirmed in-game. The [glossary](../glossary.md) defines the terms they use.

## Playing

| Guide | What it covers |
|---|---|
| [hosting_guide.md](hosting_guide.md) † | Install a release, host or join a session, the co-op settings, saves, join errors |

## Modding

| Guide | What it covers |
|---|---|
| [modding_guide.md](modding_guide.md) | Making an Anomaly mod work in co-op: which machine runs what, peer-aware patching, per-player and world data |
| [lua_api.md](lua_api.md) | Every Lua accessor, global, engine-class addition and callback xrRazom exports, with its limits |

## How co-op works

| Guide | What it covers |
|---|---|
| [code_architecture.md](code_architecture.md) | How xrRazom's C++ is cut: the engine boundary, `XrrNetManager`, inbound dispatch, the message table |
| [session_lifecycle.md](session_lifecycle.md) | A session from the main menu to quit: connect, join checks, transitions, saves, host settings |
| [world_sync_overview.md](world_sync_overview.md) | How the host's world reaches a peer: the model, the join end to end, world-wide state |
| [world_sync_objects.md](world_sync_objects.md) | Non-creatures: creation rows, item facts, boxes, stashes, restrictors and doors, anomaly zones |
| [world_sync_creatures.md](world_sync_creatures.md) | Creatures: online/offline rows, the peer's copies, `MirrorRegistry` and its predicates, squads |
| [npc_mirror_sync.md](npc_mirror_sync.md) | Mirror NPCs: the NPC stream, hits both ways, monster abilities, companions |
| [player_sync.md](player_sync.md) | The other player's avatar: its feed, the PeerDb record, faction and goodwill, wounded and rescue |
| [item_sync.md](item_sync.md) | Items: one host id per item, the peer's lease, possession, intents, loot, traders |
| [peer_world_actions.md](peer_world_actions.md) | How a peer changes the shared world: use intents, Hideout Furniture, stashes, the world clock |
| [quest_task_sync.md](quest_task_sync.md) | Quests and tasks: the host-owned journal, rewards, info portions, news, achievements |
| [vehicle_sync.md](vehicle_sync.md) | Cars, passengers and mounted guns |
| [coop_ui.md](coop_ui.md) | What players see of each other: the party panel, map marks, ping tags, connection health |
| [voice_chat.md](voice_chat.md) † | Proximity voice: capture, the host's relay, playback from the avatar or by radio, radio interference, push-to-talk, noise suppression and open mic, the mic toggle, talker icons, mouth movement, `/mute`, settings; run in-game with a host and one peer, except the interference and the radio chain's present levels (type-checked only) and the three-player relay |
| [xrr_sync_reference.md](xrr_sync_reference.md) | Wire tables and layouts: transfers, release-gate ownership, item intents |

## Tools

| Guide | What it covers |
|---|---|
| [attachment_tuner.md](attachment_tuner.md) | The in-game console tool that live-tunes attachment, prop and weapon offsets |
| [money_icons.md](money_icons.md) | How money items show as hryvnia icons, and regenerating the atlas |
