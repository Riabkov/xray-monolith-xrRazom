# XML, ltx and ini loading

Engine and vanilla behaviour to know before you edit an XML file with dxml, a string table, an ltx file
with DLTX, or anything that depends on the system ini, in vanilla X-Ray and in xrRazom. It covers which
scripts dxml calls and which file name a callback sees, how string tables merge and how to edit a
windows-1251 one, how DLTX overrides sections, and what happens when `pSettings` is rebuilt mid-level.
Each fact names the file and function it describes, so you can re-check it against the tree.

Labels on each rule:
- **Vanilla** is the engine as merged from upstream (Modded Exes included), the base-game scripts, the
  engine's companion Lua, and GAMMA mods. **Vanilla (Modded Exes)** marks an upstream change that older
  Anomaly engines do not have.
- **xrRazom** is what this repo adds.

The dxml API itself (`on_xml_read`, the `xml_obj` methods, worked examples) is upstream's guide,
[DXML.md](../DXML.md); this doc covers only the engine side and the traps that guide does not.
Script windows, the main menu and fonts: [ui.md](ui.md); the options menu's stores:
[options-store.md](options-store.md). [lua-script-env.md](lua-script-env.md) covers monkey-patching and
script callbacks.
Where files live:
- A bare engine file is in `src/xrGame/`; `ui/` is `src/xrGame/ui/`. `x_ray.cpp` is in `src/xrEngine/`;
  `xrXMLParser.cpp` is in `src/xrXMLParser/`; `Xr_ini.cpp` is in `src/xrCore/`.
- `xrRazom/ui/`, `sync/` and `net/` are under `src/xrGame/xrRazom/`.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua. Repo-root `gamedata/scripts/` is the engine's companion
  Lua (`dxml_core`, `modxml_*`). Any other bare `*.script` is a base-game script.

## Contents

