# The Living Fire: peer-shot crash, non-saved zones, runtime explosives

Status: **rev 4 implemented 2026-10-02; first GAMMA gate run passed (§8).** D1 is
settled (§7). `file:line` references below predate the implementation. Rev 2 folded in an
adversarial review: fix 0 is new, the tombstone prune left fix 2, and fix 3's scope and
queue rule are corrected. Rev 3 recorded the three decisions (§7); D1 added the
real-death wrap to 1a. Rev 4 folds in a second review: fix 0 changed shape, the patch
clears the mod's latch itself, and D1's cost for a peer is spelled out and reopened.
Origin: a tester report (peer crashes shooting the levitating quest NPC; a scripted
fireball seen on the host only) and a local host + peer GAMMA session reproducing the crash.

Mod: `403- New Tasks - iTheon`, task `bar_informator_mlr_task_the_living_fire`. In the
`G.A.M.M.A` profile `tasks_the_living_fire.script` and `z_nta_xr_effects.script` come from
mod 403 (modlist line 460); `nta_utils.script` comes from `463- Tasks QoL Pack` (line 139),
whose `spawn_at_position` is identical. `Pre-0.9.3.1 Saves Fix` is disabled.

Five commits. None changes a wire shape or the message table
(`XRR_PROTOCOL_VERSION` read at source: 114, unchanged).

| # | Fix | Class | Commit |
| --- | --- | --- | --- |
| 0 | Info given under the before-hit identity swap never reaches the host actor | general gap | `fix(avatar)` |
| 1a | Peer crash and revenge/finale ownership on Prometheus | mod patch (`xrr_patch_nta`) | `fix(nta)` |
| 1b | A peer's hit on an invulnerable non-enemy stalker never reaches host listeners | general gap | `fix(net)` |
| 2 | Runtime anomaly zones spawned non-saveable never reach peers | general gap | `fix(sync)` |
| 3 | Runtime-spawned explosive objects never reach peers | general gap | `fix(sync)` |

## 1. Evidence

Log pair: host `D:\Anomaly`, peer `D:\Games\Anomaly GAMMA Peer`, 2026-10-01 22:53–22:58,
Outskirts endgame (task stage 22 → 24). The host never shot Prometheus in this session.
**The pair was not archived and a later launch truncated both files**, so the lines
below are quoted from the investigation and can no longer be re-read. G1 and G6 reproduce
them.

