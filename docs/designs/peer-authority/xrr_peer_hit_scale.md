# Peer-owned hit perks — damage factors and the death half

Status: **implemented, both halves; first GAMMA run 2026-10-02 (host + 1 peer).** Seen working:
§11 checks 1–5 and 9, a peer's Dragon's Eye one-shots and corpse explosions, `pba:bleed`
accepted by the host. Not shown: 6, 7, 11, 12. Two faults from that run are fixed in §13 and
not yet re-run. Where the code departs from the text below: §13. The design was rev 3, reviewed, review folded in (§12).
Rev 1 covered the damage half only. Rev 2 added the death half (§6) and forwards Thistle's bleed
instead of excluding it (§5); both ride the existing use-intent seam. Rev 3 folds in an independent
review: the lethal hit is identified from the hit echo, rolls are recorded as values, the corpse
verb checks the killer.
Origin: GAMMA triage of Perk-Based Artefacts (`docs/gamma/mods/perk_based_artefacts.md` §4a). It
closes the gap `xrr_peer_hit_callback_seam.md` Answers §2 recorded as "do not solve here".

§1–§12 are code reading; what was observed in-game is in the status line and §13.

## 1. The gap

A peer's shot runs the before-hit chain twice: on the peer against a copy (`raise_before_hit`),
and on the host for real, under the peer's identity. A consumer whose effect depends on state only
the peer has — its belt, its skill levels, its dice — runs on the peer, where the result is
discarded, and is declined on the host, where it would read the host's state. So it lands nowhere.

Two consumers in the current GAMMA profile are in that class (of 20 registered before-hit
consumers):

| Consumer | Peer-only state | Host today |
| --- | --- | --- |
| `perk_based_artefacts` hit perks (Dragon's Eye, Claw, Spike, Thistle, Miser's Skull, Beacon) | belt, stacks, rolls, Lucifer condition | declined by `xrr_patch_pba` |
| `haru_skills.creature_on_before_hit` melee multiplier | strength level | declined by `xrr_patch_skills` |

The effects split three ways, and each travels differently:

| Effect | Who owns it | Carrier |
| --- | --- | --- |
| damage factor on the hit | the host applies, the peer decides | trailer on `PEER_NPC_HIT` (§2–§4) |
| world consequence — spawned loot, an explosion, a damage-over-time on the NPC | the host | a `WORLD_USE_INTENT` verb (§5, §6) |
| hitter feedback — heal, speed, teleport, Lucifer condition, sounds | the peer | nothing; it already runs locally |

## 2. Damage factors — the mechanism

The peer already computes the right answer; only the *result* has to travel. Each consumer reports
the factor it applied, the factor rides the hit, and the same consumer's host-side decline point
applies it instead of returning.

```
peer:  raise_before_hit → [consumer runs on the copy] → patch measures power after/before
                                                       → declares (key, factor)
       PEER_NPC_HIT = netid, target, XrrHitWire, n × (key, factor)
host:  target->Hit() → chain under peer identity → [consumer's decline point]
                                                 → power *= factor for its own key
```

**Why per-consumer factors, not one number.** The host has two damage pipelines. For a stalker,
GBO throws the incoming power away, recomputes it from weapon stats, and applies it itself with
`set_health_ex` (`grok_bo.script:879-932`); a factor has to land *inside* that, at the point GBO
calls the perks. For a monster the incoming power survives to the engine. One combined factor
applied at one site is wrong for one pipeline or the other, and two consumers each applying a
combined factor would apply it twice. A factor per consumer, re-applied at that consumer's own
position in the chain, has no ordering problem and reproduces single player exactly — including
where single player gives nothing (§7).

**Why measured inside the consumer.** A ratio taken around the whole `raise_before_hit` is
meaningless for a GBO stalker: the chain ends with `shit.power = 0.0001`.

## 3. Wire

`PEER_NPC_HIT` gains a trailer after the `XrrHitWire`:

```
u8  n                    -- 0 for almost every hit
n × { u32 key; f32 factor }
```

- `key` is `crc32` of the consumer's string key (`"pba"`, `"haru_skills"`), hashed in C++ on both
  sides.
- At most 4 entries; a fifth is dropped with one log line.
- **Not** a field of `XrrHitWire`: heli, destroyable, `PEER_ACTOR_HIT`, `NPC_HIT_PEER` and the echo
  share that struct, and the echo must keep re-serialising the hit unchanged.
