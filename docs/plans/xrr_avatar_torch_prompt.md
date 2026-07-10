# Avatar torch (flashlight) — session prompt

Paste-ready prompt to restore the peer-avatar head-torch visual, lost at the
actor-avatar pivot. Written 2026-07-10, after the peer-dummy guard fix pass
(commits `0d52636f2..e6aabdcce`). This is the "Torch puppeting is still
Stage 3" TODO referenced in `xrr_peer_avatar.h` and
`xrr_rpc_player_sync.cpp`'s `handle_player_equipped` comment.

Reference style: refs into xrRazom files are **symbol anchors** (grep the
named function — that code drifts every round). Engine `file:line` refs are
as of 2026-07-10.

## Background — how it worked, and what broke

**The wire is fully alive; only the avatar receive-side is unplugged.**

- **Send (unchanged, works today)**: `xrr_player_sync.cpp` —
  `xrr_actor_torch_on()` reads the local player's two possible lights:
  head torch (`CTorch` in `TORCH_SLOT`; NVG shares the slot, `smart_cast`
  filters it) and Anomaly's hand-held `CFlashlight` (`CCustomDevice`-derived,
  `DETECTOR_SLOT`). Either being lit → `torch_on = 1`, and a single canonical
  `torch_sec = "device_torch"` ships on `PLAYER_EQUIPPED` (`send_equipped`).
  This "collapse both actor lights into one mirror head-torch" is deliberate:
  the remote body has no hand-held HUD device, so the head torch is the only
  faithful third-person representation. Keep it.
- **Receive, proxy era (worked)**: `CProxyStalker::apply_equipped` (deleted at
  Stage 4, see `git show 2e502eaac^:src/xrGame/xrRazom/player/xrr_proxy_stalker.cpp`)
  called `mgr->mirrors().ensure_torch(cid, torch_sec, torch_on != 0)` — the
  same machinery mirror NPCs use for `AI_TORCH`.
- **Receive, avatar era (broken, two disconnections)**:
  1. `CXrrPeerAvatar::apply_equipped` (`xrr_peer_avatar.cpp`) **dropped the
     torch parameters from its signature** — `handle_player_equipped`
     (`xrr_rpc_player_sync.cpp`) parses `torch_on`/`torch_sec` off the wire
     and then simply never passes them to the avatar (the comment at the call
     site says exactly this).
  2. `MirrorRegistry::ensure_torch`'s **fresh-spawn path is
     CCustomMonster-gated** (`xrr_mirror_torch.cpp`, the
     `smart_cast<CCustomMonster*>(obj); if (!monster) return;` block) — it
     only uses `monster` for `Position()` + `ai_location()`, both available
     on any `CGameObject`, so the gate is an accident of history, not a
     requirement. A `CActor`-derived avatar silently no-ops here.

  Curious wrinkle worth knowing before you code: the **deferred join path
  already calls `ensure_torch` for player dummies including avatars** —
  `xrr_mirror_spawn.cpp`, the `planner_state == 254` block in the spawn
  drain, calls `ensure_torch(entry.client_id, d->torch_sec, d->torch_on)`
  from `take_deferred_equipped`. It just dies at the CCustomMonster gate.
  So fixing disconnection (2) alone already revives the *join-with-torch-on*
  case; disconnection (1) is what revives *live toggling*.

**How vanilla does it — TWO mechanisms, and the one that matters is the
MP-actor one (the avatar IS a `CActorMP`):**

- **Vanilla MP remote player (the model to align with):** a remote player's
  actor carries a **real `CTorch` in its `TORCH_SLOT`** (part of the MP
  player inventory), and the on/off state replicates via **the torch item's
  own `net_Export`/`net_Import`** — `Torch.cpp:519-544`: a flags byte with
  `eTorchActive` (+ `eAttached`, exported but ignored on import), and
  `net_Import` calls `Switch(new_state)` on edge. The head-model attach is
  the ordinary chain — `CTorch::OnMoveToSlot` (`Torch.cpp:75-82`) calls
  `owner->attach(...)` for ANY `CInventoryOwner` parent — and
  `CTorch::can_be_attached()` (`Torch.cpp:546-553`) has an **explicit actor
  branch**: for a `CActor` parent it attaches iff `inventory().InSlot(this)`.
  That branch is hard proof vanilla rendered the torch model + cone on
  remote *actor* bodies in MP third-person. Note the ordering constraint it
  encodes: for actor parents, **Slot placement must precede attach** or
  `can_attach` fails.
