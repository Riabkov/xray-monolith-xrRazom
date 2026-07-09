# Weapon-state channel gap — AI_WEAPON_STATE vs vanilla GE_WPN_STATE_CHANGE

Investigation doc, written 2026-07-09 during the actor-avatar pivot
(`actor-avatar-pivot` branch, round 7 = ff57bbe7a landed). Read-only research
session; nothing in this doc has been implemented yet. Companion paste-ready
prompt: `xrr_weapon_state_channel_prompt.md` (same folder).

Reference style: refs into xrRazom files are symbol anchors (grep the named
function — that code drifts every round). Engine `file:line` refs are as of
2026-07-09; grep the symbol if one doesn't land.

## The finding

Vanilla already has one unified, wire-transparent channel for weapon/item
action-state transitions (fire, reload, switch, aim, bore, throw), and it is
**not dormant MP-only code** — it runs today in Anomaly SP for the local
player's own weapon, just short-circuited to same-process delivery because
`psNET_direct_connect` is always true (see prior-session investigation, not
repeated here).

`CHUDState::m_hud_item_state` (`src/xrGame/HudItem.h:45-82`) is one enum
reused across item classes: `CWeapon::EWeaponStates` layers on
`eFire/eFire2/eReload/eMisfire/eSwitch/eSwitchMode/eAimStart/eAimEnd`
(`Weapon.h:187-197`); `CMissile::EMissileStates` (grenade/knife-throw base)
layers on `eReady/eThrow/eThrowStart/eThrowEnd` (`missile.h:12-17`) onto the
*same* base enum.

State transitions push one event:

```cpp
// Weapon.cpp:2208-2233
void CWeapon::SwitchState(u32 S)
{
    if (OnClient()) return;
    SetNextState(S);
    if (CHudItem::object().Local() && !CHudItem::object().getDestroy() && m_pInventory && OnServer())
    {
        NET_Packet P;
        CHudItem::object().u_EventGen(P, GE_WPN_STATE_CHANGE, CHudItem::object().ID());
        P.w_u8(u8(S));
        P.w_u8(u8(m_sub_state));
        P.w_u8(m_ammoType);
        P.w_u8(u8(iAmmoElapsed & 0xff));
        P.w_u8(m_set_next_ammoType_on_reload);
        CHudItem::object().u_EventSend(P, net_flags(TRUE, TRUE, FALSE, TRUE));
    }
}
```

Receive side calls back into the exact same class hierarchy:

```cpp
// HudItem.cpp:160-172, 174-177
void CHudItem::OnEvent(NET_Packet& P, u16 type)
{
    switch (type) {
    case GE_WPN_STATE_CHANGE: { u8 S; P.r_u8(S); OnStateSwitch(u32(S), GetState()); } break;
    }
}
void CHudItem::OnStateSwitch(u32 S, u32 oldState)
{
    m_lastState = oldState;
    SetState(S);
    if (object().Remote()) SetNextState(S);
    switch (S) {
    case eBore: /* sound + anim side effects */ ...
    // per-state side effects (sounds, anim triggers) live HERE, not in SetState
    }
}
```

`OnStateSwitch` is strictly more than `SetState` — it also plays the
per-state sound/anim side effects (`Weapon.cpp:3200` overrides add more:
reload/fire/misfire sounds). **`SetState` alone is silent bookkeeping.**

## What xrRazom does today (the duplication)

`CXrrPeerAvatar::apply_weapon_state` (`xrr_peer_avatar.cpp`), driven
by the `AI_WEAPON_STATE` bit (in `xrr_net_rpc.h`) on `PLAYER_STATE`, calls
`w->SetState(CWeapon::eReload)` / `w->SetReloadState(substate)` /
`w->SetState(CWeapon::eIdle)` directly — raw state bookkeeping, bypassing
`OnStateSwitch` entirely. The smoking gun that this is a real gap, not just
a style choice:

```cpp
// xrr_peer_avatar.cpp, apply_weapon_state — eReload branch
if (weapon_state == CWeapon::eReload)
{
    // Begin edge only (substate deltas re-enter here): one reload sound
    // per reload, positional at the weapon (GetHUDmode false → 3D).
    if (w->GetState() != CWeapon::eReload)
        if (auto* wm = smart_cast<CWeaponMagazined*>(w))
            wm->xrr_play_reload_sound();
    w->SetState(CWeapon::eReload);
```

`xrr_play_reload_sound()` is a **hand-written substitute** for exactly the
side effect `OnStateSwitch`'s `switch(S)` block already provides for free on
a real `CWeapon`. This is the same class of symptom
[[feedback_vanilla_alignment_smell]] flags: a hand-rolled re-implementation
sitting next to a vanilla mechanism that already does the job, because the
vanilla mechanism's entry point (`SwitchState`/`u_EventGen`) never fires for
a peer's weapon on our transport — only its output shape got reproduced.

