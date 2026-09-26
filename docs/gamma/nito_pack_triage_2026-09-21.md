# Nito's GAMMA additive-fixes collection — audit of the audit (written 2026-09-21)

Triage of an 18-package third-party compatibility collection:
`D:\Playground\Nito patches\XRR-GAMMA_Latest_Additive_Fixes_Collection_2026-09-20`
(~6000 lines of Lua, 27 `.script` files, 18 MO2-ready mods, plus a 577-mod
compatibility tracker and copies of our modding guide and Lua API).

Question answered here: which diagnoses are right, what can be imported as-is,
and what has to be adapted first. **Read-only audit — nothing was imported.**

## 0. Baseline — effectively current, despite the odd commit

Their stated baseline `e41dab0fe` is a **`develop-mt`** commit (2026-09-16) and is
**not** an ancestor of `develop` HEAD `500ea9e40`. It does not matter:

- `git merge-base e41dab0fe HEAD` = `c0878e475`.
- `git diff c0878e475..HEAD -- xrRazom/gamedata/ gamedata/` is **empty**.
- The only change to `net/xrr_net_script.cpp` in that range is one internal line
  (`SendStatIncrementAll` now routes through `xrr_pda_send_stat_increment` with
  target 0).

The 27 intervening commits are the wire-shape refactor plus the stomp/gravi-wave
fixes, all below the Lua seam. **The mod-facing surface they built against is our
current surface**, so no verdict below is a staleness artefact.

## 1. What their method gets right

Verified independently, not taken from their `VALIDATION.md`:

- **No intra-pack `gamedata` path collisions**, and **no collision with our
  shipped `gamedata`** (checked against both `xrRazom/gamedata/` and repo-root
  `gamedata/`). Both claims hold.
- **All 27 scripts parse.** They validated with a *Lua 5.4* parser, which is the
  wrong runtime; re-run under LuaJIT (`luajit -bl`), 0 failures. Right answer,
  wrong method.
- **Zero install-time `XrrIsHosted()` bugs across 18 packages.** They read
  `HOOK_SURFACE.md`'s session-gating contract and gate at call time, with one
  install gate correctly on `XrrWillHost()`.
- **No wire slots minted.** 15 uses of `xrr_script_event.send` — the sanctioned
  mod relay — and no new `XrrMsgType` rows.
- API surface used is narrow (7 facade methods) and, with one exception (§4.5),
  each exists on the facade they call it on.

## 2. What their method gets wrong, systematically

**They audited our documentation, not our C++.** Four of the six redesign verdicts
below trace to a Lua workaround built on top of a mechanism we already ship one
layer down. Their bundled copies of `docs/modding_guide.md` (33 923 B) and
`docs/lua_api.md` (46 746 B) are older and shorter than the repo's (54 868 /
50 548 B).

**Their mocked tests are actively misleading**, and the pattern is worth naming
because their READMEs lead with the pass counts:

- `05`'s suite asserted `SendPdaStashReveal` arguments against a mock built from
  their own script — which is exactly how a call on the wrong facade passed thirty
  assertions (§4.5).
- `07/tests/test_v030_contract.py` is substring searches over its own source
  (`'local PREFIX = "HG3"' in script`). It asserts the file says what the author
  typed, and its final line always prints N/N because any failure raises first.
- `14`/`15` have real unit tests, but against hand-written engine doubles that
  encode the assumptions that turned out wrong — one double makes the footstep
  callback work by fiat (§4.14), and none models the gain clamp (§3.6).
- Every `run()`/`test()` aborts its file on first failure, so "24/24" means
  "reached the end", never a partial score.
- The runners load Lua 5.4 via `ctypes.util.find_library("lua5.4")`, which returns
  `None` on Windows — as shipped the harnesses cannot run on this machine.

**Package 15 redistributes third-party audio.** 35 re-encoded mono `.ogg` files
(~1.54 MB) derived from `Voiced Actor` (DesmanMetzger), `G.A.M.M.A. Voiced Actor`
and `Voiced Actor Refined` (SaloEater), while the collection README states the
packages bridge gaps "without redistributing or editing their source packages".
The technical reason is real (OpenAL ignores positional attenuation on stereo
buffers), but a derivative re-encode is still redistribution and no license grant
is cited. This blocks import regardless of merit, and is a problem for the
external package too. Alternatives: reference the installed bank by path and
accept non-positional playback for stereo; or ship a converter the user runs
against their own files.

## 3. Defects in **our** code and docs that this audit surfaced

The most valuable output of the pack. Each verified against source here.

### 3.1 Dead-mirror hole in the peer release gate

`host_owns()` at `src/xrGame/xrRazom/sync/xrr_entity_release.cpp:105` tests
`xrr_is_mirror_npc(u16(se->ID))`, which goes false the moment the mirror dies
(`mirror/xrr_mirror_registry.h:175-182`). `xrr_is_mirror_or_corpse` exists and is
documented for precisely this question — *"stays true after the mirror dies — ask
this when the question is does xrRazom own this entity's contents, not is it
alive"* (`core/xrr_engine_bridge.h:27-29`).

So a peer-side raw `alife():release` on a host NPC's **corpse** is not blocked.
Autolooter does exactly that (`z_auto_looter.script:411`). The comment block above
`host_owns` enumerates what is deliberately uncovered (host-dropped ground items,
helicopters) and does not mention corpses, so this reads as an oversight.

**Fix:** one word. Own commit; independent of any import.

### 3.2 The ownership class is two-thirds closed, and the open third is undocumented

| Half | Status |
| --- | --- |
| Peer **releases** a host-owned entity | Closed (B4) — `xrr_core.script:202`, `alife_simulator_script.cpp:661`, `script_game_object3.cpp:2079`. One hole: §3.1. |
| Peer **creates** into a host-owned parent | Closed — see §3.3. |
| Peer **mutates** a host-owned item in place | **Open and undocumented.** |

`set_condition` on a container item *is* voiced to the host
(`net/xrr_item_intent_send.cpp:733-751`), but `ammo_set_count`
(`script_game_object_script3.cpp:491`), `force_unload_magazine`
(`script_game_object_inventory_owner.cpp:409`, whose only xrRazom hook is the
host-side broadcast) and direct `se_load_var(id, nil, "parts")` edits are not.
Three separate packages (03, 04, 18) are circling this. It deserves a row beside
`SUPPORT_STATUS.md` Follow-up #1.

### 3.3 `SUPPORT_STATUS.md` Follow-up finding #1 is stale

It states there is no gate on peer-side `alife():create` / `alife_create_item`.
There is, and has been since `d69010e45` (2026-07-12), two months before that file
was last touched:

- `src/xrGame/alife_simulator_script.cpp:618-658` — `xrr_gated_create`,
  `xrr_gated_spawn_item` (unconditional), `_spawn_item2/3`, `_spawn_ammo` and
  `_register`, the last four gated unless `id_parent == 0`.
- Armed for the whole peer session at `xrRazom/gamedata/scripts/xrr_patch_client.script:392`
  (`XrrNet():SetClientCreateGate(true)`), with a cleanup hook.
- Predicate `xrr_client_alife_create_blocked`,
  `src/xrGame/xrRazom/mirror/xrr_mirror_registry.cpp:433` — inert off-peer,
  bypassed only inside the peer-chain window.

`_G.alife_create` (`xrr_core.script:165`) carries no guard of its own because it
does not need one: it calls `alife():create`, gated one layer below in C++.

Two rows lean on the stale claim and need re-verifying: **G_FLAT's Individualy
Recruitable Companions** (NEEDS VERIFICATION, `:110`) and **56- Phantoms at low psy
health** (UNSUPPORTED rationale, `:76`).

The correct framing for packages 09 and 10 is therefore **not** "an ungated peer
mint" but "the peer spawn is already refused safely; what is lost is the mod's
*effect*". A blocking gate can never make such a mod work — only fail safely.

### 3.4 `SUPPORT_STATUS.md:214` is wrong

The Ashot/Yar row clears the money reward because "`dialogs.relocate_money` is
generically wrapped in `xrr_patch_common`". It is not:

- `xrr_patch_common.script:142` wraps **`news_manager.relocate_money`** — news
  suppression only (`patch_relocate_news_local_only`).
- The only money capture is `dialogs.relocate_money_to_actor` at `:402-412`, armed
  exclusively inside the Bar-arena reward functions.
- `dialogs.relocate_money` — what the mod's `reward_exact_money` actually calls —
  is wrapped nowhere.

No double-pay hazard from adding a capture; the row is simply wrong.

### 3.5 Mirror NPCs carry no squad identity

`xrr_mirror_spawn.cpp:155` spawns with `a->spawn_item(section, pos, lvid, gvid,
u16(-1), true, adopt)`; `group_id` is never assigned anywhere under `mirror/`, so
it stays at its default. `PendingMirrorSpawn` carries no squad field
(`xrr_mirror_registry.h:71-101`), and `xrr_squad_sync` gives the peer a POD
`PeerSquad` record plus an inert beacon CSE, never a `CSE_ALifeOnlineOfflineGroup`
under the host's squad id.

Consequence: `get_object_squad(mirror)` is nil on a peer. This silently breaks any
mod that asks a mirror about its squad — and it settles two packages at once
(§4.9, §4.16). Worth filing as a structural gap.

### 3.6 Our own guitar track cap

`xrr_patch_activatables.script:115` uses `math.random(28)` while
`G.A.M.M.A. More guitar tracks` ships `guitar_1..38.ogg`. Ours, not theirs, and
independent of any import. The harmonica twin at `:124-132` needs the same look.

~~Ours.~~ **Corrected 2026-09-23: GAMMA's own, and not a bug to fix here.** More
guitar tracks ships sound files only. Nothing in the merge plays past 28: vanilla
`itms_manager.use_guitar` is `math.random(28)`, and so is Guitar Animation's
`play_guitar`, which is what `guitar_a` actually runs in GAMMA. Tracks 29-38 are
unreachable in single-player GAMMA too. Harmonica is 5 everywhere, with no extra
tracks shipped. Raising our cap would make co-op play songs that single-player
never does, which is a content change and not a sync fix. The adaptation in §4.6
plays whatever the mod picks.

