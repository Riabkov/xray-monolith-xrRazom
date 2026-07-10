> **STATUS: EXECUTED — `5b1109370` (proto 37), user-tested.** "feat(avatar):
> consolidate player weapon state onto one reliable WPN_STATE_EDGE" landed
> all of rules 1-8 below. Kept for the evidence trail; do not re-run.

# Weapon-state edge-channel consolidation — session prompt

Paste-ready prompt for the **send-side** consolidation that the two receive-side
fixes were prerequisites for. Both prerequisites are now landed and in-game
verified:

- reload → `OnStateSwitch` receive (commit `8d379f60d`)
- gl_mode → positional-feedback receive (commit `df9522c4c`)

Read `docs/plans/xrr_weapon_state_channel_gap.md`'s **"Convergence target"**
section first — it has the full rationale and the structural constraints that
killed the *generic* `GE_*` relay but permit this *single-event-type*
consolidation. Don't re-derive it.

Reference style: refs into xrRazom files are symbol anchors (grep the named
function — that code drifts every round). Engine `file:line` refs are as of
2026-07-09; grep the symbol if one doesn't land. **Do not hard-code the
next-free `XrrMsgType` slot or `XRR_PROTOCOL_VERSION`** — read them at their
canonical sources (`xrr_net_rpc.h`, `xrr_net_handshake.cpp`) per CLAUDE.md; this
branch (`actor-avatar-pivot`) has diverged from develop.

## What this is

Today the peer/host player's weapon state reaches the observing machines'
avatars through **two** hand-shaped channels:

- **reload** — the `AI_WEAPON_STATE` bit on `PLAYER_STATE` (per-tick, level-
  polled *absolute*, delta-gated in `xrr_player_sync.cpp`'s poll; received by
  `CXrrPeerAvatar::apply_weapon_state`).
- **gl_mode** — the `gl_mode` byte on `PLAYER_EQUIPPED` (per-equip *absolute*;
  received by `CXrrPeerAvatar::apply_equipped`).

