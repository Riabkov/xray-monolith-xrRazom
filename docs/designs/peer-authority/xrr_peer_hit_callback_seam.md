# Peer-side hit-callback seam

Implementation brief. Phase 1 (post-hit, stalkers + monsters) is the work;
phase 2 (before-hit) and helicopters are specified here but explicitly **not**
part of it.

## Revision 2 — the raise moves to a host echo

The local raise described below was committed (616b18ad7) and worked in-game,
with two faults the local model cannot fix:

- **The bar is always one shot behind.** `ui_enemy_health.hbar` reads
  `obj.health` a frame after the raise, and the host's result takes a round
  trip, so every shot shows the previous shot's health and the first a full bar.
  (A separate fault looked similar: the NPC stream's `HEALTH_THRESH` was `1.0f`
  against a 0..1 health, so mirror health moved only on the ~2.4 s heartbeat —
  fixed in 638adaa08.)
- **The invulnerable gate reads the wrong player's verdict.** `AI_INVULN` is the
  host's flag, and vanilla evaluates `[logic] invulnerable` and the squad
  `invulnerability` condlist against `db.actor`, the host's player. The host
  judges a relayed hit against the peer's relation instead
  (`xrr_handle_peer_npc_hit`), so an NPC only the peer provoked takes the peer's
  damage and shows no bar.

Vanilla answers both. A bullet hit is never applied on the shooter: the bullet
manager packs it into `GE_HIT` for the server (`Level_bullet_manager_firetrace.cpp`),
the server applies it and broadcasts the same packet (`game_sv_base.cpp`,
`GAME_EVENT_ON_HIT`: `OnHit`, then `SendBroadcast`), and each client runs the
victim's `Hit()` on receipt (`CGameObject::OnEvent`, `GE_HIT`) — which is where
`eHit` is raised. For a peer's shot the host is that server:

- after `target->Hit()`, `xrr_handle_peer_npc_hit` sends `PEER_NPC_HIT_ECHO`
  (reliable, to the shooter): the NPC's id, its health after the hit, and the
  relayed `XrrHitWire`;
- `xrr_handle_peer_npc_hit_echo` lowers the mirror's health to that value and
  raises `eHit` with vanilla's scale and gates — 100 × power from a stalker's hit
  memory, the bare power from a monster's `HitSignal`, skipped for a boneless or
  killing hit. The mirror cannot run vanilla's `Hit()` (damage and the before-hit
  chain are the host's), so the health vanilla's client would compute comes from
  the host. It is only ever lowered, since the stream may already be newer, and a
  killing hit parks at `EPS` because death is `NPC_DIED`'s to deliver;
- `xrr_on_mirror_hit` goes back to sending only, and the peer-side
  `invulnerable()` gate is gone: a hit the host drops is never echoed.

Scope is the shooter only. Vanilla broadcasts to every client, but no mirror
raises for the host's own hits either; widening both is a separate question.

This supersedes, below: "no new wire message" and **No new `XrrMsgType`**; "do
not mutate the victim's health" as far as `SetfHealth` goes; the invulnerable
bullet and the raise site under *Files to change*; the "lags one hit behind, by
design" acceptance item; and answer 3's rejection of a host-relayed result (the
peer raises it, so `who` stays the local actor). Phase 2's before-hit raise stays
at fire time in `xrr_on_mirror_hit`; only `eHit` waits for the echo. The echo is
sent only for a hit the host's `Hit()` chain actually applied — health dropped, or
(stalker) the hit memory's `last_hit_time` advanced, which is what survives armour
absorbing the whole loss. A before-hit veto returns ahead of both, and a zeroed
power reaches the binders at amount 0, so neither produces a bar. Two misses are
accepted: a second stalker hit inside one tick whose loss armour absorbs (the
stamp is `dwTimeGlobal`), and a `can_be_harmed = false` monster, whose health
never moves — vanilla raises `eHit` for both, the peer sees no echo. The echo's
`lost` is `conditions().GetHealthLost()`, the value `CEntity::Hit` hands
`HitSignal`, read only behind the applied test since a refused hit leaves the
previous hit's value in it.

## Revision 3 — phase 2, the before-hit functor

Both prerequisites the audit named are in: the mirror health-setter guard
(2cd89a1ac), and the peer-side alife guard — `xrr_client_alife_create_blocked`
on `create` / `spawn_item*` / `spawn_ammo` / `register`, and
`xrr_peer_release_blocked` on `alife():release` / `destroy_object`.

`raise_before_hit`, called from `xrr_on_mirror_hit` behind the gates the relay
already passed, raises `_G.CAI_Stalker__BeforeHitCallback` or
`_G.CBaseMonster__BeforeHitCallback` at fire time. The `CScriptHit` its consumers
mutate is dropped rather than fed back through `ApplyScriptHit`, so the relayed
bytes are unchanged and every mutation and every veto stays the host's, which runs
the same chain on the authoritative NPC. The order matches vanilla: before-hit at
fire time, `eHit` on the echo.