### 3.7 Engine facts that decide three of their packages

**Sound gain is clamped to 1.0, after attenuation.**
`src/xrSound/SoundRender_Emitter_FSM.cpp:383` builds
`smooth_volume = base_volume * volume_att * psSoundVEffects * psSoundVFactor *
occluder * fade` — distance attenuation is folded in *here* — and
`src/xrSound/SoundRender_TargetA.cpp:184-185` then does
`float _gain = m_pEmitter->smooth_volume; clamp(_gain, EPS_S, 1.f);` before
`alSourcef(AL_GAIN, …)`. `CScriptSound::SetVolume` (`script_sound_inline.h:109`)
does **not** clamp and `snd.volume` reads the stored value back, so a Lua
"readback check" reports a number the mixer never uses.

Two consequences for packages 13/14/15, all of which request up to 10×:
their master sliders are inert from roughly 10 % upward, and — worse — a 10×
request cancels 3D distance falloff until attenuation drops the product below 1.0.

**The engine already plays a positional footstep for a peer avatar.**
`src/xrGame/step_manager.cpp:199` gates the `_G.CActor__FootstepCallback` path on
`object->ID() == 0`; the `else` branch at `:215-219`, taken by every non-ID-0
object, calls `m_step_sound.play_next(...)` **unconditionally** and only then fires
`object->FootStepCallback(...)`. `[xrr_avatar]:actor` inherits `LegsCount` /
`step_params`, and `CActor::UpdateCL` drives the step manager.

Across all 577 GAMMA mods, exactly two override `_g.script` (`Log spam remover`,
`No logs`) and both carry a byte-identical pass-through `CActor__FootstepCallback`
body. Nothing in the live profile touches the dispatch.

## 4. Per-package verdicts

| # | Package | Diagnosis | Import verdict |
| --- | --- | --- | --- |
| 01 | AI-Minimal v1.7.4 | Partly correct | Redesign; import 7 rewrite rows |
| 02 | Ashot-Yar v0.1.0 | **Correct** | Rewrite (~60 % cut) |
| 03 | Ammo Converter v0.1.0 | Partly correct | **Reject** |
| 04 | Autolooter v0.2.0 | **Correct** | Redesign → two C++ fixes |
| 05 | GSO Corpse Stash v0.1.0 | **Correct** | Redesign (never fired as shipped) |
| 06 | Guitar Sync v0.1.1 | Partly correct | Redesign to ~50 lines |
| 07 | Held Glowstick v0.3.0 | Partly correct | **Import 12 config lines**; light → C++ |
| 08 | Hideout Radio v0.2.0 | **Correct** | **Import after small fixes** |
| 09 | Recruitable Companions v0.1.0 | Premise obsolete | Reference only |
| 10 | Item Drop Model Relay v0.1.0 | **Correct** | **Reject** |
| 11 | Killing Friends Goodwill v0.1.0 | **Correct** | Redesign → one rewrite row |
| 12 | Optional Script Guards v0.2.0 | Partly correct | **Reject** (out of scope) |
| 13 | Remote Exo Servos v0.1.1 | Symptom right, mechanism wrong | **Reject** |
| 14 | Remote Footsteps v1.6.0 | Probably a non-problem | Keep external, pending A/B |
| 15 | Remote Player Voices v1.0.1 | **Correct**, relay is right here | Keep external, minus audio |
| 16 | Scrunkly Guide Job v0.1.0 | **Wrong**; fails its own install guard in GAMMA (477 unlocalizer) | **Reject** |
| 17 | Stealth Kill Detection v0.1.0 | Partly correct | Reject → 3-row rewrite ltx + two patches (peer gate, stat routing) |
| 18 | WPO Shared-Owner Guard v0.1.0 | Partly correct | Import after small fixes |

### 4.1 AI-Minimal v1.7.4

Corpse literal **correct**: `G.A.M.M.A. AI Rework\...\xr_danger.script:629` and
`:642` hold literal `killer:id() == 0`, which no identity swap can rebind.

Hit literal **correct, right module**: the live one is
`schemes_ai_gamma.script:38` (`npc_on_hit_callback`), body `who:id() == AC_ID` at
`:43`. `xr_danger.script`'s copy is inside a `--[[ ]]--` block with its
registration commented out, and Useful Idiots stubs it anyway.

Hearing branch **effectively dead**: `xr_danger.script:149` gates on
`s_type == "WPN_hit"`, and `SOUND_TYPE_WEAPON_BULLET_HIT` has only readers in the
engine, no play site. Gunfire is `WPN_shoot`, which the branch does not list.

Stealth memory/mark keying **correct**: `visual_memory_manager.script:121` wipes
the observer's whole per-target table per sighting; `:257`/`:263` mark by observer
only; `:130` reads a blanket `marked[npc:id()]`; `actor_marked` leaks the previous
target's bonus. Real bugs with no equivalent anywhere in our tree — **the genuinely
valuable part of the package.**

All nine `from_N` strings match exactly once at the declared namespaces, no `to_N`
adds a line, and the one `;`-bearing value survives `Xr_ini.cpp`'s comment
stripping because it sits between quotes. Unlocalizer entries are valid except
`socfg_debugx`, which exists in no shipped `visual_memory_manager` variant.

Blocking defects:

- **Double-wrap.** Our `xrr_patch_stealth.script` already wraps
  `visual_memory_manager.get_visible_value` at `on_game_start`; theirs wraps it
  again at `actor_on_first_update`, producing a nested identity swap on the
  hottest AI path. Their README does not mention ours.
- `gammp_patch_stealth.script:122` returns `0` unconditionally on any peer —
  blanket disabling of the stealth formula, undocumented.
- The stealth transport is `XrrPlayers():SetPeerVar` at **10 Hz**, and PEER_VAR is
  a *persistence* store (`player/xrr_peer_db.cpp:416`, save sidecar v11), not a
  telemetry channel. Five of its seven fields need no transport at all: `weight`,
  `camo`, `jacket` are readable host-side from the avatar's real inventory;
  `stance` is already on the wire as `PLAYER_STATE`'s trailing `mstate`
  (`player/xrr_peer_avatar.cpp:145`, read for crouch at `:684`); `shots` is already
  `ACTOR_SHOTS`.
- `to_6` rewrites `db.actor:get_total_weight()` into a call on their own module, so
  the ltx installed without the script indexes a nil.
- Per-call closure and string allocation in `get_visible_value` and in the AI
  wrappers; no reads of `XrrSessionActive` / `XrrPeerCount` anywhere.

**Aligned shape:** their 150-line AI script collapses to **three ltx rows** — their
two corpse rows plus `[schemes_ai_gamma] "who:id() == AC_ID"` →
`"XrrIsPlayerId(who:id())"`. Import the five `visual_memory_manager` keying rows.
Rebuild the stealth inputs on host-side avatar reads plus two small C++ accessors
(avatar `mstate`, shot recency). Reject the hearing wrapper and its `from_3`.

**Imported 2026-09-22** as `configs/xrr_rewrites/xrr_gamma_ai.ltx` — all eight
rows, both scripts and both unlocalizers rejected (a source rewrite runs
pre-compile and needs no local exposed). Verified by modelling
`xrr_script_rewrite.cpp` + `Xr_ini.cpp`'s quote-aware comment stripping against
the live files: every `from_N` matches exactly once, line counts hold, all three
rewritten files re-parse under LuaJIT, and the `marked` write sites and read site
agree on the key encoding. Untested in-game. Two corrections to the above:

- **The live `visual_memory_manager.script` is `290- Atmospherics Shaders
  Weathers and Reshade`, not Stealth Overhaul's copy** — resolved by hashing the
  flattened MO2 merge (`$XrrGammaPeerRoot`) against each candidate rather than
  reasoning about modlist order. It does not change the verdict: all five sites
  are byte-identical in all three shipped variants, and the simulation applies
  cleanly to each, so a merge-order change cannot strand the rows. Worth using
  the flatten for every "which copy wins" question from here on.
- **The corpse rows are reachable only through an undocumented dependency.**
  `killer` resolves as `db.storage[death_by_id].object`, and `bind_avatar` is a
  deliberate no-op — so the sole writer of `db.storage` for a peer avatar is the
  **helicopter-target poll** in `xrr_callbacks.script`, on a 1.5 s cadence. The
  chain otherwise holds end to end: `Entity.cpp:299` records an avatar killer
  with no class filter, `patch_motivator_death_dispatch` writes `death_time` /
  `death_by_id`, and Useful Idiots' own corpse branch in `is_danger` passes
  because `evaluator_danger:evaluate` runs under the proxy-`IsStalker` swap and
  `character_community` is patched for avatars. A paired comment now sits at the
  heli site naming this second consumer.

Two of their `to_N` values were changed rather than imported verbatim, both on
`get_visible_value`, which runs per NPC per target per think: `XrrIsHosted()` →
the plain `XrrHosting` global (theirs is a luabind crossing), and the pair key
from `npc:id() .. ':' .. who:id()` to `npc:id() * 65536 + who:id()` — ids are
`u16` (`alife_space.h:39`), so the composite is exact and allocation-free, and
`marked` is never iterated, sized or saved. Their `marked[new] = marked[old] or
true` also left the read side on the stale key; the `from` now spans the whole
assignment so both halves move together.

### 4.2 Ashot-Yar v0.1.0

Both halves correct. `aysd.script:62` advances `tsk.stage` inside a `<text>`
functor, so only the machine owning the talk UI moves it; and
`xr_effects.reward_exact_money` (`aysd.script:135`) is in neither
`SUPPRESS_ON_PEER` nor `REWARD_CAPTURE`
(`xrr_patch_quest_story_effects.script:13-39`, `:91-140`). See §3.4 — our tracker
row said otherwise and was wrong.