- Payload change to an existing message: `XRR_PROTOCOL_VERSION` 114 → 115. No new slot.
- A non-finite or negative factor is dropped on receipt. No upper cap — Dragon's Eye sets power to
  1000, a factor in the thousands. A factor of 0 is a consumer zeroing the hit, and is honoured.

The death half and the bleed add **nothing** to the wire: `WORLD_USE_INTENT` already carries them.

## 4. C++ (`net/xrr_rpc_npc_hit.cpp`, `net/xrr_net_script.cpp`)

No engine-file edits.

- **Peer, `xrr_on_mirror_hit`:** a stack-local factor buffer is made current for the duration of
  `raise_before_hit` (the previous one restored after, so a nested raise cannot clobber it), then
  written after the wire.
- **Host, `xrr_handle_peer_npc_hit`:** the trailer is read with the wire, before the early returns.
  The buffer is current only across `target->Hit(&hit)`.
- **Lua surface**, two methods on `XrrPlayers()`:
  - `DeclareHitScale(key, factor)` — records into the current peer buffer; a no-op when none is
    current, which is every hit that is not a peer's own mirror hit.
  - `RelayedHitScale(key)` — the factor for `key` in the current host buffer, `1.0` otherwise.

Neither is on a per-frame path: the host calls `RelayedHitScale` only inside the branch it already
takes for a peer's hit, the peer calls `DeclareHitScale` once per hit and only when the factor is
not 1.

## 5. Lua — the before-hit half

The same wrap that declines on the host gains a peer branch. Roles come from the plain globals
(`XrrSessionActive`, `XrrHosting`), not a facade call.

**`xrr_patch_pba`** — in the `process_artefacts` wrap, for the two creature before-hit tables
(`artefact_on_npc_before_hit_functions`, `artefact_on_monster_before_hit_functions`; arguments are
`victim, s_hit, bone_id`):

- peer: read `s_hit.power`, run `orig`, read it again, `DeclareHitScale("pba", after / before)`
  when `before > 0` and it changed. Also record per victim for §6, as values read after `orig`:
  `hit_type[id] = s_hit.type`, `de_roll[id] = af_dragon_eye.dice_roll`,
  `claw_roll[id] = af_kogot.dice_roll`, and `seen_at[id] = time_global()`.
- host under a peer's identity: `s_hit.power = s_hit.power * RelayedHitScale("pba")`, then return
  as now. Every other table stays declined.

**`xrr_patch_skills`** — the same two branches around `haru_skills.creature_on_before_hit`, key
`"haru_skills"`. The XP half already lands on the peer.

**Thistle's bleed — verb `pba:bleed`.** Thistle halves the hit and, on a proc, bleeds the target
from a timed effect via `npc:change_health`. The halving travels as part of the `"pba"` factor; the
bleed is a health write on a mirror, refused on the peer, so it is forwarded:

- peer: wrap `artefact_props.af_repei.on_before_hit` to raise a flag for the call, and
  `momopate_pba_tweaks.s_event` to swallow the timed effect scheduled while the flag is up.
  (momopate holds `add_simple_timed_effect` by value in that module global and calls it by name,
  so the global is the hook; wrapping PBA's field would do nothing. Without momopate the patch
  logs and leaves Thistle out of the factor by restoring `s_hit.power` after its entry runs.) A
  swallowed effect means the proc fired; send
  `xrr_use_intent.request{ verb = "pba:bleed", obj_id = npc:id(), args = "<per-cycle amount>|<seconds>" }`.
  The amount is the mod's one line, `s_hit.power * (-g_bleed[count] * 0.75)`, read off the mod's
  own table; the duration is its `effect_time`.
- host: `perk_based_artefacts.add_simple_timed_effect(seconds, function() … npc:change_health(amount) end)`
  on the real NPC, the same 10 Hz loop the mod runs. The amount is clamped to a drain and the
  duration capped. The closure re-resolves the NPC by id each cycle; it may go offline or be
  released mid-effect.
- Swallowing the local effect also stops the peer logging one refused health write per cycle.

**A third consumer** follows the pattern: wrap the mod's player-owned multiplier, measure on the
peer, apply on the host at the same call site, under its own key. Experience Framework's NPC
Leveling (not in this profile) would be the next.

## 6. The death half

### 6a. Trigger — the peer raises its own death perks