- **Crash.** Peer log: `script health write on 38760 refused` at 22:58:09.151 and
  22:58:10.295 (two peer-side runs of the mod's before-hit on the Prometheus mirror),
  then at 22:58:11.157 `nta_utils.script:35: attempt to index local 'se_obj' (a nil value)`
  from `tasks_the_living_fire.script(554)` inside a time event. The 2 s gap is the mod's
  `CreateTimeEvent(…, 2, …)`.
- **Host saw nothing of that shot.** No `zone_zhar` spawn and no hit line between
  22:58:05 and shutdown.
- **Zones.** Host spawns 50 `zone_zhar_tlf` at 22:56:39 and logs
  `[sestore] mutate -> peers: 47 ids (850 bytes)` + `3 ids (58 bytes)`, with no
  `[worldseed] delta`. Peer logs 50 × `mutation gave up: id=… sec=zone_zhar_tlf never arrived`.
  The peer played the endgame without the fire ring.
- **Explosion objects.** Not in this pair: no `immediate_fiery_explosion` was spawned and
  no Sin stalker died before the crash. §4 is grounded in code only.

Which of §3, §4 or the mod's host-local `particles_object` effects the tester saw is
unconfirmed. §3 is the one the logs prove.

## 2. Fix 1 — shooting Prometheus

### 2.1 What the mod does

`tasks_the_living_fire.npc_on_before_hit` (`:678-703`), for a hit on the story object
`the_living_fire_prometheus` by `AC_ID`:

- before info `the_living_fire_endgame_finale`: set the file local `hit_already` and
  call `prometheus_kill_actor()` (`:545-563`) — sound, then after 2 s
  `nta_utils.spawn_helper` of a `zone_zhar` at `db.actor`, then after 0.2 s
  `db.actor:set_health_ex(0)`;
- after it: on a head hit (bone 15) with `wpn_gauss`/`wpn_gauss_quest`, release
  Prometheus, spawn five `immediate_fiery_explosion`, give
  `the_living_fire_prometheus_killed_gg`.

Both branches sit behind `not hit_already` (`:682`). Solo, the latch resets because the
revenge kills the player and the reload rebuilds the script VM.

At stage 25 the status functor arms a 10 s timer that calls `prometheus_kill_actor()`
unless `has_alife_info('…_killed_gg')` (`:339-345`); stage 26 needs the same info.

### 2.2 Peer side: the crash

`xrr_on_mirror_hit` raises the before-hit functor on the peer for the peer's own shot
(`xrr_rpc_npc_hit.cpp:291-304`, `:323`). The peer's actor is id 0, so the mod's
`AC_ID` test passes and the revenge arms. Its `spawn_helper` reaches `alife_create`, which
returns nil on a peer (`xrr_patch_client.script:137-149`), and `spawn_at_position` indexes
it (`nta_utils.script:35`). The finale branch has the same dereference five times (`:697`).

`docs/designs/peer-authority/xrr_peer_hit_callback_seam.md` (phase-2 audit table, row
`tasks_the_living_fire`) calls the revenge branch safe on a peer and flags only the
finale. Correct that row when this lands.

### 2.3 Host side: the hit is dropped

`xrr_handle_peer_npc_hit` returns when the target is invulnerable and the avatar is not
its enemy (`xrr_rpc_npc_hit.cpp:77-81`). Prometheus is `invulnerable = true`,
`relation = neutral` (`prometheus_beh.ltx:3,11`). So no host listener runs for a peer's
shot, and a peer can never trigger the finale.

Vanilla differs by class:

- `CAI_Stalker::Hit` runs `_G.CAI_Stalker__BeforeHitCallback` first
  (`ai_stalker_fire.cpp:442-457`) and only then reaches the invulnerability gate in
  `CCustomMonster::Hit` (`CustomMonster.cpp:907-911`);
- `CBaseMonster::Hit` gates before its callback (`base_monster.cpp:487` vs `:519`).

The early return came with commit 3be54bf43, whose goal was "neither-provoked stays
invulnerable (matches vanilla)". For monsters it does match. For stalkers it also
suppresses listeners vanilla runs.

### 2.4 Fix 0 — info under the identity swap (general gap)

`give_info` is `db.actor:give_info_portion(info)` (`_g.script:2537-2538`) and
`has_alife_info` reads actor id 0 (`:2533-2534`). Inside
`call_with_player_identity` `db.actor` is the avatar, and
`CInventoryOwner::TransferInfo` writes the calling object's own registry
(`inventory_owner_info.cpp:98-120`). The avatar is `CActor`-derived, so the change is
broadcast (`:128-134`) — from the host that means peers only
(`xrr_net_manager.cpp:1085-1097`). The host's actor never gets it.

So "info replicates both ways" holds for a peer-originated info and fails for one the
host gives while swapped. For this quest: a peer's gauss shot (with 1a + 1b) releases
Prometheus and gives `_killed_gg` to the avatar; the host's stage-25 timer finds actor 0
without it, burns the host 10 s later, and the task stays at 25 with no Prometheus left.
Every mod that gives or tests info inside a before-hit listener is in the class;
`db.actor:has_info` under the swap reads the avatar's registry the same way.

Design: one shared info set per machine, held by the local actor; an avatar forwards to
it. `TransferInfo` and `HasInfo` are virtual (`InventoryOwner.h:166-168`) and the Lua
bindings dispatch through `CInventoryOwner*`
(`script_game_object_inventory_owner.cpp:71-77`, `:142-148`). Override both in
`CXrrPeerAvatar` to call the same method on `Actor()` (null-guarded), on both machines.
No engine file is edited.

That lands the whole operation on the real actor: its registry is written, its
`OnReceiveInfo` raises `eInventoryInfo` so `actor_on_info_callback` listeners run
(`actor_communication.cpp:48-56`), the peer broadcast fires once from the actor's own
`TransferInfo`, and `db.actor:has_info` under the swap reads the real set.

Two narrower shapes were rejected:

- *Redirect `TransferInfo` only* — fixes gives, leaves `has_info` under the swap reading
  the avatar's empty registry.
- *Bind the avatar's registry wrapper to id 0* at `InventoryOwner.cpp:140` (rev 3's
  choice). The wrapper is a view onto the a-life `CInfoPortionRegistry` keyed by that id
  (`alife_registry_wrapper.h:19-86`), so the vector would be shared — but
  `OnReceiveInfo` would still run on the avatar and raise the callback on the avatar's
  binder. The host's `actor_on_info_callback` consumers (vanilla `info_portions.script`,
  xrRazom's `xrr_patch_quest_story_effects.script:108-118`) would never see a swapped
  give, though they do see a peer-originated one. It also edits an engine file.

Nothing writes an avatar's own registry on purpose today; the only readers are the
dead-body search UI (empty either way) and `xrr_disguise_sync.cpp`, which asks stalkers.

The `tasks_the_living_fire` row of the seam doc's audit says "`give_info` is idempotent";
it is wrong for the host column for this reason.

### 2.5 Fix 1a — `xrr_patch_nta.script` (mod patch)

Three wraps.

**`nta_utils.spawn_at_position`: no spawn on a peer.** The mod's live spawn choke point;
`spawn_helper` and `mass_spawn_helper` call it bare, so the call resolves through the
module table (the technique `install_baba_yaga` uses for `teleport`).
`new_tasks_addon_tasks_utils.script` holds a second copy of the same helpers, with no
caller in mod 403 or 463; it is left alone.

```lua
local orig = nta_utils.spawn_at_position
nta_utils.spawn_at_position = function(...)
    if XrrIsClient() then return nil end   -- alife_create is nil here
    return orig(...)
end
```

`XrrIsClient()` is tested per call, not at install (`engine-xrrishosted-false-at-on-game-start`).
This subsumes `install_death_effect_guards` (`xrr_patch_nta.script:466-486`): with the
spawn inert, `destroy_with_explosion` on a peer is a refused release plus nothing, and
`tlf_on_endgame_poltergeist_death` only touches the peer's unused copy of task state.
Delete that function and its table in the same commit. One visible difference: the old
guard was a full no-op, while the peer now attempts the release and logs one
`[srm] refused host-owned` line per such death.

The wrap returns nil where the mod expects an id. The two death effects and the revenge
tolerate that. Callers that dereference the id (`spawn_companion_squad`,
`spawn_enemies_with_beh`) run only from task status functors, which a peer never
executes (`xrr_patch_quests` nulls them in `check_task`).

**`tasks_the_living_fire.npc_on_before_hit`: one owner per branch.** The registry holds
the function value (`xrr_patch_skills.script:21-26`), so re-register. Pass 2 of
`axr_main.on_game_start` is alphabetical; `tasks_the_living_fire` precedes
`xrr_patch_nta`, so the mod's registration already exists.