The item half *is* already covered: `reward_random_item` is in both tables, and the
host sets `_G.xrr_completing_task_id` for fail/cancel too
(`xrr_patch_quests.script:971`), so the tier item drains through
`xrr_quest_reward.broadcast_fail`.

Their host-side broadcast half is redundant: `xrr_patch_quests.script:834-892`
already wraps `CGeneralTask:check_task` and calls `broadcast_task` on a
stage/target change. Their `broadcast_host_task`, `authoritative_target` and the
`current_target` commit re-implement it, and their explicit
`news_manager.send_task(..., "updated", ...)` duplicates the pop vanilla
`check_task` already fires.

**Aligned shape, two commits:** (a) one `SUPPRESS_ON_PEER` row plus one
`REWARD_CAPTURE` row for `reward_exact_money` — that replaces their whole
money-capture wrapper with the nested guard and fail-open handling we already
have; (b) `xrr_patch_aysd.script` holding only the dialog wrap and the
`xrr_use_intent` verb, with `host_advance` ending at `tsk.stage = current + 1`.
285 → ~90 lines.

**Imported 2026-09-22**, both halves, 285 → 88 lines plus two table rows.
In-game result: **the money half works, the stage bridge is correct but
currently unreachable** — and what blocks it is ours, not the mod's.

- Money: verified. `peer-suppress 43/45` at boot, and a peer's cancel paid
  `money=1742 items=[freedom_patch]` through the normal quest-reward channel.
- Stage: the host side behaved exactly as designed — `[xrRazom][aysd] stage
  0 -> 1`, `broadcast_task … stage=1`, peer `OnPlayerTask … stage=1` 11 ms
  later, and a second request correctly refused as *"npc 19856 is not the
  stage-1 receiver"*. The peer's stage tracked the host all session (1,1,2,3,4).
- What fails is the mod's **dialog precondition**, which needs a story id the
  peer no longer has. See the new Follow-up on mirror story identity: a mirror
  respawn logs *"Story Objects | Multiple objects trying to use same story_id"*
  and `story_objects.register` then returns without binding, so
  `get_object_story_id(mirror)` is nil for the rest of the session. Three
  refusals in one session, each matching a transition to `sid: nil`.

Two corrections to the reasoning above, both found by testing:

- The claim that `check_task`'s stage diff carries an out-of-band advance is
  **half wrong**. `prev_stage` is sampled at the top of the tick, so a write
  made between ticks is already in it — the log shows `stage 1->1`. The
  broadcast fires anyway because the **target** changes (the mod's task_target
  functor reads the new parity), and `check_task` diffs target as well as
  stage. It works, but for a reason worth writing down: a stage advance whose
  target does not move would not broadcast.
- Nito's `broadcast_host_task` was therefore not simply redundant — it was
  belt-and-braces against exactly that case. Cut here on purpose, with the
  target-diff dependency recorded instead.

### 4.3 Ammo Converter v0.1.0

The "stale full-file implementation" is **GAMMA mod 205 itself** — the only
`item_weapon.script` among all installed mods, and it reverts the base fix in
`move()` (base resolves by id inside the time event; 205 captures live userdata).
That much is substantiated.

But the damage model is wrong in two places and short in one: the *release* is
already refused by our own gate (the log line their README quotes is
`xrr_core.script:211` firing), the *clone* cannot happen (`create_ammo` gated on
`id_parent != 0` since 2026-08-26), and the only genuinely uncovered harm is
`ammo_set_count` on a host-owned box — §3.2.

Reject for three independent reasons:

- It is a **balance mod** (`_bad`/`_verybad` ammo → pristine) wearing a
  compatibility label.
- It instructs users to disable a GAMMA mod, and both it and 205 are
  **script-only**, so the HELLO config fingerprint (CRC32 over merged `pSettings`)
  cannot catch a host/peer mismatch. They hand-shake cleanly and then diverge on
  every ammo pickup.
- `:78` treats only `released == false` as failure, but `_G.alife_release` returns
  *nil* when there is no server object (`xrr_core.script:181-185`) — that path
  falls through and creates the replacement anyway, duplicating.

### 4.4 Autolooter v0.2.0

Best-founded claim in the pack: `z_auto_looter.script:154-165` calls
`force_unload_magazine` / `mag_support.eject_mag` **directly**, not through
`ui_inventory.UIInventory.Action_Unload`, which is the only unload path we wrap
(`xrr_patch_client.script:452-461`). `ForceUnloadMagazine` has no peer gate.

Its corpse delete (`:412`, raw `sim:release`) is what exposed §3.1.

Its item delete (`:420-427`) is already refused today; their replacement converts
a refusal into a host-executed delete, which is feature restoration, not a safety
fix. They correctly left disassembly and `transfer_item` alone — both already
routed.

Defects:

- **The headline corpse delete is a guaranteed no-op.** They send
  `DESPAWN_REQUEST` for a dead stalker and the host refuses every creature clsid
  (`xrr_net_server.script:176-179`). None of their live tests were run.
- It turns `DESPAWN_REQUEST` — minted for "peer consumes an NPC-trader-owned
  crafting ingredient" — into an unvalidated bulk channel, one reliable message
  per leftover item per corpse.
- `:144-156` drops the magazine branch entirely, so with Mags Redux active
  mag-carrying weapons are left loaded.
- `:158-186` duplicates package 18's field-strip guard, more crudely (suppresses
  all strips rather than testing ownership), and captures 18's wrapper because
  `zzzzz…` sorts after `zzz…`.

**Aligned shape, two structural commits:** (1) §3.1's one-word corpse fix;
(2) gate `CScriptGameObject::ForceUnloadMagazine` on a peer for a container-held
weapon — refuse, or route through the existing `xrr_send_container_unload`, which
already takes `(cont_id, wpn_id)` and self-validates. That removes their entire
`wrapped_unload` **and** covers WPO's two direct calls, with no Lua. Then, if the
delete feature is still wanted, ~40 lines rather than 215.

Credit where due: their `IsItemIntentPending` wait loop is the one place in the
three item packages where the architecture is used exactly right — Autolooter's
`transfer_item` really is marked in flight (`xrr_container_sync.cpp:202` → `:255`).

**Re-verified 2026-09-22 against source before adapting. What held, what did not:**

Held: the unload claim (`ForceUnloadMagazine` at
`script_game_object_inventory_owner.cpp:409` runs `UnloadMagazine` unconditionally
and only *then* calls the host-side broadcast hook — no peer arm); the corpse-delete
no-op (`IsStalker(nil, cls)` at `xrr_net_server.script:176-179` refuses a dead
stalker too); disassembly and `transfer_item` really are routed — Autolooter reaches
`item_parts.func_disassembly`, which our wrap replaces *above* WPO's own
`item_parts.disassembly_weapon` override, so the WPO copy at
`zzzz_arti_jamming_repairs.script:274` is never reached on a peer; the in-flight
credit (`xrr_route_transfer_item` marks exactly the into-my-own-actor case that
`handle_loot`'s `transfer_item` takes).

- ~~It captures 18's wrapper because `zzzzz…` sorts after `zzz…`.~~ **Right effect,
  wrong mechanism.** `wrapped_strip` reads `zzzz_arti_jamming_repairs.act_fieldstrip`
  *inside the wrapper*, at call time — load order is irrelevant, it would capture 18's
  wrapper whichever way the two sorted. The swap is also restored immediately after
  `original_strip` returns, so the cost is redundancy and the loss of 18's user-facing
  tip, not a broken guard.
- The Mags Redux branch is a **latent** gap, not a live one. Neither `wuut_mags` nor
  `magazines.script` is in the flattened GAMMA merge; the `207-` variants sit in the
  mod pool disabled. `mag_support.using_mags()` is false in the default profile, so the
  `force_unload_magazine` arm is the only live one. If a user enables Mags Redux,
  `magazines.eject_magazine` is a Lua-side mutation no C++ thunk gate reaches.
- **"Covers WPO's two direct calls" is narrower than it sounds, and 04 is not safe
  without 18.** The gate covers the *unload sub-step* of `act_fieldstrip`
  (`zzzz_arti_jamming_repairs.script:870`) and `try_replace_part`
  (`arti_jamming.script:1124`); the strip itself continues. `remove_part` (`:897`)
  does `alife_create(part, …, db.actor:id(), …)` + `alife():register` — parent is the
  peer's OWN actor, so the create gate passes it — while `item_parts.set_parts_con`
  rewrites the parts blob on a weapon the host owns (the `se_load_var(id,nil,"parts")`
  write SUPPORT_STATUS still lists as open). On a peer, field-stripping a corpse-held
  weapon therefore **mints real parts into the peer's inventory while the host keeps
  the weapon intact** — a straight dupe, untouched by the unload gate. Autolooter with
  `strip_weapon ~= none` is unsafe on a peer until package 18's ownership guard (or a
  structural equivalent) is in.
- `force_unload_magazine` has **17 call sites** in the flattened GAMMA merge and
  `unload_magazine` another 10+ — the actor-inventory ones exempt by construction,
  the container ones (Autolooter, WPO field-strip, WPO part replace) not. That count
  is the argument for the C++ gate over per-mod Lua wrappers: general gap, not
  mod-specific.

**Rejected 2026-09-23; the unload gate is the salvage.** `xrr_route_weapon_unload`
routes both script unload thunks on a peer for a host-owned weapon through the
existing `xrr_send_container_unload`. That covers the inventory UI too, so our own
Lua `Action_Unload` wrap is deleted. Verified in-game: manual unload from a box and
a corpse, own-inventory and host unloads unchanged, Autolooter unload and strip.
Their `wrapped_unload` is subsumed and `wrapped_strip` is §4.18's job. Their
`wrapped_delete` is not imported: restoring Autolooter's delete-leftovers feature
first needs its `delete_*` MCM keys host-authored (`xrr_mcm_authority.script`),
then the delete routed.

