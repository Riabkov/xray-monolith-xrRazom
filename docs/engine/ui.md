# UI: script windows, inventory, main menu, map spots and fonts

Engine and vanilla behaviour to know before you touch a menu, a script window, the inventory, a map
spot or HUD text, in vanilla X-Ray and in xrRazom. It covers how script windows dispatch their
callbacks and keyboard focus, which code really draws the inventory and trade windows, how the main
menu is built and patched, and how fonts are picked and drawn. Each fact names the file and function it
describes, so you can re-check it against the tree.

Labels on each rule:
- **Vanilla** is the engine as merged from upstream (Modded Exes included), the base-game scripts, the
  engine's companion Lua, and GAMMA mods. **Vanilla (Modded Exes)** marks an upstream change that older
  Anomaly engines do not have.
- **Vanilla, fixed here** is a vanilla bug this repo fixes for everyone, not only in a session.
- **xrRazom** is what this repo adds. **Known defect** is a bug nobody has fixed yet.

How XML and ini files load (dxml, DLTX, string tables) is [config-loading.md](config-loading.md); the
options menu's stores are [options-store.md](options-store.md).
[lua-script-env.md](lua-script-env.md) covers monkey-patching, script callbacks and `printf` formatting.
Where files live:
- A bare engine file is in `src/xrGame/`; `ui/` is `src/xrGame/ui/`. `GameFont.*` is in
  `src/xrEngine/`.
- `xrRazom/ui/`, `core/`, `sync/` and `net/` are under `src/xrGame/xrRazom/`.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua. Repo-root `gamedata/scripts/` is the engine's companion
  Lua (`dxml_core`, `options_builder`, `modxml_*`). MCM is `3rd party mods/MCM/gamedata/scripts/`. Any
  other bare `*.script` is a base-game script.

## Contents

