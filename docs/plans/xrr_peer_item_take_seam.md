# Peer item-take seam — design for issue #64

**Status:** Implemented on `fix/peer-item-take-seam` (2026-09-07), `cl /Zs` + LuaJIT
parse-checked; unbuilt, in-game gates in §6 unrun. Derived against `develop` @ 2ee95b182.
**Issue:** [#64](https://github.com/Riabkov/xray-monolith-xrRazom/issues/64) — a peer's
ground pickup never fires the host's `actor_on_item_take`; GAMMA world loot is the exemplar.
**Classification:** general gap (a class of handler behaviour), fixed in xrRazom proper, plus
one vanilla-script adapter for the exemplar. No new wire slot.

## 1. Mechanism, verified

`actor_on_item_take` is the engine's `eOnItemTake` callback delivered to the *taking
entity's* script binder (`src/xrGame/InventoryOwner.cpp:336-344`, reached from
`CActor::OnItemTake`, `src/xrGame/Actor.cpp:2550`). On the host a peer's pickup is a
possession transfer into the peer avatar: `xrr_handle_player_item_pickup`
(`src/xrGame/xrRazom/net/xrr_rpc_player_sync.cpp:566`) → `xrr_transfer_item`
(`src/xrGame/xrRazom/sync/xrr_possession.cpp:71`) → `Game().SendPickUpEvent(avatar, item)`
(`:191`). The avatar is a `CActor` whose binder is the deliberate no-op `bind_avatar`
(`xrRazom/gamedata/scripts/xrr_core.script:247`), so the callback fires into nothing. The
ownership event also runs `xrr_on_world_item_taken` → `broadcast_item_move`
(`src/xrGame/xrRazom/sync/xrr_world_items.cpp:1210, :752`) synchronously, which is what states
`ITEM_MOVE` to every peer.

On the peer the picture is complete: the dest-self `ITEM_MOVE` goes through the move verb,
which ends in its own `SendPickUpEvent` (`xrr_possession.cpp:514`), so the peer's real
actor fires `actor_on_item_take` with every handler the peer has loaded. The peer is not
missing the callback. The host is.

The exemplar's data path (issue §"Exemplar") holds: the entity is 1.0 on both machines,
the 67 % is `world_itm_num[name]` in the host's actor m_data, and `game_setup` applies it
only from `actor_on_item_take` (`D:\GAMMA\mods\G.A.M.M.A. ZCP 1.4 Balanced Spawns\gamedata\scripts\game_setup.script:484-543`;
that copy wins the MO2 order). One detail the issue does not state and the design depends
on: `alife_process_item` does **not** apply the roll synchronously. It records it in
`ItemProcessor.Cond[id]` (`itms_manager.script:1404-1419`), and `ItemProcessor:update`
applies it on a later `actor_on_update` tick (`:1168-1196`).

## 2. What already exists

A host-side seam for exactly this event is already in the tree:

- `xrr_rpc_player_sync.cpp:664-674` — after a successful `xrr_transfer_item` the pickup
  handler calls `xrr_host_on_peer_item_take(avatar_id, item_id)`.
- `xrr_net_server.script:695-701` — `AddScriptCallback("xrr_on_peer_item_take")`; the Lua
  entry fans it out with `SendScriptCallback`.
- `xrr_patch_release_item_manager.script` — its one consumer (un-marks the aged-item tracker).

It was added in 2127c59e7 for the bolt tracker and never widened. Three things make it not yet
the seam the issue asks for:

1. **It fires after the transfer.** By then `ITEM_MOVE` has left, the taker's copy is the
   authority (`xrr_apply_item_state` refuses facts about the local actor's own items,
   `xrr_possession.cpp:1716-1720`), and the host's PeerDb row is already written from the
   pre-adapter state. A handler that wants to *bake* the item (condition, uses, ammo count)
   before the taker owns it cannot.