```lua
local function wrapped(npc, shit, bone_id)
    if npc:id() ~= get_story_object_id("the_living_fire_prometheus") then return end
    local finale = has_alife_info("the_living_fire_endgame_finale")
    if XrrIsClient() then
        if finale then return end               -- host owns release, explosions, info
    else
        local who = shit.draftsman
        if who and XrrPlayers():IsPlayerDummy(who:id()) then
            if not finale then return end       -- that peer's machine runs its own revenge
            if not level.object_by_id(shit.weapon_id) then   -- orig derefs it
                printf("![xrRazom][nta] living fire: peer weapon %s unresolved", tostring(shit.weapon_id))
                return
            end
        end
    end
    return orig(npc, shit, bone_id)
end
```

Resulting ownership:

| Shooter | Before the finale info | After it |
| --- | --- | --- |
| host | host burns and dies for real | vanilla finale |
| peer, on the peer | sound, no zone (spawn inert), the peer's own actor dies for real | nothing |
| peer, on the host (needs 0 + 1b) | skipped | orig under the identity swap: release, explosions, info |

Why the host must skip a peer's revenge: under `call_with_player_identity`
(`xrr_patch_common.script:192-199`) the mod would arm its time event with `db.actor`
swapped, but the event fires 2 s later with `db.actor` restored — it would burn and kill
the host.

Why the peer must skip the finale: a peer-originated info does reach the host's actor,
so a peer's local run would advance the task even if the host never released Prometheus.

The weapon lookup on the host depends on the avatar's weapon being a live object at the
wire's id (`XrrHitWire` carries it); a re-minted copy would miss. The log line above
tells that apart from a fix-0 failure in G4.

**`tasks_the_living_fire.prometheus_kill_actor`: the revenge stays a real death.** Solo,
the revenge is a game over; the reload is the quest's intended outcome and is also what
resets the mod's `hit_already` latch (the VM is rebuilt). In a session the mod's
`db.actor:set_health_ex(0)` does not kill: the wounded feature catches a script's lethal
health write on the local player and downs them instead
(`xrr_wounded_on_external_health`, `xrr_wounded.cpp:560-593`, called from
`ActorCondition.cpp:202`; read from code, not observed). That would turn the punishment
into a rescue and leave the latch set — a host who shot Prometheus once would block the
finale for everyone.

Decided (D1): keep the reload. Scripted deaths that must stay lethal use
`db.actor:kill(db.actor)`, as the emission, the psy antenna and thirst do. The chain:
`KillEntity` without the bypass flag only raises `eActorBeforeDeath` and returns
(`Entity.cpp:268-274`); `bind_stalker_ext.actor_on_before_death` sends
`actor_on_before_death` and, unless a listener vetoes, calls `db.actor:kill(db.actor,
true)` (`bind_stalker_ext.script:285-291`). That bypass kill latches `AlreadyDie()`, at
which `xrr_wounded_on_external_health` returns (`xrr_wounded.cpp:573`). Both callers —
the before-hit revenge and the stage-25 timer — call `prometheus_kill_actor()` bare, so
one module-table replacement covers them:

```lua
local orig_kill = mod.prometheus_kill_actor
mod.prometheus_kill_actor = function()
    if not (XrrIsHosted() or XrrIsConnected()) then return orig_kill() end
    nta_utils.spawn_attached_sound([[characters_voice\human\greh_1\fight\attack\attack_4]])
    CreateTimeEvent(0, "the_living_fire_prometheus_revenge", 2, function()
        local cfg = nta_utils.obj_position_to_spawn_config_partial(db.actor)
        cfg.section, cfg.is_anomaly = "zone_zhar", true
        cfg.vector.y = cfg.vector.y - 1
        nta_utils.spawn_helper(cfg)                 -- inert on a peer
        nta_utils.spawn_attached_sound([[new_tasks_addon\zhar_blow]])
        CreateTimeEvent(0, "the_living_fire_prometheus_revenge_player_death", 0.2, function()
            db.actor:kill(db.actor)                 -- set_health_ex(0) only downs a player in a session
            clear_hit_latch()                       -- not every death rebuilds the VM
            return true
        end)
        return true
    end)
end
```

It repeats the mod's sequence (`tasks_the_living_fire.script:545-563`) because the kill
sits two closures deep; the changes are the last two calls. A host with no peers takes
this path too, with the same outcome as the mod's own.

**The latch is cleared by the patch, not by a reload.** A death does not always rebuild
the VM on the machine that shot:

- GAMMA's `soulslike.script:497-520` vetoes `actor_on_before_death` in soulslike mode
  and respawns the player;
- a dead peer's "load last save" is a request to the host
  (`console_commands.cpp:1284-1287`), which the host may refuse.

`hit_already` is an upvalue of the mod's `npc_on_before_hit`; find its index once at
install with the file's `upvalue` loop and have `clear_hit_latch` set it false through
`debug.setupvalue`. Cleared after each revenge, it still absorbs the bullets of one
burst and never blocks the finale.

**What a peer's real death costs (D1, accepted).** A peer has no loadable save. Its
"load last save" makes the *host* load its last save (`xrr_net_rpc.cpp:418-428`), which
rewinds the whole party. With `xrr_allow_peer_save_load` off the request is denied and
the peer stays dead: a zero-health peer is not resurrected by rejoining
(`xrr_net_send_level.cpp:76-78`), only by a host save-load. So one peer's early shot
costs everyone the progress since the host's last save. The alternative for the peer arm
alone is the co-op death the wounded feature exists for: keep the mod's
`set_health_ex(0)` on a peer (downed, rescuable) and `kill` only on the host.

