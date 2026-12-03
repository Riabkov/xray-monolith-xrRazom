# World sync: creatures

How NPCs, monsters and corpses reach a peer, and what a peer does with them. It also covers squads,
and the creatures that do not ride rows: avatars, crows and psy-dog phantoms. Read
[world_sync_overview.md](world_sync_overview.md) first. Paths are relative to `src/xrGame/xrRazom/`
unless stated otherwise; a bare engine file is in `src/xrGame/`.

**In short:** the peer follows the host's a-life edges, as a vanilla MP client follows the server.
When the host brings a creature online, it sends the creature's rows: the creature, then its
inventory. The peer creates the record, or refreshes the one it kept from an earlier online, and
switches it online through the engine's own `switch_online`. When the host takes it offline, the peer
does the same and keeps the record, frozen. Only a release deletes it. On the peer, a creature is
called a **mirror**: it is drawn and animated from the host's stream, and its own AI does not run.

## The edges

| Host event | What the peer does |
|---|---|
| **Online** (a-life `add_online`) | No record yet: create one from the rows, root first, then the inventory, parent first. A record kept from before: refresh it in place from the rows. Then queue the online |
| **Offline** (`remove_online`) | `ENTITY_OFFLINE` (`xrr_offline_mirror`, `net/xrr_rpc_alife.cpp`): the holder's bolts are released; a held corpse stops there (a dead creature never offlines by distance, and forcing it would let `redundant()` release a body the host keeps). Otherwise the pending setup and the queued online for the id are dropped (an avatar's is kept: the host keeps the avatar entity), then the engine's own `switch_offline`. The record and every id stay, pinned and frozen |
| **Death** | `NPC_DIED`: the mirror's per-id state goes (`on_mirror_died`), then it dies locally inside `XrrHostDeathScope`. See [Before the online](#before-the-online) for a death that beats the online |
| **Release** | `ENTITY_RELEASED` (`xrr_teardown_mirror`): the only delete, and the invalidation edge for everything keyed on the id |
| **`CLIENT_READY`** | `ALIFE_ONLINE_BULK`: the same entry for every creature the host has online |

Ids are freed only by a release: `remove_online` keeps the root's id and every child's reserved. So an
offline/online flicker never re-creates anything at an id that is still in use. The non-creature cut
carries no creatures at all.

**The release is the invalidation edge.** `xrr_teardown_mirror` forgets the id's npc info, squad links and
bolts, drops its queued online (`queued_spawn_released(id, true)`, avatars included), then
`MirrorRegistry::teardown_registered` (`mirror/xrr_mirror_registry.cpp`): an avatar's registration
(`release_player_dummy`) or the mirror's per-id state, the pending setup, and `xrr_release_entity`. It rides the ordered reliable stream ahead of any
re-mint of the id, so nothing queued or deferred under the old creature can reach the next one at that id.
`ENTITY_RELEASED`, `ENTITY_OFFLINE` and `NPC_DIED` carry the id as a `u32`, and the handlers refuse
anything above `0xFFFF`.

**Why not ship every creature in the cut, as the objects are shipped?** The host's offline a-life keeps
changing creatures. Offline combat changes rank and kills; squads move their members; smart terrains
reassign them; scripts kill them offline or add items to them. A peer holding hundreds of frozen
offline copies would hold stale ones, and would need a reconcile layer to fix them. Holding a creature
only while the host has it online, and refreshing it from fresh rows at every online, needs no
reconcile.

## Host

**The online hook.** `xrr_on_alife_npc_online` (`sync/xrr_alife_send.cpp`) is called from
`CALifeSwitchManager::add_online` (`alife_switch_manager.cpp`), right after `object->add_online`. At
that point the whole subtree is online, because children come online in the same call. It runs:
- only on the host, in a session, for a creature that rides rows, and only when at least one peer is
  ready;
- on the a-life thread under mtALife, as the offline hook does. That thread never overlaps
  `FrameMove`, where dispatch and every xrRazom tick run. Squad `register_member` also onlines
  members from the main thread. Either way the edges reach the wire in a-life order.

