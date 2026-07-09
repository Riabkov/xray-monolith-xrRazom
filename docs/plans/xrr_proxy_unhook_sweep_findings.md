# Proxy-unhook inventory sweep — findings + migration status

Ran the fan-out sweep from `xrr_proxy_unhook_prompt.md` as a workflow: 8 parallel
agents, one per pattern family (C++ typed checks, C++ dispatch, section/CLSID,
Lua typed hook, Lua ID-keyed, proxy-only impl files, engine comments,
LTX/assets). ~310 tool calls, ~1M tokens. Full raw findings are in the
workflow's journal (not reproduced here) — this doc is the triaged result:
what was migrated now, what's confirmed dead, what's a verified no-op despite
looking suspicious, and what's still genuinely open.

## Migrated this round (uncommitted — awaiting build + in-game test)

1. **`resolve_proxy()` deleted** (`xrr_rpc_player_sync.cpp`) — two independent
   agents confirmed zero call sites (whole-`src/` grep for the literal call).
   Matches the prompt's own suspicion verbatim. Its only reference was the
   definition; the stale include comment ("silence expected resolve_proxy
   miss") was also fixed.
2. **`is_scoped()` → `xrr_dummy_is_scoped(CObject*)`** (new shared helper,
   `xrr_mirror_helpers.h` / `xrr_mirror_apply.cpp`). The two call sites
   (`xrr_ai_broadcast.cpp:990` AI-broadcast scope tier, `xrr_net_manager.cpp:557`
   crow-bubble extension) only ever smart_cast to `CProxyStalker*` — silently
   `nullptr` for an avatar peer, permanently losing the scoped/ADS "scope tier"
   for avatar players. Fixed as a **simplification, not a dual-dispatch**: a
   class-agnostic `CInventoryOwner` → `ActiveItem()` → `CWeapon::IsZoomed()`
   read covers `CProxyStalker` and `CXrrPeerAvatar` identically (both are
   `CInventoryOwner`), so this reads correctly for either class today with one
   code path. Dropped the now-unneeded `xrr_proxy_stalker.h` include from both
   consumer files.
3. **Peer weapon-posture Lua accessors migrated** (`xrr_net_script.cpp`):
   `lua_players_proxy_safemode`/`_strapped` (feed `xrr_patch_meet.script`'s
   NPC greet/"lower your weapon" reaction) only resolved `CProxyStalker*`.
   - Safemode: `CActor::is_safemode()` is already public and the avatar
     already writes the same `m_bSafemode` member `apply_player_state` sets
     from `FLAG_SAFE` — no new state needed, just read it via `smart_cast<CActor*>`
     (covers the avatar for free).
   - Strapped: real gap — avatar never consumed `FLAG_STRAPPED` even though
     it's already on the wire (same byte as `FLAG_SAFE`/`FLAG_AIM`, which the
     avatar does consume). Added `CXrrPeerAvatar::m_xrr_strapped` +
     `xrr_weapon_strapped()` accessor, set in `apply_player_state` — same
     one-line pattern already used for `FLAG_SAFE`. No behavioral effect yet
     (Stage 3 territory for the actual back-sling visual via
     `CWeapon::strapped_mode`) — this only fixes the NPC-greet query.
4. **AFK "gently shove peer" push detector migrated** (`xrr_player_sync.cpp:417`):
   `smart_cast<CProxyStalker*>` → `smart_cast<CEntityAlive*>`. Only
   `Position()`/`g_Alive()` are used, both `CEntityAlive`-level — trivial,
   covers both classes.
5. **`xrr_on_weapon_shot`/ACTOR_SHOTS doc comment fixed** (`xrr_net_rpc.h`) —
   was still describing the now-deleted `resolve_proxy`.
6. **Stale include dropped** (`xrr_mirror_spawn.cpp:35`) — `xrr_proxy_stalker.h`
   had zero actual type usage in that file (only a comment mentioning the
   class name), confirmed by grep before removing.
7. **`xrr_patch_common.script`'s scoped-IsStalker swap widened to cover the
   avatar's clsid too** (`PROXY_CLSID` → also `AVATAR_CLSID = clsid.xrr_avatar`).
   This is the biggest nuance in the sweep — see "The IsStalker swap decision"
   below for the reasoning; this was implemented, not just flagged, because
   the fix is purely additive (cannot regress the proxy or vanilla solo) and
   the static trace of vanilla `IsStalker` makes the alternative (silent
   retirement) provably wrong.