In single player GBO raises the stalker death perks (`PBA_odc`) from inside its own health write.
On a peer that write is refused, so nothing raises them. The death itself does reach the peer:
`NPC_DIED` → `Die(local actor)` when this peer is the killer → the binder → `npc_on_death_callback`
with `who` = the local actor. (`PEER_NPC_KILLED` is the opposite direction — a peer reporting a
death to the host — and is not the trigger.)

- **Stalkers:** `xrr_patch_pba` registers an `npc_on_death_callback` listener, peer only,
  `who:id() == AC_ID`, and dispatches `artefact_on_npc_death_functions` itself. Installed only when
  `grok_bo.PBA_odc` exists; without GBO, PBA's own handler is live and this would raise twice.
- **Monsters:** PBA's own `monster_on_death_callback` already fires on a peer. Nothing to add.
- **Never raised:** a mirror that is offline or still queued when `NPC_DIED` arrives runs no
  `Die()`, so its death perks are skipped. Accepted.

**Which hit killed.** Single player raises death perks synchronously inside the killing hit, so
"last hit" is the killing hit. On a peer the death arrives a round trip later, and the mod's
globals have been overwritten by every later pellet, bullet or shot at another target. The replaced
bodies (6b) therefore ignore the arguments the dispatch hands them and read a per-victim record by
`npc:id()`:

- **the lethal bone, from the echo.** The host sends `PEER_NPC_HIT_ECHO` as soon as `Hit()`
  returns, while the death itself is a queued `GE_DIE` event that reaches `Die()` — and so
  `NPC_DIED` — later (`entity.cpp` `KillEntity`, `Entity.cpp` `OnEvent`). Hits after the lethal
  one land on a corpse and are not echoed. So the last echo a peer receives for a stalker *is* its
  lethal hit: a peer-side `npc_on_hit_callback` listener records `kill_bone[id] = bone_index`. The
  echo carries the raw bone; GBO's head group and Miser's Skull's `head_bones` are the same ids,
  14–19.
- **the rolls and hit type, from before-hit** (§5). Recorded as values, not as a pass/fail latch:
  Dragon's Eye's death gate compares the roll to `chance × count` while its before-hit gate
  divides by the pellet count, so a pellet can miss the one-shot and still explode the corpse.
  Claw's Lucifer roll is the same shape. Later hits on the same victim still overwrite these;
  see §10.

The record is cleared at that victim's death and expires 30 s after `seen_at`, since ids recycle
and the never-raised path would otherwise leak an entry.

### 6b. World effects — verb `pba:corpse`

Three perks have a world half, and they reduce to the same three primitives at the corpse:

| Perk | World half | Flags | Sections |
| --- | --- | --- | --- |
| Miser's Skull | `count × 3` money items, thrown upward | `FOUNTAIN` | picked from `af_skull_miser.money_items` |
| Dragon's Eye | spawn `ied_new_blow`, detonate, remove the corpse | `EXPLODE` | — |
| Claw | mutants: `count` meat chunks. Under Lucifer, on mutants *and* stalkers: the corpse removed, plus five more chunks for a mutant | `RELEASE` when Lucifer procs | from `af_kogot.monster_to_meat` |

The mod's bodies cannot be reused as they are: each dereferences the spawn result at once
(`money_item.id`, `explode_obj.id`) and then polls for the object from a time event. On a peer a
world spawn returns nil, and a stub id would leave those polls spinning. So, per the use-intent
seam's own rule (the host handler is the world half extracted, never the mod's function verbatim):

- **Peer:** `xrr_patch_pba` replaces the three entries (`artefact_on_npc_death_functions.af_skull_miser`,
  `artefact_props.af_dragon_eye.on_death`, `artefact_props.af_kogot.on_death`) with bodies that
  keep the mod's gate and hitter half — the head-bone test, the Lucifer bump, the Lucifer roll,
  local sound and particles — and *add to a pending request* instead of spawning. Outside a peer
  session they call the original. The death dispatch sends one request per death after all perks
  have run:
  `xrr_use_intent.request{ verb = "pba:corpse", obj_id = victim_id, state = flags, args = "sec|sec|…" }`.