**Which creatures ride rows** (`xrr_creature_rides_rows`, `sync/xrr_online_bulk.cpp`): parentless
creatures, except the actor, crows, `CSE_ALifeCreaturePhantom`, and a monster with a spec object (a
psy-dog phantom, whose row would bind it to the dog's mirror). Crows, psy-dog phantoms and the avatars
use the record kind below. A-life `CSE_ALifeCreaturePhantom`s get no mirror at all.
`xrr_creature_rides_rows` is `xrr_creature_is_mirrored` (the class the peer treats as the host's, see
[MirrorRegistry](#mirrorregistry)) minus crows and spec-object monsters: one classifier serves both machines.

**The entry** (`xrr_write_creature_online_entry`):

```
u8 kind = XRR_ONLINE_ROWS (1)
u16 n_rows, then n_rows × RowEntry   — root first, then its inventory parent-first
Tail                                 — the live state a row does not carry
RowEntry: u16 id, u16 len + Spawn_Write(TRUE), u16 len + UPDATE_Write, se blob field,
          u8 flags [+ scope section under XRR_ROW_SCOPE]   — xrr_host_row_read
```

- **The root row** has its `client_data` stripped (stalker logic is not in it under marshal anyway)
  and no se blob.
- **The children** follow the save walk's rule: skip `!can_save()` and actor-class children. At the
  join bulk the children are live, so each gets the objects' refresh. At the edge they are not: no
  client object exists yet, and the last offline cleared their `client_data`.
- **A foreign game vertex is fixed in the row.** A squad member can come online still holding a game
  vertex of another level: `synchronize_location` keeps the old vertex while the position stays inside
  its level node. The row then carries the vertex that the cross table gives for that node. The host
  entity's own vertex is swapped back after the write.
- **The tail** is `PendingMirrorSpawn::write_tail`: yaw, active weapon slot and section, body and
  mental state, movement type, flags, invulnerability, npc flags, and the front script animation. At
  the edge the yaw comes from the server entity as `-o_torso.yaw`. Export writes the yaw and spawn
  negates it, so a row taken as-is would spawn the creature facing the mirrored direction. At the join
  bulk the tail is read from the live object.
- **Size:** an entry over 480 KB is logged and not sent. The bulk flushes before an entry would push a
  message past that. There is no compression. A GAMMA stalker is 5–30 KB with its inventory.

The edge goes to every ready peer. The hook also drops the creature's subtree from the creation-row
queue, so its loadout is never sent twice.

**The join bulk.** `xrr_proxy_emit_join_sync_to` (`player/xrr_peer_proxy.cpp`) runs from
`handle_client_ready` in C++, before the joining peer's avatar spawns. It writes every row creature
the host has online, refreshing the children, then every online squad ([Squads](#squads)), plus the
record-kind entries: avatars of other peers, crows, and the host actor.

**Offline.** `xrr_on_alife_npc_offline` tests the creature class on the CSE, not on a client object,
so a creature whose client spawn is still held by antifreeze is covered too. `ENTITY_OFFLINE` goes to
every peer, ready or not: a rejoining peer may already hold the creature.

**Items added later.** An item created into a creature goes out as a creation row while that creature
is online in a-life. While the creature is offline, the item waits for the creature's next online
edge, which carries it in the rows. See the objects guide.

## Peer

### At dispatch, in stream order

`MirrorRegistry::apply_creature_rows` (`mirror/xrr_mirror_spawn.cpp`) runs when the message is
dispatched, not later. Item facts behind the entry on the stream then find the record.

1. Parse every row and the tail.
2. Drop a row whose game vertex is on another level.
3. **A record is already held** (mirror or corpse at that id):
   - **Same creature** means the same section, and the same story id (or the record has none
     because of a clash), and not a corpse record receiving an alive row. A name is not part of it,
     because mods rename NPCs.
   - Same creature, record offline: **refresh in place** (`refresh_from_rows`). Read the root row onto
     the record (`xrr_host_row_read_in_place` keeps the story id and the graph vertex, since registries
     index them). Re-pin it. Reconcile the inventory by id: a child the rows still list is read in
     place, a new one is registered as in step 4 (`register_child_rows`), one the rows no longer list
     is released. A dead row runs
     `on_mirror_died`, which drops the mirror's per-id state.
   - Same creature, record online: nothing to refresh.
   - Another creature: tear the old record down, then create.
4. **Create** (`register_row`): claim the root's id (`xrr_host_row_claim_id`), **adopt** it, register it,
   then register each child under a parent already kept and queue its row's client flags
   (`MirrorRegistry::register_child_rows`, `xrr_queue_row_flags`). A child
   whose claim waits is not dropped †: it and the rows under it are parked as one creation-row entry
   (`xrr::creationrows::peer_handle`, each row keeping its flags byte), logged `parked as a creation row`. That entry
   lands into the creature whether it is offline or online by then, and the creation-row park's held
   `ITEM_STATE`, release handling and ends apply to it ([creation rows](world_sync_objects.md#peer)). A
   parked child does not count in `MirrorRegistry::has_pending_spawns`, so it holds no load screen.
   Adopting (`adopt_row`) sets the pins **before**
   `register_object`, so `on_register`'s mod hooks already see a host-owned id:
   - `flCanSave = FALSE`: the peer's saves never hold a host creature, or its inventory;
   - `can_switch_online(false)`: the peer's a-life never onlines it by itself;
   - `m_smart_terrain_id = 0xffff`.
5. Queue the online with the tail (`enqueue_spawn`). `enqueue_spawn` first erases every queued entry with
   the same id, avatar or not: two entries for one id would tear each other down every drain frame, and the
   join load screen would never release.

Registration is never held back by the online budget below: it creates no client object, and it is what
keeps stream order.

A root that cannot be claimed falls back to the **hand-built record** (`create_mirror_cse`): a bare
section spawn with the visual, name, community and pose from the row. That mirror arrives with no
inventory, which its next online fills from the rows. No test session has hit this path.

**Records register at dispatch too.** For a kind-0 record (crow, psy-dog phantom) and for that fallback,
`enqueue_spawn` calls `register_mirror`: `claim_host_id` → `create_mirror_cse` (`spawn_item` at the host's
id, registration only, no online) → script animation → `can_switch_online(false)` →
`squadrows::peer_member_registered`. Avatars register in the drain.

**`MirrorRegistry::claim_host_id`** runs before the shared claim (`xrr_claim_host_id`, see
[the claim](world_sync_objects.md#the-claim)). An id this peer already holds for a host creature or an avatar
is either this entity (`holds_entity`: same section, and for an avatar also the same owner netid, because
every avatar is `xrr_avatar`) or a release this peer missed: the host releases an id before re-minting it.
The missed one is torn down (`teardown_registered`, `mirror stale teardown`). Then:
- **Retry** (an occupant's release is still in flight, or no server): tried again each drain frame for
  5 s (`MIRROR_CLAIM_RETRY_MS`, timed past the precache gate, because precache alone can hold the drain
  longer), then `mirror claim gave up … entry dropped`. The clock stays because this queue holds the
  join load screen (`MirrorRegistry::has_pending_spawns`), which has no timeout of its own.
- **Refused** (the peer's own actor or item, a host creature, an avatar at the id, or an id reserved
  with no entity and no lease, which nothing would free †): the entry is dropped, `mirror claim refused`. Nothing falls back to a fresh id: a creature exists on the peer at the host's id
  or not at all.

`teardown_registered` never touches the queue of pending onlines, so it is safe inside the drain; only the
RPC handlers drop queued entries.

### Before the online

A death, release or offline that arrives while an online is still queued acts on the queue directly
(`queued_spawn_*`, `mirror/xrr_mirror_spawn.cpp`). Spawn and death or release ride one ordered reliable
stream, so anything that could be affected is already queued, and acting on the queue leaves no note to
mis-flag a later entity at the same id.
- **Release:** `queued_spawn_released` erases every entry for the id, avatars included
  (`[xrRazom][rel] DROP queued mirror spawn … (release beat the drain)`).
- **Offline:** the same, but keeps an avatar's entry, and a held corpse's.
- **Death, no record yet** (the claim returned Retry): `queued_spawn_died` turns the queued entry into a
  corpse (`[rel] … forced to corpse (NPC_DIED beat the drain)`).
- **Death of a held record with no client object:** `NPC_DIED` marks the pending setup dead and sets the
  record's health to 0; for an offline record on this level it also teleports the record to where the
  creature fell, and `queued_spawn_moved` rewrites the queued pose so the online does not put it back.
  The online then goes through `reonline_mirror` as a corpse, with no setup.

### The online drain

`drain_pending_mirror_spawns` runs every tick, outside precache frames, because an object onlined
during precache is never drawn.

- **The destroy window.** After an offline, the old client object stays in the object list until a
  later destroy pass, a frame or two. A spawn at the same id inside that window is refused by
  `CGameObject::net_Spawn`, which leaves the creature online on the server with no client object. So
  before every online, the drain requires `xrr_client_slots_clear(id)`: no client object, live or queued
  for destruction, holds the root or any child id, and antifreeze holds no postponed spawn for it. After
  5 s it logs and onlines anyway, because a `GE_DESTROY` sent to a parented object is ignored and its id
  stays taken for good.
- **Budget:** 4 onlines per tick (`MIRROR_ONLINES_PER_DRAIN`). `add_online` brings a whole inventory, and
  a join next to many bodies would otherwise online all of them in one pass. A `reonline_mirror` on a
  record already online does not spend it.
- **`reonline_mirror`:** refuse a vertex on another level. Teleport the record to the row's pose
  (`teleport_object`, because the graph registry buckets by vertex). Write the tail yaw.
  `switch_online`. Then pin `can_switch_offline(false)`: only the host's edge takes a mirror offline.
  Corpses go through the same path, with the check and the budget.
- **Setup:** after the online, the stance, weapon and flags from the tail are applied once the client
  object exists (`drain_pending_mirror_setups`). A corpse gets no setup: its loadout came with the rows.

While the drain or the setup queue is non-empty, the join and transition load screen is held
(`has_pending_spawns`).

### What keeps a mirror passive

**Engine gates, all keyed on `xrr_is_peer_session()`:**
- `CALifeMonsterBrain::update` returns (`xrServerEntities/alife_monster_brain.cpp`), so an offline
  record stays where the host left it, instead of drifting under the peer's own offline a-life.
- `CSE_ALifeMonsterAbstract::redundant` returns false, so the peer's a-life never releases a host
  creature. `ENTITY_RELEASED` does.
- `CSE_ALifeHumanAbstract::spawn_supplies` returns: a mirror's loadout is the host's rows, never the
  profile's.
- `try_switch_online` blocks the peer's own non-mirror creatures and squads (`xrr_peer_blocks_online`),
  and waits out the destroy window for everything else (`xrr_peer_online_waits`).

The live mirror's AI cut (`shedule_Update`, the binder gate) and the other engine sites are in
[mirror-npcs.md](../engine/mirror-npcs.md#mirror-npcs).

**Script gates on the pins and kills, peer-only** (`xrr_peer_switch_write_refused`,
`xrr_peer_kill_entity_refused`, `xrr_peer_script_kill_refused`, `sync/xrr_entity_release.cpp`), built,
not run in-game †:
- A script's `alife():set_switch_online` / `set_switch_offline` (thunks in `alife_simulator_script.cpp`) and
  `se:can_switch_online(bool)` / `can_switch_offline(bool)` (thunks in
  `xrServerEntities/xrServer_Objects_ALife_script.cpp`) are refused on a host creature, a host squad or an
  avatar, the records whose flags xrRazom pins (`host_pins`). A box, fixture or item passes: its online
  state on a peer is the peer's own (vanilla `bind_container` and Hideout Furniture write it). Only a
  method call reaches the se setter, and only on a class with no Lua override of that name. A Lua se
  class that overrides the getter of the same name (`se_stalker` both, `se_monster` both,
  `sim_squad_scripted` both, `se_invbox` the online one) hides the setter from a method call:
  luabind finds the Lua function first (`class_rep::lua_class_gettable`), which ignores the value.
  The class-table form, `cse_alife_object.can_switch_offline(se, value)`, raises "pure virtual
  function called" on every class: it dispatches with `force_static_call`, and the setter, a plain
  `.def`, has no static default (`class_rep::function_dispatcher`). So on the pinned records the
  setter gate serves the avatar (`CSE_ALifeCreatureActor`, no Lua class), crows (`AI_CROW`), traders
  (`se_trader` overrides neither name) and any other creature with no override; on stalkers,
  monsters and squads only `alife():set_switch_*` writes the flags. No script in the repo or base
  Anomaly calls the setter.
- `alife():kill_entity`, all three overloads, is refused on a host creature. Nothing in the repo, base
  Anomaly or the local GAMMA mods calls it.
- A script kill is refused, nothing forwarded: `game_object:kill` (`CScriptGameObject::Kill`) on a
  host creature or another player's avatar, and `se:kill` (the `cse_alife_monster_abstract` thunk in
  `xrServer_Objects_ALife_Monsters_script4.cpp`) on a host creature record. Both test the record, not
  the class, so a peer's own task shadow and its own actor still die by script. A peer player's debug
  kill (`ui_debug_launcher`) of a host creature is refused with its line too. The host's deaths
  reach the peer through `Die()` and never meet either. Shape and callers:
  [script authority gates §3](../designs/architecture/xrr_script_authority_gates.md#3-a-peers-script-kill-of-a-host-creature-or-avatar).
- xrRazom's own pins call the C++ members and never meet a thunk. Each refusal logs
  `![xrRazom][authority] <kind> blocked on peer: id=… sec=…`, three per frame and the rest counted
  (`... N further blocks that frame`).

**Lua, peer-only** (`xrr_patch_client.script`):
- `se_smart_terrain:register_npc` and `try_respawn` are no-ops: a host NPC must not take a job on the
  peer's copy of the smart terrain, and the peer spawns no squads.
- `se_smart_terrain:update` is replaced (`apply`): it keeps only `dist_to_actor` and
  `smart_terrain.nearest_to_actor_smart`, which condlists and mods read, and vanilla's
  `actor_on_interaction("smarts")` within 50 m, which records the visit (`game_statistics`) that
  visit-only fast travel's spots key on. It sets `self.disabled = true` every tick, and skips
  `cse_alife_smart_zone.update`, the debug map spot (`show`), `update_jobs`, `check_smart_faction`, the
  12000 s campfire sweep (`bind_campfire.turn_off_campfires_by_smart_name`) and the
  `smart_terrain_on_update` callback.
- `xr_motivator` and `bind_monster` `net_spawn` clear the mirror's vertex bookmarks
  (`db.offline_objects[id]`, `db.spawned_vertex_by_id[id]`). Otherwise `net_spawn` would snap the
  mirror to where it last went offline on the peer, over the position the host onlined it at.
- `xr_logic.try_switch_to_another_section` returns false while `XrrIsConnected()` for stalkers and
  monsters (`db.storage[id].stype`); traders (`stype_trader`) keep theirs. A mirror's section is the one it
  spawned into, because its binder never ticks while alive. Without the refusal, a corpse's dead tick, a
  `mob_death` switch or `=update_obj_logic` would replay the host's switches and their effects against
  the peer's actor.

**A mirror sets up its real `[logic]`.** Its smart terrain is cleared, so `net_spawn` reaches
`xr_logic.initialize_obj`. That reads the section's `custom_data` (the Bar arena, Warlab and Yantar
tunnel creatures, among others) or the row's `ini_string` (all.spawn story NPCs). A sim stalker's
`default_custom_data.ltx` activates nothing.

The logic is configured but never evaluated:
- trade setup and the generic schemes (meet, wounded, invulnerability) run;
- section switches do not.

`[death]` effects still run on the peer as well as on the host. They have no conditions in vanilla,
item spawns are muted on the peer, and an info portion the actor already has fires nothing
(`CInventoryOwner::OnReceiveInfo`), so nothing duplicates.

Story ids ride the row too. A story id that the peer already holds (a task shadow) is cleared from
the row rather than dropping it.

### Live state

The rows bring a mirror into existence. Everything that changes while it is online rides the live
layer, described in [npc_mirror_sync.md](npc_mirror_sync.md):
- `ALIFE_NPC_STATE_BULK`, an unreliable per-tick delta of pose, movement, aim and flags (`AiStateMask`);
- the weapon, torch, lean and script-animation messages;
- `NPC_DIED`;
- item facts for its inventory, and for what the rows cannot carry: unregistered or unsaved children,
  such as the NPC bolt `spawn_supplies` mints at every online. Their creation fact reaches a joiner
  after its bulk (`xrr_send_unrowed_children_to`). A bolt fact waits for its mirror to come online,
  and its copy is released at the host's `ENTITY_OFFLINE` or `ENTITY_RELEASED` of the holder, a
  corpse's included, because the host's bolt frees its id there.

**Two unreliable channels carry creature ids:** `ALIFE_NPC_STATE_BULK` (`ai/xrr_ai_broadcast.cpp`) and
`CORPSE_POSE` (`sync/xrr_corpse_sync.cpp`). Every discrete creature edge (death, weapon, shots, abilities,
release, offline) is reliable. `xrr_apply_npc_state_bulk` (`mirror/xrr_mirror_apply.cpp`) drops a whole
reordered or duplicate bulk by its `server_tick` (a backward jump of 10000 or more is a host level change and
is accepted), and skips an entry whose object is being destroyed or is not `xrr_is_npc_mirror`. There is no
generation key: see [Decisions](#decisions-that-stand).

**A wire bone is range-checked.** `CORPSE_DRAG` (`xrr_handle_corpse_drag`), `PEER_NPC_HIT` (the
shot-corpse branch of `xrr_handle_peer_npc_hit`) and `PHYS_IMPULSE` (`apply_phys_impulse`,
`sync/xrr_physics_sync.cpp`, host and peer) each carry a bone the engine indexes the kinematics' bone
instances with, unchecked in a release build. All three go through `xrr_bone_in_range`
(`player/xrr_player_manager.cpp`): a bone past the model's bone count refuses the application, logged
once per connection and message type †. A capture then takes
the bone only if it carries a physics callback ([upstream-divergence](../engine/upstream-divergence.md), X37).

**The mirror's weapon** is the host's real item, which arrived in the rows. `reconcile_active_weapon`
switches to it the way vanilla's `CObjectActionShow` does: the slot's occupant goes to the ruck, the
item goes into the slot, and the slot activates. The tail's weapon section names *which* item, because
the root row strips `client_data`, which is where the active item lives. An NPC is never minted a
weapon. An addon state is written only when a caller states one (`XRR_ADDONS_UNSTATED` is the
default): the item keeps the scope, silencer and launcher flags it came with.

## MirrorRegistry

`MirrorRegistry` (`mirror/xrr_mirror_registry.*`) holds the spawn and setup queues and the per-mirror
state (weapon binding, torch, script anim, goodwill, input edges). `remove` erases all of it, and
releases the children, when the mirror goes: keyed on the id, a leftover entry would apply to the next
creature at that id. **It keeps no list of mirrors**, and avatars are not in it. On a peer every creature is
the host's except the peer's own actor, task shadows and psy-field phantoms (`CPhantom`, not a
`CCustomMonster`), so "is this a mirror?" is answered by a flag and the class.

| Predicate (`mirror/xrr_mirror_registry.cpp`, declared in `bridge/xrr_bridge_core.h`, the two `*host_creature_at` in `mirror/xrr_mirror_registry.h`) | True for |
|---|---|
| `xrr_peer_world()` | a peer's world: set by `xrr_peer_world_begin` from `xrr_on_alife_load` on a peer, cleared by `xrr_peer_world_end` from `XrrNetManager::end_objects` |
| `xrr_peer_world_live(e)` | the flag, `g_Alive()`, and `e` is not the id inside `XrrHostDeathScope` |
| `xrr_is_npc_mirror(o)` | the flag and `CCustomMonster` or `CAI_Crow`, alive or dead |
| `xrr_is_host_creature_se(se)` | the flag and `xrr_creature_is_mirrored(se)`: a parentless creature, not `CSE_ALifeCreatureActor`, not `CSE_ALifeCreaturePhantom`; minus task shadows. The avatar's CSE is `CSE_ALifeCreatureActor`, so it is excluded |
| `xrr_host_creature_at(id)` | a host creature record at the id, alive or dead |
| `xrr_live_host_creature_at(id)` | the object's `xrr_peer_world_live` when online, else the record's `g_Alive()` (the record's health can trail the object's) |
| `xrr_is_remote_authored(o)` | an avatar (class `CLSID_XRR_PEER_AVATAR`) or a live npc mirror. Object only |
| `xrr_is_remote_authored_or_corpse(o)`, `_se(se)`, `_at(id)` | an avatar or an npc mirror, dead included; `_at` asks the object when `net_Find` finds one, else the server entity |

Inside a creature-class method the flag alone says "the host's". Which engine site asks which predicate is
in [mirror-npcs.md](../engine/mirror-npcs.md#which-predicate-a-site-asks). `MirrorRegistry::resolve_obj`
is `net_Find` accepted only for `xrr_is_remote_authored_or_corpse`: every handler that *drives* a mirror
(state bulk, corpse pose, weapon, monster ability, the attacker of a relayed NPC hit, trade, grenade throw)
uses it, so a wire id this peer does not mirror never reaches an unrelated local object wearing it.
Read-only resolvers stay bare `net_Find`, and so does physics sync (`xrr_net_find`), whose targets are
not only creatures.

- **The flag outlives the session.** The session goes false at disconnect, before the level's objects are
  destroyed; an un-gated mirror in that window would run AI with no driver. An object waiting for its
  `GE_DESTROY` after a release stays gated until it is destroyed. `xrr_peer_world_begin` also clears the
  squad-row state; `xrr_peer_world_end` clears the shadow set.
- **Task shadows are the one set kept.** `xrr_create_task_shadow` (`XrrAlife():CreateShadow`, called by
  `xrr_net_client.xrr_create_shadow_npc`) arms a scoped flag around `CALifeSimulator::spawn_item`;
  `xrr_task_shadow_on_added`, called from `register_object` through `xrr_on_alife_object_added`, takes the
  first record registered in that scope, pins it (`can_switch_online(false)`, `flCanSave` off) and adds it
  to the set, before its supplies and registration callbacks. Any class can be a shadow (an item, a box, a
  zone). The flag is scoped because, left armed, it would take the next host creature for a shadow. A shadow
  is forgotten by `xrr_task_shadow_forget` from `xrr_on_alife_entity_release`, so every release path reaches
  it. The set exists because a shadow carries the same pins as an adopted host row: without it, `host_owns`
  (`sync/xrr_entity_release.cpp`) and `xrr_is_host_squad_se` would call it the host's and refuse the peer's
  own release. Shadows are the only creatures the peer mints; the ids that name creatures on the wire are
  all the host's.
- **Liveness is read, not stored:** `g_Alive()` on the object, else the record's health. A host-driven
  `Die()` runs inside `XrrHostDeathScope` (`mirror/xrr_mirror_registry.h`): `NPC_DIED` (the `CEntityAlive`
  and crow branches) and the setup drain's two dead-on-join sites. Every live check reads dead inside it,
  so `CAI_Stalker::Die` and the `CInventoryOwner` callbacks fired from `SetSlotsUseful(false)` see a corpse
  before `CEntity::Die` sets the health. `on_mirror_died` (torch light, weapons, script anims, last flags,
  monster-ability state) runs before that `Die()`.
- **`PEER_NPC_KILLED` is for real local deaths only.** `xrr_on_entity_die` and `xrr_on_crow_die`
  (`sync/xrr_alife_send.cpp`) send it for an npc mirror outside the death scope: a crow the peer shot
  (`CAI_Crow::Hit` is not relayed; `xrr_on_crow_die` also runs `on_mirror_died`), or any other local
  death; a peer's script kill of a mirror is refused before it applies (above). The
  host (`PEER_NPC_KILLED` in `net/xrr_rpc_alife.cpp`) refuses an offline, dead or invulnerable victim, and a
  wire id 0, which is the host's own actor; otherwise it kills the creature with the sender's avatar as the
  killer (the victim itself when the avatar does not resolve, so the kill is credited to nobody). `xrr_handle_peer_npc_hit` (`net/xrr_rpc_npc_hit.cpp`) refuses id 0 too, and the peer's
  `NPC_DIED` refuses a killer id 0.
- **A corpse is still the host's.** Gates about ownership or authorship cover it: a corpse never
  throws, deals shot or frag damage, takes a local npcx_ info or invulnerable write, or runs a creature's
  local AI path. Only what needs a live body asks liveness: the binder tick, the Lua item callbacks,
  condition and animation updates, and the companion roster.
- **Avatars** are recognised by class (`CLSID_XRR_PEER_AVATAR`), not by `XrrPlayerDummyRegistry`:
  `end_session` clears the registry while avatar objects live on, and the class needs no `g_actor` and
  holds between `release_player_dummy` and the `GE_DESTROY`. The engine sites an avatar reaches ask a
  remote-authored form, so an avatar's throw, shot or condition loss never acts twice.

The class rule is a contract: a mod that spawns a creature of a mirrored class on the peer (a
`level.spawn_item` of a monster section) gets a gated, frozen creature.

## Records, not rows

`XRR_ONLINE_RECORD` (kind 0) carries the hand-built `PendingMirrorSpawn`: section, pose, vertices,
alive, weapon, visual, name, community, stance, flags, and `owner_netid` for an avatar. A record's claim
follows [`claim_host_id`](#at-dispatch-in-stream-order): a refused claim drops the entry, with no fresh
id to fall back to.
- **Avatars** (`CXrrPeerAvatar`, section `xrr_avatar`) are always records. Their owner is not in a row,
  and their gear is per-machine. They skip the 4-per-tick budget: there is one per peer, queued behind
  every NPC of the bulk.
- **Crows** and **psy-dog phantoms** are records. A psy-dog phantom's destroy (`CPsyDogPhantom::destroy_me`
  while alive, and `destroy_from_parent`, `ai/monsters/pseudodog/psy_dog.cpp`) sends a real
  `ENTITY_RELEASED`.
- **Psy-field phantoms** (`CPhantom`) are neither: each machine spawns its own, and nothing is sent. The
  phantom targets `Level().CurrentEntity()`, so one spawned on a peer flies at that peer only. A psy
  field never spawns phantoms itself (`PsyAntenna:generate_phantoms` is commented out in vanilla); it
  sets `sr_psy_antenna.psy_antenna.global_state`, which lets every monster with a `spawn_phantom`
  section spawn one while it fights the actor. The host runs vanilla's
  `phantom_manager.monster_on_update`. Mirrors skip `shedule_Update`, so on a peer the time event
  `xrr_peer_phantoms` (`xrr_patch_client.script`) runs the same test every 5 s over mirror monsters
  within 30 m: the section has `spawn_phantom`; the peer's own `global_state == 1` or the section has
  `can_spawn_phantom`; `get_enemy()` is the peer's own actor; two or fewer phantoms of that section are
  live. It spawns one at the monster's position with `phantom_manager.spawn_dynamic_phantom`. A
  mirror's `get_enemy()` is the host monster's current enemy: the NPC stream carries it in every
  monster entry (`AI_AIM_TARGET`, `ai/xrr_ai_broadcast.cpp`), with the receiver's own avatar sent as
  `XRR_AIM_TARGET_SELF`.
- **The host actor** is sent as a record in the join bulk, so the peer can draw the host. Its id on the
  wire is never 0, which is every receiver's own actor (see Known gaps): `host_actor_wire_id` (`player/xrr_peer_proxy.cpp`)
  mints a stand-in from the host's reservation (`host_mint_possession_id`, so in no peer's lease) at the
  first join bulk, caches it so every peer sees one number, and drops it, never frees it, at the host's
  alife load and at session end. A reservation with no entity is invisible to a rebuilt generator, so a free
  across that boundary would be the unchecked `vfFreeID`; the cost is one reserved id per session per world
  entry. Logs: `host-actor wire id minted: N`, `… dropped (reason): N`. On the peer,
  `xrr_proxy_host_avatar_host_id` maps the bulk's sender to that id
  ([alife-objects-ids.md](../engine/alife-objects-ids.md)).

## Squads

**A peer holds a squad whenever it holds at least one of its members.** The squad is a host row like a
creature: a record at the host's id, pinned, refreshed in place, deleted only by the host's release. So
`get_object_squad(mirror)` answers on the peer, and `group_id` is set. Mods that read a mirror's squad take
their real branch: Skills Expansion's `get_real_community` at trade start, the trader's faction, the
`rescue_hostage` giver, `is_squad_commander`, squad counts, the PDA companions' leader icon, Catspaw marks.
The companion features built on this are in [npc_mirror_sync.md](npc_mirror_sync.md). Scope B, every squad
in the cut, is the proposed [xrr_squad_rows.md](../designs/world/xrr_squad_rows.md).

**Host.** The seam `xrr_on_alife_squad_changed` (`alife_online_offline_group.cpp`, five calls: the
squad's online and offline switches, both exits of `register_member`, `unregister_member`) only marks the
squad dirty under a mutex, and only on a host in a session with peers. It runs on the a-life thread
(switching) and on the main thread (Lua `register_member` / `remove_npc`); sending from it would send a
squad once per member, for example during a host load's unregister pass. `xrr::squadrows::host_flush`
(`sync/xrr_squad_rows.*`) runs in `XrrNetManager::run_host_frame_polls` and sends the dirty squads:
- A squad that is online, or was sent online and is offline now, goes to every ready peer as a
  `XRR_ONLINE_SQUAD` (2) entry on `ALIFE_ENTITY_ONLINE`: one row entry (no se blob), then the host
  squad's `m_bOnline`. A squad never sent online and offline now sends nothing. A squad is recorded as sent
  before the send, whether or not a peer is ready or it lands: a superset is harmless. A failed send
  (no ready peer took it) re-arms the squad as dirty, and an offline
  row clears its online record only once sent †.
- The join bulk adds every online squad after the creature rows, so a squad links members that are
  already registered. `EmitJoinSync` ends `; N squads)`.
- A released squad with no spawn id voices `STATIC_RELEASED` only if an entry was ever sent for it
  (online or offline, until its release): the host releases many sim squads no peer ever held.
- The host's squad sets are cleared with the creation-row queue (a host save load, the session's
  end) and at a peer's world begin.

**Peer.** In a peer world every squad but a task shadow is the host's (`xrr_is_host_squad_se`, counted by
`host_owns`), so the peer's own Lua release of one is refused.
- **Arrival:** `apply` drops a row when there is no a-life, level or level registry
  (`arrived with no level — dropped`): with no level registry, `graph().add` would park the squad and later
  move it into the level registry.
- **Create:** pin the record (`flCanSave`, `can_switch_online` and `can_switch_offline` off, no story id),
  claim the id, link the members the row lists that are host creatures here, register it, copy the
  commander's position, and write `m_bOnline` from the row. The claim runs before the link, because
  releasing a squatter runs Lua. A row with no member held creates nothing. A row whose claim must wait is
  parked (newest per id) and retried each tick, with no deadline †: the host sends a row once. It ends
  when it lands, when its claim is refused, when a newer row for the id arrives, when the host releases
  the id (`peer_forget`), or when the peer world begins again or the session ends (`peer_clear`). A retry
  that finds no level drops it (`arrived with no level`), and one that links no member creates nothing.
  A long wait is traced from the oldest row (`XrrParkWaitLog::due`: once past 10 s, then once a minute;
  its clock is carried across retries): `squad row id=… sec=… still waiting after N s on <cause> (M rows
  waiting)` †.
- **Position:** `follow_commander` copies the commander's position, level vertex and game vertex without
  `graph().update`, so the squad stays out of the graph and level registries. That is what keeps
  `redundant()` from releasing it and the switch pass off it.
- **Link, not register:** `register_member` is a no-op on a peer, because it onlines members. The row's
  list is set by `xrr_peer_link_members` (`alife_online_offline_group.cpp`), which keeps the listed ids that
  are host creatures (alive or dead), takes a kept member out of any other squad listing it, and sets
  `m_group_id`, resetting it on a member the new list drops; `xrr_peer_unlink_members` resets every linked
  member and empties the list. Outside create and
  refresh no member pointer is null, and a member's `m_group_id` names exactly the squad that lists it.
- **Refresh:** unlink first (`STATE_Read` re-inserts null pointers, and the insert would overwrite linked
  ones), read the row in place, link, re-pin, follow the commander, write `m_bOnline`. A squad that lost its
  last held member stays, empty, until the host releases it. A row of another section or id fails the
  in-place read: the held squad is released (`the squad here is … — released`) and the row is created
  fresh. An unreadable row leaves the held squad unlinked and drops its wanted list (`unreadable — dropped`).
- **Late members:** a creature that registers after its squad's row links from both creature create paths
  (`peer_member_registered`, from `apply_creature_rows` and `register_mirror`). Each member id has one
  owning squad.
- **Release:** `xrr_release_entity` releases a squad synchronously, since it has no client object to
  answer `GE_DESTROY`. Any release drops the id from the wanted lists. A release by the host
  (`STATIC_RELEASED`, and `xrr_teardown_mirror` for a listed member this peer never held) also drops a row
  parked for the id (`peer_forget`); a local a-life release does not (`peer_forget_links`, from
  `xrr_on_alife_entity_release`), because the row parked at that id waits for exactly that occupant to go †.
- **Engine gates** keep the peer's a-life off it: `switch_online`, `switch_offline`, `register_member` and
  `force_change_position` return; `unregister_member` skips the registry re-adds; a peer teleport of a
  host-owned id is refused (`xrr_alife_teleport_routed`, `sync/xrr_alife_teleport.cpp`). `try_switch_online`
  blocks every squad too (`xrr_peer_blocks_online`), though a squad outside the level registry never reaches
  it.
- **Lua** (`xrr_patch_client.script`, gated on `xrr_is_host_owned(id)` = `host_owns`): `update` calls only
  the C++ base, and only while online. `update` is a luabind virtual, so the override replaces the C++ body;
  online that body only follows the commander, and the brain runs only offline. `remove_npc`,
  `on_npc_death`, `set_squad_position`, `set_squad_relation` and `assign_smart` do nothing on a host squad.
  `on_register` skips the simulation board and the story id registration; `on_unregister` repeats the
  register's choice through a field on the squad, because a shadow is forgotten before its unregister.
- **`_G.alife_release`** (`xrr_core.script`) refuses a host-owned squad and never forwards it, even inside
  `PeerChainWindow`. The host's `handle_despawn_request` (`net/xrr_rpc_world.cpp`) refuses a squad too:
  it releases through `xrr_release_entity`, which would skip `remove_squad`.
- **At the end of the peer's world** vanilla teardown runs: `xrr_peer_world()` ends in
  `CLevel::remove_objects` (`Level_network.cpp`) before the a-life is deleted, so the engine and Lua gates
  are off; `unregister_member`'s re-adds of members already registered are dropped by
  `CSSafeMapIterator::add` in Release (a Debug build throws there, as for the offline release below), and `sim_squad_scripted:on_unregister` runs as on the host.

`XrrAlife():SquadOfMember` is gone: a member's squad is its own `group_id`, as on the host.

**Known differences from the host.** A squad's `npc_count()` and `commander_id()` count the linked
members only. Online they match the host's; offline, or with a dropped member row, the commander can
differ. An offline peer squad keeps the position it had when it went offline.

### The engine facts squads rest on

The vanilla facts (membership switching, null members after a read, `m_group_id`, the graph, scheduling,
death, `add_online`) are in
[alife-objects-ids.md](../engine/alife-objects-ids.md#the-engine-facts-squads-rest-on). The one that
shapes the peer: a member's death unregisters it through `GE_DIE`, but xrRazom's `NPC_DIED` calls `Die()`
directly and sends none, so the host's `unregister_member` reaches the peer as a squad refresh.

### SQUAD_REGISTRY: map spots, beacons, offline squads

`XrrSquadSync` (`sync/xrr_squad_sync.cpp`) stays for what rows do not give: the peer's squad map spots, the
beacons, offline squads, and task markers on squads. A squad record alone gives map spots nothing: vanilla
anchors the spot on the commander, and an off-bubble commander has no record on the peer.

**Host.** `XrrSquadSync::host_update` runs every frame on the host with peers, a level and an a-life. A pass
starts every 2 s (`SCAN_INTERVAL_MS`) and walks `alife().objects()` a chunk per frame (`collect_chunk`:
`n/64+1`, at least 256, with a cursor that survives churn), because the registry runs to tens of thousands
of objects.
- `classify_squad`: a squad with members. Its community is the first member that is a
  `CSE_ALifeTraderAbstract`, so monster squads have none and are skipped; `monster`, `zombied` and
  communities outside `FACTION_NAMES` are skipped; position and game vertex come from the commander's CSE,
  or the squad's when it has none; an invalid vertex is skipped. The warfare flag comes from Lua
  `xrr_collect_warfare_squads` (`xrr_patch_warfare.script`), one read per pass.
- `diff_and_broadcast`: a new squad, or a changed commander, faction, warfare flag or member crc → UPSERT;
  a vertex change or a move over 10 m → MOVE; a squad absent from the pass is re-checked with
  `classify_squad` before a REMOVE, because the chunked walk can miss an entry and a false REMOVE flickers
  the spot on every peer. One message per sub-action per pass, to ready peers.
- Wire: `SQUAD_REGISTRY` = `u8 sub` (1 UPSERT, 2 MOVE, 3 REMOVE), `u16 count`, then UPSERT `{u32 squad,
  u32 commander, u8 faction, u16 gvid, vec3 pos, u8 flags (0x01 warfare), u8 n, n × u16 member}`, MOVE
  `{u32 squad, u16 gvid, vec3 pos}`, REMOVE `{u32 squad}`. A joiner's first join gets the chunked
  `JOIN_SQUAD_REGISTRY`; a rejoin gets the deltas since its last pass
  ([coop_ui.md](coop_ui.md#squad-and-stash-marks)).
- `XrrAlife():HostIdIsSquad`: `check_task`'s 50 m drift re-broadcast skips squad targets, which peers follow
  through the registry (`xrr_patch_quests.script`).

**Peer.** `apply_upsert` keeps commander, faction, vertex, position and the warfare flag, and a commander →
squad index; it reads the member list and ignores it. `apply_move` ignores a squad it does not know (the
bulk carries it). `apply_remove` hides the spot and releases the beacon. Which squads are drawn is the
render policy in [coop_ui.md](coop_ui.md#squad-and-stash-marks).
- **Anchor:** the commander's mirror while it is online and alive here (`commander_mirror_here`), else a
  **beacon**: an `xrr_squad_beacon` space restrictor (`configs/mod_system_xrr_proxy.ltx`) spawned by the
  peer, pinned (`can_switch_online`, `can_switch_offline` off, `flCanSave` off). A space restrictor has no AI
  locations, so it sits only in the level registry; `update_beacon_position` writes its vertex and position
  directly, which is where the map location draws from. A beacon whose squad moves to another level is
  released, unless it is warfare or task-referenced (those follow cross-level). While a mirror anchors the spot, the beacon is kept and still moved. It is
  released when the spot hides, unless a task referenced it in the last 12 s (`TASK_REF_GRACE_MS`).
- **Task markers:** `XrrAlife():SquadAnchor` (`anchor_for_host_id`) takes a squad or commander id, returns
  the mirror or a beacon, and stamps the task reference; `xrr_net_client.script` tries it before spawning a
  task shadow.
- **Transitions:** `invalidate_local_anchors` (the `LOAD_LEVEL` path, `net/xrr_rpc_join.cpp`) forgets spots
  and beacon ids and keeps the registry for the catch-up; `clear()` at session end hides the spots and
  releases the beacons. Spots are not serialized.
- `XrrAlife():IsTrackedSquad(id)` remains for `xr_conditions.task_giver_alive`: a giver squad none of
  whose members the peer held has no record, so the registry stands in for it.

## Log lines that prove it

Host:
- `[xrRazom][rows] creature online: id=… sec=…, N B`, one per a-life online.
- `[xrRazom][rows] squad sent: id=… sec=… online|offline, N members, B B`, one per squad edge sent.
- `[xrRazom][Server] Client ready: id=…`, then `EmitJoinSync: N entities → peer … (M creatures as
  rows, B B; K squads)`, then `Spawned peer proxy`, then `JOIN_BULK_COMPLETE`.
- `host-actor wire id minted: N`, once per session per world.
- `[xrRazom][SQD] scan t=…: N upsert / N move / N remove (N tracked)`.

Peer:
- `[xrRazom][rows] creature created: id=… alive|dead, N children (K dropped, P parked)`, the first time
  a creature is seen; `child row id=… not registered — …; parked as a creation row` for each child whose
  claim waits;
- `[xrRazom][rows] creature refreshed: id=… children kept=… registered=… released=… dropped=…
  parked=…`, on a re-online. A healthy session reads `registered=0 released=0` almost everywhere;
- `[xrRazom][rows] squad created: id=… sec=… online|offline, N of M linked`, then `squad refreshed: …`
  on every later edge; `squad <id>: late member <id> linked, N of M` when a member registered after its
  squad;
- `[xrRazom][Client] MirrorOnline`, one per online (`MirrorSpawn: host=…` is logged for avatars only);
- `[xrRazom][Client] mirror online waiting: …`: the destroy window, caught. A later
  `stopped waiting … onlining anyway` means the escape fired: 5 s and 30 frames have both passed †;
- `[xrRazom][rel] DROP queued mirror spawn …` and `… forced to corpse …`: a release or death beat the
  drain. Expected, rare;
- `[xrRazom][SQD] task anchor host=… -> squad … anchor …`.

Warning signs: `is on another level — dropped`, `not registered — …; it mirrors through the create
path`, `unreadable`, `over the message cap`, `MirrorSpawn failed`, `mirror stale teardown`,
`mirror claim refused`, `mirror claim gave up`, `reserved here with no entity and no lease, refused`,
`squad row id=… not registered — …`, `squad row id=… arrived with no level — dropped`, `squad row id=… sec=…: the squad here is … — released`, `squad row id=… sec=… still waiting after N s on …`.

**Forcing edges.** A creature goes offline only when **every** player is far from it. Teleport both
players away with `xrr_goto <id>` to a far object, wait a few seconds, and teleport back. The proof is
the peer's `creature refreshed` lines. A flicker at the bubble edge cannot be provoked on purpose: any
`mirror online waiting` line in a long session is that window being handled.

## Decisions that stand

**Mirrors and ids**
- **A flag and the class rule, not a list of mirrors.** On a peer every `CCustomMonster` and `CAI_Crow` is
  the host's; the peer's own creatures are only its actor, task shadows (never objects), psy-field phantoms
  and traders (not creatures).
- **The flag's lifetime is the level's objects, not the session.** A new a-life boot path must go through
  `xrr_on_alife_load`, or mirrors run un-gated.
- **The host-death guard is one `u16`, not a bool.** A kill that a `Die()` triggers (a Lua `eDeath` calling
  `kill()`) goes through an asynchronous `GE_DIE` and lands outside the scope, where it is correctly a local
  kill; on a peer the script gate refuses it first when its target is a host creature or an avatar.
- **`on_mirror_died` runs before the host-driven `Die()`,** not in `xrr_on_entity_die`, which runs after
  `inherited::Die` and the Lua `eDeath`.
- **A shadow is forgotten at the a-life release,** not in Lua's `release_shadow`, so every release path
  reaches it; clearing the set with the flag bounds a leak to one level.
- **Create at dispatch, online in the drain.** Vanilla separates "the server entity exists" from "the client
  object is online", and a fact sent for an entity that does not exist yet is lost. Shipping the children
  inside the online message while still creating in the drain was rejected: a remove between dispatch and
  drain would still find nothing.
- **A creature is never put at a peer-minted id.** The host's use of the id wins: claim it or create
  nothing.
- **Recycled ids on the unreliable channels: accepted.** A stale `ALIFE_NPC_STATE_BULK` or `CORPSE_POSE`
  entry for an id the host has released and re-minted for another creature drives the successor for one
  tick, until the next packet. It stands because the payload is continuous state only, the release reaches
  the peer first on the reliable stream, `resolve_obj` refuses anything that is not a mirror, avatar or
  corpse, and stale whole bulks are dropped by tick. Rejected: a reliable, chunked bulk (there is one
  reliable stream per connection, `ConfigureConnectionLanes` is never called, so per-tick state would queue
  behind the join drain, retransmit superseded state, and one loss would stall every mirror) and a per-id
  generation byte (a correlation key back on the wire). Held in reserve: a host-tick spawn stamp per mirror,
  dropping bulk entries older than the mirror's spawn; the per-bulk tick half exists.

**Squads**
- **Squads are host rows, not an xrRazom squad model.** The registry's member index, `SquadOfMember` and
  per-mod nil-squad patches grew one patch per mod; the engine already has the object mods ask for. A
  peer-side `get_object_squad` answered from the registry was rejected: raw `sim:object(se.group_id)` paths
  would still take their nil branch.
- **`m_bOnline` mirrors the host's flag,** because Lua reads `squad.online` and the `update` override follows
  the commander only while it is set. Its cost is the synchronous release, the teleport refusal and the
  switch gates. Always-false was rejected: `squad.online` would lie and the position would never move.
- **The peer runs none of the host's world simulation,** so `sim_squad_scripted` logic never runs on a peer
  squad and `SIMBOARD.squads` stays empty. **Squad story ids stay unregistered:** registering them wakes story
  effects.
- **Link, never `register_member`,** on the peer: it switches members and enters registries.
- **A host squad's release is refused on the peer, never forwarded:** the host would run `remove_squad`.
- **The registry stays beside the rows** for spots and offline squads (see above).
- **The registry is a host scan and diff,** not the host's own `show()`: the old faction-spot path filtered by
  the host's PDA tier and relations, so a peer allied with the host's enemies saw nothing. Peers apply the
  policy themselves. No event hooks: one source of truth, and any change shows within a pass.
- **A beacon, not an ownerless map location or a shadow NPC:** an ownerless `CMapLocation` needs edits in a
  hot UI class and a synthetic id that must never collide; a shadow NPC is a real, interactable stalker. A
  space restrictor is what vanilla already renders from.
- **Monster and zombied squads are never sent:** vanilla shows them only on the debug HUD.

## Known gaps

- **A creature's edge row is written inside the a-life `add_online`.** A script that renames or re-ranks
  a fresh squad member in the same call is missed until the next online.
- **A root whose claim must wait is treated as final** and falls back to the hand-built record, with no
  inventory until its next online.
- † **A parked child row does not fingerprint its parent.** If the creature's id is re-minted before the
  park's next retry, the child can land in a different creature.
- † **A creature that goes offline and back while its child is parked** gets the older row's data for that
  child when the park lands it.
- **Children of items are released and re-registered on every refresh.** Rare and harmless.
- † **A squad row's squatter whose release never completes** is released again on every retry of the
  parked row once its in-flight mark (`xrr_release_in_flight`) rolls off, every few frames, for as long as
  the row stays parked: the park has no deadline, and only its once-a-minute `still waiting` line shows it.
- **A child row's client flags are 0 at the online edge:** the writer runs on the a-life thread before the
  children have client objects (`write_creature_children` without refresh). The join bulk carries
  them, so an attach made before a join reaches the joiner's mirror; one made before a later online
  edge of the mirror waits for the host's next attach edge †. A weapon's `XRR_ROW_SCOPE` needs no
  client object: with no live weapon it is named from the record, so the section rides the edge row
  too. The peer queues it where the child row registers (`register_child_rows`, `refresh_from_rows`)
  and resolves it in the weapon's `net_Spawn`, or at once for a weapon already live
  ([item_sync.md](item_sync.md#modular-scopes)) †.
- **`CSE_ALifeMonsterBase::on_spawn` is ungated on the peer** (`alife_monster_base.cpp`): it rolls the
  monster's inventory item and calls `spawn_item`. Its callers are `CALifeSimulatorBase::spawn_item` and
  two of the `create` overloads; the row and record paths and the gated Lua creates never reach it, but
  `xrr_create_direct` and the chain window are untraced.
- **A peer's psy phantoms differ from vanilla in three ways.** The fighting test is the monster's
  current enemy, stricter than vanilla's `fighting_with_actor_npcs` (any monster that accepted the actor
  as an enemy candidate). The pass spawns at most one phantom per 5 s, where vanilla throttles per
  monster, because `phantom_registry` only counts a phantom once its binder exists. And each phantom
  permanently uses one id of the peer's lease, which has no return path.
- **A psy field's helmet variant on a peer may follow the host's helmet** †. The fields choose
  `@no_helmet` / `@bad_helmet` / `@good_helmet` with `{=actor_has_item(...)}`, which a peer never
  evaluates. Read, not run.
- **A `mirror weapon arm timeout` burst after a load stall** is unexplained.
- **One reliable lane carries everything.** On a slow link a large join bulk delays the messages behind
  it. Not measured.
- **A dense join is one heavy dispatch frame:** `apply_creature_rows` registers every row of the bulk at
  dispatch, unthrottled. Not measured.
- **The local-kill window.** A mirror that dies on the peer outside a script kill (a crow the peer shot,
  or any other local death) reads dead from its own health a round trip before `NPC_DIED`. In that
  window the peer's corpse drag (`sync/xrr_corpse_sync.cpp`) sends `CORPSE_DRAG` for an NPC still alive
  on the host, and `ENTITY_OFFLINE` is refused for it. If the host refuses the kill, the peer keeps a
  corpse of a live NPC. A script kill no longer opens it: `game_object:kill` and `se:kill` are refused on
  what is the host's (above) †.
- **`se:switch_online()` / `se:switch_offline()` are ungated.** They are the luabind virtuals
  (`luabind_virtual_dynamic_alife`, `xrServerEntities/xrServer_script_macroses.h`) through which the
  engine's own switch reaches a Lua se class (`se_stalker`, `se_monster`, `sim_squad_scripted`) and its
  base, so a script call cannot be told from that chain. A peer script that calls one on a host record
  still switches it locally: `xr_effects.switch_offline` (a squad member's `se_stalker:can_switch_offline`
  answers true whatever its flags), `xr_effects.update_visual`, `tasks_guide.npc_switcher`.
  `safe_release_manager` reaches it only for ids its release gate let through, which a host record is
  not.
- **A reconnecting peer given its old avatar id** passes `holds_entity` (same section, same netid).
- **A failed host-actor mint** (the host's generator within `HOST_ID_RESERVE` of exhaustion) leaves the
  host-avatar row out of that join bulk, so the peer draws no host avatar; the next join asks again.
- **† A peer that disconnects during its grenade's fuse** leaves the host's copy inert, where it used to deal
  the frags (the initiator latch, [mirror-npcs.md](../engine/mirror-npcs.md#which-predicate-a-site-asks)).
  The peer-side half, a thrower killed during the fuse, has not been run in-game.
- **Squads:** the peer holds a squad only while it holds one of its members, and an offline membership
  change reaches it at the squad's next online. A member whose creature record is not held is not
  linked. Squad story ids stay unregistered and `SIMBOARD.squads` stays empty on the peer. Releasing an
  offline peer squad hits the Debug-only `THROW2` above. A mod spot anchored on a squad id (Milspec, warfare
  `show()`) now finds a real record at a frozen offline position: a stale spot is possible, unverified.
- **Registry:** squads `classify_squad` skips (monster and zombied squads, communities outside its faction
  list) get no spot and no `IsTrackedSquad`. The UPSERT's member list feeds the PDA-3 relation
  ([squad marks](coop_ui.md)).
- **`PLAYER_STATE: no avatar`** while the join bulk applies is noise, logged once per sender and
  message: the host's avatar spawns a few seconds after the peer's world is ready.
