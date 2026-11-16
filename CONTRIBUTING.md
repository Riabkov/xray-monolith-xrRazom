# Contributing to xrRazom

The rules a change has to meet before it lands. How the code is cut, and the mechanics behind several
rules here, are in [docs/guides/code_architecture.md](docs/guides/code_architecture.md); terms are
defined in the [glossary](docs/glossary.md). Building from a fresh clone is in the [README](README.md).

## Branches

All work happens on `develop-mt`, the multithreaded engine line and the only maintained one. Its
upstream is `themrdemonized/all-in-one-vs2022-wpo-mt`, merged in release by release
([docs/mt/](docs/mt/README.md)). The single-threaded `develop` is frozen: no commits, no cherry-picks in
either direction. GAMMA is a mod set, not an engine variant, so it has no branch of its own.
`release.ps1` cuts a release from this one engine; there is no single-threaded build.

## Before you change something

- **Read the docs for the area.** Each co-op subsystem has a guide in
  [docs/guides/](docs/guides/README.md), and each engine area a reference in
  [docs/engine/](docs/engine/README.md). A change that alters a mechanism, a standing decision or a
  known gap updates its guide in the same commit, and a new engine or vanilla fact goes into the
  matching engine doc.
- **Align with vanilla; don't reinvent it.** When a sync does markedly more than vanilla does for the
  same visible effect (spawning and destroying entities where vanilla flips the active slot,
  force-placing items, hand-rolling a state machine the engine already runs, `GE_DESTROY` under live
  objects), treat that as an architectural mismatch, not the cost of the feature. When a fix needs yet
  another guard, retry or defer on top of a hand-rolled substitute, stop and use the vanilla mechanism
  instead (the inventory slot switch, `strapped_mode`, the natural `OnActiveItem` / `OnHiddenItem`
  show and hide). Two systems feeding one engine concept is the same smell.
- **Keep it small.** The least code that solves the problem: no speculative options, no abstraction for
  one caller, no handling for cases that cannot happen.
- **Don't add to known debt.** Structural debt that is known and not fixed yet is listed in
  [docs/known-debt.md](docs/known-debt.md).

## Engine edits

xrRazom edits engine files where that is the right place. Sort every edit by one test: **is it correct
with no co-op session at all?**