Three deliberate departures, each following from the host being the authority:

- **no invulnerable gate**, where vanilla's `CBaseMonster::Hit` returns before the
  functor — the mirror's flag is the host's verdict against its own player, the
  same fault revision 2 removed from the `eHit` path;
- **no raise on a mirror corpse**, where vanilla's monster path still reaches the
  functor on a dead victim — a peer's corpse shot is a ragdoll shove, relayed for
  physics only;
- **power is the relayed value**, not the rank- and armour-scaled one vanilla
  passes; that arithmetic is the host's, and its result is discarded here anyway;
- **no smart-cover gate**, where a stalker inside a smart cover has the animation
  planner's `m_hit_callback` bound: vanilla skips the whole before-hit block for it
  (`smart_cover_animation_planner.cpp:390-411` returns false after raising `eHit`
  itself with `damage()`), while the peer cannot see the host NPC's cover state and
  runs the functor anyway. An over-grant of before-hit procs, accepted.

What the peer gains on GAMMA, by the classification above: GBO's impact FX, PBA's
before-hit procs, haru's melee XP, the ammo tutorial, and Experience Framework's
kill XP — each already declined on the host by its `xrr_patch_*`, so no half is
counted twice. On vanilla almost nothing changes: of the enabled consumers only
`gameplay_silent_kills` keys on a player draftsman, and the replacement hit it
issues re-enters the mirror branch with a non-actor `who` and is dropped.

## Sequencing — two things come first

1. **The phase 2 audit is done and settles the model** (see *Phase 2 audit*).
   The local-raise model stands, with one seam raising both callbacks: phase 1
   is that seam minus the before-hit block. Build the helper so the before-hit
   raise slots in as a second block, not a second mechanism. On GAMMA the
   hitter-side feedback (Ballistics Overhaul FX, Perk-Based Artefacts procs,
   Skill System XP) lives in phase 2, so phase 2 follows phase 1 as soon as
   both guards below are in.
