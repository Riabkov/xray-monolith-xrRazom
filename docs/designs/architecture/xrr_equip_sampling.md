# Player gear: sample every frame, not every 250 ms

Status: proposed. Nothing built. **†** marks what was not run in-game.

## Summary

`PLAYER_EQUIPPED` is sent by `xrr_player_sync_poll_equipped` (`player/xrr_player_sync.cpp`), which
compares the local actor's gear against the last sent values at most every 250 ms.

This design keeps the comparison and moves the timer: the gear is sampled once per frame, through a
comparison that allocates nothing, and only a second send within 100 ms waits. The wire format does
not change, so there is no protocol bump.

Event hooks that mark the gear dirty were the first proposal. Reading the mutation sites reversed
it: see [Rejected: dirty-flag hooks](#rejected-dirty-flag-hooks).

## What the poll costs today

- **Latency.** A gear change reaches other players up to 250 ms late. Weapon edges
  (`WPN_STATE_EDGE`) go at once, so an edge can reach the avatar before the equip that gives it the
  weapon (`docs/guides/player_sync.md`, known gaps).
- **Two heap strings per poll.** The visual and the weapon section are copied into `xr_string`
  before they are compared.
- **Three copies of one field list.** The twelve `last_*` fields are written in the baseline seed,
  read in the comparison and written again after the send.

## Why the timer is there

Nobody decided on a poll.

- The first `xrr_player_sync.script` sent `PLAYER_EQUIPPED` from the actor's item take and drop
  callbacks, for outfits and helmets only.
- By the C++ port (`d326c0f75`) it was a per-frame comparison. Neither that commit nor an earlier
  one found gives a reason; the commits between the two were not read.
- A host-CPU batch (`6b8cd2718`) added the 250 ms gate. Its plan (`docs/plans/perf/50_sender_hygiene.md`
  in that commit's tree) names the cost as six or more `xr_string` builds and a few `smart_cast`s
  per frame, calls it "self-evidently wasteful" and sets no measurement gate. No number for the poll
  is recorded there or in `docs/perf/`.
- The same plan proposed a cheap comparison (ids and the `shared_str` pointer) beside the gate. Only
  the gate was built.

## How vanilla multiplayer carries gear

| What | Carrier | Code |
|---|---|---|
| Item moved to slot, belt or ruck | Event, broadcast | `GEG_PLAYER_ITEM2SLOT/BELT/RUCK` in `xrServer::Process_event`, applied in `CActor::OnEvent` |
| Body model | Derived on each client from the slot move | `CCustomOutfit::OnMoveToSlot` → `ApplySkinModel` |
| Active slot | Sampled, sent when it differs | `inventory_active_slot` in `actor_mp_state`, applied in `actor_mp_client_import.cpp` |
| Addon flags, ammo type, weapon state, zoom | Sampled | `CWeapon::net_Export` |

Vanilla uses an event where one engine call is the change, and a sample where the value is the
result of several. The active slot is the second kind, and so is most of `PLAYER_EQUIPPED`.

## Design

### 1. One sample struct

`XrrPlayerSyncState` gets one plain struct in place of the twelve `last_*` fields:

| Field | Source |
|---|---|
| `visual` (`shared_str`) | `actor->cNameVisual()` |
| `weapon_sec` (`shared_str`), `slot` | `resolve_avatar_weapon` |
| `outfit_id`, `helmet_id`, `torch_id` | `slot_item_id` |
| `addon_state`, `fire_mode`, `gl_mode` | `read_weapon_modes` |
| `device_id` | `read_active_device_id` |
| `lights` | `xrr_actor_lights` |
| `worn_light_id` | stated by Lua through `xrr_player_set_worn_light` |

- `shared_str` equality is a pointer comparison, so the sample builds no string.
- The struct has `operator==`. The comparison and the store each become one line.
- The seed copies the sample but keeps the sent `worn_light_id`. Lua may state a worn light after
  `send_full` shipped the old value, and a whole-struct seed would swallow it.
- The weapon is still compared by section, as today. Comparing by id is
  [a separate question](#open-the-weapon-compared-by-id).

### 2. The poll runs every frame

`xrr_player_sync_poll_equipped` loses `equipped_next_poll_ms` and its gate. Its order becomes:

1. Return while a restore is pending (`pending_restore().has_pending()`), as today.
2. Build the sample.
3. Return if the active slot and its item disagree (the asynchronous holster), as today. The retry
   is now the next frame, not 250 ms later.
4. Seed silently on the first pass, unless `equipped_force_send` is set, as today.
5. Return if the sample equals the last sent one and `equipped_force_send` is clear.
6. Return if the last send was under 100 ms ago. The difference stays, so the send happens at the
   deadline with whatever the gear is then.
7. Send, and send the outfit gesture when `outfit_id` changed and this is not a resync, as today.

Step 6 is the old gate moved from the sample to the send. A change after a quiet period goes out in
the same frame; a field that a script flips every frame is capped at ten messages a second, where
today's cap is four. `PLAYER_EQUIPPED` is reliable, relayed and filed into PeerDb, so it keeps a cap.

The peerless-host gate in `XrrNetManager::run_frame_polls` stays.

`xrr_stats().equipped_polls` would count frames, so it is renamed `equipped_sends` and counts
messages. That number is the one the checks below need.

### 3. Nothing else changes

- The equipped send (`host_send_equipped`, `peer_send_equipped`), the wire format, the receiver and the PeerDb capture are
  untouched.
- `xrr_on_outfit_worn_changed` keeps playing the local gesture at the slot change.
- No engine file is edited.

## What sampling every frame exposes

The 250 ms gate also hid any state that lasted less than 250 ms. Without it, every state that
survives one frame is sent. Each extra message costs every receiver a `ChangeVisual`, a
`reconcile_worn_gear` and, on the host, a PeerDb capture.

| Action | Expected messages | Risk |
|---|---|---|
| Weapon A to B | 1, when `CInventory::Update` assigns the active slot † | none known |
| Holster, weapon with strap bones | 0: the weapon view keeps the same item and slot, strapped † | none known |
| Holster, any other item | 1: the view has no item | none known |
| Throw with another grenade or bolt left | 0: `CGrenade::PutNextToSlot` rucks the thrown one and slots the next in one call, same section and slot † | none known |
| Throw of the last grenade | 1: the view falls to the next or the strapped weapon | none known |
| Detector, binoculars or PDA out and away | 1 each way | none known |
| Fire mode, torch, addon | 1 | none known |
| Outfit or helmet swap in the inventory window | 1 † | none known |

The outfit swap cannot split across frames. `CScriptGameObject::MoveItemToSlot` and `MakeItemActive`
queue the ruck event for the old item and the slot event for the new one in one call, and
`CLevel::ProcessGameEvents` applies both in one pass, so no poll runs between them. That the poll
(`CActor::UpdateCL`) never runs inside that pass is from the call structure, not from a run. †

**Decision: accept the transients, and count them.** The 100 ms cap does not merge them: the first
state of a pair still goes out at once. If a row sends more than the table says, send only a sample
that equals the previous frame's sample. That costs one frame of latency and one more stored sample.
It is not built up front.

## Open: the weapon compared by id

The message names the weapon by item id, but the poll compares its section. Swapping one weapon for
another of the same section in the same slot therefore sends nothing. †

Comparing the id would fix that, and would also turn every grenade and bolt throw into a message,
because the next one has a new id. Whether the avatar needs that message, or re-arms visibly on it,
was not traced. It is left out of this design.

## Ordering against weapon edges

Not addressed with new code.

- `run_frame_polls` runs before `flush_actor_shots` in the manager's frame, so an equip precedes the
  same frame's shots. †
- A weapon edge needs a weapon that is already drawn, which takes far longer than one frame after
  the active slot changes.

The known gap "an edge can reach the avatar before the equip" should close. It stays in the guide
until an in-game run shows it gone.

## Rejected: dirty-flag hooks

Engine hooks would mark the gear dirty and the same snapshot would flush on the next tick.

It buys nothing over the per-frame comparison: both send within one frame, and both lose the
250 ms debounce. It costs a hook at every site that can change a sampled field:

| Field | Sites |
|---|---|
| Worn slots | `CInventory::Slot`, `Belt`, `Ruck`. Hooked today by `xrr_on_actor_item_place_changed`, which returns on the host |
| Weapon view | The active and next slot are assigned in `CInventory::Activate` (four places), `CInventory::Update` and the inline `SetActiveSlot` in `Inventory.h` |
| Visual | `CActor::OnChangeVisual`, one site |
| Fire mode | `CWeaponMagazined::UpdateFireMode`, `SetFireMode`, and one read from a packet that was not traced |
| Head torch | `CTorch::Switch` and two other assignments in `Torch.cpp` |
| Hand light | The working flag's setter in `CustomDevice.cpp` |
| Hand device | The HUD state, through `CHudItem::OnStateSwitch`; direct `SetState` callers were not traced |
| Worn light | `xrr_player_set_worn_light`, already ours |

That is about fifteen guarded edits in six engine files. A site that is missed, or added by an
upstream merge, desyncs silently, so the design would still need a slow poll behind the hooks.

## Not in scope: slot and place reports

A peer already reports every slot and place change of its own items as `ITEM_INTENT` `MUTATE`
(`xrr_on_actor_item_place_changed`). `xrr_mutate_avatar_item` (`sync/xrr_possession.cpp`) drops
`INV_F_SLOT` and `INV_F_PLACE` because the equip channel owns the avatar's loadout. The reason
recorded with that rule (`58efbd937`) is ownership only.

Applying those reports to the avatar would make worn gear event-driven, as vanilla's is, and would
close the gap where belt and backpack placement keep their join-time state. It is a separate design:

- the host's own actor sends no such report, and `ITEM_STATE` never carries slot or place;
- the outfit must be slotted before the helmet, which a stream of single-item reports does not
  guarantee;
- the weapon slots are filled by `MirrorRegistry::ensure_weapon`, which would then have a second
  writer.

## Checks

Host and one peer, base Anomaly, reading `equipped_sends` from the `[xrr-stats]` line.

1. Stand still for a minute: zero sends.
2. Each row of the table above: the message count matches.
3. Draw a weapon and fire or reload at once: the avatar shows the weapon before the edge plays.
4. Leave and rejoin with gear worn: the restore sends one resync and no outfit gesture.
5. With Wearable Devices, light a worn glowstick right after joining: the avatar lights.
6. Compare the `xrr::polls` zone in an Optick capture before and after. There is no earlier number
   to beat; the bar is that the zone does not grow.

## Guide changes at implementation

`docs/guides/player_sync.md`:

- "`PLAYER_EQUIPPED` is polled": every frame, by one sample struct.
- Known gaps: remove the edge-before-equip entry once check 3 passes.