2. **Nothing carries a host-side write on a free-standing item.** `xrr_on_item_condition_set`
   and `xrr_on_remaining_uses_changed` are gated by `xrr_own_item_to_voice`
   (`src/xrGame/xrRazom/net/xrr_item_intent_send.cpp:377-390`), which on the host means
   "parented to the host actor". Ammo count has no bridge seam at all. So even a correctly
   timed adapter's `set_condition` would stay host-local.
3. **Mods kept being handled around it.** `xrr_patch_rf_packages.script:151-185` polls
   `parent_id` every 2 s to notice a peer's pickup; `xrr_patch_nta.script:304-330` does the
   same for Baba Yaga. Both predate or ignore the seam.

So the fix is not a new seam. It is moving the existing one to the right moment, giving it a
way to state what its handlers changed, and adapting the exemplar onto it.

## 3. Which handlers the seam is for — and why `actor_on_item_take` must not be replayed

The issue's open design question was "which callbacks should the seam replay". A survey of
every `actor_on_item_take` registrant in the GAMMA profile (56 files, 26 distinct scripts
after MO2 priority) settles it. The handlers split cleanly into two kinds:

- **Taker-local:** "my actor now holds this" — HUD news, take animation, sound, device
  battery, disguise rescan, autostack, ammo aggregation into `db.actor`, slot placement,
  rank/statistics. Correct today: the peer runs them for its own pickup.
- **Host bookkeeping:** "world item X was claimed" — a per-save table keyed by the item id,
  a replacement spawn, a tracker release, a quest latch. Silently skipped today.