- [dxml and XML loading](#dxml-and-xml-loading) — which scripts dxml calls, the name a callback sees,
  aspect-ratio files, the locale filter, string-table merging, editing a cp1251 string table, the
  cache, the message-box file.
- [ltx and DLTX loading](#ltx-and-dltx-loading) — the DLTX directives, the fatal duplicate, `mod_*`
  files beside a root file, wildcard includes.
- [System ini reloads](#system-ini-reloads) — `pSettings` can be replaced mid-level.

## dxml and XML loading

**Vanilla: `dxml_core` calls the module function `on_xml_read()` only for root-level `modxml_*.script`
files.** It lists `modxml_*.script` in the root of `$game_scripts$` (`FS_RootOnly`), sorts the names,
and calls each module's `on_xml_read()`, which registers the `on_xml_read` callback. Its hard-coded
`force_load` table adds other modules (today only `ui_options_modded_exes`). Any other script can still
call `RegisterScriptCallback("on_xml_read", …)` itself, but it misses every XML file loaded before it
registers.

**Vanilla: a file loaded through `CXml::Load` fires the callback once, with the outer file's name.**
`CXml::Load` (`xrXMLParser.cpp`) works in this order:
1. `correct_file_name` resolves the name. Only `CUIXml` (`ui/xrUIXmlParser.cpp`) changes it, and only
   for `ui\` files: it picks the aspect-ratio variant, described below.
2. That resolved name becomes `m_xml_file_name`.
3. `ParseFile` expands every `#include` textually into one string. Includes under `ui\` are resolved
   for the aspect too.
4. `XMLLuaCallback` (`ScriptXMLInit.cpp`) calls `_G.COnXmlRead` once with the resolved name and the
   expanded string, then reloads the document from the string it gets back.

So an included file never gets a callback of its own: a callback that edits included content must
match the outer file's name. (`dxml_core.openXMLFile`, which a script calls to read a file, also sends
the callback.)

**Vanilla: `ui_core::get_xml_name` (`ui_base.cpp`) picks the aspect variant of a `ui\` file.**
`screenmode()` sorts the screen by width ÷ height: up to about 1.34 (4:3) is mode 0, above 1.8 is
mode 2, and everything between (16:10 and 16:9) is mode 1. For a name given with `.xml`:
- Mode 0 loads `foo.xml`.
- Mode 1 loads `foo_16.xml` when it exists, else `foo.xml`.
- Mode 2 asks for `foo_21.xml`. When that is missing, the `_16` retry builds the malformed `foo.xml_16`,
  which never exists, so mode 2 lands on `foo.xml`.

A name given without `.xml` never finds a `_16` or `_21` variant (the lookup tries `foo_16` without the
extension), so it always loads `foo.xml`.

A callback that matches only one of `ui\foo.xml` and `ui\foo_16.xml` is a silent no-op on the other
aspect. Match both. When the 4:3 file is a one-line `#include` of the `_16` file, as vanilla, MCM and
GAMMA's aspect-ratio mod ship the main menu, the content is identical under both names, so one callback
body works for both. Example: `modxml_xrr_main_menu.script`.

**Vanilla: one message-box file holds every template, so mods that ship it overwrite each other.**
`CUIMessageBox::InitMessageBox` (`ui/UIMessageBox.cpp`) loads every box template from
`message_box.xml` (and its `_16` variant). A mod that ships its own copy replaces every template, and
collides with every other UI mod that does.

**xrRazom: our message boxes live in their own file.** A template named `msg_box_xrr_*` is loaded from
`ui_xrrazom_message_box.xml` (`xrr_message_box_xml_file`, `xrRazom/ui/xrr_message_box_bridge.cpp`);
every other template keeps vanilla's `message_box.xml`. Name a new box `msg_box_xrr_*`. A plain error
box keeps vanilla's `message_box_ok`, so mod packs can restyle it.

**Vanilla: a string-table edit is a no-op outside English and Russian.** `COnXmlRead` skips every
`text\<lang>\` file but `eng` and `rus` ([DXML.md](../DXML.md), Intro). So when the game runs in
Ukrainian, an `on_xml_read` edit to a string table does nothing, except that an edit to an `eng` table still
shows for an id the Ukrainian files lack (the English fallback, below). If such an edit "doesn't
apply", check `[string_table] language` first. Example: the "Modded Exes, <date>" tag on the version
line is `modxml_test.script` appending to `ui_st_game_version`, so it is missing in Ukrainian.

**xrRazom: our version tag is stamped in C++, in every language.** `CStringTable::Init`
(`string_table.cpp`) appends `- xrRazom v<version>` to `ui_st_game_version` and `ls_header`. The
version is `XRR_MOD_VERSION` in `net/xrr_net_handshake.cpp`, build tag included, read through
`xrr_mod_version()`.

**Vanilla: string tables merge into one table per language, and the last file wins.**
`CStringTable::Init` and `Load` (`string_table.cpp`) fill a single `m_StringTable` for the language. A
duplicate id is caught only by a debug-only `VERIFY`, so in a shipping build the file loaded last
silently wins. With `use_english_text_for_missing_translations` set, `eng` loads first, so the
language's own files override it and an id they lack keeps its English text.

**xrRazom: our string tables are windows-1251, and a new string goes into all three locales.** Every
file under `xrRazom/gamedata/configs/text/{eng,rus,ukr}/` declares `encoding="windows-1251"` and has no
BOM. An editor that saves UTF-8 corrupts every non-ASCII byte already in the file: all the
Cyrillic in rus and ukr, and the `•` bullets in `eng/st_items_money.xml`. Such a file is never edited in
place. Add a string this way:
1. Write the new `<string>` block to a UTF-8 scratch file `$scratch`.
2. Splice it into the table `$p` from PowerShell, at an exact line index `$i` (for example
   `$lines.IndexOf('</string_table>')`), reading the table and writing it back in cp1251:
   ```powershell
   $enc   = [Text.Encoding]::GetEncoding(1251)
   $lines = [Collections.Generic.List[string]][IO.File]::ReadAllLines($p, $enc)
   $lines.InsertRange($i, [IO.File]::ReadAllLines($scratch, [Text.Encoding]::UTF8))
   [IO.File]::WriteAllLines($p, $lines, $enc)
   ```
3. Re-parse all three locales and check that their `<string>` counts are equal:
   `$d = New-Object Xml.XmlDocument; $d.Load($p); $d.SelectNodes('//string').Count`. The new text must
   contain no `?` where a letter was.

cp1251 covers Ukrainian і, ї, є and ґ and the em-dash, so nothing needs transliterating. Ukrainian is a
live locale for the tables we ship: the eng/rus-only filter above applies to dxml edits, not to these
files.

**Vanilla: one callback's `flags.cache = true` caches the result for all.** `COnXmlRead` stores the
post-callback string per file name, and later loads of that file return it without running any
callback. This is harmless when every edit is unconditional, because the cached string already holds
them all. An edit that depends on runtime state must leave `cache` false.

## ltx and DLTX loading

**Vanilla (Modded Exes): DLTX edits an ltx file from a mod file instead of replacing it.**
`CInifile::LTXLoad` (`Xr_ini.cpp`) reads these forms:
- `![sec]` overrides an existing section; `@[sec]` does the same but creates the section when it is
  absent; `!![sec]` deletes the section.
- `!key` deletes the section's own key; a key its parent also has then reads as the parent's value
  (`CInifile::MergeSections`). To remove it for good, delete it in the parent or drop the parent.
- `>key = items` adds items to a comma-separated list value; `<key = items` removes them.
- Parents change through the override header: `![sec]:new` adds a parent, `![sec]:!old` removes one
  (`MergeParentSet`).

A plain `[sec]` that repeats a section already loaded is **fatal** (`Duplicate section … wasn't marked
as an override`), so a mod file must use an override form.

**Vanilla (Modded Exes): `mod_<root>_*.ltx` files load only beside a root file.** For a root file,
and only then (`bIsRootFile`), `LTXLoad` lists `mod_<name>_*.ltx` in the same folder and merges them
in. An `#include "…*.ltx"` with a wildcard includes every matching file in that folder.

**Vanilla (Modded Exes): between mod files, the alphabetically last one wins a key.** `LTXLoad` walks them in
`strcmp` order of the file name, at depth −200, −400, …, and `SortAndFilterSection` keeps the lowest depth.
A file's `#include`s get depth + 1, so they lose to the file itself; at equal depth the last line wins.
`>` / `<` edits do not override each other: they all apply, in load order. A `![sec]` on a section that does
not exist is dropped without a word unless `print_dltx_warnings 1` is set; use `@[sec]` for a section an
optional mod may add.

**Vanilla (Modded Exes): a parsed ltx is cached for the process.** With `dltx_use_cache` on (the default)
the `CInifile` file-name constructor returns the post-DLTX result from `CachedData`, keyed by path. Only
`CInifile::save_as` (that path), `reload_system_ini` and setting the variable to 0 drop it, so an ltx edited
on disk, or a new `mod_*` file, is not seen until the game restarts, even across a save load.

## System ini reloads

**Vanilla: `pSettings` can be destroyed and recreated mid-level.** `reload_system_ini()`
(`script_ini_file_script.cpp`, under `INI_FILE_EXTENDED_EXPORTS`) destroys the system ini, `pSettings`,
and builds a new one from `system.ltx`. `_g.script`'s `reload_ini_sys` wraps it and refreshes the Lua
global `ini_sys`. GAMMA's language mods call it from the options menu, mid-level. Consequences:
- A C++ cache over `pSettings` must notice the new instance. xrRazom's `section_traits`
  (`sync/xrr_possession.cpp`) clears itself when the `pSettings` pointer changes. A pointer key is not
  airtight, though: the new instance is allocated right after the old one is freed, so it can land at
  the same address.
- A Lua module that kept `system_ini()` in its own local before the reload still holds the destroyed
  instance. Only the global `ini_sys` is refreshed.
- The HELLO config fingerprint is computed once per process (`xrr_local_config_fingerprint`,
  `net/xrr_net_handshake.cpp`), so it reflects the first `pSettings`, not a reloaded one.