Related but **not** part of this gap (checked, correctly separate):
- `ACTOR_SHOTS` (`xrr_net_rpc.h:347-356`) replays shell count from
  `CWeaponMagazined::OnShot`, not from the state enum — `GE_WPN_STATE_CHANGE`
  only marks "entered `eFire`", it carries no per-shot data. Keeping shot
  replay on its own reliable per-shell channel is correct; `eFire`/`eFire2`
  transitions are a reasonable candidate to fold in alongside reload, but
  the shot-count stream itself should not move.
- `fire_mode`/`gl_mode` on `PLAYER_EQUIPPED` (`apply_equipped` in
  `xrr_peer_avatar.cpp`)
  split into two different verdicts on closer inspection (corrected
  2026-07-09, same day — see "Correction" section below):
  - **Fire mode** (single/burst/auto): genuinely local-only in vanilla.
    `kWPN_FIREMODE_PREV/NEXT` call `PlayAnimFireModeSwitch()` directly
    (`WeaponMagazined.cpp:1244-1259`), which only plays a local HUD anim and
    calls `UpdateFireMode()` off the local animation-end timer
    (`OnAnimationEnd`'s `case eSwitchMode`, `WeaponMagazined.cpp:1036-1038`)
    — no `SwitchState`/`u_EventGen` anywhere in that chain. Correctly
    separate from the `AI_WEAPON_STATE` gap.
  - **GL mode**: NOT a gap-free config bit — it IS the same class of
    duplication as `AI_WEAPON_STATE`. See "Correction" section.
- `PLAYER_GRENADE_THROW` covers the spawned projectile, a `net_Spawn`'d
  physics entity independent of the weapon-state enum even in vanilla (per
  the interpolation investigation) — the *throw pose* is a legitimate future
  consumer of this same consolidation (see follow-up prompt Item 2), but the
  projectile spawn itself is unrelated.

## Why this happened (not a mistake, a sequencing gap)

Round 7 (`ff57bbe7a`) needed reload/fire/GL replay working under time
pressure and reached for the same pattern the proxy already used
(`CProxyStalker::apply_weapon_state` predates the avatar and never had
access to a real `CWeapon`'s `OnStateSwitch` in a form it could safely call
from a receive-side RPC handler — proxies drive a puppet, not the real weapon
class instance). Porting that pattern to the avatar was reasonable given the
constraint, but the avatar *is* a real `CWeapon`-holding actor now, so the
constraint that justified it on the proxy no longer applies.

## Critical prerequisite found — `CWeapon::OnStateSwitch` has an ungated
landmine the throw-animation puppet already taught us to look for

The avatar's throw-animation puppet (`CXrrPeerAvatar::drive_throw_pose`,
`xrr_peer_avatar.cpp`, shipped round 8 / `df9b9a1d3`) already calls
`mis->OnStateSwitch(CMissile::eThrow, CMissile::eIdle)` directly — i.e. it
already does exactly what this doc recommends for `apply_weapon_state`, and
it works. It's not just thematically related (shared `CHUDState` base enum)
— comparing *why* it's safe to call `OnStateSwitch` there but not (yet) on
`CWeapon` surfaces a real bug this doc's recommendation would otherwise walk
into.

`CMissile::OnStateSwitch` (`Missile.cpp:414-419`) is unconditional — no
parent-identity checks, safe to call from any context. `CWeapon::OnStateSwitch`
(`Weapon.cpp:3200-3229`) is NOT:

```cpp
// Weapon.cpp:3227-3228 — tail of CWeapon::OnStateSwitch
if (ParentIsActor() && smart_cast<CActor*>(H_Parent())->inventory().ActiveItem() == this && GetState() != eIdle)
    Actor()->set_safemode(false);
```

