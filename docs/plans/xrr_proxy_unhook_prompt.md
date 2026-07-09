# Proxy-check sweep + CProxyStalker unhook — session prompt

Paste-ready prompt. Scope: find every remaining proxy-typed check
(`smart_cast<CProxyStalker*>`, `clsid.proxy_stalker`, `resolve_proxy`, …),
migrate each to avatar/class-agnostic handling, and finish by unhooking
CProxyStalker entirely (plan Stage 4). Written 2026-07-09 after round 8
(df9b9a1d3); the avatar now covers effectively all proxy-era sync.

## Prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot` (rounds 1-8
> committed through df9b9a1d3/50c729ecb; read
> docs/plans/xrr_actor_avatar_pivot.md — especially the Stage 4 retirement
> section — and the handoff doc first). Task: sweep the codebase for every
> check that types on the PLAYER PROXY (CProxyStalker and its aliases),
> migrate what the avatar needs, and unhook CProxyStalker at the end.
>
> Use a workflow to fan out the inventory phase: parallel searchers, one per
> pattern family, each returning file:line + a one-line classification. Then
> migrate serially (one channel per commit) — migration itself is NOT
> parallel work.
>
> **Pattern families for the sweep** (seed list — extend, don't trust it as
> complete):
> - C++ typed checks: `smart_cast<CProxyStalker*>`, `CProxyStalker*`
>   parameters/members, `#include "xrr_proxy_stalker.h"`.
> - C++ dispatch: `resolve_proxy` (believed caller-less after round 8 —
>   verify, then delete), dual proxy/avatar branches in
>   xrr_rpc_player_sync.cpp (PLAYER_STATE / PLAYER_EQUIPPED / PLAYER_DIED /
>   PLAYER_GRENADE_THROW / PEER_ANIM) and xrr_net_script.cpp Lua accessors.
> - Section/CLSID: `proxy_stalker` string (C++, LTX, Lua),
>   `proxy_section_for_faction` (xrr_peer_proxy.cpp — the spawn choke point),
>   `AI_PXSTL` / `CLSID_AI_PROXY_STALKER` (clsid_game.h +
>   object_factory_register.cpp).
> - Lua — bigger than it looks (14 scripts, ~160 "proxy" mentions; sweep
>   case-insensitively), three classes:
>   (i) THE typed hook: xrr_patch_common.script `PROXY_CLSID =
>   clsid.proxy_stalker` + the scoped IsStalker swap
>   (call_with_proxy_isstalker) feeding xr_danger.evaluate and
>   heli_combat:is_enemy. Migration is a DECISION, not a rename: the avatar
>   clsid is `xrr_avatar` (check it's exposed to Lua like proxy_stalker
>   was), but vanilla may already handle actor-classed attackers natively
>   on those two paths — measure with the avatar before porting the swap;
>   the swap may simply retire. Its neighbor sites 1-2
>   (ignore_enemy_by_overrides / is_enemy) are IsPlayerDummy-keyed —
>   bucket (d).
>   (ii) ID-keyed logic merely NAMED proxy (xrr_patch_disguise suspicion
>   host_memory, xrr_callbacks heli target ids, xrr_patch_meet posture/
>   look-at, xrr_patch_wounded/inventory/pda/quests/radio/warfare/
>   workshop, xrr_net_server): resolves dummies via level.object_by_id /
>   XrrPlayers() accessors → class-agnostic, BUT verify each for
>   stalker-only game-object METHOD calls on the resolved object (an
>   actor-classed object answers a different Lua API subset than a
>   stalker); rename proxy→dummy/avatar at unhook.
>   (iii) comments/log strings — wording only.
> - Proxy-only implementation files (die with the class, nothing to migrate):
>   xrr_proxy_stalker.cpp/.h, xrr_proxy_anim.cpp/.h (XrrProxyActorAnim),
>   xrr_remote_phys_sync.cpp/.h (CRemotePhysSync), xrr_player_lean.cpp
>   (spine-bone overrides), xrr_peer_anim.cpp (stalker script-anim channel —
>   check what play_use_anim already replaced).
> - Comments naming CProxyStalker in engine files (CustomMonster_inline.h,
>   PHMovementControl.cpp, ai_stalker*.cpp/h, entity_alive.cpp) — doc
>   updates only, no behavior.
> - LTX: mod_system_xrr_proxy.ltx holds BOTH the proxy_stalker faction
>   sections AND [xrr_avatar] + the avatar_use_actor_class flag — prune the
>   proxy halves, keep the avatar ones. Check
>   mod_system_xrr_attachments.ltx and the proxy OMF assets
>   (meshes/actors/modded_stalker_animations) for proxy-only leftovers.
>
> **Classify every hit into exactly one bucket:**
> (a) receive-path dispatch the avatar still needs → migrate to
>     class-agnostic (resolve_dummy_object + CInventoryOwner/CGameObject) or
>     an avatar method, following the established apply_* pattern;
> (b) proxy implementation → no migration, deleted at unhook;
> (c) comment/doc mention → update wording at unhook time;
> (d) already ID-based (xrr_is_player_dummy / register_player_dummy keying)
>     → verify class-agnostic, no change.
> Watch for the pivot's recurring trap in every (a): "is CActor ≠ is the
> player" — use identity (`pA == Actor()`) or ID predicates, never class
> tests. And the round-7c lesson: before writing replacement machinery,
> find the existing channel that already carries the data.
>
> **Nuances:**
> - XrrDeviceTorso (mirror/xrr_device_torso.*) is now SHARED — the avatar
>   drives the selector natively (xrr_device_torso_motion). Only its
>   stalker-driver hookups retire with the proxy; the class stays.
> - Mirror NPCs (CAI_Stalker clones of host NPCs) are OUT OF SCOPE — only
>   the player proxy retires. Don't touch xrr_mirror_* stalker handling
>   except where it branches specifically on CProxyStalker.
> - fire_mirror_shells / refill_weapon / ensure_weapon / ensure_detector /
>   ensure_prop are already CInventoryOwner/CGameObject-level — bucket (d),
>   verify only.
> - PeerDb, register/release_player_dummy, sidecar save — ID/netid-keyed,
>   bucket (d).
>
> **Unhook sequence (the end state — one commit per step, user-tested):**
> 1. Migrate every remaining (a) hit; avatar A/B-verified in-game per
>    channel.
> 2. Flip/remove `[xrrazom] avatar_use_actor_class` so the avatar is the
>    only spawn path (proxy_section_for_faction returns the avatar section
>    unconditionally). LTX rides the config fingerprint — host/peer mismatch
>    already auto-rejects; note whether removing the key changes the CRC and
>    call out that both installs must update together.
> 3. Delete bucket (b): proxy files, factory row + CLSID, proxy LTX
>    sections, Lua patch branches keyed to clsid.proxy_stalker, dead
>    resolve_proxy. Expected large negative diff (plan Stage 4 checkpoints).
> 4. Final sweep: dead `xrr_is_player_dummy` special-cases that native
>    avatar behavior obsoleted (Stage 4.2), stale comments, memory + plan
>    doc update, MEMORY.md index.
>
> **Rules:** (1) I build (.\build.ps1) and test in-game — never build or
> commit yourself; commit only when told, fix(avatar):/feat(avatar):/
> refactor(avatar): style with Co-Authored-By: Claude Fable 5
> <noreply@anthropic.com>. (2) Wire-neutral unless impossible — flag any
> protocol implication before implementing. (3) Vanilla/solo byte-for-byte
> (the LTX flag removal is the one deliberate exception — call it out).
> (4) Don't delete anything in step 3 until step 1-2 testing is green;
> deletion is the LAST commit series, trivially revertable.
>
> **Test criteria before the deletion commits:** full co-op smoke with
> avatar-only spawns — join both directions, locomotion/aim/fire/reload/GL/
> grenade/bolt/detector/PDA/use-anims, death+ragdoll, save/load ignores
> avatar, level transition, flag-off regression no longer applicable (flag
> gone), solo game untouched.