- **Host:** resolve the victim by id; refuse unless it exists, is dead, **and was killed by the
  requester** — `db.storage[id].death_by_id`, which `xrr_patch_common`'s death dispatch already
  writes for an avatar killer, must equal the sender's avatar id. Without it any peer could
  detonate or remove any corpse and its loot. Then, in this order:
  spawn the sections around the corpse (`alife_create_item`, fountain force through the same
  poll-until-online-with-deadline shape `xrr_patch_model_dropper` uses); for `EXPLODE` spawn
  `ied_new_blow`, detonate it once online; for `EXPLODE` or `RELEASE` remove the corpse through
  `xrr_release_entity`.
- One request per death, so loot is always spawned before the corpse it is placed around is
  removed.
- **The verb cannot mint anything else:** a section must be in `money_items` or a value of
  `monster_to_meat`, and the count is capped.

What reaches the other machines is ordinary replicated state: the items as item facts, the blast
through `EXPLOSIVE_EXPLODE` (`ied_new_blow` is an `II_EXPLO`, which the send gate accepts), the
corpse through the release path.

### 6c. What comes for free

Beacon (teleport to the kill) and Sandstone (speed and heal on a kill) are entirely hitter
feedback. They never fired for a peer's stalker kill because nothing raised them; with 6a they do.

## 7. What this does and does not grant

- Rolls, stacks and cooldowns stay on the peer; the host's `af_dragon_eye.dice_roll` and Lucifer
  condition are never touched.
- Shotguns relay one hit per pellet, each with its own factor, as Dragon's Eye's per-pellet chance
  expects.
- **haru's melee multiplier on a stalker stays worth nothing, as in single player.** GBO registers
  first, applies the damage itself and leaves `0.0001`; haru then multiplies that. The factor is
  re-applied at the same position on the host, with the same result. (Dispatch order is read from
  `axr_main` — registration order over an alphabetical file list — not observed.)
- **The predicted peer crash closes.** Dragon's Eye's original `on_death` dereferences a nil spawn
  on a peer's monster kill (`perk_based_artefacts.md` §4c); 6b replaces that body.
- Gib particles and the kill sounds play on the killer's machine only.

## 8. Rollout

The two halves are independent on the wire, so they can ship separately:

1. **Death half, script-only** — 6a, the per-victim record, `pba:corpse`, the three peer bodies.
   No C++, no proto bump. Miser's Skull, Claw's meat, Beacon, Sandstone and Dragon's Eye's
   explosion work at once — the explosion's gate is the roll alone, so it fires on about
   `5 % × count` of kills whether or not the one-shot landed.
   **Ordering constraint:** 6a must not land without 6b — raising the original stalker death
   bodies on a peer is the nil deref.
2. **Damage half**, as two commits (a gap fix is never mixed with mod patches):
   - the trailer, the two `XrrPlayers()` methods, proto 115;
   - the measure/apply branches in `xrr_patch_pba` and `xrr_patch_skills`, and `pba:bleed`.
     Thistle's bleed ships here, not earlier: without the −50 % factor it would be a free buff.

## 9. Rejected

- **One combined factor pre-multiplied into the wire power in C++.** Lost on GBO stalkers, which
  discard incoming power.
- **Relaying the peer's mutated hit.** Doubles every world-owned mutation on the host (seam doc,
  Answers §2).
- **Sending the peer's belt and skills so the host evaluates.** The perks keep rolls, stacks and
  cooldowns in module-level singletons; evaluating a peer's belt on the host mixes two players'
  state. The same reason rules out running the mod's death bodies on the host with forced state.
- **Redirecting `alife_create_item` to a verb for the duration of the death dispatch.** The bodies
  poll the returned id (6b).
- **Declaring death intents in the hit trailer so the host raises them at the exact killing hit.**
  The host does know lethality as `Hit()` returns (health is applied synchronously), but the
  hitter half — Beacon, Sandstone, the Lucifer bump — has to run on the peer regardless, so the
  peer-side raise stays; and with the echo identifying the lethal hit (6a) the trailer would buy
  only exact rolls, at the cost of a second mechanism.
