# Avatar animations follow-up — session prompt

Paste-ready prompt for the next session. Scope: two animation work items on
the peer avatar (CXrrPeerAvatar). Written 2026-07-09, after round 7
(fire/reload/GL/grenade replay) landed as ff57bbe7a + a9ae7b130.

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot` (rounds 1–7
> committed through a9ae7b130; read docs/plans/xrr_actor_avatar_pivot.md
> round-7 notes + docs/plans/xrr_actor_avatar_pivot_handoff.md first). Two
> animation items on the peer avatar (CXrrPeerAvatar, CActor-derived).
>
> RULES — all three are load-bearing:
> 1. **FIRST find the existing sync for each feature.** xrRazom already
>    carries most of this on the wire for proxies. The round-7c lesson (plan
>    notes): a whole parallel GL-replay layer got built because the existing
>    proxy-era sync (5648373a6/02ebe5159) wasn't found first — it was then
>    reverted and the real fix was two one-line identity gates. Extend
>    existing channels; never bolt on parallel systems. Expect the fix shape
>    to be "avatar falls out of a proxy-only receive path" or an
>    "is CActor ≠ is the player" class-vs-identity gate.
> 2. **Drive the NATIVE actor animation path** (CActor::g_SetAnimation in
>    ActorAnimation.cpp + the state it reads: mstate, ActiveItem state,
>    m_bSafemode/zoom, the round-4 xrr_relaxed stance precedent). Never port
>    proxy adaptations — XrrDeviceTorso bone overrides, XrrProxyActorAnim,
>    stalker script-anim puppets are all forbidden on the avatar. The
>    established avatar puppet pattern is CXrrPeerAvatar::apply_weapon_state
>    (raw SetState + substate on the ActiveItem; g_SetAnimation picks up the
>    pose natively).
> 3. I build (.\build.ps1) and test in-game — never build or commit yourself;
>    commit only when told, fix(avatar):/feat(avatar): style with
>    Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>. Update both plan
>    docs + .claude/memory/project_peer_actor_proxy.md when a fix lands.
>
> **Item 1 — detector / PDA / item-use animations on the avatar.**
> Existing syncs to study before writing anything:
> - Detector: PLAYER_EQUIPPED already carries the detector section — the
>   avatar's apply_equipped DROPS it ("Stage 3" comment,
>   xrr_rpc_player_sync.cpp handle_player_equipped avatar branch);
>   receive-side machinery = xrr_mirror_detector.cpp (ensure_detector:
>   detector mesh + arm pose for mirrors/proxies). The proxy's arm pose is
>   XrrDeviceTorso (bone override — do NOT port); find what a native actor
>   body does with a detector in hand (actor animation has device-in-left-hand
>   overlays; check g_SetAnimation's torso selection + the m_torso[] arrays).
> - PDA-in-hand: rides the mirror WEAPON channel for proxies (CPda as active
>   item — see the PDA join-bulk weapon-channel leak memory: 5 exclusion
>   sites). Check whether the avatar's ensure_weapon path already delivers a
>   CPda and what the native actor third-person PDA pose needs.
> - Item-use (FDDA/consumables): use-item mirror is in C++ (commit 2111d12c),
>   proxies map it to the stalker eating animation (59829e00, skip
>   items_anm_dummy). Find the channel, then decide the avatar-native
>   equivalent (the actor has its own item-use animation path — FDDA drives
>   the LOCAL player via HUD anims; the third-person body pose is the
>   question).
>
> **Item 2 — throw animations (grenades/bolts).** The avatar currently
> throws with NO animation (projectile appears, arm doesn't move).
> Existing machinery:
> - Hand grenades: PLAYER_GRENADE_THROW (class-agnostic since round 7d;
>   CXrrPeerAvatar::apply_grenade_throw = spawn half only). The proxy's arm
>   swing = CProxyStalker::drive_throw_animation — a CMissile state puppet
>   (OnStateSwitch eIdle→eThrow on the ActiveItem) + stalker
>   torso.make_inactual(); the avatar branch deliberately skips it. The
>   avatar-native candidate is the same missile-state puppet WITHOUT the
>   stalker anim call — check whether the avatar even holds the CMissile as
>   ActiveItem at throw time (sender switches to the grenade slot →
>   PLAYER_EQUIPPED → ensure_weapon; verify slot/section arrive before the
>   throw, and what g_SetAnimation/PlayHUDMotion (NPC motion_length path, see
>   ParentIsLocalActor round-2 notes) do on a non-local actor for eThrow.
> - Bolts: verify they ride PLAYER_GRENADE_THROW at all — the send hook in
>   CMissile::Throw (Missile.cpp:624) fires for any CMissile with an actor
>   parent, but check receive-side filtering and whether a bolt spawn +
>   throw pose reach the observer. AI_WEAPON_STATE (the reload-puppet
>   channel) may already ship missile states — check what the sender encodes
>   for CMissile before minting anything.
>
> Test criteria: observer sees detector/PDA in the avatar's hand with a
> sane pose; consumable use shows an eating/use pose; grenade AND bolt
> throws show an arm swing timed with the projectile. Wire-neutral strongly
> preferred (everything above looks already-carried on existing messages).
> Solo/vanilla byte-for-byte unless gated.
