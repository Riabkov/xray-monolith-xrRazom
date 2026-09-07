# xrRazom Modding Guide (DRAFT)

How to make your Anomaly mod work in xrRazom co-op, using the tools xrRazom
ships. Everything in this guide is plain Lua — you never need to touch or even
see the engine code. If you can write an ordinary Anomaly script mod, you can
do everything described here.

> **Status: draft.** Names and examples were checked against the current
> release, but expect rough edges. If something here doesn't match what you
> see in game, tell me — don't fight it alone.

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
5. [Saving mod data](#5-saving-mod-data)
   - 5.1 [Why peers lose your mod's data](#51-why-peers-lose-your-mods-data)
   - 5.2 [Mod data in `m_data`: add it to the manifest](#52-mod-data-in-m_data-add-it-to-the-manifest)
   - 5.3 [Peer Vars: the explicit per-player store](#53-peer-vars-the-explicit-per-player-store)
   - 5.4 [Machine-local pstor keys](#54-machine-local-pstor-keys)
   - 5.5 [Choosing, at a glance](#55-choosing-at-a-glance)
   - 5.6 [World registries in `m_data`: the world manifest](#56-world-registries-in-m_data-the-world-manifest)
   - 5.7 [Per-item state: it rides with the item](#57-per-item-state-it-rides-with-the-item)
6. [Changing the world from a peer: `xrr_use_intent`](#6-changing-the-world-from-a-peer-xrr_use_intent)
   - 6.1 [The core idea: actor half vs. world half](#61-the-core-idea-actor-half-vs-world-half)
   - 6.2 [Registering a verb (host side)](#62-registering-a-verb-host-side)
   - 6.3 [Fire-and-forget requests](#63-fire-and-forget-requests)
   - 6.4 [Requests that wait for an answer](#64-requests-that-wait-for-an-answer)
   - 6.5 [Use-intent rules](#65-use-intent-rules)
7. [Smaller tools you will reach for](#7-smaller-tools-you-will-reach-for)
8. [A worked catalog: the shipped patches](#8-a-worked-catalog-the-shipped-patches)
9. [Testing your patch](#9-testing-your-patch)
10. [Things that are NOT yours to solve](#10-things-that-are-not-yours-to-solve)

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
- **The host sees each peer as an "avatar"** — a special stalker-like entity
  standing where the remote player stands. It is *not* `db.actor`, and it is
  *not* a normal NPC either. A lot of co-op modding is teaching mods about
  avatars.
- **A peer never saves the game.** Saves live on the host. This is why
  per-player mod data needs the persistence tools in section 5.
- **Solo play must stay untouched.** Every co-op branch you add must be behind
  a guard, so that with no session running the game behaves exactly like it
  did before your patch. This is the number one rule of xrRazom development
  and it applies to your mod patches too.

What your mod *cannot* do from Lua: invent a brand-new network message or a
new synchronized subsystem. That is engine work. If your mod has a mechanic
that none of the existing tools cover, open an issue / talk to me — often an
existing channel can be extended.

---

## 2. Which machine am I on?

Four helper functions answer this. They exist as globals once xrRazom is
installed (defined in `xrr_core.script`):

| Helper | True when… | Typical use |
| --- | --- | --- |
| `XrrIsHost()` | this machine runs the world — **hosting OR playing solo** | "authoritative" logic |
| `XrrIsHosted()` | hosting **with at least a session up** (not solo) | co-op-only host behaviour |
| `XrrIsConnected()` | this machine is a **peer** in a live session | peer requests |
| `XrrIsClient()` | same as `not XrrIsHost()` | quick peer check |

The pattern almost every patch follows:

```lua
if XrrIsConnected() then
    -- peer: ask the host, or skip world-changing work
elseif XrrIsHosted() then
    -- host with players connected: do it and make sure peers hear about it
else
    -- solo: run the original, untouched
end
```

If your mod should also load on installs **without** xrRazom (plain Anomaly),
guard against the globals not existing at all:

```lua
local function coop_peer()
    return XrrIsConnected ~= nil and XrrIsConnected()
end
```

Beyond the four helpers, xrRazom exposes its whole Lua API through five global
accessor objects: `XrrNet()` (session), `XrrPlayers()` (players and avatars),
`XrrMirrors()` (mirror NPCs), `XrrAlife()` (entities, quests, stats) and
`XrrWorld()` (world state). The full method-by-method reference is
[`docs/lua_api.md`](lua_api.md) — this guide only walks through the parts you
will use most.

---

## 3. Golden rules

Short version of everything that bites people:

1. **Guard every branch.** Solo must behave byte-for-byte like vanilla.
2. **Peers never create or delete world objects.** No `alife():create(...)`,
   no `alife():release(...)` on a peer — the ids would clash with the host's
   world or delete someone else's entity locally. Ask the host instead
   (sections 4.4 and 6).
3. **Never run NPC logic on a mirror.** If your mod attaches schemes, brains,
   timers or loot logic to NPCs, skip any object where
   `XrrMirrors():IsMirror(obj:id())` is true.
4. **Player identity is a string.** A player's network id ("netid") is a
   Steam64 number too big for Lua numbers. Every API passes it as a decimal
   *string*. Never call `tonumber` on it — the low digits silently corrupt.
5. **One patch file per mod.** Look at the `xrr_patch_*.script` files: each
   supports exactly one mod. Do the same for yours, and start it with a
   check that the target mod is actually installed (`if not some_module then
   return end`).
6. **Wrap, don't replace.** Save the original function into a local, call it
   from your wrapper. Other mods may be wrapping the same function.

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

If you need the players themselves rather than a yes/no, `alive_players()` in
`xrr_patch_common.script` returns them, host actor first. Underneath it,
`XrrPlayers():GetPeerCount()` / `GetPeerLocalIdAt(i)` is the standard way to
visit every connected peer's avatar — the local player's actor is `db.actor`,
not in that list, so a loop over it alone misses the host. A shipped example is
`patch_actor_in_zone_team` in `xrr_patch_common.script`, which makes the
vanilla "actor is inside zone X" quest conditions fire when *any* player
stands in the zone, not just the host.

Two more ready-made shortcuts for distance questions the predicate above does
not answer:

```lua
XrrPlayers():AnyPeerBeyond(radius)          -- is anyone far from me? (gate
                                            -- "the party must be together")
XrrPlayers():NearestPlayerInRangeXZ(x, z, r) -- host-only: who is closest to
                                             -- this map point? "" = nobody,
                                             -- "host", or a peer's netid
```

`NearestPlayerInRangeXZ` is what makes warfare base captures work when a peer,
not the host, is standing on the point — see `xrr_patch_warfare.script`.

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

Real example, slightly shortened from `xrr_patch_kill_tracker.script`
(Milspec PDA's kill tracker logged every peer kill as "The Zone"):

```lua
local orig_new_kill = ish_kill_tracker.new_kill
local function wrapped_new_kill(victim, killer)
    if victim and killer and XrrPlayers():IsPlayerDummy(killer:id()) then
        XrrAvatarAwareCall(orig_new_kill, victim, killer)  -- credit the peer
        return
    end
    return orig_new_kill(victim, killer)                    -- vanilla path
end
ish_kill_tracker.new_kill = wrapped_new_kill
```

**Gotcha:** if the mod registered its function as a script callback
(`RegisterScriptCallback("npc_on_death_callback", ...)`) *before* your patch
ran, replacing the module field is not enough — the callback system holds the
old function. Unregister the original and register your wrapper:

```lua
UnregisterScriptCallback("npc_on_death_callback", orig_new_kill)
RegisterScriptCallback("npc_on_death_callback", wrapped_new_kill)
```

More `XrrAvatarAwareCall` users to crib from: `xrr_patch_stealth.script`,
`xrr_patch_paw.script`, and several sites inside `xrr_patch_common.script`
(death news, faction relations, anomaly activation).

One related helper: `character_community(avatar)` already returns the remote
player's real faction — xrRazom fixes that globally, you don't need to.

### 4.3 Player state you can query

When NPC-reaction or UI logic needs to know what a *remote* player is doing:

```lua
XrrPlayers():IsProxySafemode(id)        -- weapon lowered?
XrrPlayers():IsProxyWeaponStrapped(id)  -- weapon on the back?
XrrPlayers():GetPeerHealthAt(i)         -- 0..1 health for party UI
XrrPlayers():GetPeerFactionAt(i)        -- community shown to the world
XrrPlayers():IsPeerWoundedAt(i)         -- downed / needs rescue?
```

### 4.4 Peer side: keep your hands off the world

On a peer, mod code that "cleans up", "respawns" or "sweeps" entities is
dangerous: the entities belong to the host, and a local release desyncs or
crashes. The usual fix is simply to **switch that code off on peers**:

```lua
local orig = some_mod.clean_old_stuff
some_mod.clean_old_stuff = function(...)
    if XrrIsConnected() then return end   -- host will do it; we'll hear about it
    return orig(...)
end
```

`xrr_patch_drx_da.script` gates nine such lifecycle functions of the Dynamic
Anomalies mod this way (search for `PEER_NOP`).

If a peer legitimately needs something *removed* (the player packed up their
own tent, say), ask the host instead of releasing locally:

```lua
XrrAlife():RequestEntityDespawn(id)     -- host releases it; the removal
                                        -- comes back to everyone as sync
```

And on the **host**, if you need to remove an entity from Lua, prefer the
global `xrr_release_entity(id)` over raw `alife():release()` — it picks the
safe removal path for online objects.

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

- **Section name** = the script's name without `.script` (`gameplay_silent_kills`),
  or, for a Lua package the mod pulls in with `require`, the dotted module
  name (`illish.patches.xr_danger`). Case does not matter.
- **`from_N` / `to_N`** pair up by number. Always quote them — the quotes are
  what let `==`, spaces and `;` survive the ini parser.
- **`XrrIsPlayerId(id)`** is the global you will usually want on the right:
  true for the local actor (id 0) and, on the host, for any player's avatar.
  Solo, it is exactly `id == 0`, so single-player behaviour is unchanged.
- **`XrrAnyPlayerWithin(target, range)`** (§4.1) is the other one, for the
  literal's twin — a hard-coded `distance_to(db.actor:position()) < N` that no
  swap reaches either. A shipped example is
  `configs/xrr_rewrites/xrr_trader_autoinject.ltx`, which turns GAMMA's
  "restock only while the actor is within 20 m of Sidorovich" into a test that
  counts a peer at the counter.

That is the whole tool. On the next launch the log shows what happened:

```
[xrRazom][rewrite] illish.patches.xr_danger: 2 site(s) registered from my_mod.ltx
[xrRazom][rewrite] illish.patches.xr_danger: 2 site(s) rewritten
```

The first line is once per launch, the second once per game start. If you
see `INSTALL FAILED … file runs untouched` instead, read it — it names the
string, and the file loaded exactly as the mod shipped it. That is deliberate:
a rewrite never half-applies.

**The rules the engine enforces:**

1. **Each `from` must occur exactly once** in the file. Zero matches or two
   matches refuses the whole section. Pick a long enough string that it can
   only mean the one place you intend — `id() == 0` alone will usually match
   more than once; `shit.draftsman:id() == 0` will not.
2. **One line in, one line out.** Values live on one ini line, so a rewrite
   can never shift line numbers; stack traces still point where they should.
3. **Config is read once per launch**, like the unlocalizer's. Editing the
   ltx needs a restart, not a reload.
4. It reaches `*.script` files and `require`-loaded `.lua` packages — not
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
decide *which* player: that is still the wrapper running the code under a
player's identity (the danger evaluator and the before-hit dispatch already
do; a new surface needs its own wrap first). Think of the two as a pair.

---

## 5. Saving mod data

### 5.1 Why peers lose your mod's data

Two facts about co-op decide where per-player data can live:

1. **A peer never saves or loads a savegame.** Joining is always a fresh
   session, so anything your mod keeps in `m_data`
   (`save_state`/`load_state`) starts empty on every join. Skill XP, wheel
   layouts, favourite marks — gone.
2. **The actor pstor is split by owner.** A small host-owned set of keys —
   task state, quest targets and similar — is delivered host→peer so quests
   resolve on every machine. Every other key is per-player: on a peer,
   `save_var(db.actor, ...)` writes the peer's *own* value, and xrRazom
   automatically stores those values per player in a sidecar file next to the
   host's save (`<save>.xrr_peers`, so it follows the host's save/load) and
   restores them at the next rejoin. **Plain pstor persistence therefore
   already works for peers, with no changes to your mod.**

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
- puts it back into the peer's `m_data` at the next join — *before* your
  mod's `load_state` runs, so the mod just works.

The list of covered keys is the `manifest` table in
`xrr_peer_mdata.script`. There are three ways to get your key onto it —
pick whichever fits how your mod ships:

**A. From your own script (recommended for mod authors).** Add the key at
runtime; this survives xrRazom updates because you never touch xrRazom's files:

```lua
-- in your script's on_game_start(), or at file scope
if xrr_peer_mdata then
    table.insert(xrr_peer_mdata.manifest, "my_mod_progress")
end
```

**B. Edit the manifest directly.** Open `xrr_peer_mdata.script` and add one
line to the `manifest` table, next to the existing entries. Simplest for a
quick local test — but an xrRazom update overwrites the file, so don't ship
your mod this way.

**C. Get it into xrRazom itself.** If your mod is widely used, send me the
key (with a note on what it stores) and I'll add it to the default
manifest, so it works for everyone without a patch.

Rules for a manifest key, whichever route you take:

- **It must be a top-level `m_data` key** (`m_data.my_mod_progress`, not
  something nested deeper).
- **It must be genuinely per-player.** World state (spawned entities, squad
  bookkeeping, treasure caches) must NOT go in — the host already owns the
  world, and restoring a stale copy onto a peer corrupts things. When a key
  mixes both, split it first. A world *registry* peers need to read goes in
  the world manifest instead (section 5.6).
- **It must not be keyed by item id.** A table of `[item_id] = state` belongs
  to the items, not to the player holding them today: this blob applies last,
  at join, and would beat the live per-item channel that already carries the
  same ids. Declare it in `xrr_item_mdata` instead (section 5.7).
- **Plain data only**: tables, numbers, strings, booleans, up to 8 levels of
  nesting. `CTime` values are handled for you. Function references and other
  userdata will silently not survive.
- Object ids are safe to store — host and peers share one id space, so an id
  means the same entity on every machine.

To check your key is actually being picked up, flip the built-in debug flag
in the console and watch the log:

```
run_string xrr_peer_mdata.dump_keys = true
```

The shipped manifest already covers Skill System, thirst/sleep timers, psy
health, disguise state, radio frequency and a dozen more — read the comments
in `xrr_peer_mdata.script` for the worked examples.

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
32 vars per player. Oversized writes are refused with a log line, so check
the log while testing.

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

**Host-side seam:** the host can read or write any player's stored vars by
nickname — useful when host-side logic must stamp state onto a specific
player, even one currently offline:

```lua
XrrPlayers():SetPeerVarOf(nickname, "mymod_flag", "1")   -- host only
local v = XrrPlayers():GetPeerVarOf(nickname, "mymod_flag")
```

Both halves share one store per key, so if the peer writes a key itself, pick
distinct key names for host-written state.

### 5.4 Machine-local pstor keys

If patch logic needs a pstor key that must *never* travel to another machine
— scratch bookkeeping, debug flags, records meaningless anywhere else —
prefix it with **`xrr_local_`**. Keys in that namespace never cross the wire
in either direction; on the host they still ride the savegame like any pstor
key:

```lua
save_var(db.actor, "xrr_local_arena_deposit", csv)  -- stays on this machine
```

### 5.5 Choosing, at a glance

| Your mod's data lives in… | Fix |
| --- | --- |
| `m_data` top-level key, plain data | add the key to `xrr_peer_mdata.manifest` |
| `m_data` table keyed by item id | `se_save_var`/`se_load_var` on the item — or, if the mod already ships the table, declare the key in `xrr_item_mdata` (5.7) |
| actor pstor (`save_var(db.actor, …)`) | **nothing** — a peer's own values persist automatically |
| module-local variables only | Peer Var bridge (`Set/GetPeerVar`) |
| big / unbounded tables (>4 KB serialized) | the manifest, if it fits the shape; Peer Vars need splitting across keys |
| world state of any kind | **nothing** to save — the host owns it. If peer-side code *reads* a world registry, mirror it (5.6) |

Not sure which bucket your mod's data falls into? Ask me — I keep an
internal survey of mods and their persistence needs, and yours may already
be analyzed.

### 5.6 World registries in `m_data`: the world manifest

The per-player manifest (5.2) deliberately refuses world state. But some mods
keep a **world registry** in `m_data` — a table describing shared objects,
like the player-stash registry `player_created_stashes` that Craft From
Stashes (and a dozen other GAMMA readers) consults. On a peer that registry is
empty — no save, no `load_state` — so peer-side code reading it silently sees
nothing.

The fix is the **world manifest** in `xrr_world_mdata.script`: the mirror
image of the per-player one, sharing its codec. For each declared key the
host periodically re-encodes the live `m_data` value and broadcasts it when
the bytes change; the peer assigns it in wholesale.

Two things follow from the host being the only writer that counts:

- **On a peer the key is read-only.** A peer-local write isn't an error — it
  is simply overwritten by the next broadcast. If a peer needs to *change*
  the registry, that is a use-intent verb (section 6), not a write.
- **Nothing fires on apply.** The peer's copy is replaced without callbacks
  or per-entry merging — read the table at the point of use, don't cache it.

Adding your mod's key is one manifest line, by the same three routes as 5.2.
From your own script:

```lua
if xrr_world_mdata then
    table.insert(xrr_world_mdata.manifest, "my_world_registry")
end
```

Do this at file scope or in `on_game_start` — the mirror reads the manifest
once, when a hosted session first ticks, so a load-time insert is always
early enough. Data rules are the same as 5.2: plain data up to 8 levels of
nesting, `CTime` handled; an oversized value is dropped with a log line.

Choose by reader, not by writer: a registry only host-side code ever reads
needs no mirroring at all.

### 5.7 Per-item state: it rides with the item

State that belongs to an *item* — a magazine's rounds, an exosuit's charge, a
weapon's reticle — is neither per-player nor world state. It has to follow the
item: across a save load, and across every hand-over, drop and looting, each of
which respawns the item under a new id on the receiving machine.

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

Gate it: a declared key costs wire on *every* item blob, so one declared for a mod this
install does not have is pure tax. `on_game_start` rather than file scope, because the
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

Check what your setter does with `nil` before you name it here. Some mint a default
instead of deleting (Powered Exos' `set_data(id, nil)` stores `{ power = 0 }`), which
turns every delete into a reset. Pass no hook in that case; the entry is written for you
either way.

Rules:

- **The table must be keyed by item id and nothing else.** A key that mixes item
  ids with section names or global flags is not per-item; split it.
- **Plain data, up to 8 levels**, same as the other two manifests.
- **Never also list the key in the per-player manifest** (5.2). That blob applies
  last, at join, and would overwrite what the item's own channel just delivered.
- **Ownership is per entry, not per key.** Whoever holds the item states its
  entry: a peer for its own inventory, the host for the world, boxes and corpses.
  You do not gate anything yourself — but do not *mint* a default for an item the
  machine does not hold, because that default would be voiced as truth.
- Change detection is a once-a-second content check over the local actor's
  inventory, so direct table writes are picked up with no setter to wrap. An item
  sitting in a container the host has open is the one gap: it converges when the
  container is reopened.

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

Register in your patch's apply/on_game_start on **every** machine (the
framework only dispatches on the host, so this is safe). Namespace your verbs
`"mymod:verb"` — a verb the host doesn't know (mod missing there) is dropped
with a loud log line, which is exactly what you want.

Always validate `args` in the handler — it crossed the network. See
`on_flash_time_intent` in `xrr_patch_drx_da.script` for the pattern: parse,
range-check, log-and-drop on garbage.

### 6.3 Fire-and-forget requests

For actions where the peer doesn't need to wait for anything:

```lua
if XrrIsClient() then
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
arrive:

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

While a request for the same verb+object is in flight, repeat calls are
no-ops — a double-click can't ask the host twice. On timeout it gives up with
a log line.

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

Complete shipped examples of the whole flow: `hf:workshop_stash` in
`xrr_patch_hideout_furniture.script`, `hf:stove_stash` in
`xrr_patch_hf_expansion.script`, `hf:harvester_stash` in
`xrr_patch_hf_gadgets.script`.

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

---

## 7. Smaller tools you will reach for

**Credit a statistic / rank to the right player.** When host-side logic
detects an achievement-worthy act by a peer, route the counter to them:

```lua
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

**MCM settings that affect the world.** If your mod has MCM options that
change world behaviour (spawn rates, difficulty, timers), all machines must
agree on them — declare the subtree host-authored and peers will
automatically read the host's values while in a session:

```lua
xrr_mcm_authority.declare("mymod", "host")            -- whole subtree
xrr_mcm_authority.declare("mymod/ui_scale", "local")  -- carve UI prefs back out
```

Three hard rules: never declare keybinds, never declare console-command
options, and never declare a "trigger" checkbox that the mod resets after
acting (it would re-fire forever on peers). Details in
[`docs/lua_api.md`](lua_api.md), section "Host-authored MCM settings".

**Text that crosses the wire.** Players may run different languages. Any
composed, player-facing string you send through a Lua-owned channel should be
packed/unpacked so each machine renders its own locale:

```lua
local wire = XrrNet():PackI18nText(text)      -- sender, right after composing
local text = XrrNet():UnpackI18nText(wire)    -- receiver; plain strings pass through
```

**Give the local player an item** (respecting all the co-op plumbing):

```lua
xrr_spawn_actor_item("bandage")   -- global function, returns true on success
```

**A peer opening a container your mod added?** If your mod opens inventory
boxes through its own UI path, ask the host for fresh contents first:
`XrrWorld():RequestContainerContents(box_id, 0)`.

---

## 8. A worked catalog: the shipped patches

Every `xrr_patch_*.script` in `xrRazom/gamedata/scripts/` is a real, tested
example of these techniques. Some good ones to read, by topic:

| If you want to… | Read |
| --- | --- |
| Make zone/proximity conditions team-aware | `xrr_patch_common.script` (`patch_actor_in_zone_team`) |
| Credit peer kills in a tracker mod | `xrr_patch_kill_tracker.script` (short and complete) |
| Make stealth/detection mods see avatars | `xrr_patch_stealth.script` |
| Reach a literal `id() == 0` that no wrap can (config only) | `configs/xrr_rewrites/xrr_useful_idiots.ltx` |
| Same, for a hard-coded distance-to-`db.actor` test | `configs/xrr_rewrites/xrr_trader_autoinject.ltx` |
| Gate a mod's world-sweeping lifecycle off on peers | `xrr_patch_drx_da.script` (`PEER_NOP`) |
| Full use-intent suite: toggles, refuel, pickup, place, linked stashes | `xrr_patch_hideout_furniture.script` |
| Small linked-stash patch (minimal version of the above) | `xrr_patch_hf_expansion.script` |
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

## 9. Testing your patch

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
   relaunching if a run matters.)
5. **Mod missing on one side.** If only the host has your mod (or only the
   peer), nothing should crash: unknown verbs drop loudly, and your patch's
   `if not target_mod then return end` guard covers the rest.

---

## 10. Things that are NOT yours to solve

For completeness — problems you might notice that belong to xrRazom itself,
not to a mod patch:

- NPC movement, combat and animation sync.
- Item, trade and container ownership plumbing.
- Save/load, join and level-transition orchestration.
- New synchronized subsystems and network messages.

If supporting your mod seems to require any of those, that's a conversation
with me, not a workaround — I would rather extend the framework than have
patches fight it.