- [Script windows](#script-windows) — the callback registry holds function values, keyboard capture on
  teardown, the click that commits an edit box, the live-window registry.
- [The inventory and trade windows](#the-inventory-and-trade-windows) — Lua replaces `CUIActorMenu`,
  the Lua mode hook always vetoes, adding a context-menu entry.
- [The main menu](#the-main-menu) — the fixed button lists, `main_menu_on_init`, the patch seams,
  greyed buttons, no pause in a session.
- [Map spots](#map-spots) — spots without an owner object, spots on a server-only id.
- [Fonts and HUD text](#fonts-and-hud-text) — `Out` is printf-style, atlases and case, the atlas
  ladder and text size, which render phase to draw in.

## Script windows

**Vanilla: the window callback registry stores the function value, not its name.**
`CUIDialogWndEx::AddCallback` (`ui/UIScriptWnd.cpp`) stores the resolved function in the callback
entry. A Lua window's `InitCallBacks` runs inside its `__init`, so it captures the class's methods as
they were when the window was built. Consequences for a patch that reassigns `SomeClass.Method`:
- Calls that look the method up by name each time see the patch: `self:Method()` from Lua,
  `lua_getfield` from C++, and engine virtuals (luabind's `call_member` looks the name up on the class
  on every call, `luabind/src/wrapper_base.cpp`).
- A call dispatched through the registry runs the original. Nothing errors and nothing is logged; the
  button simply runs the unpatched body.

`RegisterScriptCallback` has the same trap for script callbacks; see
[lua-script-env.md](lua-script-env.md#callbacks-and-registries).

**Vanilla (Modded Exes): `AddCallback` replaces an existing (control, event) pair.** The Lua
`AddCallback` and the C++ `CUIWndCallback::AddCallback` / `AddCallbackStr` (`ui/UIWndCallback.cpp`)
look for the same control and event first and overwrite it. So re-registering a patched method per
instance never dispatches twice. Older engines append instead, and the first entry wins.

**xrRazom: a patched window method is re-registered on each instance.** `xrr_menu.script`'s
`on_main_menu_init` re-registers every patched method that the main menu's `InitCallBacks` registers,
plus its own buttons. It keeps the class assignment as well, because the same method is also called by
name elsewhere (`OnKeyboard`'s Q key calls `self:OnMessageQuitWin()`). When you patch any
`CUIScriptWnd` class, re-register, per instance, each patched method that the base's `InitCallBacks`
registers.

**Vanilla, fixed upstream in 2026.11.27: detaching a child that holds keyboard capture released only
the mouse.** `CUIWindow::SetKeyboardCapture` sets the capturer on every ancestor up to the dialog.
Before the fix, destroying a focused edit box left every ancestor pointing at freed memory, and the
next key event crashed (type into an options input box, then click another options tab).
`CUIWindow::DetachChild` (`ui/UIWindow.cpp`) now calls `ReleaseKeyboardCaptureFrom`, which clears the
capturer up the ancestor chain.

**Vanilla, fixed here: a click a button consumes never reached the focused edit box.**
`CDialogHolder::IR_UIOnKeyboardPress` (`UIDialogHolder.cpp`) dispatches a mouse click as a mouse action
before any keyboard dispatch. `CUICustomEdit` commits its text when it sees a click outside itself,
but a button under the cursor took the click first, so clicking Apply right after typing dropped the
value. Now, on any mouse button, the holder finds the focused control (`CUIWindow::GetKeyboardFocus`,
the deepest window holding keyboard capture). If the cursor is not over it, the holder sends it
`WINDOW_KEYBOARD_CAPTURE_LOST`, which makes an edit box commit. The message only notifies; it does not
release the capture.

**Vanilla: an edit box sends no per-keystroke message.** `ui/UIMessages.h` gives it only
`EDIT_TEXT_COMMIT` and `EDIT_TEXT_CANCEL`. Read a typed value on commit, as MCM does. (A window's
`OnKeyboard` still sees every key; the global key callbacks do not, see below.)

**Vanilla, fixed here: keys typed into a focused edit box also fired binds.** `CLevel::IR_OnKeyboardPress`
/ `Release` / `Hold` (`Level_input.cpp`) ran the `level_input` functors, the actor key callbacks and the
engine keys (Pause, console, quit) before `CurrentGameUI()->IR_UIOnKeyboard*`. Now, while
`CDialogHolder::IsTextInputFocused` holds (the top input receiver processes input and its deepest
keyboard capturer is a `CUICustomEdit` with `HasInputFocus()`), keyboard presses and holds go to the UI
only, the screenshot key excepted, and a press diverted so has its release diverted too. A key pressed before the field
took focus releases through the normal path. Mouse buttons are not diverted. Polling
`iGetAsyncKeyState` still sees every key. In the main menu, the console key types into a focused field.

**Known defect: hiding a window does not release capture.** `CUIWindow::Show(false)` (`ui/UIWindow.h`)
only hides and disables. A window hidden while it, or a child, holds keyboard capture keeps it.

**Vanilla: `Register_UI` / `Unregister_UI` (`_g.script`) keep the registry of live script windows,**
in `_GUIs` and `_GUIsInstances`.

**Vanilla: a `CUIScriptWnd` in the HUD render list costs a Lua call every frame.** Every Lua subclass
is wrapped in `CWrapperBase` (`ui/uiscriptwnd_script.h`), whose `Update` is `call_member("Update")`;
`CDialogHolder::OnFrame` (`UIDialogHolder.cpp`) updates each enabled render-list window each frame.
Disabling the window stops its children's `Update` too, and `CUIProgressBar::Update` is where a bar's
inertia animates. `AddDialogToRender` takes any `CUIWindow*`, so a plain C++ window there costs no Lua.
xrRazom's `XrrTickWnd(period_ms, "module.fn")` (`xrRazom/ui/xrr_tick_wnd.cpp`) is such a window that
also calls one Lua function at most every period; the party panel uses it.

## The inventory and trade windows

**Vanilla: Lua draws the inventory, not `CUIActorMenu`.** Anomaly's `ui_inventory.script` (Tronex)
overrides `_G.GetActorMenu` and builds the inventory, loot, trade and repair windows in Lua, as class
`UIInventory`. Its right-click menu comes from `UIInventory.properties`. The C++ path
`CUIActorMenu::ActivatePropertiesBox` / `ProcessPropertiesBoxClicked` never runs. Any inventory UI
change belongs in Lua against `UIInventory`, not in C++.

**Vanilla: the Lua mode hook (`actor_menu_inventory.CUIActorMenu_OnMode_*`) always vetoes the engine
window.** `CUIGameSP::StartTrade`, `StartUpgrade` and both `StartCarBody` overloads (`UIGameSP.cpp`)
call the hook and return when it reports true. The hook sends `ActorMenu_on_before_init_mode`, which
`ui_inventory.script`'s `init_mode` handles: it calls `start()` only while the actor is alive, then sets
`flags.ret = true` unconditionally. `start()` itself opens nothing when the mode is nil, when Shift is
held over a loot target that is not a stash box, when the window is already shown, or when
`keybind_pass()` fails. Consequences:
1. A hook in those engine functions must sit above the Lua hook call. Anything below it is dead code.
2. A hook above it can run with no window opening afterwards, so any state it takes needs another
   way to be released.
3. `CUIActorMenu::Show(false)` never runs, so "window closed" has to come from Lua:
   `ActorMenu_on_mode_changed`, sent when the window calls `change_last_mode`.

**xrRazom: trade and container hooks sit above the Lua hook.** `StartTrade` takes the trader lock
(`xrr_trade_acquire_lock`) and requests stock before it; `StartCarBody` requests the container open.
`xrr_host_trade_lock_tick` / `xrr_peer_trade_lock_tick` (`sync/xrr_npc_lock.cpp`) reclaims a lock whose window never opened.

**Vanilla: a context-menu entry is one row in `self.properties`.** `UIInventory:__init` fills
`self.properties` per instance, keyed by entry name:

```lua
self.properties["my_entry"] = {
    index         = 26,                             -- sort order; vanilla uses 1..25
    name_func     = { "MyName", <args> },           -- (self, id, bag, fn_name, ...) -> string
    mode          = { inventory = true },           -- set form, see below
    cont          = { actor_bag = true },           -- set form, see below
    precondition1 = { "MyCond", <args> },           -- (self, obj, bag, fn_name, ...) -> bool
    action        = { "MyAction", <args> },         -- (self, id, bag, fn_name, ...)
}
```

- Preconditions are `precondition1`, `precondition2`, …; all must pass (`UIInventory:InitProperties`).
  A failing precondition hides the entry. `name_func` cannot: a false return falls back to `name`.
- The click runs `self.owner[item.func](self.owner, unpack(item.params))`
  (`utils_ui.script`, `UICellProperties:OnListItemDbClicked`).
- `__init` converts each row's `mode` and `cont` lists into sets with `t2k_table` once. A row added
  later must already be in `{ [key] = true }` form; a list `{ "inventory" }` silently never matches.
- Because `self.properties` belongs to the instance, add rows by wrapping `InitProperties` and guard
  with a per-instance flag. Worked example: `xrr_patch_inventory.script` (`_xrr_send_to_installed`).
- `custom_1` … `custom_10` are per-item entries read from the item section's `useN_functor`,
  `useN_action_functor`, `useN_modes` and `useN_containers`. They suit a single item, not a feature for
  every item.

## The main menu

**Vanilla: the menu's button lists are fixed per state.** `CUIMMShniaga::InitShniaga`
(`ui/UIMMShniaga.cpp`) builds from `menu_main` / `menu_main_last_save` (no level; the second when the
last save is valid), `menu_new_game`, `menu_main_single` / `menu_main_single_dead`, `menu_main_mm` and
`menu_network_game`. A button injected into the first two lists is therefore absent from the in-game
ESC menu, which a solo game builds from `menu_main_single` (`menu_main_single_dead` once the actor is
dead; `menu_main_mm` is the engine's MP branch).

**Vanilla: `main_menu_on_init` fires from `main_menu:__init` after `InitControls()` and
`InitCallBacks()`,** but not last: registering `on_localization_change` and
`xrs_debug_tools.on_game_start()` follow it.

**Vanilla: `CUIMessageBoxEx::SendMessage` (`ui/UIMessageBoxEx.cpp`) hides the box before forwarding a
button message to its target** (OK, YES, NO, CANCEL, QUIT_WIN, QUIT_GAME), so a menu callback that
wants the box back must show it again.

**Vanilla: `Dispatch(cmd == 2)` calls `self:OnButton_multiplayer_clicked()`, which vanilla and MCM never
define.** Its callers are the dormant MP failure paths through `CMainMenu::SwitchToMultiplayerMenu`;
with xrRazom's method defined, they open the direct-IP box.

**xrRazom: the main menu is patched at `main_menu_on_init`, never shipped whole.**
`modxml_xrr_main_menu.script` registers two callbacks, and only when
`get_console_cmd(0, "xrr_player_name")` answers, so an exe without xrRazom gets no button:
- `inject_button` on `on_xml_read`: for `ui\ui_mm_main.xml` and `ui\ui_mm_main_16.xml`, it inserts
  `btn_multiplayer` into `menu_main`, `menu_main_last_save` and the solo ESC menu's `menu_main_single`
  before `btn_quit` (appended if absent), skipping a list that already has one. From the ESC menu,
  `OnMsgYes` reuses `msg_box` for a `message_box_yes_no` confirmation (mode 6; `CUIMessageBoxEx`
  hides itself before it forwards the click, so it can be shown again from the handler). On Yes it
  calls `Connect`, and closes the menu (`main_menu off`) only if a join trial started †;
- `xrr_menu.on_main_menu_init` on `main_menu_on_init`: `install_methods` assigns 12 methods on the class
  once per Lua VM, then the patched methods are re-registered on the instance (see
  [Script windows](#script-windows)).

Patching at `main_menu_on_init` rather than at dxml gather patches whichever `ui_main_menu.script` won
the layer chain, and does not force-load it at gather.

**xrRazom: `CUIMMShniaga::SetButtonDisabled` greys a button by name** (exported in `ui/UIWindow_script.cpp`),
and `OnBtnClick` swallows a click on a greyed one. Lua cannot query the state.

**xrRazom: in a session with peers, the menu neither pauses the game nor stops its frames.**
`CMainMenu::Activate` (`MainMenu.cpp`) skips its first `Device.Pause` while `xrr_session_active()`, and
its second pause and the `seqFrame` removal whenever a peer is connected (`b_is_single` is
`IsGameTypeSingle() && !xrr_has_active_peers()`; the removal also needs no session), so the game keeps
running behind the ESC menu. Whether it removed the level is kept in `flLevelFrameRemoved`, and the
deactivation re-adds exactly then: recomputing the test there would add a level that was never
removed when the session state changed with the menu open (a peer losing its session behind it). A host with no peers yet still pauses the timer at the second; the level
stays in `seqFrame`, and `CLevel::OnFrame` pumps on its paused frames, so the first joiner is accepted
and `xrr_net_unpause_for_multiplayer` releases that pause †. The menu-time pump
(`xrr_menu_tick()` from `CMainMenu::OnFrame`, [networking.md](networking.md#the-inbound-queue-and-the-dispatch-pumps))
keys on `IsActive()`, which stays true behind Options, MCM and the faction screen, so a sub-dialog
does not stall it. The menu is in `seqFrame` behind the level whether active or not, so in a frame
`CLevel::OnFrame` ran the frame guard makes the menu's call a no-op; behind the solo ESC menu, where
the level is out of `seqFrame`, it is the pump †.

**Vanilla: a save from the menu re-registers the level for one frame.** `CMainMenu::Screenshot`
(`SM_FOR_GAMESAVE`) adds `g_pGameLevel` back to `seqFrame` / `seqRender`, which `Activate` removed, so the
thumbnail renders; `CMainMenu::OnFrame` removes it again after `Render->Screenshot`. `CRegistrator::Add`
does not dedupe, so the add must be skipped while `Activate` left the level registered.
Both key on `flLevelFrameRemoved`, so in a session just the `seqFrame` add and remove are skipped.
In solo an add made inside `seqFrame.Process` is appended behind the menu, so on that frame the menu's
pump runs first and `CLevel::OnFrame`'s is the frame guard's no-op; one made outside it is sorted
ahead, and the menu's is the no-op. With no session there is no role to tick either way †.

## Map spots

**Vanilla: a map spot's owner object can be null.** The `CMapLocation` constructor
(`map_location.cpp`) looks its object id up in the local A-Life with `objects().object(id, true)`,
which returns null when the id is absent. Vanilla creates spots only for objects present in the local
A-Life; xrRazom also creates spots for ids a peer's A-Life does not hold. Every dereference of
`m_owner_se_object` in `map_location.cpp` is null-guarded. Keep new ones guarded: `UpdateSpot` runs
every frame through the minimap (`CUIMiniMap` in `ui/UIMap.cpp` → `CMapLocation::UpdateMiniMap`), even
with the PDA closed.

**Vanilla: a spot on an id the client has no object for tracks its server object.** When `net_Find`
returns null, `CMapLocation::CalcPosition` falls back to `m_owner_se_object->draw_level_position()`, and
`CMapLocation::Update` marks the spot actual whenever `m_owner_se_object` exists.

## Fonts and HUD text

**Vanilla: `CGameFont::Out` is printf-style.** `Out`, `OutI` and `OutNext` (`GameFont.h`) take a format
string and varargs. A `%` in a string passed as the format reads garbage varargs and crashes. Always
pass a literal format: `pFont->Out(x, y, "%s", nick)`. For several values, `xr_sprintf` into a buffer
first. Several vanilla sites still pass text as the format, among them the pickup hint
(`CActor::PickupInfoDraw`, `Actor_Feel.cpp`) and `CActor::RenderText` (`Actor.cpp`). Don't copy their
`Out` call.

**Vanilla: `pFontArial14` draws everything in capitals.** Its atlas (`ui\ui_font_arial_14_*`) holds
capitals, digits and punctuation, so mixed-case text comes out upper-case (seen in game; the atlas is a
texture, not checkable from the tree). For mixed-case HUD text use `pFontLetterica16Russian`, the font
the pickup hint draws item names with. When unsure about a font, reuse one that an existing call site
draws lower-case text with.

**Vanilla (Modded Exes): a font picks its atlas by screen height.** `GetFontTextureName`
(`GameFont.cpp`) collects candidates from the font's section in `fonts.ltx`:
- explicit `texture_h<N>` keys, authored for height N;
- one legacy key chosen by height: `texture800` below 601, `texture` up to 1023, `texture1600` up to
  1439, `texture2160` from 1440. A missing key falls back to the next lower one.

It takes the candidate whose authored height is nearest the screen height, skipping any whose atlas
file is missing, and logs the choice as `* [font] h=…`. Older engines know only the three legacy keys
below `texture2160`.

**Vanilla: a HUD font's glyph size comes from its atlas.** `CFontManager::InitializeFonts`
(`HUDManager.cpp`) builds every font with the `CGameFont(shader, texture, flags)` constructor, which
never reads a `size` key; the glyph height is the atlas's own (`CGameFont::Initialize`). The
`fsDeviceIndependent` flag that `pFontDI` and `pFontStat` carry does not change that. So text size
steps from atlas to atlas as the resolution changes, and how well a font tracks the screen depends on
which keys its `fonts.ltx` section has. Vanilla `letterica16` / `letterica18` have no `texture2160`, so
at 4K they use the 1600 atlas; `stat_font` (`pFontStat`, the Lua `GetFontSmall()`) and `hud_font_di`
have `texture` and `texture2160` only. Check the section before relying on a font at a given
resolution.

**Vanilla: font text is buffered; textured quads are not.** `CGameFont::Out` only queues a string, and
`CGameFont::OnRender` draws the queue when the HUD flushes it. So text can be issued from
`CLevel::OnRender`. `CUIStaticItem::Render` (`UIStaticItem.cpp`) draws its quad on the spot
(`UIRender->StartPrimitive` / `FlushPrimitive`), so it belongs in the UI phase,
`CHUDManager::RenderUI`.

**xrRazom: text-only overlays may draw from the level; anything with a quad draws in the UI phase.**
`xrr_render_net_health` (text) runs from `CLevel::OnRender`, through `xrr_render_world_overlays`.
`xrr_render_tags`, `xrr_render_nameplates`, `xrr_render_wounded` (text and quads) and `xrr_render_chat`
run from `CHUDManager::RenderUI`, through `xrr_render_hud`.