Vanilla already carries all of this on **one** wire-transparent edge event:
`CWeapon::SwitchState` (`Weapon.cpp:2208-2233`) emits `GE_WPN_STATE_CHANGE`
reliable with a fixed 5-byte payload on every state transition, and the receiver
runs `CHudItem::OnStateSwitch`. The consolidation replaces both hand-shaped
absolute channels with one xrRazom edge channel modelled on that event.

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot`. Read
> `docs/plans/xrr_weapon_state_channel_gap.md`'s "Convergence target" section
> and its `CWeapon::SwitchState` excerpt first. Both receive-side prerequisites
> are landed and verified (`8d379f60d` reload→OnStateSwitch, `df9522c4c`
> gl_mode). This session consolidates the **sender**: one
> `GE_WPN_STATE_CHANGE`-shaped edge channel for the player's held weapon,
> replacing the per-tick `AI_WEAPON_STATE` reload delta and the per-equip
> `gl_mode` absolute.
>
> This is a **wire-change session**: a new `XrrMsgType` (append at the end of
> its matching section in `xrr_net_rpc.h`) and a `XRR_PROTOCOL_VERSION` bump
> (`xrr_net_handshake.cpp`). Read both canonical values at the source; do not
> trust any number cached in a doc or MEMORY.md.
>
> RULES — load-bearing:
>
> 1. **Scope is the PLAYER's weapon (avatars), NOT mirror NPCs.** `AI_WEAPON_STATE`
>    is shared: it also rides `ALIFE_NPC_STATE_BULK` for mirror NPCs
>    (`xrr_mirror_apply.cpp`'s `apply_weapon_state_sync`, encoded in
>    `xrr_ai_broadcast.cpp`). The host's NPCs stay on that channel — do NOT fold
>    them into the edge channel (they'd duplicate a working host→peer stream and
>    reintroduce the two-sources-of-truth smell). Retire `AI_WEAPON_STATE` only
>    from the **`PLAYER_STATE`** path (`xrr_player_sync.cpp` sender +
>    `apply_weapon_state` receiver); leave the NPC-bulk path untouched.
>
> 2. **Sender = a bridge-guarded hook on `CWeapon::SwitchState`.** Add an
>    xrRazom edge send inside `SwitchState` (or a free function it calls,
>    engine-injection style per CLAUDE.md — declared in `xrr_engine_bridge.h`,
>    commented `// xrRazom:`), carrying vanilla's exact 5-byte payload
>    (`S`, `m_sub_state`, `m_ammoType`, `iAmmoElapsed & 0xff`,
>    `m_set_next_ammoType_on_reload`). Gate it tightly: session active AND
>    `ParentIsLocalActor()` (the LOCAL player's own weapon — this fires on both
>    host and peer for their own actor) AND this weapon is the inventory's active
>    item. It must NOT fire for NPC weapons, mirror weapons, or peer-avatar
>    weapons (those are receivers). Note: `SwitchState` already self-echoes
>    locally through `psNET_direct_connect` into the sender's own
>    `OnStateSwitch` — your edge send is an ADDITIONAL fan-out to remote
>    machines; make sure the sender doesn't double-apply.
>
> 3. **Allowlist the states — this is NOT a blind pipe.** Send the edge only for
>    the states the two receive fixes handle:
>    - `eReload` (+ substate) — routes through the avatar's `OnStateSwitch`
>      (magazine weapons) / the tri-state shotgun shim exactly as
>      `apply_weapon_state` does now (that receive logic STAYS; only its trigger
>      moves from the `AI_WEAPON_STATE` tick to the edge event).
>    - `eSwitch` (GL toggle) — see rule 5.
>    - `eIdle` (leave-reload release), `eMisfire`, `eBore` — free once the
>      channel exists; route through `OnStateSwitch` like `eReload`.
>    **EXCLUDE `eFire`/`eFire2`** — `ACTOR_SHOTS` is the higher-fidelity
>    per-shell source of truth (`xrr_rpc_player_sync.cpp`); folding fire in
>    recreates the smell. **EXCLUDE `eAimStart`/`eAimEnd`** —
>    `CWeapon::xrr_set_zoom_state` (round 6) is a deliberate flag-only setter
>    because vanilla's zoom side effects are local-player-only (DOF, NV effector,
>    `g_player_hud`). Do NOT route aim through the edge.
>
> 4. **Receiver = `OnStateSwitch` on the avatar's active weapon** — the same call
>    both receive fixes already install. Deliver on the host's avatar of the
>    sender AND onward to other peers' mirrors of that avatar. Reuse the landed
>    machinery: `apply_weapon_state`'s tri-state-shotgun branch and the
>    `Weapon.cpp` `ParentIsLocalActor()` safemode gate stay exactly as they are —
>    they're required under ANY sender design. You are moving the TRIGGER, not
>    rewriting the receive.
>
> 5. **gl_mode via the edge — now route `eSwitch` through `OnStateSwitch`, the
>    idle-gate becomes safe.** The gl_mode receive fix (`df9522c4c`) deliberately
>    applied the mode DIRECTLY (`SetGrenadeLauncherMode` + positional `sndSwitch`)
>    and did NOT route through `SwitchMode`/`OnStateSwitch`, because
>    `PLAYER_EQUIPPED` is an edge-only *absolute* with no retry, so
>    `SwitchMode`'s `force=false` idle-gate could drop the switch permanently.
>    The edge channel changes that: with **reliable + ordered** delivery (rule 6),
>    the `eSwitch` edge arrives AFTER the state edges that precede it on the
>    sender, so the avatar's weapon is idle when it lands (the sender can only
>    toggle GL when its own weapon is idle, and ordered replay reproduces that
>    precondition). So the consolidation REPLACES `apply_equipped`'s direct
>    gl_mode apply with `OnStateSwitch(eSwitch)` → `SwitchMode`/`PerformSwitchGL`
>    (vanilla's own deterministic replay — `WeaponMagazinedWGrenade.cpp`). Verify
>    the ordering guarantee actually holds in-game before deleting the direct
>    apply; if it doesn't, keep the direct apply and say so (same escape hatch the
>    gl_mode prompt used).
>
> 6. **Edge delivery MUST be reliable AND ordered — this is the whole reason it's
>    a separate wire-change session.** Vanilla sends `GE_WPN_STATE_CHANGE`
>    `net_flags(TRUE, TRUE, ...)` (reliable). The current absolute channels are
>    loss-tolerant by construction; the edge channel gives that up — a lost or
>    reordered edge = permanently wrong state. Send on the reliable stream, and
>    ensure the edge is ordered **relative to `PLAYER_EQUIPPED`** (equip/slot
>    draw): a reload edge that overtakes the equip that drew the weapon applies to
>    the wrong/absent item. Confirm xrRazom's reliable channel preserves order
>    between different `XrrMsgType`s on the same channel (GNS reliable is ordered
>    per-channel) — if equip and the state edge ride different channels, they can
>    reorder; fold them onto one ordered channel or sequence them. Document what
>    you relied on.
>
> 7. **Late join still needs the absolutes — retire them into the join seed, do
>    not delete them.** The edge channel only covers LIVE play. A peer joining
>    while the host is mid-reload or in GL mode needs the current weapon state +
>    gl_mode as absolutes in the join-seed snapshot (`xrr_peer_proxy.cpp`'s host-
>    actor dummy entry / `read_active_detector_section` / the equip builder).
>    Keep gl_mode (and the active weapon's current state/substate) in the join
>    bulk; only the STEADY-STATE `AI_WEAPON_STATE` tick and the per-equip gl_mode
>    resend retire. Test a join-while-mid-reload and a join-while-in-GL-mode.
>
> 8. I build (`.\build.ps1`) and test in-game — never build or commit yourself
>    unless I say so (this session I may ask you to build since I test remotely);
>    commit only when told, `feat(avatar):`/`refactor(avatar):` style with
>    `Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>`. Update
>    `docs/plans/xrr_weapon_state_channel_gap.md` and
>    `.claude/memory/project_peer_actor_proxy.md` when this lands.
>
> **Task**: add the `CWeapon::SwitchState` edge send (rules 2-3, 6) + its
> receiver applying via `OnStateSwitch` on the avatar (rules 4-5); retire the
> `PLAYER_STATE` `AI_WEAPON_STATE` reload channel and the `PLAYER_EQUIPPED`
> per-equip gl_mode resend from steady state (rule 1, 7), keeping both as join-
> seed absolutes; add the new `XrrMsgType` + protocol bump. Net effect: reload,
> GL toggle, misfire, bore all ride one vanilla-shaped edge for every player's
> avatar, host↔peer both directions and peer↔peer, with the receive logic
> unchanged from the two landed fixes.
>
> **Confirmed out of scope** (don't touch): mirror-NPC weapon state
> (`ALIFE_NPC_STATE_BULK`); `eFire`/`ACTOR_SHOTS`; `eAim`/`xrr_set_zoom_state`;
> the reload `OnStateSwitch` receive machinery and the safemode gate (both
> landed, both required under any sender — build ON them).
>
> Test criteria: (a) reload sound/anim on the avatar identical to today across
> magazine + multi-stage shotgun reloads, host↔peer both ways; (b) GL toggle
> plays `sndSwitch` and flips the correct barrel, never stuck, incl. rapid
> toggles and mid-reload; (c) 3+ player session — peer↔peer avatars stay in
> sync; (d) no lost/duplicated states under packet loss (edge is reliable); (e)
> join-while-mid-reload and join-while-in-GL-mode land the correct absolute from
> the join seed; (f) solo/vanilla byte-for-byte unchanged (the `SwitchState`
> hook is bridge-guarded, inert without a session).