Not restored: the `zone_zhar` under a shooting peer. A peer cannot create it and no
request path exists; the kill and the sounds still happen. Deferred as cosmetic.

Solo: `XrrIsClient()` is false, no draftsman is a player dummy, and
`prometheus_kill_actor` forwards to the original, so the mod runs unchanged.

### 2.6 Fix 1b — let a peer's hit reach stalker listeners (general gap)

In `xrr_handle_peer_npc_hit`, keep the early return for monsters only:

```cpp
CAI_Stalker* stalker_target = smart_cast<CAI_Stalker*>(target);
if (host_invuln && !proxy_is_enemy && !stalker_target)
    return;
```

`target->Hit` then runs `CAI_Stalker::Hit`'s pre-gate half, and
`CCustomMonster::Hit` still refuses the engine damage. The `bypass_gate` branch
(provoked enemy) is unchanged.

What a peer's hit on an invulnerable non-enemy stalker newly does on the host — the same
as the host's own shot:

- `update_critical_wounded` and `_G.CAI_Stalker__OnCriticallyWounded`
  (`ai_stalker_fire.cpp:386-438`);
- the before-hit functor, under the identity swap, with every registered listener;
- `memory().hit().add(0, …)`, which raises `eHit` with amount 0 and does not stamp
  `last_hit_time` (`hit_memory_manager.cpp:110-122`).

**GAMMA consequence (accepted, D2).** Ballistics Overhaul applies its damage by
script inside before-hit, ignoring the engine flag (`grok_bo.script:927-933` in the
winning copy, `G.A.M.M.A. Close Quarter Combat`). The host
can therefore already hurt engine-invulnerable stalkers; after 1b a peer can too. Story
NPCs stay protected by GAMMA's own lists: `grok_additional_storyline_npc_invincible`
(power × 0.01, or × 0.10 for enemy factions), `hxf_tough_important_npcs`, and
`grok_bo.invincible_npcs_sections`, where the mod registers Prometheus
(`z_nta_compatibility.script:20-21`). In base Anomaly no listener applies damage, so 1b
adds observation only.

Accepted miss: with no health drop and no `last_hit_time` change the echo witness
(`xrr_rpc_npc_hit.cpp:100-101`) is false, so the peer's mirror gets no `eHit(0)`.
Vanilla would raise it on the shooter's machine.

Rejected alternative: have the NTA patch forward the finale shot as a use-intent verb.
It is per-mod wire use for something vanilla's hit path already does.

Relation to `docs/designs/peer-authority/xrr_peer_hit_scale.md`: that design edits the
same function (it reads its factor trailer ahead of these early returns) and bumps the
protocol; 1b does neither. They compose — with 1b, a peer's hit on an invulnerable
neutral stalker runs the host's listeners, so hit-scale factors apply there as on any
other stalker. Either can land first.

Order: 0, then 1a, then 1b. 1a's host branch is dormant until 1b; 1b without 1a would
kill the host on a peer's pre-finale shot, and 1b without 0 would kill it after a peer's
finale.

## 3. Fix 2 — non-saved runtime anomaly zones

### 3.1 Mechanism

`spawn_at_position` with `is_anomaly` uses the debug-launcher recipe
(`ui_debug_launcher.script:2046-2057`): `alife_create`, then
`utils_stpk.set_object_data` with `object_flags = 31`. `set_anom_zone_data` rebuilds the
state packet and calls `STATE_Read` on the server entity (`utils_stpk.script:919-933`), so
the flags are final before the object ever onlines. 31 clears `flCanSave` (bit 9,
`xrServer_Objects_ALife.h:125`).

At net spawn the host calls `xrr_on_world_object_online` (`xrr_alife_send.cpp:328`):

- the seed predicate requires `flCanSave` (`xrr_world_seed.cpp:38-41`) — false;
- the world-object channel requires `CSE_PHSkeleton` (`xrr_world_objects.cpp:41`) — a
  zone is `CSE_ALifeAnomalousZone` → `CSE_ALifeCustomZone` → `CSE_ALifeSpaceRestrictor`.

Nothing is sent. No other channel creates zones on a peer: `ZONE_STATE` carries state,
`ANOMALY_ZONES_SYNC` carries layers, and a peer cannot create locally.

Consequences today:

- the peer has no zone, and the host does not relay zone hits on an avatar
  (`xrr_rpc_npc_hit.cpp:367-369`, "the peer's actor already runs the synced zone
  itself") — a peer standing in the host's fire takes no damage;
- `ZONE_STATE` for those ids is parked in `s_pending` (`xrr_zone_state_sync.cpp:64-69`)
  until something else net-spawns at that id, where the section check discards it
  (`:84-103`); no `STATIC_RELEASED` forgets it earlier;
- the host still broadcasts `se_object` mutations for them (`is_se_mutation_eligible`
  has no seed test). The 850 / 58 byte batches are 50 empty blobs at 18 bytes each
  (the body splits past 844 bytes, `xrr_world_seed.cpp:799`). The script that calls
  `se_save_var` on a fresh zone was not identified.

Precedent that the seed path carries zones: vanilla dynamic anomalies
(`bind_anomaly_field.script:176-193`) and DAO (`drx_da_main.script:1224-1243`) use the
same create + `set_anom_zone_data` without touching flags, pass the predicate, and ride
the join walk and the online delta (`xrr_dyn_anomaly_seed_migration.md`).

Scope: the only way a parentless runtime non-item loses `flCanSave` outside xrRazom is
this recipe — vanilla `ui_debug_launcher` / `ui_debug_main`, GAMMA's Massive Text Overhaul
copy of the launcher, and New Tasks (The Living Fire, Mystery of the Swamps). It only
works on the zone classes `utils_stpk` dispatches (`:287-298`).

### 3.2 Why not just drop the `flCanSave` test

The test is load-bearing on the peer. `xrr_is_static_world_seed_se` is also the peer's
"host-owned" test (`xrr_entity_release.cpp:90`) and the world-object release filter
(`xrr_world_objects.cpp:160`); `flCanSave` cleared is how xrRazom marks its own
peer-side mints (`xrr_static_world_seed.md:135-136`). Parentless, flag-cleared,
not excluded by class:

| Mint | Class |
| --- | --- |
| `WORLD_OBJECT_SPAWN` mirrors (`xrr_world_objects.cpp:191-192`) | PHSkeleton physics |
| materialized stash box (`xrr_pda_stash.cpp:136-137`) | `CSE_ALifeInventoryBox` |
| squad beacon (`xrr_squad_sync.cpp:566-578`) | plain `CSE_ALifeSpaceRestrictor` |
| task shadow (`xrr_net_script.cpp:746-753`) | the target's class |

Widening to `CSE_ALifeSpaceRestrictor` would catch the squad beacon.

### 3.3 Design

**Predicate** (`xrr_world_seed.cpp:34-43`):

```cpp
if (!ao) return false;
if (!ao->m_flags.test(CSE_ALifeObject::flCanSave) && !smart_cast<CSE_ALifeCustomZone*>(se))
    return false;
```

Host side this newly admits only zones built with the recipe. Peer side it admits the
seeded copies of those, plus a task shadow whose target is a zone-class entity; that
shadow is released through `xrr_release_direct`, which the ownership gate does not cover.

Effect at each call site:

| Site | Change |
| --- | --- |
| `xrr_world_objects.cpp:234` (host online) | sends the seed delta — the fix |
| `xrr_world_seed.cpp:174` (join walk) | full entry instead of an orphan blob-only one |
| `xrr_alife_send.cpp:666` (host release) | `STATIC_RELEASED` now fires for the mod's despawn |
| `xrr_entity_release.cpp:90` (peer) | the copy is host-owned: peer script releases are refused |
| `xrr_world_objects.cpp:160` (peer) | none — zones fail the PHSkeleton test first |

Peer apply needs nothing: `apply_seed_entries` never reads `flCanSave`; `Spawn_Read`
restores flags and shapes verbatim; `add_online` passes an existing entity, so the
`can_save()` check in `CALifeSimulatorBase::create` is not reached. The zone is pinned
online on its level (`CSE_ALifeSpaceRestrictor::can_switch_offline` is hard false,
`xrServer_Objects_ALife.cpp:847-850`), follows the host's state through `ZONE_STATE`
(`CustomZone.cpp:1314`, `:1328`), and deals its damage locally to the peer's own actor.

**Two things the non-saved case breaks, each fixed in the same commit.**

1. *`s_host_seeded` assumes a seeded id persists.* A non-saved zone vanishes at every
   world rebuild on both machines — the host's `change_level` save and the peer's
   transition autosave both skip `!can_save()` (`alife_object_registry.cpp:74`) — with
   no release hook. Its id would stay in `s_host_seeded` and suppress the next fixture
   minted there (`xrr_world_seed.cpp:234`). Rule: **only saveable fixtures are recorded.**
   Skip the insert at `:178` and `:234` when `flCanSave` is clear. A restrictor never
   re-onlines within one world build, so an unrecorded zone is announced exactly once;
   a duplicate announce is a `present` no-op on the peer (`:406-413`).
   This also keeps `xrr_seed_transition_skip.md` §2 true for what it covers: the skip
   stays correct because both sides drop the zone and the mod re-spawns it (the mod's own
   comment, `tasks_the_living_fire.script:332`: "Anomalies despawn on reloading the game").
   Amend that doc's "saveable by construction" sentence.
2. *The offline release path never forgets.* `safe_release_manager` forces the object
   offline and releases the SE on a later pass; that goes through
   `xrr_on_alife_entity_release`, not `Process_event_destroy`, the only caller of
   `xrr_world_seed_forget` (`xrr_world_objects.cpp:252`). Call
   `xrr_world_seed_forget(id)` in the non-creature branch (`xrr_alife_send.cpp:664-668`).
   This is an existing defect for any saveable fixture released offline (DAO zones);
   every `safe_release_manager` release of a seed fixture takes this path, and the id
   generator hands back the most recently freed id first (`id_generator.h:80`), so the
   stale entry is hit quickly.

**Out of this commit: stale release tombstones.** `s_released_statics` is replayed to a
joiner fingerprinted by section only (`xrr_alife_send.cpp:396-409`), after the seed's
world-create (`JOIN_WORLD_SEED` is a join-flow row, `STATIC_RELEASED` is not —
`xrr_msg_table.h:54`, `:191`). A same-section fixture minted at a recycled id would be
released on the joiner. This mod does not make that routine: the ring is spawned once per
VM build and released once at stage 24 → 25, and tombstones are cleared at every host
save-load (`xrr_net_level_change.cpp:515`, `:640`). The live exposure is DAO's zone
churn, so it gets its own commit. Two shapes to weigh there: prune entries whose id holds
a live same-section entity before the replay, or stop recording runtime mints at all — a
joiner's world is all.spawn plus the seed walk, and `STATIC_LIVE_SET` already covers the
all.spawn half. The second is simpler if a release during a peer's world build is
confirmed not to need the replay.

**Unverified edge: the ring re-spawned as the host arrives.** After a host level change
the mod re-spawns the ring about a second after the first status tick, possibly while
peers are still loading. `xrr_send_world_seed_delta` returns without sending when
`has_active_peers()` is false (`xrr_world_seed.cpp:227-228`), and a cross-level
transition carries no seed. Whether a transitioning peer still counts as active was not
traced; G14 settles it. If it fails, the delta must go to joining peers the way the
other seed sends already do (`send_rpc_all_incl_joining`).

Not changed: the orphan mutation broadcast. Once zones ride the seed the mutation shares
the delta's reliable stream, waits for its fixture with a section fingerprint
(`xrr_world_seed.cpp:296-300`, `:694-712`) and is redundant with the delta's blob rider.
No remaining member of the "runtime mint on no channel" class is known, so no refusal is
added.

## 4. Fix 3 — runtime-spawned explosive objects

### 4.1 Mechanism

`immediate_fiery_explosion` (also `immediate_anomaly_explosion`,
`immediate_explosion_heli`) inherits `explosive_grenade` — class `S_EXPLO`,
`CExplosiveItem` / `CSE_ALifeItemExplosive` — with `script_binding =
bind_physic_object.init` and logic whose first section runs
`%=script(nta_utils:immediate_explosion)%`, which calls `obj:explode(0)`
(`nta_utils.script:122-126`). The host creates it with `alife_create`; it detonates on
its first logic tick and destroys itself 2 s later.

- The seed excludes every `CSE_ALifeItem` (`xrr_world_seed.cpp:25`).
- The world-item channel excludes every `CSE_ALifeItemExplosive` not tagged by
  `MarkPlantedExplosive` (`xrr_item_facts_host.cpp:112-119`); only `xrr_patch_mines` tags.
- `EXPLOSIVE_EXPLODE` is sent regardless (`xrr_destroyable_sync.cpp:63-85`); the peer
  cannot resolve the id and returns with no log (`:149-150`).

Same shape in the base game: `as_script_grenade`, the wounded-NPC suicide grenade
(`items_explosives.ltx:557-559`, `xr_wounded.script:103`). xrRazom's own Mirage
reimplementation spawns `immediate_anomaly_explosion` host-side
(`xrr_patch_nta.script:371`). Users in New Tasks: `destroy_with_explosion` (every quest
Sin stalker's death, Prometheus leaving Garbage), the Swamp and Red Forest arrays, the
finale, Skyfall, Mirage.

### 4.2 Design — four parts, one commit

**(a) Membership by origin.** The exclusion exists because all.spawn places explosives
loose and both machines load them. That is `m_tSpawnID`, which the codebase already uses
for "all.spawn content" (`xrr_world_seed.cpp:37`, `xrr_alife_send.cpp:426,479`):

```cpp
if (smart_cast<CSE_ALifeItemExplosive*>(se))
    return se->m_tSpawnID == ALife::_SPAWN_ID(-1);
```

Every script create sets −1 (`alife_simulator_base.cpp:139`); the id round-trips through
saves (`xrServer_Object_Base.cpp:235`, `:341`). Planted mines are script creates, so
`s_planted_explosives` with its erases and clear (`xrr_item_facts_host.cpp:106`, `:462`,
`:522`, `:570`, `:763`), `xrr_mark_planted_explosive`, the `MarkPlantedExplosive` binding
(`xrr_net_script.cpp:936-938`, `:1267`), its calls (`xrr_patch_mines.script:39-40`, and
`explode_corpse` in `xrr_patch_pba.script`) and its `docs/guides/lua_api.md:622` row are
deleted.

This is wider than scripted explosions. Any runtime-minted explosive item becomes a
world-item member, including a lootable one a player drops (`explo_metalcan_powder`,
`items_explosives.ltx:193-197`): today a dropped can is excluded and peers never see it.
An all.spawn explosive that is picked up and dropped keeps its spawn id and stays
excluded, as now. G13 covers the newly admitted case.

With that the object rides the ordinary item facts: `ITEM_SPAWN` at net spawn
(`xrr_item_facts_host.cpp:440-453`, before the binder runs), `ITEM_REMOVE(DESTROY)` when
the host's copy destroys itself, `JOIN_WORLD_ITEMS` for a joiner. The peer's copy does
not wait for that remove: a replayed explosion runs its own `UpdateCL` countdown and
destroys the local copy (`Explosive.cpp:544-554`, `:592`), so the host's remove usually
finds nothing — harmless.

`JOIN_EXPLOSIVES_AUTH` runs after `JOIN_WORLD_ITEMS` (`xrr_join_sync.cpp:593`, `:599`)
and releases every parentless explosive on the peer whose id is not in the host's set
(`xrr_item_join.cpp:185-212`). A runtime copy whose id adoption fell back to a fresh
mint would be released by it. Its targets are all.spawn ghosts by construction, so the
peer-side pass skips entities with `m_tSpawnID == -1`.

**(b) Refuse script `explode` on a peer.** The peer's copy carries the same logic
(`spawn_copy` builds it from the section, and physics-object logic runs on peers —
`xrr_patch_quest_story_effects.script:208`). `GenExplodeEvent`'s
`OnClient() || Remote()` guard passes there: a peer runs its own server and the copy is
local. It would detonate with a real blast on the peer's own actor, and the host's blast
on the avatar is relayed as well (`xrr_rpc_npc_hit.cpp:360-388`) — double damage.

In `CScriptGameObject::explode` (`script_game_object2.cpp:49-69`):

```cpp
// xrRazom: a ground explosive detonates on the host; EXPLOSIVE_EXPLODE replays it here.
if (xrr_is_peer_session() && xrr_is_explosive_item(&object())) return;
```

Same shape as the other script-binding refusals (`destroy_object`,
`script_game_object3.cpp:2124-2127`; the health and ammo writes). It needs its own
predicate: `host_owns` deliberately does not cover parentless ground items
(`xrr_entity_release.cpp:88-89`), and on a peer every ground `CExplosiveItem` is the
host's to detonate — all.spawn ones already forward their hits
(`ExplosiveItem.cpp:51-54`). Engine paths (the fuse, the replay) are untouched.
No live peer caller is lost: mines detonate host-side, a thrown grenade's fuse is C++,
and the other `:explode(` callers act on objects a peer cannot create. The refusal also
stops vanilla `xr_effects.barrel_explode` from detonating a story barrel locally on a
peer on top of the host's replay.

**(c) Hold `EXPLOSIVE_EXPLODE` until the object exists.** `ITEM_SPAWN` and
`EXPLOSIVE_EXPLODE` share one reliable FIFO, so the spawn is dispatched first — but the
peer's `CObject` is born one frame later, or more with `spawn_antifreeze` (the section
has a visual, so its spawn goes through the prefetch thread; `Level.cpp:742-843`). The
host's gap is one scheduler tick plus a frame. The handler can lose that race.

In `xrr_handle_explosive_explode`, when `net_Find` fails but the peer's CSE exists
**and is either `m_bOnline` or a runtime mint (`m_tSpawnID == -1`)**: queue
`{XrrDeferred, section, initiator, pos, normal}` and drain it from the peer tick with
`xrr_drain_deferred` (`xrr_item_facts.h:58-90`), applying once the object is up and its
section still matches. Deadline 600 frames, the value the item-pin drain uses
(`xrr_item_facts_peer.cpp:89`). The section comes from the peer's own CSE, so the message
is unchanged.

The two arms are the two ways a copy can be on its way:

- `add_online` sets `m_bOnline` synchronously (`alife_switch_manager.cpp:53`), so an
  online CSE with no `CObject` is a copy being born;
- a join-bulk copy is created offline and onlined 120 frames past precache
  (`xrr_item_facts_peer.cpp:184-216`, `:252-262`); every peer copy is a `spawn_item`
  mint, so its spawn id is −1.

An offline all.spawn CSE, or none, stays a silent drop as today: that is a barrel far
from the peer, and queueing those would log a loud drop for every distant host explosion.

**(d) Replay through `CExplosive::OnEvent`.** `xrr_force_explode_object`
(`ExplosiveItem.cpp:135-144`) calls `SetInitiator` / `ExplodeParams` / `Explode`
directly, skipping two things only `OnEvent` does (`Explosive.cpp:639-655`): the
`flExploding` double-detonation guard, and `m_fExplodeDuration = m_fExplodeDurationMax`.
That member has no initializer (`Explosive.h:120`), so the replay's `UpdateCL` reads an
indeterminate duration — all.spawn barrels on peers have this defect today. Build the
vanilla packet (initiator, pos, normal) and call `explosive->CExplosive::OnEvent(P,
GE_GRENADE_EXPLODE)` under `s_peer_explosion_in_progress`; `xrr_on_explosive_exploded`
is host-gated and stays inert.

### 4.3 What stays as it is

- A replayed explosion returns before the camera effector (`Explosive.cpp:454` vs
  `:488-498`): no camera shake on the peer. Existing, cosmetic.
- An explosive respawned from the spawn registry carries a real spawn id
  (`alife_simulator_base.cpp:196-214`) and is still treated as all.spawn. Whether
  Anomaly ever does that for explosives was not determined.
- The mod's direct `particles_object` / `sound_object` effects (Prometheus vanishing in
  X-18 and X-16, the Garbage flesh kill) remain host-local; recorded in
  `project-nta-house-of-horrors`.

