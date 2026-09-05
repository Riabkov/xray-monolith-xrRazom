# Vanilla-substitution audit — 2026-09-05

Where xrRazom intercepts a vanilla function and **computes its own answer instead of
calling the original**, and whether git history justifies the divergence.

**Audited:** 19 core Lua files, ~9,600 lines, at `develop` `d00de3513`.
**Method:** 9 parallel scan agents (find + git archaeology), then an adversarial refuter
per bucket instructed to default to *refuted* under uncertainty. Every candidate had to
name a concrete input where vanilla and ours disagree; every one had to quote the
introducing commit's stated reason or record "no stated rationale".
**Originals** resolved from both `D:\Playground\anomaly_unpacked\scripts` (base) and the
flattened MO2 merge at `$XrrGammaPeerRoot` (what actually runs), read in full.

**No code was changed. This is an inventory.**

## Why this audit exists

`xr_combat_ignore.is_enemy`. We wrapped it and, for peer avatars, skipped the vanilla body
and returned `obj:relation(enemy) >= 2`. Vanilla is a *permissive filter* — it ends
`return true` and uses relation only to record `st.enemy_id`. The substitution inverted
the semantics, so a neutral peer answered "not an enemy" to every caller. It shipped, and
it took a four-run instrumented A/B to find. That is the class this audit hunts.

## Verdict

| Bucket | Count |
| --- | ---: |
| Sites examined | 38 |
| **Unjustified, survived refutation** | **19** — 7 high, 11 medium, 1 low |
| Justified, with a residual worth knowing | 6 |
| Refuted (claim did not survive) | 15 |

## What this audit does NOT cover

Stated so this document is not mistaken for full coverage:

- **Peer-side suppression** — `= NOP`, `= RETURN_TRUE`, `= RETURN_FALSE`, empty-body
  overrides where the host owns the simulation and replicates the result. That is the
  sanctioned pattern, not the defect class. `xrr_patch_client.script` alone holds ~166
  such sites, none of them examined here.
- **Mod-specific patches** — excluded by instruction. Roughly 25 `xrr_patch_*` files
  targeting named third-party mods were not in any bucket.
- **C++** — Lua only.
- Per-bucket scope caveats are in the workflow journal; the recurring one is that the
  flattened GAMMA root carries only the MO2 loose-file merge, so symbols that live solely
  in base `.db0` were read from the unpacked tree instead.

---

## High severity (7)

### `_G.alife_release` — `xrr_core.script:160`
Vanilla (`_g.script:2196`) reads the section's `class` and, for classes in
`_ALIFE_UNREGISTER` (outfits, detectors, torches, PDAs, eatables, attachments), fires
`server_entity_on_unregister` before dispatching. Ours is a hand-written copy that never
reads `class` and never fires the callback — and it is a file-scope `_G.` assignment, so
it wins on **host, peer and single-player alike**.
**Disagreeing input:** `item_parts.script:406` releases an outfit on disassembly. Vanilla
fires the callback, and its consumers prune id-keyed tables — `axr_main:383`
(`m_data.se_object`/`game_object`, `story_objects.unregister`), `item_device:393`,
`item_exo_device`, `zz_item_artefact`, `guaranteed_loot`, `item_radio`,
`grok_stashes_on_corpses` — **including our own `xrr_item_mdata.script:223`**, whose
comment says a stale signature "would silently suppress the next voice". None of it runs.
**History:** `29fe1a508`; the hook was already absent at the earliest revision in this
repo. No stated rationale.

### `bind_campfire.campfire_go_on` — `xrr_patch_activatables.script:60`
Vanilla's first parameter is the **used item**, and its last statement is
`utils_item.discharge(obj)` — the only consumer of a `[matches]`, which is a `:booster`
with `remove_after_use = false`. Ours reinterprets the parameter as the **campfire** and
drops the discharge. The discharge was moved into our replacement of
`actor_on_item_use`, but that replacement is dead on the inventory path: `axr_main`
keys intercepts on the *function object* captured when `bind_campfire.on_game_start` ran,
which is long before `xrr_patch_activatables.apply()`.
**Disagreeing input:** use `matches` from the inventory near an unlit campfire.
(1) The match is never consumed — infinite matches, **on the host too**, a pure
single-player break. (2) On a peer, `SendInteract` carries the *matches* id, so the host's
`get_campfire()` returns nil and the campfire stays dark for everyone else.
**History:** `c812e1c0a`. No stated rationale for dropping the discharge or repurposing
the parameter.

