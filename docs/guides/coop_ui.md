# Co-op UI: what players see of each other

This guide describes the co-op layer of the HUD, the PDA map and the menus: the party panel, the
other players' map arrows and colours, map marks, ping tags, the other players' selected targets,
the connection-health warning, xrRazom's message boxes, and how text the host composes reaches a peer
in the peer's own language. How another player's body is fed is in [player_sync.md](player_sync.md).

Where files live:
- `core/`, `net/`, `sync/`, `player/` and `ui/` are under `src/xrGame/xrRazom/`.
- A bare engine file (`map_location.cpp`, `map_marks.cpp`, `string_table.cpp`) is in `src/xrGame/`.
- A `*.script` is in `xrRazom/gamedata/scripts/`; UI XML is in `xrRazom/gamedata/configs/ui/`.

## Contents

- [The party panel](#the-party-panel)
- [Players on the map](#players-on-the-map)
- [Point spots and extra arrows](#point-spots-and-extra-arrows)
- [Map marks](#map-marks)
- [Ping tags](#ping-tags)
- [Gesture wheel](#gesture-wheel)
- [Party focus](#party-focus)
- [PAW is off in co-op](#paw-is-off-in-co-op)
- [Squad and stash marks](#squad-and-stash-marks)
- [Connection health](#connection-health)
- [Message boxes](#message-boxes)
- [Locked option panels](#locked-option-panels)
- [Text in the reader's language](#text-in-the-readers-language)
- [Decisions that stand](#decisions-that-stand)
- [Known gaps](#known-gaps)

## The party panel

**The party panel clones vanilla's companion slots.** `xrr_peer_hud.script` builds its slots from the
`companion_list:slot` template of the live HUD XML (`utils_xml.get_hud_xml()`). So the panel follows
any HUD mod that restyles the companion column. Our own `ui_xrrazom_hud.xml` holds only the
nameplate. While a session runs, the real companion
column is moved left to make room (`PlaceCompanionList`); `axr_companions` itself is never edited.
- The health bar is vanilla's own: its gradient (`m_bUseGradient`) is on by default.
- The portrait is the outfit's `character_portrait`, then the faction's icon, then
  `ui_inGame2_neutral_0`. The outfit comes from `XrrPlayers():GetPeerOutfitAt`.
- The host's slot carries a leader star. `XrrPlayers():IsPeerHostAt` compares the slot's avatar with
  the host actor's avatar id (`xrr_proxy_host_avatar_host_id`), which is the minted wire id, not 0.
- The nameplate uses a device-independent font (`GetFontSmall()`). The letterica fonts are
  atlas-scaled and drift across resolutions. A long name is cut with an ellipsis.
- The nickname is the cvar `xrr_player_name`, edited as a text input on the Settings → xrRazom Co-op page
  (`modxml_xrr_options.script`). The input has no length option, so the name is capped where it is
  read.
- A wounded player's portrait and name are tinted red
  ([wounded and rescue](player_sync.md#wounded-and-rescue)).
- Voice chat adds a talker icon left of each slot's role marker, shown while that player talks (a
  grey crossed speaker if the local player muted them), and one more icon under the bottom slot that
  shows while the local microphone transmits, and in red while open mic is muted with the talk key.
  The placement is chosen from the cloned slot's geometry, not from the HUD mod: a slot whose role
  marker or portrait has no area (GAMMA's Minimalist companion UI zero-sizes both) gets the talker
  icon outside its left edge instead, as high as the slot's visible pieces and vertically on them,
  with the mic icon in the same column under the bottom slot. The companion column then moves left
  by the icons' overhang as well (`PlaceCompanionList`) †. The nameplate above a player in the world gets a marker right of the
  nick: the talk glyph while they talk, the muted glyph for as long as they are muted. The panel
  icons are self-updating C++ windows (`XrrVoiceIcon`) and the marker is drawn from C++, so no Lua
  runs per frame ([voice_chat.md](voice_chat.md#talker-state-and-the-icons)) †. The glyphs are the
  four cells of `textures/ui/ui_xrr_voice.dds`, white on alpha and tinted per state.

**The panel has no per-frame Lua entry.** It is not a `CUIScriptWnd`, whose Lua `Update` the engine
calls every frame (`CWrapperBase::Update` in `ui/uiscriptwnd_script.h`). Its slots hang under an
`XrrTickWnd` (`ui/xrr_tick_wnd.cpp`): a plain C++ window that updates its children every frame, so the
health bar's inertia still animates, and calls `xrr_peer_hud.repaint` every 500 ms (`REFRESH_MS`).
Vanilla's `axr_companions` list repaints every 2 s. The repaint stays in Lua because its visibility gate
`main_hud_shown()` and the companion-column shift are Lua state. Each slot skips setters whose value
has not changed.

**The panel is in the HUD render list only while there is a party.** `xrr_peer_hud.refresh_party` adds
the window when the player is connected (a peer always has the host's slot) or
`XrrPlayers():GetPeerCount() > 0`, and removes it, putting the companion column back, when neither
holds. It runs at `actor_on_first_update` and at the host's `OnClientReady` and `OnPlayerDisconnected`;
a host alone runs no panel code.

A new texture descriptor such as `ui_xrr_solid` needs a full game restart: descriptors are parsed once
at launch.

## Players on the map

**Every other player is a heading-rotated chevron.** The spot type is `xrr_player_location`
(`map_spots_xrr.xml`), 20 px on the PDA map and 12 px on the minimap. The C++ that adds it is in
`net/xrr_net_manager.cpp`. The texture is white and the XML tint is orange; at runtime each player's
spot is recoloured to that player's palette colour.

**Each player has a palette colour.** The host assigns every player a palette index and sends the
whole table to everyone on each join (`PLAYER_ROSTER`, `player/xrr_player_roster.cpp`). Index 0 is the
host's. An index stays with its player across a rejoin unless nothing else is free: it is kept in
the peer's PeerDb record (`PeerPlayerData::palette_index`), and `assign` keeps an offline player's
index reserved while other indices are free. On receipt the roster re-tints every
`xrr_player_location` spot (`xrr_player_roster_tint_arrows`). `xrr_player_color(netid)` returns the
colour, which the map spot, ping arrows, focus markers, mark defaults and Lua (`XrrPlayers():MyColor`)
all use. Owner 0 means the host on tags, marks and focus (`xrr_player_palette_index(0)` is 0). The
colours themselves are config: `[map_marks] palette` (see [map marks](#map-marks)). The chat nick and
the 3D tag are not coloured.

**A minimap texture given by file path must name its full region.** `CMiniMapSpot::Load` defaults the
region to the spot size, so `<texture>` carries `x`, `y`, `width` and `height` explicitly.

## Point spots and extra arrows

Two engine additions carry everything below. Both work solo too.

**A point spot is a map spot at a bare position, with no object behind it.** `CPointMapLocation`
(`map_location.h`) is a `CMapLocation` with object id `0xFFFF`. It renders a `(kind, id)` pair, where
the kind is `eMark`, `ePing` or `eFocus`. `SetPoint` caches the level and position, and `Update()` only
sets actuality, so a missing owner never drops the spot.
- `CMapManager::AddPointLocation` adds one, `GetPointLocation(kind, id)` finds one by scanning
  `Locations()`, and `RemovePointLocation` removes one (`map_manager.cpp`).
- `AddPointLocation` raises no `eMapLocationAdded`. Mods persist the spots that callback reports, and
  would restore a transient spot as a permanent one.
- `RemoveMapLocation(spot_type, id)`, `RemoveAllMapLocationsById` and `RemoveMapLocationByObjectID`
  return early for `0xFFFF`. So object destruction, or a mod calling
  `level.map_remove_all_object_spots(65535)`, never removes a point spot.
- A point spot on another level gets the vanilla level-changer arrow: `CPointMapLocation::RouteTarget`
  finds the nearest game vertex, and `CMapLocation::UpdateSpot` calls the virtual `RouteTarget`
  instead of reading the owner object.
- `Restyle()` re-applies the selection border and the hint on every draw, because `ReloadSpots`
  rebuilds spots from XML on an options or language change.
- The marks, ping and focus spot XML carries no `store=` attribute: `SLocationKey::load` would
  re-create a stored spot as a plain object spot with id `0xFFFF`.

**PDA map clicks treat point spots apart** (`ui/UIMapWnd.cpp`):
- `CUIMapWnd::GatherSpotsUnderCursor` dedups point spots by location, not by object id, so
  overlapping marks each get a menu entry.
- `CUIMapWnd::ActivatePropertiesBox` gives a mark its own menu (`AddMarkProperties`, see
  [map marks](#map-marks)). Pings and focus frames get none. When the top spot is a point spot, the
  empty-map `COnRightClickMap` dispatch is skipped, because mods read object id 65535 as "empty map".
- `CUIMapWnd::SpotSelected` looks through a point spot on a left-click: a mark under the cursor is
  selected, and a ping or focus frame passes the click to the object spot beneath it.
  `CUIMapWnd::ObjectUnderCursor` skips point spots and edge arrows.

**Sticky pointers are arrows that survive the task manager.** Vanilla's `UpdateTasks` disables every
pointer each frame and re-enables only the active task's. `map_sticky_pointers.{h,cpp}` adds a set of
extra arrows, optionally tinted.
- An entry is an id, never a `CMapLocation*`: a point (kind + id) or an object spot (spot type +
  object id). `sticky_pointers::resolve` finds each one every pass, because the engine frees locations
  behind any holder.
- There are three sources (marks, pings, party). `sticky_pointers::publish(source, entries,
  hide_active_task)` replaces a source whole. When two sources name the same target, the earlier
  source wins. `hide_active_task` makes the pass disable the active task's own arrow.
- `publish` runs on the main thread and swaps a `shared_ptr` snapshot under a lock;
  `sticky_pointers::update` reads only the snapshot. `update` runs right after `UpdateTasks()` in both
  of its callers: `CHUDManager::OnFrameMT` (GameThread) with `mt_TaskManager`, else `CLevel::OnFrame`.
- The pass counts changes of `g_active_task_id` (`active_task_generation`). `rebase_active_task`
  rebases the count when the mark board is cleared at a-life unload (`CMapMarkManager::clear`).
- `CMapLocation::SetPointerColor` tints a pointer and keeps its alpha (the distance fade).
  `DisablePointer` calls `RestorePointerColor`, so vanilla's per-frame disable untints the arrow and
  the pass tints it again.
- Lua can read the set with `sticky_pointers.list()` ([lua_api.md](lua_api.md#sticky_pointers--the-engines-extra-arrows)).

## Map marks

**A map mark is a placeable, shared pin with a selectable arrow.** It is an engine feature: it works
solo, and co-op replicates it in C++. Lua gets the PDA menu and a mod API
([lua_api.md](lua_api.md#map_marks--map-marks)), not the state.

**The board.** `CMapMarkManager` (`MapMarks()`, `map_marks.{h,cpp}`) runs on the main thread only. It
holds each mark's id, level, position, icon, text, owner (u64) and ARGB colour, plus the next id and
the selected mark. A board holds at most 256 marks; past that an add is refused, not truncated. Text is
cut at 64 characters.

**Lifetime and save.**
- `MapMarks().clear()` runs in `CALifeSimulatorBase::unload`.
- The board lives in vanilla's open-ended Lua save, `m_data.map_marks`, read through
  `alife_storage_manager.get_state()`. `save()` runs right before `CALifeStorageManager_before_save`,
  and `load()` right after `CALifeStorageManager_load` (`alife_storage_manager.cpp`). The table is
  never cached, since a load replaces it. An empty board with no followed object writes nil. The
  owner is saved as a decimal string, so the u64 survives.
- Spots are derived, not state. `load()` only sets `m_spots_dirty`, because the map manager's storage
  is not bound yet during the a-life load. `CMapMarkManager::on_frame` (from `CLevel::OnFrame`) then
  runs `rebuild_spots()`: it removes every `eMark` point spot and adds one per mark, on every level.

**Selection.** `select(id)` is local; others see it only as [party focus](#party-focus). The mark
takes this player's arrow through the marks source of the sticky pointers. It also hides the active
task's arrow when the mark is on this level or routable from here (`hides_active_task`), so there is
one arrow, as with a selected task. The task stays active in the engine. `on_frame` clears the
selection when the active task changes. A task click on the map (`SpotSelected`) or in the task list
(`ui/UISecondTaskWnd.cpp`) clears it too. The selection is saved.

**Following an object.** The selection is a mark id or an a-life object id, never both
(`select`, `select_object`, both through `set_target`). An object gets a transient object spot,
`xrr_waypoint_location` (`map_spots_xrr.xml`: a frame around the object's own spot, blinking like
the other players' focus frames, plus `quest_pointer`), added with `AddObjectLocation`, so no add callback reaches mods. The sticky entry
is `eObject` on that spot; off-level it routes through the object's game vertex, so it always hides
the task arrow. The spot has no `store`, so `rebuild_spots` removes and re-adds it, and drops the
selection when the object is no longer in a-life. `on_frame` also clears it:
- when the waypoint spot is gone, which the engine does with the object (`OnObjectDestroyNotify`);
- one frame after the object's last other spot is removed, as when a looted stash stays in the world
  unmarked. `CMapManager::FlushRemovedNotify`, on the main thread, reports each removal to
  `on_object_spot_removed` before Lua's callback. The frame's wait lets a mod swap one spot for
  another. An object followed with no spot of its own (`map_marks.select_object`) never gets that
  report, so it stays followed. The object id is saved as `selected_object`. A peer keeps it through `clear()`, because ids
are the host's; `apply_snapshot` leaves it alone.

**Config.** Icons and palette are in `system.ltx [map_marks]`
(`configs/mod_system_xrr_map_marks.ltx`): `spots` (spot types in `configs/ui/map_spots_marks.xml`),
`textures` (the dialog's icons) and `palette` (RRGGBB, the first entry is the host's). Order is
identity: append, never reorder. Mark spots use `pointer="quest_pointer"`.
`modxml_xrr_map_spots.script` injects `map_spots_xrr.xml` and `map_spots_marks.xml` into every
map_spots variant.

**PDA UI** (`xrr_map_marks.script`):
- Right-clicking the empty level map offers "Place mark" (`on_map_right_click`, only for
  `object_id == 65535`), which opens the place/edit dialog (`ui_xrr_map_mark.xml`). Its default
  colour is `XrrPlayers():MyColor()`, else the first palette entry.
- Right-clicking a mark raises `on_map_mark_right_click(property_ui, mark_id)` through
  `_G.COnMapMarkRightClick`. A click on one of its items raises
  `on_map_mark_menu_clicked(property_ui, mark_id, text, tag)` (repo-root
  `gamedata/scripts/callbacks_gameobject.script`). The menu offers select or deselect, edit and remove.
  With `DEV_DEBUG` on it adds "Teleport here (debug)": the gathered-party veto, then
  `xrr_patch_fasttravel.travel_to` to `map_marks.travel_point(id)`, with no game time passing.
- A left-click on an object spot with no task follows it, as a click on a mark selects the mark
  (`CUIMapWnd::SpotSelected`; vanilla does nothing there, since `pda.map_spot_selected` is defined
  nowhere). A task's spot still makes that task active. The followed spot's right-click menu offers
  only "Stop following" (`st_map_mark_deselect`, shared with the mark menu); picking another target
  or a task also replaces the follow. `CMapMarkManager::followable` decides: no creature, trader
  or squad (the server entity's `cast_creature_abstract`, `cast_trader_abstract`,
  `cast_online_offline_group`), so the actor, avatars and crows are left out as well. A peer holds a
  creature only while the host has it online.
- The UI turns itself off, with a log line, when `[map_marks]` has no icons or no palette.

**Travel to a mark.** `xrr_patch_fasttravel.travel_to(level, pos, lvid, gvid)` is the one move both
fast-travel paths share: same level, `set_actor_position` and the `sync_teleport` party drag; another
level, `ChangeLevel`, which takes the party (on a peer through `xrr_intercept_level_change`). It
does not veto, advance time or close the PDA; callers do. `map_marks.travel_point` picks the landing: the mark's
AI node on the current level when it stands over one, else the nearest game vertex
(`nearest_game_vertex_point`, also behind `CUIMapWnd::CursorWorldPoint`), because a mark placed from
the map may be off the mesh. In a session with Fair Fast Travel, a mark's menu also offers FFT's
travel and guide items where `allow_pin_travel` is on (`mod_patches/xrr_patch_fair_fast_travel.script`;
[gamma/mods/fair_fast_travel.md](../gamma/mods/fair_fast_travel.md)).

**In co-op the host owns the board.** One message, `MAP_MARK` (join-flow 0), carries a leading
sub-action byte `XrrMapMarkOp`: `UPSERT`, `REMOVE`, `SNAPSHOT`, `FOCUS` (`sync/xrr_map_mark_sync.*`).
The readers are `xrr_dispatch_pda_up` / `_down` (`net/xrr_rpc_pda.cpp`) → `xrr_map_mark_receive`, one
overload per direction; SNAPSHOT has a case only on the peer. There is no Lua
handler.
1. **Peer:** `CMapMarkManager::add`, `change` and `remove` call `xrr_map_mark_forward`. Once the
   peer's join is complete, that sends a request (`peer_send_request`, owner 0, new mark id 0)
   and changes nothing locally. Before the join completes, the edit applies to the peer's own board,
   which the snapshot then overwrites.
2. **Host:** `host_handle_request` stamps a new mark's owner from the connection (`netid_by_conn`; an
   unknown connection is dropped). `change` keeps the original owner. The host's own owner is 0.
3. **Host:** every applied edit, its own or a peer's, goes to every ready peer
   (`xrr_on_map_mark_applied` → `host_send_upsert` / `host_send_remove`).
4. **Peer:** `apply_upsert`, `apply_remove` and `apply_snapshot` validate as `load` does.

Rules:
- Every mark is shared. Any player may edit or remove any mark, and the last write at the host wins.
- A record is `id, level, position, icon, text, owner, argb`. A snapshot is the next id, a count and
  the records; a count over 256 drops it.
- **Join:** `XrrPlayerManager::sync_join_all` sends, in Phase B, the snapshot, then the colour roster
  (`xrr_player_roster_on_join`), then every player's focus (`xrr_map_focus_send_join`). A level
  transition re-runs it.
- **A peer never reads its own saved board in a session.** Its `load()` ignores `m_data.map_marks`
  except `selected`, which it keeps as a pending selection; `clear()` on a peer keeps the current
  selection the same way. `apply_snapshot` re-selects the mark if it still exists, so a peer keeps
  the mark it follows across a transition or rejoin. The peer's own autosaves still carry a copy of
  the board, which is never read in a session.

## Ping tags

**A player marks an entity or a spot for everyone.** The key is the `xrr_tag` bind (`kXRR_TAG`,
unbound by default, in the "xrRazom Co-op" group of Settings → Control → Keybinds). All logic is in
`sync/xrr_tag_sync.cpp`; the 3D icons are drawn by `ui/xrr_tag_render.cpp` from
`CHUDManager::RenderUI`, because its quads need the UI render phase.

**The key also pings from the PDA map**, at the cursor. `CUIPdaWnd::TryMapPing` is called first in
`CUIPdaWnd::OnKeyboardAction`, ahead of the 3D PDA, which would otherwise take every key. It is also
called from `CUIPdaWnd::OnMouseAction` for the middle button, which reaches a dialog as
`WINDOW_CBUTTON_DOWN`, not as a key code. So the bind works as a keyboard key, a side button or the
middle button; only the left and right buttons are taken by the map. It fires for `kXRR_TAG` while the
map tab is shown and a session is active, and goes `CUIMapWnd::PingAtCursor`, which does nothing unless
the cursor is over a level map → `CursorWorldPoint` +
`ObjectUnderCursor` → `xrr_tag_place_from_map`. An object spot under the cursor that is a live,
host-addressable creature becomes an entity tag; anything else becomes a spot tag.

1. **Tagger:** `xrr_tag_keypress` takes the crosshair pick (`HUD().GetPick()`), 0.5 to 400 m. A live
   creature that the host can address becomes an entity tag: on the host any creature, on a peer only a
   mirror (its id is the host's). Anything else becomes a spot tag, at a level and a position.
2. **Tagger:** applies the tag locally, then sends `PLAYER_TAG` (`PLACE` or `REMOVE`). The host relays
   a peer's tag to the others.
3. **Every machine:** `apply_place` drops the owner's previous tag and any tag on the same target, then
   adds a [map spot](#each-tags-map-spot), and an arrow in the owner's colour for 8 s so an off-screen
   ping can be found.

Rules:
- One tag per player, and one per target: the last tagger wins. Tagging your own tag's target again
  takes it down. A spot within 2 m counts as the same target.
- An entity tag is red when it is not a stalker, or a stalker hostile to the tagger; otherwise it is
  yellow.
- The tagger's `tag_duration` setting rides the wire (0 = permanent). Each machine counts it from its
  own receive time, because host and peer clocks are not comparable.
- An entity that does not resolve right now (its mirror not spawned yet, the NPC offline) keeps its
  tag. A resolved entity that is dead drops it.
- A level change drops entity tags, since entity ids do not survive it. A spot tag carries its level
  and stays; on another level it is a map spot only.
- A peer still loading gets every tag placed after its `LOAD_LEVEL` at its first live frame (the row's
  reach is `CONNECTED`, host and relay alike). No tag placed earlier is replayed to a joiner.
- Entity resolution is strict: `net_Find(host_id)` on every machine (ids are shared), with no
  fallback. A fallback by identity would re-anchor a tag on the wrong object.

### Each tag's map spot

`keep_map_spot` keeps it:
- An entity tag gets an object spot, `xrr_ping_location` or `xrr_ping_hostile_location`, through
  `AddObjectLocation`, which raises no add callback. The engine drops the spot while this machine has no
  se-object for the target; `keep_entity_spot` re-adds it on each `xrr_tag_update` once the se-object
  exists again.
- A spot tag gets an `ePing` [point spot](#point-spots-and-extra-arrows) keyed by its owner.
- The hint is the owner's nick. The map icons are the 3D tag icons, untinted. The arrow is
  `xrr_white_pointer` (`ui_xrr_map_pointer.dds`), tinted to the owner's colour through the pings source
  of the sticky pointers (`publish_arrows`).

**Lifetime runs on the main thread, not in the render pass.** Expiry, the death-drop and the arrow
timeout run in `xrr_tag_update`, from the net manager's per-frame tick. `xrr_render_tags` only reads
`xrr_tags()`. A tag goes through `erase_tag` (remove, replace, expiry, death),
`xrr_tags_end_level` (entity tags) or `xrr_tags_end_session` (session end).

The icons `ui_xrr_tag_neutral.dds` and `ui_xrr_tag_hostile.dds` are placeholders; real art is a straight
file swap.

**3D tags and player nameplates share one HUD pass and ADS clear-out (`ui/xrr_nameplates.cpp`, `ui/xrr_tag_render.cpp`).**
Both draw from `xrr_render_hud` (`CHUDManager::RenderUI`), so quads never land under ReShade or in a PiP
scope's second viewport. Player nameplates stack upward above the projected head (`nick [+ voice glyph]`
over `distance`), while ping tags stay anchored directly on the target (icon above, text below). While aiming
(`IsZoomAimingMode`), `xrr_hud_ads_effect` measures screen-centre proximity against the un-lifted marker rect
(avoiding oscillation), smoothly slides markers near the reticle upward to clear the sight picture, and fades
them (including voice glyphs) toward `xrr_ads_overlay_alpha` (0–100 %, default 15 %). Player nameplates also
fade out over the outer 30 % of `xrr_nameplate_distance` (0–300 m, default 0 = unlimited).

## Gesture wheel

`UIEmoteWheel` (`xrr_emotes.script`, `ui_xrr_emote_wheel.xml`) is open while the `xrr_emote` key is held
and closes on a pick, on release or on Esc. The engine opens it through the Lua global
`xrr_open_emote_wheel`, after its own checks. A new gesture is a row in `EMOTES`, an `icon_` and a `btn_`
node, its texture ids, and a `ui_xrr_emote_<key>` string in all three languages. What a pick does is in
[player_sync.md](player_sync.md#emotes).

## Party focus

**Each player sees what the others are heading for.** A player's focus is their selected mark or
followed object, or else their active task. Everyone else sees it on the map in that player's colour (`sync/xrr_map_mark_sync.cpp`).

1. **Every machine:** `xrr_map_focus_host_update` / `xrr_map_focus_peer_update` runs each frame, from the net manager's tick, once the
   join is complete. It reads `g_active_task_id`, `MapMarks().selected()` and `selected_object()`
   directly, and sends `MAP_MARK` `FOCUS` when the result (`my_focus()`) changes. A FOCUS is
   `u64 owner, u8 kind` (0 none, 1 task, 2 mark, 3 object) and the target id as text. A sender writes owner 0 for its own focus; the host's
   relays and join set carry the owner's netid. A failed send (on the host, a fan-out no peer took)
   keeps the last-sent focus, so the next poll sends the current one if it still differs (`settle_focus`) †.
2. **Host:** `host_relay_focus` stamps the owner from the connection, stores it and relays it to everyone
   else. A peer stores every owner but itself.
3. **Every machine:** `update_markers` draws one `eFocus` point spot of type `xrr_focus_location` per
   other player, in palette order, at the target's current position (`focus_target`: the mark's
   position, the object's a-life position (`CMapMarkManager::object_point`), or the task's
   `LinkedMapLocation()`). It follows a moving or off-level target. The spot is
   a blinking frame tinted `xrr_player_color(owner)`, with a sticky arrow (`xrr_white_pointer`) in the
   same colour from the party source.

Rules:
- No marker when the target is the viewer's own (their selected mark, or their active task while no
  mark has the arrow), when it does not resolve here, or when a player with a lower palette index
  already marks it.
- A world entry re-announces: the "last sent" value is level state (`MapFocusLevelState`), and a peer
  also clears its focus table in `xrr_map_focus_end_level`, which the host's join set refills. A joiner's active task is the last
  one in the task bulk, not the host's, so both sides see each other's markers from the start.
- A leaving peer's focus is cleared and broadcast as none (`xrr_map_focus_on_peer_left`).
  `xrr_map_focus_end_session` runs at session end: it clears the table, removes the markers and
  publishes no arrows; the shown-marker and arrow lists are session state.
- Giving a task makes it the active task on every machine (vanilla `GiveGameTaskToActor` →
  `SetActiveTask`), so after a give the markers converge until someone picks another target.

## PAW is off in co-op

**Personal Adjustable Waypoint (PAW, GAMMA) is switched off in every co-op session, on the host and
on peers.** Map marks replace what it offers: placeable pins and a selectable waypoint. Solo play is
untouched. `xrr_patch_paw.script` `switch_off_in_session` runs from the patch's `on_game_start` on
every world load (outside its once-per-boot `_applied` guard), when `XrrWillHost()` or
`XrrIsConnected()`:
- It calls PAW's `unregister_all_callbacks()`.
- It also unregisters `on_option_change` and `on_localization_change`, which PAW registers outside that
  function. Left registered, an MCM toggle of `paw_enabled` would bring PAW back mid-session.
- It sets `paw_enabled = false`, PAW's own kill switch.
- It re-registers nothing. So `m_data.pawsys` round-trips untouched, and PAW comes back with the
  player's pins when the save is continued solo.
- It shows `st_xrr_paw_disabled` after the loading screen.

The patch also keeps PAW's waypoint task (`task_placeable_waypoint`) in `xrr_local_tasks`, for a
waypoint task already in the save.

## Squad and stash marks

Both are ordinary map spots the host owns, not [map marks](#map-marks). Their sync is described in the
world guides; two traps matter here.

**Squad marks** come from `SQUAD_REGISTRY`, drawn by the peer itself
([squads](world_sync_creatures.md#squads)). The host remembers, per peer, the scan tick that peer has
seen. At a re-join, `emit_join_bulk` (`sync/xrr_squad_sync.cpp`) catches the peer up:
1. It reads the peer's remembered tick first. The re-joining peer is already ready again, so the scan
   in the next step would advance its tick, and the catch-up would come out empty.
2. It runs `host_scan()`.
3. It sends every upsert, move and remove newer than the remembered tick.

So a level transition keeps the peer's registry and sends only newer changes. A true disconnect erases
the remembered tick and forces a full bulk.

The peer redraws the marks at most every 500 ms (`XrrSquadSync::render`, `RENDER_INTERVAL_MS`). A spot
anchors on the commander's mirror if one is present, else on a beacon (`ensure_beacon`). It hints the
translated faction name and is not serialized. There is no spot when the squad's game vertex is invalid
or its commander carries a role spot (`XrrPdaSync::role_spot_on_srv`). The peer's set of applied role
spots (`sync/xrr_pda_role.cpp`) ends with its world, so that test is false from a `LOAD_LEVEL` until
the host's next role add (`MAP_SPOT_DELTA`) or join bulk applies the mark again. Otherwise the first rule that
applies decides:
1. A warfare squad goes through `warfare_visible`, with the viewer's own warfare display options (fog,
   fog distance, hide-unfriendly), which are not synced. With fog off it shows on every level, unless
   hide-unfriendly is set and the faction is not a friend. Its
   relation checks use the (squad, actor) argument order, because `community_relation` is directional.
2. If Lua defines `xrr_squad_pda_shows`, it decides per faction, once per pass, same level only.
3. Else vanilla's `show()` tiers, read from the PDA slot's section: `device_pda_2` shows the viewer's
   own community, `device_pda_3` every squad that is not an enemy, same level only. "Enemy" is vanilla's
   `get_squad_relation()` (`squad_enemy_of_actor`): the online member mirrors' average attitude toward
   this machine's actor, else the squad faction's goodwill toward the actor plus squad → actor
   community relation. The UPSERT's member list is what finds the members.

**Stash marks** come from `sync/xrr_pda_stash.cpp` ([beds and stashes](world_sync_objects.md#classes-with-their-own-rules)).
"Already applied" means the spot is on the map: `apply_add` checks
`Level().MapManager().HasMapLocation(spot, anchor)`, not only its own tracking set. The reason:
1. A host save/load on the same level keeps the peer's session, so the tracking set survives.
2. The peer still boots a fresh world, without the old spots.
3. A static box keeps its id in that world, so a tracking-only check would find it "applied" and skip
   the new world's spot.

A stash spot survives the peer's own level change, and the join bulk (`emit_stash_join_bulk`) only
adds, so a removal reaches the peer only as a delta. `MAP_SPOT_DELTA` therefore reaches `WORLD`
(`net/xrr_msg_table.h`): a peer between the host's `clear_ready` and its `CLIENT_READY`, a joiner from
its rows cut on and a reloader get the delta †. It waits in the inbound queue, which the peer
dispatches only once live, and applies there, ahead of the bulk the host sends after `CLIENT_READY` †;
the row's `WORLD` scope keeps a copy that was queued ahead of a cross-level `LOAD_LEVEL`.
`apply_remove` finds the spot through the tracking set, which lives for the session.

## Connection health

**Each machine watches its own links and warns its own player.** `net/xrr_net_health.*` polls
`GetConnectionRealTimeStatus` for every connection it owns, about once a second. It is drawn with font
text from `CLevel::OnRender`. Vanilla's `max_ping_warn_*` was not used: Anomaly ships no
`ui\ui_cm_connection_error` texture, so it draws a bare dark quad.
- **Four tiers,** the worse of the ping tier and the connection-quality tier.
- **A stall forces the top tier and "NO RESPONSE"** (`st_xrr_net_health_no_response`; the line's
  label and ping unit come from the string table too, re-read each draw †). Outbound, a reliable
  backlog over 2 KB that does not shrink (a shrinking backlog is a bulk being acked). Inbound, under 0.5 packets/s for 5 s, which
  rides out a host's level-transition lull. The inbound trigger matters because a stalled peer's own
  send metrics look healthy.
- **A peer shows tier 3 and up only,** to hide ping wobble the player cannot act on.
- **`show_net_health`** hides the warning only. Detection and the one-shot stall dumps
  (`[xrRazom][nethealth] STALL(…)`) always run.

**Reading a stall dump.** Heavy loss in both directions at a healthy ping, with `unacked_rel=0`, is not
MTU or head-of-line blocking. It points at GNS's congestion window collapsing, for example under router
UDP-flood protection or a CGNAT dropping state. To reproduce a stall, set
GNS `FakePacketLoss_*` to 0.90 (standalone GNS only; the Steam backend ignores it).

## Message boxes

**xrRazom's message boxes live in their own file.** `CUIMessageBox::InitMessageBox` hardcodes one
file name, and the widescreen redirect (`_16` / `_21`) works on whole files. A loose `message_box.xml`
therefore replaces every other mod's copy. So:
- A new xrRazom box is named `msg_box_xrr_*` and goes into `ui_xrrazom_message_box.xml`.
- `xrr_message_box_xml_file` (`ui/xrr_message_box_bridge.cpp`, called from `UIMessageBox.cpp`) sends
  that prefix to our file; every other box loads vanilla `message_box.xml` untouched.
- Generic error boxes keep vanilla `message_box_ok` + `SetText()`, so they wear the player's mod-pack
  style.
- `msg_box_xrr_direct_ip` hides its password row, but its nodes must stay: the C++ init creates all four
  widgets unconditionally.

Deploy prunes scripts but only overlays configs, so an install that still has an old vendored
`message_box*.xml` keeps shadowing other mods until it is removed by hand.

## Locked option panels

**A peer sees host-owned settings locked, through the panel's own control registries.**
`xrr_ui_option_lock.script` disables every control in a locked panel's registries. Vanilla and GAMMA
never fill the checkbox registry `_Check`, so the lock fills `_Check["<path>/<option id>"]` itself, by
shadowing `self.Register` on the dialog during `Register_Check`. Without that, a locked panel's
checkboxes stay clickable. Reuse the same registry for any dependency between option rows, such as
`xrr_rescue_medkit` under `xrr_rescue` ([wounded and rescue](player_sync.md#wounded-and-rescue)).

## Text in the reader's language

**The host sends keys, and each peer translates them.** Players may run different languages: the
config fingerprint skips the `[string_table]` section. Players run the same mod set (the fingerprint
checks the merged configs and script rewrites), so a string id names the same entry on both machines;
only its language differs. So wherever the data allows it, text crosses the wire as ids and is
resolved by the receiver.

**At rest, most text is already a key.**
- An NPC's name is `CSE_ALifeTraderAbstract::m_character_name_str`: a string id, or `first_id:lname_id`
  for a generated name. The senders ship that field, and the peer's mirror spawn runs `TranslateName`
  on it. A player avatar's `_str` is the nickname, which passes through unchanged.
- A map-spot hint that is a plain id translates at display time (`CMapLocation::GetHint`). Captures read
  `CMapLocation::GetHintRaw()`, so an id hint stays an id on the wire.

**Composed text is decompiled into parts** (`sync/xrr_news_i18n.*`). News is translated and composed in
Lua before it reaches the engine, so it cannot be un-translated afterwards. Instead:
1. **Host:** `CStringTable::translate` journals each translation (id → raw template) in a 512-entry
   ring (`xrr_note_translation`), while hosting a session. `TranslateName` fills a second, persistent
   map from translated name to its key (`xrr_note_name_translation`, capped at 8192). It fills at NPC
   load, before any session, so it has no session gate.
2. **Host:** at the send, `XrrNewsI18n::decompile` splits the composed string into parts: a literal; a
   string-table ref with its arguments (`%s` positional, `$key` named) and the host's rendered span; or
   a name key. It runs in the same call stack as the composition, so the journal is fresh.
3. **Host:** a part the journal misses is looked up verbatim in a reverse index of the whole string
   table (`CStringTable::getPData()`), split on glue (colour codes, `\n`, edge spaces). Exact equality
   only. This catches text composed before the journal ran, such as hints loaded from a save.
4. **Peer:** `XrrNewsI18n::rebuild` resolves each ref in its own string table and each name key through
   its own `TranslateName`. Any failure falls back to the host's rendered span, which is exactly the
   old behaviour.

Where it is used: `GAME_NEWS` caption and text; stash, smart-terrain and fast-travel hints in their
deltas and join bulks. A hint edited later travels the same way: `level.map_change_spot_hint`
(`level_script.cpp`) calls `xrr_on_lua_spot_hint_changed` → `XrrPdaSync::on_lua_spot_hint_changed`
(`sync/xrr_pda_sync.cpp`), which sends `MAP_SPOT_DELTA` sub-action `MAP_SPOT_HINT` with the parts. It
runs on the host with peers only, skips the host's own applies of remote changes, and sends nothing when
the raw text is unchanged. Two warfare texts are rebuilt by the peer from raw data instead: the capture tip, which carries
the smart's raw name on the `xrr:warfare_capture_tip` script event (`xrr_patch_warfare.script`), and the
circle hints (`OnWarfareSpotApplied`, fired from `sync/xrr_pda_sterrain.cpp`).

**For a Lua channel that carries composed text,** use `XrrNet():PackI18nText(s)` on the host and
`XrrNet():UnpackI18nText(s)` on the peer (`net/xrr_net_script.cpp`). Pack decompiles and hex-encodes
behind an `XRRI18N1:` prefix; unpack rebuilds in the local language, and passes anything without the
prefix through unchanged. The task-offer preview in `xrr_patch_quests.script` uses it.

**Text that stays in the sender's language,** correctly: chat, nicknames and renames, save names
(`HOST_GAME_SAVED`), and the label on a stash a peer deployed (`PEER_STASH_DEPLOY` carries it literal,
whether typed or the automatic "Stash of <nick>"). What a mixed-language peer still sees differently is
under [known gaps](#known-gaps).

## Decisions that stand

These are the project owner's decisions. Do not reverse them unprompted.

- **Tags:** no join-time replay of tags placed before a peer joined; two players tagging one entity at
  the same moment may briefly disagree; a recycled host id can re-anchor a stale tag until it expires.
- **Map arrow:** a GAMMA-specific size (GAMMA's minimap draws the local player as a 64 px chevron, so
  12 px may look small) and a per-faction tint (one spot entry per faction, as Milspec PDA's
  `map_spots_squadmates.xml` does) are both deferred until testers comment on the arrow.
- **Marks are anchored on ownerless point spots, not minted entities.** No id-pool cost, no host-only
  `script_zone`, no peer-local beacon.
- **Marks are saved in `m_data`,** not in a save chunk or the `.xrr_peers` sidecar. Unknown keys are
  ignored, so a save stays loadable without the feature, and Anomaly's handling of the `.scoc` (deletion,
  ironman) covers it. The sidecar holds peer state and is deleted when no peer record exists.
- **The host owns the board, every mark is shared, and the last write wins.** There are no private
  marks. A peer's owner field is never trusted; the host stamps it from the connection.
- **Focus has its own spot type and a white arrow,** not a tinted `quest_pointer`: Anomaly's
  `quest_pointer` texture is red, so a tint only darkens it and other players' arrows were near
  invisible.
- **Ping map icons stay untinted,** so map and world pings read the same. Only the arrow carries the
  owner's colour.
- **Icons and palette are config, append-only,** so a mod can add icons and colours without
  renumbering existing marks or players.
- **Task auto-select stays vanilla:** any given task becomes everyone's active task.
- **PAW is switched off, not shared.** Sharing PAW's own pins was designed (a host-owned board, peer
  edits as intents, each machine rendering through its own PAW) and dropped:
  - PAW anchors every free-position pin on a `script_zone` it mints itself. Only the host can mint, so
    a peer's pin silently fails, and every peer placement would need a host round trip.
  - The anchors cost ids and seed traffic: a PAW map ping mints about 300 `script_zone`s, and PAW leaks
    anchors after a reload.
  - It needed two structural changes for one mod (an off-level seed announce, a manifest-apply
    callback) plus a reconcile layer over PAW's internals: a hand-rolled substitute fighting the mod.
  - Point-spot marks give the same value on every machine, solo too, with nothing minted. Left on
    unshared, PAW's pins live on one machine and are lost on rejoin, and its menu and waypoint arrow
    compete with marks.

  Switching it off breaks no other GAMMA mod, per the design (not re-checked against the mod set): its
  readers (Fair Fast Travel, Milspec PDA's kill tracker, Interaction Dot Marks) check for `paw` first and
  ship their own Catspaw utility scripts.

  Nothing is re-registered after the switch-off: re-registering PAW's `save_state` would run its
  `script_zone_cleanup` on every save, which releases a-life objects on a peer.
- **Locale: lean over stale.** A peer's warfare circle hint drops the live sim numbers rather than show
  the host's add-time copy, which was stale minutes later anyway. Forwarding tip arguments as ids
  (`GAME_TIP_ID`) was built and dropped before commit: pre-composed surge and dynamic news never reach a
  tip function as a bare id, so the translation journal replaced it.

## Known gaps

- **Followed object (†, nothing here has run in-game):**
  - The waypoint frame is at `location_level="0"`, the same as smart-terrain spots, so on those the
    draw order is arbitrary. When the frame is on top, the right-click menu header falls back to the
    level name, and a left-click on it keeps following the object instead of picking the object's
    task.
  - A peer keeps its followed object through `clear()`. If a rejoin fails and the player then starts
    a new solo game, which runs no `load()`, the solo world follows whatever object has that id.
    Loading a solo save resets it.
  - A followed object always hides the task arrow, even on a level no level changer reaches from
    here, where its own off-level pointer has no route; then no arrow shows. A mark has the same
    gap: `Routable()` only asks for a nearest game vertex.
  - Removing the waypoint spot raises `on_map_location_removed` for a spot whose add raised nothing.
    No GAMMA mod listens to that callback.
- **Party panel:** a peer joining mid-session sees faction-fallback portraits for the other peers until
  their next `PLAYER_EQUIPPED`, because armour is not in the join bundle. A too-long name typed in the
  menu is capped where used, but the options field shows it raw until the next edit. The ellipsis cut uses
  a device-independent font on a `correct_ratio`'d element, so it may need tuning at some resolutions.
  A visible player-versus-NPC distinction is proposed, not built
  ([party_hud_player_distinction_options.md](../designs/features/party_hud_player_distinction_options.md)).
- **Squad marks:** the hint is the plain faction name; the rich `get_warfare_info` hint is deferred.
  The PDA-3 tier's faction comes from the first member's community, vanilla's from the squad's
  `player_id`; they differ only for a mixed squad. A member's attitude includes its rank and reputation,
  which a template-profile mirror rolls on its own.
- **Lua object spots:** `map_remove_all_object_spots` has no hook, unlike `map_add_object_spot` and
  `map_remove_object_spot` (`level_script.cpp`), so a host removal through it never reaches peers.
- **Stash marks:** a host save load rebuilds the peer's world (`handle_load_level`, `net/xrr_rpc_join.cpp`),
  so no stash spot survives one. A removal sent during a peer's level change reaches it at `WORLD`
  reach; `tools/xrr_test/tests/stash_spot_survives_transition.lua` passed at that reach with the host
  and one peer. Three players are not run †. A removal answering this peer's own pack-up returns the
  backpack at the first live frame, which can be before the host has handled its `CLIENT_READY`, so
  the backpack meets the known gap "an `ADD` recorded before `CLIENT_READY` is recorded without a
  promote" †.
- **Connection health:** no host broadcast of "player X is lagging" to the others.
- **Map marks:** a mark's alpha byte is ignored (the spot keeps its own alpha). A peer's add that the
  host refuses (board full, unknown icon, no level, invalid position) is dropped silently, and the
  peer's dialog shows no "full" message because `add` only reports the request as sent.
- **Pings:** an entity ping on an object this machine has no se-object for shows no map spot here.
  Accepted: the ping is about something near the pinger, and the 3D tag behaves the same.
- **PAW:** a PAW waypoint task already in the host's save stays, dormant, in its task list during a
  session. Pins placed solo are hidden in a session and come back in solo.
- **Locale.** A mixed-language peer still sees these in the host's language:
  - **News fallbacks.** A part that both the journal and the reverse index miss falls back to the
    host's rendered span: a template with arguments that a script translated once into a local at load
    (the journal records only while hosting, and the ring holds recent entries), text transformed after
    translation (upper-casing, truncation, substrings), and adjacent placeholders (`%s%s`), which
    `XrrNewsI18n` rejects as ambiguous. If an offender shows up: re-translate its ids to pre-warm the
    journal, or grow the ring.
  - **Warfare circle hints** carry no population, resource or timer lines on a peer: the STERRAIN
    entries carry only spot type, id and parts (`send_sterrain_add`, `append_sterrain_to_join_bulk`).
    They also refresh only when a base changes owner, because `sterrain_host_hint` skips `circle_*`
    spots, which the peer rebuilds itself. To close both: add the owning faction, the counts and a
    composer tag to the STERRAIN entries (stashed host-side by wrapping the four `get_*_info` composers
    in `smart_terrain_warfare.script`), let the peer call the installed composer, and re-fire the peer
    rebuild from the hint seam, throttled per smart. That is a payload change and needs a protocol bump.
  - **PDA ranking:** each entry's `name` travels literal (`pack_ranking_response`,
    `xrr_patch_pda.script`); `rank_name` and `rep_name` already travel as ids.
  - **PDA info:** the contact name and topic titles travel as the host stored them, in the item's
    `se_object` `info` key (item sync's SE_DATA path, `docs/guides/item_sync.md`) †.
