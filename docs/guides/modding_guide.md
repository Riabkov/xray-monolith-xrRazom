# xrRazom Modding Guide

How to make your Anomaly mod work in xrRazom co-op, using the tools xrRazom
ships. Almost everything in this guide is plain Lua, plus a couple of small
config files — you never need to touch or even see the engine code. If you
can write an ordinary Anomaly script mod, you can do everything described here.

If something here doesn't match what you see in game, open an issue — don't
fight it alone.

> **Updating a patch written for 1.4?** `XrrMirrors():IsMirror` and a few
> other calls are gone in 1.5. The full list is in
> [Changes since 1.4](lua_api.md#changes-since-14) in the API reference.
> From 1.3, read [Changes since 1.3](lua_api.md#changes-since-13) too: host
> news became local unless you share it (§8).
>
> **†** marks behaviour that has not been run in-game yet.

**First patch? Read §1–§3** (the model, which machine you are on, the golden
rules), then only the section for your mod's problem:

| Your mod… | Read |
| --- | --- |
| treats `db.actor` as the only player, or asks "is this a stalker?" | §4.1–§4.3 |
| creates, releases or changes world objects | §4.4 and §6 |
| saves its own data | §5 |
| needs another player's machine to react | §7 |
| reacts to hits, pickups or another player's body | §4.6–§4.8 |

Then test it as §11 describes. §9 lists the patches xrRazom ships, a good
source of worked examples. Unfamiliar terms are in the
[glossary](../glossary.md).

---

## Contents

1. [The big picture](#1-the-big-picture)
2. [Which machine am I on?](#2-which-machine-am-i-on)
3. [Golden rules](#3-golden-rules)
4. [Making a mod peer-aware](#4-making-a-mod-peer-aware)
   - 4.1 ["The actor" is not the only player](#41-the-actor-is-not-the-only-player)
   - 4.2 [When vanilla asks "is this a stalker?"](#42-when-vanilla-asks-is-this-a-stalker)
   - 4.3 [Player state you can query](#43-player-state-you-can-query)
   - 4.4 [Peer side: keep your hands off the world](#44-peer-side-keep-your-hands-off-the-world)
   - 4.5 [When the mod compares against a literal `0`: `xrr_rewrites`](#45-when-the-mod-compares-against-a-literal-0-xrr_rewrites)
   - 4.6 [When a peer picks something up or drops it: `xrr_on_peer_item_take` / `_drop`](#46-when-a-peer-picks-something-up-or-drops-it-xrr_on_peer_item_take--_drop)
   - 4.7 [Another player's body: `avatar_on_*`](#47-another-players-body-avatar_on_)
   - 4.8 [When a peer shoots an NPC: hit callbacks and `DeclareHitScale`](#48-when-a-peer-shoots-an-npc-hit-callbacks-and-declarehitscale)
   - 4.9 [Cutscenes and restrictor effects: `register_effect`](#49-cutscenes-and-restrictor-effects-register_effect)
5. [Saving mod data](#5-saving-mod-data)
   - 5.1 [Why peers lose your mod's data](#51-why-peers-lose-your-mods-data)
   - 5.2 [Mod data in `m_data`: add it to the manifest](#52-mod-data-in-m_data-add-it-to-the-manifest)
   - 5.3 [Peer Vars: the explicit per-player store](#53-peer-vars-the-explicit-per-player-store)
   - 5.4 [No pstor key is machine-local](#54-no-pstor-key-is-machine-local)
   - 5.5 [Choosing, at a glance](#55-choosing-at-a-glance)
   - 5.6 [World registries in `m_data`: the world manifest](#56-world-registries-in-m_data-the-world-manifest)
   - 5.7 [Per-item state: it rides with the item](#57-per-item-state-it-rides-with-the-item)
6. [Changing the world from a peer: `xrr_use_intent`](#6-changing-the-world-from-a-peer-xrr_use_intent)
   - 6.1 [The core idea: actor half vs. world half](#61-the-core-idea-actor-half-vs-world-half)
   - 6.2 [Registering a verb (host side)](#62-registering-a-verb-host-side)
   - 6.3 [Fire-and-forget requests](#63-fire-and-forget-requests)
   - 6.4 [Requests that wait for an answer](#64-requests-that-wait-for-an-answer)
   - 6.5 [Use-intent rules](#65-use-intent-rules)
7. [Telling another player's machine to do something: `xrr_script_event`](#7-telling-another-players-machine-to-do-something-xrr_script_event)
8. [Smaller tools you will reach for](#8-smaller-tools-you-will-reach-for)
9. [A worked catalog: the shipped patches](#9-a-worked-catalog-the-shipped-patches)
10. [Anomaly scripting facts that bite patches](#10-anomaly-scripting-facts-that-bite-patches)
11. [Testing your patch](#11-testing-your-patch)
12. [Things that are NOT yours to solve](#12-things-that-are-not-yours-to-solve)

---

## 1. The big picture

xrRazom turns Anomaly into peer-to-peer co-op. One player is the **host**, the
others are **peers** (clients). There is no dedicated server — the host is a
normal player whose game also runs the world for everyone.

The one mental model to keep:

> **The host owns the world. Peers own only themselves.**

Concretely:

- **The host's game is the real one.** NPCs think, quests advance, loot spawns
  and time passes on the host. Everything else is a synchronized copy.
- **Each peer sees the host's NPCs as "mirrors"** — local puppet copies that
  are moved by network updates. Mirrors have no AI of their own. Your mod's
  NPC logic should never run on them.
- **The host sees each peer as an "avatar"** — a special actor-like entity
  standing where the remote player stands. It is *not* `db.actor`, and it is
  *not* a normal NPC either. A lot of co-op modding is teaching mods about
  avatars.
- **A peer never loads a save.** Saves live on the host; the level-change
  autosave a peer writes is never loaded. This is why per-player mod data
  needs the persistence tools in section 5.
- **Solo play must stay untouched.** Every co-op branch you add must be behind
  a guard, so that with no session running the game behaves exactly like it
  did before your patch. This is the number one rule of xrRazom development
  and it applies to your mod patches too.

What your mod *cannot* do from Lua: invent a brand-new network message or a
new synchronized subsystem. That is engine work. You rarely need one, though:
`xrr_use_intent` (§6) carries a peer's request to change the world,
`xrr_script_event` (§7) carries a named event to another machine, and the
manifests in §5 carry state. If your mod has a mechanic none of these cover,
open an issue — often an existing channel can be extended.

---

## 2. Which machine am I on?

Five plain globals answer this. They cost nothing to read — no engine call, no
garbage — so they are also the test for code that runs every frame or on every
NPC think. xrRazom keeps them current (seeded in `xrr_core.script`); read
them, never assign them:

| Global | True when… | Typical use |
| --- | --- | --- |
| `XrrOwnsWorld` | this machine runs the world — **hosting OR playing solo** | "authoritative" logic |
| `XrrPeering` | this world is a **peer's**: its stalkers and monsters are the host's, from the join until the level unloads | skip world-changing work, ask the host |
| `XrrHosting` | this machine is hosting a session (not solo) — even before anyone has joined | co-op-only host behaviour |
| `XrrSessionActive` | any co-op session is up, on this machine as host or peer | "solo stays vanilla" |
| `XrrPeerCount` | number of other players' avatars on this machine — on the host, the peers that have joined; `0` solo | "is there anyone to tell?" |

`XrrOwnsWorld` is always `not XrrPeering`. Two functions complete the set:

| Function | True when… | Typical use |
| --- | --- | --- |
| `XrrIsConnected()` | a live link to a host exists | before sending a request or a save to the host |
| `XrrWillHost()` | this machine is hosting, or is about to (see below) | host-only setup in `on_game_start` |

The pattern almost every patch follows:

```lua
if XrrPeering then
    -- peer: ask the host, or skip world-changing work
elseif XrrHosting then
    -- host: do it and make sure peers hear about it
    -- (the session may still have no peers; check XrrPeerCount > 0 if that matters)
else
    -- solo: run the original, untouched
end
```

**`XrrPeering` is the role; `XrrIsConnected()` is the link.** When the host
quits, crashes or ends the session, the peer's link is gone at once and
`XrrIsConnected()` turns false. The peer's world stays loaded for a moment
before it unloads, and its creatures are still the host's, so `XrrPeering`
stays true until then †. Decide what this machine may do with `XrrPeering`:

```lua
-- the mod's sweep would delete the host's creatures locally: never on a peer
if XrrPeering then return end
```

Decide whether a message can reach the host with `XrrIsConnected()`:

```lua
-- a peer var is stored on the host; with no link there is nobody to store it
if XrrIsConnected() then
    XrrPlayers():SetPeerVar("mymod_charge", tostring(charge))
end
```

**Deprecated names.** 1.4's function predicates still work in 1.5 and are
removed in 1.6. Each returns its replacement's value and logs one line per
script VM at its first call:

| Old | New | The warning |
| --- | --- | --- |
| `XrrIsHosted()` | `XrrHosting` | `[xrRazom] deprecated: XrrIsHosted() - use XrrHosting (caller <file>:<line>)` |
| `XrrIsHost()` | `XrrOwnsWorld` | `[xrRazom] deprecated: XrrIsHost() - use XrrOwnsWorld (caller <file>:<line>)` |
| `XrrIsClient()` | `XrrPeering` | `[xrRazom] deprecated: XrrIsClient() - use XrrPeering (caller <file>:<line>)` |

The new names are globals: drop the parentheses. The caller's file and line
are filled in only when the game runs with `-dbg`; otherwise they print as
`?:?`.

If your mod should also load on installs **without** xrRazom (plain Anomaly),
test for xrRazom itself first. `XrrNet` is an engine global of every xrRazom
exe, present in every script VM, the main menu included:

```lua
local function coop_peer()
    return XrrNet ~= nil and XrrPeering == true
end
```

The older `XrrIsConnected ~= nil` test keeps working inside a game. Neither it
nor the plain globals are a presence test at the main menu before the first
game or join: they are `nil` there even with xrRazom installed.

One timing trap: the host's session opens on the actor's first update, so
`XrrHosting` is still `false` inside `on_game_start`. Host-only setup that
has to run there (a one-time bake of world loot, say) checks
**`XrrWillHost()`** instead — true when the session is already up *or* the
player has hosting switched on and this machine hasn't joined anyone. See
`xrr_patch_game_setup.script` for the shape.

The session helpers live in `xrr_core.script`; the player-identity helpers
used in §4 (`XrrAnyPlayerWithin`, `XrrIsPlayerId`, `XrrAvatarAwareCall`,
`XrrPlayerIdentityCall`) live in `xrr_patch_common.script`.

Beyond these helpers, xrRazom exposes its whole Lua API through seven global
accessor objects: `XrrNet()` (session), `XrrPlayers()` (players and avatars),
`XrrMirrors()` (mirror NPCs), `XrrAlife()` (entities, tasks, quests),
`XrrWorld()` (world state), `XrrPda()` (the player's own record: knowledge
grants, stats, rank) and `XrrMcm()` (host-authored MCM settings). The full
method-by-method reference is
the [API reference](lua_api.md) — this guide only walks through the parts you
will use most.

---

## 3. Golden rules

Short version of everything that bites people:

1. **Guard every branch.** Solo must behave byte-for-byte like vanilla.
2. **Peers never create or delete world objects.** No `alife():create(...)`,
   no `alife():release(...)` on a peer — the ids would clash with the host's
   world or delete someone else's entity locally. Ask the host instead
   (sections 4.4 and 6).
3. **Never run NPC logic on the host's creatures.** On a peer (`XrrPeering`
   is true), every stalker and monster is the host's, alive or dead: it runs no AI
   and takes no scheme, brain, timer or loot logic from your mod. Run that logic on
   the host only. A player avatar is identified with
   `XrrPlayers():IsPlayerDummy(obj:id())`.
4. **Player identity is a string.** A player's network id ("netid") is a
   Steam64 number too big for Lua numbers. Every API passes it as a decimal
   *string*. Never call `tonumber` on it — the low digits silently corrupt.
5. **One patch file per mod.** Look at xrRazom's `xrr_patch_<mod>.script`
   files in the installed `gamedata\scripts\`: each third-party-mod patch
   supports exactly one mod. (The one shared file,
   `xrr_patch_peer_world_init.script`, holds a row per mod whose redundant
   world-init — a first-run spawner, a release sweep — only needs muting on the
   peer.) Do the same for yours, and check that the target
   mod is actually installed (`if not some_module then return end`) **inside
   `on_game_start`**, not at file scope: naming a module that isn't loaded yet
   loads it on the spot, ahead of its turn. Use its lowercased file name.
6. **Wrap, don't replace — and capture late.** Save the original function into
   a local and call it from your wrapper; other mods may be wrapping the same
   function. Take that local in `on_game_start`, not at file scope:
   `axr_main.on_game_start` runs every script's file scope (in name order)
   before any `on_game_start`, and mods patch from `zz*` files that sort after
   `xrr_*`, so a file-scope capture misses their replacement. Declare the
   local without a value at file scope, so your wrapper closures see it, and
   assign it in `on_game_start`. The miss can be total: some modpacks ship the
   patched function in its base script as an empty stub, and a capture of that
   stub delegates to nothing, with no error and no log line.

   Wrap a class method on the class, which is a field of its module:
   `class "heli_combat"` in `heli_combat.script` is
   `heli_combat.heli_combat`, so wrap `heli_combat.heli_combat.is_enemy`.
   Assigning `heli_combat.is_enemy` only creates a field nothing reads.

---

## 4. Making a mod peer-aware

Most single-player mods assume there is exactly one player: `db.actor`. In
co-op that assumption breaks in two directions — on the host there are *more
players than db.actor*, and on a peer *the world isn't yours to change*. This
section covers the host side; peer-side world changes are section 6.

### 4.1 "The actor" is not the only player

On the host, each connected player is an **avatar** entity. Test for one with:

```lua
XrrPlayers():IsPlayerDummy(obj:id())   -- true if obj is a player's avatar
```

("player dummy" is the internal name for an avatar.)

So a check like "did the actor do this?" usually needs to become "did the
actor **or any avatar** do this?". Example — a proximity check that only
looked at `db.actor`:

```lua
-- Before (solo thinking):
if db.actor:position():distance_to(campfire:position()) < 3 then ...

-- After (co-op aware): any player, host actor or peer avatar
if XrrAnyPlayerWithin(campfire, 3) then ...
```

`XrrAnyPlayerWithin(target, range)` is a global. `target` is a game object;
the range is inclusive, so `not XrrAnyPlayerWithin(x, r)` is the `> r` half.
Solo it is the `db.actor` test it replaces plus an alive check: a dead player,
host or peer, counts as absent.

If you need the players themselves rather than a yes/no,
`xrr_patch_common.alive_players()` returns the living ones, the local player
(`db.actor`) first. A downed player still passes `alive()`; test it with
`xrr_patch_common.player_downed(id)`. Underneath `alive_players`,
`XrrPlayers():GetPeerCount()` / `GetPeerLocalIdAt(i)` is the standard way to
visit every *other* player's avatar. The local player is `db.actor` and is not
in that list: loop over it **and** check `db.actor`.

More ready-made questions about where the players are:

```lua
XrrPlayers():AnyPlayerInside(zone:id())      -- host-only: is any player inside
                                             -- this zone?
XrrPlayers():AllPlayersInside(zone:id())     -- host-only: is every player
                                             -- inside it?
XrrPlayers():NearestPlayerDistSqr(x, y, z)   -- squared distance to the nearest
                                             -- player (works solo too)
XrrPlayers():AnyPeerBeyond(radius)           -- is anyone far from me? (gate
                                             -- "the party must be together")
XrrPlayers():NearestPlayerInRangeXZ(x, z, r) -- host-only: who is closest to
                                             -- this map point? "" = nobody,
                                             -- "host", or a peer's netid
```

All but `AnyPeerBeyond` count the local player as well as the avatars, and only
living players. "Host-only" means they return `false` (or `""`) anywhere but
a hosting machine — solo included, so keep your vanilla test for the solo branch. The
zone pair is what `patch_actor_in_zone_team` in `xrr_patch_common.script` uses
to make the vanilla "actor is inside zone X" quest conditions fire when *any*
player stands in the zone, not just the host.

`NearestPlayerInRangeXZ` is what makes warfare base captures work when a peer,
not the host, is standing on the point — see `xrr_patch_warfare.script`.

The same question for **possession** — "is a player carrying this item?" —
has two helpers in `xrr_patch_common.script`, for the host side:

```lua
xrr_patch_common.player_holder_id(item_id)  -- id of the player holding the
                                            -- server object (host actor or a
                                            -- peer avatar), or nil
xrr_patch_common.player_holding(item_id)    -- that holder's game object, or
                                            -- nil when it is not online here
```

Both answer from the server object's parent, so a peer who carried the item
onto another level still counts. Reach for them where a mod tests
`utils_item.has_item_by_id` or walks `db.actor`'s inventory for a specific
id: that reads a peer-held item as absent. The shipped user is the fate
quest in `xrr_patch_quests.script`, which completes the search when *any*
player picks up the quest PDA — by id, not by section, since `broken_pda` is
common junk loot.

### 4.2 When vanilla asks "is this a stalker?"

Tons of vanilla and mod code filters targets with `IsStalker(obj)`. A player
avatar is deliberately **not** a stalker to that check (otherwise every corpse
looter, companion recruiter and loot script would treat remote players as
NPCs). But that means kill trackers, news, faction relations etc. ignore peer
kills.

The tool for this is the global **`XrrAvatarAwareCall`**. It runs one function
with `IsStalker` temporarily answering "yes" for avatars, then puts everything
back — so the widening only applies exactly where you asked for it:

```lua
local ok, result = XrrAvatarAwareCall(some_function, arg1, arg2)
if not ok then
    log("my_patch: some_function crashed: " .. tostring(result))
end
```

It is `pcall`-shaped: `ok` is `false` when the function threw, and only the
function's first return value comes back.

Real example, from `xrr_patch_kill_tracker.script` (Milspec PDA's kill
tracker logged every peer kill as "The Zone"). The tracker's `safename(obj)`
turns a victim or killer into a display name; it only needs to see an avatar
as a stalker:

```lua
function on_game_start()
    if not ish_kill_tracker then return end
    local orig_safename = ish_kill_tracker.safename
    ish_kill_tracker.safename = function(obj)
        if obj and XrrPlayers():IsPlayerDummy(obj:id()) then
            local ok, result = XrrAvatarAwareCall(orig_safename, obj)
            if ok then return result end
            return nil
        end
        return orig_safename(obj)                   -- vanilla path
    end
end
```

**Wrap the narrowest function that needs it.** Under the widening, code
treats the avatar as a stalker — but the avatar's *server* object has none of
a stalker's methods, so a body that goes on to call
`alife_object(id):character_name()` errors. That is why this patch wraps
`safename` and not the tracker's whole `new_kill`.

**Gotcha:** if the mod registered its function as a script callback
(`RegisterScriptCallback("npc_on_death_callback", ...)`) *before* your patch
ran, replacing the module field is not enough — the callback system holds the
old function. Unregister the original and register your wrapper:

```lua
UnregisterScriptCallback("npc_on_death_callback", orig_fn)
RegisterScriptCallback("npc_on_death_callback", wrapped_fn)
```

The shipped instance is `patch_game_relations_avatar_killer` in
`xrr_patch_common.script`, which re-registers
`game_relations.online_npc_on_death`. The registry keys on the function
value (`axr_main.callback_set`), which is also why setting a registered field
to a no-op (`mod.handler = NOP`) switches nothing off: the original keeps
running, and the mod's own `UnregisterScriptCallback` stops matching. To
silence a registered handler, unregister it (`unregister_cb` in
`xrr_patch_client.script`).

More `XrrAvatarAwareCall` users to crib from: `xrr_patch_stealth.script` and
several sites inside `xrr_patch_common.script` (death news, faction
relations, enemy and danger evaluation, rank names).

One related helper: `character_community(avatar)` already returns the remote
player's real faction — xrRazom fixes that globally, you don't need to.

**Running a function as another player.** `XrrAvatarAwareCall` only widens
`IsStalker`. When the mod's code reads `db.actor` — "the player's inventory",
"the player's position" — and you need it to act for a peer, use the bigger
swap, **`XrrPlayerIdentityCall(avatar, fn, ...)`**. It runs `fn` with
`db.actor`, `AC_ID`, `IsStalker` *and* `level.actor_moving_state` (so
`IsMoveState(state)` reads the avatar's movement) all answering as `avatar`, restores
them, and returns `fn`'s first result. Unlike `XrrAvatarAwareCall` it
re-raises any error `fn` threw, so wrap it in `pcall` yourself if the call may
fail:

```lua
local ok, err = pcall(XrrPlayerIdentityCall, avatar, my_mod.give_bonus)
```

Shipped users include `xrr_patch_ai_rework.script`,
`xrr_patch_night_mutants.script`, `xrr_patch_wpo.script` and
`xrr_patch_mags_redux.script`.

One thing the swap does not move: **info portions**. `give_info` /
`has_info` under the swap act on the local player, not the avatar — info
portions are shared by the whole party anyway, so there is no per-avatar set
to read.

### 4.3 Player state you can query

When NPC-reaction or UI logic needs to know what a *remote* player is doing:

```lua
XrrPlayers():IsProxySafemode(id)        -- weapon lowered?
XrrPlayers():IsProxyWeaponStrapped(id)  -- weapon on the back?
XrrPlayers():GetPeerHealthAt(i)         -- 0..1 health for party UI
XrrPlayers():GetPeerFactionAt(i)        -- community shown to the world
XrrPlayers():IsPeerWoundedAt(i)         -- downed / needs rescue?
XrrPlayers():GetPeerNetidAt(i)          -- netid (string) for keying state
XrrPlayers():PlayerDummyPeerNetid(id)   -- avatar id -> netid, "0" if not an avatar
XrrPlayers():AvatarMoveState(id)        -- movement word, for IsMoveState(state, word)
```

The full list, nicknames and outfits included, is in the
[API reference](lua_api.md#identity--party-list).

### 4.4 Peer side: keep your hands off the world

On a peer, mod code that "cleans up", "respawns" or "sweeps" entities is
dangerous: the entities belong to the host, and a local release desyncs or
crashes. The usual fix is simply to **switch that code off on peers**:

```lua
function on_game_start()
    if not some_mod then return end
    local orig = some_mod.clean_old_stuff
    some_mod.clean_old_stuff = function(...)
        if XrrPeering then return end   -- the host does it; its result replicates
        return orig(...)
    end
end
```

`xrr_patch_drx_da.script` gates nine such lifecycle functions of the Dynamic
Anomalies mod (search for `PEER_NOP`).

If a peer legitimately needs something *removed* (the player packed up their
own tent, say), ask the host instead of releasing locally:

```lua
XrrAlife():RequestEntityDespawn(id)     -- host releases it; the removal
                                        -- comes back to everyone as sync
```

On either side, `alife_release_client(se_obj)` / `alife_release_client_id(id)`
does the right thing by itself: a real release on the host or solo, that
request on a peer.

And on the **host**, keep calling vanilla's `alife_release(se_obj)` /
`alife_release_id(id)`: in a session xrRazom routes them through the safe
removal path, and they also handle squads and squad members. For a raw id
with no server object to hand, use the global `xrr_release_entity(id)` —
never raw `alife():release()`.

xrRazom already catches the most common world writes at the engine, so on a
peer some vanilla calls quietly do something other than what your mod expects.
Know them before you debug "my call did nothing":

| On a peer, this call… | …does this instead |
| --- | --- |
| `alife():create(...)` / `create_ammo` / `register` unless the local actor is named as the parent; `create(spawn_id)` and `create_on_level`, which name no parent (all of them pass inside a peer-chain window) | returns `nil` — the host spawns world objects |
| `xrr_release_entity`, `alife():release`, `obj:destroy_object()` on anything the host owns that is not in your own inventory — an item in a box, corpse, NPC or another player's inventory, a world fixture, a squad, a mirror NPC or an avatar | refused, with a log line |
| `alife():teleport_object(...)` on a world object (a prop, a car, a stash) | sent to the host, which moves it and tells everyone. On a mirror NPC or a squad: refused |
| a script health write (`obj.health = …`, `change_health`, `set_health_ex`) on a mirror NPC, a mirror corpse or another player's avatar | ignored — the host streams that health |
| `ammo_set_count` on an ammo box the host owns (in a box, corpse, NPC or another player's inventory, or a world fixture) | ignored, with a log line (at most one a second) |
| `unload_magazine` / `force_unload_magazine` / `weapon_addon_detach` on a weapon in a box or corpse (unload also on the ground) | sent to the host to do; the result arrives as sync. On a live NPC's weapon, unload is refused |
| `obj:explode()` on an explosive lying in the world | ignored — the host's explosion is replayed instead |
| `npc:buy_supplies(...)` (trader restock) | silently ignored — restock runs on the host |
| `level.change_game_time(...)` | blocked — see "An action that spends game time on a peer" in §8 |
| a task's `on_init` effects | never run on the peer — the host runs them and the result replicates |

Two notes on the table. The release and ammo rows do **not** cover an item the
host dropped loose on the ground: a peer can still delete or change one
locally, and must not — ask the host (`RequestEntityDespawn` for a removal). And the health row applies on the host
too: a script health write to a peer's avatar is ignored there, because that
player's own machine owns their health.

**A dialog action that spawns into the world.** A dialog's `<action>` runs only
on the machine of whoever is talking, so when a peer talks, the create in it is
blocked (the `alife():create` row above, or the stubbed `create_squad`) and the
item or squad never exists. Its `<give_info>` still syncs, though, so the dialog
closes for everyone. Hand the whole action to the host:

```lua
function on_game_start()
    xrr_dialog_delegate.run_on_host("my_dialogs", "give_quest_and_spawn_item")
end
```

On a peer the action is sent to the host, which runs it with
`(db.actor, <the NPC the peer was talking to>)`. Any `give_task` inside it then
reaches every player through the usual task sync. Solo and on the host the
action runs unchanged. `xrr_patch_quest_story_dialogs.script` and
`xrr_patch_new_storylines.script` carry the shipped rows.

### 4.5 When the mod compares against a literal `0`: `xrr_rewrites`

Everything in 4.1 and 4.2 works by *wrapping*: your patch replaces a module
field and, for a player's action, runs the original with `IsStalker`,
`db.actor` or `AC_ID` temporarily pointed at that player. That reaches any
code that reads those **names**. It cannot reach a script that spells "the
player" as a bare number:

```lua
if shit.draftsman:id() == 0 then      -- the actor's id is always 0 …
if killer_id ~= 0 then return end     -- … so a peer avatar fails every one
```

A swap rebinds a name; a literal has no name to rebind. Wrapping such a
function and re-running "the part after the check" for avatars means copying
the mod's body into your patch, which drifts the day the mod updates. Don't.

Instead, ship a **rewrite**: one small config file, no Lua, that tells the
engine to swap an exact piece of text for another as the script is loaded.
Put it in your mod at `gamedata\configs\xrr_rewrites\<anything>.ltx`:

```ini
; Useful Idiots — is_danger tests the player by literal id; make it any player.
[illish.patches.xr_danger]
from_1 = "dangerObject:id() == 0"
to_1   = "XrrIsPlayerId(dangerObject:id())"
from_2 = "dangerObject:id() ~= 0"
to_2   = "not XrrIsPlayerId(dangerObject:id())"
```

This one already ships, in `configs/xrr_rewrites/xrr_useful_idiots.ltx`: read
it, don't copy it. A second copy of a shipped pair matches nothing once the
first has applied, and rule 2 below then switches off every rewrite of that
script.

- **Section name** = the script's name without `.script` (`gameplay_silent_kills`),
  or, for a Lua package the mod pulls in with `require`, the dotted module
  name (`illish.patches.xr_danger`). Case does not matter.
- **`from_N` / `to_N`** pair up by number. Always quote them — the quotes are
  what let `==`, spaces and `;` survive the ini parser.
- **`XrrIsPlayerId(id)`** is the global you will usually want on the right:
  true for the local actor (id 0) and, in a session, for any player's avatar.
  Solo, it is exactly `id == 0`, so single-player behaviour is unchanged.
- **`XrrAnyPlayerWithin(target, range)`** (§4.1) is the other one, for the
  literal's twin — a hard-coded `distance_to(db.actor:position()) < N` that no
  swap reaches either. A shipped example is
  `configs/xrr_rewrites/xrr_trader_autoinject.ltx`, which turns GAMMA's
  "restock only while the actor is within 20 m of Sidorovich" into a test that
  counts a peer at the counter.

That is the whole tool. On the next launch the log shows what happened:

```text
[xrRazom][rewrite] illish.patches.xr_danger: 2 site(s) registered from my_mod.ltx
[xrRazom][rewrite] illish.patches.xr_danger: 2 site(s) rewritten
```

The first line is once per launch, the second once per game start. Every
failure starts with `[xrRazom][rewrite] INSTALL FAILED:` instead — read it. A
missing or doubled string is named in the line, and the file then loads
exactly as the mod shipped it. That is deliberate: a rewrite never
half-applies.

**The rules the engine enforces:**

1. **Each `from` must occur exactly once** in the file. Pick a long enough
   string that it can only mean the one place you intend — `id() == 0` alone
   will usually match more than once; `shit.draftsman:id() == 0` will not.
2. **All or nothing, per script.** Every section naming the same script is
   merged — from *every* ltx in the folder, yours and other mods' — and
   applied as one. One stale pair anywhere switches off every rewrite of that
   script, not just yours.
3. **Pairs apply in ascending `N`** within a file (merged files apply in
   folder-listing order), each to the text the earlier pairs produced. A
   `from_N` must not match text an earlier `to_M` put there.
4. **One line in, one line out.** Values live on one ini line, so a rewrite
   can never shift line numbers; stack traces still point where they should.
   A pair with an empty or multi-line value drops that file's section at
   launch.
5. **Every machine must ship the same rewrite files.** Their names and parsed
   keys and values (comments and line endings don't count) are part of the
   config check at join, so the host refuses a peer whose
   `xrr_rewrites\` folder differs (unless the host has switched the mod
   check off).
6. **Config is read once per launch.** Editing the ltx needs a restart, not
   a reload.
7. It reaches `*.script` files and `require`-loaded `.lua` packages — not
   files a mod loads through its own `loadfile` / `dofile`.

**The rules you enforce on yourself:**

- **A token or a clause, never a body.** If the right-hand side is more than
  a line, you are re-implementing the mod, and the wrap-and-swap tools in
  4.1/4.2 (or a talk with the mod's author) are the right route.
- **Leave a trail.** The file on disk no longer says what runs, and a grep
  through the mod will never show your change. Name the site and the reason
  in the ltx comment, exactly as the example does.
- **Prefer a wrap when a wrap can reach it.** A rewrite is for the literal
  that nothing else can touch. Most identity problems are `db.actor` /
  `AC_ID` / `IsStalker` spellings, and those are 4.1 and 4.2.
- **Ask upstream too.** The honest fix is one token in the mod itself
  (`== 0` → `== AC_ID`). File it with the author; when it lands, your rewrite
  fails loudly on the changed line and you delete the ltx.

The rewrite converts the literal into the *name* form. It does not by itself
decide *which* player: that is still `XrrPlayerIdentityCall` (§4.2) running
the code under a player's identity. xrRazom already does this for the danger
evaluator and the before-hit dispatch; anything else needs its own wrap first.
Think of the two as a pair.

### 4.6 When a peer picks something up or drops it: `xrr_on_peer_item_take` / `_drop`

A lot of mods do bookkeeping in `actor_on_item_take`: release a loot spot and
reseed it, un-mark the item in a litter tracker, close a quest latch, apply a
roll the mod parked until pickup. On the host, a **peer's** ground pickup
never fires that callback — the item simply changes owner, and no vanilla take
contract fits (`actor_on_item_take` means "the local player did this",
`npc_on_item_take` handlers read the taker as a stalker). So the host's tables
silently keep the item as still lying on the ground.

xrRazom fires its own callback for exactly this:

```lua
-- host only; avatar_id is the taker's avatar, item_id the item
local function on_peer_item_take(avatar_id, item_id)
    if release_item_manager.unmark_item then
        release_item_manager.unmark_item(item_id)
    end
end

function on_game_start()
    RegisterScriptCallback("xrr_on_peer_item_take", on_peer_item_take)
end
```

(That is essentially all of `xrr_patch_release_item_manager.script`.)
Register it unconditionally — nothing emits it on a peer, so a guard buys
nothing.

The contract, and the part that makes it useful:

- **It fires *before* the item changes hands**, while the item is still where
  it was — on the ground, in a box or in a corpse. It fires only for an item
  that is online on the host, so `level.object_by_id(item_id)` always returns
  it; a take of an item that is offline on the host raises nothing.
- **You may bake the item in place** — `set_condition`, `set_remaining_uses`,
  `ammo_set_count`, upgrades — and the change reaches the taker *ahead of*
  their take, so their tooltip, inventory and save all show your value. Do it
  synchronously: anything parked in `ItemProcessor` lands a tick later, on an
  item the peer already owns.
- **A condition or uses bake must also write the binder's table.** Vanilla
  `bind_item` keeps its own copy (`bind_item.item_condition[id]`,
  `bind_item.item_uses[id]`, and `item_device.dev_condition[id]` for
  devices) and restores it over the engine value whenever
  the item spawns — including on the taker's machine. A bake that skips the
  table is silently undone. `bake()` in `xrr_patch_game_setup.script` shows
  both halves.
- For an item that has no live object yet (an eager bake at session start,
  before the loot comes online), the engine gives Lua no setter —
  `XrrAlife():SetItemCondition(id, c)` / `XrrAlife():SetAmmoCount(id, n)`
  write the server entity for you (host only; they return `false` on a peer).
  The binder-table rule above applies to them too.
- **Never release, reparent or destroy the item** from the handler. The
  transfer refuses, loudly.
- **Never raise `actor_on_item_take` from it** (`SendScriptCallback`). The
  taker's own machine already ran every actor-local handler — HUD message,
  ammo aggregation, animation. Raising them on the host would run all of them
  against the *host's* screen and inventory. Calling one mod's own handler
  directly is fine when its body is pure host bookkeeping, as
  `xrr_patch_drx_da.script` does. The other side of this rule: the peer's own
  `actor_on_item_take` does run, on the peer, with every handler the peer has
  loaded, so anything actor-local is already covered.

The worked example with a bake is `xrr_patch_game_setup.script`: base game
`game_setup` (and GAMMA's ZCP copies) seeds world loot at section defaults and
applies the real condition roll only from `actor_on_item_take`. The
patch's handler releases the spot, reseeds, and writes the roll onto the live item so
the peer receives it already rolled. `xrr_patch_drx_da.script` and
`xrr_patch_anomalies.script` are two more examples (look for their
`on_peer_*_take` handlers).

**Refusing a peer's pickup: `xrr_on_peer_item_before_pickup`.** A mod that
refuses pickups in `actor_on_item_before_pickup` from a table only the host
fills (a display copy, a decoy) protects nothing against a peer: the peer runs
that callback against its own empty copy. The host fires
`xrr_on_peer_item_before_pickup(avatar_id, item_id, flags)` on a peer's ground
pickup before the take; set `flags.ret_value = false` to refuse it. Only veto
from host state: never act on the item or the actor, and never forward an
animation-delay handler (FDDA's always answers `false`). The worked example is
`xrr_patch_hf_gadgets.script`.

**Drops.** When a peer drops an item, the host's `actor_on_item_drop` does
not fire either, so mods that track dropped items never hear of it. For that,
register `xrr_on_peer_item_drop`:

```lua
-- host only; fires after the item is on the ground
local function on_peer_item_drop(avatar_id, item_id)
    local se = alife_object(item_id)   -- the item may not be online yet
    if se then my_mod.track_dropped(item_id, se:name()) end
end
```

`avatar_id` is `65535` when the dropper has no avatar on the host. Use it to
record the drop, not to change the item. `xrr_patch_release_item_manager.script`
uses both callbacks: base Anomaly's litter cleaner deletes dropped items after
a few in-game hours, and without them it would never delete what peers drop.

### 4.7 Another player's body: `avatar_on_*`

Many mods add sound to the player's own body from `actor_on_footstep`,
`actor_on_jump` or `actor_on_land` — servo whine, gear rattle, jump grunts —
and play it flat on `db.actor`. Those callbacks mean "the local player", so
nobody hears the same effect on another player. xrRazom raises a counterpart
for every other player's avatar on your machine:

| Callback | Arguments |
| --- | --- |
| `avatar_on_footstep` | `avatar, material, power, mstate` |
| `avatar_on_jump` | `avatar` |
| `avatar_on_land` | `avatar, speed` |
| `avatar_on_attach_vehicle` | `avatar, car, seat` |
| `avatar_on_detach_vehicle` | `avatar, car, seat` |
| `avatar_on_weapon_fired` | `avatar, weapon, ammo_elapsed` |

The arguments are the `actor_on_*` ones with the avatar prepended, so porting
a handler is mostly replacing `db.actor` with `avatar` and playing the sound
positionally instead of 2D:

```lua
local function on_footstep(avatar, material, power, mstate)
    if not IsMoveState("mcSprint", mstate) then return end
    local snd = sound_object("my_mod\\rattle")
    snd:play_at_pos(avatar, avatar:position(), 0, sound_object.s3d)
end

function on_game_start()
    RegisterScriptCallback("avatar_on_footstep", on_footstep)
end
```

- **They never fire for the local player**, and never without a session, so
  register unconditionally.
- **Nothing crosses the network.** Every machine raises them for the avatars
  it sees, from state it already has — so play your sound locally and don't
  send anything.
- **NPCs do not hear this sound.** A `sound_object(path)` has no sound type, so
  the engine raises no hearing event for it. Pass a type, and an owner to
  `play_at_pos`, when an NPC must hear it.
- **The engine has already played the footstep itself.** `avatar_on_footstep`
  is for *your* extra layer; there is no `flags.ret_value` to suppress it, and
  no `hud_view`. But if your mod silences the engine's step by overwriting its
  samples (`sounds\material\actor\step\*`) and plays its own for the local
  player, that silence applies to every avatar too — port the step itself.
  GAMMA ships exactly this (see `xrr_patch_oleh_movement.script`).
- **`mstate` is the avatar's movement-state bitmask.** `IsMoveState` reads the local
  player unless you pass it: `IsMoveState("mcCrouch", mstate)`.
- **`speed` on land is the last airborne body speed**, not the engine's
  contact speed — good for "hard landing or not", not for exact physics.
- **The avatar carries its real inventory**, and its worn slots follow the
  player's equips: `avatar:item_in_slot(7)` is the outfit they wear now,
  `item_in_slot(12)` the helmet, `avatar:active_item()` the weapon. Belt and
  backpack slots do not follow yet.
- **3D playback needs mono clips.** Check the mod's `.ogg` files before
  porting: a stereo clip that works as the player's own 2D sound does not
  place correctly on an avatar.
- **Use this listener's own settings** for volume and on/off, never the other
  player's: it is your ears.

The worked example is `xrr_patch_oleh_movement.script` (footsteps, jumps and
exo servos for Oleh's Extended MovementSFX). It also shows reusing a mod's own
`db.actor`-based helper for an avatar: `XrrPlayerIdentityCall(avatar, fn)`
runs `fn` with `db.actor` pointed at the avatar. If your mod needs another
body event on the avatar, say so rather than inferring it from the network.

### 4.8 When a peer shoots an NPC: hit callbacks and `DeclareHitScale`

A peer's bullet hits a *mirror* on the peer, but the real NPC lives on the
host. So one shot runs the hit callbacks on two machines:

- **On the peer**, the before-hit callbacks (`npc_on_before_hit`,
  `monster_on_before_hit`) run at the moment of the shot, against a copy of
  the hit. Anything they change on that copy is **thrown away** — the peer
  does not get to decide damage.
- **On the host**, the hit is applied for real, and the before-hit chain runs
  again under the *shooter's* identity (`db.actor` is the peer's avatar —
  §4.2). This is where the damage is decided.
- **The after-hit callbacks** (`npc_on_hit_callback`,
  `monster_on_hit_callback`) run on the host when it applies the hit, and on
  the peer when the host's result comes back, with the health the host
  applied — only for a hit the host actually applied, and never for a
  monster's killing hit.

Two consequences for mod authors. A hit handler with side effects (XP, a
sound, a counter) runs on *both* machines, so gate it to one. And a
handler whose damage change depends on state only the shooter has — their
belt, their skill level, their dice roll — computes the right answer on the
peer, where it is discarded, and the wrong one on the host.

For that last case, carry the result instead of the inputs. On the peer,
measure what your handler did to the hit and **declare** it; on the host,
**apply** the declared factor at the same point instead of running your
handler. From `xrr_patch_skills.script` (Haru's Skills' melee multiplier):

```lua
local function wrapped(npc, shit, bone_id, flags)
    local drafts = shit and shit.draftsman
    if drafts and XrrPlayers():IsPlayerDummy(drafts:id()) then
        -- host, a peer's hit: apply what the peer decided
        shit.power = shit.power * XrrPlayers():RelayedHitScale("haru_skills")
        return
    end
    if not XrrPeering then
        return orig(npc, shit, bone_id, flags)   -- host's own hits, and solo
    end
    -- peer: run the mod on the copy, report the factor it applied
    local before = shit.power
    orig(npc, shit, bone_id, flags)
    if before > 0 and shit.power ~= before then
        XrrPlayers():DeclareHitScale("haru_skills", shit.power / before)
    end
end
```

Here `orig` is `haru_skills.creature_on_before_hit`, which the mod registers
as a callback — so the patch also swaps `wrapped` in for it on both
`npc_on_before_hit` and `monster_on_before_hit` (the §4.2 gotcha).

- Pick one key per mod and use it on both sides. Declaring twice in one hit
  multiplies the factors. A hit carries at most four keys; a fifth is dropped
  with a log line.
- `DeclareHitScale` does nothing outside a peer's own hit on a mirror;
  `RelayedHitScale` returns `1` outside a relayed peer hit, and for a key the
  peer did not declare — so the wrapper is harmless everywhere else.
- Effects that are not a damage factor travel differently: a world
  consequence (an explosion, spawned loot) is a use-intent verb (§6); feedback
  on the shooter (a heal, a sound) already runs on the shooter's machine.
  `xrr_patch_pba.script` (Perk-Based Artefacts) does all three.

### 4.9 Cutscenes and restrictor effects: `register_effect`

Space restrictors (the invisible zones quests use to trigger scenes) are
**host-driven** in a session: the host evaluates their logic against every
player, and a peer just follows the section the host switched to. The peer
never runs those condlists itself.

That raises a problem for effects that act on "the actor" — `disable_ui`,
`teleport_actor`, `run_tutorial`, a mod's own cutscene starter. On the host
they would hit the host's player, whoever actually walked in. xrRazom relays
the vanilla ones to the players the restrictor fired for. **If your mod adds
its own `xr_effects` that act on `db.actor`** and are used from restrictor
logic, register them so they ride the same relay:

```lua
-- at FILE SCOPE in your patch, not in on_game_start
local R = xrr_patch_restrictor_logic
if R then   -- nil when your mod runs without xrRazom
    R.register_effect("my_mod_start_scene", R.GATED)
    R.register_effect("my_mod_end_scene",   R.ALWAYS)
    R.register_effect("my_mod_teleport",    R.MOVES)
end
```

| Mode | Use it for |
| --- | --- |
| `R.GATED` | acts on the player's own UI or body: goes to the players the restrictor fired for |
| `R.ALWAYS` | the same, but must also run on the host every time — typically the effect that *undoes* a GATED one (re-enable the UI, stop a post-process) |
| `R.MOVES` | teleports the player and does world work besides. The host runs it once; the players it is for are moved to where it landed, and nothing else of it runs on their machines. Players near the scene are gathered along. |

A registration after xrRazom's own setup has run is refused with a log line,
which is why it must be at file scope. A name with no matching `xr_effects`
function is carried and ignored. Worked example:
`xrr_patch_new_storylines.script` (New Storylines' Hidden Threat cutscenes).

---

## 5. Saving mod data

### 5.1 Why peers lose your mod's data

Two facts about co-op decide where per-player data can live:

1. **A peer never saves or loads a savegame.** Joining is always a fresh
   session, so anything your mod keeps in `m_data`
   (`save_state`/`load_state`) starts empty on every join. Skill XP, wheel
   layouts, favourite marks — gone.
2. **The actor's pstor — the store behind `save_var(db.actor, …)` — is split
   by owner.** A small host-owned set of keys —
   task state, quest targets and similar — is delivered host→peer so quests
   resolve on every machine. Every other key is per-player: on a peer,
   `save_var(db.actor, ...)` writes the peer's *own* value, and xrRazom
   collects those values every 5 seconds into the host's record for that
   player and restores them at the next rejoin. The record is written to a
   sidecar file next to the host's save (`<save>.xrr_peers`) whenever the host
   saves, so it follows the host's save/load — and what changed since the
   host's last save is lost if the host quits without saving. **Plain pstor
   persistence therefore already works for peers, with no changes to your
   mod** — within the limits: a value up to 4 KB serialized, 256 keys and
   64 KB in total per player, key names up to 64 bytes, and tables nested at
   most 3 levels deep (deeper ones are dropped). A value over 4 KB stops
   updating — the host keeps its last value that fit — and the peer's log
   names it (`![xrRazom][PeerPstor] key '<key>' over value cap at capture`).
   Past 256 keys or with a longer name, a key is not kept at all and can read as deleted on the host.
   Past 64 KB in total the host drops the key, and only the host's log says so.

   The host-owned set is decided by **key name**: task ids, anything ending
   in `_target_id`, and a few storyline and faction-relation families. Don't
   give a per-player key one of those shapes — `mymod_target_id` would
   silently read the host's value on every peer.

So the gap you may need to close is `m_data` (fact 1), plus any state the
mod keeps only in module-local variables. xrRazom gives you two per-player
tools; which one you need depends on where the mod keeps its data.

### 5.2 Mod data in `m_data`: add it to the manifest

If your mod persists through the standard `save_state`/`load_state` callbacks
(reading and writing `m_data.some_key`), the cheapest fix is to declare that
key **per-player**. xrRazom then automatically:

- collects the key from the peer's live `m_data`,
- ships it to the host, which stores it per player in the sidecar file next
  to the host's save,
- puts it back into the peer's `m_data` at the next join and fires your mod's
  `load_state` against it, so the mod just works. (On a first join there is
  nothing stored, so no `load_state` fires — the same as a vanilla new game.)

The restore runs once, as the peer's world is created: after every mod's
`on_game_start` and before the peer's actor and gear come online. A mod that
reads `m_data` from `actor_item_to_slot` (raised as the gear comes online)
sees the restored value, not its default.

The list of covered keys is the `manifest` table in
`xrr_peer_mdata.script`. There are three ways to get your key onto it —
pick whichever fits how your mod ships:

**A. From your own script (recommended for mod authors).** Declare the key at
runtime; this survives xrRazom updates because you never touch xrRazom's files:

```lua
-- in your script's on_game_start()
if xrr_peer_mdata then   -- nil when your mod runs without xrRazom
    xrr_peer_mdata.register("my_mod_progress")
end
```

`register` is safe to call twice for one key. The manifest is read when the
channel arms, on the first world-ready tick after a join, so a `register` after
that waits for the next level change; a key name over 64 bytes is skipped. If
the key's table **mixes**
per-player state with host-owned or transient state, pass the list of
sub-keys that should travel as the second argument —
`xrr_peer_mdata.register("my_mod_state", { "xp", "unlocks" })` — and the
restore merges those into the live table instead of replacing it, so the half
the peer rebuilds locally survives.

**B. Edit the manifest directly.** Open `xrr_peer_mdata.script` and add one
line to the `manifest` table, next to the existing entries. Simplest for a
quick local test — but an xrRazom update overwrites the file, so don't ship
your mod this way.

**C. Get it into xrRazom itself.** If your mod is widely used, open an
issue with the key and a note on what it stores; once it is in the default
manifest, it works for everyone without a patch.

Rules for a manifest key, whichever route you take:

- **It must be a top-level `m_data` key** (`m_data.my_mod_progress`, not
  something nested deeper).
- **It must be genuinely per-player.** World state (spawned entities, squad
  bookkeeping, treasure caches) must NOT go in — the host already owns the
  world, and restoring a stale copy onto a peer corrupts things. When a key
  mixes both, split it first. A world *registry* peers need to read goes in
  the world manifest instead (section 5.6).
- **It must not be keyed by item id.** A table of `[item_id] = state` belongs
  to the items, not to the player holding them today. This blob is assigned
  whole at world creation, over the entries the peer's own gear has just
  restored, and the 5-second sweep then keeps a second copy of every id on the
  host — one value with two writers. Declare it in `xrr_item_mdata` instead
  (section 5.7).
- **Plain data only**: tables, numbers, strings, booleans, up to 7 levels of
  tables inside the key's value (8 counting `m_data` itself; deeper tables
  arrive as `nil`). `CTime` values are handled for you. Functions and other engine
  objects (a game object, a vector) are dropped.
- **Up to 32 KB per key** serialized, 64 KB and 256 keys across all of them.
  A key over that is logged once and skipped until it shrinks.
- Object ids are safe to store — host and peers share one id space, so an id
  means the same entity on every machine.

**If your mod writes the key only inside `save_state`**, the peer's copy goes
stale. The channel reads the peer's live `m_data` every 5 seconds, but a peer
fires `save_state` only once when the channel arms after a join, at level
change and at session end (the full fire costs
tens of milliseconds, so it never runs on a timer). A key your mod keeps as a
live table in `m_data` is always current. A key it rebuilds as a fresh copy on
each save (`m_data.my_list = copy_of(my_list)`) holds whatever the last fire
wrote, and a host save in between stores that old value. The usual fix lives
in your patch: on a peer, call your mod's own save handler every few seconds.
`xrr_patch_wearable_devices.script` (`refresh_peer_mdata`) does this for every
Wearable Devices handler; it only works because those handlers are cheap.

To check your key is actually being picked up, flip the built-in debug flag
in the console and watch the log — every send then names the keys it carried:

```text
run_string xrr_peer_mdata.dump_sends = true
```

The shipped manifest already covers Skill System, psy health, head injuries,
weapon inspection, visited campfires, radio frequency, SortingPlus marks,
Perk-Based Artefacts cooldowns and a handful more — read
the comments in `xrr_peer_mdata.script` for the worked examples, and
`xrr_patch_experience_framework.script` for a mixed key declared with a
sub-key list from a patch.

### 5.3 Peer Vars: the explicit per-player store

**Peer Vars** are a small per-player key→value store that xrRazom persists on
the host and hands back to the peer on every rejoin. With `m_data` covered by
the manifest and the pstor persisting on its own, reach for Peer Vars when:

- the state lives only in **module-local variables** that the mod never
  writes to `m_data` or the pstor — nothing else can persist those;
- **host-side logic** needs to read or stamp state onto a specific player,
  even one who is currently offline;
- you want explicit control over exactly what is stored and when.

The API (peer's own vars, on the peer machine):

```lua
XrrPlayers():SetPeerVar("mymod_cooldown", tostring(value)) -- "" deletes
local v = XrrPlayers():GetPeerVar("mymod_cooldown")        -- "" when unset
```

Values are strings — serialize numbers/tables yourself (concatenate, or a
small JSON-ish encoder). Limits: key ≤ 64 chars, value ≤ 4096 bytes,
32 vars per player. An oversized key or value is refused on the writing
machine with a log line, and so is a peer's 33rd var: `GetPeerVar` reads
`""` for it at once. On the host itself, `SetPeerVar` is session-only scratch; the host's
own state belongs in its pstor, which rides the savegame.

A typical shape — carrying a module-local value across rejoins:

```lua
-- save, whenever the value changes:
if XrrIsConnected() then
    XrrPlayers():SetPeerVar("mymod_charge", tostring(charge))
end

-- restore, once, after joining:
if XrrIsConnected() then
    charge = tonumber(XrrPlayers():GetPeerVar("mymod_charge")) or charge
end
```

The shipped exemplar is the Bar-arena gear deposit in
`xrr_patch_common.script` (search `arena_deposit`): who put which items into
the arena gear box must survive a save/load mid-match, per player.

**From the host:** the host can read or write any player's stored vars by
nickname — useful when host-side logic must stamp state onto a specific
player, even one currently offline:

```lua
XrrPlayers():SetPeerVarOf(nickname, "mymod_flag", "1")   -- host only
local v = XrrPlayers():GetPeerVarOf(nickname, "mymod_flag")
```

Both halves share one store per key, so if the peer writes a key itself, pick
distinct key names for host-written state.

### 5.4 No pstor key is machine-local

The actor pstor has no machine-local namespace, whatever the key is called. A
host key outside the host-owned shapes (5.1) never reaches a peer and rides the
host's savegame. A peer's key is that player's own and is kept and restored by
the host like the rest, including one named `xrr_local_…`: that prefix is
stripped only from an NPC's pstor in the dialog hand-over, never from the
actor's. State a peer must not keep across a rejoin (scratch bookkeeping, debug
flags) belongs in a module-local variable, not the pstor.

### 5.5 Choosing, at a glance

| Your mod's data lives in… | Fix |
| --- | --- |
| `m_data` top-level key, plain data | `xrr_peer_mdata.register(key)` (5.2) |
| `m_data` table keyed by item id | `se_save_var`/`se_load_var` on the item — or, if the mod already ships the table, declare the key in `xrr_item_mdata` (5.7) |
| actor pstor (`save_var(db.actor, …)`) | **nothing** — a peer's own values persist automatically |
| module-local variables only | Peer Var bridge (`Set/GetPeerVar`) |
| big tables (>4 KB serialized) | the manifest, if it fits the shape (up to 32 KB per key); Peer Vars need splitting across keys |
| world state of any kind | **nothing** to save — the host owns it. If peer-side code *reads* a world registry, copy it to peers (5.6) |

Not sure which bucket your mod's data falls into? Open an issue — xrRazom
keeps a survey of mods and their persistence needs, and yours may already be
analyzed.

### 5.6 World registries in `m_data`: the world manifest

The per-player manifest (5.2) deliberately refuses world state. But some mods
keep a **world registry** in `m_data` — a table describing shared objects,
like the player-stash registry `player_created_stashes` that Craft From
Stashes (and a dozen other GAMMA readers) consults. On a peer that registry is
empty — no save, no `load_state` — so peer-side code reading it silently sees
nothing.

The fix is the **world manifest** in `xrr_world_mdata.script`: the world-side
twin of the per-player one. The host re-encodes one
declared key every 5 seconds, in rotation, and broadcasts it when the bytes
changed; the peer assigns it in wholesale.

With several keys on the list, a change can take a while to come round. So
when host code changes your registry, push it right away:

```lua
XrrWorld():TouchWorldMData("my_world_registry")   -- host; after the write
```

A touch that changed nothing sends nothing, and the call does nothing off the
host or with no peers. The key must be on the manifest.
`xrr_patch_hideout_furniture.script` touches its workshop registry after
every link change.

Two things follow from the host being the only writer that counts:

- **On a peer the key is read-only.** A peer-local write isn't an error, but
  it lasts only until the host's value next changes (or the peer rejoins):
  the host sends on change, not on a timer. If a peer needs to *change*
  the registry, that is a use-intent verb (section 6), not a write.
- **The peer's copy is replaced wholesale.** No per-entry merging — read the
  table at the point of use, don't cache it.

If your mod *does* cache it — copies its key into module variables in
`load_state` and reads only those — the mirror never reaches them, and the
mod's next `save_state` writes the stale copy back over it. Register an apply
hook that refreshes the module copy instead:

```lua
xrr_world_mdata.on_apply("my_world_registry", function(v) my_mod.registry = v or {} end)
```

`xrr_patch_anomalous_stash.script` does this for The Anomalous Stash's two
keys, and pushes the mod's own `save_state` into `m_data` before each touch
on the host, since that mod writes `m_data` only on save.

Adding your mod's key is one manifest line, by the same three routes as 5.2.
From your own script:

```lua
if xrr_world_mdata then   -- nil when your mod runs without xrRazom
    table.insert(xrr_world_mdata.manifest, "my_world_registry")
end
```

Do this at file scope or in `on_game_start` — xrRazom reads the manifest once
per session, the first time the host has a peer to send to (the first rotation
tick, touch or join push, whichever comes first), so a load-time insert is
always early enough. An insert after that is ignored until the next session —
silently, unless you touch the key, which logs that it is not on the manifest.
Data rules are the same as 5.2: plain data up to 8 levels of nesting,
`CTime` handled, other engine objects dropped; a value over 64 KB is dropped
with a log line.

Choose by reader, not by writer: a registry only host-side code ever reads
needs no mirroring at all.

### 5.7 Per-item state: it rides with the item

State that belongs to an *item* — a magazine's rounds, an exosuit's charge, a
weapon's reticle — is neither per-player nor world state. It has to follow the
item across a save load and every hand-over, drop and looting — and a Lua
table on one machine never reaches another by itself.

**Write it to `se_object` and it rides for free.** That is what
`se_save_var(item_id, nil, "my_key", value)` / `se_load_var(item_id, nil,
"my_key")` do, and xrRazom's per-item carrier ships the whole sub-table on every
channel that moves an item — join, trade, containers, corpses, drops. No
declaration, no manifest, nothing to register:

```lua
se_save_var(mag:id(), nil, "my_rounds", { 12, "ammo_9x18_fmj" })
local rounds = se_load_var(mag:id(), nil, "my_rounds")
```

**If your mod already keeps a top-level id-keyed table, declare it.** Plenty of
mods hold `m_data.my_key[item_id]` — a module-local table aliased into `m_data`
by `save_state` and pruned in `server_entity_on_unregister`. Rewriting that into
`se_object` would break the mod's own save format, so declare the key instead
and xrRazom carries each entry inside the item's blob:

```lua
-- in your on_game_start(), behind a check for the owning mod
if my_module then xrr_item_mdata.declare("my_key") end
```

Gate it: a declared key adds bytes to every item sent over the network, so declaring
one for a mod this install lacks is waste. `on_game_start` rather than file scope, because the
module global you are checking is not loaded yet at file scope.

Pass an `apply` hook when the value must go through your own setter — because it
has side effects, or because another table aliases the same entry:

```lua
xrr_item_mdata.declare("my_key", {
    apply = function(item_id, value) my_binder.set_data(item_id, value) end,
})
```

The hook runs after the entry is stored, and `value` is `nil` on a delete —
which is exactly what your own code passes when it clears an entry.

A `get = function(item_id, stored) … end` hook replaces the table read on the
sending side (the capture and the change poll); `stored` is what the table
holds for that id. Use it when the outgoing value is derived from your mod's
state rather than kept in `m_data` under this key.

Check what your setter does with `nil` before you name it here. Some mint a default
instead of deleting (Powered Exos' `set_data(id, nil)` stores `{ power = 0 }`), which
turns every delete into a reset. Pass no hook in that case; the entry is written for you
either way.

**Rebuild from the state once it is all there: `xrr_on_item_data_applied`.** An
`apply` hook fires per key, and `se_object` keys have no hook at all. When your
mod builds something from an item's whole state (attachments on a gun, a
model variant), register this callback instead. It fires once per item, on any
machine, after another machine's data for it is stored: `se_object` first, then
every declared key:

```lua
local function on_item_data_applied(id)
    local obj = level.object_by_id(id)
    if not obj then return end   -- not online yet; build at net spawn as usual
    my_mod.rebuild(obj)
end

function on_game_start()
    RegisterScriptCallback("xrr_on_item_data_applied", on_item_data_applied)
end
```

- It runs as part of the apply, even when it was held back: an `se_save_var`
  your handler makes is not sent anywhere. What a machine derives from received
  state stays on that machine.
- Treat a build at net spawn as provisional. A world item of a joining peer
  spawns with its `se_object` keys but without its declared keys; this
  callback is the first point where both are there. Data that arrives before
  the machine's first `actor_on_update` is announced once, after it,
  when the declared keys have reached the tables your mod published at
  `save_state`. If a `save_state` handler keeps throwing, that point never
  comes; after 30 s the held items are announced anyway, and your tables may
  then lack the declared keys †.
- It says the data arrived, not that it changed: a holder's resend of an
  unchanged item fires it again.
- On an item already online, the engine state (ammo, addons, condition) carried
  in the same update is on the live object before the callback runs †. On an
  item that arrives with the update, the callback runs before its object exists:
  look the object up and return when there is none, then build at its spawn.
  Lua callbacks the engine fires while those live fields are applied (a zoom
  type switch, an addon change) run before the item's Lua data and this notice
  are stored, so they still see the old data: rebuild here, not there.

Rules:

- **The table must be keyed by item id and nothing else.** A key that mixes item
  ids with section names or global flags is not per-item; split it.
- **The value must describe the item, not its holder.** A table that means "in
  *my* vest" or "on *my* hotbar" (Mags Redux's `carried_mags`) is per-player state
  keyed by item id: declared as itself, the riders write each player's entries
  into the other's table. Declare your own key instead, with a `get` hook that
  derives the outgoing value for the local actor's items, an `apply` that acts
  only on the holding machine, and your own pruning in
  `server_entity_on_unregister` (nobody else clears a table you own) —
  `xrr_patch_mags_redux.script` (`xrr_vested`) is the example †.
- **Plain data, up to 8 levels**, same as the other two manifests.
- **Never also list the key in the per-player manifest** (5.2). That blob is
  assigned whole at world creation, over the entries the peer's own gear has just
  restored, and its sweep keeps a second copy of every id on the host — one value
  with two writers.
- **Ownership is per entry, not per key.** The machine holding the item is the
  one whose value counts: a peer for its own inventory, the host for the world,
  boxes and corpses. You do not gate anything yourself — but do not *create* a
  default for an item the machine does not hold: it would overwrite the real
  value.
- Change detection is a once-a-second content check over the local actor's
  inventory, so direct table writes are picked up with no setter to wrap. The one
  gap is an entry changed for an item outside the changing machine's own
  inventory: the host editing an item in a box a peer already has open leaves the
  peer's copy stale until the box is reopened.

---

## 6. Changing the world from a peer: `xrr_use_intent`

When a peer interacts with something in the world — toggles a placed lamp,
opens a workbench's stash, picks up placed furniture — the change must happen
**on the host**, because the host owns the world. `xrr_use_intent.script` is
the small framework for exactly this. It gives you named "verbs": the peer
sends *"I want to do X to object N"*, the host runs a handler you registered,
and the result flows back through the normal sync.

### 6.1 The core idea: actor half vs. world half

Split the mod's action in two:

- The **actor half** — everything touching the acting player's own inventory
  and screen (consume fuel, degrade a tool, play a sound, show a message).
  The *requester* runs this locally, immediately.
- The **world half** — everything touching the shared world (flip the lamp's
  state, create the fixture, release the entity). Only the *host* runs this,
  inside the verb handler.

The peer never fakes the world half locally. The answer arrives as replicated
state, usually within half a second — and because it is real replicated
state, every other player sees it too.

### 6.2 Registering a verb (host side)

```lua
-- handler(obj_id, state, args, sender_netid)
--   obj_id : the object the request is about
--   state  : a number, 0/1 for booleans — compare `state ~= 0`, never
--            truthiness (0 is truthy in Lua!)
--   args   : optional free-form string you packed on the send side
--   sender_netid : who asked (string — see golden rule 4)
xrr_use_intent.register("mymod:lamp_toggle", function(obj_id, state, args, sender_netid)
    -- host-side world half here
end)
```

Register in your patch's `on_game_start` on **every** machine (the
framework only dispatches on the host, so this is safe). Namespace your verbs
`"mymod:verb"` — a verb the host doesn't know (mod missing there) is dropped
with a loud log line, which is exactly what you want.

Always validate `args` in the handler — it crossed the network. See
`on_flash_time_intent` in `xrr_patch_drx_da.script` for the pattern: parse,
range-check, log-and-drop on garbage.

### 6.3 Fire-and-forget requests

For actions where the peer doesn't need to wait for anything:

```lua
if XrrPeering then
    xrr_use_intent.request{
        verb = "mymod:lamp_toggle",
        obj_id = lamp_id,
        state = turn_on,          -- booleans become 0/1 on the wire
        args = "",                -- optional string payload
    }
else
    do_it_directly(lamp_id, turn_on)   -- host / solo path
end
```

Shipped examples: the lamp toggle and refuel verbs in
`xrr_patch_hideout_furniture.script` (the peer consumes matches/fuel locally
— actor half — and sends the verb; the lamp answers when the host's state
flush arrives), and `drx_da:flash_time` in `xrr_patch_drx_da.script` (the
peer rolls the random time jump, sends it as `args`, and the new time comes
back as the ordinary time sync).

### 6.4 Requests that wait for an answer

Sometimes the peer needs something that may not exist yet — the classic case
is a workbench's linked stash box, which the mod creates lazily on first use
(and a peer is not allowed to create it). For this, `request` supports
**resolve-or-request**: you provide a `resolve` function that checks whether
the answer is already visible in replicated state. If yes, done — no network
traffic at all (which also makes the same code correct on the host and solo).
If no, the request goes out and `resolve` is polled until the host's changes
arrive. (On the host and solo there is nobody to ask, so a miss there just
times out. Solo is the trap: `host_bridge` below writes only while hosting, so
a bridge-key `resolve` never answers solo. Do what the shipped patches do —
call `request` only on a peer (`if XrrPeering`), and run the mod's own function
otherwise.)

```lua
xrr_use_intent.request{
    verb    = "mymod:get_box",
    obj_id  = fixture_id,
    state   = true,
    resolve = my_resolve,          -- function(obj_id) -> value | nil.
                                   -- A PURE READ — it must never create.
    on_ready = function(box_id)    -- runs at most once, when resolved
        -- the requester's actor half, e.g. open the box UI
    end,
    -- timeout_ms = 12000, poll_s = 0.5   (defaults)
}
```

While a waiting request (one with `resolve`) with the same verb, object and
`state` is in flight, a repeat call sends nothing — a double-click can't ask
the host twice. If its `args` match too, its `on_ready` joins the waiting one,
so both run on the answer (the same function only once); other `args` are
dropped. A different `state` is sent on its own. Fire-and-forget requests
(6.3) are not deduplicated. On timeout it gives up with a log line.

For the *host → peer* direction of this dance, the framework has a simple
carrier: **bridge keys**. The host publishes a value onto the object's
replicated per-object store, the peer's `resolve` reads it:

```lua
-- host, inside the verb handler (or wherever the mod creates the thing):
xrr_use_intent.host_bridge(fixture_id, "mymod_box_id", box_id)

-- peer resolve:
local function my_resolve(fixture_id)
    local box_id = se_load_var(fixture_id, nil, "mymod_box_id")
    ...validate...
    return box_id   -- or nil if not there yet
end
```

Because "fixture → linked inventory box" is such a common shape, there is a
ready-made resolver factory and box-opening helper:

```lua
local resolve = xrr_use_intent.linked_box_resolver("mymod_box_id")

xrr_use_intent.request{
    verb = "mymod:get_box", obj_id = id, state = true,
    resolve = resolve,
    on_ready = xrr_use_intent.open_box_when_online,  -- opens it when the
}                                                    -- peer's copy is ready
```

`open_box_when_online(box_id, timeout_ms)` waits for the box to come online
on the peer (default 10 s, then it logs and gives up). The resolver validates
that the id really is an inventory box before answering. It takes an optional second argument, `mirror_fn(owner_id, box_id)`,
which runs each time the resolver finds the box — use it to copy the link
into the mod's own table when the mod looks it up there
(`xrr_patch_hf_expansion.script` does this for `m_data.stove_stashes`). Omit
it if the mod deletes things based on that table.

When the mod already keeps the fixture → box map as a **world registry in
`m_data`**, skip the bridge key altogether: put the registry on the world
manifest (§5.6) and resolve out of the mirrored table with
`xrr_use_intent.mdata_box_resolver("my_registry_key")`. That is how
`hf:workshop_stash` works today — with a `TouchWorldMData` after each host
write, so the peer is not left waiting for the rotation.

If a peer can pick the fixture up while its box holds items, register the box
so the Hideout Furniture pickup refuses until it is empty:

```lua
xrr_use_intent.register_linked_box{
    peer    = resolve,                  -- the request's resolver
    host    = function(id) return my_map[id] end,
    release = function(id, box_id)      -- omit if the mod's own
        my_map[id] = nil                -- cleanup frees the box
        alife_release_id(box_id)
    end,
}
```

Complete shipped examples of the whole flow: `hf:stove_stash` in
`xrr_patch_hf_expansion.script` and `hf:harvester_stash` in
`xrr_patch_hf_gadgets.script` (bridge key), `hf:workshop_stash` in
`xrr_patch_hideout_furniture.script` (world-manifest registry).

### 6.5 Use-intent rules

- The handler runs with host authority — **validate everything**, refuse
  loudly (log + return) rather than half-applying.
- The host's world half should call the *mod's own function* where possible,
  instead of copying its body — copied bodies silently drift when the mod
  updates. (`host_place` in `xrr_patch_hideout_furniture.script` is the
  worked example of this reasoning.)
- Don't fire the mod's "I placed something locally" style callbacks on the
  host for a peer's action if their meaning is "the local player did this" —
  e.g. a callback that opens a UI prompt.
- Item gifts back to the requester (a pickup returning the item) go through
  `XrrPlayers():SendGiftSection(sender_netid, section, condition)` — see
  `host_pickup` in `xrr_patch_hideout_furniture.script`.
- When the world half has to run a mod function that reads `db.actor` (the
  requester's position, their inventory), get the requester's avatar with
  `xrr_use_intent.requester_avatar(sender_netid)` — `nil` if they have no
  live avatar — and run the function under
  `XrrPlayerIdentityCall(avatar, fn, ...)` (§4.2). `xrr_patch_wpo.script` is
  the shipped example.

---

## 7. Telling another player's machine to do something: `xrr_script_event`

`xrr_use_intent` (§6) is for changing the shared world. Sometimes you need the
opposite: make **one specific machine** do something purely local — show a
message, play a sound, pop a prompt, drive a HUD cue, run the receiver's own
actor half of something. `xrr_script_event.script` is a named event for
exactly that, sendable to one player, the host, or every other player.

Register a handler on every machine, and send from wherever the mod decides
another player should react:

```lua
-- every machine, on_game_start
xrr_script_event.register("mymod:tip", function(args, sender)
    -- sender is "host" or a decimal netid string; never your own machine's id
    actor_menu.set_msg(1, XrrNet():UnpackI18nText(args), 4)
end)

-- host, once the mod decides that peer `netid` should see it
xrr_script_event.send("mymod:tip", netid, XrrNet():PackI18nText(text))

-- or nil/"" for target: every other player gets it
xrr_script_event.send("mymod:server_wide_tip", nil, text)
```

`send(name, target, args)` returns `true` when the event was handed to the
network — sent, not necessarily delivered — and `false`, silently, when no
session is up. Every other refusal logs itself, so don't add your own line:

| Sender | Refused (`false` + a log line) |
| --- | --- |
| any | an empty name, a name over 64 bytes, args over 4096 bytes (never truncated), a target that is not `""`, `"host"` or a netid |
| host | `"host"` (a machine never sends to itself); a netid that is not a connected peer whose world is live |
| peer | nothing more — any netid returns `true`; an unknown, still-joining or own netid is dropped by the host, and only the host's log says so |

A host with nobody connected still gets `true` for `""`: there is simply no
one to deliver to.

`register` keeps one handler per name; a second `register` replaces the first
and logs the overwrite, so two mods cannot share an event name. Namespace
event names `"mymod:event"`, the same convention as use-intent verbs. There
is no load step: `xrr_script_event` loads itself on every machine at game
start. Don't assign `OnScriptEvent` — that global is how the engine hands
events in. An error in your handler is caught and logged.

An event is **not state**:

- not persisted;
- not replayed to a player who joins later;
- not delivered to a player who is still joining;
- not delivered to a player whose level change discards the queue behind it;
- not delivered to its own sender — run your local half yourself, at the send
  site;
- not delivered when a peer sends it from `on_game_load` after a host save
  load †: the host drops everything that peer sends until its world is ready,
  and `on_game_load` runs before that. Send from `actor_on_first_update`
  instead.

Anything that must still be true after a rejoin belongs in peer vars, the
`m_data` manifest, per-item mdata, or pstor (§5) — not in an event.

It is also **not a request channel, and not a reply channel for verbs
either**. A peer asking the host to change the world is `xrr_use_intent`; the
answer to that request is replicated state, not an event sent back. Answering
a verb with an event would give that piece of state two sources of truth.

**Validate anything whose sender is not `"host"`** — it was written by a
peer's mod code, the same as a use-intent handler's `args`. The sender itself
can be trusted: the host fills it in from the connection the event arrived on
and ignores what the peer wrote, so a peer cannot pass an event off as the
host's. The host also re-checks the size caps before relaying. An unregistered
event name is not an error: the receiving machine may simply lack your mod
(the join check compares configs, not scripts), so it logs one drop line
and moves on.

**Timing:** reliable and ordered per connection, dispatched on the receiver's
main tick once its world is live. Peer → peer always goes through the host.
**Don't spam it** — there is no rate limit, and an event every frame backs up
the same reliable connection everything else rides on. RPC stats count events
under `SCRIPT_EVT`.

| | `xrr_use_intent` | `xrr_script_event` |
| --- | --- | --- |
| Direction | peer → host only | any player → any player (or all) |
| What it changes | the shared world, on the host | nothing shared — local effects on the receiver |
| How the answer arrives | replicated state, polled via `resolve` | there is no answer — it's fire-and-forget |
| When to use | "make the host do X to the world" | "make machine Y show/play/run something local" |

xrRazom's own users include the warfare capture tip (`xrr:warfare_capture_tip`,
host → the peer who triggered it, `announce_capture` in
`xrr_patch_warfare.script`), the peer save refusal (`xrr:save_refused`,
`OnPeerQuicksaveRequest` in `xrr_net_server.script`) and the NTA skyfall cover
(`xrr_patch_nta.script`), whose handler drops any event whose
sender is not `"host"`.

**Why it is shaped this way.** The host stamps the sender and re-serializes
every relayed event rather than forwarding the peer's packet, which would also
reach still-joining peers. A named registry was chosen over script callbacks:
an `axr_main` callback name the receiver lacks prints an error and a callstack,
and one shared callback would run every listener for every event. Making the
old `PEER_SCREEN_MSG` kinds registrable was rejected (one-byte kinds collide,
host → one peer only, display only), and so was running use-intent both ways
(it is host-gated, and its object id and state mean nothing for an event).
`PEER_SCREEN_MSG` survives only for the kinds C++ sends: a refused level change, save or load.
The host is a valid target because the host is a player too; the contract
above, not the wire, separates events from requests. There are no acks and no
chunking: an event over 4096 bytes is refused, not split.

---

## 8. Smaller tools you will reach for

**Credit a statistic / rank to the right player.** When host-side logic
detects an achievement-worthy act by a peer, route the counter to them:

```lua
-- args: netid, stat key, count, rank delta, reputation delta
XrrPda():SendStatIncrement(peer_netid, "helicopters_downed", 1, 0, 0)
XrrPda():SendStatIncrementAll("some_stat", 1, 0, 0)   -- everyone
```

(See the heli-kill attribution in `xrr_patch_common.script`.)

**Keep a per-player info portion local.** Info portions are normally synced
to the whole party. If your mod uses one as a purely personal flag (a UI
gate, a "seen this tip" marker), block it from replication:

```lua
XrrPda():BlockInfoPortion("mymod_seen_intro_tip")
```

An info whose name starts with `ui_` is already local, no call needed.
`XrrPda():IsLocalInfoPortion(name)` tells you whether a name stays on this
machine.

**MCM settings that affect the world.** If your mod has MCM options that
change world behaviour (spawn rates, difficulty, timers), all machines must
agree on them — declare the subtree host-authored and peers will
automatically read the host's values while in a session:

```lua
xrr_mcm_authority.declare("mymod", "host")            -- whole subtree
xrr_mcm_authority.declare("mymod/ui_scale", "local")  -- carve UI prefs back out
```

Keybinds and console-command options are skipped for you even inside a
declared subtree. Two things you must carve out yourself as `"local"`: a
keybind *modifier* stored as a radio option, and any "trigger" checkbox the
mod resets after acting — declared `"host"`, it would re-fire forever on
peers. Details in [the API reference](lua_api.md#xrrmcm--host-authored-mcm-settings).

**Text that crosses the wire.** Players may run different languages. Any
composed, player-facing string you send through a Lua-owned channel should be
packed/unpacked so each machine renders its own locale:

```lua
local wire = XrrNet():PackI18nText(text)      -- sender, right after composing
local text = XrrNet():UnpackI18nText(wire)    -- receiver; plain strings pass through
```

**News from host-side logic.** A news line (`news_manager`, `dynamic_news`,
a PDA message) raised on the host **stays on the host** unless it is shared.
Lines a peer's own machine raises for its own player are unaffected. When a
host-only system of your mod — a world event, a faction-war report — raises
news the whole party should see, share it:

```lua
-- one call: every news line fn raises goes to the peers too
xrr_with_news_broadcast(my_mod.announce_event, event_id)

-- or once, at load: every line raised while any function of this
-- script is on the stack is shared
xrr_share_news_from("my_mod_world_events")
```

Declare the host-only *system*, never a helper it calls that other code uses
too. `xrr_without_news_broadcast(fn, ...)` does the opposite: keeps a line
local inside a shared scope. Exact rules (time events, tail calls) are in the
[API reference](lua_api.md#global-free-functions).

**Faction goodwill that belongs to one player.** Faction goodwill toward the
players is shared by the party: a change one player earns is applied for everyone.
When your mod changes goodwill as a *personal* consequence — a penalty for
killing a friendly, say — run it inside an own-goodwill scope, on whichever
machine runs it:

```lua
XrrWorld():BeginOwnGoodwill()
local ok, err = pcall(orig, ...)
XrrWorld():EndOwnGoodwill()
if not ok then error(err, 0) end
```

Always pair the two, even when the call throws, as above.
`xrr_patch_killing_friends.script` is the shipped example.

**Your mod keeps its own lethal health.** In co-op, going down is not dying:
a teammate can revive you, and the engine's health comes back up. A mod that
tracks its own fatal state (a destroyed head, a psy meter that re-kills at
zero) and only resets it on vanilla death will kill the revived player again
on the next tick — forever, and across a save. Reset it on the revive
callback instead:

```lua
-- reason 0 = rescued by a teammate (section = the medkit they spent, "" if
--            the host's rules waive the medkit),
--        1 = self-recovery (section "")
local function on_revived(reason, section)
    if my_mod.psy_health() <= 0 then my_mod.set_psy_health(0.3) end
end

function on_game_start()
    if not my_mod then return end
    RegisterScriptCallback("xrr_on_actor_revived", on_revived)
end
```

It fires on the revived machine only, and only inside a session — solo, the
player simply dies and vanilla rules apply. The medkit's engine effect is
already applied when you get the callback; if your mod has a per-part heal for
that medkit, apply that too. Shipped examples: `xrr_patch_bhs.script` (Body
Health System: floors head/torso, applies the kit's part heal) and
`xrr_patch_arszi_psy.script` (lifts psy out of the lethal band).

**Starting kit for a new peer character.** Mods that hand out starting items
or seed per-character state usually do it from `new_game_equippment` — which
never runs for a peer's character. On the host, register
`xrr_on_peer_new_character` instead. It fires once per character, when a peer
who just created one first goes live, with their gear already on the avatar:

```lua
-- host only; avatar_id is the new character's avatar
local function on_peer_new_character(avatar_id)
    local avatar = level.object_by_id(avatar_id)
    if not avatar then return end
    local ok, err = pcall(XrrPlayerIdentityCall, avatar, my_mod.give_starter_kit)
    if not ok then printe("!my_mod: starter kit failed: %s", tostring(err)) end
end

function on_game_start()
    RegisterScriptCallback("xrr_on_peer_new_character", on_peer_new_character)
end
```

A starter-kit function gives to `db.actor`, so it runs *as the new player*
(§4.2) — called plainly, the kit would land on the host. `host_starter_mags`
in `xrr_patch_mags_redux.script` is the shipped example.

**An action that spends game time on a peer.** A peer cannot move the clock —
time is the host's, and a peer's own jump (`level.change_game_time`) is
blocked. For the two kinds of time-skip xrRazom knows, travel and waiting,
wrap the mod's call so the jump is forwarded to the host instead:

```lua
XrrWorld():ArmTimeForward(1)   -- 1 = travel, 2 = waiting; the host refuses others
local ok, r = pcall(my_mod.travel, ...)
XrrWorld():DisarmTimeForward() -- always, even when the call threw
if not ok then error(r, 0) end
```

The arm covers only the next blocked jump, and only jumps of 1 to 43200
minutes are forwarded; the host ignores an identical request from the same
peer within 4 s. The host applies the jump for everyone and then fires
`xrr_on_time_advanced` with `(minutes, reason)` on the host — only for jumps a
peer forwarded, never for the host's own. Register there if your mod owes the
party something after a peer's skip. `call_armed` in `xrr_patch_fasttravel.script` is the
shipped example.

**Apply an item's effects without the item.** `db.actor:eat(obj)` needs a real
item in the inventory, and `ApplyBooster` takes one hand-built booster. The
xrRazom executables add the whole of "eat this section" as one call — instant
`eat_*` values, the timed `apply_time_sec` heal, and every `boost_*` line:

```lua
local cond = db.actor:cast_Actor():conditions()
if cond.ApplyItemEffects then               -- absent on other executables
    local ok = cond:ApplyItemEffects("medkit_army")
end
```

It works solo as well as in a session and acts on the local player only. The
section must be a complete eatable one (`eat_health`, `eat_power`,
`eat_satiety`, `eat_radiation`, `wounds_heal_perc`, plus `boost_time` if it has
any booster line) — inherit from an existing item for a custom effect; anything
else logs and returns `false`. It also returns `false` while an earlier timed
heal is still running: the engine then drops the item's whole medicine part,
instant `eat_*` values included — only the `boost_*` lines still land. It
plays the section's `use_sound` and raises no `actor_on_item_use`, so effects
another mod implements in Lua for that item do not run.

**Give the local player an item** (respecting all the co-op plumbing):

```lua
local id = xrr_spawn_actor_item("bandage")   -- the new item's id, or -1
if id ~= -1 then ... end                      -- never `if id then`: -1 is true in Lua
```

**A peer opening a container your mod added?** A box the player `use`s, by
the use key or a script's `box:use(db.actor)`, already asks the host for fresh
contents. If your mod opens inventory boxes through its own UI path, without
`use`, ask first:
`XrrWorld():RequestContainerContents(box_id, 0)` (`0` = box, `1` = corpse; it
does nothing except on a peer).

**Screen effects the party should share.** The vanilla `xr_effects` camera
effects, post-process effects and `play_sound_on_actor` are relayed from the
host to the peers for you. If your mod starts one by its own route on the host and
every player should feel it, relay it yourself — these only send from a
hosting machine, so call them unconditionally:

```lua
xrr_patch_effects.relay_sound(sound_name)
xrr_patch_effects.relay_cam(anm_name, effector_id, loop)  -- loop: true/false
xrr_patch_effects.relay_stop_cam(effector_id)
```

`xrr_patch_nta.script` (New Tasks Addon) uses them.

**Your mod announces encyclopedia unlocks.** When another player unlocks an
article, xrRazom unlocks it for you too, silently. If your mod pops its own
message on every unlock, register the function that *only* announces it — by
its module table and field name. During a synced unlock it is replaced by a
no-op, so anything else it does is skipped too:

```lua
xrr_patch_encyclopedia.mute_during_apply(my_mod, "announce_unlock")
```

`xrr_patch_encyclopedia_messages_restored.script` is the shipped example.

**Your mod adds a recipe book.** Only notes are shared. Map the book to a note in
`[encyclopedia_interactivity__notes]` (`recipe_my_book = encyclopedia__notes_recipe_my_book`),
or reading it stays with the player who read it. Registering the note in a category
is optional. `mod_encyclopedia_interactivity_xrr_powered_exos.ltx` is the shipped example.

**Your handheld item in another player's hands.** Other players see what you
hold through your avatar: a drawn detector, PDA, glowstick or hand flashlight
is shown as its model on the avatar's hand. Vanilla's `attach_position_offset`
/ `attach_angle_offset` are tuned for NPC poses, so give the avatar its own
placement with a DLTX override in a `mod_system_*.ltx`:

```ini
![my_handheld_device]
xrr_hand_offset_pos = 0.124, -0.037, 0.020     ; meters
xrr_hand_offset_rot = 228.152, -2.979, -133.614 ; degrees
```

A section that inherits from one with the keys needs no row of its own. A
hand light (class `D_FLALIT`, `CFlashlight`) lights on the avatar with its own
`light_section` (beam, fill, glow, colour animator) while its owner has it on.
These are config values, so every machine must ship the same ones.

To find the numbers, use the built-in tuner. It works in every build and does
nothing until you run it:

1. On the machine that **sees** the other player, look at their avatar while
   it holds the item and run `dbg_adjust_attachable_item <item section>` in
   the console.
2. Tune with single key presses (no chords): **Numpad 7 / 8 / 9** pick the
   X / Y / Z axis, **Numpad 6** toggles move ↔ rotate, **Insert / Delete**
   nudge − / + on that axis, **PgUp / End** change the step size. The keys are
   not swallowed, so anything else bound to them fires as well.
3. The overlay prints the live values as config keys. Its position line (in
   meters) is your `xrr_hand_offset_pos`, and its `xrr_hand_offset_rot (deg)`
   line is your `xrr_hand_offset_rot`.
4. Run the command again to leave adjust mode, before the item goes away.

**Your mod adds its own map marker type.** Markers the host adds with
`level.map_add_object_spot` / `_ser` reach the peers only for spot types
xrRazom knows: stash markers (`treasure*` and the sleeping-place spot), the
smart-terrain `circle_*` markers and `primary_object`, `fast_travel`, the NPC
role markers. A spot type your mod defines stays on the host until you
register it, on every machine, in a family that says how the peer places it:

```lua
function on_game_start()
    XrrPda():RegisterMapSpot("my_stash_spot", "stash")
end
```

`"stash"` is for a box the host creates; the peer gets the marker even if its
copy of the box arrives later. `"object"` puts it on the same id on the peer,
so only for objects the peer already holds. `"npc"` waits for the NPC's mirror.
Removals and later `level.map_change_spot_hint` edits follow on their own.
Register only markers every player should see — a per-player waypoint stays
unregistered. `xrr_patch_anomalous_stash.script` registers `anombp`.

**Your mod changes which squads the PDA shows.** On a peer, squad markers are
drawn by the engine from a copy of the host's stalker-faction squads (monster
and zombied squads are not in it). Warfare squads follow Warfare's own map
rule; for the rest the engine applies vanilla's PDA rule. If your mod replaces
`sim_squad_scripted:show()`'s PDA rule, define the global the engine asks
instead. It then decides alone, with or without a PDA equipped, and is asked
once per faction every 500 ms for squads on the player's level; an error hides
that faction for the pass:

```lua
_G.xrr_squad_pda_shows = function(faction)
    return my_pda_mod.can_see(faction)
end
```

`xrr_patch_milspec_pda.script` is the shipped example.

**Your mod marks a position on the map.** Don't create an entity (a
`script_zone`, an inert anchor) to hang a map spot on: on a peer it cannot be
created, and on the host it travels as world-seed traffic. Use the engine's
map marks instead — a point on the map with no object behind it, shared with
the whole party and saved with the game:

```lua
local id = map_marks.add(level.name(), pos, 0, "Rendezvous", map_marks.palette()[1])
if id == 0 then return end              -- refused (full board, bad icon, bad level or position)
-- On a peer id is 4294967295: the host mints the id; the mark appears on every
-- machine when its answer comes back. Find it later with map_marks.list().
```

Marks are the player's own: the PDA map shows them, any player can edit or
remove them. To hang your own menu items on a mark, register
`on_map_mark_right_click`. See [`map_marks`](lua_api.md#map_marks--map-marks).

**Your mod has its own navigation** — a compass, a watch arrow, a minimap on a
device. Picking the target from the active task alone misses a followed mark:
following one leaves the task active. `map_marks.takes_arrow()` says when the
mark has taken the arrow, and [`sticky_pointers.list()`](lua_api.md#sticky_pointers--the-engines-extra-arrows)
gives its level, position and a game vertex to route through. A mod that lists
map spots by object id (`level.map_get_object_spots_by_id`) never sees marks;
add them from `map_marks.list()`. `xrr_patch_wearable_devices.script` does both
for Wearable Devices, giving each mark an id above the u16 range.

---

## 9. A worked catalog: the shipped patches

Every `xrr_patch_*.script` xrRazom installs into `gamedata\scripts\` is a real,
tested example of these techniques. Some good ones to read, by topic:

| If you want to… | Read |
| --- | --- |
| Make zone/proximity conditions team-aware | `xrr_patch_common.script` (`patch_actor_in_zone_team`) |
| Test whether *any* player is carrying a specific item | `xrr_patch_quests.script` (`fate_peer_holds`, via `player_holder_id`) |
| Credit peer kills in a tracker mod | `xrr_patch_kill_tracker.script` (short and complete) |
| Make stealth/detection mods see avatars | `xrr_patch_stealth.script` |
| Reach a literal `id() == 0` that no wrap can (config only) | `configs/xrr_rewrites/xrr_useful_idiots.ltx` |
| Same, for a hard-coded distance-to-`db.actor` test | `configs/xrr_rewrites/xrr_trader_autoinject.ltx` |
| Rewrites spanning two cooperating scripts; a rewrite gated on `XrrPeerCount` | `configs/xrr_rewrites/xrr_silent_kills.ltx`, `xrr_gamma_ai.ltx` |
| Carry a peer's damage multiplier to the host | `xrr_patch_skills.script` (short), `xrr_patch_pba.script` (full) |
| Relay a mod's own cutscene effects from restrictors | `xrr_patch_new_storylines.script` (`register_effect`) |
| Keep a goodwill change on the player who earned it | `xrr_patch_killing_friends.script` |
| Hand a new peer character its starting kit | `xrr_patch_mags_redux.script` (`host_starter_mags`) |
| Run a mod's own body as the requesting peer inside a verb | `xrr_patch_wpo.script` (`requester_avatar`) |
| Forward a peer's time skip to the host | `xrr_patch_fasttravel.script`, `xrr_patch_wait.script` |
| Gate a mod's world-sweeping lifecycle off on peers | `xrr_patch_drx_da.script` (`PEER_NOP`) |
| Do host bookkeeping when a *peer* picks an item up or drops it (minimal) | `xrr_patch_release_item_manager.script` |
| Same, baking a parked roll onto the item before the taker gets it | `xrr_patch_game_setup.script` |
| Play a mod's footsteps and body sounds on another player's avatar | `xrr_patch_oleh_movement.script` (`avatar_on_*`) |
| Reset a mod's own lethal health state after a co-op revive | `xrr_patch_bhs.script`, `xrr_patch_arszi_psy.script` |
| Carry a mod's per-item `m_data` table with the item | `xrr_patch_mags_redux.script` (`xrr_item_mdata.declare`) |
| Full use-intent suite: toggles, refuel, pickup, place, linked stashes | `xrr_patch_hideout_furniture.script` |
| Small linked-stash patch (minimal version of the above) | `xrr_patch_hf_expansion.script` |
| A mod's copy-class world registry, its own map marker type, place/pickup verbs | `xrr_patch_anomalous_stash.script` |
| Feed a PDA mod's own visibility rule to the peer's squad markers | `xrr_patch_milspec_pda.script` |
| Point a mod's own navigation at a followed map mark; put marks on its map | `xrr_patch_wearable_devices.script` (`install_marks`) |
| Keep a mod's save-only `m_data` keys current on a peer | `xrr_patch_wearable_devices.script` (`refresh_peer_mdata`) |
| Per-player persistence via Peer Vars | `xrr_patch_common.script` (`arena_deposit`) |
| Per-player persistence via the m_data manifest | `xrr_peer_mdata.script` (manifest comments) |
| Host-authored MCM declarations, incl. the trigger-checkbox trap | `xrr_mcm_authority.script` |

And the reference document:

- [`lua_api.md`](lua_api.md) — every Lua-callable method xrRazom exports,
  with notes.

One practical tip when wrapping a vanilla function: xrRazom itself patches a
lot of the vanilla script surface. If your wrapper behaves strangely, grep
the `xrr_patch_*.script` files for the function name — you may be sharing it
with one of xrRazom's wraps, and load order decides who wraps whom.

---

## 10. Anomaly scripting facts that bite patches

Not co-op rules — plain Anomaly behaviour that patch authors keep tripping
over.

**Patching a `local`.** A `local function` usually just calls a module field
(`actor_effects.script`'s local `actor_on_item_use` calls `play_item_fx`):
wrap that field. If the target really is a local, ship an *unlocalizer*:
`configs/unlocalizers/<anything>.ltx` (directly in that folder, not a
subfolder), a section named after the script and one bare name per line. The
engine drops the column-0 `local` as the script loads, without moving any
line. Sections merge across files; xrRazom ships
five (`unlocalizer_xrr_*.ltx`).

**Callback order is fixed.** `axr_main.callback_set` runs handlers by tier
(`RegisterScriptCallbackPre`, normal, `Post`), then by the `before` / `after`
lists given at registration, then in registration order. When your handler
must run around another mod's, pass `before` / `after`, or unregister theirs
and call it from yours — don't reach for load-order tricks.

**Declaring your own callback.** `AddScriptCallback(name)` only creates the
handler list, and a `RegisterScriptCallback` for a name not yet added logs
`callback … doesn't exist!` and is dropped. Add it at file scope, which runs
before every `on_game_start`. xrRazom's twelve (§4.6, §4.7, §8) are declared that
way in `xrr_callbacks.script`, `xrr_net_server.script`,
`xrr_patch_weather.script` and `xrr_wounded.script`.

**Prefix your globals.** A mod global named like an engine namespace (the
lists are in `lua_help.script`, `lua_help_ex.script`, `lua_help_imgui.script`)
shadows it. xrRazom uses `Xrr` / `xrr_`.

**Time events are neither saved nor game-time.** `CreateTimeEvent`
(`_g_patches.script`) keeps its queue in a file-local table, so every pending
event is gone after a save load or a level change. The delay is in real-time
seconds (`time_global()`, not game time), and pending events are pushed back while the
player sleeps. `delay = 0` fires next frame — the usual way to poll until an
`alife_create`d object comes online. The function re-runs every frame until it
returns exactly `true`; a second create with the same `(ev_id, act_id)` is
ignored, and `ResetTimeEvent` restarts the countdown. Persist anything that
must survive in `m_data`, and capture `obj:id()` in the closure rather than
the object — re-resolve it with `level.object_by_id` when the event fires.

**Condlists.**
- `~N` is an N % chance: `~30` passes 30 % of the time
  (`xr_logic.pick_section_from_condlist`).
- Function parameters are converted with `tonumber` where they can be:
  `=fn(5:abc)` passes the number `5` and the string `"abc"`
  (`xr_logic.extract_conditions`).
- Task condlists get the actor as both arguments
  (`pick_section_from_condlist(db.actor, db.actor, …)` in `task_objects.script`
  and `task_manager.script`). On the host that is the host's actor, even when a
  peer did the work.
- Two parsers with different signatures: `xr_logic.parse_condlist(npc,
  section, field, src)` and `utils_data.parse_condlist(src)`.
  `alun_utils.parse_condlist` is gone (`utils_obj.script` replaces
  `alun_utils` with a stub).
- A scheme's active section is saved per object (`xr_logic.save_obj` /
  `load_obj`) and restored instead of re-evaluating `active`, so renaming a
  section in a scheme rewrite strands objects saved in it.

**Your own windows.** Call the base class from your override
(`CUIScriptWnd.Update(self)` inside `:Update()`), close the window on
`actor_on_net_destroy` (a window left open across a level change or save load
points at a destroyed actor; `xrr_peer_hud.script` does this), and register it
with `Register_UI` (`_g.script`) so the global UI sweeps see it.

**DLTX** has six forms: `![sec]` override, `@[sec]`
create-or-override, `!![sec]` delete a section, `!key` delete the section's
own key (an inherited one then reads as the parent's value),
`>key = a, b` / `<key = a` add to / remove from a list. Parents change with
`![sec]:new_parent` or `![sec]:!old_parent`; an override restates no parent
chain. Redefining a section without `!` or `@` is a fatal "Duplicate section".
`mod_<root>_*.ltx` patches only a **root** file and only from the same folder
(`system.ltx` → `mod_system_*.ltx`); a file reached through `#include` is not
a root, so target the root that includes it.

**String ids share one namespace per language.** Every `text\<lang>\*.xml` is
loaded into one table, and a duplicate id silently
keeps the later file's text in a shipping build. Prefix your ids. The files
are cp1251.

**Specific characters** have two hooks of their own, raised by the companion
`dxml_core.script`: `on_specific_character_init(character_id, data)` and
`on_specific_character_dialog_list(character_id, dialog_list)`.

**MCM.** MCM loads every root-level `*mcm.script` and calls its
`on_mcm_load()`. `ui_mcm.get()` asserts (`cannot be called during script load
or on_mcm_load()!`) while MCM is still gathering — that text in a log is a mod
ordering bug. Keybind options are per machine; `xrr_mcm_authority` never
authors them (§8).

**HUD motions.** `game.stop_hud_motion()` cancels whatever `play_hud_motion`
clip is running, another mod's included. To stop only your own, use the `.anm`
API: `play_hud_anm`, `stop_hud_anm(name, force)`.

---

## 11. Testing your patch

A patch is not done until it survives this list:

1. **Solo.** Start a game with no session. Your mod must behave exactly as it
   did before the patch. This catches missing guards.
2. **Host + one peer, both directions.** Do the action as the host — the peer
   should see the result. Do it as the peer — the host and the peer should
   both see the result, once (watch for doubles: double payouts, double
   news, double spawns are the classic bug).
3. **Rejoin.** For persistence work: set the state as a peer, quit to menu,
   rejoin, confirm the state came back. Then have the *host* save, quit and
   reload, and rejoin again — the data must survive the host's save too.
4. **Read the logs.** Both machines write
   `<install>\appdata\logs\xray_<username>.log`. xrRazom logs with a `[xrRazom]`
   prefix and is deliberately loud about dropped verbs, refused writes and
   oversized Peer Vars. An error on the *other* machine is easy to miss —
   always check both. (The log is truncated at every launch — copy it before
   relaunching if a run matters. The `clear_log` console command clears only
   the console; it flushes the buffered lines to the file and never
   truncates it.)
5. **Mod missing on one side.** A mod that ships configs must be on both
   machines — the host refuses a peer whose merged system configs (`system.ltx`
   and everything it includes) or script rewrites differ, unless the host has
   switched the mod check off, and always one whose task configs or world spawn
   data differ. XML (dialogs,
   characters, UI, string tables) and other separately loaded files are not
   compared, so a mismatch there is not caught for you. For a script-only mod,
   if only the host has it (or only the peer), nothing should crash: unknown
   verbs and events drop loudly, and your patch's
   `if not target_mod then return end` guard covers the rest.

**A Lua debugger.** The installed `gamedata\scripts\` ships LuaPanda
(`LuaPanda.lua`, `global.lua`, an ImGui "LuaDebug" menu in
`imgui_lua_debug.script`, a `.vscode/launch.json`). Set the console variable
`lua_debug 1`; it takes effect when the script VM is next built (a new game or
a load). In VSCode, install the Lua and LuaPanda extensions and open the
`gamedata/scripts` folder. The `-ldbg` command-line switch attaches at start,
but it needs `lua_debug 1` as well, since that is what loads `global.lua`.

**Two players from one install †.** The `-overlaypath <dir>` switch moves the
log and appdata roots to `<dir>`, which should let two copies
of one install run as host and peer without sharing a log. It has not been
tried for co-op; separate installs are the tested route.

---

## 12. Things that are NOT yours to solve

For completeness — problems you might notice that belong to xrRazom itself,
not to a mod patch:

- NPC movement, combat and animation sync.
- Item, trade and container ownership plumbing.
- Save/load, join and level-transition orchestration.
- New synchronized subsystems and network messages.

If supporting your mod seems to require any of those, open an issue rather
than writing a workaround: extending the framework beats a patch that fights
it.