## The IsStalker swap decision (implemented, not deferred)

The prompt flagged this as "a decision, not a rename — measure before
porting." The sweep's Lua agent did the legwork that makes the decision safe
without an in-game probe: vanilla `IsStalker(o, c)`
(`_g.script:2838`, unpacked reference) is an **exact-clsid membership check**
against a hardcoded 4-value list (`script_stalker`, `script_actor`, `stalker`,
`actor`) — it is NOT a C++ inheritance test. `CXrrPeerAvatar` is C++
`CActor`-derived but registers a **distinct script clsid** (`"xrr_avatar"`,
`object_factory_register.cpp:262`), which is not in that list. So
`IsStalker(avatar_obj)` was going to return `false` for exactly the same
reason it returned `false` for the proxy — "the avatar IS a CActor in C++"
does not make vanilla's Lua-level check recognize it. Retiring the swap
outright would have silently regressed 3 vanilla behaviors for avatar peers
that already worked for proxy peers: AI danger-response
(`xr_danger.evaluator_danger:evaluate`), hostile-heli targeting
(`heli_combat:is_enemy`), and anomaly-zone activation
(`CCustomZone_BeforeActivateCallback` — a 5th, previously-undocumented
consumer the sweep found, `patch_anomaly_before_activate_proxy_bypass`).
Widening `PROXY_CLSID`'s membership check to also match `AVATAR_CLSID` is
strictly additive — every existing call site already pre-gates on
`XrrPlayers():IsPlayerDummy(id)`, so this can only ever fire for a player
dummy, proxy or avatar, and cannot change vanilla/solo behavior.
**User-verified in-game (2026-07-10):** hostile heli engages an avatar peer
correctly, anomaly zones still trigger under an avatar, and nearby AI
reacts to the avatar's gunfire/hits (danger-response). Confirmed closed.

## Investigated and downgraded from bucket (a) to (d) — NOT bugs, verified

The workflow's static pattern-matching correctly flagged these as looking like
the "is CActor ≠ is the player" trap, but tracing the actual call chains shows
they're harmless — recorded here so a future sweep doesn't re-flag them:

- **`xrr_on_entity_die`'s `CActor` early-return** (`xrr_alife_send.cpp:491`,
  no `is_player_dummy` pre-check unlike the fixed sibling at line 302).
  Traced all three skipped calls
  (`phys_broadcast().on_object_destroyed`, `XrrPdaSync::on_entity_died`,
  `ai_broadcast().prune_entity`) to their registration sites: none of them
  ever inserts a player-dummy's own ID (they track physics props, NPC
  role-markers, and the NPC ai-broadcast registry respectively — none
  populated for player dummies). Skipping them for a dying avatar is a
  no-op, identical in effect to what happened for the dying proxy (which also
  never registered under its own ID in any of the three). Not a regression.
- **`EmitJoinSync`'s `"stalker_xrr_proxy"` section-prefix check**
  (`xrr_peer_proxy.cpp:436`) doesn't match `"xrr_avatar"` — but avatars never
  reach that line: the preceding `if (smart_cast<CActor*>(o)) continue;`
  (line 429) already excludes them, running *before* the `CAI_Stalker` cast
  that gates entry to the section-check block. Verified correct exclusion by
  class, section-name check is proxy-stalker-only as intended.
- **`xrr_patch_pda.script`'s ranking-loop comment** (line ~452, "the peer's
  proxy carries its mirrored rank so the strict `>` test never counts the
  peer against itself") — the comment's stated mechanism doesn't hold up
  (`se:clsid()` for a `proxy_stalker` CSE was never in vanilla `IsStalker`'s
  hardcoded list either, so the proxy was excluded from this *unwrapped*
  `IsStalker(nil, se:clsid())` call for a different reason than the comment
  claims). Net effect: the avatar (also clsid-excluded) is excluded from this
  loop identically to the proxy. No functional change, comment is just
  imprecise — not worth touching given the scope.
