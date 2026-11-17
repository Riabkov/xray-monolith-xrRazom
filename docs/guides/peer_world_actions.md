# Peer world actions: what a peer may change, and how

How a peer changes the shared world: places and picks up furniture, throws a glowstick, deploys a
bed or a backpack, plants a mine, kicks a rat, skips time, tunes the RF receiver. The host owns the
world, so in every case the peer does its own part and the host does the world's part. This guide
lists each mechanism and its traps. Items a peer carries, drops and loots are in
[item_sync.md](item_sync.md); so are the workshop, cooking and repair dialogs
([the chain window](item_sync.md#container-held-writes-the-chain-window)). The use-intent API for mod
authors is in [modding_guide.md](modding_guide.md) §6, and the TIME_SYNC mechanics are in
[networking.md](../engine/networking.md#the-world-clock).

Paths are relative to `src/xrGame/xrRazom/` unless stated otherwise. Lua scripts are in
`xrRazom/gamedata/scripts/`.

**In short:** split every action into an **actor half** (the acting player's own inventory, screen
and sounds), which the requester runs locally, and a **world half** (create, release, change a world
object), which only the host runs. The peer asks; the host acts; the result reaches every player
through ordinary sync: creation rows, item facts, map spots, `TIME_SYNC`. A peer never fakes the
world half locally.

## Contents

- [Use-intent verbs](#use-intent-verbs) — the wire, dispatch, gifts back, the verb list
- [Hideout Furniture](#hideout-furniture) — place, pick up, lamps, linked stashes, showcases
- [Placed stashes](#placed-stashes) — backpack deploys, pickup
- [Glowsticks](#glowsticks)
- [Beds](#beds)
- [Mines](#mines)
- [Using a live monster](#using-a-live-monster) — the rat kick, `PEER_NPC_USE`
- [The world clock](#the-world-clock)
- [The RF receiver](#the-rf-receiver)
- [Decisions that stand](#decisions-that-stand)
- [Known gaps](#known-gaps)

## Use-intent verbs

`xrr_use_intent.script` is the general carrier: a peer names a verb, the host runs the handler
registered for it.

1. **Peer:** `xrr_use_intent.request{verb, obj_id, state, args, …}` sends `WORLD_USE_INTENT`
   (`xrr_world_send_use_intent`, `net/xrr_rpc_world.cpp`): `str verb, u32 obj_id, u8 state,
   str args`, reliable, to the host only. It is never relayed. The Lua binding behind it
   (`lua_world_send_use_intent`, `net/xrr_net_script.cpp`) takes a `u16`, so the `obj_id` never
   carries more than 16 bits.
2. **Host:** `handle_use_intent` resolves the sender's netid from the **connection**
   (`netid_by_conn`), not from the payload, so a peer cannot speak for another player. It passes the
   netid as a decimal string to Lua `OnWorldUseIntent` = `xrr_use_intent.dispatch`. An unknown verb
   is dropped with a loud log line; that is what happens when the host lacks the mod. A peer that
   receives one drops it.
3. **Handler:** runs the world half with the sender's netid. The result goes out as normal sync.
   `dispatch` does not require the object to be online; that is each handler's call
   ([presence](#decisions-that-stand)).

Registering a verb twice overwrites it, with a log line. The handler and request API, deduplication
and the rules for handlers are in [modding_guide.md](modding_guide.md) §6. Four traps:
- **`state` arrives as a raw number.** Compare `state ~= 0`; `0` is truthy in Lua.
- **Anomaly's `strformat` is not `string.format`.** It substitutes `%s` only and leaves every other
  specifier as literal text (`_g.script`). Build `args` with `tostring` and concatenation.
- **Deduplication covers only waiting requests.** The `inflight` table is keyed on verb, object and
  `state`, and holds only requests that have a `resolve` function. While a poll is live, a repeat
  sends nothing. With the same `args` it adds its `on_ready` to the poll's waiters (once per
  function), so a dialog's warm-up request and the click right behind it both get the answer. With
  other `args` it is dropped, because that answer is not its own: a second `hf:place` of the same item
  elsewhere would deploy a duplicate fixture. A different `state` (showcase mount, then unmount) is a
  request of its own and is sent. A fire-and-forget request (no `resolve`) is sent every time.
- **A container take and a verb sent in the same Lua call arrive out of order.** A peer's takes are
  frame-coalesced (`xrr_tick_intent_takes`, `sync/xrr_container_intent.cpp`, flushed from
  `XrrNetManager::update`), while `request()` sends inline on the same reliable lane, so the host sees
  the verb first. Send the verb a frame later, as `xrr_patch_autolooter.script`
  (`request_delete_when_settled`) does for its corpse delete.

**Gifts back to the requester.** A pickup verb hands the item to the peer with
`XrrPlayers():SendGiftSection(sender_netid, section, condition)` (`xrr_item_intent_gift_section`,
`net/xrr_item_intent_send.cpp`). It is a quiet grant, carrying section and condition only; see
[gifts](item_sync.md#gifts).

Registered verbs, by patch. Most patches register a verb only when the mod function it serves exists.
`xrr_patch_gso` and `xrr_patch_wpo` register at file scope, so a host without those mods logs no
"unknown verb" for them.

| Verbs | Patch |
|---|---|
| `hf:place`, `hf:pickup`, `hf:lamp_toggle`, `hf:lamp_refuel`, `hf:workshop_stash` | `xrr_patch_hideout_furniture` |
| `hf:stove_stash` | `xrr_patch_hf_expansion` |
| `hf:harvester_stash`, `hf:harvester_insert`, `hf:showcase_mount` | `xrr_patch_hf_gadgets` |
| `hf:radio_power`, `hf:radio_volume`, `hf:radio_channel` | `xrr_patch_hf_radio` |
| `xrr:stash_pickup` | `xrr_net_server` (host half) |
| `gs:throw`, `gs:pickup` | `xrr_patch_glowstick` |
| `anomstash:place`, `anomstash:pickup` | `xrr_patch_anomalous_stash` |
| `campfire:place` | `xrr_patch_campfire_placeable` |
| `mags:eject`, `mags:unload`, `mags:drop`, `mags:eject_ground` | `xrr_patch_mags_redux` |
| `wpo:fieldstrip`, `wpo:replace_part` | `xrr_patch_wpo` |
| `pba:corpse`, `pba:bleed` | `xrr_patch_pba` |
| `drx_da:flash_time` | `xrr_patch_drx_da` |
| `aysd:advance` | `xrr_patch_aysd` |
| `gso:corpse_stash` | `xrr_patch_gso` |
| `skills:scavenge` | `xrr_patch_skills` |
| `autolooter:delete` | `xrr_patch_autolooter` |
| `dropper:spawn` | `xrr_patch_model_dropper` |
| `xrr_comp` | `xrr_patch_companions` (the one verb without a namespace; a rename would break mixed-version sessions, since verb names are outside the handshake fingerprint) |

**Two messages stay what they are.** `INTERACT` carries symmetric state events only (campfire,
button; `handle_interact`, `net/xrr_rpc_world.cpp`), relayed to everyone. A campfire is applied in C++
(`xrr_world_apply_campfire`, a no-op when the flame already matches); a button goes to Lua
`OnPlayerSwitchButton`, which presses it with `try_switch`; the press is sent from a wrap of vanilla
`ph_button:use_callback`, and a wrap of `__init` records `storage.button_action` for that lookup.
Guitar and harmonica wrap vanilla `itms_manager.use_guitar` / `use_harmonica`, learn the track it picks
by swapping `sound_object` for that one call, and send `SendPeerAnimLoopItem`. The host's own flame changes are sent from `CZoneCampfire::turn_on_script` /
`turn_off_script` (`xrr_on_campfire_toggle`). A peer's are sent by `xrr_patch_activatables`, which
wraps vanilla `bind_campfire.campfire_go_on` / `campfire_go_off` and calls them unchanged: it snapshots
every campfire's flame, runs the vanilla call, and sends each campfire that changed, by the campfire's
id. Vanilla's own functions, and every mod that wraps them or `actor_on_item_use` / `use_campfire`,
run as in single player, but only a flame changed inside that call is sent: a mod that lights later
(a deferred time event) or calls `turn_on()` directly, like Placeable Campfires, stays local to the peer. `PEER_STASH_DEPLOY` serves
the vanilla stash and bed deploys only ([placed stashes](#placed-stashes), [beds](#beds)). Furniture
placement and showcase mounts are verbs.

## Hideout Furniture

### Placing

A peer cannot create the fixture, so `hf:place` sends everything the host needs
(`xrr_patch_hideout_furniture.script`).

1. **Peer:** two module functions are hooked.
   - `create_object` is the routed site. It forwards only while a source item is pending, so the
     mod's `spawns.ltx` pass, which runs on every machine, stays a no-op on the peer.
   - `func_place_item` keeps the item. The mod's key handler releases the item right after
     `create_object`, and that handler is a local function, so it cannot be wrapped. So the patch
     never passes the item's id to the mod. It releases the item itself in `on_ready` (step 4).
2. **Wire:** `args` = `section|x|y|z|ax|ay|az|lvid|gvid`, then `key=Tvalue` per mod data entry
   (`T` is `b`, `n` or `s`), condition included. The angles are euler, converted on the peer. Numbers
   are written with `tostring`.
3. **Host:** calls the mod's own `create_object`, then `update_data` with the payload. It does not
   fire `hf_on_furniture_place`: its listener opens a recording prompt on the host's screen.
4. **Peer:** resolves the new fixture near the position (`level.iterate_nearest`, same section, an id
   not seen before the send). It releases the held item in `on_ready`. On a timeout the item stays.

The fixture reaches peers as a creation row, carrying its light data.

### Picking up

`hf:pickup` covers every pickup site.

- **Peer entry sites:** the base wrapper's `pickup`, `placeable_furniture.pickup_obj` (radial and
  hold-F), the lamp, piano and radio dialogs, and the workbench's own `pickup` override and dialog.
  `_routable_pickup` names the pickup functions the patch may route. A mod subclass with its own
  unknown `pickup` keeps the vanilla path.
- **Host** (`host_pickup`): refuses an unresolved netid *before* releasing anything, checks the
  object, reads its condition (the live binder's fuel, else the stored `hf_data` condition, else 1),
  releases it, and gifts the item back. Before the release it frees each emptied linked box.
- **A fixture with a linked box must be empty first.** Each patch whose fixture owns a hidden box
  registers it with `xrr_use_intent.register_linked_box{ peer, host, release }`: the workbench
  (`workshop_stashes`), the stove (`stove_stashes`, `xrr_patch_hf_expansion.script`) and the harvester
  (the mod's own table read through `harvester_save_state`, `xrr_patch_hf_gadgets.script`).
  `linked_boxes_of(owner_id)` asks the `peer` or `host` lookup for this machine. The peer refuses a
  box it sees stocked (`st_xrr_hf_storage_not_empty`); the host refuses again, and also while a box is
  offline on its side, because it needs the live box to test emptiness. A mod's cleanup would empty
  the box into `db.actor`, which on the host is the wrong player, and the gift carries section and
  condition only. `release` frees the box where the mod has no cleanup of its own (workbench, stove);
  the harvester has none, because its `net_destroy` releases its emptied box with the fixture.

`se_object[id]` needs no cleanup: `alife_storage_manager` purges it when the entity unregisters.

### Lamps

- **`hf:lamp_toggle`** is fire-and-forget. The peer runs the vanilla actor half (tool wear, the
  message) and does not set `is_on` itself. The host updates the lamp's data; the change comes back as
  a fixture mutation.
- **`hf:lamp_refuel`**: the peer consumes the fuel and keeps vanilla's local `wrapper.fuel = 1.0`,
  because the lamp binder caches fuel and never re-reads the replicated value. The host sets the
  binder's fuel, or the stored condition when the lamp is not live.

### Linked stashes

A workbench, stove or harvester owns a box that the mod creates lazily on first use. A peer cannot
create it, so the request waits for an answer:

| Verb | Link read by the peer |
|---|---|
| `hf:workshop_stash` | the `workshop_stashes` world registry, mirrored ([stash reads](item_sync.md#stash-reads-the-world-m_data-mirror)) |
| `hf:stove_stash` | a bridge key on the stove, also copied into `stove_stashes` |
| `hf:harvester_stash` | a bridge key only |

**The host handler runs the mod's own create function.** The stove and harvester mods do not separate
creating the box from opening it, but the open is a named time event. So the host calls the mod function, then cancels the
open with `RemoveTimeEvent`. That beats copying the creation logic. (The workbench's `GetStash`
creates without opening, so there is nothing to cancel.) The stove and harvester handlers
(`host_stove_stash`, `xrr_patch_hf_expansion.script`; `host_harvester_stash`,
`xrr_patch_hf_gadgets.script`) need the fixture online on the host and refuse otherwise; the peer can
retry.

**Reading the link back differs per mod.** The stove writes straight into `stove_stashes`. The
harvester keeps a module-local table that only its own save hook aliases into `m_data`, so the host
calls `bind_artifact_harvester.harvester_save_state(m_data)` first. Never write `harvester_stashes`
from outside, and never mirror it to peers.

**Harvester inserts and removals run the mod's own move handlers** (`xrr_patch_hf_gadgets.script`).
Every handler resolves its box through `harvester_stashes`, so on a peer it ignores the box. Both handlers
are local; the patch reads them as upvalues of the mod's `ensure_callbacks_registered` and calls them
with the harvester id as `case_id`, which they accept without the mapping.
- **Peer:** the patch keeps its own box → harvester map, filled when `hf:harvester_stash` resolves.
  Its `ActorMenu_on_item_before_move` runs the mod's `on_item_before_move`, so the allowlist,
  the condition check and "one input" refuse before anything moves. An accepted artifact insert
  sends `hf:harvester_insert` (`obj_id` = item, `args` = harvester id).
- **Host:** `host_harvester_insert` waits up to 3 s for the peer's `PUT` to land in the box, then
  runs `on_item_after_move` as an actor-bag insert: active slot, display copy, production. A peer's take
  out of the box (`xrr_on_peer_item_take`, `host_harvester_take`) runs it as a move out, which clears
  the slot and the display.

The peer opens the box with `xrr_use_intent.open_box_when_online`, which gives up after 10 s; the
workbench's own workshop window opens through the mod's `OpenWorkshop`, 0.1 s after the link resolves
(`peer_use_workshop`).
The stove dialog defers nothing onto itself: it deletes itself on close, so a pending callback would
fire on a dead object. Opening the stove dialog warms the link (`peer_warm_stash`), and the peer's
`UICookStove:UseCook` runs vanilla only once the link resolves, else it shows a "still syncing"
message (`peer_use_cook`). `UICookStove:Pickup` is not wrapped: its button is commented out in the
mod.

### Weapon showcases

`hf:showcase_mount` (`xrr_patch_hf_gadgets.script`, the Gadgets copy of `weapon_showcase`) mounts or
unmounts by `state`. `obj_id` is the *item*, not the case, so two mounts on one case do not
deduplicate each other. The displayed weapon is a second world entity created by the host next to the
case.

- **The host publishes the display map** into the case's `se_object` from both its spawn and remove
  functions, so its own mounts replicate too. On the peer the map is a mirror, and
  `respawn_weapon_displays` does nothing there.
- **The host refuses a peer's pickup of a display** (`host_showcase_veto` on
  `xrr_on_peer_item_before_pickup`), reading its own map. The peer's mirror of the map drives the
  freeze: a `game_object_on_net_spawn` refresh (weapons within 5 m) and a 5 s `display_pump` that
  re-reads the maps of cases within 30 m.
- **Pose and pin are the host's.** The display arrives as a row with its euler angle and the
  `XRR_ROW_FIXED` flag; the peer applies them at spawn. Never re-derive a pin on the peer from the map.
  The mod's freeze fixes each physics element, so the pinned test is `CPhysicsElement::isFixed()`
  (`xrr_item_is_fixed`, `sync/xrr_item_facts_host.cpp`), not the physics object's active flag.

## Placed stashes

**Deploying** (`xrr_patch_client.script`) sends `PEER_STASH_DEPLOY`; the host's `OnPeerStashDeploy`
(`xrr_net_server.script`) creates the box and its map spot.
- **Backpack** (`item_backpack.UICreateStash:OnAccept`): an `inv_backpack` with the `treasure` spot.
- **Quick Release** (`actor_on_item_use` for `itm_actor_backpack`): sends the deploy and releases the
  backpack item without waiting for the box, then polls every 0.25 s, 60 times (≈15 s), for an
  `inv_backpack` within 2 m that it had not seen before, and moves the items in with vanilla's own
  filter. Releasing before the host confirms loses the item if the host never creates the box; that is
  kept because `inv_backpack` creation does not fail in practice.
- **`itms_manager.use_place`**: forwarded with the `__no_spot` sentinel (no spot, no bookkeeping; the
  facing angle is dropped).

**Picking up** a placed stash (a vanilla backpack, a Hideout Furniture crate, a trash can) fires
`actor_on_stash_remove`, and the stash is listed in vanilla's `player_created_stashes`.
`xrr:stash_pickup` covers the class:

1. **Peer** (`xrr_patch_client.script`): cancels vanilla's pickup, refuses a non-empty box with a
   message, and sends the verb.
2. **Host** (`xrr_net_server.script`): requires a player-created stash that is online and empty, then
   removes its map spots (which tells the peers), releases it, and gifts the item back at condition 1.
   An offline box
   is refused, and the peer can retry.

## Glowsticks

The Glowsticks mod does not throw an item: it releases the inventory `device_glowstick` and creates a
separate lamp object, `lights_glowstick`. On a peer the release would go through and the create would
not, so the stick vanished. `xrr_patch_glowstick.script` keeps the actor half on the peer and sends:
- **`gs:throw`**, `state` 1 for a throw and 0 for a drop. The host creates the lamp and, for a drop,
  releases the dropped item at its shared id.
- **`gs:pickup`**. The host refuses a burnt-out or untracked lamp, otherwise releases it and gifts the
  item back.

The lamp reaches peers as a creation row. The patch applies itself from its own `on_game_start`,
gated on the mod's `zz_glowstick_mcm` module and on its `glowsticks` table, which
`unlocalizer_xrr_glowstick.ltx` makes module-visible (without it the patch logs "unlocalizer missing"
and stays off).

In GAMMA the live copy of the mod script is G.A.M.M.A. Starting Loadouts', not Glowsticks
Reanimated's. The two copies are nearly identical, so it is easy to read the wrong one.

## Beds

Sleeping bags (`ph_sleepbag`) and tents (`ph_tent`), from vanilla `item_tent.script`.

**The bed is a world object and rides creation rows.** Its PDA sleep spot rides the stash channel
(`sync/xrr_pda_stash.cpp`), which links the spot to the bed or parks it until the bed lands
([beds and stashes](world_sync_objects.md#classes-with-their-own-rules)).

**Deploy from a peer** (`xrr_patch_client.script`):
- **Sleeping bag.** Vanilla runs this branch inline, with no function to override, and dereferences
  the create's result. So the peer's `_G.alife_create` catches `ph_sleepbag`, sends
  `SendPeerStashDeploy` (`PEER_STASH_DEPLOY`), and returns a stub `{ id = 65535 }`. A wrap of
  `level.map_add_object_spot_ser` drops the spot vanilla then adds for that stub. It is keyed on the
  stub id, not the spot type, which vanilla's safe-house sleep zones share. Vanilla does the item
  transform itself: it consumes the bag and gives the compression bag.
- **Tent.** The `item_tent.itm_tent_func` override sends the deploy 3 m ahead and gives the
  `itm_tent_bag` locally, as vanilla does.
- **Host:** `OnPeerStashDeploy` creates the bed, adds the sleep spot and records it in `item_tent`'s
  tables.

**Pack up** (`patch_sleepbag_packup`, `xrr_patch_common.script`, both roles):
- **Peer:** `XrrAlife():StashHostId` finds the bed's host id (only once its spot has linked), sends
  `RequestEntityDespawn`, and swaps the item locally.
- **Host:** removes the map spot *first*, clears `item_tent`'s tables (`xrr_forget_bed`), then
  releases the bed. Vanilla releases the bed without removing its spot through Lua, so the stash
  seam would never fire and peers would keep the bed. For a peer's request `handle_despawn_request`
  (`net/xrr_rpc_world.cpp`) does the same in C++: `RemoveMapLocation` + `xrr_on_lua_spot_removed`,
  then `xrr_forget_bed`, then `xrr_release_entity` †.
- The peer overrides `get_nearby_tent` to look for the physical tent, because it never fills
  vanilla's `spawned_tents`.

**The sleep spot type is shared** with about 14 static safe-house and bunker sleep zones. So the stash
channel admits the sleep spot only for a bed section (`is_bed_section`, `sync/xrr_pda_stash.cpp`);
otherwise a peer would grow an anchor at every safe house.

## Mines

Proximity mines (`txr_mines`) are host-authoritative (`xrr_patch_mines.script`).

1. **Plant.** The host and solo run vanilla `txr_mines.plant_bomb`. A peer's wrap plays the FX and
   sends `PEER_MINE_PLANT` (`XrrWorld():SendPeerMinePlant`); the host creates the mine
   (`host_create_planted_mine`). The peer releases the source item on vanilla's own 0 s time event
   (`release_planted_mine`) †.
2. **Trigger.** `txr_mines.trigger_mine` and `mine_killer` do nothing on a peer. Vanilla's trigger loop
   runs from `npc_on_update`, which peer avatars never fire, because they have their own binder. So a
   host `actor_on_update` hook feeds each avatar (`XrrPlayers():GetPeerLocalIdAt`, 1-based) through
   vanilla `generic_on_update`.
3. **Blast.** The host explodes the mine; peers get it as `EXPLOSIVE_EXPLODE`.

## Using a live monster

Vanilla's rat and tushkano kick is three lines of Lua, not an engine feature. `bind_monster.script`'s
`generic_object_binder:update` registers `use_kick` as the `use_object` callback every tick for
`tushkano_s` and `rat_s` while the monster is alive. `use_kick` hits the monster (power 1, wound,
impulse 1000, `draftsman = who`), and ordinary hit physics makes it fly. There is no prompt in vanilla
either (its tip line wraps `set_tip_text` in itself). Don't add one.

**Why a peer has nothing to run.** A mirror's binder never ticks: `CGameObject::shedule_Update`
(`GameObject.cpp`) skips `CScriptBinder::shedule_Update` for `xrr_is_remote_authored`; among mirrors
that predicate holds only for a live one (it also holds for every avatar). So a live mirror never registers the kick. A dead mirror's
binder does tick, which is how vanilla's corpse-loot callback still registers.

**`PEER_NPC_USE`** (`sync/xrr_npc_use.cpp`) relays the use itself:
1. **Peer:** `CActor::ActorUse` (`ActorInput.cpp`) calls `xrr_relay_mirror_npc_use` in place of
   `m_pUsableObject->use(this)`. It relays only on a peer with a session active, for an
   `xrr_is_npc_mirror` target that is alive (`g_Alive`) and a monster (`cast_base_monster`). Then it
   sends `u64 netid, u16 target_id` reliably to the host and skips the local `use()`. Otherwise
   vanilla runs.
   - Dead mirrors fall out on `g_Alive`; their loot stays with `MUTANT_LOOT`
     ([mutant loot](item_sync.md#mutant-loot)).
   - Stalkers fall out on `cast_base_monster`. Their use callback is registered on the peer (at
     `net_spawn`), and running it on the host would open the host's talk or loot window.
2. **Host:** `xrr_handle_peer_npc_use` refuses a payload netid that is not the sending connection's
   (`xrr_sent_by`, as `PEER_NPC_HIT` does), refuses id 0 (the host's actor), resolves
   the avatar and refuses it when dead or downed (`xrr_wounded_is_netid`), re-checks alive and monster
   on its own copy of the target, and calls `target->use(proxy)`. Whatever callback
   the host's binder installed runs with the avatar as `who_use`: vanilla `use_kick` or a mod's
   replacement. The hit is an ordinary host hit (damage, goodwill, impulse), and the flight reaches the
   peer on `ALIFE_NPC_STATE_BULK`. There is no reply message.
3. **`CGameObject::use`, not `CScriptGameObject::Use`.** The Lua-bound method has an actor-only tail
   that opens a loot window (`StartCarBody`) for an inventory-owner target, and the avatar is
   `CActor`-derived.

A mod's scripted `obj:use(actor)` on a peer's mirror is not relayed; it still lands on the empty
callback. In GAMMA, Artefacts Reinvention's copy of `perk_based_artefacts.script` (the winning copy)
comments out mod 52's `use_kick` / `update` wrappers and kicks from an `on_key_press` handler instead,
so the relay carries only vanilla's kick there ([perk_based_artefacts.md](../gamma/mods/perk_based_artefacts.md)).

## The world clock

**The host owns the clock.** The binding behind `level.change_game_time` (`level_script.cpp`) is the
chokepoint:
- **On a peer**, `xrr_time_advance_blocked` turns a local jump into a no-op and logs it.
- **On the host**, every jump calls `xrr_on_engine_time_advanced` afterwards, which sends `TIME_SYNC`
  to the peers.

`level.set_time_factor` has the same shape: blocked on a peer (`xrr_time_factor_blocked`), broadcast
from the host (`xrr_on_engine_time_factor_changed`). In vanilla only the emission and psi-storm
managers call it. Engine slow-motion (the `time_factor` and `freeze_time` console commands, which some
GAMMA mods drive) is refused while a session is active, on the host too
(`xrr_device_time_factor_blocked`, `console_commands.cpp`).

**A peer's own time cost goes through the host.** A patch arms the next jump with
`XrrWorld():ArmTimeForward(reason)`; the armed jump is sent as `TIME_ADVANCE_REQUEST` instead of being
blocked. Two patches arm: `xrr_patch_fasttravel` (fast travel) and `xrr_patch_wait` (Wait.script's
book skips). On the host:
1. `handle_time_advance_request` (`net/xrr_rpc_world.cpp`) passes the request to
   `xrr_time_advance_host_apply` (`net/xrr_time_authority.cpp`). It accepts known reasons only, caps
   the length, drops an identical request (same reason and length) from the same peer within 4 s, and
   applies the jump.
2. The handler then calls Lua `OnTimeAdvanced` (`xrr_patch_weather.script`), which fires the script
   callback `xrr_on_time_advanced`.
3. The clock change reaches everyone as `TIME_SYNC`.

**Group actions** (`xrr_group_action.script`) refuse an action until the party is gathered:
- **Book skips** (Wait.script) need every player within `xrr_gather_radius` metres (console
  variable, 5–250, default 10; the host's value wins when connected).
- **Fast travel** needs the same, but only while `xrr_party_fast_travel` is on. It is hooked at
  `pda.property_box_clicked` and, with Fair Fast Travel installed, at its `advance_trip_time` (which
  covers guide travel too), with an `on_try_fast_travel` veto.
- **Sleep** uses a fixed 4 m radius (`SLEEP_RADIUS`, `xrr_patch_weather.script`). How a peer's sleep
  moves the clock is in [immersive_sleep.md](../gamma/mods/immersive_sleep.md).

**Why block at the source.** `TIME_SYNC` moves a peer's clock forward only and has no periodic
heartbeat ([networking.md](../engine/networking.md#the-world-clock)). A peer that ran ahead of the
host could never be corrected, so every forward jump is stopped where it starts.

## The RF receiver

Vanilla's `detector_radio` (`item_radio.script`) is a client-side sensor. Each machine would roll its
own stash frequencies (`RF_stashes`), and quest targets (`RF_targets`) would never reach the peer.
`xrr_patch_radio.script` makes the host own both tables and keeps the vanilla scanner:
1. **Host:** wraps `item_radio.add_target` and `add_stash` and sends each change as an `RF_BIND`
   delta. It sends the whole table, as a replace, at each join. C++ carries the blob unread
   (`xrr_pda_send_rf_bind`, `net/xrr_rpc_pda.cpp`); its format is Lua's. It also wraps
   `item_radio.clear_stash` and resends the full table (`pack_rf(true, …)`), since the delta form has
   no stash removal. A peer's loot clears the host's entry through `xrr_patch_radio.host_clear_stash`,
   called from `xrr_on_stash_cleaned` †.
2. **Peer:** writes the vanilla globals directly. Ids are shared host ids; there is no translation. A
   target whose object the peer does not hold yet waits in `_pending`, is re-checked every 2 s, and
   leaves `_pending` once its object exists †.
3. **Removals.** A carried item is reparented, not unregistered, so vanilla would beep at it forever.
   The host clears a target when a player takes it (`host_clear_pocketed_target`, on both
   `actor_on_item_take` and `xrr_on_peer_item_take`), and drops targets whose object is gone. It does
   not clear on any reparent: a fate-task target may sit in a corpse.

The host half runs only when `XrrIsHosted()`. The peer half (applying `RF_BIND`, the 2 s
reconcile) runs on peers.

## Decisions that stand

- **One authority per half.** The requester runs the actor half; the host runs only the world half;
  the answer is replicated state or an existing targeted channel (the gift), never a new reply
  message. So a host handler is never the mod's function verbatim when that function mixes halves:
  `toggle_light` would wear the host's matches, and `wrapper:pickup()` would give the item to the
  host's actor.
- **A pickup has one authority.** The host reads the condition (where the item has one), releases the
  object and gifts the item; the peer never creates the item itself when the fixture disappears. A disappearance
  cannot say *why* it happened, so two peers racing, or a peer racing the host player, would each get
  a copy, and a timeout followed by a late release would lose the item.
- **Each verb class states its own failure policy:**

  | Class | On a host miss, timeout or crash | Policy |
  |---|---|---|
  | Fire-and-forget toggles (`hf:lamp_toggle`) | the actor half is spent, no echo | accepted skew; heals at the next fixture-data flush |
  | Stash creation (`hf:*_stash`) | the poll gives up loudly | retry by clicking again |
  | Pickups (`hf:pickup`, `gs:pickup`, `xrr:stash_pickup`, `anomstash:pickup`) | the host decides both halves | never loss-favouring: no timeout or race loses the item |
  | Placement (`hf:place`) | the source item is held until the fixture appears | favours a duplicate; gives up loudly with the item intact |

  A host save load restores the world while PeerDb keeps the peer's inventory, so a pickup before the
  load duplicates, and a placement loses the fixture but keeps the item. That cannot be solved inside
  this seam.
- **Presence is each handler's call.** The dispatcher never requires the object online. Every peer is
  on the host's level ([moving the party](session_lifecycle.md#moving-the-party)), so a fixture near
  a peer is online on the host, but a handler still states what it needs. A handler either works on
  the server entity and its stored data (`hf:lamp_toggle`, the release in `hf:pickup`) or needs the live object and says what happens without it: `hf:lamp_refuel` falls back
  to the stored condition, while the stove and harvester stash verbs, `xrr:stash_pickup` and a
  workbench pickup refuse.
- **Hook the mod's consequence function, per mod.** Not `ui_on_interaction`: that only opens a local
  dialog, which is safe on a peer. Not a generic `bind_hf_base:use_callback` wrap: there is nothing
  generic to do there, and it covers only one mod family. Not the `hf_obj_manager` funnel: peer
  binders write `condition` through it every frame, so forwarding all writes would spam verbs. For
  placement, wrap `create_object`; `hf_on_furniture_spawn` fires inside it after the create, which a
  peer's gate refuses, so it never runs on a peer. The same patch file owns both halves of its verbs.
  A patch that copies a mod body notes that its wraps must be re-checked on a mod update.
- **Verb names go on the wire, with no central table.** A verb exists once a script registers it, so a
  third-party patch needs no shared file. Rejected: numbering verbs locally (the two machines mis-route
  silently when their patch sets differ, which a script-only addon does without changing the config
  fingerprint) and a host-synced name-to-number table (join state whose only job is to shorten a
  string). Verbs are user clicks, so the string costs nothing, and a patch-set difference shows up as
  the host's "unknown verb" line.
- **Requests and state events are different messages.** `INTERACT` stays symmetric and relayed; a
  request on it reached peers that could only ignore it. `PEER_STASH_DEPLOY` stays vanilla-only;
  moving the vanilla deploys onto a verb would be a cleanup, not a plan.
- **A monster use relays the use, not the hit.** Registering the kick on the mirror and relaying its
  hit through `PEER_NPC_HIT` would need no new message, but xrRazom would then decide which monsters
  are kickable and with which handler, a second copy of the binder's logic that drifts from any mod
  that changes `use_kick`. It is not a use-intent verb either: a Lua handler whose only body is
  `obj:use(who)` is a DLL→Lua→DLL round trip. Un-gating the mirror's binder is out: that gate stops
  schemes from fighting the NPC stream. The hook sits at `CActor::ActorUse`, not
  `CUsableScriptObject::use`, so "the user is the local actor" holds by construction and the base
  class stays vanilla.

## Known gaps

- **A peer-planted mine credits the host.** `txr_mines`' `npc_on_before_hit` re-issues a mine's hit
  with `db.actor` as the draftsman, which on the host is the host player; its witness check also
  uses the host actor.
- **A burnt-out glowstick keeps glowing on peers** until the host despawns the lamp. The host's
  `turn_off` is a client-side lamp call with no message, and mirroring the burn-down would be a second
  simulation.
- **A peer's lamp fuel drifts** from the host's between binder re-inits, for every host-side fuel
  change.
- **A host-side refusal of a pickup is silent on the peer.** The peer can refuse with a message only
  for a link it has resolved: a harvester or stove the host stocked and the peer never opened has no
  bridge key there, so the host refuses with a log line alone. Use-intent has no reply channel.
- **A harvester that switches offline on the host evacuates into the host's player** †. The mod's
  `net_destroy` runs on every offline switch (`cleanup_harvester_stash`, `bind_artifact_harvester.script`)
  and moves the box contents into `db.actor`, the host player, whoever stocked it. Whether a harvester
  near a peer but far from the host goes offline on the host is unchecked.
- **The kicker's own mirror raises no hit callback.** The kick's hit happens on the host, and the only
  host→peer hit echo, `PEER_NPC_HIT_ECHO`, is sent from the `PEER_NPC_HIT` handler alone
  (`net/xrr_rpc_npc_hit.cpp`). Peer-side scripts keyed on "the actor hit a monster" stay silent for
  that peer's own kick. Flight, damage, goodwill and aggro are all the host's and stream back.
- **`dispatch` does not bound `obj_id`.** `SendUseIntent` takes it as `u32`, the wire's own width, so
  no id wraps; a handler still checks ids itself (`xrr_patch_pba` `creature` refuses 0 and anything
  ≥ 65535), and one that calls `level.object_by_id(0)` gets the host's actor. A bound must let 65535
  through: `xrr_patch_companions` sends it as its "all" sentinel.
- **Quick Release still runs its own poll** instead of `xrr_use_intent.request`.
- **A modded bed section** (`placeable_section`) needs adding to `is_bed_section`.
- **Guide travel without Fair Fast Travel** is not covered by the time hooks.
- **A parked RF target can briefly match the wrong object** if its id is reused before the target's
  object exists on the peer. Reconcile corrects it.