## 5. Landing order

1. **Fix 0** — standalone; nothing depends on the mod.
2. **1a** — fixes the crash; needs nothing else for that.
3. **1b** — after 0 and 1a.
4. **Fix 2** — independent of the rest.
5. **Fix 3** — independent; 1a's finale explosions become visible on peers with it.

Each is its own commit; 1a is the only mod patch. The stale-tombstone fix (§3.3) is a
separate follow-up.

## 6. Gates (GAMMA, host + 1 peer)

| # | Fix | Do | Expect |
| --- | --- | --- | --- |
| G0 | 0 | Peer shoots any stalker whose before-hit listener gives an info (the G4 shot is one) | `has_alife_info` on the host sees it; a host `actor_on_info_callback` listener fires for it; peers get it once |
| G1 | 1a | Peer shoots Prometheus before the finale | no CTD; ~2 s later the peer dies for real (game over, not the wounded crawl); host untouched until the peer asks to load. Then: with `xrr_allow_peer_save_load` on the host rewinds to its last save; with it off the peer stays dead |
| G2 | 1a | Host shoots Prometheus before the finale, peer nearby | host burns and dies for real, as solo; after the reload the gauss finale still works. With fix 2: the peer sees the fire zone at the host's feet |
| G2b | 1a | G2 in soulslike mode | host respawns; a second early shot is punished again; the gauss finale still works |
| G3 | 1a | Peer kills a quest Sin stalker and an endgame poltergeist | no CTD on the peer (guards replaced by the spawn wrap); one `[srm] refused host-owned` line per Sin stalker death |
| G4 | 0 + 1b | Peer head-shots Prometheus with the gauss after the finale info, then wait 15 s | Prometheus released on both; the host is not burned by the stage-25 timer; task reaches stage 26; no `peer weapon … unresolved` line |
| G5 | 1b | Peer shoots an unprovoked invulnerable neutral stalker | matches the host's own shot at the same NPC |
| G6 | 2 | Reach the endgame start with the peer present | peer log has `[worldseed] delta applied` per zone and no `mutation gave up`; the ring burns the peer |
| G7 | 2 | Reach stage 25 so the mod despawns the ring | peer's ring is released (`STATIC_RELEASED: n/n applied`) |
| G8 | 2 | Peer joins while the ring is up | host's `[worldseed] seed -> peer` census lists `zone_zhar_tlf`; joiner has the ring |
| G9 | 3 | Host kills a quest Sin stalker near the peer | peer sees and hears one explosion; takes blast damage once; no grenade model left behind |
| G10 | 3 | Peer shoots an all.spawn barrel | still explodes on both; light fades normally |
| G11 | 3 | Plant a mine (host, then peer) and trigger it | unchanged |
| G12 | all | Solo, no session | unchanged behaviour in the same quest beats |
| G13 | 3 | Each player drops and picks up a lootable explosive (powder can, jerrycan); a peer joins with one on the ground | the other machine sees it appear, move owner and vanish; the joiner has it and keeps it past `JoinExplosivesAuth`; no duplicate |
| G14 | 2 | Host at stage 23/24 leaves the level and returns with the peer | peer logs `[worldseed] delta applied` for the re-spawned ring |
| G15 | 3 | Host wears Dragon's Eye (Perk-Based Artefacts) and gets an explosive kill near the peer; then the peer does | the peer sees both explosions. Before Fix 3 the host's own was invisible to the peer, which only took the blast (observed 2026-10-02, `xrr_peer_hit_scale.md` §13) |