- **`xrr_player_lean.cpp`'s aim-pitch gate** (`XrrPlayerBoneCallback`,
  `CProxyStalker`-only, no avatar equivalent) — NOT a silent feature loss.
  The avatar's spine-bend-while-aiming is already covered by a different,
  more direct mechanism: native `torso_pitch` from the wire is applied
  through the real `r_torso` bone chain (confirmed in the Stage-1 divergence
  table — `torso_pitch ✓ native, no change`). The proxy's `CBoneInstance`
  callback was a workaround for a stalker skeleton that lacks that chain;
  the avatar has the chain natively. **Do not delete `xrr_player_lean.cpp` at
  unhook** regardless — it's shared with NPC mirrors (`xrr_mirror_apply.cpp`,
  `xrr_mirror_registry.cpp`), only the proxy-specific install call site dies.

## Closed since round 1 (2026-07-09, uncommitted — user directed the fix)

- **`xrr_peer_anim.cpp`'s full-body script-anim gestures migrated to the
  avatar, not left as an accepted gap.** `CProxyStalker::play_peer_anim`
  routed full-skeleton motions (guitar/harmonica/eat/sleep/dinamit —
  `bone_or_part != torso-partition`) through
  `CStalkerAnimationManager::add_script_animation`, a stalker-only manager
  `CActor` has no equivalent of. Rather than port that manager, added a new
  `CActor` virtual `xrr_full_body_motion()` (default invalid, mirrors the
  existing `xrr_device_torso_motion` pattern) consulted at the top of
  `g_SetAnimation`: when valid it presets `M_legs = M_torso = M_head` to the
  same clip — the IDENTICAL mechanism vanilla already uses for missile-throw
  states (`M_torso = M_legs = M_head = TW->all_attack_X`), not a new
  invention. Every per-part selection block downstream that could otherwise
  clobber it (legs chain, relaxed-gait/sprint overrides, climb-torso block,
  the detector/PDA device-torso override) was guarded with the same
  `!M_full.valid()` check. `CXrrPeerAvatar::play_use_anim` now branches on
  the motion's `bone_or_part` exactly like the proxy did, routing full-body
  clips to the new override (duration-based release, no manual `PlayCycle` —
  the native `m_current_legs/torso/head` diffing picks it up automatically,
  same as the device-torso mechanism) and torso-partition clips to the
  existing one-shot overlay. Each branch clears the other's stale state
  first so a superseding call never gets silently blocked by a leftover
  hold. `xrr_peer_anim.cpp` itself is now fully superseded — safe to delete
  at Stage 4 with no remaining functional gap.

## Still open — genuinely needs either in-game testing or a design call

- **AFK push mechanic architectural question**: now migrated to be
  class-agnostic, but worth an in-game check whether a real `CActor`-derived
  avatar already gets natural ODE actor-actor collision/push (vanilla-aligned
  by construction) making the whole `PEER_PUSH` RPC redundant for avatar
  peers. Not blocking — the migration is safe either way.

## Stage 4 — bucket (b) deletion EXECUTED (2026-07-10, uncommitted)

User confirmed the full checklist below verified in-game (join both
directions, locomotion/aim/fire/reload/GL/grenade/bolt/detector/PDA/
use-anims, death+ragdoll, save/load ignores avatar, level transition, solo
untouched), then directed the flag-removal step (see the prior "Stage 4 step
1" note) with no separate test pass (no behavior change vs. already-tested
state). This cleared both unhook-sequence gates, so the actual bucket-(b)
deletion below was executed in the same session: 38 files touched, +225/
-2540 lines. `relation_registry_actions.cpp`'s `is_proxy_player()` plumbing
(previously listed as "defer to final sweep") was cleaned up in this same
pass rather than deferred further, since it was already being touched.

The full list actually deleted/simplified is the bucket-(b) list below —
every entry in it that isn't marked "NOT deleted" is now gone. Comment
wording across the affected files was also updated to stop describing
`CProxyStalker` in the present tense (historical/comparative mentions like
"the spawn half of `CProxyStalker::apply_grenade_throw`" were left — they're
accurate context, not live references).

**Remaining low-priority cosmetic item, explicitly NOT done:** ~150 Lua
"proxy"-named variables/functions across the other 13 scripts
(`xrr_patch_disguise.script`, `xrr_patch_wounded.script`, etc.) still use
`proxy`/`proxy_id` naming even though they're already ID-based and
class-agnostic (bucket d, verified correct in round 1). Renaming all of them
to `dummy`/`avatar` is pure cosmetics with real typo risk across ~13 files
for zero functional gain — skipped. Revisit only if it becomes confusing in
practice.