`ParentIsActor()` is true for ANY `CActor`-derived parent, including a peer
avatar (`HudItem.cpp:994-1000`'s own comment says exactly this). `Actor()`
unconditionally returns the LOCAL player's global `g_actor`
(`Actor_Network.cpp:61-68`). So this line, called on a peer avatar's weapon
entering any non-idle state, clears the **observing local player's own
safemode** — not the avatar's. This is the identical bug class already fixed
at five other sites in this same file family, each gated with
`ParentIsLocalActor()` instead of the bare `ParentIsActor()`/`Actor()` combo:

- `Weapon.cpp:1274-1275` (`OnH_B_Independent` — draw must not clear the
  LOCAL player's safemode)
- `WeaponFire.cpp:60-61` (`FireStart` — peer avatar's fire must not stop the
  LOCAL player's sprint)
- `Weapon.cpp:3363` (`UpdateSecondVP` — a scoped weapon in a peer avatar's
  hands must not drive the LOCAL player's second viewport)
- `Artefact.cpp:439`, `Missile.cpp:323`, `WeaponKnife.cpp:309` (HUD-attach
  guards, all `ParentIsLocalActor()`)

**Why this hasn't bitten anyone yet**: `apply_weapon_state`'s current raw
`SetState()` call never reaches `OnStateSwitch` at all, so this landmine is
inert today. Fixing the reload puppet per this doc's recommendation
activates it — the FIRST peer reload after the fix ships would clear the
observing host's own safemode on every reload tick. **This engine fix
(gate `Weapon.cpp:3227-3228` with `ParentIsLocalActor()`, matching the five
existing precedents) is a required companion change, not optional
follow-up** — folded into the paste-ready prompt below.

## Recommendation

Replace the raw-`SetState` puppeting in `apply_weapon_state` with a call to
`w->OnStateSwitch(weapon_state, w->GetState())` (or a comparably-named
receive helper that mirrors `CHudItem::OnStateSwitch`'s contract) instead of
`SetState` + a hand-written side-effect shim. This is a **small, local
change** — same wire bit (`AI_WEAPON_STATE`), same sender, only the receive
application changes — and it deletes `xrr_play_reload_sound()` as dead code
since `OnStateSwitch`'s `eReload` case already plays the reload sound
natively (verify the exact per-state sound triggers before deleting; see
prompt for the verification step).

Whether to *also* fold `eFire`/`eFire2`/`eSwitch`/`eAimStart`/`eAimEnd` into
the same receive path (beyond `eReload`, which is all `AI_WEAPON_STATE`
currently carries) is a second, larger question — scoped as an open item in
the follow-up prompt, not decided here, because `eFire` already has a
dedicated, working, higher-fidelity channel (`ACTOR_SHOTS`) and duplicating
that would be the wrong direction (two sources of truth for the same
visible effect — the exact smell this doc is about).

## Correction (2026-07-09, same day) — GL mode has a real vanilla channel too

User pushback, correctly: Call of Pripyat deathmatch let players use
underbarrel grenade launchers, so vanilla must have had *some* way to sync
GL mode. The first pass of this doc checked the wrong entry point
(`SetGrenadeLauncherMode`, a plain setter with no network call) and missed
the actual input path.

The real chain:

```cpp
// Weapon.cpp:468-481 — bound to the GL-toggle key
void CWeapon::ToggleGrenadeLauncher()
{
    if (IsGrenadeLauncherAttached())
    {
        isGrenadeLauncherActive = !isGrenadeLauncherActive;
        SwitchState(eSwitch);   // bare event — NO local mutation here
        return;
    }
}

// WeaponMagazinedWGrenade.cpp:593-606 — the RECEIVE side does the work
void CWeaponMagazinedWGrenade::OnStateSwitch(u32 S, u32 oldState)
{
    switch (S) {
    case eSwitch:
        if (!SwitchMode())              // -> PerformSwitchGL(): swaps
        { SwitchState(eIdle); return; } //    m_bGrenadeMode, m_ammoType,
        break;                          //    m_magazine, iMagazineSize
    }
    ...
}
```

`ToggleGrenadeLauncher` never mutates `m_bGrenadeMode`/ammo itself — it only
broadcasts `GE_WPN_STATE_CHANGE(eSwitch)`. The actual flip
(`PerformSwitchGL`) lives entirely in `OnStateSwitch`, which runs
identically wherever the event lands: on the sender's own machine (via the
`psNET_direct_connect` self-echo — even the local player's own toggle
round-trips through this before flipping), and on every real remote MP
client. This is deterministic edge-triggered replay: one bit of "toggle
happened" is sufficient because `PerformSwitchGL` is a pure function of
current state, so every receiver converges to the same `m_bGrenadeMode`
without the mode value itself ever being serialized. This is how CoP
deathmatch kept UGL state in sync client-to-client.

**Revised verdict**: `gl_mode` on `PLAYER_EQUIPPED` is a second instance of
the `AI_WEAPON_STATE` pattern — xrRazom ships an absolute value on every
equip broadcast instead of replaying the `eSwitch` edge-event and letting
`OnStateSwitch`/`SwitchMode`/`PerformSwitchGL` do the (already-deterministic)
flip on the receiving avatar. Not folded into the paste-ready prompt above
(different sender call site — `xrr_player_sync.cpp`'s equip-state builder,
not `PLAYER_STATE`'s weapon-state bit — and a different receive function,
`apply_equipped` not `apply_weapon_state`) — worth its own follow-up prompt
if this pattern is being cleaned up systematically. `fire_mode` (single/
burst/auto) remains correctly out of scope: confirmed genuinely local-only,
no vanilla network path exists for it at all.

## Investigated and rejected: generic event-bus relay

Raised earlier in this investigation thread: instead of hand-porting each
`GE_*`/state-transition concept into its own bespoke xrRazom RPC one at a
time, intercept the engine's own `u_EventGen`/`u_EventSend`/`Level().Send()`
chokepoint ONCE and relay whatever it sends generically over xrRazom's
transport, injecting received peer packets back into
`CLevel::ProcessGameEvents` as if they'd arrived from the engine's own
network layer. Investigated properly (not just deferred) — verdict: **a bad
idea for a concrete reason**, not merely a bigger lift.

- **The send-side interception point is genuinely trivial.** `CLevel::Send`
  (`Level_network.cpp:294-320`) has exactly two branches today, gated on
  `psNET_direct_connect` (always true in xrRazom sessions). A third "also
  forward to xrRazom transport" branch would be mechanical — `NET_Packet` is
  a raw byte buffer with no baked-in sequencing/ack state.
- **The receive-side chokepoint is the actual server, not a dispatcher.**
  It isn't `cl_Process_Event` (a passive dest-lookup) — it's
  `xrServer::Process_event` (`xrServer_process_event.cpp:13`), which is each
  machine's own authoritative single-player `Server`/alife instance. Every
  peer runs an **independent** alife simulation (that's what
  `psNET_direct_connect` folding to same-process means); several `GE_*`
  branches mutate that machine's own local alife registry as the sole source
  of truth (`GE_DESTROY`, `GE_OWNERSHIP_TAKE`/`GE_TRADE_BUY`, `GE_RESPAWN`,
  `GE_MONEY`). Blindly replaying these on a peer would apply
  host-authoritative mutations to the peer's *separate* alife sim, bypassing
  the translation `xrr_mirror_map.h` exists specifically to provide. Several
  payloads also carry embedded object IDs beyond the `M_EVENT` header
  (`GE_DIE`'s `id_src`, `GE_ASSIGN_KILLER`'s `id_src`) needing host↔peer ID
  translation a generic byte-blob relay can't discover without per-type
  awareness — which defeats the "one generic layer" premise on its own.
- **No structural filter exists.** `Process_event`'s ~40-case switch mixes
  safe cosmetic-relay candidates (`GE_WPN_STATE_CHANGE`,
  `GE_ZONE_STATE_CHANGE`) with single-machine-authoritative bookkeeping with
  no marker distinguishing them — it would require the exact case-by-case
  per-`GE_*`-type audit a generic layer is meant to avoid.
- **`net_flags`' reliability semantics already transfer, without needing a
  relay to get them.** `net_flags` (reliable/unreliable, `NET_Messages.h`)
  maps cleanly onto xrRazom's own Steam/GNS reliability model and is already
  used per-message in `xrr_net_rpc.cpp`. But the ~150-entry `XrrMsgType`
  catalog needs delta bitmasks, per-tick coalescing (`NPC_SHOTS`/
  `ACTOR_SHOTS`), and host-relay-vs-broadcast routing that varies per
  message — richer than raw event forwarding provides. A relay layer would
  still need a bespoke handler per type to be safe, at which point it's the
  current architecture with extra indirection on top.

**Conclusion: per-feature RPCs are the right call**, not a stopgap pending a
future consolidation. The independent-per-peer-alife topology is
fundamentally incompatible with `Process_event`'s single-shared-registry
assumption — this isn't a "not yet" architectural gap, it's a structural
mismatch between what the vanilla event bus assumes (one shared server) and
what xrRazom actually is (N independent single-player sims kept in sync by
translation).

## Convergence target (added 2026-07-09, follow-up review) — one weapon-state edge channel

The rejection above is of the *fully generic* `GE_*` relay. It is **not** a
rejection of consolidation inside this one event type. Between "relay
everything" and "fix each channel by hand" sits the natural end state the
two receive-side session prompts should converge on:

**One `GE_WPN_STATE_CHANGE`-shaped edge channel for the peer actor's held
item.** Hook `CWeapon::SwitchState` on the peer's own weapon (bridge-guarded
send carrying vanilla's exact 5-byte payload — `S`, `m_sub_state`,
`m_ammoType`, `iAmmoElapsed & 0xff`, `m_set_next_ammoType_on_reload`);
deliver on the host's avatar weapon (and onward to other peers' mirrors of
it) via `OnStateSwitch` — the same receive call both session fixes install.
This stays inside the structural constraints that killed the generic relay:
one event type, one entity class, no alife mutation, no embedded-ID
translation.

What it subsumes once both receive fixes are verified:
- this doc's reload fix — receive path unchanged, only the sender moves from
  the per-tick level-triggered `AI_WEAPON_STATE` delta to the edge event;
- the **entire** gl_mode prompt — the `eSwitch` edge replays
  `SwitchMode`/`PerformSwitchGL` deterministically (see Correction section);
- `eMisfire`/`eBore` and future states, for free.

Still an **allowlist**, not a blind pipe:
- `eFire`/`eFire2` stay excluded — `ACTOR_SHOTS` is the higher-fidelity
  per-shell source of truth; folding fire in would recreate the exact
  two-sources-of-truth smell this doc is about.
- `eAimStart`/`eAimEnd` stay excluded — `xrr_set_zoom_state` flag-only
  setter is a documented exception (vanilla zoom side effects are
  local-player-only: DOF, NV effector, `g_player_hud`).

Two structural costs — why this is its own wire-change session, **after**
both receive fixes land and verify in-game:
1. **Edge-triggered needs reliable, ordered delivery.** Vanilla sends
   `GE_WPN_STATE_CHANGE` reliable (`net_flags(TRUE, TRUE, ...)` in
   `SwitchState`). The current level-triggered absolute-state-on-delta
   design is loss-tolerant by construction; the edge channel gives that up,
   so it must ride the reliable stream and stay ordered relative to
   equip/slot changes. A lost edge = permanently wrong state, unlike a lost
   delta tick.
2. **Late join still needs absolutes.** `gl_mode` (and current weapon state)
   must remain in the join-seed snapshot; edges only cover live play. The
   absolute fields retire from the steady-state stream into the join bulk —
   they don't disappear.

Sequencing: the two receive-side prompts are prerequisites, not detours —
`OnStateSwitch` application and the `Weapon.cpp` safemode gate are required
under any sender design. Consolidating the send side is a new message/bit →
protocol bump → both features re-tested together in one session.

Supporting evidence the third-person receive path is safe:
`SwitchState`'s send gate (excerpted at the top of this doc) has no actor
check — every NPC-held weapon in vanilla SP already round-trips
`GE_WPN_STATE_CHANGE` through the `psNET_direct_connect` self-echo into
`OnStateSwitch` in non-HUD mode, constantly. The avatar's weapon joins the
engine's most-exercised third-person state path; the hazards are the
local-`Actor()` globals (safemode tail), not the mechanism.

## Implementation (landed 2026-07-09, uncommitted — awaiting in-game test)

Receive-side fix applied to `CXrrPeerAvatar::apply_weapon_state`
(`xrr_peer_avatar.cpp`). Wire format unchanged (`AI_WEAPON_STATE` on
`PLAYER_STATE`, `weapon_state`/`weapon_substate` bytes) — receive path only,
no protocol bump.

**Magazine weapons (incl. GL rifles, RPG7, non-tri-state shotguns) → routed
through `OnStateSwitch`.** On the transition INTO reload (begin-edge guard
`old != eReload`, preserved to hold "once per reload" and absorb heartbeat /
substate re-sends) the receiver now calls `OnStateSwitch(eReload, old)`.
(`CWeapon` narrows `OnStateSwitch` to `protected`; it is reached through the
public `CHudItem` base — `static_cast<CHudItem*>(w)->OnStateSwitch(...)` —
the same path the engine's own `GE_WPN_STATE_CHANGE` receive uses via
`CHudItem::OnEvent`; virtual dispatch still runs the real override.)
`CWeaponMagazined::OnStateSwitch(eReload)` → `switch2_Reload` →
`PlayReloadSound()` (positional at `get_LastFP`, once) + `PlayAnimReload` +
`SetPending(TRUE)` — the exact side effects the hand-rolled shim reproduced.
`CanPlayShHdRldSounds()` defaults true (`InventoryOwner.cpp:51`), so the
sound plays. `HUD_VisualBulletUpdate()` early-returns on `!GetHUDmode()`
(no-op for the third-person avatar weapon). Verified all non-tri-state
`OnStateSwitch`/`switch2_Reload` overrides reached by this path carry no
local-`Actor()` side effect: `CWeaponMagazinedWGrenade::switch2_Reload`
(positional `sndReloadG` in GL mode — a fidelity *gain* over the shim's
generic `sndReload`) + `OnStateSwitch` (`UpdateGrenadeVisibility`, a
third-person-desirable mesh update), `CWeaponRPG7::OnStateSwitch`
(`UpdateMissileVisibility`, ditto). The eIdle release now also routes through
`OnStateSwitch(eIdle, eReload)` (rule 5): `switch2_Idle` clears the
`SetPending(TRUE)` the magazine begin-edge set; the safemode tail is skipped
for eIdle (`GetState()!=eIdle` is false once state is applied), and the
`m_pendingShot` autofire is `H_Parent()==Actor()`-gated → no local-player
side effects.

**Tri-state shotguns (`CWeaponShotgun` + `CWeaponAutomaticShotgun`,
`IsTriStateReload()`) → KEPT on the raw-state + `xrr_play_reload_sound()`
shim.** This is rule 2's "vanilla plays the sound differently (per-substate)"
exception, and it is a *material correction* to the prompt's assumption that
`OnStateSwitch` cleanly subsumes the shim for all weapons:
`CWeaponShotgun::OnStateSwitch` (`WeaponShotgun.cpp:134-168`, mirrored in
`WeaponAutomaticShotgun.cpp:147`) is an **ammo-state machine** — it branches
on `m_magazine.size()`/`iMagazineSize`/`HaveCartridgeInInventory(1)`, state
the avatar weapon does not faithfully carry, so driving it from the receive
handler would take wrong branches (e.g. an immediate `switch2_EndReload` if
the avatar shotgun reads "full"). Its `switch2_AddCartgidge`
(`WeaponShotgun.cpp:180`) also fires a **local-`Actor()`
`eWeaponNoAmmoAvailable` callback per shell** — a second landmine of the
exact class as the safemode tail, in a file the prompt did **not** scope.
Keeping shotguns on the shim (a) preserves their current behavior byte-for-
byte (body reload phase still synced via `SetReloadState` → g_SetAnimation's
`reload/reload_1/reload_2` torso pick, `ActorAnimation.cpp:611-615`), and (b)
keeps the engine footprint to exactly the one gated line the prompt scoped —
no `WeaponShotgun.cpp` edit needed. `xrr_play_reload_sound()` therefore stays
(NOT deleted).

**Companion engine gate (required, landed):** `Weapon.cpp:3227-3228`'s
safemode tail changed from bare `ParentIsActor()` to `ParentIsLocalActor()`,
matching the five precedents + `WeaponMagazinedWGrenade.cpp:295-298`. Solo /
vanilla is byte-for-byte unchanged: with no session, `xrr_is_player_dummy`
is always false, so `ParentIsLocalActor() == ParentIsActor()`. The DOF
effector block just above (`Weapon.cpp:3205-3225`) is already correctly
gated via `H_Parent() == Level().CurrentEntity()` — left untouched.

Files: `src/xrGame/xrRazom/player/xrr_peer_avatar.cpp` (receive),
`src/xrGame/Weapon.cpp` (safemode gate). Test focus: magazine reload sound
once + correctly positional; multi-stage shotgun reload phase timing
unchanged (still shim-driven); GL-rifle reload sound in GL mode; observer's
own safemode not cleared by a peer reload; solo unchanged.

## GL-mode implementation (landed 2026-07-09, uncommitted — awaiting in-game test)

Receive-side fix to `CXrrPeerAvatar::apply_equipped`'s `gl_mode` handling
(the `PLAYER_EQUIPPED` sibling of the reload gap — see "Correction" section).
Wire unchanged; no protocol bump. Companion prompt: `xrr_gl_mode_channel_prompt.md`.

**Rule-3 design decision — resolved to "apply the flip unconditionally, add
only the audible feedback" (the prompt's option 2), driven by two verified
facts, not the naive OnStateSwitch route:**

1. **The sender is edge-only with no heartbeat.** `xrr_player_sync_poll_equipped`
   (`xrr_player_sync.cpp`) returns early when no equipped field changed —
   `PLAYER_EQUIPPED` is sent *only* on change, never periodically. So a dropped
   `gl_mode` is never retried; the "converge within one PLAYER_EQUIPPED cycle"
   criterion **requires** the flip to land on the tick it arrives. This kills
   every idle-gated approach (option 1 / naive `OnStateSwitch(eSwitch)`):
   `SwitchMode`'s `force=false` gate (`eIdle == GetState() && !IsPending()`,
   `WeaponMagazinedWGrenade.cpp:192`) would silently drop the switch on a busy
   avatar weapon (mid reload-puppet → `IsPending()` true) with no retry —
   permanently wrong barrel until the next unrelated equip change.
2. **Only `sndSwitch` is meaningful feedback for a third-person avatar.** Of
   `SwitchMode`'s three side effects beyond the flip: `PlaySound("sndSwitch",
   get_LastFP())` is positional and audible; `PlayAnimModeSwitch` is a HUD
   motion (invisible in third person, and its `SwitchState(eSwitch)` fallback
   would risk a self-echo on the avatar weapon); `UpdateGrenadeVisibility`
   early-returns on `!GetHUDmode()` (`WeaponMagazinedWGrenade.cpp:1072`) —
   a no-op off-HUD. So the anim/visibility side effects are intentionally
   omitted; the third-person grenade mesh is already handled by
   `PerformSwitchGL`'s `SpawnRocket` (round-7d, unchanged).

Implementation: the flip stays on the existing race-free path
(`SetGrenadeLauncherMode` → `PerformSwitchGL`, no idle-gate, called every
`apply_equipped` as before, internally guarded on `mode != m_bGrenadeMode`).
The only addition is a positional `sndSwitch`, gated on an **actual** flip
(compare `GetGrenadeLauncherMode()` before/after the setter) so unrelated
`PLAYER_EQUIPPED` resends (torch/slot/addon change) don't spam the sound.
New thin engine wrapper `CWeaponMagazinedWGrenade::xrr_play_gl_switch_sound()`
(WeaponMagazinedWGrenade.h, mirrors `xrr_play_reload_sound`) so the avatar can
reach the protected `PlaySound`.

**Convergence note:** this is the documented receive-side prerequisite, not the
end state. When the unified `SwitchState` edge channel lands (reliable +
*ordered* delivery), the `eSwitch` edge replays through `OnStateSwitch` →
`SwitchMode` — the idle-gate becomes safe *because ordering preserves the
sender's idle precondition* (the sender can only toggle when its own weapon is
idle, and ordered replay reproduces that idle transition before the eSwitch).
The `gl_mode` absolute retires into the join-seed snapshot; this direct-apply
+ `xrr_play_gl_switch_sound` shim is easily removed. Nothing here ossifies the
edge-only absolute as permanent.

Files: `src/xrGame/xrRazom/player/xrr_peer_avatar.cpp` (`apply_equipped`),
`src/xrGame/WeaponMagazinedWGrenade.h` (feedback wrapper). Test focus: peer
toggles UGL repeatedly incl. mid-reload/mid-fire on the avatar — observer
always converges to the correct barrel with an audible `sndSwitch`, never stuck
on the wrong mode; no `sndSwitch` on unrelated equip changes; solo unchanged.

## Send-side consolidation SHIPPED (2026-07-09, proto 37, uncommitted — awaiting in-game test)

Both receive prerequisites are landed + verified (reload `8d379f60d`, gl_mode
`df9522c4c`). This is the wire-change session the "Convergence target" section
described: **one `GE_WPN_STATE_CHANGE`-shaped edge channel** (`WPN_STATE_EDGE`,
slot `0x9A`, proto 37) for the player's held weapon replaces the per-tick
`AI_WEAPON_STATE` reload delta on `PLAYER_STATE` and the per-equip `gl_mode`
absolute on `PLAYER_EQUIPPED` in the steady-state stream; both retire into
join-seed absolutes.

**Sender** — a bridge-guarded hook in `CWeapon::SwitchState` (`Weapon.cpp`, right
after `SetNextState`): reads the pre-transition `GetState()`/`IsPending()`, and
for the LOCAL player's own active weapon (gated `ParentIsLocalActor()` +
`inventory().ActiveItem() == this`) fires `xrr_send_local_weapon_state_edge`
(engine-bridge free function, impl in `xrr_net_manager_send.cpp`) with vanilla's
exact 5-byte payload (`S, m_sub_state, m_ammoType, iAmmoElapsed & 0xff,
m_set_next_ammoType_on_reload`). Allowlist: `eReload`, `eBore`, `eSwitch` (GL
toggle — gated on `cur == eIdle && !IsPending()`, i.e. `SwitchMode`'s own
success precondition, so only a toggle the sender actually performs fires an edge
— a mid-reload GL keypress is dropped identically on sender and avatar), and the
leave-reload `eIdle` release (`cur == eReload`). The vanilla same-process
`GE_WPN_STATE_CHANGE` self-echo still drives the sender's own `OnStateSwitch`;
the edge is the *additional* remote fan-out. `send_up_or_fanout` → reliable,
peer→host→peers / host→all (mirrors `ACTOR_SHOTS`).

**`eMisfire` EXCLUDED from the prompt's allowlist** — a static check
(`grep SwitchState\(eMisfire\)` / `SetState(eMisfire)` across `xrGame`) found
`eMisfire` is *only* an enum value (`Weapon.h`), never a `SwitchState`-driven
state in this fork (misfire plays its sound directly in the fire path via
`get_LastFP`, not through `OnStateSwitch`). It therefore can never ride an edge;
including it would be dead code. Documented deviation from the paste-ready
prompt.

**Receiver** — `handle_weapon_state_edge` (`xrr_rpc_player_sync.cpp`, modeled on
`handle_actor_shots`): host relays the raw to the other peers, then resolves the
sender's avatar (`resolve_dummy_object`) and calls
`CXrrPeerAvatar::apply_weapon_edge(S, sub_state)`. That routes each state to the
LANDED machinery: `eReload`/`eIdle` → `apply_weapon_state` verbatim (tri-state
shotgun shim vs magazine `OnStateSwitch`, begin-edge sound — unchanged);
`eSwitch` → `OnStateSwitch(eSwitch)` → `SwitchMode` → `PerformSwitchGL` (flip) +
positional `sndSwitch`; `eBore` → `OnStateSwitch(eBore)` (idle fidget). The
`ammo_type`/`ammo_elapsed`/`set_next` bytes are carried for vanilla-shape
fidelity but not applied (the avatar's mag/ammo is on the inventory channel).

**GL via `OnStateSwitch` (rule 5) chosen, WITH the direct absolute kept as a
reconcile backstop (rule 7).** `apply_equipped` keeps its silent idempotent
`SetGrenadeLauncherMode(gl_mode)` — now the join-seed absolute *and* the
reconcile for any flip `SwitchMode`'s idle-gate drops on a busy avatar weapon
(fixed on the next equip). Its `xrr_play_gl_switch_sound()` feedback was removed
(sound now comes from the edge's `SwitchMode`), and `poll_equipped` no longer
treats `gl_mode` as a send trigger (a pure toggle rides only the edge). Verified
no double-flip and no stuck-pending: `SwitchMode` sets `fl_pending`, and the
`eSwitch` state auto-clears via `OnAnimationEnd(eSwitch)` → `SetPending(FALSE)` +
`SwitchState(eIdle)` (and even the anim-less `PlayAnimModeSwitch` fallback
re-enters `SwitchMode`, is blocked by `IsPending`, and falls to `eIdle`); a
worst-case stuck pending self-heals on the next reload's `switch2_Idle`. The
dead `xrr_play_gl_switch_sound` wrapper was removed.

**Reliable + ordered (rule 6).** `WPN_STATE_EDGE` and `PLAYER_EQUIPPED` both ride
`send_up_or_fanout` → the same reliable GNS connection/default lane (no lanes are
configured), so GNS preserves send order between them; the host relays both via
`relay_reliable_to_others` and dispatches non-`PLAYER_STATE` messages FIFO
(`xrr_net_rpc.cpp` Pass 3b) → order survives the peer→host→peer hop. Residual,
pre-existing, unchanged from the old design: `PLAYER_EQUIPPED` (which draws a
weapon) is polled at 4 Hz while an edge is immediate, so a draw-then-reload
inside 250 ms *could* send the edge first — but a draw animation (≥0.5 s) always
exceeds the poll latency before a reload is possible, and a mis-ordered begin
edge merely drops (receiver `if (!w) return`) exactly as the old
`AI_WEAPON_STATE` tick did. Not fixed (would need an immediate-equip-send; out of
scope).

**Join-seed absolutes retained (rule 7).** `xrr_player_sync_send_full` now sets
`AI_WEAPON_STATE` with the actor's current `GetState()`/`GetReloadState()` (it
did NOT before — reload rode the heartbeat), so a peer joining mid-reload gets
the state as a one-shot reliable absolute; `handle_player_state` still applies it
via `apply_weapon_state`. `gl_mode` stays in every `send_equipped` snapshot and
in the deferred-equip drain (`xrr_mirror_spawn.cpp`), applied absolutely at join.

Files: `xrr_net_rpc.h` (enum), `xrr_net_handshake.cpp` (proto 37),
`xrr_engine_bridge.h` + `xrr_net_manager_send.cpp` (sender),
`Weapon.cpp` (`SwitchState` hook), `xrr_rpc_player_sync.cpp` (receiver +
dispatch), `xrr_peer_avatar.h/.cpp` (`apply_weapon_edge`, `apply_equipped`),
`xrr_player_sync.cpp` + `.h` (retire steady-state `AI_WEAPON_STATE` + `gl_mode`
trigger, add join-seed weapon_state, drop dead baseline fields),
`WeaponMagazinedWGrenade.h` (dead `xrr_play_gl_switch_sound` removed).

Test criteria (from the session prompt): (a) reload sound/anim identical to today
across magazine + multi-stage shotgun, host↔peer both ways; (b) GL toggle plays
`sndSwitch` + flips the correct barrel, never stuck, incl. rapid toggles /
mid-reload (attempted mid-reload toggle correctly ignored); (c) 3+ player session
peer↔peer avatars stay in sync; (d) no lost/dup states under packet loss (edge is
reliable); (e) join-while-mid-reload and join-while-in-GL-mode land the correct
absolute from the join seed; (f) solo/vanilla byte-for-byte unchanged (the
`SwitchState` hook is bridge-guarded, inert without a session).