| script (winning copy) | class | host state it owns | harmful if replayed on the host |
| --- | --- | --- | --- |
| `game_setup` (ZCP 1.4 Balanced Spawns) | mixed | `world_itm_on/off/num`, `try_spawn_world_item`, marker | yes — HUD news; `item_weapon.ammo_aggregation` releases the item and re-creates it in `db.actor` |
| `game_statistics` (GAMMA Economy) | mixed | `anomaly:on_artefact_take`, `bind_anomaly_zone.artefact_ways_by_id` | yes — grants the host rank for a peer's artefact |
| `itms_manager` (Wildkins) | mixed | strapped flag, explosive-barrel swap, story info portion + squad | yes — jerrycan into `db.actor`, squad spawn |
| `tasks_baba_yaga` (NTA) | mixed | `state.was_teleported` latch | yes — teleports the host actor |
| `TB_RF_Receiver_Packages` (GAMMA Economy) | mixed | package job teardown | yes — reward `alife_create_item(…, db.actor)` |
| `item_milpda` (Milspec PDA) | mixed | `found_npc_pda`, faction progress | yes — HUD tip, credits the host |
| `drx_da_main`, `drx_da_main_artefacts_movement` | bookkeeping | spawned-artefact / moving-artefact tables | no |
| `item_parts` (Fermuto), `parts_match_item` | bookkeeping | per-item `parts` in se data | no |
| `meat_spoiling` | bookkeeping | `expiration_table[id]` | no |
| `item_radio` (RRFR compat only) | bookkeeping | `RF_targets[id]` | no |
| `take_item_anim`, `item_device`, `ish_toggle_scope`, `haru_quick_action_wheel_mcm`, `gameplay_disguise`, `grok_gun_condition_fixed`, `perk_based_artefacts`, `liz_fdda_redone_mutant_skinning`, `ui_hud_dotmarks`, `utils_catspaw_hudmarks`, `ui_pda_encyclopedia_tab`, `zatura_autostack` | taker-local | — | yes for most (animation, input lock, slot moves on the host's weapon, PDA unlock credited to the host) |
| `unusable_parts_handler` | mixed, but dead: gated by a hard-coded `false` | — | yes if enabled — `alife_release(item)` |
| `xrr_patch_rf_packages` (ours) | split by role already | package job teardown, via a 2 s `parent_id` poll | n/a — candidate to move onto the seam |

Two conclusions:

1. **Replaying `actor_on_item_take` on the host is wrong**, wholesale or under
   `XrrPlayerIdentityCall` (`xrr_patch_common.script:188`). Over half the handlers act on
   the host player's screen, input, or inventory, and several are destructive
   (`ammo_aggregation` releases the peer's ammo and creates new ammo in `db.actor`; the
   quick-action-wheel closure would move the host's weapon and disarm itself). The identity
   swap does not help: an animation, a HUD message and an input lock have no avatar target.
   No handler can be told apart by its registration, so a replay cannot be filtered.
2. **The seam is xrRazom's own callback, and each bookkeeping handler gets a small adapter.**
   That is the "inevitable by-product" per CLAUDE.md, built on one mechanism. The adapters
   are 5–15 lines each because the mods' own bookkeeping is already id-keyed (drx_da and
   `item_parts` even route NPC takes through the same functions).

`actor_on_item_drop` has the mirror-image gap (a peer's drop never marks litter on the host)
and is out of scope here; the same shape applies when it is needed.

## 4. Design

### 4.1 Seam contract

`xrr_on_peer_item_take(avatar_id, item_id)` keeps its name and id-based signature (the
existing consumer and the "taker's class lies" note at `xrr_net_server.script:695` stand).
What changes is the contract:

- **When:** on the host, after every refusal check in `xrr_handle_player_item_pickup` has
  passed and *before* `xrr_transfer_item`. The item is live, free-standing and
  host-authoritative at that moment; `level.object_by_id(item_id)` returns it.
- **Who:** `avatar_id` is the taker's avatar host id; `XrrIsPlayerId` / `XrrPlayers()`
  resolve it. The host's own pickups never reach the seam (they fire `actor_on_item_take`).
- **May:** read and write per-save tables; mutate the item in place (`set_condition`,
  `set_remaining_uses`, `ammo_set_count`, upgrades); spawn *other* things in the world.
- **Must not:** release, reparent or destroy the item, or defer its mutation (an
  `ItemProcessor` entry lands after the transfer, on an item the peer already owns). A
  handler that destroys the item makes the transfer refuse, which the pickup handler already
  logs loudly.

Handlers are host-only in effect (nothing emits the callback on a peer), so adapters register
unconditionally, as `xrr_patch_release_item_manager` does.

### 4.2 Host pickup handler — carry what the handlers changed

`xrr_rpc_player_sync.cpp:660-675` becomes, in order:

1. `before = XrrItemSnapshot::from_item(itm, /*with_se_data=*/false)` on the live item.
2. `xrr_host_on_peer_item_take(avatar_h, item_id)` (the existing Lua call, moved up).
3. `after = XrrItemSnapshot::from_item(itm, false)`; `mask = xrr_inv_fields_diff(before, after)`.
4. If `mask != 0`: `xrr_broadcast_item_state(item_id, mask)`. The writer reads the live
   object when there is one (`xrr_item_snapshot_of_se`, `xrr_world_items.cpp:638-643`), so
   the Lua write is what goes out.
5. `xrr_transfer_item(item_id, avatar_h, nullptr, mask ? &after : nullptr)`. The refresh
   argument writes the CSE from the same snapshot (`xrr_apply_item_refresh`,
   `xrr_possession.cpp:118`), so a host save and the PeerDb row written at `:206-214` carry
   the baked values too.

Ordering does the rest: `ITEM_STATE` and `ITEM_MOVE` leave on the same reliable channel, so
the taker applies the state to its still-free-standing copy (`xrr_apply_item_state` refuses
only *own-actor-parented* items), then takes it, then its own `actor_on_item_take` and its
`ITEM_INTENT ADD` see the final values. Every other peer gets the same pair.

`xrr_inv_fields_diff` is the one new helper: compare the wire fields of two snapshots
(`condition`, `ammo_count`, `ammo_elapsed`, `ammo_type`, `remaining_uses`, `addon_state`,
`gl_grenades`, `upgrades`) and return the `INV_F_*` mask of the ones that differ. Slot and
place are not in a snapshot; `se_data` is not captured here (a peer take never touches it
from Lua, and the holder-only rule at `xrr_item_snapshot.h:46-49` applies). ~20 lines next
to `xrr_write_inv_fields`.

If the transfer refuses after the seam ran, the item stays on the ground with its baked
state and the bookkeeping already done. For world loot that is a released spot and a 67 %
part lying where it was: harmless, and the refusal is already logged. No rollback.

### 4.3 Exemplar adapter — `xrr_patch_game_setup.script`

Base Anomaly's `game_setup` has the same shape as ZCP's (only the roll differs), so this is a
vanilla-script patch that also covers GAMMA. It is the host half; the peer half already
exists (`xrr_patch_client.script:604` stubs `try_spawn_world_item` on peers).

```lua
local function on_peer_item_take(avatar_id, item_id)
    local gs   = game_setup
    local name = gs.world_itm_on and gs.world_itm_on[item_id]
    if not name then return end
    local obj = level.object_by_id(item_id)
    if not obj then return end                -- transfer will refuse; leave the spot alone
    local section = obj:section()

    gs.try_spawn_world_item()                 -- reseed, exactly as the host's own take does
    gs.world_itm_on[item_id] = nil
    gs.world_itm_off[name]   = true

    local num = gs.world_itm_num[name]
    if num then
        -- Synchronous, on the live free-standing item: alife_process_item would park it
        -- in ItemProcessor and apply it a tick later, after the peer owns the item.
        if IsItem("ammo", section) then            obj:ammo_set_count(num)
        elseif gs.limited_uses[section] then        obj:set_remaining_uses(num)
        elseif utils_item.is_degradable(nil, section) then obj:set_condition(num)
        end
        gs.world_itm_num[name] = nil
    end
    local info = gs.world_itm_info[name]
    if info then gs.remove_marker(item_id, info.typ) end
    -- Deliberately not replayed: itms_manager.send_itm_msg (taker's HUD) and
    -- item_weapon.ammo_aggregation (taker's inventory; the peer's own take runs both).
end

function on_game_start()
    if not game_setup then return end
    RegisterScriptCallback("xrr_on_peer_item_take", on_peer_item_take)
end
```

`world_itm_on/off/num/info` and `limited_uses` are file locals. Reach them with an
unlocalizer, the engine's config-only promotion of a script `local` to a module field
(`src/xrServerEntities/script_storage.cpp:820-876`; sections merge additively, so this does
not collide with Interaction Dot Marks' `dotmarks_unlocalizers.ltx`, which already promotes
`world_itm_on` and `world_itm_num`):

```ini
; xrRazom/gamedata/configs/unlocalizers/unlocalizer_xrr_game_setup.ltx
[game_setup]
world_itm_on
world_itm_off
world_itm_num
world_itm_info
limited_uses
```

Ammo and multi-use items ride the same seam: `ammo_set_count` and `set_remaining_uses` land
in the pre-transfer snapshot diff as `INV_F_COUNT` / `INV_F_REMAINING_USES`, so the three
branches need no per-field bridge work.

### 4.4 Eager bake at spawn (added 2026-09-08)

The deferral in `game_setup` is an engine-API limit, not intent: Lua has no setter for an
offline server entity's condition or ammo count (only `set_ammo_elapsed` on weapon CSEs is
exported), and ItemProcessor drops an entry whose object is offline. Scattered loot spawns
mostly outside the online bubble, so the mod waits for the one moment the item is surely
online. Both fields do exist on the CSE and are read at `net_Spawn`
(`src/xrGame/inventory_item.cpp:368`, `src/xrGame/WeaponAmmo.cpp:148`), so the host can
make the entity the one truth from the start:

- `XrrAlife():SetItemCondition(id, cond)` / `SetAmmoCount(id, count)` (`xrr_net_script.cpp`,
  `host_bake_item`): snapshot the CSE, change the field, `xrr_apply_item_refresh` onto both
  representations; a live item also states `ITEM_STATE`, a still-queued creation carries the
  value in its spawn (the queue holds ids, snapshots at drain). Refused on a peer with an
  active session.
- `xrr_patch_game_setup` host arm, installed when `XrrWillHost()` and not a client: wrap
  `try_spawn_world_item` to bake every pending entry after each spawn, and sweep once on
  `actor_on_first_update` for entries an older save restored through `load_state`. Baked
  entries leave `world_itm_num`, so the mod's own take hits its "normal" branch and Dot
  Marks falls back to the entity's condition. Solo play is left untouched.
- **The authority chain for a degradable item's condition on the host** (found over three
  GAMMA runs on 2026-09-08 — the first eager bake logged success and every item still read
  1.0). Lowest to highest: the CSE field `m_fCondition`, read at `net_Spawn`
  (`inventory_item.cpp:368`); the client blob `CSE_Abstract::client_data` (filled from
  `M_SAVE_PACKET`), which `CInventoryItem::load` re-applies right after
  (`inventory_item.cpp:790`); and the **vanilla binder tables**: base `bind_item.script`
  keeps `item_condition[id]` / `item_uses[id]` in actor m_data, refreshes them every tick
  from the live object, and on the binder's *first update after every spawn* writes the
  saved value back with `set_condition` / `set_remaining_uses` (`bind_item.script:152-173`
  in the base archive). `item_device.script` does the same for devices through
  `dev_condition`. A stack dump from inside the condition bridge named them. So a bake
  writes all three: `SetItemCondition` / `SetAmmoCount` cover the entity half; the Lua
  writes `bind_item.item_condition` / `item_uses` and `item_device.dev_condition`, reached
  through the same unlocalizer file. Uses have no CSE field, but the table is their
  persistence, so they bake eagerly too. Ammo count has no table and no blob field.