## Confirmed bucket (b) — full Stage-4 deletion list

Recorded here for reference (this is what was actually deleted — see the
section above):

**C++ classes/files** (whole-file delete):
`player/xrr_proxy_stalker.cpp/.h`, `player/xrr_proxy_anim.cpp/.h`
(confirmed fully superseded — its `relaxed_torso_motion`/`relaxed_legs_motion`
helpers were already ported into `ActorAnimation.cpp` per that file's own
"Adopted from the retired proxy" comment), `physics/xrr_remote_phys_sync.cpp/.h`,
`player/xrr_player_lean.cpp` **is NOT on this list** (shared with NPC mirrors —
see above), `player/xrr_peer_anim.cpp` (once the full-body-gesture gap above
is resolved or accepted).

**C++ call sites / declarations dying with the class:**
`stalker_animation_manager_update.cpp:240` (`xrr_proxy_drive_body_anim` call),
`xrr_engine_bridge.h:78` (its declaration), `PHMovementControl.cpp:965` +
`.h:162` (`xrr_AllocateMpActorCharacter`, "player proxies only" per its own
comment), `ai_stalker.h:276,280` (`is_proxy_player()`/`get_remote_velocity()`
virtuals — permanently dead-false once the only override is gone),
`relation_registry_actions.cpp:101,192` and `xrr_relation_sync.cpp:85,224`
(`is_proxy_player()` call sites, verified dead-weight above), the
`CProxyStalker` branches in `xrr_rpc_player_sync.cpp`'s
`handle_player_state`/`_equipped`/`_grenade_throw`/`_died`/`peer_anim` (each
already has a complete, independent avatar branch alongside).

**Registration:** `object_factory_register.cpp:32` (include) + `:261` (ADD
row), `clsid_game.h:26` (`CLSID_AI_PROXY_STALKER`), vcxproj/vcxproj.filters
entries for `xrr_proxy_stalker.cpp/.h`.

**LTX** (`mod_system_xrr_proxy.ltx`): `[stalker_xrr_proxy_base]` +
`[stalker_xrr_proxy]` + all 14 per-faction `[stalker_xrr_proxy_<faction>]`
sections (lines ~25-74). Keep `[xrrazom] avatar_use_actor_class`,
`[xrr_avatar]:actor`, `[xrr_squad_beacon]` (unrelated).

**Lua** (`xrr_patch_common.script`): once verified via in-game IsStalker
testing that both clsids need not coexist forever, `PROXY_CLSID` and its
resolution can drop — but note `AVATAR_CLSID` must stay (it's now load-bearing
for the avatar, not proxy-only scaffolding).

**Assets:** `xrr_proxy_player.omf` is **NOT proxy-only** — confirmed shared
with the avatar (grafted clips resolve on avatar visuals per round-8 test,
and `ActorAnimation.cpp`/`xrr_device_torso.cpp` both consume it). Do not
delete at unhook.

## Bucket (c) — comment/doc wording only

Large volume (~60 hits across engine files, xrRazom C++, and Lua scripts) —
all doc-only, sitting beside already-correct ID-based (bucket d) guards or
already-deleted (bucket b) code. Deferred to the Stage-4 final wording pass
per the unhook sequence; not reproduced item-by-item here (see workflow
journal if needed).

## Bucket (d) — verified class-agnostic, no change

The overwhelming majority of the ~160 Lua "proxy" mentions across the other
13 scripts (`xrr_patch_disguise`, `_wounded`, `_meet`, `_inventory`, `_warfare`,
`_radio`, `xrr_callbacks`, `xrr_net_server`) resolve dummies via
`level.object_by_id`/`XrrPlayers()` ID-keyed accessors and only call generic
`CGameObject`/`CEntityAlive` methods (`:position()`, `:alive()`, `:relation()`,
`:name()`, `:see()`, `:set_relation()`, `:force_set_goodwill()`) on the
resolved object — every one individually verified against a stalker-only-call
risk during the sweep. `xrr_rpc_player_sync.cpp`'s established
`resolve_dummy_object` → class-dispatch pattern and `proxy_section_for_faction`
(the spawn choke point) are both already correct and are the reference
pattern the migrations above followed.