- **Vanilla NPC head torches (the model the mirror registry copies):** NPCs
  have no default torch — `sr_light` spawns `device_torch` on them at night
  and toggles via `CObjectHandler::switch_torch` /
  `:enable_attachable_item(true)`; supplies-spawned items auto-route
  `net_Spawn → OnH_A_Chield → inventory().Take → CInventory::Slot(TORCH_SLOT)
  → CTorch::OnMoveToSlot → attach()`, binding the torch model to
  `bip01_head` (per `device_torch` ltx) so `CTorch::UpdateCL` positions the
  dynamic-light cone via parent bone transforms.
- **Convergence — why `ensure_torch` is still the right hook:** xrRazom has
  no per-item `net_Import` stream, so the MP-actor mechanism can't be used
  verbatim; its state channel is `PLAYER_EQUIPPED`. But
  `xrr_apply_mirror_torch` (`xrr_mirror_torch.cpp`) already drives exactly
  the actor-native chain by hand — `inventory().Slot(TORCH_SLOT, …,
  bNotActivate, strict_placement)` first, then `enable(true)` (attach), then
  `CTorch::Switch(on)` (the same call `net_Import` makes) — i.e. it IS the
  vanilla MP-actor receive path with `PLAYER_EQUIPPED` substituted for the
  item's net stream, and its Slot-before-attach order already satisfies
  `can_be_attached()`'s actor branch. Read its comments in full — they
  document each piece (the `enable(true)` is what routes the torch's XFORM
  through `AttachmentCallback`; without it the torch renders at spawn
  coords). Spawned-after-online items skip the auto-routing, which is why
  the explicit drive exists.
- The only true actor-vs-NPC difference is Anomaly's hand-held `CFlashlight`
  (HUD-only device, no world model) — which is why the sender collapses
  head ∪ hand into the canonical head torch.

**Why the mechanism should work on a CActor avatar (verified statically,
confirm in-game):**

- `CActor` IS a `CAttachmentOwner` (`CInventoryOwner : public
  CAttachmentOwner`, InventoryOwner.h:34; `CActor::cast_attachment_owner`
  returns `this`, Actor.h:105).
- The avatar's inventory is a real actor inventory with a real `TORCH_SLOT`.
- Actor outfit visuals have `bip01_head` (the lean/device-torso work already
  drives actor spine/head bones).
- The torch is its own spawned entity with its own renderable — rendering is
  not gated on the parent class; only its XFORM follows the attach.
- The `OnItemTake` PeerDb owner-guard (commit `5c3c628ff`) already landed —
  without it, spawning `device_torch` parented to the host-side avatar would
  have leaked it into the peer's saved inventory on every session. Do NOT
  revert or weaken that guard; the torch spawn depends on it being there.

## Task

1. **Study first, code second.** Read `xrr_mirror_torch.cpp` in full (it is
   short and its comments are the design doc), the vanilla MP-actor pieces in
   `Torch.cpp` (`net_Export`/`net_Import`, `OnMoveToSlot`,
   `can_be_attached`'s actor branch, `net_Destroy`'s defensive detach),
   `xrr_player_sync.cpp`'s `xrr_actor_torch_on` + `send_equipped` (send
   side), the proxy-era receive
   (`git show 2e502eaac^:…xrr_proxy_stalker.cpp`, `apply_equipped`), and the
   deferred-equip drain in `xrr_mirror_spawn.cpp`. Re-verify every claim in
   the Background section against live source — this doc can go stale. In
   particular confirm the convergence claim yourself: that
   `xrr_apply_mirror_torch`'s Slot → enable(true) → Switch sequence
   reproduces what vanilla MP's item `net_Import` + slot routing did for a
   remote actor, including `can_be_attached()`'s Slot-before-attach ordering
   requirement for actor parents.
