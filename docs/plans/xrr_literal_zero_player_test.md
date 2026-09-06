# The literal-`0` player test — census and mechanism choice

**Status:** design, reviewed 2026-09-06 (`/design-review`; four resolutions
applied, see §4). Not started. No code changed.
**Scope:** the class of Lua sites that identify "the player" by comparing an
object id against the literal `0` (`obj:id() == 0`, `killer_id ~= 0`,
`parent_id == 0`) instead of against `AC_ID` / `db.actor`. The scoped identity
swap (`XrrPlayerIdentityCall`, `xrr_patch_common.script:188`) rebinds
references; it cannot rebind a value, so a peer avatar (id never 0) fails
every such gate on the host.
**Verdict up front:** there is **no literal-reaching mechanism worth building
for `.script` files**, and one small one worth building for `require`-loaded
`.lua` packages. The review cut the live population of 7 down to what is
fixable without a whole-body replica: the danger surface itself (one more
scoped identity swap, at `evaluator_danger:evaluate`, §4.1) and one `.lua`
site — Useful Idiots' `is_danger` — reached by a config-driven load-time
rewrite (§3e; first shipped Lua-side, then rebuilt in the engine so one
mechanism covers `require`d packages and `*.script` alike). The
silent-kill, killing-friends and corpse
literals are deferred with their consequences recorded (§4.5): the first
fronts a 60-line body, the second is dead behind two further unswapped
surfaces, the third lives in a `local` the evaluator never reaches. A
five-line "is this id a player" helper is added. Taking up a deferred
`.script` site is now a config row plus its own test gate (§4.6).

---

## 1. The class, precisely

- `AC_ID = 0` is a constant (`_g.script:51`). The actor's id is 0 because
  ALife new-game burns id 0 for it (`alife_update_manager.cpp:277`,
  `server().PerformIDgen(0x0000)`); every process — host and each peer —
  does this for its *own* actor. So on a peer's process `db.actor:id() == 0`
  holds too, and the class is a **host-side** problem about *other*
  players: a peer's avatar (`CXrrPeerAvatar`) on the host carries an
  ordinary minted id.
- `obj:id()` is `CScriptGameObject::ID` (`script_game_object_script2.cpp:100`),
  the same accessor every script uses as the key into `db.storage`,
  `level.object_by_id`, `alife_object`, stored `killer_id` / `death_by_id`,
  `set_script_danger(...)`. A comparison against `0` and a table key are the
  same call. This single fact decides §3.
- The swap-reachable spelling dominates. Comparisons against `AC_ID` in the
  live GAMMA merge: 198 (133 in the base unpack). Literal-`0` comparisons that
  turn out to be player tests: 48 raw, of which 7 are live and behavioural
  (§2). The literal is the minority spelling of one idiom.
- The two spellings coexist inside one call chain. Useful Idiots'
  `is_danger` gates on the literal (`illish/patches/xr_danger.lua:123`) and
  then calls vanilla `danger_in_radius`, whose first line is the
  swap-reachable form (`xr_danger.script:199`,
  `best_danger:object():id() == db.actor:id()`). An identity swap over that
  surface fixes the second line and is stopped by the first.

## 2. Census

**Method.** Grep over the flattened GAMMA merge at `$XrrGammaPeerRoot`
(`D:\Games\Anomaly GAMMA Peer\gamedata\scripts`, 1,113 files, `*.script` and
`*.lua` — the Useful Idiots package tree is `.lua`, see
`.claude/memory/gotcha-illish-replaces-base-functions.md`) and the base unpack
(`D:\Playground\anomaly_unpacked\scripts`, 413 files). Patterns:
`id() == 0`, `id() ~= 0`, `<name>_id == 0`, `_id ~= 0`, `0 == …:id()`,
`object_by_id(0)`, `:object(0)`. The GAMMA merge carries only the MO2
loose-file layer, so a base file with no GAMMA override was read from the
unpack; where both exist the GAMMA version wins and was the one classified.
Each hit was read in context. Our own `xrr_*` files (9 hits, all
"0 = host actor" by design) are excluded.