### `smart_terrain.se_smart_terrain:update` — `xrr_patch_client.script:684`
Full body replacement keeping only `dist_to_actor` + `nearest_to_actor_smart`, then
`self.disabled = true`. Vanilla also fires
`actor_on_interaction("smarts", self, name)` within 50 m, plus `smart_terrain_on_update`,
`check_smart_faction` and the campfire sweep.
**Disagreeing input:** on a peer, walk within 50 m of any online smart. Two base
consumers never fire — `game_statistics.actor_on_interaction:412` (so
`actor_visited_smarts` stays permanently empty) and `game_fast_travel:126`. This is worse
than a missing unlock: `update_travel_markers` **removes** every `fast_travel` spot and
re-adds it only when `has_actor_visited_smart` is true, and it runs on
`actor_on_first_update` and `on_game_load`.
**History:** `29fe1a508` (pre-history stub); `b2e0aaa18` reviewed it and restored the
actor-local bookkeeping — but the callback send was not part of that restoration.

### Peer binder `self.loaded = false` — `xrr_patch_client.script:293`, `:301`
Both wraps delegate, but force `self.loaded = false` on exactly the update where
`xr_logic.initialize_obj` consults it, so every save-loaded physics object and restrictor
on a peer re-initialises from fresh custom data instead of its saved logic section.
**Disagreeing input:** a peer loads an autosave (peers do load autosaves) where a
restrictor had advanced past its default — e.g. `bar_arena_triger` at
`sr_idle@wait_finish`. Vanilla resumes; ours restarts the machine at the LTX default.
The same file then hand-compensates for exactly this in the arena block (lines 154–280) —
a per-location patch for a global side effect this wrap creates.
**History:** `c812e1c0a` states the reason — the peer's new-game flow loads the level
twice — but the force is unconditional and also hits ordinary save loads.
**Verdict `unclear`:** the stated reason is real; the scope is wider than the reason.

### `dialogs_lostzone.set_degtyarev_taskforce_squad_as_companion` — `xrr_patch_companions.script:76`
Vanilla ignores both dialog speakers and recruits a squad by **story id**, via
`add_special_squad` (non-dismissible, non-teleportable flags). Ours aliases the symbol to
the generic `__companion_add` forwarder, which targets the NPC the peer is *talking to*
and recruits it as an ordinary companion.
**Disagreeing input:** `dialogs_lostzone_oa.xml` phrase id=4 carries **both**
`set_stalker_living_legend_as_companion` and `set_degtyarev_taskforce_squad_as_companion`
on the same phrase. After aliasing both are the same zero-arg closure, so a peer sends
`__companion_add` twice for one speaker and the taskforce squad is never recruited. The
host running the identical phrase recruits two different squads.
**History:** `94d985fe8` explains the delegation channel but says nothing about aliasing
the story-squad entry points onto it.

### `local_nap_dream` — `xrr_patch_weather.script:89`
Reproduces GAMMA's `ui_sleep_dialog.dream_callback` minus `level.change_game_time`
(deliberate — host owns the clock) **and minus `get_immersive_sleep_hours`** (not
deliberate: it was written against base Anomaly, which has no such line). That function is
not pure — it calls `set_rest_per_hour(980/1120/1400)`, rolls early wakeup, and shows the
"Slept for N hours" message.
**Disagreeing input:** a peer joins an 8-hour sleep with no bag. Host credits
`in_hour = 980` → 7840 off the sleepiness bar; peer keeps the module default 750 → 6000.
Gap 1840 per sleep, compounding; 5200 with bag + bedspread. Independently, the host's
early-wakeup roll can cut hours (8→5) while the peer still credits 8.
**History:** `38ea95662` / `f0b755355`. No stated rationale for dropping
`get_immersive_sleep_hours` — the reference body predates it.

