# Mod notes — New Storylines (Demonized)

`197- New Storylines (DLTX minimodpack) - Demonized`, enabled in the `G.A.M.M.A` profile. This
note covers its story scanner. The mod's dialog spawns and Hidden Threat cutscenes are patched in
the same file, `xrRazom/gamedata/scripts/mod_patches/xrr_patch_new_storylines.script`.

## The story scanner

`operacia_monolith.script` registers `actor_on_update`. Each tick it tests the hour, info portions
and `db.actor:object(sec)` gates. When a stage is due it gives the next task and spawns its quest
NPC with `alife(...):create(...):on_death()`.

Two co-op problems follow:

1. **Peer crash.** On a peer, `alife():create` is refused by the client create gate and returns
   nil. The scanner then indexes that nil as it spawns the informer, and the peer dies with a
   FATAL.
2. **Stalled story.** The host runs the scanner alone, and `db.actor:object(sec)` sees only the
   host's inventory. A trigger item carried by a peer never advances the stage.

## Our patch

- **Peer:** the scanner is unregistered. It is the
  `{ "operacia_monolith", "actor_on_update" }` row in `xrr_patch_peer_world_init.script`.
- **Host:** `see_party_holdings("operacia_monolith", "actor_on_update")` gives that one function a
  private environment with a `db` view. In it, `db.actor:object(sec)` also answers true when any
  player holds the section (`XrrAlife():PartyItemCount(sec)`). Only the function's own `db` lookups
  see the view. Code it calls still gets the real `db.actor`, because engine calls expect a real
  game object. The view applies only while `XrrHosting`.

Dialog preconditions such as `have_cs_pda` stay per-talker: the player in the dialog must hold
the item.

## Verification

The scripted test `tools/xrr_test/tests/new_storylines_scanner.lua` (`-Peer -Gamma`, save
`test_place`) passes. With the peer row removed, the same test reproduces the tester's FATAL.
The test gives `cs_story_task0_done` if the save lacks it and clears the later infos itself.
Not yet confirmed in a hand-played session.

## Open

- Hidden Threat's `red_location` / `green_location` map spots need triage on a peer.
- Hidden Threat's 11 NPC-opened dialogs (`meet_dialog = sl_hidden_threat_dialog_*` in its
  `configs/scripts/*hidden_threat*` logic) now reach a peer through the talk grant's start dialog
  ([npc_mirror_sync.md](../../guides/npc_mirror_sync.md#talking)) †. Whether their actions work when a
  peer runs them is unchecked.

## Reuse

If a second mod gates a host-side scanner on `db.actor:object()`, move `see_party_holdings` into
a shared module instead of copying it. The class is described in
[HOOK_SURFACE.md](../HOOK_SURFACE.md#quest-dialog-and-task-surface).