2. **Mirror health-setter guard — its own commit, landed before this.** The
   GAMMA audits found hit listeners that write victim health from script: one
   post-hit (Mutants Bleeding, see *What actually runs*) and two before-hit
   (Ballistics Overhaul, New Tasks' living-fire, see *Phase 2 audit*). That is
   a general gap — any mod applying damage from a hit listener has the same
   hole — so the fix is structural, not a per-mod patch: refuse script-facing health writes on mirrors
   (`CScriptGameObject::SetHealthEx` and siblings, gated by `xrr_is_mirror_or_corpse`),
   the shape the invulnerable setter already uses to block local writes on
   mirrors, widened to corpses: `g_Alive()` is health > 0, so a positive write
   would revive one locally. Separate clean commit; phase 1 must not ship without it.

## Task

When a peer shoots a mirror NPC or monster, xrRazom relays the hit to the host
and returns from `Hit()` immediately — before *any* of the victim's
script-visible hit surface runs. The relay sits at
[ai_stalker_fire.cpp:277](../../src/xrGame/ai/stalker/ai_stalker_fire.cpp#L277)
and
[base_monster.cpp:472](../../src/xrGame/ai/monsters/BaseMonster/base_monster.cpp#L472);
the engine's `GameObject::eHit` callback is raised further down the same
functions (`ai_stalker_fire.cpp:437` via `CHitMemoryManager::add`,
`base_monster_feel.cpp:266` via `HitSignal`), so one `return` deletes it on the
peer. (Helicopters have the same shape at `Helicopter2.cpp:237` but are out of
scope — see below.)

The visible consequence is a **vanilla** feature that does nothing on a peer:
Settings → Visual → UI/HUD → *Show Enemy Health*. `ui_enemy_health.script`
registers `npc_on_hit_callback` and `monster_on_hit_callback`, both of which
originate from that engine callback. The same silence hits every other consumer
of that callback — `xr_danger`, `xr_combat_ignore`'s bribe reaction,
`axr_task_manager`'s hit tracking — and any mod that listens on it.

The fix is to raise the post-hit callback on the peer for the hit we are about to
relay. For stalkers and monsters it is a pure notification: no return value,
nothing to apply, nothing the host also does that could be double-applied. It
needs **no new wire message** — the relay sender already resolves the victim and
gates on "local actor hit a mirror", so the raise goes inside it. The only
engine-file change is a rename of that sender's call line at the two sites.

Health stays host-authoritative: the peer must not compute or apply damage. The
callback's `amount` is a local pre-mitigation estimate, and the consumers that
matter read `obj.health` (kept current by `ALIFE_NPC_STATE_BULK`) rather than
`amount`.

## Files to change

### 1. `src/xrGame/xrRazom/net/xrr_rpc_npc_hit.cpp`

Anchor: `xrr_send_peer_npc_hit(u16 target_client_id, const SHit& hit)`, line 281.
This one function serves both stalkers and monsters (both engine sites call it),
so both classes are covered by one change.

**Rename it to `xrr_on_mirror_hit` and take the victim object.** After this
change it raises a script callback and then sends; a `send_` name would lie.
Both call sites hold `this`, so the signature becomes
`xrr_on_mirror_hit(CGameObject* victim, const SHit& hit)` and the existing
id-keyed gates read `victim->ID()` — no `net_Find` + `smart_cast` to re-resolve
what the caller already has. The rename touches the definition here, the
declaration in `xrr_engine_bridge.h`, and the two engine call lines (below).
Nothing else references the name except the injection-point example in
`CLAUDE.md` (`xrr_send_peer_heli_hit` and `xrr_send_peer_actor_hit` stay as they
are).

Insert a static helper above it and call it from inside `xrr_on_mirror_hit`
**after** the existing gates (mirror-or-corpse, not-a-dummy, attacker-is-local-actor)
and **before** the `XrrWriter w;` block. The relayed payload must not change.

The helper must:

- **bail unless the victim is alive** (`smart_cast<CEntityAlive*>(victim)->g_Alive()`).
  `is_mirror_or_corpse` admits corpses, and vanilla raises nothing on a dead
  victim — `CHitMemoryManager::add` returns early on `!g_Alive()`;
- **bail if the victim is invulnerable** (`smart_cast<CCustomMonster*>(victim)->invulnerable()`).
  Vanilla gates both classes before the raise: a stalker's `damage_factor` is
  0 when invulnerable, so the binders discard the hit at `amount <= 0`, and
  `CCustomMonster::Hit` never reaches `HitSignal` for a monster. The mirror
  carries the host's flag — `AI_INVULN` lands through `set_invulnerable_direct`
  in `xrr_mirror_apply.cpp` — so the gate costs nothing; the only staleness is
  the window before the first edge arrives, acceptable for a notification;
- bail if `hit.who` is not a `CGameObject` (it is the local actor by the caller's
  gate, but vanilla dereferences unchecked here and we should not);
- for a monster, bail on a boneless hit (`hit.bone() == BI_NONE`): vanilla never
  raises one — `CEntity::Hit` calls `HitSignal` only for a bone, and
  `CBaseMonster::HitSignal` returns on `element < 0` before its raise;
- raise `victim->callback(GameObject::eHit)(...)` with the five vanilla
  arguments (see template below). `CGameObject::callback` is public
  ([GameObject.h:322](../../src/xrGame/GameObject.h#L322)).

`amount` differs by class, because vanilla's does:

- **Stalker** (`smart_cast<CAI_Stalker*>` succeeds): pass `100.f * hit.damage()`.
  The vanilla path is `damage_factor * HDS.damage()` with `damage_factor == 100.f`.
- **Monster** (otherwise): pass the `lost` field the echo carries. Vanilla monsters
  reach `eHit` through `CEntity::Hit` → `CalcCondition` → `HitSignal(lost_health, …)`,
  so their `amount` is the health *actually lost* (0..1), not a ×100 figure.
  `CalcCondition` itself **must not be called here** — it mutates the victim's
  condition, and on a peer that health belongs to the host; the host computes
  `lost` once and puts it on the wire instead.

Both Lua binders early-return on `amount <= 0`, so the value has to be positive
for a real hit; nothing downstream that we care about reads its magnitude — the
class split is there to keep the estimate on vanilla's scale, not because a
consumer needs it.

`local_direction` follows the same split: the world `hit.direction()` for a
stalker (what `memory().hit().add` is given), and for a monster the direction
inverted into the victim's frame, exactly as `CEntity::Hit` builds it before
`HitSignal` (`Entity.cpp:114-117`).

### 2. `src/xrGame/xrRazom/core/xrr_engine_bridge.h`

Rename the declaration at line 134 to the new signature
(`CGameObject* victim, const SHit& hit`; the header's existing
`class CGameObject;` sits at line 458, *after* this declaration, so add one
beside the `struct SHit;` at line 133) and rewrite its comment: the callers are
`CAI_Stalker::Hit` and `CBaseMonster::Hit` (the current comment says
`CEntityAlive::Hit`, which is wrong), and the function now raises
`GameObject::eHit` on the mirror before relaying `PEER_NPC_HIT`. Update the
"PvP companion to …" reference at line 142 to the new name.

### 3. Engine call sites — one call line each

`ai_stalker_fire.cpp:279` and `base_monster.cpp:478`: change the call line to
`xrr_on_mirror_hit(this, *pHDS);`. No other edit at either site — the guard and
the `return` stay exactly as they are.

## Template to follow

**The raise itself — copy this shape from `hit_memory_manager.cpp:115`** (the
vanilla `eHit` site for stalkers; `base_monster_feel.cpp:266` is the same call
with the same five arguments):

```cpp
	object().callback(GameObject::eHit)(
		m_object->lua_game_object(),
		amount,
		vLocalDir,
		smart_cast<const CGameObject*>(who)->lua_game_object(),
		element
	);
```

**Where it goes — the existing sender, whose gates you reuse verbatim** (this is
today's `xrr_send_peer_npc_hit`, `xrr_rpc_npc_hit.cpp:281`; insert between the
last gate and the writer):

```cpp
void xrr_on_mirror_hit(CGameObject* victim, const SHit& hit)
{
    XrrNetManager* mgr = XrrNetManager::get();
    if (!mgr || mgr->is_host() || !mgr->is_session_active()) return;

    const u16 target_client_id = victim->ID();

    // Must be a mirror NPC or a mirror corpse — not a player dummy (those are
    // peer avatars, not NPCs). ...
    if (!mgr->mirrors().is_mirror_or_corpse(target_client_id)) return;
    if (mgr->dummies().is_dummy_local(target_client_id)) return;

    // Attacker must be the local actor (not another NPC or an explosion).
    if (!g_pGameLevel) return;
    CObject* local_actor = Level().CurrentEntity();
    if (!local_actor || hit.who != local_actor) return;

    // ← the raise goes here

    XrrWriter w;
    w.w_u64(mgr->get_my_snetid());          // sender netid → host resolves peer proxy
    w.w_u16(target_client_id);              // shared id space: the host's id for this NPC
    XrrHitWire::from(hit).write(w);

    mgr->send_to_host_reliable(XrrMsgType::PEER_NPC_HIT, w.buf);
}
```

## What actually runs when the callback fires

Worth knowing before you touch it, because "raise a callback on a mirror" sounds
riskier than it is.

Mirrors **do** carry the vanilla binder: `script_binding` comes from the NPC's
own section and neither `CScriptBinder::net_Spawn` nor `CScriptBinder::reinit`
is gated, so `motivator_binder` exists, `motivator_binder:reinit` has written
`db.storage[id] = {}`, and `self.st` is that table. What mirrors do *not* get is
binder updates — `CCustomMonster::shedule_Update` returns early for mirrors
([CustomMonster.cpp:366](../../src/xrGame/CustomMonster.cpp#L366)) and
`CGameObject::shedule_Update` skips `CScriptBinder::shedule_Update` for them
([GameObject.cpp:1119](../../src/xrGame/GameObject.cpp#L1119)) — so `xr_logic`
never sets up schemes on a mirror.

So `motivator_binder:hit_callback` runs with `st.active_scheme`, `st.combat`,
`st.combat_ignore` and `st.hit` all nil: every `xr_logic.issue_event` branch is
skipped. What remains is `xr_wounded.hit_callback(obj:id())` (indexes
`db.storage[id].wounded`, nil on a mirror, guarded) and the
`SendScriptCallback("npc_on_hit_callback", ...)` tail we are after. The monster
binder (`generic_object_binder:hit_callback`) is the same shape and shorter.

The registered consumers on a mirror all write peer-local tables that no mirror
AI reads: `xr_danger` (`script_danger[id]`), `xr_combat_ignore`
(`db.storage[id].hitted_by`), `axr_task_manager` (`tagged_by_actor`),
`xrs_facer` (returns — no `.facer` on a mirror), the MP transparent-GG ignore
list. `ui_enemy_health` passes its `who:id() ~= 0` gate because the peer's local
actor is id 0.

The `db.storage[id]` presence above is verified by reading the binder, not by
running it — still confirm in-game, because a nil there makes
`xr_wounded.hit_callback` take the process down.

**GAMMA post-hit consumers** (the vanilla list above is not the whole surface).
A sweep of the GAMMA MO2 set for `npc_on_hit_callback` /
`monster_on_hit_callback` registrations finds ten scripts. All but one are
peer-safe: G.A.M.M.A. AI Rework (`schemes_ai_gamma`) and Fair Autocomplete's
kill tracker write peer-local tables; Perk-Based Artefacts gates on
`who:id() == AC_ID`, so it runs on exactly the machine that owns the artefacts
(peer: local actor; host: the avatar fails the gate); Hit Effects and the Voiced
Actor variants are cosmetic; Body Health System has its registration commented
out; Stealth Overhaul's `xr_danger` / `xr_combat_ignore` match the vanilla
shape. The exception is **Mutants Bleeding** (`arszi_mutant_bleeding`): its
`monster_on_hit_callback` starts a per-monster bleed loop that calls
`monster:set_health_ex(...)` every tick. Its companion `monster:hit(h)` (the
monster as its own draftsman) is swallowed by the sender's attacker gate; the
direct health write is not, and would fight `ALIFE_NPC_STATE_BULK` on a mirror.
That is why the health-setter guard is a prerequisite (see *Sequencing*) — it
covers this and every mod in the same class, and no `xrr_patch_arszi_bleeding`
is wanted.

## Constraints (must not violate)

- **Engine-file edits are one call line per site.** Two call lines change
  their function name and pass `this` instead of `ID()`; no logic is added at
  the `Hit()` sites — the sender already has the guard, and that is where the
  raise lives.
- **The mirror health-setter guard lands first, as its own commit.** Do not
  fold it into this change and do not substitute a per-mod patch for it.
- **Never gate on `Local()` / `Remote()`.** The sender's existing predicates
  (`mirrors().is_mirror_or_corpse`, `dummies().is_dummy_local`) are the gate.
- **Do not mutate the victim's health or condition on the peer.** No
  `CalcCondition`, no `SetfHealth`, no `inherited::Hit`. Mirror health arrives via
  `ALIFE_NPC_STATE_BULK` and is the host's to own.
- **Do not change the relayed payload.** The raise must sit before the
  `XrrWriter` block and leave `hit` untouched; the host must receive exactly the
  bytes it receives today.
- **No new `XrrMsgType`.** Nothing new goes on the wire, so none of the
  four-location message symmetry applies here.
- **No corpse raises, no invulnerable raises.** `is_mirror_or_corpse` admits
  dead bodies; require `g_Alive()`. Vanilla is silent on an invulnerable victim
  for both classes; require `!invulnerable()`.
- **No Lua changes.** `ui_enemy_health.script` is vanilla and stays vanilla;
  never edit an install's `gamedata` — repo edits only, under
  `xrRazom/gamedata/scripts/`.
- **Comments say why, not what happened.** One line on the mechanism (the relay
  returns before the victim's own `Hit()` body raises this), matching the density
  of the surrounding file. No dates, no session narrative.
- **Run `.\check-cpp.ps1` after every C++ edit.** Do not run `build.ps1` — the
  user triggers builds.

## Acceptance criteria

- With *Show Enemy Health* enabled, a peer shooting a mirror stalker sees the bar
  with the correct `character_name()`, and a mutant with the correct
  encyclopedia name.
- **The bar lags one hit behind, by design.** `ui_enemy_health.hbar` samples
  `obj.health` on the frame after the hit, before the host's `AI_HEALTH` delta
  for that shot has arrived, so each shot displays the health as of the
  *previous* shot and the killing shot never shows a near-empty bar. This is
  inherent to raising locally against host-owned health and is accepted;
  deferring the bar to the health update is not wanted.
- Host behaviour is unchanged, and single-player is unchanged — the sender's
  first line already returns when there is no session or when this machine is the
  host.
- The peer's mirror loses **no** health as a result of the raise; all health
  change still arrives from the host.
- Shooting a mirror **corpse** raises nothing and still relays the ragdoll shove
  exactly as today.
- `npc_on_hit_callback` fires once per peer bullet — once per `Hit()`.
- An invulnerable mirror (story NPC with the host's `AI_INVULN` flag set) shows
  no bar and raises nothing, as in single-player.
- `xr_danger` / `xr_combat_ignore` listeners firing on the peer must not desync
  the mirror's AI: mirrors take their state from the host, so confirm in-game
  that a peer shooting an NPC does not make the peer's mirror behave differently
  from the host's NPC.
- One known host/peer asymmetry to check, not to fix here: `xr_combat_ignore`
  cancels an active `xr_bribe` only when `who:id() == AC_ID`. That is true on the
  peer (local actor) and false on the host (the attacker there is the avatar),
  and `xr_bribe`'s state is `m_data.bribe`. Confirm in-game whether a peer's
  shot during a bribe leaves the two machines disagreeing.
- A second asymmetry, closed by revision 2's applied test: the host's before-hit
  chain — including the identity-swapped mod callbacks in `xrr_patch_common` — can
  veto the hit (`return false`, no host raise) or zero its power (host raises with
  amount 0, which every binder discards). Neither reaches the peer now, because
  neither moves health or the hit memory and so neither is echoed.

## Phase 2 audit — before-hit consumers across the GAMMA set

Sweep of every `npc_on_before_hit` / `monster_on_before_hit` registration and
every direct override of `_G.CAI_Stalker__BeforeHitCallback` /
`_G.CBaseMonster__BeforeHitCallback` under the GAMMA MO2 root, resolved against
the profile's `modlist.txt` (duplicate scripts: the higher-priority copy is the
one classified; "Unjam Reload" wins over Weapon Parts Overhaul and has the
`arti_jamming` registrations commented out, so that mod drops out). Disabled in
this profile and therefore listed, not classified: No more companions friendly
fire, Mutants Bleeding, Pre-0.9.3.1 Saves Fix, Fuji's ISG Teleport, Duty
Expansion, Mugging Squads, No logs / Log spam remover (the last two replace
`_g.script` but keep the two functors verbatim). Other profiles may enable
them; Mutants Bleeding in particular is why the health guard exists.

**The finding that changes the model: on GAMMA, player damage to stalkers is
not applied by the engine hit at all.** Ballistics Overhaul (`grok_bo`, the
Close Quarter Combat copy wins) computes the whole ballistic result inside
`npc_on_before_hit`, writes it with `npc:set_health_ex(npc.health - life_remove)`,
fires Perk-Based Artefacts' before-hit / on-hit / on-death hooks itself
(`PBA_obh` / `PBA_ohc` / `PBA_odc`), plays the hit FX, degrades a per-bone armour
table, and then sets `shit.power = 0.0001` so the engine applies nothing. Today
that runs on the host for a peer's relayed hit under `xrr_patch_common`'s
identity swap (the weapon resolves through the wire's `weaponID` to the
avatar's mirrored gun; barrel parts come from the peer's m_data). So on GAMMA a
peer's shot already goes through before-hit once, on the host, correctly. What
the peer never gets is the *hitter-side* half: GBO's impact FX, PBA's on-hit
procs, haru's melee XP, the ammo tutorial. Phase 2 is where the peer's combat
feedback lives on GAMMA, not phase 1.

### Classification

Class key: **M** = mutates `shit` only; **O-player** = observation whose side
effect belongs to the hitter; **O-world** = observation whose side effect
belongs to the world (host); **F** = fused. "Peer copy" = what happens if the
peer raises the callback on a *copy* of the hit and relays the original.

| Consumer (winning copy) | Class | Peer copy, with the health guard in place | Host today (identity swap) |
| --- | --- | --- | --- |
| `grok_bo` stalker | F: scaling + `set_health_ex` + PBA hooks + FX + armour table | health write refused; FX and `PBA_ohc` run for the peer (gain); armour table peer-local, unused | applies the damage; `PBA_obh` / `PBA_ohc` / `PBA_odc` declined by `xrr_patch_pba` at `process_artefacts` (`docs/gamma/mods/perk_based_artefacts.md` §4b) |
| `grok_bo` monster | M | discarded | applies |
| `grok_additional_storyline_npc_invincible` | M | discarded | applies |
| `hxf_tough_important_npcs` | M | discarded | applies |
| `half_damage` (Axes) | M, reads local active item | discarded | applies with the avatar's active item |
| `grok_no_npc_friendly_fire` | M, NPC-vs-NPC only | returns (draftsman is the player) | returns |
| `haru_skills` | F: strength XP + melee multiplier | XP lands on the peer (gain); multiplier discarded | declined by `xrr_patch_skills` |
| `perk_based_artefacts` before-hit | F: perk procs + power mutation | procs for the peer's own artefacts (gain); mutation discarded | declined by `xrr_patch_pba` at `process_artefacts`; for stalkers GBO stubs this callback and dispatches the perks itself (row above) |
| `perk_based_artefacts` `enable_enemy_on_hit` | O-player | breaks the peer's own invisibility (correct) | declined by the `xrr_patch_pba` rebuild |
| `npe_gamma_tutorial_ammo_mcm` | O-player | arms the peer's tutorial (correct) | declined by `xrr_patch_npe_tutorial` |
| `wepl_hit_effect` | O-player, cosmetic | hit sound for the peer (gain) | plays at the avatar — cosmetic double, acceptable |
| `visual_memory_manager` (Stealth) | O-world, `marked[]` | peer-local table, no mirror AI reads it | correct |
| `grok_sin_allied_to_mutants` | O-world, `void_pact[]` | peer-local, harmless | correct |
| `grok_killing_friends_reduces_goodwill` | O-world, `aggressive_npcs[]` | peer-local, harmless | **defeated**: tests literal `id() == 0`, see gaps |
| `gameplay_peace_zone` (160) | O-world | peer-local crime bit, harmless | handled by `xrr_patch_rostok_peace_zone` |
| `tasks_brain_game` / `tasks_gambling_with_life` (NTA) | O-world, task m_data registry | writes the peer's own copy of task state; host copy is authoritative | correct |
| `tasks_mystery_of_the_swamps` | O-player, particles | cosmetic (gain) | cosmetic |
| `tasks_the_living_fire` | F: `power=0` + `set_health_ex(1)` + kills the hitter + finale release/spawn/info | health write refused; the revenge **crashed** (`spawn_helper` indexes `alife_create`'s nil) — `xrr_patch_nta` makes `spawn_at_position` inert on a peer and skips the finale there; the revenge kills the peer's own actor | revenge skipped for a peer's shot by `xrr_patch_nta` (its time event would burn the host); finale applies, but `give_info` under the swap lands on the avatar, not actor 0 — needs the avatar to forward info to the local actor |
| `xcv_phantoms` | O-world, `alife_release_id` | `spawned_phantoms` is filled only by this machine's own spawns; release path is the peer-side alife guard's class | correct |
| `drx_da_main` | keyed on an anomaly draftsman | never the player; n/a | n/a |
| `gameplay_silent_kills` (vanilla) | F: replaces the hit (`draftsman = weapon`, power 100) + veto | replacement hit hits the mirror branch with a non-actor `who` and is dropped; veto ignored; original relays — no change | **defeated**: tests literal `id() == 0`, see gaps |
| `txr_mines` (vanilla) | keyed on a mine draftsman | never the player; n/a | n/a |

Nothing in the enabled set overrides the two `_G` functors except xrRazom's own
identity-swap wrapper.

### Answers

1. **Mutation / observation / fused.** Pure mutation: six consumers, all
   host-side already, all harmless as a discarded peer copy. Pure observation:
   eleven; the player-owned ones are exactly the four that already have a
   host-side decline (`xrr_patch_skills`, `_pba`, `_npe_tutorial`,
   `_rostok_peace_zone`) plus two cosmetics. Fused: four (`grok_bo` stalker,
   `haru_skills`, PBA before-hit, `tasks_the_living_fire`). In every fused case
   the mutation half belongs to the host and the observation half to the
   hitter, so "run the whole thing on both machines, discard the mutation on the
   peer, decline the observation on the host" splits them cleanly — the
   per-mod host declines that exist are precisely that split's host side.
2. **Can the peer run the pre-callback hit locally and relay the un-mutated
   one?** Yes, on two conditions, both structural and both already named:
   - the **mirror health-setter guard** — no longer just the Mutants Bleeding
     fix; `grok_bo` and `tasks_the_living_fire` write victim health *inside*
     before-hit, so without the guard a peer-side raise damages a mirror on
     every shot;
   - the **peer-side alife create/release guard** (BLOCKER_PLAN B4) — the
     living-fire finale and phantom release reach `alife` from the callback.

   What stays lost under this model is the player-owned *mutation* half: haru's
   melee multiplier and PBA's damage perks are discarded on the peer and
   declined on the host, as they are today. Relaying the mutated hit instead
   would double every world mutation (`grok_bo`, invincibles, companions) on
   the host, so it is not an option. Making those perks count needs the host to
   evaluate them with the peer's skill and artefact state — a per-peer-state
   problem (see the peer progress-credit design), not a hit-seam one. Record it
   as a known gap; do not solve it here. (A design that carries the peer's
   *result* instead of its state: `xrr_peer_hit_scale.md`.)
3. **One seam for both raises.** Yes. `xrr_on_mirror_hit` copies the hit,
   raises the before-hit functor on the copy exactly as the engine does
   (`_G.CAI_Stalker__BeforeHitCallback` / `_G.CBaseMonster__BeforeHitCallback`
   through `CScriptHit`, result discarded — the host decides vetoes), raises
   `eHit` with the copy's post-callback power as `amount` (vanilla order and
   vanilla scale, for free), then relays the **original**. One gate set, one
   engine call line per site, no wire change. A host-relayed post-hit result
   was considered and rejected: it adds a message and a round trip, and loses
   the `who == local actor` identity every player-owned consumer keys on.

### Consequences for phase 1

- The local-raise model stands; phase 1's shape is the phase 2 shape minus one
  raise. Build the helper so the before-hit raise is a second block in the same
  function, not a second mechanism.
- The health guard is a prerequisite for **both** phases. The peer-side alife
  guard (B4) is a prerequisite for phase 2 only.
- Phase 2 can follow phase 1 immediately once both guards are in; no further
  audit is needed for the enabled set. Re-run the sweep when GAMMA moves.

### Experience Framework (tester mod, not in this profile)

Experience Framework v2.1 Update 2 (Orleon) is extracted into the GAMMA mods
folder as `Experience Framework v2.1 Update 2 - Orleon`, disabled; enable it in
MO2 to test. Its kill XP is a before-hit consumer: `enemy_hit_registrator`
records the last attacker per victim (the player when the draftsman id is
literal 0 or the actor's active weapon), and a 500 ms `actor_on_update` poll
awards XP once the victim is dead. Levels grant skill points spent on
actor-local buffs; traits are items. Its NPC Leveling System overrides both
`_G` before-hit functors at file scope (our identity-swap wrap lands later, at
game start, so it stays outermost) to scale damage by level difference, and
keeps every NPC's level under an `nls_storage` sub-table.

- **Today:** a peer earns zero kill XP (before-hit never fires on a mirror);
  every other XP source already works peer-locally. The host is correct: a
  peer's kill arrives with the avatar as draftsman, neither 0 nor a companion,
  so the host earns nothing, or half as an assist if it also hit the target.
- **Phase 2 fixes it with no mod patch:** on the peer the draftsman is its own
  actor, id 0; the mirror's death flips `alive()`, the poll fires, and XP,
  levels and skill points land in the peer's own table. Bonuses need no sync.
- **Persistence — done, via a manifest sub-key filter.** Its state lives in the
  `experience_framework_savedata` m_data key, which six of its scripts write.
  Peers never save, so the key had to join the `xrr_peer_mdata` manifest, but it
  cannot be carried whole: it also holds `nls_storage` (host-authored, every
  NPC's level, by far the largest part) and `enemy_last_hits` (kill-credit
  bookkeeping that expires in seconds). The mechanism is `sub_filter` +
  `register()` in `xrr_peer_mdata.script`, where `apply` merges the named
  sub-keys into the live key instead of replacing it so the peer's locally
  rebuilt `nls_storage` survives; the mod's own list — `XP`, `skills_savedata`,
  `traits_savedata`, `tasks_manager`, `potion_xp_buff` — is declared by
  `xrr_patch_experience_framework.script`. General mechanism: any mod that packs
  world and player state under one key registers a sub-list from its own patch.
- **NPC levels on the peer — known gap, accept for now.** The peer's copy does
  not stay empty: `npc_on_net_spawn` registers every mirror it sees, and
  `GetBaseNPCLevel()` is a `math.random` over the level's configured band (plus
  prestige), so both machines hold a level for the same NPC and they disagree.
  The peer's per-kill XP multiplier (`GetDifferenceEXPMultiplier`, ±0.2 per 5
  levels) is computed against its own roll, its target bar shows that level, and
  with the mod's damage system enabled incoming damage scales by it too. Base XP
  is unaffected — an unknown victim only drops the multiplier. A fix is host→peer
  per-NPC state, the per-entity m_data class, not a new message; carrying
  `nls_storage` in the peer blob would preserve the divergence instead of fixing
  it, which is why `sub_filter` leaves it behind.

### Gaps found in passing (host side, independent of this seam)

Consumers that identify the player as literal `shit.draftsman:id() == 0`
instead of `AC_ID` are not reached by the identity swap, so a peer's hit never
counts: `gameplay_silent_kills` (peers can never stealth-kill) and
`grok_killing_friends_reduces_goodwill` (a peer shooting a friendly is never
recorded as aggression). Same class as the NPC-danger literal-zero already fixed
through `xrr_lua_rewrite`; the shipped rewrites cover only `trader_autoinject`
and Useful Idiots. Separate gap commit, one rewrite entry each.

## Out of scope

- **Helicopters — do not raise `eHelicopterOnHit` on the peer.** Two reasons,
  both structural:
  - A mirror heli's health is never synced. `HELI_STATE` carries pose plus three
    flag bits (dead / has_enemy / flaming) and nothing else, so
    `ui_enemy_health` — which reads `obj:get_helicopter():GetfHealth()` for
    helis — would show the spawn value forever. The bar needs a health float in
    the existing `HELI_STATE` payload (proto bump, no new slot) before a raise
    is worth anything.
  - Unlike stalkers and monsters, the heli's Lua binder **ticks on a mirror**:
    the `GameObject.cpp:1119` gate covers only `xrr_is_mirror_npc` and
    `xrr_is_player_dummy`, and a mirror heli is neither (`xrr_is_mirror_heli`
    is its own registry; `Helicopter.cpp` says as much — "the peer's ph_heli
    Lua scheme still runs"). So `heli_binder:on_hit` is not a pure notification
    there: `st.hit` can be live and run `xr_hit`'s section switch (condlists
    that `+info`, which syncs bidirectionally), it sets `heli_fire.enemy`,
    writes `save_var(db.actor, "heli_enemy_flag", true)` into the peer's own
    pstor, and sets `hitted_by`. That is the same "runs on both machines"
    hazard that defers phase 2, and needs the same consumer audit.

  `xrr_send_peer_heli_hit` and `Helicopter2.cpp:237` stay untouched.

- **The before-hit half — phase 2, do not implement here.**
  `_G.CAI_Stalker__BeforeHitCallback` / `_G.CBaseMonster__BeforeHitCallback`
  (raising `npc_on_before_hit` / `monster_on_before_hit`) are skipped by the same
  early return, but that callback returns a bool and mutates `shit.power`, so
  raising it on the peer means it runs on both machines. Relaying the peer's
  mutated hit double-scales damage; relaying the pre-callback hit is correct but
  runs every consumer's arithmetic twice, which is only safe if none of them has
  a side effect. Some mods fuse observation and mutation in one function
  (`haru_skills.creature_on_before_hit` awards melee XP *and* multiplies power in
  the same six lines), so there is no way to run half of it. The audit under
  *Phase 2 audit* resolves this: run the whole callback on a copy on the peer
  and discard the mutation, relay the original, and let the existing host-side
  declines drop the player-owned observation half. Phase 2 then needs the two
  guards named there and nothing else new.

  **Consequence to state plainly: phase 1 does not fix Experience Framework's
  kill XP or haru_skills' melee XP.** Both register on `npc_on_before_hit` /
  `monster_on_before_hit`, not on the post-hit callback.

- PvP: `PEER_ACTOR_HIT` and hits on peer avatars.
- `xrr_patch_skills.script`'s host-side decline — leave it exactly as it is;
  it is the correct behaviour until phase 2 lands.
- Experience Framework persistence — the manifest sub-key filter and the NPC
  level gap, both under *Experience Framework* in the phase 2 audit. Separate
  work, independent of this.
