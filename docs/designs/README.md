# Designs: work not yet built

Each design here is proposed or partly built. Once a design is built, its mechanism moves into a
guide (`../guides/`) or an engine doc (`../engine/`), and the design is deleted.

Status: `proposed` (designed, not built), `in-progress` (partly built). **†** = not confirmed in-game.
When a design's state changes, update its row here: this table is the source of truth, not the
design's own header.

Open work outside this folder: [GAMMA support status](../gamma/SUPPORT_STATUS.md),
[suspected code defects](../plans/README.md), [known structural debt](../known-debt.md).

## architecture/

| Design | Status | What it proposes |
|---|---|---|
| [xrr_network_architecture.md](architecture/xrr_network_architecture.md) | in-progress † | The target model for the network and sync layer; places the other architecture designs as its stages. Track A and the direction and sender half of track B are built; steps 1 (track E's behaviour fixes, except the trade money), 2 (track G's four streams) and 3 (track D's row parks with no deadline) of its §6, and of step 5 the sends by role, the `reach` column and the level-or-world `scope` column, and of step 6 track G's pollers, are built and not run in-game; track G's `ARTIFACT_POS` chunking is built and run by its scripted test; of step 6, the task verdict's `WORLD` reach is built and its level-transition case run by its scripted test, and the stash's parked adds and the role spots' tracking end with the peer's world, each save-load case run by its scripted test, and the map-spot delta's `WORLD` reach is built and not run in-game; track D step 1, the client-only row flags in every row and in the cut, is built and its join case run by its scripted test; track D step 3, the record writes, is built and not run in-game, and item rows keep their `client_data`; track H steps 1 and 2, the stale requests after a host save load and the live mark, are built and run by their scripted tests, and its step 4, a relayed avatar's lag, is built and not run in-game; its decisions are settled, its §6 gives the order of what is left to build, step by step, its §6.1 says which cited gaps still exist in the code, and its §8 lists the unread items, the in-game checks still owed and the claims a decision rests on |
| [xrr_declared_message_semantics.md](architecture/xrr_declared_message_semantics.md) | in-progress † | The three design flaws behind most known gaps, and the envelope rules E1–E6 that fix them. Stage 0 and the `dir` column are built |
| [xrr_session_structure.md](architecture/xrr_session_structure.md) | in-progress † | How the co-op code is cut: the role as a type established once per entry point, one lifecycle phase per role, state that declares its lifetime; measured against the tree, with the corrections owed to the network architecture design |
| [xrr_engine_bridge_cleanup.md](architecture/xrr_engine_bridge_cleanup.md) | in-progress (scope built, lift undecided) | The engine bridge audited function by function; the rebuild reach cut by four self-declaring headers, co-sited hooks merged, the console commands registered by xrRazom, the bridge cut into eight area headers; open: whether to lift the xrRazom blocks in 69 upstream functions behind the bridge |
| [xrr_script_authority_gates.md](architecture/xrr_script_authority_gates.md) | in-progress † | Track C step 2 of the network design, re-read against the code and decided: no refusing gate for essential pstor keys or se data, which converge at the source instead (host deletes, replace on apply), not built; a peer's script kill of a host creature or avatar refused outright, built and not run in-game |
| [xrr_pstor_restore_baseline.md](architecture/xrr_pstor_restore_baseline.md) | in-progress † | Track F step 2 of the network design, re-read against the code and approved: the restore is already held until the actor's first update (run by `save_load_cut`), so no park; the restore's hardening against bad entries and the hold of the peer's pstor report until the join completes (F1: a first report before the task bulk deletes own task keys and sends host task fields as the peer's own) are built and not run in-game, gated by `pstor_first_report.lua` (not run); the `save_load_cut` extension of the hardening's gate is not built |
| [xrr_gns_lane_separation.md](architecture/xrr_gns_lane_separation.md) | proposed | Split the single reliable FIFO into GNS lanes for QoS, once a trigger condition is met |
| [xrr_packed_reliable.md](architecture/xrr_packed_reliable.md) | proposed | One `PACKED` wrapper LZO-compresses any reliable payload over 4 KB |
| [xrr_script_fingerprint.md](architecture/xrr_script_fingerprint.md) | proposed | A Lua script fingerprint in the join handshake, beside the config and spawn hashes |
| [xrr_equip_sampling.md](architecture/xrr_equip_sampling.md) | proposed | Sample `PLAYER_EQUIPPED` every frame instead of a 250 ms poll |

## features/

| Design | Status | What it proposes |
|---|---|---|
| [party_hud_player_distinction_options.md](features/party_hud_player_distinction_options.md) | proposed | Ways to tell player slots from NPC companion slots in the party HUD |
| [xrr_proximity_voice_chat.md](features/xrr_proximity_voice_chat.md) | in-progress † | Voice chat: Opus over GNS, positional playback with mouth animation, talking icons on the party panel, open mic with noise suppression, radio path with interference. Stages 0–4 (libopus, the sound-core additions, proximity voice, push-to-talk, talker icons, settings, mute, mouth movement, noise suppression, open mic, mic toggle, radio path) are built, run in-game with a host and one peer, and committed; the three-player relay not run ([voice_chat.md](../guides/voice_chat.md)); stage 5 (interference) and a louder plain radio implemented and type-checked, not built or run |
| [xrr_script_attachments.md](features/xrr_script_attachments.md) | in-progress † | Mods built on `ScriptAttachment`: their per-item state made general, built with S3 (replace on apply), run by eye with the reference mod on GAMMA with two players, its open cases not; a relay of World attachments is designed and not built, for lack of a mod that needs it |
| [xrr_map_navigation.md](features/xrr_map_navigation.md) | in-progress † | Fewer steps to a map arrow; follow-spot, debug teleport and Fair Fast Travel to a mark are built, quick mark and mark list on hold |

## ids/

| Design | Status | What it proposes |
|---|---|---|
| [xrr_deferred_queue_deadlines.md](ids/xrr_deferred_queue_deadlines.md) | in-progress † | Remove the wall-clock deadlines that still drop one-shot wire state in deferred queues; built except the peer-in-flight barrier, the creation-row and squad-row parks now without a deadline |
| [xrr_item_rows.md](ids/xrr_item_rows.md) | proposed | Where each item field lives in the engine's serializers, and the record fields step D3 writes (built, not run in-game) |

## tooling/

| Design | Status | What it proposes |
|---|---|---|
| [xrr_test_suites.md](tooling/xrr_test_suites.md) | in-progress (stages 1–3 built) | A whole scripted-test pass in one game launch |

## world/

| Design | Status | What it proposes |
|---|---|---|
| [xrr_squad_rows.md](world/xrr_squad_rows.md) | proposed | Squads as host rows, scope B: every squad in the cut; scope A is built ([world_sync_creatures.md](../guides/world_sync_creatures.md#squads)) |
| [xrr_host_authoritative_ph_logic.md](world/xrr_host_authoritative_ph_logic.md) | proposed | Host-authoritative door, button and idle physics-object logic; the built restrictor model is in [world_sync_objects.md](../guides/world_sync_objects.md#restrictors-and-doors) |