| Bucket | Sites | Files |
| --- | ---: | ---: |
| Raw hits, both trees, deduplicated, non-`xrr_` | 70 | 45 |
| Not a player test (id-unset sentinel, bone id, ranking slot) | 22 | 12 |
| Player test, but dead or cosmetic for an avatar on the host | 19 | 17 |
| Player test, masked today by our own substitutes (§2d) | 8 | 3 |
| **Player test, live, behavioural — in a surface that already has a scoped swap** | **4** | **3** |
| **Player test, live, behavioural — in the danger surface (class swap only)** | **3** | **2** |
| Player test, live, behavioural — "any player" set membership, no identity scope (§2c) | 14 | 10 |
| Base-game vs mod, among the 29 live/masked/any-player sites | 17 base / 12 mod | |

The 7 in bold are the class the brief asks about. The 14 "any player" sites
are a neighbouring class with a different fix shape and are separated out
deliberately. Of the 7, two are base-game (`gameplay_silent_kills`), five
are GAMMA mods. **After review** only one of the 7 is fixed by this design
(`is_danger:123`); the other six are deferred — the per-row notes in §2a/§2b
and §4.5 say why each is not a per-mod patch.

### 2a. Live, inside the before-hit surface (identity swap already runs here)

`patch_before_hit_identity_swap` (`xrr_patch_common.script:201-219`) runs every
avatar-attributed `npc_/monster_on_before_hit` dispatch under
`XrrPlayerIdentityCall`. Inside that window `AC_ID` is the avatar's id — and
these sites still compare against `0`:

| Site | Layer | Peer consequence |
| --- | --- | --- |
| `gameplay_silent_kills.script:204` `shit.draftsman:id() == 0` | base game (no GAMMA override) | a peer's stealth kill is never judged silent: no silent-kill outcome, no `npc_on_silent_kill_callback`. **Deferred** (§4.5): the literal is the first gate on a ~60-line body, so a re-ask is a whole-body replica |
| `gameplay_silent_kills.script:214` `npc:best_enemy():id() == 0` | base game | "victim fighting the player" exemption ignores a peer as the fight partner. **Deferred** with `:204` |
| `stealth_kill_detection.script:98` `killer_id ~= 0 → return` | GAMMA (374- Stealth Kill Detection Fix) wraps the base handler and returns before it for any non-0 killer | in GAMMA this is the gate the base one sits behind; both must open. **Deferred** with `:204` — opening only this one changes nothing |
| `grok_killing_friends_reduces_goodwill.script:6` `shit.draftsman:id() == 0 or companion` | GAMMA (G.A.M.M.A. Killing Friends Reduces Goodwill) | **Not live — dead behind two more unswapped surfaces.** The mark it guards (`aggressive_npcs`) is read only by `relation_kill_check` (`:18`, `killer:id() == db.actor:id()`), which our death dispatch (`xrr_patch_common.script:787`) fires with no identity swap, so a peer kill exits there: today a peer kill costs **no** goodwill at all. The mark also needs `xr_conditions.is_enemy_fighting_actor`, whose table is written only in `action_process_enemy:enemy_callback` under `ene_id == AC_ID` (`xr_combat_ignore.script:363`) — no swap runs there, Useful Idiots does not replace it, neither do we. Patching `:6` alone changes nothing observable; `xrr_draftsman_identity_swap.md` §4c already said so ("kill-path check is outside this dispatch anyway"). Deferred to a death-surface design (§7) |

Same surface, not counted: `demonized_ledge_grabbing.script:1524`
(`actor_on_before_hit`, `draftsman:id() == 0 or 65535 or -1`) — an avatar's
melee on a climbing host actor is not zeroed the way an unattributed strike
is; cosmetic. Dropped from the earlier list: `arti_jamming.script:1067`
`reduce_damage` is dead — its `npc_on_before_hit` registration is commented
out (`arti_jamming.script:1171`, "handled in grok_bo"), and grok_bo gates on
`db.actor`, which the swap reaches. `docs/plans/xrr_draftsman_identity_swap.md`
§4c is stale on that row.

### 2b. Live, inside the danger surface (IsStalker swap only)