- **That binder restore is also a peer-visible write nobody voiced.** It fires on every
  degradable ground item that comes online, two seconds after peers received the spawn from
  the CSE, and `xrr_on_item_condition_set` / `xrr_on_remaining_uses_changed` were gated to
  host-actor-owned items. `xrr_own_item_to_voice` now also admits a live free-standing item
  on the host (`xrr_host_free_standing_item`), so the restore — and any other host script
  write on a ground item — goes out as `ITEM_STATE`. That closes the "related but out of
  scope" hole from the issue; it turned out to be in scope.

### 4.5 Rejected alternatives

- **Replay `actor_on_item_take` on the host** (issue's first suggestion) — §3.
- **Widen `xrr_own_item_to_voice` to free-standing items on the host.** It would carry
  condition and uses through the existing seams, but not ammo count (no bridge), and it
  changes what every host-side script write to a ground item does session-wide. The pickup
  path should state its own facts; the free-standing voice hole stays a separate follow-up.
- **Apply the roll at spawn only** (without the seam). Fixes the value but not the loot-spot
  release, which still needs the seam. Adopted *on top of* the seam in §4.4.
- **Ship `world_itm_*` to peers** so the peer's own handler does the work. Per-mod wire for
  one mod's tables; the class is host bookkeeping, and the host is where it should run.
- **Keep polling `parent_id` per mod** (rf_packages, Baba Yaga). Works, but every mod pays
  a 2 s timer and its own copy of the peer-detection code.

## 5. Follow-ups, deliberately outside this change

Each is one adapter on the seam or one more emitter of it, not a new mechanism:

- ~~Emit from the container/corpse take path~~ — done 2026-09-09 after the RF-target test:
  the peer took the fate quest's broken PDA out of a corpse, which the retired `parent_id`
  sweep had covered and the ground-only seam did not, so the receiver kept pinging on both
  machines. `xrr_peer_take_item` (`xrr_possession.cpp`) is now the one take-for-a-peer
  routine — seam, snapshot diff → `ITEM_STATE`, transfer with refresh — called from the
  ground pickup handler and from `xrr_apply_container_take`. Trade is still not a take
  here; add it if a consumer needs it.
- ~~Move `xrr_patch_rf_packages` and `xrr_patch_radio` onto the seam~~ — done 2026-09-08,
  untested: both 2 s `parent_id` sweeps are gone; the radio patch keeps its diff tick only to
  broadcast removals and drop gone entities, and takes the host's own pickup on
  `actor_on_item_take`. The NTA Baba Yaga check stays: it is a read inside a task functor
  that already runs periodically, not a timer, and the seam would add persisted state
  without removing its far-from-spot fallback.
- ~~Adapters for the anomaly-zone artefact ways and Dynamic Anomalies' two tables~~ — done
  2026-09-08, untested, in `xrr_patch_anomalies` and `xrr_patch_drx_da`. Both were
  destructive: the vanilla zone's `turn_off` and DAO's `clean_artefacts_on_level` release
  every id still in their tables, i.e. an artefact a peer pocketed. Verification: a peer
  takes an artefact from a zone / a DAO anomaly; the host logs the AnomalySync take line;
  the artefact survives the next emission and the next DAO cleanup in the peer's inventory.
- **Re-checked and needing no adapter**: `item_parts` / `parts_match_item` (the peer's write
  rides the holder-owned se blob), `meat_spoiling` (`expiration_table` is a declared
  per-item m_data rider), `item_milpda` (the taker's own knowledge).
- **`itms_manager`'s story case** (`main_story_1_quest_case`, "Investigate the Agroprom
  underground"): the info portion syncs from the peer, but squad creation is stubbed on
  peers, so the bloodsucker ambush never spawns when a peer takes it. One item; a seam
  adapter on the host would spawn it.
- **`actor_on_item_drop` for peers** (`release_item_manager` never marks a peer's litter).
- **Peer's pre-pickup tooltip** read 100 % before §4.4 (Dot Marks reads a host-only table);
  with the eager bake the entity carries the value and the fallback read is right.
- **Free-standing voice hole** and the **`defer_online` loose end** from the issue: unchanged.

## 6. Verification gates (host + one peer, GAMMA, Escape)

1. Peer picks up a scattered world part. Host log: `[xrRazom][possess] transfer …
   (refreshed)` preceded by the seam line; peer log: `ItemState … mask=0x001 … applied`
   *before* the `ItemMove` for that id. Peer's inventory shows the rolled condition, and
   the host's tooltip on the item (had it been checked before) agrees.
2. Host's `game_setup` debug print shows the spot released and a replacement spawned
   (`world_itm_on` count unchanged after the pickup, or the ZCP debug line).
3. The same item handed back to the host keeps its condition (no second roll; the
   `world_itm_on` entry is gone).
4. Peer picks up world ammo and a multi-use consumable: count / uses match on both machines.
5. Host's own pickup unchanged (no seam line, roll applied as before).
6. `xrr_patch_release_item_manager` still un-marks (its log line) — the consumer moved
   earlier in the sequence and must not care.
7. Vanilla (non-GAMMA) host + peer pickup: no error from the adapter, base `game_setup`
   roll applied to the peer's item.

## 7. Files

| file | change |
| --- | --- |
| `src/xrGame/xrRazom/net/xrr_rpc_player_sync.cpp` | seam before transfer; snapshot diff → `ITEM_STATE`; refresh into the transfer |
| `src/xrGame/xrRazom/sync/xrr_possession.h/.cpp` | `xrr_inv_fields_diff`, beside the InvFieldMask codec |
| `xrRazom/gamedata/scripts/xrr_net_server.script:695` | contract comment: fires before the transfer, what handlers may do |
| `xrRazom/gamedata/scripts/xrr_patch_game_setup.script` | new adapter |
| `xrRazom/gamedata/configs/unlocalizers/unlocalizer_xrr_game_setup.ltx` | new |
| `docs/gamma/HOOK_SURFACE.md` | Tier 5: list `xrr_on_peer_item_take` and its contract |

No protocol bump: the message set and every payload are unchanged.