Archive both logs before relaunching after any gate run.

## 7. Decisions (settled 2026-10-02)

- **D1 — revenge.** Keep the quest as designed: whoever shoots Prometheus before the
  finale dies for real, and the game is reloaded. The patch kills with
  `db.actor:kill`, bypassing the wounded state (§2.5). **Reopened for the peer arm by
  the second review:** a peer's real death rewinds the whole party to the host's last
  save, or strands the peer when peer save-load is off. **Confirmed 2026-10-02: real
  death for the peer too**, that cost accepted.
- **D2 — fix 1b on GAMMA.** Yes: a peer's hit behaves as the host's, including the
  ability to damage engine-invulnerable neutral stalkers through Ballistics Overhaul.
  Prometheus himself is not exposed (`invincible_mult = 0`).
- **D3 — fix 0's shape.** The intent chosen was "the avatar uses the host player's info
  set, for writes and reads". Rev 4 delivers it by overriding `TransferInfo` and `HasInfo`
  on the avatar instead of binding its registry: same result for the set, plus the
  host's info callbacks fire, and no engine file changes (§2.4).
- The offline-release forget (§3.3 item 2) rides the fix-2 commit; the stale-tombstone
  fix does not.

## 8. First gate run (GAMMA, host + 1 peer, 2026-10-02)

