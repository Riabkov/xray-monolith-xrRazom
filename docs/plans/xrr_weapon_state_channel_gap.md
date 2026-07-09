# Weapon-state channel gap — AI_WEAPON_STATE vs vanilla GE_WPN_STATE_CHANGE

Investigation doc, written 2026-07-09 during the actor-avatar pivot
(`actor-avatar-pivot` branch, round 7 = ff57bbe7a landed). Read-only research
session; nothing in this doc has been implemented yet. Companion paste-ready
prompt: `xrr_weapon_state_channel_prompt.md` (same folder).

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

`CXrrPeerAvatar::apply_weapon_state` (`xrr_peer_avatar.cpp:234-261`), driven
by the `AI_WEAPON_STATE` bit (`xrr_net_rpc.h:779`) on `PLAYER_STATE`, calls
`w->SetState(CWeapon::eReload)` / `w->SetReloadState(substate)` /
`w->SetState(CWeapon::eIdle)` directly — raw state bookkeeping, bypassing
`OnStateSwitch` entirely. The smoking gun that this is a real gap, not just
a style choice:

```cpp
// xrr_peer_avatar.cpp:244-250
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
- `fire_mode`/`gl_mode` on `PLAYER_EQUIPPED` (`xrr_peer_avatar.cpp:293-297`)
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
