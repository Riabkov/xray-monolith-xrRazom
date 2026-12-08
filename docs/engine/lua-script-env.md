# Lua, luabind and the script environment

Engine behaviour to know before you write or patch Lua, in vanilla X-Ray and in xrRazom: how scripts
load and where their names live, what luabind (the C++ ↔ Lua binding library the engine uses) does to
the values that cross it, how the callback registry dispatches, and when engine events become visible
to Lua. Each fact names the file and function it describes, so you can re-check it against the tree.
**Vanilla** marks engine, base-script or companion-script behaviour; **xrRazom** marks what this repo
adds.

[alife-objects-ids.md](alife-objects-ids.md) covers the world and its entities; this doc covers the
script layer on top. Where files live:
- `script_engine.cpp`, `script_storage.cpp` and the other `script_*.cpp` files are in
  `src/xrServerEntities/`. Other bare engine files are in `src/xrGame/`.
- luabind is in `src/3rd party/luabind/`.
- `core/`, `net/`, `sync/`, `mirror/` and `player/` are under `src/xrGame/xrRazom/`.
- `axr_main.script`, `_g_patches.script`, `callbacks_gameobject.script`, `dxml_core.script` and
  `dynamic_callbacks.lua` are the engine's companion Lua, in repo-root `gamedata/scripts/`. The
  companion tree ships with the engine and overrides base scripts at runtime; see
  [The companion gamedata](#the-companion-gamedata) for what xrRazom depends on there.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua. Any other bare `*.script` is vanilla (base archive).

## Contents

- [The companion gamedata](#the-companion-gamedata) — the callbacks, loaders and global patches the
  modded-exes companion scripts add, and which of them xrRazom needs.
- [The script VM and its lifetime](#the-script-vm-and-its-lifetime) — the VM is rebuilt on every world
  creation, and what that means for file-scope state.
- [Modules, namespaces and globals](#modules-namespaces-and-globals) — the per-file environment,
  auto-load, lowercased namespaces, nil reads, cross-script globals, C++ → Lua calls.
- [Rewriting a script at load](#rewriting-a-script-at-load) — the unlocalizer and xrRazom's exact-string
  rewrites, for patch targets a wrap cannot reach.
- [luabind binding rules](#luabind-binding-rules) — nil, false and integers, strings, u64, userdata
  allocation and hot-path gates, the shared metatable, class inheritance, method and class-table
  lookup.
- [Callbacks and registries](#callbacks-and-registries) — `RegisterScriptCallback` order and keys, why
  rebinding a registered function does nothing, the single-shot first update, time events.
- [Monkey-patching and capture timing](#monkey-patching-and-capture-timing) — the two-pass loader,
  capturing originals in `apply()`, what a wrap can and cannot reach.
- [Engine lifecycle points seen from Lua](#engine-lifecycle-points-seen-from-lua) — host state at
  `on_game_start`, `level.present()` during a boot, `actor_item_to_slot` at spawn.
- [Busy hands: a fault that deletes a binder](#busy-hands-a-fault-that-deletes-a-binder) — how a
  call on a destroyed object kills a binder, and the teardown it skips.
- [Vanilla script state traps](#vanilla-script-state-traps) — state that looks settled but is not.
- [Strings and formatting](#strings-and-formatting) — `strformat` and `printf` substitute `%s` only.

## The companion gamedata

**Vanilla (modded exes): the companion `axr_main.script` keeps base Anomaly's callback names and
changes only the registry code.** Its `intercepts` table lists the same names as base 1.5.3's. What
differs is `callback_set` (it takes `before` / `after` constraints and a priority) and `make_callback`
(it walks handlers in priority order; base 1.5.3 walks `pairs`). See
[Callbacks and registries](#callbacks-and-registries).

**Vanilla (modded exes): the extra callbacks come from `callbacks_gameobject.script` and
`dxml_core.script`.** Each calls `AddScriptCallback("<name>")` at file scope. `callbacks_gameobject`
adds, among others, `game_object_on_net_spawn` / `game_object_on_net_destroy` (sent from C++ through
the `_G.CGameObject_NetSpawn` / `_G.CGameObject_NetDestroy` functors, `GameObject.cpp`),
`server_object_on_register` / `_unregister`, `on_before_hit_after_calcs`, the `bullet_on_*` set,
`on_loading_screen_key_prompt` / `on_loading_screen_dismissed`, the `on_map_*` right-click and menu
callbacks, `imgui_on_render` and `on_luabind_fatal_error`. `dxml_core` adds `on_xml_read`,
`on_specific_character_dialog_list` and `on_specific_character_init`.

**xrRazom: those two files are a hard dependency.** xrRazom registers companion-only callbacks, each
with a live sender in the companion tree:
- `on_loading_screen_dismissed` (`xrr_patch_paw.script`), sent by `_G.OnLoadingScreenDismissed`;
- `game_object_on_net_spawn` (`xrr_patch_hf_gadgets.script`) and `game_object_on_net_destroy`
  (`xrr_patch_anomalous_stash.script`), sent by the `CGameObject_*` functors;
- the three `on_map_*` callbacks (`xrr_map_marks.script`), sent by `_G.COnRightClickMap` and
  `pda.property_box_clicked`;
- `on_xml_read` (the `modxml_xrr_*.script` files), sent by `dxml_core`.

Without the companion tree, `callback_set` logs `callback %s doesn't exist!` with a call stack and
drops the registration. Before adding an engine injection point, check whether
`callbacks_gameobject.script` already sends the event; a Lua registration may be enough.

**Vanilla (modded exes): `dxml_core.script` loads every root `modxml_*.script` by file name** and calls
its `on_xml_read`. The prefix is what makes xrRazom's four `modxml_xrr_*.script` files load
([config-loading.md](config-loading.md#dxml-and-xml-loading)). `modxml_xrr_options.script` builds the
Settings → xrRazom Co-op page with the companion `options_builder.script`
([options-store.md](options-store.md#the-options-store)).

**Vanilla (modded exes): three companion scripts patch the environment for all Lua.**
- `_g_patches.script` sets `_G.MODDED_EXES_VERSION` from the engine's `get_modded_exes_version()` and
  redefines several `_g.script` globals (`RegisterScriptCallback`, `CreateTimeEvent`, below).
- `aaaa_script_fixes_mp.script` holds vanilla-script fixes; its name sorts it first.
- `modded_exes_migration.script`'s `on_game_start` runs per-version `exec_console_cmd` defaults, keyed
  on `[modded_exes] version` in `axr_main.config`.

`lua_help_ex.script` and `ltx_help_ex.script` are the fork's own manual: its console commands, Lua
exports and ltx parameters.

## The script VM and its lifetime

**Vanilla: every world creation builds a new Lua VM.** A new game, a save load and a level change (in
Anomaly a level change saves and then loads the autosave) each construct a `CALifeSimulator`. In
xrRazom every world entry, on the host and on the peer, is one of these three, so the rule holds on
both. The rebuild runs in this order:
1. The `CALifeSimulator` constructor calls `restart_all` (`alife_simulator.cpp`).
2. `restart_all` destroys the main menu's internals and calls `CScriptEngine::init`.
3. `init` calls `CScriptStorage::reinit`, which `lua_close`s the old Lua state and opens a new one.
4. `init` then loads `_g.script` into `_G` and re-registers the engine's script classes.
5. Back in the constructor, the configured start-game callback runs every script's `on_game_start`
   (see [the two-pass loader](#monkey-patching-and-capture-timing)).

So no Lua value survives a world entry: file-scope locals, module tables and registries all start over.
`on_game_start` never runs a second time into a live VM.

To check this in a log, count the `* loading script <name>` lines per script name
(`CScriptEngine::process_file_if_exists`, `script_engine.cpp`). The line prints only when the game runs
with `-dbg` (`Core.isDebug()`). The main menu builds a VM of its own, so `_G.script` (spelled so in the
log) and `axr_main.script` load more often than there are world entries. Count an `xrr_*` script to
count world entries only.

**Vanilla: the `-keep_lua` command-line flag is the only exception.** `restart_all` returns early
when it is set, and then `on_game_start` does run again into the same VM. Some `xrr_patch_*.script`
files guard their `apply()` (the function that installs the file's monkey-patch) with an `_applied`
one-shot flag; in a normal run it never skips anything. Most do not, and they wrap again in the kept
VM. Known gap: `-keep_lua` is unusable with xrRazom. `xrr_patch_meet.on_game_start` stores its own
wrapper as the "original" (eight `_orig_*` captures), so the first NPC meet update after a save load
recurses until the Lua stack overflows (`keep_lua_first_update` dies there); `xrr_patch_effects` stacks
a second copy of each of its `xr_effects` and `level` wraps, and the other unguarded files likewise.

**Vanilla (modded exes): the Lua debugger is built into the VM only under `lua_debug 1`.**
`CScriptStorage::reinit` (`script_storage.cpp`) reads the `lua_debug` console variable and only then
loads `global.lua`, `dynamic_callbacks.lua`, `socket.lua` and `LuaPanda.lua` into `_G`. The
`-ldbg` flag makes `CScriptEngine::init` call `CScriptStorage::DebuggerAttach`, which runs
`debugger_attach()`, defined only in `global.lua`. The variable is read at VM build, so a change
takes effect from the next world entry.

**xrRazom: a wrap that is never undone is safe only because of the rebuild.**
`xrr_patch_client.apply()` replaces vanilla functions in place with no undo. When the peer leaves the
session, the next world entry builds a fresh VM with the vanilla functions back.

**Vanilla (modded exes): `collectgarbage("stop")` does not hold in a running level.** The engine steps
the collector itself every frame: `CLevel::script_gc` (`Level.cpp`, `lua_gcstep`) or, under
`lua_parallel_gc`, `CLevel::LuaGC` on a worker (`lua_parallel_gcstep`); both variables have a minimum
of 1 KB. LuaJIT's `LUA_GCSTEP` (`lj_api.c`) resets the threshold and runs `lj_gc_step` whatever
`stop` set, so a count taken across frames under `stop` misses whatever those steps freed. A count
around work inside one call (`tests/is_enemy_cost.lua`) is unaffected.

**Vanilla: `on_game_start` runs inside the `CALifeSimulator` constructor, before the registry loads.**
Never touch world state from it; see [alife-objects-ids.md](alife-objects-ids.md#create-spawn-register).

## Modules, namespaces and globals

**Vanilla: each `.script` file runs in its own module environment, not in `_G`.** An environment is
the table a Lua function reads and writes its global names in. Before compiling a file,
`CScriptStorage::do_file` prepends a header (`file_header_old` in `script_storage.cpp`;
`CScriptStorage::reinit` picks `file_header_new` instead under `-_g`) that:
1. defines a local `script_name()` returning the file's namespace name;
2. creates `local this = {}` and stores it as `_G.<namespace>`;
3. gives `this` the metatable `{__index = _G}`, so names the file does not define read from `_G`;
4. calls `setfenv(1, this)`, so every global the file writes goes into `this`.

So `function Foo()` in `xrr_net_server.script` becomes `xrr_net_server.Foo`, not `_G.Foo`.

**Vanilla: `_g.script` is the one file loaded into `_G` itself.** `CScriptEngine::init` loads it as
namespace `_G`, so its functions (`printf`, `strformat`, `CreateTimeEvent`, `alife_release`, …) are
real globals. The companion `_g_patches.script` replaces several of them by assigning `_G.<name>`.
A module that assigns a bare `CreateTimeEvent = f` only shadows the name inside that module. To
intercept a `_g.script` global for everyone, assign `_G.<name>` (xrRazom: `capture_offer_message` in
`xrRazom/gamedata/scripts/xrr_patch_quests.script` swaps `_G.CreateTimeEvent` for the length of one
call and then puts it back).

**Vanilla: `_g.script` is loaded again in a world, as module `_g`.** The ignore list of
`axr_main.on_game_start` names `_G.script`, but the file list is lower-case, so `_g` is loaded like any
module. Its globals land in `_g`, but its `USE_INI_MEMOIZE` block writes the shared `ini_file` class again and
so undoes the `r_string_ex` / `r_bool_ex` / `r_float_ex` / `r_sec_ex` / `r_line_ex` overrides of `_g_patches.script`
(the second load is in logs, the effect is not probed †). A patch of an engine class table made
before `on_game_start` can be undone the same way.

**Vanilla: a module's own bare calls go through its environment, so wrapping the module field
catches them.** Inside `txr_routes.script`, `open_route_and_money_*` call `open_route(...)` by bare
name, which resolves to `txr_routes.open_route` at call time. Replacing that field therefore
intercepts the module's internal calls too (xrRazom: `xrRazom/gamedata/scripts/xrr_patch_routes.script`).
A `local function` is the exception: it is not a module field, so nothing outside the file can replace
it (see [Rewriting a script at load](#rewriting-a-script-at-load)).

**Vanilla: reading a missing global loads the script of that name.** `CScriptEngine::setup_auto_load`
gives `_G` an `__index` metamethod, `auto_load` (`script_engine.cpp`). On a read of a name `_G` does
not hold:
1. `auto_load` calls `CScriptEngine::process_file_if_exists(name)`.
2. That function returns at once if the name is in the absent-file cache (the `m_no_files` set, see
   the nil-read fact below).
3. Otherwise it checks whether `<name>.script` exists under `$game_scripts$` (one of the engine's
   virtual path aliases; `$game_config$` is another). If it does, it loads the
   file into namespace `name`; if not, it records the name as absent.
4. `auto_load` returns `_G[name]` after the attempt: the new module table, or nil.

So naming a module is enough to load it; no explicit load call is needed.

**xrRazom: guard a module's existence only when its file may be absent.** A module whose `.script`
always ships (base Anomaly, repo-root `gamedata/scripts`, `xrRazom/gamedata/scripts`) never reads nil:
`auto_load` loads it on first read, and the header stores `_G.<namespace>` before the body runs, so
even a read during a circular load gets the partly filled table. Engine globals exist from
`CScriptEngine::init` on: `export_classes` registers `level`, `alife` and the accessors of
`xrr_script_register` (`XrrNet()`, `XrrPlayers()`, …); `CObjectFactory::register_script` adds `clsid`.
So `if bind_item then` can never be false; it only suggests an optional dependency. A mod that is not
installed reads nil, which is what `if meat_spoiling then` tests. A vanilla file-local exposed by an
unlocalizer may still be missing, so check that by its field (`bind_item.item_condition`).

Two exceptions keep a real guard:
- A `modxml_*` script runs at the main menu even on an exe without the xrRazom dll, where the
  accessors do not exist. It gates once on `get_console_cmd(0, "xrr_player_name")`
  (`modxml_xrr_main_menu.script`, `modxml_xrr_options.script`, `modxml_xrr_mcm_authority.script`).
- A name a script publishes as `_G.X` is no module and does not auto-load: `XrrIsConnected`,
  `XrrWillHost`, `xrr_wrap_host` and the other `xrr_core.script` functions exist only once it has
  run, so code that can run before it keeps `XrrIsConnected and XrrIsConnected()`. The five session
  globals are nil there too until a join writes them; a nil read is falsy, at the cost of one
  `auto_load` file probe per name. The presence test for xrRazom itself is `XrrNet ~= nil`.

**Vanilla: a script's live namespace is its lowercased file name.** `axr_main.on_game_start` lists
scripts with `file:NameShort()`, which the file system returns lowercased, and indexes
`_G[<lowercased name>]`. So `TB_RF_Receiver_Packages.script` lives at `_G.tb_rf_receiver_packages`.
Code that references the on-disk spelling misses the live module and loads a second copy:
- `CScriptStorage::namespace_loaded` is a raw, case-sensitive table lookup, so `TB_RF_Receiver_Packages`
  is "not loaded";
- the file-system check is case-insensitive, so the file is found;
- the file is loaded a second time, into a second namespace with its own function objects.

The second copy's file scope runs again, so every global side effect there happens twice. A patch applied to the second copy changes nothing live. Always
reference a mod by its lowercased namespace, including when you hand its field to
`UnregisterScriptCallback`. With a debug flag (`-dbg`), the log prints `* loading script <name>` per
load, so two such lines that differ only in case are the tell.

**Vanilla: a nil global read costs a file-system probe; xrRazom caches absent names, so each name costs one probe until the next level unload.** Every
read of a name that is nil in `_G` goes through `auto_load` (above). The absent-file cache works like
this:
- xrRazom's cache is a set of names, `CScriptEngine::m_no_files` (`script_engine.h`). `add_no_file`
  fills it. `CScriptEngine::unload` clears it; `CAI_Space::unload` calls that at level unload.
- Vanilla cached only the last absent name.
- With the set, a repeated nil read of any name is a set lookup. The first read of a name still
  probes the file registry once.
- A `.script` that appears mid-session stays unseen until the cache clears.

Rule: seed a global that hot code reads with `false` or `{}`, never leave it nil. xrRazom seeds its
context globals in
`xrRazom/gamedata/scripts/xrr_core.script`, and `xrr_session_cleanup` empties its tables instead of
setting them to nil.

**Vanilla: a global meant for other scripts must be written as `_G.<name>`.** A bare `Name = v` writes
into the writer's module table. A reader in another file resolves `Name` through its own environment
to `_G.Name`, which never changed. A bare write is fine only when every reader is in the same file.
xrRazom: `_G.XrrSessionActive` and its sibling session globals are seeded in `xrr_core.script` with
the prefix.

**xrRazom: a Lua function that C++ calls must be exported to `_G`.** C++ finds a Lua function with
`lua_getglobal`, which reads `_G` (`xrr_lua_call_safe` and its siblings in `core/xrr_lua_call.h`). So:
1. The function is defined in its module as usual.
2. A block at the bottom of the file exports it: `_G.OnConnected = OnConnected`
   (`xrRazom/gamedata/scripts/xrr_net_client.script`, `xrr_net_server.script`).
3. The exported function keeps its module environment, so it can still call that module's unexported
   helpers.

`xrr_lua_call_safe` returns false without logging when the global is missing, so a forgotten export
is a silent no-op. A bare cross-file reference fails just as silently: in
`RegisterScriptCallback(name, Foo)`, where `Foo` lives in another module, the call passes nil. To
confirm a missing export, log `tostring(Foo)` in the defining file and in the consuming one. The
defining file prints a function; the consuming one prints nil. C++ can also reach an unexported
function in two steps, `lua_getglobal(L, "<module>")` and
then `lua_getfield(L, -1, "Foo")`; xrRazom exports instead.

**Vanilla: when two scripts export the same `_G` name, the one that runs later wins.** xrRazom keeps
each C++-called name in one file: only `xrr_net_server.script` exports `OnPlayerConnected`.

## Rewriting a script at load

A wrap replaces a module field. It cannot reach a file-local variable (a state table, a cache, a flag),
a `local function`, or a literal inside a function body. Two load-time source rewrites cover those.

Try the cheap route first: a `local function` often only calls a module function, and that callee can
be wrapped. For example, `actor_effects.script`'s local `actor_on_item_use` only calls the module field
`play_item_fx`.

**Vanilla (upstream modded exes): the unlocalizer turns named `local`s into module fields.**
`CScriptStorage::do_file` (`script_storage.cpp`) does this:
1. On the first script load of a VM build, it reads every `$game_config$\unlocalizers\*.ltx`. Packed
   and loose config files both count; only the folder root is listed (`FS_RootOnly`), so a file in a
   subfolder is ignored. `CScriptEngine::init` clears the list, so it is rebuilt per VM.
2. Each section names a script namespace (compared lowercased); each line in the section names one
   variable.
3. When that script loads, every line that starts with `local` in column 0 and declares a listed name
   loses its `local`:
   - `local function f(` becomes `function f(`;
   - `local x = v` becomes `x = v`, and a bare `local x` becomes `x = nil`;
   - in `local a, b = …`, one listed name unlocalizes the whole line.
4. Lines are rewritten in place, so line numbers in stack traces stay valid.

An indented `local` is left alone. On a line with several `local` statements (`local a=1;local b=2`),
only the first statement's names can match: the line is split at its first `=`, and only the leading
`local` is stripped. A one-line `local function f(x) … end` whose body holds another `(` cannot match
either: the name is taken up to the line's last `(` (`script_storage.cpp` `do_file`). Sections merge across
files: the first file to name a section creates its list, and later files add to it. So an xrRazom file
can extend a section that an upstream file already declares. The upstream files are in repo-root
`gamedata/configs/unlocalizers/`; xrRazom's are in `xrRazom/gamedata/configs/unlocalizers/` (for
example `unlocalizer_xrr_radio.ltx` promotes `ui_pda_radio_tab`'s radio clock).

**xrRazom: exact-string rewrites change a literal the code cannot rebind.** The use case is a mod's
literal player test such as `id() == 0`. xrRazom can point `db.actor` at a peer for the length of one
callback, but a literal 0 stays 0 (`xrRazom/gamedata/configs/xrr_rewrites/xrr_silent_kills.ltx`).

`core/xrr_script_rewrite.cpp` reads `$game_config$\xrr_rewrites\*.ltx`. Each section names a script
namespace or a `require` module name and holds quoted `from_N` / `to_N` pairs. The rewrite reaches a
file by one of two paths:
- A `.script` file: `do_file` calls `xrr_rewrite_script_source` after the unlocalizer.
- A `require`d module: a loader that `xrr_install_lua_rewrite_searcher` puts second in
  `package.loaders`.

The rules:
- Each `from` must occur exactly once in the file. A miss or a second match logs
  `[xrRazom][rewrite] INSTALL FAILED`, and the whole file then loads untouched.
- A `to` may not contain a newline, so line numbers stay valid. An empty or multi-line pair drops its
  whole section.
- The rewrite files are folded into the HELLO config fingerprint (`xrr_rewrite_files_fingerprint`), the
  CRC the host compares against each peer's at the handshake. So host and peer must carry the same set.

## luabind binding rules

**Vanilla: shipping builds never type-check a single-overload binding.** `config.hpp` defines
`LUABIND_NO_ERROR_CHECKING` for every build without `LUA_DEBUG`. With it, both dispatchers call the
only overload without matching its arguments: `class_rep.cpp` for methods (anything bound with
`.def`), `function.cpp` for free functions. So a wrong-typed argument raises no "no match for function
call" error. The argument reaches the converter, which converts it anyway.

**Vanilla: nil or false reaches a `const char*` parameter as NULL.** The string converter is
`lua_tostring` (`detail/policy.hpp`), which returns NULL for anything that is not a string or a
number. The string matcher would reject nil, but a single-overload binding never consults it (above).
So engine code that assumes a string gets a NULL pointer when the Lua side yields nil or false: a Lua
path that returns nothing, or vanilla's `db.actor and functor(...)` when that expression yields false.
Example, with a task functor (the Lua function a
task calls for its title, description or target):
1. The title functor returns nil.
2. `CGameTask::SetTitle_script` (`GameTask.h`) stores a null `shared_str` (the engine's interned
   string type).
3. `CGameTaskManager::RPC_UpdateTaskName` (`GametaskManager.cpp`, the Discord presence update) later
   passes it through `CStringTable::translate`, which returns an unknown id unchanged, to `xr_ToUTF8`
   (`x_ray.cpp`). That calls `strlen` with no null check and crashes with no FATAL block (the engine's
   crash report in the log) and an empty stack.

Guard the value at its Lua source. A crash inside an engine string routine may mean Lua passed nothing
at all. xrRazom's task functor wrapper never returns nil or false for a title or description; it falls
back to a placeholder string (`xrRazom/gamedata/scripts/xrr_patch_task_guards.script`).

The same call has a second trap: `RPC_UpdateTaskName` passes the converted title to `snprintf` as the
format string, with no arguments, so a `%` in a translated title is read as a conversion (`%s` reads a
missing argument, `%%` collapses). Discord presence is on by default (`rsDiscord`, set in
`console_commands.cpp`), so both traps run in solo too. Keep `%` out of task titles a functor builds.
The other Discord fields in `Actor.cpp` use the same shape, but with engine-chosen string ids. A fix
belongs in `xr_ToUTF8` and its callers together.

**Vanilla: nil matches an integer or bool parameter as 0 or false.** The `PRIMITIVE_MATCHER`s for
integers and `bool` in `detail/policy.hpp` score nil as an exact match, and their converters return 0
or false. A `luabind::object` parameter scores far worse. So when overloads compete, nil picks the
integer one:
- `level.object_by_id` has `u16`, no-argument and `luabind::object` overloads (`level_script.cpp`).
- `level.object_by_id(nil)` therefore calls `get_object_by_id(u16 0)` and returns **the actor** (id 0).
- The `object_by_id(nil) called!` warning sits in the other two overloads, so nothing is logged.

A mod body fed a nil id acts on the actor. On a peer, one such mod opened a loot window on the
player's own inventory. Guard ids at the Lua source, and never read "no nil warning in the log" as
"the id was not
nil".

**Vanilla: luabind converts a `u64` through a double.** The `unsigned long long` converter in
`detail/policy.hpp` uses `lua_pushnumber` / `lua_tonumber`. A double holds 53 bits exactly, and a
Steam ID needs about 57, so a round trip silently changes its low bits and later lookups miss.
xrRazom passes every `u64` as a decimal string (`core/xrr_lua_call.h`):
1. C++ pushing to Lua directly (RPC handlers): `xrr_lua_push_u64_str(L, v)`.
2. Lua passing into a binding: the binding takes a `pcstr` and parses it with `xrr_str_to_u64`.
3. A binding returning one: it formats into a function-static `char buf[32]` and returns `const char*`;
   luabind copies it into a Lua string before the buffer can be reused (`net/xrr_net_script.cpp`).

Never bind a netid as a double or push it with `lua_pushnumber`.

**Vanilla: every C++ pointer luabind returns is a new userdata.** A userdata is a Lua value that wraps
a C++ object. luabind's pointer converter (`detail/policy.hpp`) calls `lua_newuserdata` and
`lua_setmetatable` for each returned pointer and keeps no identity cache. So an accessor such as
`XrrNet()` allocates garbage on every call.

xrRazom caches each accessor once per VM. `xrr_core.script` calls each of the seven accessors
(`XrrNet`, `XrrPlayers`, `XrrMirrors`, `XrrAlife`, `XrrWorld`, `XrrMcm`, `XrrPda`) once at VM load. It
then rebinds the global to a Lua closure that returns that one userdata. The C++ objects behind the
accessors live for the whole process, so the cache is sound. Consequences:
- Call sites need no `local P = XrrPlayers()` module cache; do not add one.
- The closure keeps a LuaJIT (the engine's Lua implementation) trace compiled. A call to a C function
  would abort the trace.
- Each method call on the userdata still crosses luabind.

**xrRazom: the session role is five plain globals.** `XrrSessionActive`, `XrrHosting`,
`XrrPeerCount`, `XrrPeering` and `XrrOwnsWorld` cost no binding call to read. `xrr_core.script`
seeds them at VM load (`XrrPeering` from `XrrNet():IsPeering()`), and
`XrrNetManager::sync_lua_session_flags` (`net/xrr_net_manager.cpp`) rewrites them when they change.
`XrrPeering` is `XrrNetManager::is_peering`: in a session and not the host, or `xrr_peer_world()`,
so it stays true from the peer's a-life load until `end_objects`, past a lost link.
`XrrIsConnected()` and `XrrWillHost()` remain functions and make a luabind call each; the
deprecated `XrrIsHosted`, `XrrIsHost` and `XrrIsClient` are for third-party mods only.

**Vanilla: every engine userdata shares one metatable.** The `class_rep` constructor
(`luabind/src/class_rep.cpp`) gives every C++ class the registry's single `cpp_instance` metatable;
Lua-side classes (`class "foo"`) share another one, `lua_instance`. So
`getmetatable(v) == getmetatable(game.CTime())` is true for a `game_object`, a `vector`, an
`ini_file` or any other engine userdata. To identify a bound class in C++, use
`luabind::detail::is_class_object(L, idx)` and compare `rep->crep()->name()` with the bound name
(xrRazom: `sync/xrr_pstor_serialize.cpp` tests for `"CTime"`). `luabind::object_cast_nothrow<T*>`
also works, but builds a `luabind::object` per call. In Lua, test for a method the class has
(`v.get ~= nil`) instead.

**Vanilla: a Lua subclass copies its base class's members when it is defined.** `class "sub" (base)`
copies the base's member table into the subclass's own table (`copy_member_table` in
`luabind/src/create_class.cpp`). A method call on an instance then looks in the instance's table and
then in its own class's table (`class_rep::lua_class_gettable`), never in the base's. So:
- Replacing `base.method` after the subclass was defined does not reach subclass instances. Mod
  classes are defined at script load, before any `apply()`, so this is the normal case for a patch.
- An explicit super-call, `base.method(self)`, reads the base table at call time and does see the
  wrap.
- Replacing a method that the class itself defines is safe.

Example: wrapping `bind_hf_base.hf_binder_wrapper.pickup` never ran for `placeable_light_wrapper`
instances, which are a subclass. Wrap the entry sites (UI button methods, module functions) or each
concrete class's own table.

**Vanilla: a bound C++ method has two entries, and the class-table one reaches only a virtual with a
default.** `class_rep::register_methods` (`luabind/src/class_rep.cpp`) puts each method in the
class's member table, read by `obj:name(...)`, and in its default table, read by
`class_name.name(obj, ...)` (`class_rep::static_class_gettable`); the second closure has
`force_static_call` set. `class_rep::function_dispatcher` then runs the chosen overload's static
default, or raises `pure virtual function called` when it has none (`overload_rep::has_static`). Only
a `.def` given a default implementation sets one (`class_::virtual_def`, `class.hpp`): the
`DEFINE_LUABIND_VIRTUAL_FUNCTION*` macros (`script_export_macroses.h`), such as the getters
`can_switch_online()` / `can_switch_offline()` from `luabind_virtual_alife`
(`xrServer_script_macroses.h`). A member pointer or free function bound with a plain `.def` has none,
so `cse_alife_object.can_switch_offline(se, true)` raises the error. In a Lua subclass,
`cse_base.method(self, ...)` therefore works for those virtuals and not for plain binds.
`class_rep::add_base_class` imports a C++ base's methods into each derived class, and a Lua class
copies its base's member and default tables (`create_class`), so a plain bind on `cse_alife_object`
is on every se class, with the same class-table limit.

**Vanilla: on a Lua class, a Lua function hides every C++ overload of its name.** Defining
`function cls:name` overwrites the copied entry in both tables (`class_rep::lua_settable_dispatcher`),
and `lua_class_gettable` returns it whatever the argument count. Only with no Lua function of that
name does `obj:name(...)` reach the dispatcher, which picks the C++ overload by its arguments:
`se:can_switch_offline(true)` on an actor record (`se_actor` defines neither) reaches the setter, and
`se:kill()` on an `se_stalker` reaches the C++ `kill`. So a Lua getter also shadows a C++ setter of
the same name:
- `se_stalker`, `se_monster`, `sim_squad_scripted`, `se_artefact`, `se_car` and the companion
  `se_projector` / `se_stmgun` define both `can_switch_online` and `can_switch_offline`;
  `se:can_switch_offline(true)` on them runs the Lua getter and never the setter †.
- `se_heli`, `se_invbox` and the other `se_item.script` classes define `can_switch_online` only.

## Callbacks and registries

**Vanilla: the live callback registry is `axr_main`.** `RegisterScriptCallback`,
`UnregisterScriptCallback` and `SendScriptCallback` are thin wrappers over `axr_main.callback_set`,
`callback_unset` and `make_callback` (`axr_main.script`). The companion `_g_patches.script` redefines
`RegisterScriptCallback` to pass extra arguments through, and adds `RegisterScriptCallbackPre` /
`RegisterScriptCallbackPost`. `dynamic_callbacks.lua` defines the same names, but it loads only under
`lua_debug 1` (`CScriptStorage::reinit`, see
[the script VM](#the-script-vm-and-its-lifetime)), and `_g.script` then replaces them. So
`dynamic_callbacks.lua` is never the live registry.

**Vanilla: a callback name must be added before anyone registers for it.** `AddScriptCallback(name)`
(`_g.script`) is `axr_main.callback_add`, which only creates the name's handler table (and logs
`already exists!` on a repeat). A `RegisterScriptCallback` for a name not yet added logs
`callback %s doesn't exist!` and is dropped. File scope is the safe place, since every file scope runs
before any `on_game_start`. xrRazom adds its own names there: `xrr_callbacks.script` (the
`avatar_on_*` footstep, jump, land, vehicle and weapon-fired callbacks, `xrr_on_item_data_applied`), `xrr_net_server.script`
(`xrr_on_peer_item_before_pickup`, `xrr_on_peer_item_take` / `_drop`, `xrr_on_peer_new_character`), `xrr_patch_weather.script`
(`xrr_on_time_advanced`) and `xrr_wounded.script` (`xrr_on_actor_revived`).

**Vanilla (modded exes): handlers run in a fixed order, not hash order.** This is the companion
`axr_main.script`; base 1.5.3's `make_callback` walks `pairs`. The companion `make_callback` walks a
callback's handlers sorted by a numeric priority that `callback_set` assigns:
1. Tier first: `CALLBACKS_PRE`, then `CALLBACKS_NORMAL` (the default), then `CALLBACKS_POST`.
2. Inside a tier, any `before` / `after` constraints given at registration.
3. Otherwise, registration order: each new registration takes the next index for that callback name.

Most registrations happen in `on_game_start`, which runs in script-name order (see
[the two-pass loader](#monkey-patching-and-capture-timing)). So `warfare` and `ish_*` handlers run
before `xrr_*` ones.

Re-registering a function that is still registered keeps its place. Unregistering it and registering
it again gives it a new index, so it then runs last in its tier. The registry tables are file-locals of
`axr_main.script`, so that unregister-and-register round trip is the only way another script can move
a handler.

**Vanilla: the registry keys on the function value, so rebinding the module field does nothing.**
`callback_set` stores `intercepts[name][func]`. After `RegisterScriptCallback(name, mod.handler)`:
- `mod.handler = NOP` rebinds the field, but the registry still holds the original function, which
  keeps running.
- It also breaks the matching `UnregisterScriptCallback(name, mod.handler)`, which now passes `NOP`
  and removes nothing. The original stays registered for the rest of the VM's life.

Rule: never NOP a module field after its function was registered. Two routes work instead:
- Unregister the registered function. xrRazom's `unregister_cb(name, tbl, field)`, at the top of
  `xrRazom/gamedata/scripts/xrr_patch_client.script`, unregisters whatever function the field holds
  now. The five warfare callbacks go through it.
- Register a second handler and make the mod's own body inert in your role
  (`xrr_patch_glowstick.script` does this for a mod's `on_key_press`).

Two cases `unregister_cb` cannot handle:
- **A `local function` handler.** The module has no field for it, so there is nothing to unregister.
  Assigning a field of that name creates a value nobody reads. Examples: `bind_anomaly_field.script`'s
  `load_state` and `pda.script`'s `npc_on_net_spawn`. Suppress such a handler by wrapping the module
  functions it calls.
- **A module's `on_game_start`.** `X.on_game_start = NOP` from `xrr_callbacks.on_game_start` is too late
  for every module whose file name sorts earlier, because `axr_main` has already called that module's
  `on_game_start`.

**Vanilla: `make_callback` has no `pcall` and no veto.** It calls every handler directly and ignores
return values. So:
- One handler that throws aborts the rest of that dispatch.
- No handler can stop the chain, and none can read the chain's verdict, except through a shared
  argument (a `flags` table) that every handler writes.

**Vanilla: `actor_on_first_update` fires once, even if it throws.** The actor's binder is the Lua
object the engine attaches to the actor to deliver its engine callbacks. The sequence:
1. `actor_binder:update` (`bind_stalker.script`) clears the `bCheckStart` flag.
2. It then calls `bind_stalker_ext.actor_on_first_update`, which sends the callback.

A throwing handler therefore cancels the remaining first-update handlers for good. A backstop must
wrap the module function `bind_stalker_ext.actor_on_first_update` and do its
work in the same tick.

**xrRazom: in a session, each first-update handler runs in its own `pcall`.** On a peer, a mod's
`actor_on_first_update` often throws on a refused `alife():create`, which would starve every
handler registered after it. `axr_main`'s registry tables are file-locals, so the wrap goes on at
registration. `xrr_callbacks.script` replaces `axr_main.callback_set` / `callback_unset` at file
scope: for `actor_on_first_update` it registers a `pcall` wrapper of each function (and maps
`before` / `after` constraints to those wrappers). Every file scope runs before any
`on_game_start`, so the wrap covers every `on_game_start` registration. One made at the file scope of a script
loaded before `xrr_callbacks.script` is not wrapped; none is known for this callback (GAMMA not searched). Out of a session the
wrapper calls the raw function. A caught error logs `actor_on_first_update callback isolated:`.
Userdata registrants are not wrapped.

**Vanilla: time events store the function value when they are created.** The live
`CreateTimeEvent(ev_id, act_id, delay_s, f, ...)` is the companion one (`_g_patches.script`):
- `delay_s` is the first delay in seconds of real time (`time_global() + delay*1000`).
  `ProcessEventQueue` pushes every pending timer back by the frame time while `sleep_active` is set, so
  sleeping pauses it. A delay of 0 fires on the next frame, never the same one.
- The event is removed only when `f` returns exactly `true`; any other return runs it again on the next
  frame. `ResetTimeEvent` re-arms one from now; `RemoveTimeEvent` drops it.
- A second `CreateTimeEvent` with the same `ev_id` / `act_id` while one is pending is ignored.
- `f` and the arguments are stored at the call. A wrap of `mod.fn` therefore reaches a time event only
  if the `CreateTimeEvent` call runs after the wrap and names `fn` then.
- The queue (`ev_queue`) is a file-local, so a pending event dies with the VM: a save load or a level
  change drops it without running it (`_g_patches.script`'s `ProcessEventQueueState` would save it,
  but its calls in `alife_storage_manager.script` are commented out). State that must outlive the event
  belongs in the save.

This is the registry's rule again: whether a wrap is seen depends on when the code reads `mod.fn`,
not on which API stores it.

**Vanilla: an ltx functor name is resolved at each call.** An item's `useN_action_functor = mod.fn` is
looked up by name on every use: `UIInventory:Action_Custom` (`ui_inventory.script`) indexes
`_G[mod][fn]` (the engine's own actor menu, `CUIActorMenu::ProcessPropertiesBoxClicked` in
`UIActorMenuInventory.cpp`, does the same through `CScriptEngine::functor`). Replacing `mod.fn` is seen
on the next use. Registrations that take a function instead hold its value: `RegisterScriptCallback`
(above), and GAMMA's `custom_functor_autoinject.add_functor`, which stores the functions per slot. A
wrap reaches those only when it re-registers; calling `add_functor` again with the same name replaces
the stored functions (xrRazom: `xrr_patch_mags_redux.script`) †.

**Vanilla (modded exes): `lua_use_functor_cache` turns `CScriptEngine::functor` into a by-value
lookup.** With the option on (default off, `script_storage.cpp`) and the boot complete, the engine
caches each resolved dotted name until the next VM build (`invalidate_functor_cache` in
`CScriptEngine::init`), so a wrap installed after a name's first C++ call is not seen from C++. This
holds for every `CScriptEngine::functor` caller, not only ltx functors. Wraps installed in `apply()`
precede every lookup of that VM, including xrRazom's own `CScriptEngine::functor` calls
(`raise_before_hit` in `net/xrr_rpc_npc_hit.cpp` resolves the before-hit dispatchers that way; the
`core/xrr_lua_call.h` helpers use `lua_getglobal` and are not cached), so only a wrap installed later
(from a time event, `actor_on_first_update`, a lazy patch) is exposed †.

**Vanilla: callers pass more arguments than a functor's usual signature.** For example
`tasks_multifetch.script` calls `task_functor.multifetch_task_descr_functor` with a fifth argument. A
wrapper must forward `...` (xrRazom: `xrr_patch_task_guards.script`).

**Vanilla: a callback set from inside a coroutine runs on that coroutine's thread.** A luabind
`functor` keeps the `lua_State* L_` it was built from and calls through `lua_state()`
(`src/3rd party/luabind/functor.hpp`). Script code run from a coroutine that sets an engine-held
callback (an object `set_callback`, an `xr_logic` scheme reset such as a door switching section)
therefore leaves one bound to that thread. If the engine fires it while the coroutine is suspended,
the coroutine's stack is corrupted: a later resume fails with `cannot resume dead coroutine`. After
the coroutine has finished the call runs safely †. xrRazom: the scripted-test runner
(`tools/xrr_test/modxml_xrr_test.script`, `run_test`) gives each test body a thread of its own for this
reason.

**Vanilla: `time_global()` stands still at the main menu.** `CMainMenu::Activate` (`MainMenu.cpp`)
pauses the device with its timers (`Device.Pause(TRUE, TRUE, FALSE, "mm_activate2")`) in single
play, so a menu-time wait measured with `time_global()` never ends. `time_continual()` keeps running.
xrRazom: the scripted-test runner's menu reconnect (`menu_tick`) counts with `time_continual()`.

## Monkey-patching and capture timing

A monkey-patch replaces another script's function or method at runtime with a wrapper that usually
calls the original. xrRazom's live in `xrRazom/gamedata/scripts/xrr_patch_*.script`; most install from an
`apply()` that `xrr_callbacks.on_game_start` calls.

**Vanilla: `axr_main.on_game_start` loads every script before it starts any.** It works in two passes:
1. It lists the `*.script` files in `$game_scripts$` (root only) in name order (the engine's file list is a set sorted by name, `file_pred` in `LocatorAPI.h`), with lowercased
   names, skipping a short ignore list (the registrators, `axr_main` itself, …).
2. Pass 1 indexes `_G[<name>]` for each file. That auto-loads the file, so its whole body runs, and
   keeps the names whose module has an `on_game_start`.
3. Pass 2 calls those `on_game_start` functions in the same order.

So when any `on_game_start` runs, every script's file scope has already run.

**xrRazom: capture a patch's original inside `apply()`, never at file scope.** A file-scope
`local _orig = mod.Class.method` runs in pass 1. At that point only the files that sort before `xrr_*`
have run, so the capture holds the method as those files left it. Mods conventionally patch from
`zz*` / `zzz*` files, which sort after `xrr_*`, so a file-scope capture misses their replacements.
Inside `apply()` (pass 2) every file-scope replacement is in place. The shape:
1. Declare the local without a value at file scope, so the wrapper closures see it.
2. Assign it at the top of `apply()`.

`xrr_patch_client.script`'s `_old_item_parts_evaluate` is an example.

The miss can be total. GAMMA (the large Anomaly mod pack xrRazom supports) sometimes ships the patched
method in its base script as an empty stub: Serious Workshop optimization's `ui_workshop.script` has
`UIWorkshopCraft:Craft` with only a `--MONKEY PATCHED` comment in its body. A capture of that stub
delegates to nothing, with no error and no log line. The tell is a split by role:
- On the host or in solo, the feature silently does nothing.
- On the peer it works, because the peer path runs xrRazom's own code and never calls the original.

**xrRazom: a wrapper that computes its own answer instead of calling its captured original also drops
every wrap installed before the capture.** Suppressing in a role (`NOP`, `RETURN_*`, an
empty body) is the sanctioned shape; a substitute body is the defect class.

**Vanilla: a class is a field of its module.** `class "heli_combat"` in `heli_combat.script` is
`heli_combat.heli_combat`, and its methods live there: wrap `heli_combat.heli_combat.is_enemy`.
Assigning `heli_combat.is_enemy` only creates a module field that nothing reads.
`xrr_patch_common.script` logs when a class or method it expects is missing, so a renamed class shows
up in the log.

**Vanilla: the actor binder copies module functions when the actor spawns, so wrap them in
`apply()`.** At the actor's `net_Spawn`, `actor_binder:reinit` (`bind_stalker.script`) copies module
functions such as `bind_stalker_ext.actor_item_to_slot` into its engine callback table by value.
`apply()` runs earlier, inside the `CALifeSimulator` constructor, so a wrap installed there is the
value `reinit` copies. Replacing a
method on the already-bound `bind_stalker.actor_binder` class was observed not to reach the live
binder; the cause is not pinned. Wrap the plain module function the binder calls instead.

## Engine lifecycle points seen from Lua

**xrRazom: `XrrHosting` is false through `on_game_start` on the host's first world entry.**
`XrrHosting` is `XrrNetManager::is_listening`, so it is true on a host with no peers connected, and
false in solo play and on a peer. The host's listen socket opens late:
1. `on_game_start` runs at VM build, during the level load.
2. The socket opens in `XrrNetManager::maybe_host_auto_start` (`net/xrr_net_manager.cpp`), which
   `XrrNetManager::update` calls from `CLevel::OnFrame`. It waits for `xrr_world_ready()` (a ready
   level and a local actor not being destroyed) and an unpaused device, and never runs on `fake_start`
   (the placeholder level a boot can pass through) †.
3. The socket then stays open across level changes: only `XrrNetManager::end_session` closes it. So
   on later world entries `XrrHosting` is already true at `on_game_start`.

So an install-time `if not XrrHosting then return end` skips the first world entry and installs on
the later ones. The host's behaviour then depends on whether the player has changed level since
loading. Instead:
- Gate host behaviour at call time, inside the wrapper: `xrr_wrap_host(owner, key, fn)` and
  `xrr_wrap_session` (`xrr_core.script`) run `fn(orig, ...)` while the role holds and the original
  otherwise, reading the role on every call.
- For a decision that must be made at install time, use `XrrWillHost()` (`XrrNetManager::will_host`:
  listening already, or the host-session setting says this process will host).

The peer has no such gap. It connects at the main menu, so `XrrPeering` is already true at
`on_game_start`, and `xrr_callbacks.on_game_start` gates `xrr_patch_client.apply()` on it. A peer VM
stays a peer VM until it unloads, so peer-only behaviour is installed under `if XrrPeering then` at
`on_game_start` and needs no call-time test.

**Vanilla: `level.present()` is true during a boot, before any world exists.** `level.present()` tests
`g_pGameLevel` (`level_script.cpp`), which the `IGame_Level` constructor sets. That is before the
server connects, before a-life exists and before there is an actor. That early truth opens a window on
an xrRazom peer:
1. The peer's boot pauses on the loading screen until the host's join data arrives (the boot hold,
   `net/xrr_net_level_change.cpp`).
2. While it waits, the peer dispatches join-flow messages, the ones allowed before a world exists
   (`XrrNetManager::pump_join_flow`).
3. A handler run from that pump sees a "present" level with no world behind it.

The in-game test on such a path is `XrrNetManager::is_game_loaded()`, not `level.present()`:
- C++ makes the LOAD_LEVEL decision with `is_game_loaded()` (`handle_load_level`,
  `net/xrr_rpc_join.cpp`). Lua gets only `xrr_change_level`, on the cross-level branch.
- Lua reads the same state with `XrrNet():IsGameLoaded()` (the `ChangeLevel` guard in
  `xrr_patch_common.script`) and never writes it: C++ raises it behind the scheduler pass that runs the
  actor binder's first update, so it is still false inside `actor_on_first_update`.
- A Lua hook that C++ may call from the pump checks `alife()` before touching the world
  (`xrr_release_level_shadows` in `xrr_net_client.script`).

**Vanilla: `actor_item_to_slot` fires for every slotted item as it spawns.** It is not only a reaction
to a player's move. During the level load:
1. `CInventory::Take` (`Inventory.cpp`) reads the item's `m_ItemCurrPlace.slot_id`, taken from its
   server entity (the a-life record, or CSE, behind the live object), and calls `CInventory::Slot`.
2. `Slot` ends in `CInventoryOwner::OnItemSlot` (`InventoryOwner.cpp`), which fires the engine
   callback `GameObject::eItemToSlot`.
3. The actor binder routes it to `bind_stalker_ext.actor_item_to_slot`, which sends the script
   callback `actor_item_to_slot`.

The binder wires its callback table in `actor_binder:reinit`, at the actor's `net_Spawn`, before its
inventory children spawn. So the callback is live for the whole spawn wave, before the actor's first
update. A mod that answers it reads its own state at that moment.

**xrRazom: peer-side actor state that a spawning inventory can trigger must already be in place at
world creation.** The seam is `xrr_apply_world_create`, through `xrr_apply_join_world`
in `CLevel::xrr_net_start_world` (`Level_start.cpp`), before `Server->SLS_Default`. It also applies the peer's m_data (the save-game
table vanilla scripts keep their state in) through `XrrPendingRestore::inject_at_world_create`.
Example: a weapon-inspection mod arms off this callback and keeps an "already seen" state. If that
state arrives any later, the mod replays its animation on every join.

## Busy hands: a fault that deletes a binder

**Vanilla (modded exes): "busy hands" is an object whose Lua binder the engine has deleted.** The
mechanism has three parts:
- Shipping builds compile without `/EH` (`ExceptionHandling` is false in `xrGame.vcxproj` and
  `luabind.vcxproj`, and `xrCore.h` refuses `_CPPUNWIND` outside debug). Without it, MSVC's
  `catch (...)` also catches structured exceptions such as an access violation, and runs no
  destructors.
- LuaJIT's Win64 handler lets access violations through its own pcall frames, unwinding them on the
  way (`lj_err_unwind_win64`, `lj_err.c`).
- So a fault inside a binder's Lua call lands in the `CScriptBinder` method that made the call
  (`script_binder.cpp`). `reinit`, `reload`, `net_Spawn`, `net_Destroy` and `shedule_Update` all
  catch it with `clear()`, which deletes the Lua binder object (`m_object`) and logs nothing. So do `save`,
  `load`, `net_SaveRelevant` and `net_Relcase`.

For the actor, that stops `actor_binder:update`, and with it `actor_on_update` and everything it
drives. The visible symptom is the hidden hands that never come back.

**Vanilla (modded exes): the usual trigger is a `SAFE_WRAP` method called on a destroyed object.**
`script_game_object_script2.cpp` binds `clsid`, `section`, `name`, `parent`, `condition` and others
through `SAFE_WRAP`. A call on a destroyed object runs this sequence:
1. `SafeWrapBase::execute` (`script_game_object.h`) tests `CScriptGameObject::is_valid`. Under
   `lua_busy_hands_debug` (on by default, `console_commands.cpp`) a failed test logs
   `[BusyHandsDebug] Error: Accessing destroyed object`.
2. It then calls `CScriptEngine::lua_error_not_crash` (`script_engine.cpp`), which logs
   `[BusyHandsDebug] Runtime Error` with the Lua stack and calls `_G.COnLuaBindFatalError`
   (`callbacks_gameobject.script`).
3. That function acts only once per VM, and not without `db.actor` or in the main menu. It sends `on_luabind_fatal_error`, runs
   `save <user> - tempsave` on the spot, still inside the faulting call, and opens a popup whose Yes
   loads that save.
4. `execute` calls the method anyway. `CScriptGameObject::object()` returns a null-backed reference
   for a dead object, so the call faults.
5. luabind's dispatcher catches the fault (`class_rep.cpp`, the `LUABIND_NO_EXCEPTIONS` branch),
   calls `lua_error_not_crash` again, and retries the call outside its `try`.
6. The retry runs steps 1 and 4 again. This time the fault reaches `CScriptBinder`.

So one call logs `Error`, `Runtime Error`, the tempsave lines, `Runtime Error`, `Error` and
`Runtime Error`. Every script-log line here, the Lua stacks and `cannot access class member` included, goes
through `CScriptStorage::vscript_log` (`script_storage.cpp`), which prints only with `-dbg`, `-dbgdev`,
`-dbgact` or `-dbgbullet` (`Core.isDebug()`); without one, only the raw `you are trying to use a destroyed
object` line, the tempsave lines and the popup remain, and the others' absence from a log proves nothing. If a binder's update made the call, it never repeats, because its caller is gone.
Methods bound without `SAFE_WRAP` (`id`, `position`, …) never fault on a dead object. They read
`object()`'s dummy, log `cannot access class member` and return a default (`BIND_FUNCTION10`,
`script_bind_macroses.h`).

**Vanilla: the binder's own teardown is lost with it.** `CScriptBinder::net_Destroy` calls the Lua
`net_destroy` only `if (m_object)`. With the actor's binder gone, `actor_binder:net_destroy`
(`bind_stalker.script`) never runs at the next world exit. That skips:
- the surge, psi-storm and weather managers' `finalize`;
- the `actor_on_net_destroy` callback;
- `db.del_actor()`.

So `db.actor` keeps the actor's userdata, even though `CGameObject::net_Destroy` has cleared
`m_spawned` and deleted the `CScriptGameObject` it points to (`xr_delete(m_lua_game_object)`).
Every later read goes through freed memory:
- `CGameObject::lua_game_object` logs `you are trying to use a destroyed object [0]`;
- the method logs `cannot access class member` and returns a default.

It survives only while that memory is not reused †.

**Vanilla (GAMMA): the next load floods the log.** In one host log †, accepting the popup's reload
destroyed the level's items while `db.actor` was still the dead actor:
- Each item destroy sends `game_object_on_net_destroy`.
- 468- Inventory Antifreeze registers that callback on every cell container it creates and never
  unregisters it (`demonized_utils_ui_uicellcontainer_optimize_mcm.script`). Its handler removes
  the item's cell.
- The cell's `Update` runs every icon-layer functor (`rax_icon_layers.script`).
- QoL Bundle's `fetch_item_icon` reads `load_var(db.actor, …)` twice per active task. Each read on
  the dead actor logs two stacks.

That log had 33,588 such reads, about 900,000 lines and most of its 112 MB, written during a
7-second load stall. In a normal teardown the same chain runs silently: `db.actor` is either still
live or already cleared by `db.del_actor`, and `fetch_item_icon` returns early on `not db.actor`.

**xrRazom: the binder loss is not xrRazom's, but co-op makes one GAMMA trigger likelier.**
447- FDDA Redone's Haruka-skills patch (`liz_fdda_redone_body_search.script`) works like this:
1. It keeps the NPC from the most recent `death_manager.create_release_item`.
2. At the next loot-window open it runs `haru_skills.scavanger_effect` on that NPC, whichever corpse
   is being looted.
3. If that NPC has gone offline, `ranks.get_obj_rank_name` calls `clsid` on it. The vanilla body
   does this, and so does xrRazom's avatar wrap of it in `xrr_patch_common.script`.

In co-op an NPC that dies near a peer, far from the host, is online only because of the peer, and
goes offline when the peer moves away. Not fixed; tracked on the 447 row of
[SUPPORT_STATUS.md](../gamma/SUPPORT_STATUS.md).

## Vanilla script state traps

**Vanilla: after a save load, `task_manager`'s task objects have no engine task yet.** A task's `t`
field (its engine `CGameTask`) is not saved. It stays nil until `CGeneralTask:check_task`
(`task_objects.script`) rebinds it with `db.actor:get_task(id, true)` on a later update. C++ that needs
the engine task should ask the engine directly: `GameTaskManager().HasGameTask(id, true)`
(`GametaskManager.cpp`; xrRazom: `sync/xrr_join_sync.cpp`, `sync/xrr_map_mark_sync.cpp`).

**Vanilla: an object parked on a timer section has not finished its logic.** In `xr_logic.script`, an
`on_timer` / `on_game_timer` switch fires once enough real or game time has passed since the section
activated (`activation_time` / `activation_game_time`). Until then the object looks settled, but its
next section, and that section's effects, still run later. A check for "has this state machine
finished?" must treat a section with a timer switch as pending.

**Vanilla: a save before a binder's first update poisons its logic.** Normally `save_obj` stores an
object's active section and `load_obj` hands it back as `loaded_active_section`, which `initialize_obj`
activates instead of re-picking from `active`. The restrictor, physic-object,
heli and car binders (`restrictor_binder:update`, `generic_physics_binder:update`, `heli_binder:update`,
`car_binder:update`) call `xr_logic.initialize_obj` on their first update with an actor, not at
`net_spawn` (stalker, monster and trader logic is set at `net_spawn` through
`smart_terrain.setup_gulag_and_logic_on_spawn`). That first update can come a few seconds after the
actor's first update. Until then the object's `db.storage` entry holds only `load_obj`'s `loaded_*`
fields, and `save_obj` writes `section_logic` and `active_section` as `""`. On the next load:
1. `load_obj` reads a blank `section_logic` as nil but a blank `active_section` as the string `"nil"`.
2. `initialize_obj` takes that truthy string as the section to activate and never calls
   `determine_section_to_activate`; `activate_by_section` leaves the object with no active scheme.
3. `configure_schemes` meanwhile stores `section_logic = "logic"`, so the next save writes `"logic"`
   and `""`: the same bytes a one-shot saves after it legitimately switched to `nil`.

xrRazom: `PEER_QUICKSAVE_REQUEST` lets a peer make the host save seconds after a load, so co-op hits the
window. `xrr_patch_logic_heal.script` wraps the module fields `xr_logic.initialize_obj` and `save_obj`
in every role, solo included (every binder calls them through the module at call time):
- It re-derives the first form (`loaded_active_section == "nil"` with `loaded_section_logic` nil).
- It re-derives the second only when the object's logic ini (`spawn_ini`, or the file its
  `[logic] cfg` names) has `[logic] active` and `logic_can_reach_nil` finds no whole-word `nil` in any
  value of any section. That is a text scan, not a condlist walk; an unreadable ini counts as able to
  reach `nil`, so the saved state is honoured.
- A `save_obj` that runs before `initialize_obj` writes the `loaded_*` state instead of blanks
  (`carried_save_obj`).

On replication, `try_apply_logic_section` (`xrr_patch_logic_section.script`) refuses `"nil"` for doors
([world_sync_objects.md](../guides/world_sync_objects.md), "Section replication: `LOGIC_SECTION`").

**Vanilla: `game_relations.reset_all_relations()` corrupts the faction matrix.** It reads
`[communities_relations]` by column index, using `factions_table_all`'s order (`game_relations.script`).
The ltx columns follow a different order (`actor`, `monster`, `trader`, `army_npc`, … in
`game_relations.ltx`), so the function writes values into the wrong faction pairs. xrRazom: the peer
replaces it with a no-op in `xrr_patch_client.apply()`. The host owns the faction matrix and sends it to
the peer (`COMMUNITY_RELATIONS`, a full snapshot or one delta).

## Strings and formatting

**Vanilla: `strformat` is not `string.format`.** `strformat` (`_g.script`) replaces each `%s` with
`tostring` of the next argument, using `gsub`. Every other specifier (`%d`, `%f`, `%g`, `%x`, widths,
precisions) is copied into the output as literal text, with no error:

```lua
strformat("%s=n%.6g", "condition", 0.5)   --> "condition=n%.6g"
```

The failure surfaces far from the call site, for example as an RPC payload that arrives as
`sec|%.4f|%.4f|…` and is refused as malformed on the other machine. One more quirk: when the first
argument is a userdata, every placeholder becomes the text `userdata`.

**Vanilla: `printf` and `printe` substitute `%s` only, too.** They are Lua functions in `_g.script`, not
C++ bindings (`script_engine_script.cpp` binds `log`, not `printf`). Each `%s` becomes `tostring` of its
argument (a vector prints as its components); `%d` and `%.1f` print literally.

For anything but `%s`, use `tostring` (LuaJIT formats a number with `%.14g`, exact enough for world
coordinates and radians) or the real `string.format`. A `%` in a task title is a C++-side trap
instead; see [the `const char*` fact](#luabind-binding-rules).