`patch_combat_ignore_proxy_bypass` item 3 (`xrr_patch_common.script:267-279`)
wraps `evaluator_danger:evaluate` under the class swap (`IsStalker` only) so
an avatar passes the `IsStalker(dangerObject)` filter. It does not swap
identity. `evaluate` **is** the right level for the swap, keyed on the danger
object: its body (`eval_danger`, `xr_danger.script:331-400`) fetches
`npc:best_danger()` itself, chooses `DangerInertionActor` vs `DangerInertion`
by `from_actor` (`:344`) and evaluates the inertion condlist against
`db.actor` (`:366`) *before* calling `is_danger` (`:383`, its only caller in
the merge). Those tables differ materially (`ai_tweaks\xr_danger.ltx`:
`attack_sound` inertion 3000 ms for a non-enemy actor vs 45000 ms for anyone
else; `bullet_ricochet` 5000 vs 250000), so a swap at `is_danger` alone would
let a peer's shot through and then hold NPCs in danger 15× longer than the
host's same shot. The wrap resolves `self.object:best_danger()`, takes
`dependent_object() or object()`, and swaps on that (§4.1).

| Site | Layer | Peer consequence |
| --- | --- | --- |
| `illish/patches/xr_danger.lua:123` `id()==0 and relation<1 or id()~=0 and relation<2` | GAMMA (Useful Idiots), replaces `xr_danger.is_danger` at `require` time from `z_idiots_patches.script` | **the 2026-09-05 bug**: at neutral relation (1) the host passes and a peer never does, so NPCs discard a peer's attack-sound danger — GAMMA NPCs do not react to peer gunfire (`.claude/memory/project-gamma-npc-danger-literal-zero.md`) |
| `xr_danger.script:629` and `:642` `killer:id() == 0` in `script_action_danger_corpse` | GAMMA (G.A.M.M.A. AI Rework's `xr_danger.script` wins the merge; 45- Stealth Overhaul ships a losing copy) | a squad that *sees* a peer kill its member is force-hostiled only for a host killer; for a peer killer nothing happens (`:642` also skips `make_object_visible_somewhen`). **Deferred** (§4.5): the function is a `local` in `action_danger:execute` — the action, not the evaluator — with no `db.actor` read and not promoted by `unlocalizer_idiots.ltx`; reaching it means an xrRazom unlocalizer row plus a replica of the ~12-line force-goodwill branch |

Note the corpse site is reachable at all only because our death dispatch
sets `st.death_by_id = who:id()` for avatar killers
(`xrr_patch_common.script:791`).

### 2c. Live, "any player" set membership — a different class

These sites run in polling loops (`npc_on_update`, task-condition evaluators,
companion updates) or in `npc_on_death_callback`, where there is no "which
player is acting" context to swap to. The question they ask is not identity
but membership: *is this id one of the players?* The correct co-op semantic is
"any player", and no scoped swap can express it. They are listed so the
number is known and so nobody tries to fix them with §3's tools.

| Site | Layer | What a peer loses |
| --- | --- | --- |
| `tasks_defense.script:156`, `tasks_pump_station_defense.script:179,182,188`, `tasks_chimera_scan.script:97` `best_enemy():id() == 0` | base + GAMMA | guard/commander aggro and scripted kill triggers fire only when the host is the enemy |
| `tasks_chimera_scan.script:57`, `tasks_recover_item_on_corpse.script:127`, `tasks_recover_mutant_data.script:110,116`, `xr_conditions_addon.script:83` `parent_id == 0` | base + GAMMA | "the item is in the player's inventory" is false for a peer carrying the quest item |
| `axr_task_manager.script:97` `who:id() == 0 or companion` | base | bounty tasks credit host and companion kills, not peer kills |
| `axr_companions.script:574` `target:best_enemy():id() == 0` | base + GAMMA | the host's companions do not assist a peer under attack |
| `heli_combat.script:210`, `axr_radio_in_heli.script:205` | base | heli target flags treat a peer as an NPC squad |

Cosmetic members of the same shape, not counted above: `ish_kill_tracker.script:224`
(`kby_actor` kill-feed wording), `ui_enemy_health.script:39` (host HUD, correct
as is).

### 2d. Masked today by our own substitutes

`xrr_patch_common.script:232-238` makes `ignore_enemy_by_overrides` answer
`false` for avatars without running the body, and `:240-265` replaces
`xr_combat_ignore.is_enemy`'s body for avatars with a hand-rolled answer
(the audit's opening example, `docs/vanilla_substitution_audit_2026-09-05.md`).
Behind those substitutes sit 8 literal sites that never run for an avatar:
`illish/patches/xr_combat_ignore.lua:22,46,53,63,89` and
`illish/patches/xr_conditions.lua:39,64` (story-related / cordon overrides),
plus `xr_combat_ignore.script:119` (dead anyway — Useful Idiots replaces
`is_enemy`). Realigning those substitutes to call the mod body, as the audit
recommends, **exposes** these sites: `:89` would make NPCs ignore a peer in
safe zones (the actor is exempted from that ignore by the literal), `:53`
applies only the distance-based memory decay to peers, and
`xr_conditions.lua:39` would let story NPCs ignore peers as enemies. The
realign work therefore depends on the recipe in §5 landing first, or ships
with those three as its own per-mod patch.

### 2e. Dead or cosmetic (19 sites, for the record)

"Skip the actor" filters over NPC lists that an avatar never enters
(`dialogs_agr_u:119`, `grok_sniper_remover:65`, `xrs_kill_wounded:111`,
`tasks_bounty:91`, `closecaption:372`); HUD/targeting filters preceded by a
vanilla `IsStalker` the avatar fails (`factionID_hud_mcm:419`,
`ui_paw_reticle:105` — under `xrr_patch_paw`'s swap the avatar becomes a
taggable target exactly like an NPC, which is fine); weapon-parent checks that
skip barrel-condition bookkeeping for avatar-held weapons (`grok_bo:353,590`,
`a_wpo_parts:8,25` — a data gap, favourable to the peer); `_g.script:1231`
(host actor's own before-hit, avatar fails `IsStalker`, unchanged);
`heli_combat:125` (avatar has no squad, falls through); `xr_conditions.script:220`
`npc_not_actor` (condlist on NPCs); `axr_stalker_panic:175` (panic bark
suppression); `demonized_ledge_grabbing:1524` and `arti_jamming:1067` (§2a);
`ish_kill_tracker:224` and `ui_enemy_health:39` (§2c).

## 3. Candidate mechanisms

### 3a. Engine-side: answer relation / id queries as for the actor — **rejected**

Two possible hooks were read:

- **id.** `CScriptGameObject::ID` returns the object's id and nothing else;
  making it return 0 for an avatar corrupts every table keyed by it in the
  same script (§1). There is no per-call scoping available from C++, and
  setting/restoring state from C++ around a Lua dispatch is the forbidden
  DLL→Lua→DLL shape. Not viable at all.
- **relation.** `npc:relation(x)` is `CScriptGameObject::GetRelationType`
  (`script_game_object_use.cpp:137`) → `CAI_Stalker::tfGetRelationType`
  (`ai_stalker_misc.cpp:94`) → `RELATION_REGISTRY`. The illish gate is a
  *threshold chosen by identity* (`<1` for the actor, `<2` for everyone
  else); no relation value fixes it short of making a neutral peer read as
  friend (≥2) to every NPC. That flips `is_enemy`, crosshair colour, meet
  and dialog availability, `xr_conditions` fight logic, and companion
  targeting — the audit's `is_enemy` inversion again, this time in C++ and
  unscoped. The engine hook that already exists on this path
  (`relation_registry.cpp:150` → `xrr_proxy_goodwill_fallback`,
  `xrr_relation_sync.cpp:207`) is inheritance of *real* quest goodwill, not a
  lie; it is the wrong precedent to extend.

Silent collateral of either: every C++ consumer of the same query changes
(`CEntityAlive::is_relation_enemy`, enemy-manager evaluation, wounded and
help logic), with no scoping. This would be a new row in the substitution
audit, of the worst kind.

### 3b. Lua shim: make an avatar's `:id()` return 0 inside a scoped call — **feasible, rejected**

Checked against luabind, since these are userdata: a class-wide override is
possible. `game_object.id = fn` goes through the class userdata's
`__newindex` (`class_rep::lua_settable_dispatcher`, `class_rep.cpp:1054`),
which raw-sets the key into the class's method table; instance lookup
(`class_rep::gettable`, `class_rep.cpp:190`) consults the instance table, then
the class table, then the C++ getters — so a Lua function stored under `id`
shadows the C++ method for every `game_object`. A per-instance override is
not possible: C++-backed instances have no Lua table, and the userdata is
re-created on every `level.object_by_id` anyway.

Rejected because:

- **Same accessor, two meanings.** Inside the very functions in question the
  avatar's id is also a key: `db.storage[npc:id()].hitted_by == enemy:id()`
  (`xr_danger.lua` `onEvalDanger`), `aggressive_npcs[...]` and
  `fighting_with_actor_npcs[enemy:id()]` (killing-friends →
  `is_enemy_fighting_actor`), `set_script_danger(companion, 7000, target:id(), …)`.
  A 0 there aliases the avatar onto the host actor's storage. The shim cannot
  tell a comparison from a key.
- **Escape.** Ids read inside the window are stored and compared later
  (`killer_id` in stealth_kill_detection, `death_by_id`, Soulslike's
  `draftsman_id`); a leaked 0 later resolves via `level.object_by_id(0)` to
  the host actor.
- **Cost.** `:id()` is the hottest accessor in the script VM (2,279 static
  call sites in the merge); every call in the window becomes a Lua
  trampoline, and each install/restore mutates a shared class table
  (invalidating luabind's operator cache for the whole class).
- It is precisely a hand-rolled lie about an engine fact — the substitution
  the audit exists to catch.

### 3c. Extending `XrrPlayerIdentityCall` — **only one honest extension exists, and it is an engine feature**

The primitive rebinds *references* (`db.actor`, `_G.AC_ID`, `IsStalker`); a
literal has no reference to rebind. The only way to extend its reach is to
turn the literal into the reference before the script compiles: a
**source rewrite at load time**, `== 0` → `== AC_ID` on listed lines. The
engine already has this exact shape — the Lua Variables Unlocalizer text-
rewrites a script in `CScriptStorage::do_file` (`script_storage.cpp:820-`)
from config files under `$game_config$\unlocalizers\`, before compiling.
An `xrr_literals\*.ltx` beside it, one section per script naming the
patterns to rewrite, would be config-only, per-site, and semantically
neutral in single-player (`AC_ID` evaluates to 0).

Evaluated honestly:

- It does **not** reach the site that started this. `illish/patches/*.lua`
  are loaded by stock LuaJIT `require` (`package.path` is set in
  `a_idiots_config.script:1`), which never passes through `do_file`. That
  class needs no engine change at all, though — `package.loaders` is a Lua
  table; see §3e.
- It converts the literal class into the `AC_ID` class; it fixes nothing on
  its own. A scoped identity swap still has to run at each surface (§2a's
  exists; §2b's does not), and it does nothing for §2c.
- The file on disk stops matching what runs — the same trap as the illish
  gotcha, now self-inflicted, for every site listed. Blanket regexes are out
  (`parent_id == 0`, `bone_id == 0`, sentinels), so it is a per-site list in
  a second patching mechanism people must know about.

Verdict: sound; the existing Unlocalizer cannot do it (`script_storage.cpp:887-991`
rewrites `local` declarations only), so it is a new rewrite kind. Built as
the `do_file` half of §3e — not for a `.script` site of its own yet (silent
kills and the corpse action stay deferred) but because the same table serves
both loaders, and one mechanism beats two.

### 3d. Per-mod patches under a documented recipe — **right shape, but the recipe's own bound rejects two of the three candidates**

One `xrr_patch_<mod>.script` per mod (CLAUDE.md), each wrapping the mod's
function and, for a dummy actor, re-asking the part of the body the literal
blocks. Its known failure mode is the one the audit catalogues: the re-ask
replicates a prefix of the mod's logic, which drifts when the mod updates.
The recipe in §5 bounds that: replicate only when the prefix is a few lines.
Applied honestly, that bound rejects Useful Idiots' `is_danger:123` — about
twenty gates precede it (`xr_danger.lua:44-121`: heavy-wounded, hostage,
grenade, safe zone, corpse, hit-perceive, corpse-detection/help-wounded,
story id, then the five this doc first listed); a replica of only the last
five would let safe-zone and story NPCs react to peer gunfire — and the
silent-kill handler, where the literal is the first gate on a ~60-line body.
The recipe survives for sites where the literal really is the last gate; the
`.lua` site goes to §3e, the `.script` sites are deferred.

### 3e. Config-driven load-time rewrite, both loaders — **adopted**

`src/xrGame/xrRazom/core/xrr_script_rewrite.cpp`, driven by
`$game_config$\xrr_rewrites\*.ltx`: one section per script namespace or
`require` module name, quoted `from_N` / `to_N` pairs (`CInifile` keeps a
quoted value verbatim and treats `;` as a comment only outside quotes, so
`== 0` survives). Two entry points share the table:

- `CScriptStorage::do_file` calls `xrr_rewrite_script_source` on the buffer
  the unlocalizer produced, before `load_buffer` — the `*.script` half.
- `CScriptStorage::reinit` installs a C searcher at `package.loaders[2]`
  right after the libraries open, so it precedes every `require` of the VM —
  the `.lua` half. It walks `package.path` like the stock loader, reads the
  file, rewrites, and `luaL_loadbuffer`s under the file's own chunk name.

Each string must occur **exactly once**; a miss or a duplicate logs
`[xrRazom][rewrite] INSTALL FAILED … file runs untouched` and the original
loads (the stock loader for `.lua`, the untouched buffer for `.script`) —
loud on a mod update instead of a silently drifting replica. A replacement
may not add lines, so line numbers hold. With no `xrr_rewrites` folder
nothing registers, the searcher is not installed, and both paths are
byte-for-byte what they were. Semantically neutral in single-player
(`XrrIsPlayerId(0)` is true, `IsPlayerDummy` false). The one cost is §3c's:
the file on disk is not what runs, bounded to the registered sites and the
log line.

History: first shipped as a Lua-side `package.loaders` searcher
(`xrr_lua_rewrite.script`, 77dee930d — `luaopen_package` and `luaopen_io`
are both open, so it needed no engine change and proved the approach on the
peer-gunfire gate), then rebuilt in C++ so the same table also reaches
`do_file`-loaded `.script` files and the install no longer depends on pass-1
file order. The site list is per mod (one ltx per mod); the mechanism is
xrRazom proper.

## 4. Recommendation

**Build the general pieces that are actually missing** — one more scoped
identity surface and a loader for the `.lua` package class — and defer every
literal that would need a whole-body replica.

1. **Danger surface: swap identity at `evaluator_danger:evaluate`, keyed on
   the danger object** (general, reusable). Replace item 3 of
   `patch_combat_ignore_proxy_bypass` — today an `IsStalker`-only wrap of the
   same method — with a wrap that resolves `self.object:best_danger()`, takes
   `dependent_object() or object()`, and for a dummy runs the original under
   `XrrPlayerIdentityCall(avatar, …)`; for any other danger it keeps today's
   `IsStalker`-only class swap rather than calling the original bare —
   `is_danger`'s corpse branch resolves the corpse's *killer* by id and runs
   `IsStalker(killer)` on it (`xr_danger.lua:84`), so an avatar-killed corpse
   would otherwise stop being a danger. That reaches, in one place, the
   inertion table choice
   (`:344`), the inertion condlist (`:366`), `is_danger` (illish's, or
   vanilla's `:283` `db.actor:id()`), and `danger_in_radius:199`. Capture the
   original in `apply()` (Useful Idiots installs its replacements at module
   scope via `require`, before pass 2 —
   `.claude/memory/engine_capture_orig_in_apply_not_file_scope.md`). This is
   the same move the before-hit surface already made; it does not add to the
   substitution pile because the original body runs.
2. **`XrrIsPlayerId(id)`** in `xrr_patch_common`: `id == 0 or
   XrrPlayers():IsPlayerDummy(id)`. Five lines, exported like the other
   helpers. It is the vocabulary §2c needs and the rewrite in step 3 targets;
   it is not a mechanism.
3. **Load-time rewrite (§3e)** in xrRazom proper, its own commit — a gap fix
   for a class, not a mod patch. The Useful Idiots site is one config file,
   `xrRazom/gamedata/configs/xrr_rewrites/xrr_useful_idiots.ltx`, section
   `[illish.patches.xr_danger]`, two exact strings on the one line:
   `dangerObject:id() == 0` → `XrrIsPlayerId(dangerObject:id())` and its
   complement `dangerObject:id() ~= 0` → `not XrrIsPlayerId(dangerObject:id())`.
   Inert where the illish tree is absent — the searcher only fires on a
   `require` of that module. The three §2d sites go into the same file when
   the `is_enemy` realign lands.
4. **Upstream one-token fix** for Useful Idiots: `dangerObject:id() == 0` →
   `dangerObject:id() == AC_ID` (identical in single-player). When it lands
   the registered strings stop matching, the engine logs `INSTALL FAILED` and
   runs the file untouched, and the ltx is deleted.
5. **Deferred, with consequence recorded:**
   - **Silent kills** (`gameplay_silent_kills.script:204/:214`, base, no
     upstream; `stealth_kill_detection.script:98`, 374): a peer's stealth kill
     is judged an ordinary hit — no silent-kill outcome, no
     `npc_on_silent_kill_callback`. No crash, no desync. First candidate for
     the §4.6 escalation.
   - **Killing friends** (`:6`): inert until the death dispatch
     (`xrr_patch_common.script:787`) and `action_process_enemy:enemy_callback`
     run under an identity swap; both are effect-routing surfaces
     (`change_factions_community_num(v_faction, db.actor:id(), …)`,
     `increment_reputation`, `send_tip(db.actor, …)`) and belong to a
     death-surface design, not here (§7).
   - **Corpse action** (`xr_danger.script:629/:642`): a `local` in the action
     with no `db.actor` read; would need an xrRazom unlocalizer row plus a
     ~12-line replica. Consequence: a squad that watches a peer kill its
     member does not force-hostile.
   - **§2c "any player" sites**, tracked here. Tasks are host-authoritative
     and peer participation is already routed per task in
     `xrr_patch_task_guards`; the right fix there is per task using
     `XrrIsPlayerId`, when a task is reported broken, not a sweep.
6. **Taking up a deferred `.script` site** is now an `xrr_rewrites` row plus
   its own test gate — the mechanism exists (§3e), the gate is what is owed.
   Do it when a tester reports the loss (silent kills first), not as a
   sweep; each site still needs a scoped identity swap around it (silent
   kills has one, the corpse action does not).

**Cost.** `xrr_patch_common` (step 1 rework ~30 lines, helper ~5),
`xrr_script_rewrite.cpp` (~170) with a five-line hook in
`script_storage.cpp` (`do_file` + `reinit`), one ltx. No wire change, no
proto bump. One GAMMA test session (host + one peer) for the gates in §6.

**Risks, specific.**

- Step 1 puts `db.actor` = avatar for the whole of `eval_danger`: the
  inertion condlist (`{=actor_enemy}` in `danger_inertion_actor`), the
  `ignore_distance` condlist in `danger_in_radius` (`xr_danger.script:203`),
  and every `npc_on_eval_danger` subscriber. Condlists that read actor state
  now read the avatar's; the avatar carries the peer's full inventory
  (`.claude/memory/engine-avatar-carries-full-inventory.md`), so the answers
  are the peer's, which is the intended semantic. The only subscriber in the
  merge is Useful Idiots' companion hook (`xr_danger.lua:132`), which reads
  the danger and `db.storage` only. Audit the GAMMA `ignore_distance` and
  inertion condlists once during implementation.
- Step 1 runs per NPC per evaluation tick. The existing item 3 already pays
  a `pcall` there; the delta is one `best_danger()` luabind call, and the
  swap itself only when the danger's object is a dummy.
- Step 3's searcher is installed in `reinit`, before any script compiles, so
  no file-order dependency remains; the table is read once per process, like
  the unlocalizer's, so an ltx edit needs a restart, not a reload.
- Step 3's rewrite is exact-string, two strings on one line; a mod update
  that touches the line makes it fail loudly and fall through to the stock
  loader — the 2026-09-05 behaviour, not a crash.
- The rewritten chunk is compiled by `luaL_loadbuffer` in the global
  environment, as the stock Lua file loader does; the `.script` half goes
  through the engine's own `load_buffer` and keeps its namespace sandbox.
- Patch order among our own patches: step 1 replaces item 3 in place and no
  other patch wraps `evaluator_danger:evaluate`, so nothing new goes into
  `xrr_callbacks`' ordered `apply()` list.
- If the silent-kill sites are ever taken up (§4.6), the earlier notes still
  hold: `gameplay_silent_kills.script:72` registers by value, so a wrapper
  must unregister and re-register
  (`.claude/memory/gotcha-registered-callbacks-hold-function-value.md`), and
  374's wrapper sits in front of the base gate, so both must open or neither.
- `xrr_patch_client.script:838` sets `xr_combat_ignore.is_enemy = RETURN_FALSE`
  on the peer, so none of this runs peer-side; that is correct (mirrors are
  dumb) and stays.

## 5. Recipe — patching a literal-`0` site

Written so the next one is mechanical. Applies to a site that is (a) reached
by an avatar on the host, (b) inside a surface that has a scoped identity
swap (before-hit today, danger after step 1), and (c) behavioural.

1. **Confirm it runs.** `debug.getinfo(module.fn, "S")` at `apply()` time
   prints the file that owns the executing body; registration lines can be
   commented out (arti_jamming) or replaced from a `.lua` package (Useful
   Idiots). A grep is not evidence.
2. **Name the file per mod**, `xrr_patch_<mod>.script`, no shared files.
   Gate on the mod's presence (`if not <module> then return end`) so the
   file is inert on vanilla installs.
3. **Wrap at the surface, decide on the identity.** In the wrapper,
   `XrrPlayers():IsPlayerDummy(x:id())` on the actor-shaped argument
   (`shit.draftsman`, the danger object, `who`) is the only test. For
   non-dummies call the original untouched — vanilla must run vanilla's
   body, byte for byte.
4. **Re-ask, do not re-implement.** For a dummy, prefer, in this order:
   - call the original and let it decide everything except the literal, if
     the literal is the *last* gate and guards a line or two — replicate
     those lines only;
   - if the site is a literal inside a `require`-loaded `.lua` package or a
     `.script`, register an exact-string rewrite in `configs/xrr_rewrites`
     (§3e) instead of any replica;
   - otherwise stop and write the site into §2 as deferred — a replica of a
     20-gate prefix (Useful Idiots `is_danger`) or a 60-line body (silent
     kills) is the substitution the audit hunts. This rule is what deferred
     §4.5.
5. **Registration.** If the mod registered by value, unregister the mod's
   function and register the wrapper in its place; if the engine resolves the
   functor by name per call (`_G.CAI_Stalker__BeforeHitCallback`,
   `visual_memory_manager.get_visible_value`), a module-field wrap is enough.
6. **File the upstream change** (`== 0` → `== AC_ID`) with the patch and
   note it in the patch header so the patch can be deleted when it lands.
7. **Log one install line**, `[xrRazom][<mod>] <what> patched`, and one
   `INSTALL FAILED` line when the symbol is missing — the silent-function
   gotcha applies (`.claude/memory/gotcha-silent-functions-leave-no-log.md`).

For a §2c site the recipe is different and shorter: replace the literal
comparison with `XrrIsPlayerId(id)` in a per-task wrap, once that task is
reported broken for peers.

## 6. Test gates (host + one peer, GAMMA)

1. **Danger.** Peer fires one shot near a neutral NPC group at ~20 m, host
   idle out of sight. Expect the group to react (turn, seek cover, or
   approach) as they do for the host firing the same shot, and to **stand
   down on the same clock** — `danger_inertion_actor` gives a non-enemy
   player's `attack_sound` 3 s, not the 45 s an NPC-caused sound gets. Log
   shows the avatar's `attack_sound` danger passing `evaluate` under the swap.
   Control: host performs the same shot — unchanged behaviour.
2. **Safe zone.** Peer fires the same shot inside a safe zone (Rostok bar).
   Expect no reaction, as for the host — this is the gate a prefix replica
   would have skipped (`xr_danger.lua:66`).
3. **Loader.** Host log carries `[xrRazom][rewrite] illish.patches.xr_danger:
   2 site(s) registered from xrr_useful_idiots.ltx` once per process and
   `… 2 site(s) rewritten` once per game start, and
   `debug.getinfo(xr_danger.is_danger, "S").short_src` still names the
   illish file (`.claude/memory/gotcha-illish-replaces-base-functions.md`).

Each gate is also run once with the peer absent to confirm solo behaviour is
untouched (the wrapper takes the non-dummy branch; the rewritten line
evaluates to the same booleans for id 0).

## 7. Not covered here

- Effect routing (who gets the silent-kill XP or callback on their own
  process) — same non-goal as `xrr_draftsman_identity_swap.md` §7.
- The `is_enemy` / `ignore_enemy_by_overrides` realign from the audit —
  depends on this recipe (§2d) but is its own change.
- Peer-side literals: on the peer process `db.actor:id()` is 0 and peer AI
  is suppressed, so no site was found that misbehaves there; UI sites
  (`ui_enemy_health`) are correct as written.
- Soulslike's stored-id classification and the `on_enemy_eval` identity gate
  (PBA), both outside any dispatch window, remain as listed in the earlier
  design.
- **The death surface** — the `npc_on_death_callback` dispatch for avatar
  killers (`xrr_patch_common.script:787`) and
  `action_process_enemy:enemy_callback` under an identity swap — is what
  killing-friends actually needs (§2a). Both carry effect routing (goodwill,
  reputation and tips written against `db.actor`), so they get their own
  design.
- Silent kills and the corpse action — deferred in §4.5 with consequences.