**Delete restored 2026-09-23 as `xrr_patch_autolooter.script`.** The four
`delete_*` keys are host-authored. The peer sends one `autolooter:delete`
use-intent per container, with no item list, and the host runs Autolooter's own
delete with its own config. The mod's corpse branch is re-stated on the host arm
only so that it closes the host's window just when that window is looting the
body. No wait loop: the TAKE batch and the request share the reliable channel,
and the takes flush frames earlier. Verified in-game, including a mid-session
host MCM change reaching the peer's next autoloot.

### 4.5 GSO Corpse Stash Relay v0.1.0

Diagnosis correct: `grok_stashes_on_corpses.script:23-29` calls
`treasure_manager.create_random_stash` on `npc_on_use`, and we NOP that on peers
(`xrr_patch_client.script:520-522`). Mod 62 wins the load-order fight over mod 60,
so they targeted the right copy. Reusing the existing `PDA_STASH_REVEAL` slot
rather than minting one is the right instinct.

**Blocker: the relay has never fired.** `:52-57` calls
`XrrAlife():SendPdaStashReveal`. That method is registered on **`XrrPdaType`**
(`xrr_net_script.cpp:1342`); the `XrrAlifeType` block spans `:1267-1296` and ends
at `SendRfBind`. Their own bundled API doc lists it under `XrrPda()` — the mocked
test asserted against a mock built from their script, not from the C++.

The failure mode is worse than the bug: `:50` already called `set_random_stash`,
which writes `caches[id]` and adds the map spot without spawning, and
`try_spawn_treasure` is NOPed on the peer — so the player walks to a marked,
permanently empty stash.

Even with the facade fixed, the box is chosen by the peer's own `math.random`
(`get_random_stash`, `:40`) against the peer's `caches` table, and the host
silently rejects any box it has already used. The PDA path gets away with this
because its box id comes from the message, not a local roll.

**Aligned shape:** the peer sends the trigger plus its level name; the **host**
runs `get_random_stash` + `set_random_stash`, and the marker reaches every peer
through the existing `MAP_SPOT_DELTA` / `STASH_ADD` broadcast. 107 → ~35 lines.
Whether that is a new mode on `PDA_STASH_REVEAL` or an `xrr_use_intent` verb
should be stated out loud before coding, per the protocol-generalisation rule.

Also worth keeping: their callback re-wiring at `:88-90` is the textbook handling
of the registered-by-value trap.

**Re-verified 2026-09-23.** Every claim above held except provenance:
~~Mod 62 wins the load-order fight over mod 60.~~ **Neither wins.** Hashing the
flattened merge against every `mods\*\gamedata\scripts` candidate shows the copy
that ships is **G.A.M.M.A. Rare Stashes Balance**, for both
`grok_stashes_on_corpses.script` and `treasure_manager.script`. Mods 60 and 62 each
hash differently. All three define the same `npc_on_use`, so the target was right
by luck. The peer NOP now sits at `xrr_patch_client.script:506-508`.

**Adapted 2026-09-23 as `xrr_patch_gso.script`**, an `xrr_use_intent` verb
rather than a new `PDA_STASH_REVEAL` mode: this is a mod feature, not a class of
wire traffic. The peer sends the body as `gso:corpse_stash`. The host calls the
mod's own `npc_on_use` on its copy, so the once-per-corpse table, the chance, the
stash pick from the host's `caches`, the content and the marker all come from
host state. The marker and the "coordinates received" news reach everyone
(accepted). The rare-stash roll reads and resets the host actor's
`toolkit_reward_count`. It installs at file scope, so the mod's own pass-2
`RegisterScriptCallback` registers the wrapper and no re-wiring is needed.
107 → 38 lines. Verified in-game with the host's chance temporarily at 1.0: the
peer's check reached the host, which sent `STASH_ADD` for the picked box, and the
peer got the news. A repeat request for the same body 50 ms later produced
nothing. Not yet seen: a peer following the marker to a filled box.

### 4.6 Guitar Sync v0.1.1

Bypass claim correct: `mod_system_guitar_anim.ltx` sets
`![guitar_a] use1_action_functor = guitar_anim.play_guitar_anim`, so our
`itms_manager.use_guitar` replacement (`xrr_patch_activatables.script:114-122`) is
unreachable under GAMMA. **They missed half the class** — the same ltx redirects
`![harmonica_a]`, so our `use_harmonica` wrapper is dead too and their package does
not cover it.

Track-count claim correct, and it is our bug too — §3.6.

The 255 claim is **wrong and their fix cannot execute**: `game.stop_hud_motion` is
bound to `void StopHudMotion()`, zero parameters (`level_script.cpp:1605`), so
`stop_hud_motion(2)` is a luabind no-matching-overload error their own pcall
swallows. The real cause is that the engine already self-stopped the anim
(`player_hud.cpp:1340` resets `script_anim_part` to `u8(-1)`) and GAMMA's
`restore()` calls stop again 3 s after a ~2.4 s holster motion, hitting the
`part > 2` warning at `:1509`. Cosmetic log line, no functional effect.

The admitted "delay after selecting Play Guitar" is GAMMA's own draw chain, not the
network: a 1 s `CreateTimeEvent`, then a holster clip plus 3.075 s more — a
≥4.08 s floor, extended while `can_play_anim()` is false. Their hook sits after
the whole delay, so the broadcast is correctly aligned; nothing they added can
shorten it.

