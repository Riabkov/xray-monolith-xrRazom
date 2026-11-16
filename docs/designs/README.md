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
| [xrr_network_architecture.md](architecture/xrr_network_architecture.md) | proposed | The target model for the network and sync layer; places the other architecture designs as its stages |
| [xrr_declared_message_semantics.md](architecture/xrr_declared_message_semantics.md) | proposed | The three design flaws behind most known gaps, and the envelope rules E1–E6 that fix them |
| [xrr_session_structure.md](architecture/xrr_session_structure.md) | in-progress † | How the co-op code is cut: the role as a type established once per entry point, one lifecycle phase per role, state that declares its lifetime; measured against the tree, with the corrections owed to the network architecture design |
| [xrr_gns_lane_separation.md](architecture/xrr_gns_lane_separation.md) | proposed | Split the single reliable FIFO into GNS lanes for QoS, once a trigger condition is met |
| [xrr_packed_reliable.md](architecture/xrr_packed_reliable.md) | proposed | One `PACKED` wrapper LZO-compresses any reliable payload over 4 KB |
| [xrr_script_fingerprint.md](architecture/xrr_script_fingerprint.md) | proposed | A Lua script fingerprint in the join handshake, beside the config and spawn hashes |
| [xrr_equip_sampling.md](architecture/xrr_equip_sampling.md) | proposed | Sample `PLAYER_EQUIPPED` every frame instead of a 250 ms poll |

## features/

| Design | Status | What it proposes |
|---|---|---|
| [party_hud_player_distinction_options.md](features/party_hud_player_distinction_options.md) | proposed | Ways to tell player slots from NPC companion slots in the party HUD |
| [xrr_proximity_voice_chat.md](features/xrr_proximity_voice_chat.md) | proposed | Proximity voice chat: Opus over GNS, positional OpenAL playback, mouth animation |
| [xrr_map_navigation.md](features/xrr_map_navigation.md) | in-progress † | Fewer steps to a map arrow; follow-spot, debug teleport and Fair Fast Travel to a mark are built, quick mark and mark list on hold |

## ids/

| Design | Status | What it proposes |
|---|---|---|
| [xrr_deferred_queue_deadlines.md](ids/xrr_deferred_queue_deadlines.md) | proposed | Remove the wall-clock deadlines that still drop one-shot wire state in deferred queues |
| [xrr_item_rows.md](ids/xrr_item_rows.md) | proposed | Where each item field lives in the engine's serializers, and the record fields still needed |

## tooling/

| Design | Status | What it proposes |
|---|---|---|
| [xrr_test_suites.md](tooling/xrr_test_suites.md) | in-progress (stages 1–3 built) | A whole scripted-test pass in one game launch |

## world/

| Design | Status | What it proposes |
|---|---|---|
| [xrr_squad_rows.md](world/xrr_squad_rows.md) | proposed | Squads as host rows, scope B: every squad in the cut; scope A is built ([world_sync_creatures.md](../guides/world_sync_creatures.md#squads)) |
| [xrr_host_authoritative_ph_logic.md](world/xrr_host_authoritative_ph_logic.md) | proposed | Host-authoritative door, button and idle physics-object logic; the built restrictor model is in [world_sync_objects.md](../guides/world_sync_objects.md#restrictors-and-doors) |