### `REWARD_CAPTURE.give_items` / `.give_item` — `xrr_patch_quest_story_effects.script:124`, `:123`
Vanilla `give_items` creates items on **the NPC that owns the logic**, never on the actor.
Our capture treats the section list as an actor reward and broadcasts it; the peer's
`OnQuestReward` creates it on `db.actor`.
**Disagreeing input:** `val_smart_terrain_1_2_hidden_threat_logic.ltx:74` —
`%=give_items(sl_ht_pda_isg_leader)%` in an `on_info` condlist. Vanilla puts the ISG-leader
PDA on the NPC to be looted from its corpse; the peer gets a duplicate directly in
inventory and can satisfy the Hidden Threat objective without reaching the NPC.
**History:** `b7023694a` explains re-broadcasting the reward subset; no rationale for
classifying NPC-targeted effects as actor rewards.

---

## Medium severity (11)

| Site | Vanilla vs ours | Rationale in history? |
| --- | --- | --- |
| `REWARD_CAPTURE.reward_item` / `.reward_random_item` — `quest_story_effects:117` | Host gets the item at 70–90% condition (and 1..max uses); peer always gets 100% / full | Covers re-broadcast, silent on the randomisation |
| `REWARD_CAPTURE.give_letter` — `:125` | Captures run *after* the original regardless of which branch it took, so every early return inside a vanilla effect is invisible to the peer. Three consecutive Barmen tasks each `give_letter(recipe_cooking_1)`: host unlocks once, peer receives three copies | Silent on the unlock gate |
| `REWARD_CAPTURE.inc_faction_goodwill_to_actor` — `:139` | Vanilla also moves enemy/allied factions; peer gets only the primary delta, so the peer's faction web drifts friendlier over a campaign | Silent on the side-effect half. **`unclear`** — needs a design call on whether peers share the host's exact standings |
| `xr_effects.reward_random_money` fetch-pay mute — `:348` | The mute is justified (double-pay is real); the substituted amount is not vanilla's — `calc_fetch_money` pays unfactored total vs vanilla's `× 0.4–0.6`, overpaying ~1.7–2.5× on artefact fetch turn-ins | Explains the mute, not the amount |
| `_G.alife_create_item` local-actor branch — `client:375` | `item_prop_table` cond fields ignored: `ui_mutant_loot` hands the host a part at 30–70%, the peer at 100% | Declares a limit for `t.ammo` only, and asserts cond "rides vanilla's post-processor" — false on this path |
| `dialogs_lostzone.set_stalker_living_legend_as_companion`, `dialogs_agr_u.set_speaker_as_companion` — `companions:74`, `:79` | Special non-dismissible squad becomes an ordinary dismissible companion | Silent on the dropped flags |
| `can_peer_talk_eval` — `meet:556` | Re-implements `process_npc_usability`; a squad-commander looting a corpse is talkable for the host, refused for the peer | `65b51f5ae` added a partial mod-deference hatch; the corpse/help-wounded branch is not covered |
| `eva_evaluate` — `meet:258` | Delegates only when `meet_sync_active()` is false — i.e. never in a session. Host equips `af_star_phantom`; solo the NPCs ignore him, hosting they resume reacting — the artefact silently stops working when a peer joins | Explains the any-player widening, not the wrapper bypass |
| `pda.coc_rankings_set_description` — `pda:383` | Avatar renders `st_rank_weak`/`st_rank_strong` instead of the stalker rank table. `XrrAvatarAwareCall` — introduced in the *same commit* — would fix it; a missed call site, not a required deviation | Explains the client-object reads, not the rank table |
| `wrap_task_functors` peer `"target"` — `task_guards:95` | Host clearing a target sends `task_mid == 0`, the peer deletes its entry, and the fallback then answers the stale `tsk.current_target` — indistinguishable from a transient gap, so the map spot survives on a target the host says is gone | Explains the lock against per-tick re-resolution, not the cleared-target case |
| `host_help_medkit` — `wounded:25` | Peer loses a medkit and it vanishes; vanilla transfers it to the NPC (lootable/tradeable). The sibling `host_help_bandage:49` *does* re-create the item — the tell is the asymmetry inside one file | Explains the delegation, not the omission |