Other defects: the claimed interrupt recovery only arms *after* playback starts, so
it misses the realistic interrupt (movekeys locked, `hud_fov 0.55` stranded);
`discover_tracks` never calls `file_list_close` and dereferences a null
`FS_file_list` if `sounds\music\` is absent; ~120 lines are per-play telemetry.

**Aligned shape:** one `xrr_patch_guitar_anim.script`, ~50 lines, replacing
`guitar_anim.play_guitar` and `harmonica_anim.play_harmonica`, calling back into
the mod's own `holster_guitar` instead of re-implementing it. Plus §3.6 in our own
patch.

**Re-verified 2026-09-23.** The claims above hold, with two additions. First,
their LTX also redirects `![guitar_b]` (Guitar Position Fix's lootable guitar),
which GAMMA leaves on `itms_manager.use_guitar`: our wrapper already broadcast
that one, so their override replaced a working path with an equivalent of their
own. Second, the §3.6 premise is
wrong (see there). Current behaviour was confirmed in-game before building:
`guitar_a` and `harmonica_a` were heard only by their player, and `guitar_b`
reached the other side.

**Adapted as `xrr_patch_guitar_anim.script`** (30 lines, no DLTX, so no HELLO
fingerprint change). It wraps the mod's play steps, not the whole chain. For
that one synchronous call, `sound_object` is swapped to capture the track the mod
picked. It is restored under `pcall`, and the usual `SendPeerAnimLoopItem`
follows as the song starts. The mod stays the only source of track choice,
animation, holster and restore. The draw delay and the stranded-movekeys
interrupt are the mod's own single-player behaviour and are left alone.

### 4.7 Held Glowstick Observer v0.3.0

Missing light **correct** — `AttachLight` appears nowhere in `src/xrGame/xrRazom/`
or `xrRazom/gamedata/`. A remote held glowstick is a dark mesh. Real gap, and
general: it affects every light-emitting handheld, not four glowstick sections.

Placement **already solved by us**: `mirror/xrr_mirror_detector.cpp:44-79` attaches
the active detector's OGF to `bip01_l_hand` and reads
`xrr_hand_offset_pos` / `xrr_hand_offset_rot` from the item section. Only the
offset rows were missing — and theirs are verbatim copies of the pair already in
`mod_system_xrr_attachments.ltx:23-50`.

"Native attachment light" **wrong**: nothing in this codebase or in GAMMA ever
calls `attach_light` on an attachment named `xrr_detector` — that name is minted
only by our own `xrr_mirror_detector.cpp:47`. 30 lines plus the `verified_att`
plumbing are unreachable by construction.

The 619-line `HG3` protocol re-derives a fact the observer already has:
`PLAYER_EQUIPPED` carries the detector section and `CXrrPeerAvatar` hands it to
`MirrorRegistry::ensure_detector` (`xrr_peer_avatar.cpp:599-606`). Two sources of
truth for one engine concept. It also heartbeats reliably every 1000 ms whether or
not anything is held, and `update()` does two Lua string allocations, two
`string.match` runs and a three-way concatenation **every frame, in solo play**.

**Verdict:** import the 12 offset lines into
`xrRazom/gamedata/configs/mod_system_xrr_attachments.ltx`. Implement the light in
`MirrorRegistry::ensure_detector` — read `light_section` from the item section,
`att->AttachLight(...)` with `color_r2` / `range_r2`, drop it in
`release_detector`. ~25 lines of C++, zero wire, covers every future emissive
handheld. Reject the protocol, the suppression block and the second
`spawn_glowstick` wrapper.

**Done 2026-09-24, verified in-game.** The claims held. Three things the verdict
did not see:

- ~~Drop it in `release_detector`.~~ **That would leak.** `~script_attachment`
  frees no light (a Lua-attached one belongs to Lua), and `CGameObject`'s own
  teardown deletes attachments without `release_detector` ever running, for
  example an avatar destroyed on disconnect. The light would stay lit where
  the hand was. Instead, a `script_attachment` subclass owns its light, with
  `virtual ~script_attachment()` so every delete path frees it.
- **We already had a stand-in.** `xrr_actor_torch_on` reported "torch on" for
  any lit `CFlashlight` in the detector slot, and the avatar showed its head
  torch. That covered glowsticks and the hand flashlight (`device_flashlight`)
  alike, since both are `D_FLALIT`. It is removed, and the hand light gained
  spot support so the hand flashlight keeps a beam, now from the hand, with
  shadows on the spot only.
- **The imported offsets were wrong in-game.** The verbatim detector pair
  misplaced the glowstick. Both items were tuned live instead, which needed
  the attachment tuner's keys reworked: every one of them was bound by GAMMA.
  The tuner now lives in the tree.

### 4.8 Hideout Radio Sync v0.2.0 — best import candidate

Desync correct: `placeable_radio.script:163-213` independently rolls `math.random(3)`
and `radio_pick` per machine, per channel, with nothing persisted or replicated.

**Not** a collision with `xrr_patch_radio.script` (that is the handheld RF
receiver — different domain, no shared function). Their unlocalizer promotes
`[placeable_radio]`; ours promotes `[ui_pda_radio_tab]`. Only overlap with
`xrr_patch_hideout_furniture.script` is the same class, different method
(`:503-505` wraps `Pickup`; they wrap `Update` / `OnSelectChannel`). No
double-wrap.

It *is* a duplicate concept: `xrr_patch_radio_fm.script` is structurally the same
host-authoritative clock, including join catch-up from `OnClientReady`.

**The resend half is redundant.** A player-placed radio is parentless and
runtime-minted, so it is both `xrr_is_static_world_seed_se` and
`is_se_mutation_eligible` (`sync/xrr_world_seed.cpp:38-62`). The join walk already
ships the blob (`:107-131`, `:245-258`), and mid-join changes already flush with
`send_rpc_all_incl_joining` (`:901`) precisely so a peer inside its join window
hears what the walk missed. Their `RESYNC_VERB` + settle timer + cooldown +
`revision` is ~45 lines re-solving that. ~~And the `revision` bump is a numbers-only
blob change, exactly the shape `XRR_SE_ANALOG_MS` suppresses, so the resend can
legitimately do nothing for up to 10 s.~~ **Wrong (corrected 2026-09-24):** the
blob is one string value, and `copy_value_shape` copies a `PSTOR_STRING` whole
into the shape crc (`xrr_pstor_serialize.cpp`). Any change to it, digits
included, is a shape change and crosses on the next 500 ms flush. The resend is
still redundant, for the walk and `incl_joining` reasons above.

Main defect otherwise: `host_update` → `encode(...)` builds a 9-element table, four
`tostring`s and a `table.concat` **every frame per placed radio**, purely to
compare against `m.published`.

Their `native()` global swap/restore around each call is correct and should be
kept.

**Import as `xrr_patch_hf_radio.script`** after: dropping the whole
resync/revision/v1 layer, removing the per-frame `encode`, re-heading to house
convention, and deciding whether it and `xrr_patch_radio_fm.script` should share a
catalog helper rather than two copies of the same 40 lines. ~300 of 484 lines
survive.

**Done 2026-09-24 as `xrr_patch_hf_radio.script` + `unlocalizer_xrr_hf_radio.ltx`,
verified in-game.** Winner is `245- Hideout Furniture - Aoldri` (1.2.0 is
disabled); decor's `placeable_radiola` binds the same wrapper and is covered.
Beyond the verdict:

- **No shared catalog helper.** The overlap with `xrr_patch_radio_fm` is one
  8-line directory listing, and the two name stations differently (fixed
  `_channel_N` paths vs `base.ltx` path pairs).
- **Their volume clamp broke the ladder.** Clamping the file-global to [0, 1]
  after every native call turned vanilla's 1.1 → 0.1 steps into 1.0 → 0.0: a
  co-op radio could be turned to silence while on. The host now keeps the raw
  value and only the wire is capped at 1.0.
- **Restore-on-load dropped.** Theirs brought a radio back on, with its station
  and volume, at load. Vanilla starts every radio off; only the counter carries
  over now, so a rebuilt binder never republishes a string a peer already holds.
- **The peer now hears the switch sounds.** On/off clicks and the channel
  mixdown play inside the host's action calls; the peer replays them on the
  transitions it reads, never on its first read.
- Known limits: the peer trails each track change by the ≤500 ms flush, and a
  peer joining mid-track hears it from the top until the next one (sound objects
  cannot seek).

### 4.9 Individual Recruitable Companions v0.1.0

Premise obsolete. Both injected dialogs carry
`<precondition>individually_recruitable_companions.not_a_one_man_squad</precondition>`,
which resolves through `utils_obj.get_squad_count` → `get_object_squad` — nil on a
mirror (§3.5). The option is never offered on a peer. The paid variant is doubly
unreachable. Even if reached, `clone_stalker` dies on ~~its first line~~ its
second statement (`:7`, corrected 2026-09-24: `alife_object(65535)` is nil and
`:section_name()` indexes it) and the create gate refuses the spawn.

Transport is also ~~wrong~~ a poor fit (corrected 2026-09-24: `xrr_script_event`
is a sanctioned peer→host seam too): they mint `xrrgamma:irc_request` with a
hand-rolled `npc_id|kind|amount` codec when `xrr_use_intent.request{verb, obj_id,
state, args}` fits an action on one object, and `xrr_story_quest_handlers` already
owns the companion domain. ~~And the host trusts the peer's claimed refund amount
(`:45-50`)~~ **Not a trust hole (corrected 2026-09-24):** the host only echoes the
claimed amount back to the peer that claimed it, which credits its own peer-owned
money; the host pays nothing. It does perform no NPC-lock validation — our trade
RPC does exactly that check at `net/xrr_rpc_npc_trade.cpp:460`.

Note that `xrr_patch_companions.script:50-80` already delegates the *vanilla*
companion recruit/dismiss to the host; G_FLAT's separate entry points are a genuine
uncovered gap, just not a reachable one today.

**Keep as a design reference.** The host-side handler is a decent sketch of what a
host verb must do. Order: file §3.5; correct §3.3's rows; only then write the mod
patch over the existing seam. Their cap and refund logic *is* legitimately
mod-specific business logic that no generic gate could supply.

**Done 2026-09-24: rejected, verified against source.** Only G_FLAT's mod ships
`individually_recruitable_companions.script` and `stalker_cloning_utility.script`
(peer hashes match); `txr_paid_companions` is the base copy. A mirror is spawned
from its section alone (`xrr_mirror_spawn.cpp:155`, `:670`), so its `group_id`
stays the engine default `0xffff` and no override of `get_object_squad` exists:
the options stay hidden on a peer and nothing is imported. The patch is not
written now either — it would be untestable, and its shape depends on the
companion model the squad pass picks. What was missed: the missing squad is the
*only* thing keeping this safe. Landing squad identity makes the options appear
and the peer run the local clone chain into a script error. That is recorded,
with the audit rule it implies and the host-path shape for IRC, in
`docs/plans/xrr_mirror_story_identity.md` §4, and pointed to from
`SUPPORT_STATUS.md` Follow-up #11.

### 4.10 Item Drop Model Relay v0.1.0

Diagnosis correct and matches our own `SUPPORT_STATUS.md:88`, which already rates
the symptom "a minor, non-blocking visual desync". Only the host reaches their
`alife_create` (`:155`); a peer cannot, and their peer-side suppression is sound.

But §3.3 means this is not closing a safety hole — the create gate already refuses
the peer mint. And deriving the debris locally is *not* the answer either: it is a
saved, onlined alife entity, so local derivation means each machine minting its own
id for the same object — the class `docs/peer_local_minting_audit_2026-09-13.md`
exists to eliminate. The choice is host-owned or nothing.

Given our own "minor, non-blocking" verdict, **the 10-line null option is the
right one**: make `model_dropper_mcm.spawn_object` a no-op returning `true` on a
peer. Zero wire, zero host state, zero per-frame work.

Their rate limit is nominal (12 requests / 5 s per sender × up to 6 objects each =
72 replicated physics entities per peer per 5 s, for cosmetics), and
`actor_on_update` runs `pcall(update)` on every machine in every mode including
solo.

Worth keeping from it: the finding that the mod needs the server object back
*synchronously* (it sets `angle`, `custom_data` and applies force to the returned
handle), so a transparent `alife_create` shim cannot work — any future
route-to-host seam has to be use-intent-shaped, where the peer gives up the handle.

**Done 2026-09-24 as `xrr_patch_model_dropper.script`, verified in-game — the
feature, not the null option.** The null option was already live: on a peer
`_G.alife_create` is the `xrr_patch_client.script:332` stub, which returns nil
before the C++ gate is ever reached, and the mod's `if not se_obj then return
true end` makes it silent. Supporting the drop was a product choice made on top
of that. Beyond the verdict:

- **The mod's load sweep reaches the host's debris on a peer.**
  `actor_on_first_update` walks ids 1..65534 and releases every `dropper_*`. The
  peer ownership gate (`xrr_core.script:202-214`) refuses each host-owned one
  with a log line; nothing is lost.
- **Use-intent-shaped, as predicted.** The peer sends the sections the mod
  would drop and the spot its own `getActorPos()` computed as `dropper:spawn`;
  the host creates only `dropper_*` sections that have a model, and applies
  the mod's `apply_force`. Nito's avatar lookup and rate limit are not needed.
- **Cleanup changed owner.** The mod's own rule measures the host's distance
  alone, which would release a peer's drops within 5 s; a peer's drop now goes
  once no player is within 65 m.

### 4.11 Killing Friends Goodwill v0.1.0

Diagnosis correct: `grok_killing_friends_reduces_goodwill.script:6` gates on
`shit.draftsman:id() == 0` and `:18` on `killer:id() == db.actor:id()`.

**Not covered by our before-hit identity swap** — that rebinds `db.actor`, `AC_ID`
and `IsStalker`, and cannot touch a literal `0`. Their patch reaches a site ours
does not. What our code *does* supply, and they depend on unknowingly, is
`patch_motivator_death_dispatch` (`xrr_patch_common.script:867-885`), the only
reason `npc_on_death_callback` fires at all with an avatar killer. No
double-dispatch, and no double-application via relation sync
(`SetCommunityGoodwill` is absolute, so a redundant push converges).

Two defects, one fatal:

- **The self-defence branch does not work.** `xr_conditions.is_enemy_fighting_actor`
  ignores its second argument and reads
  `xr_combat_ignore.fighting_with_actor_npcs[enemy:id()]`, which is only written
  when `ene_id == AC_ID` (`xr_combat_ignore.script:357`) and is nowhere made
  peer-aware. An NPC fighting only the peer is never flagged, so the peer still
  eats the full penalty — the exact case their test 4 is meant to prove.
- `aggressive_npcs` is keyed by NPC id alone with no notion of *whom* the NPC was
  fighting, so a peer shooting an NPC that is fighting the **host** downgrades the
  host's later cold-blooded penalty from −140 to −10.

**And the penalties would not be durable anyway.** A negative goodwill against a
proxy is clamped out in three places — the push
(`sync/xrr_relation_sync.cpp:274-282`, `if (it->second.Goodwill() > 0)`), the
transition/save snapshot (`:44-52`), and the peer-db write
(`player/xrr_peer_db.cpp:383-396`). The host-side half evaporates at the next level
transition and the peer's local half is overwritten by the host's positive-only
restore.

That is our design constraint, not their bug — and the push site states its
reason: a negative overlay there "is corruption that would read a disguised peer
as hostile to a faction the host stays neutral to", with enemy hostility owned by
`community_to_community`. So the general gap is real — **no mod can apply a
durable negative faction penalty to a peer** — but lifting the clamp is not free,
and any fix has to keep the disguise invariant intact.

~~**Aligned shape:** one `xrr_rewrites` row turning the mod's `id == 0` into
`XrrIsPlayerId(...)`.~~ **Withdrawn 2026-09-22 — that row would be a new bug.**
Unlike the before-hit path, `npc_on_death_callback` is dispatched for an avatar
killer **without** an identity swap: `patch_motivator_death_dispatch`
(`xrr_patch_common.script`) calls `SendScriptCallback` directly, so `db.actor`
inside `relation_kill_check` is the *host's* actor. Rewriting `killer:id() ==
db.actor:id()` alone would let a peer's kill charge the host — `k_faction =
character_community(db.actor)`, `change_factions_community_num(v_faction,
db.actor:id(), -140)`, `increment_reputation(-300)` and a tip on the host's
screen. The other site (`:6`, under the before-hit swap) is safe to rewrite but
pointless on its own: `is_enemy_fighting_actor` reads
`xr_combat_ignore.fighting_with_actor_npcs`, which is only written for
`ene_id == AC_ID` during the NPC's own think — never under a swap — so a
peer-only fight is still never flagged.

Package 11 therefore has **no config-only shape**. It needs one of the two
structural decisions first: an identity swap on the death dispatch (broad — it
changes every `npc_on_death_callback` listener, and `increment_reputation` would
then target an avatar), or the negative-goodwill clamp, without which no variant
survives a level change anyway. Left unimported.

**Deferred 2026-09-24 to the peer faction goodwill work**
(`docs/plans/xrr_peer_faction_goodwill.md`, implemented outside this branch). The
claims above hold against source (the fighting table is written at `:363` of
GAMMA's Stealth Overhaul copy, not `:357`). What they missed: the mod already runs
**on the peer** for the peer's own kills — `NPC_DIED` names the peer's actor as
killer (`xrr_rpc_alife.cpp:246-247`) and the mirror's motivator raises
`npc_on_death_callback` for it (`xr_motivator.script:394-396`). So the peer gets
the −300 reputation and the tip today, while its −140 goodwill stays in its local
registry only. The negative clamp is not a design constraint but a stopgap over an
unfound writer, and it also broke goodwill parity in base Anomaly: the plan
replaces it with a C++ capture at the `RELATION_REGISTRY` setters. Package 11
becomes that plan's step 4 — a per-player scope around `relation_kill_check` on
both machines.

Also: their refund/notification text is a hardcoded English literal, against the
all-three-locales rule.

### 4.12 Optional Script Guards v0.2.0 — out of scope

The ZoomCalc half is correct and confirmed from **our own GAMMA logs**, every
session back to August:

```
! [LUA] ...zzz_mspizza_godis_zoomcalc.script:113: unexpected symbol near '/'
! [ERROR] --- Failed to load script zzz_mspizza_godis_zoomcalc
```

Mod 410 (3DSS) is active in the default profile and ships a script containing a
C-style `/* … */` block, which is not Lua. So the bug is real and pre-existing in
**single-player GAMMA** — nothing to do with co-op. ~~Their fix is also half a fix:
the sibling `zzz_mspizza_godis_zoom_control.script:109` fails the same way in the
same log and is untouched.~~ **Wrong (corrected 2026-09-24):** their guard
suppresses `Zoom_control` whenever ZoomCalc is present
(`modxml_xrg_optional_script_guards.script:64-67`), and that is the right
disposition. `Zoom_control` is an older copy of ZoomCalc (a different syntax
error — an unclosed `RegisterScriptCallback(` at `:104-109`); repairing it would
register a second, competing `actor_on_weapon_zoom_in`. (Their one deletion, the
unused `min_mag` local, is harmless — it is dead in the original.)

The dependency half is partly wrong: `a_faction_prices.script:16` really does
reference an absent `faction_stocks`, but `bas_adder` is 10 lines, references
nothing missing, and compiles cleanly — suppressing it is a content decision, not
a crash fix.

**Reject.** It ships a full-file override of a third-party mod's script —
collision model #1 in `HOOK_SURFACE.md:15-16`, the highest-severity mode, for a
mod we do not own, to fix a bug that is not ours. Split the advice instead:
fix the MO2 profile; report the two syntax errors upstream to the 410- package,
where a two-line fix helps every GAMMA player~~; and if a local workaround is wanted
meanwhile, both defects are same-line-count replaceable, i.e. `xrr_rewrites`
material rather than a file copy~~. **Corrected 2026-09-24:** the upstream report
is "delete `Zoom_control`, fix `ZoomCalc:113`" (see above), and no local
workaround — an `xrr_rewrites` row repairing a third-party single-player syntax
bug is scope creep, whatever its size.

One latent hazard worth noting either way: their suppression sentinel is a
**table**, so `if some_module then` stays truthy everywhere. `rawset(_G, name,
false)` blocks `auto_load` identically while keeping such tests falsy~~ — and our own
`xrr_patch_mags_redux.script:210` (`if mags_patches then …`) is exactly the shape
that would be fooled~~. **Unreachable for us (corrected 2026-09-24):** the guard
plants the `mags_patches` sentinel only when `magazine_binder` is absent, and then
our `on_game_start` returns at `:228` before `:210`. The advice stands for other
`if module then` tests across GAMMA.

**Done 2026-09-24: rejected, verified against source.** All five failures are in
every GAMMA peer log and pre-date xrRazom. The three nil-index dependents ship in
GAMMA's own packages with their providers disabled in the default profile:
`a_faction_prices` (G.A.M.M.A. UI → `faction_stocks`, shipped by no mod),
`zz_ui_inventory_better_stats_bars` (Keybinds fixes → 179- Better Stats Bar),
`mags_patches` (433- UDP-9 → every mags mod). The mechanism is sound —
`axr_main.script:325` loads each module through `_G[file_name]`, so a sentinel
blocks the compile — but that makes it a profile fix, not an xrRazom one. The
`bas_adder` guard is a no-op here: `ammo_maker` wins from G.A.M.M.A. Arti Recipes
Overhaul (not 145), and `workshop_autoinject` comes from the same mod. Nothing
imported.

### 4.13 Remote Exo Servos v0.1.1

Symptom correct, and confirmed for the real mod set (§3.7):
`footstep_sounds.script:131-136` plays the servo sample 2D on `db.actor` from
`actor_on_footstep`, which reaches Lua only via `_G.CActor__FootstepCallback`,
gated on `object->ID() == 0`.

Mechanism wrong. Both inputs are local on the receiver: outfit class from
`XrrPlayers():GetPeerOutfitAt(i)` (already used by `xrr_peer_hud.script:167`) and
the step event from the engine's own `on_foot_step` callback on the avatar
(`GameObject.cpp:1331-1333`). **Package 14, by the same author, proves this by
using it.** Instead they send one reliable `SCRIPT_EVENT` per step with a 70 ms
floor — up to ~14 msg/s per exo-wearing player, each re-broadcast by the host —
and the payload carries the *emitter's* volume slider, which is the listener's
business.

Plus: the per-footstep work in `on_footstep` happens **before** the `active()`
gate, so every footstep in single-player pays for it; and the receiver loop is
unthrottled over up to 48 records with three pcall closures each per frame.

**Reject.** ~~Folded into one listener-local remote-avatar audio module (with 14), it
is roughly 60 lines.~~ **Under-scoped (corrected 2026-09-24):** only the walk servo
has local inputs. Jump and land have no signal on the listener — the avatar never
raises jump (local controls only), `Actor_Movement.cpp:95` deliberately gates land
off for avatars, and a jump arrives only as replicated `mstate` bits — and Lua had
no way to read an avatar's move state for Oleh's volume multiplier
(`level.actor_moving_state()` is `g_actor`'s). The outfit comes from
`avatar:item_in_slot(7)` directly: the avatar carries its real inventory.

**Done 2026-09-24 as a general gap + `xrr_patch_oleh_movement.script`, verified
in-game once the outfit-slot fix below landed.** The gap is the whole class — vanilla's body callbacks are
local-player-only and avatars had no counterparts — so xrRazom now raises
`avatar_on_footstep(avatar, material, power, mstate)` (`step_manager.cpp`'s
non-ID-0 branch), `avatar_on_jump` / `avatar_on_land` (edges on the received
movement word in `xrr_peer_avatar.cpp`). The patch plays Oleh's walk/jump/land
servos positionally on the avatar at the listener's own settings, gain clamped to
1.0; all twelve servo clips are mono. The first in-game test found the servo
silent after a mid-session exo equip: the avatar kept its join-time slot 7,
because the equip channel — which owns slot placement — only ever slotted the
weapon. `PLAYER_EQUIPPED` now carries the worn outfit and helmet ids (proto 106)
and the avatar slots them by id; `CActor::SwitchNightVision` and
`CCustomOutfit::ApplySkinModel` skip avatars, since the first would stop the
local player's night vision and the second would fight the wire visual. The
same patch plays the jump surface sound via the mod's own raycast under
`XrrPlayerIdentityCall`. The patch's own sounds cross no wire. The audit behind
it — which `actor_on_*` have presentation listeners in GAMMA, which ones avatars
reach — and the deferred hooks and two avatar-specific leaks it found are in
issue #74.

### 4.14 Remote Footsteps v1.6.0

Their stated reason is wrong — the empty Lua binder is not why `actor_on_footstep`
does not fire; `step_manager.cpp:199`'s `object->ID() == 0` gate is, and a
non-empty binder would change nothing. More importantly the **conclusion** is
probably wrong: the engine already plays a positional step for the avatar (§3.7),
so their callback at `:562` plays a **second** sound microseconds later. Their
README's "conservative tuning to avoid doubled steps" is guarding the wrong
doubling source.

What is genuinely absent is the *modded* scripted layer (Oleh's `footstep\n_*`,
cloth, gear rattle), not sound as such.

Other findings: the volume slider is dead (§3.7); the MCM option writes a *percent*
to `xrr_remote_footsteps/volume` while `set_volume` writes a *gain* to the same key;
`nearby_ladder_material` allocates a closure, a table, four vectors and four
`geometry_ray` objects **every frame** while any peer moves vertically; and
`refresh_active_sounds()` re-resolves every avatar a second time each frame.

Credit: it derives locally and sends nothing over the wire, and declares its MCM
prefix `"local"` correctly.

**Keep external pending one in-game A/B** — walk a peer past with the addon
disabled and listen. That single test decides whether this is a fix or a doubling
bug, and it is the one residual unknown the static audit could not close
(`mtl_pair->StepSounds` population for actor-vs-material pairs under GAMMA's
`gamemtl.xr`).

Note for later: `obj:set_callback(callback.on_foot_step, …)` is a **single slot per
object per event**. Free real estate now; not a shareable resource later.

**Done 2026-09-24: rejected, A/B answered in-game by the user** — the engine does
play the avatar's footsteps, so their callback is a doubling bug. The missing
scripted layer goes through the `avatar_on_*` callbacks from §4.13 instead: a
mod's cloth/gear/surface layer ports to `avatar_on_footstep` the way the servo
did, one patch per mod. The single-slot concern is moot — `avatar_on_*` are
multi-subscriber script callbacks.

**Corrected 2026-09-25: in the default GAMMA profile avatars step silently —
the A/B above was run without the mod that causes it.** 472- Dark Signal
Amplified Footsteps Extended overwrites the engine's `creatures\actor` step
samples (`sounds\material\actor\step\n_*`, the names `gamemtl.xr`'s actor pairs
use) with silence — all 66 peak between −62 and −76 dB, against −5.6 dB for
the same names under `sounds\footstep\` — so the local player hears only Oleh's
scripted layer. Every avatar is a `creatures\actor`, so the engine plays that
silence for it. Stereo samples were a wrong guess: the step clips are mono.
Bisected in-game (472 alone reproduces it) and measured with ffmpeg. Fixed in
`xrr_patch_oleh_movement.script`, which now also plays Oleh's step layer on
the avatar through `avatar_on_footstep`; cloth and gear rattle stay local,
their clips being stereo.

### 4.15 Remote Player Voices v1.0.1

The one of the four where **a relay is the right answer**: a voice line is a
decision made by mod logic on the speaker's machine (injury state, companion wheel,
fear trigger), not a function of replicated avatar state. Nothing on the observer
can derive it. Their adapter reports only after observing local playback, which is
a sound design, and `valid_netid` keeps Steam64 as a string — the `u64` trap is
respected.

Blocked by the audio redistribution (§2). Also: the mixer is largely fictional
(§3.7 — 100/100 requests 10.0 and everything from ~10 % up saturates), and
`get_volume_group` allocates two strings per call inside a per-frame, per-voice
lookup that loops every group's rules. The volume-group priority system with
rule-conflict detection is single-use code for "play a wav at a position".

**Keep external, minus the audio.** If ever wanted in-repo it is ~150 lines: wrap
the two voice entry points, `xrr_script_event.send(path)`, play at the avatar —
with the mono problem solved by policy, not by shipping copies.

**Rejected 2026-09-25 — the relay is right, the result is not wanted.** Each
listener plays its own installed copy of the line, and a session requires one mod
set (the HELLO config fingerprint), so every player's character would speak in the
same actor's voice: a friend's reload bark heard in your own character's voice, from
their position. That breaks immersion more than silence does. Distinct voices per
player would be content work (voice banks per player), not sync. The pain-grunt half
of the deferred hit hook goes with it; issue #74 keeps only the armor-impact sounds.

### 4.16 Scrunkly Guide Job v0.1.0 — patches a non-bug

Mechanism is real in the abstract: `tasks_guide.script:298-314` (`ins_mass_onl`)
iterates `db.OnlineStalkers`, which on a peer is dominated by mirrors. But the
loop guards on `and squad` at `:303`, and `get_object_squad(mirror)` is nil
(§3.5) — **mirrors are already excluded.** The package fixes nothing.

Even if the premise held, filtering mirrors would not make the job work: `complete()`
does a peer-local `dialogs.relocate_money`, `increment_reputation(100)` and
`remove_from_actor_squad` on a host-owned squad. It is a disable-on-peer patch
wearing a filter's clothes, and their README concedes it falls back to the
15-minute retry path.

Their approach also punches nil holes in `db.OnlineStalkers`, which happens to be
safe here (`ins_mass_onl` uses `pairs`) but truncates any `for i=1,#…` iteration
of the same table elsewhere in the live merge.

**Reject.** If the guide job on peers is ever wanted, it is a host-authority
design, not a filter.

**Verified 2026-09-25, and the patch never installs in GAMMA.**

- The exclusion holds. `m_group_id` is set only by
  `CALifeOnlineOfflineGroup::register_member` (`alife_online_offline_group.cpp:136`)
  and is in no `STATE_`/`UPDATE_` packet, so no host blob can carry it onto a
  mirror. A LuaJIT harness over the real `tasks_guide.script` returns nil from
  `ins_mass_onl` for 63 squadless mirrors and picks the one given a squad. The
  peer log agrees but does not prove it: 477's wrapper logged `npc for the latest
  prepare_follower not found` with `mirrors=63/63` online, a line an uncharged
  PDA also produces.
- 477- Tasks Guide Spot unlocalizes `guid`
  (`tasks_guide_unlocalizer_tasks_guide_spot.ltx`). `activate` then captures only
  `curr_guid`, so the patch's own upvalue guard prints `INSTALL FAILED` and wraps
  nothing. The harness emulates the rewrite; the peer log shows the engine
  registering it. 477 also wraps `ins_mass_onl`/`prepare_follower` in
  `zzz_tasks_guide.script`.
- The nil-hole paragraph above overstates it: the holes are refilled before
  `ins_mass_onl` returns, so only code it calls could see them.

**Done 2026-09-25: rejected.** Peers get no guide offers and hit no error. The
concern becomes real only if §3.5 is closed, and then the fix is host authority.

### 4.17 Stealth Kill Detection v0.1.0

They found one of **three** literals. Catspaw's `stealth_kill_detection.script:98`
(`killer_id ~= 0`) is real, but the evaluator it then calls has its own first:
`gameplay_silent_kills.script:204` — `shit.draftsman:id() == 0` — and a second at
`:214` (`npc:best_enemy():id() == 0`). `XrrPlayerIdentityCall` cannot rebind the
*value* returned by `shit.draftsman:id()`, so the evaluator returns at `:204`
regardless.

Blocker — and **one claim here was wrong, corrected 2026-09-22 while importing:**

- ~~The wrapper is never called.~~ **Wrong.** This read the registered-by-value
  trap onto the wrong pair of files. Catspaw's own wrap of
  `gameplay_silent_kills.npc_on_before_hit` **is** live: `axr_main.on_game_start`
  runs *every* module body in pass 1 (`_G[file_name]` → `auto_load`) before pass 2
  calls a single `on_game_start`, and the base declares `function
  npc_on_before_hit` at `:190` as a module-env global, which `:72` resolves at
  registration time — by then Catspaw has replaced it. The trap would have bitten
  a patch assigning the field *after* pass 2; Catspaw assigns at file scope.
- The surviving blocker: even reached, Catspaw's gate returns on its own literal
  `killer_id ~= 0`, and the evaluator it calls returns again at `:204`. `pcall`
  swallows nothing because there is no error — the function simply returns, and
  the install still logs success.

The aligned shape below therefore stands, and gains a row: Catspaw's own gate
has to be rewritten too, not just the evaluator's two literals.

They also swap `game_statistics.increment_statistic` globally for the duration of
each hit, building a fresh closure per hit on the host.

Our own docs already hold the analysis: `docs/plans/xrr_literal_zero_player_test.md:376-379`
names this exact trio as "first candidate for the §4.6 escalation", and
`docs/plans/xrr_peer_hit_callback_seam.md:462` records `gameplay_silent_kills` as
"defeated: tests literal `id() == 0`".

**Aligned shape:** one `xrr_rewrites/xrr_silent_kills.ltx` with three same-line
substitutions. The existing before-hit identity swap then carries the whole 60-line
body — `db.actor:active_item()`, `anybody_see(db.actor)`, `closest_npc_dist` and
Catspaw's own callback all resolve to the avatar. ~105 lines become ~10 lines of
config.

**Corrected 2026-09-25: the ltx is the host half; two effects it leaves were
missed.**

- **The stat lands on the host.** Catspaw's trigger runs inside the identity
  window, but `game_statistics` is the host's own table: every peer silent kill
  gave the *host* +1 `silent_kills` and +5 rank. The kill is dealt by the
  weapon, so that is the peer's only credit. Nito's routing intent was right.
- **The peer already runs the whole chain.** `raise_before_hit`
  (`xrr_rpc_npc_hit.cpp:378`) fires the before-hit functor on the mirror with the
  peer's own actor, id 0, so every literal passes there, and mirrors run
  vision and memory before the mirror gate (`ai_stalker.cpp:1365-1375` vs
  `:1389`). The stand-in kill hit is dropped (seam doc :462), but Catspaw's `pr`
  wrapper still raises `npc_on_death_callback`/`npc_on_silent_kill_callback` and
  the stat on the peer, for a mirror the host never killed:
  `ui_hud_dotmarks` re-registers it as a corpse and `ish_kill_tracker` records
  the kill. Live before the ltx, whenever the mirror's local vision reports
  nobody watching — the harness mocks that part. The plan docs analysed vanilla,
  where `pr` is a no-op.

Fixed as two mod patches beside the ltx: `xrr_patch_silent_kills` switches the
base feature off on a peer (every NPC it sees is the host's), and
`xrr_patch_stealth_kill_detection` routes the host's increment to the killing
peer through `SendStatIncrement` and seeds Catspaw's entry on the peer, since
`increment_statistic` skips a missing key. A LuaJIT harness over the real base
and Catspaw files, rewritten from the real ltx, shows the host kill + veto +
routed stat, a gated peer, and both unpatched controls. Left open: after a
peer's silent kill, corpse suspicion (`npc_on_update`) still measures only
against the host player.

**Done 2026-09-25: verified in-game.** A peer's knife and suppressed-pistol
silent kills land on the host. Each silent verdict sends one `STAT_INC`, and the
peer's `silent_kills` in the `.xrr_peers` sidecar follows it; the PDA has no
line for this statistic. Catspaw counts the verdict, not the death, so the Rostok
zone guard surviving a verdict still counts. It survives the host's own silent
headshot too, so that is single-player behaviour.

### 4.18 WPO Shared-Owner Guard v0.1.0

Harm is correctly identified where reachable: `replace_part` consumes the peer's own
kit via `utils_item.discharge(kit)` and then mutates `se_load_var(id, nil, "parts")`
on a host-owned weapon — a host-authoritative blob that the host's next state push
overwrites, so the kit is spent for nothing.

But **two of the three arms are probably unreachable**: Field Strip and
Maintain/Clean register with `override_bags = false`
(`zzzz_arti_jamming_repairs.script:837-838`), which wires them to `Cont_Custom`,
whose default excludes `npc_bag` — so they do not appear on a corpse or box panel
at all. The one confirmed caller of `act_fieldstrip` on a container item is
Autolooter, i.e. the path package 04 already suppresses.

Drag-replace is plausibly reachable (`ActorMenu_on_item_drag_drop`) but that needs
one in-game look.

Defects: it hand-rolls the ownership test a third time
(`obj:parent():id() == db.actor:id()`), which disagrees with `xrr_is_host_owned`
for parentless items; ~20 lines are capability scaffolding for a nine-line patch.

**Import after small fixes**, contingent on the reachability check: replace
`connected_peer_owns` with `xrr_is_host_owned`, cut the scaffolding, drop whichever
arms turn out unreachable, and delete package 04's duplicate strip guard so
field-strip is guarded in one place. If only drag-replace survives, this is ~15
lines wrapping `arti_jamming.try_replace_part`.

Their README's claim that we already forward shared-container disassembly to the
host is **correct** (`xrr_patch_client.script:466-493`), and they were right to
leave it alone.

**Re-verified 2026-09-22 while pulling 18 forward. The reachability verdict was
wrong, and it was the load-bearing one:**

- ~~Field Strip and Maintain/Clean register with `override_bags = false`.~~ **Only
  Maintain does.** The registrations are at `:912-913`, not `:837-838`, and read
  `add_functor("arti_fieldstrip", …, true)` / `add_functor("arti_maintain", …,
  false)`. `override_bags = true` swaps the property's `cont_func`/`mode_func` for
  `Cont_Custom_Functor` / `Mode_Custom_Functor`
  (`custom_functor_autoinject.script:294-300, 311-312`), which answer from the
  module's own `bags` / `modes` tables — and `bags` **includes `npc_bag`**, `modes`
  includes `loot`. **Field Strip appears on a corpse and box panel.** Its own
  `init_fieldstrip_menu` declares a local `bag` table listing `npc_bag` too
  (`:825-830`, dead code, but it states the intent). The Maintain arm's claim
  stands: `override_bags = false` → `Cont_Custom` → actor bags only.
- The supporting argument was circular. "The one confirmed caller is Autolooter,
  i.e. the path package 04 already suppresses" assumed we would import 04's
  suppression — we are rejecting it — and the UI path never went through Autolooter
  in the first place. **The `act_fieldstrip` arm is the one that must be kept**: it
  closes both the direct-UI dupe and Autolooter's, which are the same dupe
  (`remove_part` mints into `db.actor`, parent id 0, so both alife gates pass).
- **Wrapping it has an ordering constraint the package does not state.**
  `init_fieldstrip_menu` caches `utils_ui_custom.UICellPropertiesCustom(act_fieldstrip)`
  in a file-scope `local fs_gui` behind `if not fs_gui`, and `UICellPropertiesCustom`
  stores the function *value* as `self.functor` (`utils_ui_custom.script:4-6`),
  invoking it as `pcall(self.functor, unpack(item.params))`. So the menu binds
  whatever `act_fieldstrip` names at the **first field-strip menu open**, once per
  game session. A guard installed in `on_game_start` (pass 2, before any menu can
  open) is captured and works; one installed later never would. `pcall` also means
  an error inside the guard is swallowed silently.
- The hand-rolled owner test is worse than "disagrees for parentless items":
  `connected_peer_owns` returns `parent and parent:id() == db.actor:id()`, so a
  **ground-dropped** part or weapon (no parent) is refused, where
  `xrr_is_host_owned` correctly allows it.

**Found in-game 2026-09-23 — and the `fs_gui` bullet above is moot in GAMMA.**
`tpa_patch_repairs.script` (Trabopap's *Field Strip Shows Parts Health*, byte-identical
to Lizzardman's *Field Strip Colors*) replaces `init_fieldstrip_menu` wholesale with a
menu bound to its own copy of `act_fieldstrip`, captured in its `on_game_start`
(`:18`, `:46`). `tpa_` sorts before `xrr_` in pass 2, so any wrap installed in
`on_game_start` — theirs or ours — is never on the RMB path: the first build of
`xrr_patch_wpo` routed Autolooter and the HUD dot-mark action correctly, and the RMB
menu still stripped locally on the peer (parts minted into the peer, host's weapon
untouched; the host log shows the thunk's `container_unload` for the weapon arriving
*before* the routed intent). Neither the pack nor this audit grepped for
`fieldstrip` itself, only for the unload leaf. The wrap now installs at file scope.

**Adapted 2026-09-23 as `xrr_patch_wpo.script`** — routed, not refused. Field strip
goes to the owner through `xrr_use_intent` (verb `wpo:fieldstrip`), and the host
mints the parts into the container. Drag-replace uses verb `wpo:replace_part`: the
host rewrites the blob, and the peer spends its own part only after the answer
lands. A dragged part the peer does not own is TAKEn into its inventory first, a
case neither the pack nor this audit saw: the drop handler fires for any pair of
bags, so the part can be the host's as easily as the weapon. Maintain/Clean needs
no arm (unreachable). Their owner test, scaffolding and install flags are all cut.
Verified in-game: RMB field strip (one part and strip-all), drag-replace in all
four ownership combinations, Autolooter strip. Known limit, recorded in the file:
Autolooter's `usable_parts` mode strips one part per activation, because
`xrr_use_intent`'s in-flight key excludes args.

Three packages hand-roll three different, differently-wrong ownership tests (03
`:30-34`, 18 `:14-24`, 04 none at all). `xrr_is_host_owned(id)` is a global
(`xrr_net_script.cpp:1368` → `sync/xrr_entity_release.cpp:110`), is parentage-correct,
covers the mirror / avatar / world-seed arms, and **already returns false outside a
peer session** — so it replaces both the owner test and the `XrrIsConnected()` gate
in every one of them. Clearest single simplicity finding across the set.

## 6. Ordered plan

1. **§3.1 one-word corpse fix.** Real, cheap, closes a class. Own commit.
2. **Correct the four doc defects** (§3.2 new row, §3.3 Follow-up #1 + two rows,
   §3.4, §3.5 new gap) before anything is built on them. Own commit.
3. **Package 08** → `xrr_patch_hf_radio.script`, resync layer and per-frame
   `encode` removed.
4. **Package 07's 12 config lines** into `mod_system_xrr_attachments.ltx`.
5. **The rewrite-ltx cluster** — packages 11 and 17 collapse from ~215 lines of
   script into ~5 `xrr_rewrites` rows, plus 01's 7 rows. Highest value per hour in
   the pack, and it exercises the rewrite mechanism on real cases.
6. **Two in-game questions that decide three packages:** does a remote avatar
   already make footstep sounds (14 — §3.7), and can WPO's Field Strip appear on a
   corpse panel (18)?

Structural work these imply, each its own commit, none blocking the above:
`ForceUnloadMagazine` peer gate (§4.4); the mutate-side gate for `ammo_set_count`
(§3.2); mirror squad identity (§3.5); the negative-goodwill clamp decision (§4.11);
remote held-light attach in `ensure_detector` (§4.7).

## 7. What to tell Nito

- **Check the C++, not the docs.** Four of six redesign verdicts trace to building
  on a doc claim instead of `src/`. The bundled guide and API copies are older and
  shorter than the repo's.
- **The mocked suites give false confidence** — §2. A mock built from the code under
  test cannot catch a call on the wrong facade.
- **Stop shipping the .ogg files** — §2 — regardless of what we import.
- Positives worth saying plainly: the gating discipline, the `xrr_script_event`
  choice, minting no wire slots, the `IsItemIntentPending` wait in 04, the
  callback re-wiring in 05, the `native()` swap in 08, and the `visual_memory_manager`
  keying analysis in 01 — which is the single most valuable piece of new analysis in
  the pack and has no equivalent anywhere in our tree.