Logs: `xrr-logs\2026-10-02_living-fire-gates_gamma`. All five fixes in one build.

| Gate | Result | Evidence |
| --- | --- | --- |
| G1 | pass | in-game; peer log: no Lua error, death 2.2 s after the shot. The fire sound played |
| G2 | pass, by log | host died to the revenge; its `zone_zhar` reached the peer as a seed delta |
| G4 | pass | in-game; `_killed_gg` sent and received once, stage 25 → 26, no host death |
| G6 | pass | in-game; 50 `delta applied`, the 50 held mutations applied after their zones |
| G7 | pass, by log | 50 × `STATIC_RELEASED: 1/1 applied` |
| G9, G15 | pass | in-game; every runtime explosive spawned on the peer, no deferred drop |

Not run: G0 standalone, G2b, G3 (four poltergeist deaths logged the expected `[srm]`
line), G5, G8, G10–G14.

Found in the run:

- **`ITEM_STATE` precedes `ITEM_SPAWN` for a runtime explosive** (14 of 15). The mod's
  server-entity write queues the parts resync, which now broadcasts for a world-channel
  member 100–250 ms before the host's net spawn; the peer refuses it with one `[diag]`
  line. Nothing is lost — the spawn carries the same blob. A resync that skips
  not-yet-announced items would silence it.
- **Saved explosive items reach a joiner.** The host's save held five
  `immediate_fiery_explosion` and two `explo_metalcan_powder` that load online and do not
  detonate; they now ride the join's world-item list. Whether they show as loose grenade
  models was not checked.
- Prometheus's hover pose, the quest's PDA messages and its weather effect did not reach
  a peer. None is in this design's scope; each was a general gap, fixed the same day
  and seen working in a second run (logs `xrr-logs\2026-10-02_living-fire-run2_pda-weather-pose_gamma`):
  - *Pose* — a looping script animation is sent once, and that was before the mirror
    existed. The mirror spawn record now carries the front of the host's
    script-animation queue, and an add that outruns its mirror is held in the queued
    spawn (proto 116). Changed after this run and tested in-game separately: the add edge
    flags a looped clip, and the peer keeps it per mirror and applies it at every
    spawn of that mirror's object, so a mirror that was offline for the edge gets it too.
  - *PDA messages* — news from a host-only task status functor, mostly deferred to time
    events. `check_task` runs in the news share scope and a timer armed inside one fires
    inside one (`features/xrr_news_broadcast_policy.md`).
  - *Weather effect* — a raw `level.set_weather_fx` from that functor. The two FX
    bindings relay a started effect on `WEATHER_SYNC`; the quest's earthquake is
    relayed by `xrr_patch_nta`.
