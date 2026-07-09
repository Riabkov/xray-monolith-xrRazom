# Strapped-weapon back-sling visual — session prompt

Paste-ready prompt for a session separate from the other three queued
prompts (`xrr_weapon_state_channel_prompt.md`, `xrr_gl_mode_channel_prompt.md`,
`xrr_proxy_behavior_gate_prompt.md`) — different subsystem (weapon bone
attach, not wire/state-machine), independently testable. Written 2026-07-10,
after tracing the full vanilla mechanism (below) — this is not a blind "go
figure it out" prompt, the investigation is done; what's left is
implementation + one open question (point 4 in the task list).

## The vanilla mechanism (traced this session)

Two SEPARATE things drive a visually strapped weapon, and the avatar is
currently missing BOTH:

1. **`CWeapon::strapped_mode(bool)`** (`Weapon.h:506`) — a plain flag.
   `CWeapon::UpdatePosition` (`Weapon.cpp:1488`) picks
   `m_strapped_mode ? m_StrapOffset : m_Offset` for the weapon's local XFORM.
   `m_StrapOffset` is pure LTX config (`strap_position`/`strap_orientation`,
   `Weapon.cpp:2287-2297`) — no bone dependency, just a fixed offset/rotation
   relative to whatever bone the weapon is attached to.
2. **Which bone it's attached to** — `CEntityAlive::g_WeaponBones` (pure
   virtual, `entity_alive.h:66`) returns the L/R1/R2 bone IDs consumed
   everywhere a weapon computes its render transform (`inventory_item.cpp:1301`,
   `Weapon.cpp:214`, `Missile.cpp:496`, `Artefact.cpp:380`,
   `CharacterPhysicsSupport.cpp:1065`). `CAI_Stalker::g_WeaponBones`
   (`ai_stalker_fire.cpp:255`) delegates to `CObjectHandler::weapon_bones`
   (`object_handler.cpp:168`): normally returns hand bones
   (`m_r_hand`/`m_r_finger2`/`m_l_finger1`), but when strapped, resolves the
   weapon's LTX-configured `strap_bone0()`/`strap_bone1()` names via
   `IKinematics::LL_BoneID()` against the OWNER's own skeleton — cached per
   weapon ID (`object_handler.h:38-40`, `mutable int m_strap_bone0/1` +
   `mutable ALife::_OBJECT_ID m_strap_object_id`) — guarded by
   `THROW3(weapon->can_be_strapped(), ...)`.

   **`CActor::g_WeaponBones`** (`Actor_Weapon.cpp:130`) always returns the
   fixed hand bones (`m_r_hand`/`m_r_finger2`/`m_l_finger1`, `Actor.h:582-584`,
   `protected:`) — **no strap branch at all**. This is the actual gap: even if
   `strapped_mode(true)` were set, the weapon would still render at the hand
   bone, just offset wrong (using `m_StrapOffset` relative to the hand instead
   of the back).

   `g_WeaponBones` is a plain `virtual` (`Actor.h:538`, public, not behind
   `xrr_engine_bridge.h`) — `CXrrPeerAvatar` can override it directly in its
   own file. No vanilla engine file needs editing for this (unlike the
   pitch-bend fix, which had to touch `ActorAnimation.cpp`).

**Mirror NPCs (real online NPCs on the peer side) already get this right
today** — `apply_strapped_mode` (`xrr_mirror_apply.cpp:188`) just calls
`w->strapped_mode(want_strap)` directly from the wire `FLAG_STRAPPED` bit
(guarded by `w->can_be_strapped()`, matching the mirror carve-out already
added to `CObjectHandler::weapon_bones` at `object_handler.cpp:174` — mirrors
never run their AI planner, so `eWorldPropertyStrapped` would stay false and
clobber the RPC-set value without that carve-out). **The avatar needs the
exact same two pieces, just reached through `CXrrPeerAvatar::g_WeaponBones`
instead of the stalker planner.**