- **No → co-op hook.** It is right only because a host, peer or mirror exists. Gate it on the
  `xrr_engine_bridge.h` predicates (`xrr_is_host_session()`, `xrr_is_peer_session()`, `xrr_peer_world()`, `xrr_is_npc_mirror(obj)`,
  `xrr_is_remote_authored(obj)`, `xrr_is_player_dummy(id)`, the session checks), so solo runs the
  upstream path. Anything beyond a few lines goes behind a bridge function; the engine file keeps the
  call, commented as xrRazom ([the engine boundary](docs/guides/code_architecture.md#the-engine-boundary)).
- **Yes, a defect → engine fix.** A crash, race, use-after-free or plainly wrong behaviour. Ungated,
  inline, with no xrRazom include, in its own `fix(engine):` commit with no co-op work in it, so it stays
  portable to upstream.
- **Yes, an improvement → engine feature.** An intended change that solo is better for, such as one actor
  animation state machine serving both the avatar and the third-person actor, or an MP path the engine
  never finished. Ungated, in its own commit. Where a solo player would notice and might not want it,
  add a config default that keeps upstream behaviour.

Every ungated change, fix or feature, gets a row in
[docs/engine/upstream-divergence.md](docs/engine/upstream-divergence.md) in the same commit. An edit that
is neither gated nor recorded there is a defect: gate it, record it, or restore upstream.

**Formats are stricter.** A save, spawn or wire format change never spends upstream's version numbers
(`SPAWN_VERSION` and its kin). Extend with a length-checked trailing field or tag that an upstream reader
never reaches, so neither side misreads the other's saves when upstream bumps its own version.

**Merge cost comes from hunk size** inside upstream functions, not from whether a hunk is gated: a
100-line gated block conflicts on every merge, a one-line call does not. "Engine feature" is no way
around aligning with vanilla: finishing what the engine left unfinished qualifies, rewriting a working
vanilla mechanism because co-op found it awkward does not.

## Mod compatibility

GAMMA alone runs about 580 mods, and nobody has a full map of what can break where. The aim is a mod
support architecture where the next mod reuses what exists; support for individual mods is the
by-product. Every mod problem is triaged before it is fixed:

1. **Investigate.** Find the root cause in the host and peer logs, the mod's own source, and the hook
   surface ([docs/gamma/HOOK_SURFACE.md](docs/gamma/HOOK_SURFACE.md)). Name the mod and the mechanism
   before classifying anything.
2. **Classify.** *Mod-specific*: the mod does something only it does, and a local patch is the whole fix.
   *General gap*: a class of mod behaviour xrRazom does not handle, such as peer-side
   `alife():release` sweeps from `actor_on_update`, where one structural guard covers every mod in the
   class. If several mods could trigger the same failure, it is a gap.
3. **Fix per class.** A mod patch goes in `xrRazom/gamedata/scripts/mod_patches/xrr_patch_<mod>.script`
   (or a config override), one file per mod. The one shared file is `xrr_patch_peer_world_init.script`:
   a mod whose world init is merely redundant on the peer (a first-run spawner, a release sweep) gets a
   row there. A gap fix is a structural change in xrRazom, in its own commit, never mixed with mod
   patches.

A compat fix that seems to need a new message first looks for the general mechanism: extend an
existing message, or design one message for the whole class of mod behaviour
([adding a message](docs/guides/code_architecture.md#adding-a-message)). Per-mod wire cases do not scale.
Per-mod notes are in [docs/gamma/mods/](docs/gamma/README.md), and the
[modding guide](docs/guides/modding_guide.md) is the patching manual.

## Rules that are easy to break

- **Mirrors and avatars:** never detect them with `Local()` / `Remote()`, which gate vanilla's dormant MP
  paths ([the engine boundary](docs/guides/code_architecture.md#the-engine-boundary)).
- **`u64` in Lua:** a Steam id passed through a Lua number loses its low bits. It crosses as a decimal
  string, with the helpers in `src/xrGame/xrRazom/core/xrr_lua_call.h`
  ([`u64` across the Lua boundary](docs/guides/code_architecture.md#u64-across-the-lua-boundary)).
- **New messages:** a table row, a writer in the owning domain module, a reader in the dispatch chain,
  a Lua handler if needed, and reuse of an existing message where one fits
  ([adding a message](docs/guides/code_architecture.md#adding-a-message)). A payload change to an
  existing message bumps the protocol version
  ([the handshake](docs/guides/code_architecture.md#the-handshake-and-the-protocol-version)).
- **No DLL → Lua → DLL round-trips**, and heavy sync logic in C++
  ([the Lua side](docs/guides/code_architecture.md#the-lua-side)).

## Scripts and configs

- **Edit the repo, never an install.** Scripts live in `xrRazom/gamedata/scripts/`. A deploy overlays
  the staged tree onto an install and prunes every `*.script` the stage does not carry, so a scratch file
  left in the source folder ships, and a hand edit in an install is lost.
- **Cross-script globals:** write `_G.MyName = value`, read `MyName`. Never `setfenv` an xrRazom module.
- **No existence guards on what always ships.** A base Anomaly module, a repo-root `gamedata/scripts`
  module, an xrRazom module or an engine global is never nil: a shipped module loads on first read and an
  engine global is registered at VM start ([lua-script-env.md](docs/engine/lua-script-env.md)). Guard
  only a mod that may be absent (`if meat_spoiling then`). Two exceptions: `modxml_*` code gates once on
  `get_console_cmd(0, "xrr_player_name")`, because it runs at the main menu of exes without xrRazom; and
  a `_G` name another script publishes needs its guard where it can run before that script.
- **Patch vanilla, don't replace it.** Wrap functions from an `xrr_patch_*.script` through
  `module.ClassName`; never edit `deps/`, which is reference-only and never deployed.
- **The vanilla scripts and configs are not in the repo.** Unpack them once, outside it, with any
  install's converter: `<install>\tools\converter.exe -unpack -xdb -dir <out>
  <install>\db\configs\configs.db0`, and the same for `scripts.db0`. Its `-flt` filter is a substring,
  not a glob.
- **Know the override chain** (highest wins): base `db/configs/*.db0`; then `db/mods/*.db0` (the packed
  optional mods from `3rd party mods/`); then the loose `gamedata\`: the repo-root `gamedata/` (the
  Modded Exes companion scripts: the `axr_main` override, the engine → Lua callbacks, DXML, the options
  UI), xrMPE, and xrRazom's `xrRazom/gamedata/` with MCM. The repo-root `gamedata/` and xrMPE always ship
  loose, never packed, in every deploy and zip: an archive loses to every loose file, so under MO2 any
  mod would override them. When tracing live script behaviour, search all three layers; the repo holds
  the upper ones as plain files.
- **Strings go into `eng`, `rus` and `ukr`**, and the three locales' `<string>` counts match afterwards.
  The tables are windows-1251 without a BOM; an editor that saves UTF-8 corrupts every non-ASCII byte
  already there. Splice them as
  [config-loading.md](docs/engine/config-loading.md#dxml-and-xml-loading) describes.

## Testing

A code change is done when it has run in-game in a real session: a host and at least one peer, on
installs deployed from your build (`build.ps1`, set up through `build.local.ps1`; see the
[README](README.md)). `check-cpp.ps1` parses and type-checks the C++ you changed without a build.
Scripted host + peer tests run through `test.ps1` ([tools/xrr_test/README.md](tools/xrr_test/README.md)).

Each install writes `appdata\logs\xray_<windows user>.log`. The engine overwrites it on every launch
(the `.bkp` beside it is the previous session), and it is complete only after quitting through the main
menu. Save the logs of a run worth keeping before relaunching.

Say in the commit or PR what was run and what was not. In docs, **†** marks what was not run in-game.

## Commits

- Subject `type(scope): lowercase summary`: `fix`, `feat`, `docs`, `refactor` or `test`, with a scope
  such as `sync`, `join`, `ui`, `gamma`, `engine`. The body is prose: the mechanism and why.
- One concern per commit. An engine fix, an engine feature, a mod patch, a structural gap fix and an
  MT-origin fix (a race, a tick-ordering or MT-only crash) each go in a commit of their own.
- Don't commit binaries.
- Cite code in docs and commit bodies by file and function, never by line number.