- **Carrying the lethal bone and hit type on `NPC_DIED`** (the reviewer's suggestion). Exact, but
  a payload change the echo makes unnecessary for the bone; revisit only if the roll staleness in
  §10 turns out to matter.

## 10. Accepted edges

- **The rolls are those of the peer's last hit on that victim, not necessarily the lethal one.**
  Under automatic fire or a shotgun spread, a pellet or bullet that reaches the still-standing
  mirror after the lethal hit re-rolls Dragon's Eye and Claw. The explosion then fires at the same
  rate but not always on the same kills as single player would pick. The bone is exact (6a).
- **The echo-before-death ordering is read from code, not observed.** It is also what the echo
  handler already relies on to park a lethal hit above zero health. If it does not hold, Miser's
  Skull falls back to the bone of the last hit the peer made on that victim.
- A mutant's lethal hit raises no hit callback from the echo, so its record has no lethal bone.
  No mutant death perk reads one.
- A consumer on the host that issues a second avatar-drafted hit from inside the relayed `Hit()`
  would read the same factor again. None is known in the enabled set.
- Factors are multiplicative. A consumer that *adds* a flat amount is approximated: the peer's
  ratio is taken against its own pre-perk power, which differs slightly from the host's.
- A before-hit *veto* by a player-owned consumer is not carried.
- A bleed kill is credited the way `change_health` credits it on the host, as in single player.

## 11. Check in-game first

Before building on it: **host wears Dragon's Eye with a peer nearby, and gets an explosive kill.**
That path — a host-side release of an online corpse plus a scripted detonation — is what 6b reuses,
and it has not been observed with peers present.

Step 1:

1. Peer wears Miser's Skull, host bare: a peer headshot kill on a stalker fountains money that both
   players see and can pick up; a body-shot kill does not.
2. Peer wears Claw: a melee mutant kill drops meat at the corpse on both machines.
3. Peer wears Beacon: a stalker kill teleports the peer, and the host sees the avatar move.
4. Peer wears Dragon's Eye: no crash on a mutant kill; now and then a kill explodes the corpse for
   both players and it is gone on both.
5. Host wears the perks, peer bare: the peer's kills produce nothing.
6. Peer log: for a stalker kill, the last echo-raised hit callback precedes the death callback
   (the ordering 6a rests on).
7. A second peer sends `pba:corpse` for a corpse it did not kill: refused.

Step 2:

8. Peer wears Dragon's Eye: now and then a shot one-shots a stalker or mutant.
9. Peer wears Claw: melee on a mutant scales by 1.1 per artefact; the heal still lands on the peer.
10. Peer wears Thistle: hits do half damage, and on a proc the target's health runs down for 3.5 s
    on both machines.
11. Peer with trained strength: melee on a mutant scales; on a stalker it does not (§7).
12. Hits with no factor: payload is one byte longer and behaviour is unchanged.

## 12. Review record — independent review of rev 2, 2026-10-01

Fable reviewer, adversarial charter (verify claims / attack each half / architecture fit /
completeness). Verdict: **sound with fixes**. The reviewer confirmed in source: both host apply
points are reachable under the identity swap; GBO's stub, its `0.0001` tail and the mirror health
refusal; the trailer leaves the echo unchanged; `ied_new_blow` replicates through
`EXPLOSIVE_EXPLODE`; the Thistle hook resolves by name; "6a not without 6b".

| # | Sev | Finding (compressed) | Disposition |
| --- | --- | --- | --- |
| R1 | MAJOR | §9 rejected trailer-carried death intents because "a monster's death is processed after `Hit()`"; the host knows lethality synchronously. Suggested carrying lethal bone + type on `NPC_DIED`. | **Half accepted.** Health and `KillEntity` are synchronous, but `Die()` is a queued `GE_DIE`, so the death callback and `NPC_DIED` do follow `Hit()`. That same fact overturns rev 2's own claim that the lethal echo is dropped: the echo precedes the death, and now carries the lethal bone (6a). §9 reworded; `NPC_DIED` payload change kept in reserve. |
| R2 | MAJOR | `pba:corpse` let any peer detonate or remove any dead NPC. | Fixed: requester must be the recorded killer (6b). |
| R3 | MINOR | Claw's Lucifer branch removes a *stalker's* corpse too; rev 2 listed Claw as mutants only. | Table and body scope corrected (6b). |
| R4 | MINOR | Rolls must be recorded as values: Dragon's Eye's death gate has no pellet divisor; Claw's roll was not recorded at all. | Fixed (§5, 6a). |
| R5 | MINOR | An offline mirror at `NPC_DIED` raises nothing and leaks the record; ids recycle. | Stated as accepted; record expires (6a). |
| R6 | MINOR | The Thistle hook is momopate-specific. | Stated, with the fallback (§5). |
| R7 | MINOR | Step 2 mixed a gap fix with mod patches. | Split into two commits (§8). |
| R8 | MINOR | Monsters' dispatch still passes PBA's own module locals; "both dispatches pass the record" was wrong. | Bodies read the record by id (6a). |
| R9 | NOTE | "Explosion is rare until step 2" was the wrong mechanism — the death gate is the roll alone. | §8 corrected; the explosion ships in step 1. |
| R10 | NOTE | `xrr_patch_skills` re-registers haru at a later index than vanilla. | No effect — every consumer involved is multiplicative; noted here only. |
| R11 | NOTE | The verbs are generic primitives under a mod prefix. | Kept: follows the seam's per-mod naming; rename if a second mod wants them. |
| R12 | NOTE | The bleed closure must re-resolve the NPC each cycle. | Added (§5). |
| R13 | NOTE | Unverified: a peer receiving `EXPLOSIVE_EXPLODE` before the IED's spawn has onlined drops it; `xrr_destroyed_add` consumers not traced. | **Open.** §11's host-side check covers it empirically; trace before step 1 ships. Traced at implementation — §13. |

## 13. Implementation notes — where the code departs from the text above

Code: `xrr_patch_pba.script`, `xrr_patch_skills.script`, `net/xrr_rpc_npc_hit.cpp`
(`HitScales`), `net/xrr_net_script.cpp`, proto 115. Syntax-checked only.

- **The IED is tagged `MarkPlantedExplosive` (6b).** "The send gate accepts it" was true of
  `EXPLOSIVE_EXPLODE` only: `xrr_item_rides_world_channel` excludes every untagged
  `CSE_ALifeItemExplosive`, so the spawn itself would never have reached a peer and the explode
  would have been dropped unresolved. Same precedent as `xrr_patch_mines`. The **host's own**
  Dragon's Eye kill runs the mod's body, whose IED is untagged: observed 2026-10-02, the peer
  took the blast's hit and saw no explosion. Not patched here — it is the general gap Fix 3 of
  `docs/designs/world/xrr_living_fire_fixes.md` closes (membership by `m_tSpawnID`, explode held
  until the object exists, which is also R13). Fix 3 is implemented: the tag, its binding and
  the call in `explode_corpse` are gone, and the IED is a member by its spawn id.
- **Thistle's health-bar refresh is re-resolved by id in a session.** The mod's `on_hit` effect
  holds the victim's game object for 3.5 s and calls `npc:alive()` on it; when the object is
  destroyed first it raises a Lua error (observed on a peer 2026-10-02, a `mirage_stalker`
  released at death). The mod has the same fault in single player; a mirror just goes more often.
- **R13, traced.** `xrr_handle_explosive_explode` returns silently when the id does not resolve,
  and the host detonates on the frame its IED onlines. A peer whose copy has not onlined by then
  sees no blast; the killer still gets the gib particles and sound. Not padded with a fuse. Open,
  observational.
- **No `FOUNTAIN` flag.** The host fountains whatever section is a money item; `state` carries
  `EXPLODE = 1`, `RELEASE = 2`.
- **`pba:corpse` is served once per corpse** (`db.storage[id].xrr_pba_served`): the killer check
  alone stays true for the corpse's lifetime and would let a replay farm the whitelist.
- **`pba:bleed` applies the relayed hit's invulnerability rule** — refused when the target is
  invulnerable and not the requester's enemy. `change_health` bypasses the gate at which the host
  drops that same peer's hit, and the peer's proc fires before the host's verdict. That rule is
  the only gate: a bleed is taken on the requester's word, not matched to a relayed hit, so a
  peer can bleed any NPC it could also have shot. Accepted.
- **The kill-bone listener ignores a non-numeric bone.** The motivator's death callback raises a
  synthetic hit callback (`"from_death_callback"`) just before `npc_on_death_callback`.
- **Base PBA's Sandstone is kept out of the `"pba"` factor.** Its before-hit scales the shot by
  0.7 and adds an elemental hit drafted by the victim, which never leaves a peer. Under GAMMA
  momopate replaces that body with a no-op, so this only matters without it.
- **Claw's Lucifer proc plays PBA's gib particles and sound on a peer**, not momopate's set.
- A poltergeist is released inside its own death callback with no `death_by_id`, so `pba:corpse`
  refuses it. Nothing to place loot around anyway.
- Found in review, not fixed here: `WORLD_USE_INTENT` carries `obj_id` as a `u32` and
  `level.object_by_id` truncates it, so `65536` aliases the host's actor for any verb handler.
  These two handlers bound the id themselves; the seam should.