Currently `CXrrPeerAvatar::apply_player_state` only does bookkeeping —
`m_xrr_strapped = (flags & FLAG_STRAPPED) != 0;` (read by
`xrr_weapon_strapped()` for the NPC-greet check) — it never calls
`w->strapped_mode()` on the actual weapon at all.

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot`. Read
> `docs/plans/xrr_weapon_strap_visual_prompt.md` in full first — it has the
> complete traced vanilla mechanism (file:line evidence), don't re-derive it.
>
> RULES — load-bearing:
> 1. **Two separate pieces, both currently missing for the avatar:**
>    (a) drive `CWeapon::strapped_mode()` from the wire flag, same guard as
>    the mirror path (`xrr_mirror_apply.cpp:188`'s `w->can_be_strapped()`
>    check — a non-strappable active item must stay in hand regardless of
>    the wire flag); (b) override `CXrrPeerAvatar::g_WeaponBones` to return
>    the LTX-configured strap bones when strapped, exactly like
>    `CAI_Stalker::g_WeaponBones` → `CObjectHandler::weapon_bones`
>    (`object_handler.cpp:168`) does, but resolved against the avatar's OWN
>    `Visual()` and cached per weapon ID the same way
>    (`object_handler.h:38-40`'s `mutable` bone-ID cache pattern) to avoid a
>    string `LL_BoneID` lookup every frame. Falling back to
>    `inherited::g_WeaponBones(...)` (the vanilla hand-bone path) when not
>    strapped.
> 2. **Resolve this before implementing, don't guess:** does
>    `strap_bone0()`/`strap_bone1()`'s bone NAME (from the weapon's LTX
>    section) actually resolve on the avatar's outfit-driven OMF skeleton the
>    same way it does on NPC skeletons? Check a few strappable weapon
>    sections' `strap_bone0`/`strap_bone1` values against the actor visual's
>    bone list. `CObjectHandler`'s version has no fallback if
>    `LL_BoneID` returns `BI_NONE` (assumes stalker skeletons always have the
>    bone) — decide what the avatar does if it's missing (recommended:
>    fall back to hand bones rather than attach to bone `BI_NONE`/crash) and
>    implement whichever you pick.
> 3. **Ordering**: `apply_player_state` sets the flag every `PLAYER_STATE`
>    tick same as every other flag (`m_bSafemode`, `m_xrr_strapped`, ...) —
>    just confirm there's no one-frame lag issue between setting
>    `strapped_mode()` and the next `g_WeaponBones`/`UpdatePosition` call that
>    would cause a visible pop; if there is, it's likely already how every
>    other per-tick visual flag behaves (probably fine, but check don't
>    assume).
> 4. **Wire-neutral** — `FLAG_STRAPPED` is already on the wire and already
>    consumed (just not applied to the weapon). No protocol version bump.
> 5. I build (`.\build.ps1`) and test in-game — never build or commit
>    yourself; commit only when told, `fix(avatar):` style with
>    `Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>`. Update
>    `docs/plans/xrr_actor_avatar_pivot.md` and
>    `.claude/memory/project_peer_actor_proxy.md` when this lands.
>
> **Task**: implement both pieces in `CXrrPeerAvatar`
> (`xrr_peer_avatar.h/.cpp`) so a peer's strappable weapon visually re-parents
> to the back bone(s) with the correct offset when they HOLSTER it (put the
> weapon away), and returns to hand-held when they draw it again — matching what
> mirror NPCs already do, with the bone-missing fallback from rule 2 in place.
>
> **What actually drives the strap (NOT safemode):** `FLAG_STRAPPED` fires from
> `resolve_proxy_weapon`'s case 3 (`xrr_player_sync.cpp`) — the actor has NO
> weapon in hand (fists, or a PDA/detector out) AND the last-held weapon
> `can_be_strapped()`, so it renders slung on the back. Strapping is the
> holster/on-back state. Safemode (B) is a DIFFERENT thing: it lowers the weapon
> while it stays IN HAND — that's `FLAG_SAFE` / `m_bSafemode`, a separate flag
> that does not sling anything and has no bearing on this visual. (An in-hand
> weapon with `strapped_mode()` set is `resolve_proxy_weapon` case 1, but the
> actor normally never sets that, so in practice FLAG_STRAPPED == holstered.)
>
> Test criteria: peer with a strappable rifle (e.g. AK74) holsters it (puts the
> weapon away → fists) — observer sees the weapon visually move to the back, and
> return to the hand when the peer draws it again, matching the offset/
> orientation a real NPC shows when strapped. Toggling safemode (B) does NOT
> sling the weapon (it stays in hand, lowered). A non-strappable weapon
> (pistol/knife without `strap_bone0`/`strap_bone1` in its LTX section) never
> re-parents and never crashes. Solo/vanilla byte-for-byte unchanged
> (avatar-only override).