2. **Widen `ensure_torch`'s fresh-spawn gate** from `CCustomMonster` to what
   it actually needs (`Position()` is `CObject`-level, `ai_location()` is
   `CGameObject`-level; the function already checks `CInventoryOwner`
   earlier). This alone should revive the deferred join path — verify that
   claim rather than trusting it.
3. **Re-plumb the live channel**: pass `torch_sec`/`torch_on` back into the
   avatar path in `handle_player_equipped` and call
   `mgr->mirrors().ensure_torch(client_id, torch_sec, torch_on != 0)` the way
   the proxy's `apply_equipped` did. Follow the existing style: the proxy did
   it inside `apply_equipped`; either extend
   `CXrrPeerAvatar::apply_equipped`'s signature to match (preferred — keeps
   the handler symmetric with the deferred path and PeerDb capture) or call
   `ensure_torch` beside it in the handler. Pick one, note why.
4. **Audit the teardown/lifecycle seams for the avatar case** — the mirror-NPC
   torch already handles all of these; confirm each also runs for a *player
   dummy* parent and fix any that don't:
   - peer disconnect / dummy release (`release_player_dummy`,
     `reset_level_state` — does anything call `release_torch(client_id)` for
     dummies, or did only `release_mirror` ever do it?),
   - level change (`xrr_net_level_change.cpp` says it detaches tracked
     weapons/torches/props — verify dummies included),
   - the `CAttachmentOwner::net_Destroy` `R_ASSERT(empty())` hazard
     documented in `release_torch` (enable(false) before release) — this is
     the crash-shaped risk of this feature; test level unload with a lit
     avatar torch explicitly.
5. **Do not touch**: the sender's two-light collapse (head ∪ hand →
   `device_torch`), the `AI_TORCH` mirror-NPC path (separate
   writer/reader, works), the `xrr_is_mirror_torch_item` Lua-binding guards
   (they already protect whatever `m_torches` tracks — avatar torches will be
   covered for free once tracked there), and the `CFlashlight`
   `ParentIsLocalActor` HUD gate from `68762f485` (the avatar never holds a
   CFlashlight; the mirror torch is a `CTorch`, not a HUD item).

## Rules — load-bearing

1. **Wire-neutral.** `torch_on`/`torch_sec` are already on `PLAYER_EQUIPPED`
   and PeerDb already captures/persists `torch_section`. No `XrrMsgType`
   slot, no `XRR_PROTOCOL_VERSION` bump. If you think you need one, the
   diagnosis is wrong — stop and flag.
2. **Align with the mirror mechanism, don't invent an avatar-specific torch
   layer.** One `ensure_torch` serving both mirror NPCs and player dummies is
   the correct end state (it already serves proxies historically and the
   deferred path already calls it for dummies). A parallel
   `avatar_torch_*` subsystem would be the two-sources-of-truth smell.
3. User builds (`.\build.ps1`) and tests in-game — never build or commit
   yourself; commit only when told, `fix(avatar):` style with
   `Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>`. Update
   `docs/plans/xrr_actor_avatar_pivot.md` (Stage-3 item) and
   `.claude/memory/project_peer_actor_proxy.md` when it lands.
4. Solo/vanilla byte-for-byte: every change sits behind the session-active
   mirror registry (`m_torches` empty solo; `ensure_torch` only reachable
   from RPC handlers and the spawn drain).

## Test criteria

- Peer toggles **head torch** (L) at night → host sees the torch model +
  light cone at the avatar's head within one `PLAYER_EQUIPPED` poll (~4 Hz);
  toggling off kills the cone (item stays, per the keep-alive design).
- Peer toggles the **hand-held flashlight** instead → same mirror head-torch
  lights up on the host (the canonical collapse).
- Host toggles their torch → each peer sees it on the host's avatar
  (symmetric — the host's own `send_equipped` carries it).
- Peer **joins with torch already on** → torch lit after the avatar spawns
  (deferred-equip path).
- Peer **disconnects** with torch on → torch entity released, no orphan
  glow; **level change** and **quit-to-menu with a lit avatar torch** → no
  `CAttachmentOwner` assert / CTD on unload.
- Solo: unchanged, byte-for-byte.