## Low (1)

**`pa_ensure_assets` / `pa_hit` / `pa_light_dim`** — `xrr_patch_anomalies.script:365`.
Copied `bind_anomaly_field` pulse-light constants have drifted: solo renders the strike at
`lanim_brightness` 0.015 / 80 m, a session at 0.2 / 100 m. Cosmetic. The file's own header
says "keep them in sync"; reading them off `bind_anomaly_field` at `apply()` time would
make the copy self-maintaining.

---

## Justified, with a residual (6)

Divergence required and the stated reason still holds — but each carries something worth
knowing:

- **`task_manager.CRandomTask:task_fail`** (`client:589`) — intended and current.
- **`xr_effects.bar_arena_teleport_2`** (`common:651`) — the whole-box scoop genuinely
  cannot work with two depositors; the residual is that entry and exit are gated
  differently.
- **`item_tent.itm_tent_bag_func`** (`common:814`) — spot removal must precede the
  release for the stash seam to fire, and the peer never populates `spawned_tents`.
- **`patched_actor_has_weapon`** (`meet:407`) — a strapped peer weapon reads false;
  required, not a defect.
- **`pulse_update_wrapper`** (`anomalies:511`) — without it N co-located players each roll
  and each broadcast, giving N× vanilla strike density. Trade-off named in the commit.
- **`xr_conditions.distance_to_barrier`** (`task_guards:260`) — vanilla's single-actor
  measurement deadlocks the quest in co-op; documented and verified in-game.

## Refuted (15)

Recorded so they are not re-raised. Refuted for unreachability, a misread of vanilla, or a
rationale the scanner missed: `_G.get_speaker`, `CRandomTask:give_task`,
`xr_conditions.actor_has_item`, `actor_has_item_count`, `spy_task_target_functor`,
`ignore_enemy_by_overrides`, `bind_stalker_ext.anabiotic_callback`,
`pda.coc_rankings_can_show`, `coc_rankings_set_name`, `consume_fetch_pay_mute`,
`_G.alife_create` / `_extract_pos`, `_G.alife_object`, `xr_effects.jup_b219_restore_gate`.

Two of these — `get_speaker` and `give_task` — initially appeared as survivors because the
workflow's post-processing matched refuter verdicts by exact symbol string and the
refuters paraphrased. Corrected by substring matching; the counts above are the corrected
ones.

## Addendum — found by hand, outside the audit's scope

**`xr_combat_ignore.is_enemy` is owned by two of our own files.**
`xrr_patch_common.script:358` installs an avatar-aware wrapper; `xrr_patch_client.script:839`
then sets the same field to `RETURN_FALSE`. `xrr_callbacks.on_game_start` runs
`xrr_patch_common.apply()` before `xrr_patch_client.apply()`, so **on a peer the wrapper is
dead** — every `is_enemy` question answers false, including the one inside
`xr_danger.is_danger`.

The `RETURN_FALSE` is peer-side suppression, which this audit excludes by scope, so no
scanner would have reported it. What makes it worth recording is the *interaction*: a
substitution in one file silently shadowed by a suppression in another, with no comment in
either naming the other. Any reasoning about `is_enemy` behaviour on a peer that reads only
`xrr_patch_common` is wrong.

Worth a follow-up sweep the same way: which other symbols does `xrr_patch_client` overwrite
that `xrr_patch_common` had already wrapped?

## Reading note

Severity is "how quietly can this change behaviour", not "how often". Three of the seven
high findings (`alife_release`, `campfire_go_on`, and the `give_items` inversion) change
**single-player or host** behaviour, not just peer behaviour — the `_G.` assignments and
un-gated wrappers are live outside a session.

The pattern across the unjustified set is consistent: the divergence was a side effect of
solving a narrower problem, and the commit message documents the narrower problem only.
Nothing here was written carelessly; the gap is between what each change *needed* to do
and how wide it was applied.
