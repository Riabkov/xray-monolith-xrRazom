#pragma once
#include <steam/steamnetworkingtypes.h>

struct lua_State;
struct XrrReader;
class  XrrNetManager;

// Shared PDA encyclopedia (craft recipes / manuals + articles).
//
// Craft & cooking recipes are gated on encyclopedia NOTES: reading a manual
// (item_recipe.func_recipe) fires actor_on_interaction →
// ui_pda_encyclopedia_tab.unlock_note("encyclopedia__notes_<sec>"), and the
// workshop/cooking UIs re-check is_unlocked_note live on every open.
// Articles unlock the same way via unlock_article. Both persist only in the
// host save (m_data.game_statistics.actor_notes/actor_articles), so this
// sync makes the whole encyclopedia team-shared AND host-persisted: a peer's
// read lands on the host via the delta (host's vanilla save_state persists
// it), and the join bulk restores the shared set to every joining peer.
//
// State lives entirely in Lua (xrr_patch_encyclopedia.script wraps the two
// unlock functions); this module is a thin transport like XrrRouteSync.
// Loop-freedom is structural — the Lua apply callbacks call the SAVED
// original unlock fns, never the wrapped ones, so an applied section never
// re-enters the outbound wrapper.
//
// JOIN_ENCYCLOPEDIA    — host → joining peer, Phase B bulk. u16 count +
//                        count × section. Apply is fully silent.
// ENCYCLOPEDIA_UNLOCKED — any↔any mid-game delta. Notes notify recipients
//                        (vanilla PDA-note indicator), articles apply
//                        silently. Host re-broadcasts to all peers except
//                        the sender.

namespace XrrEncyclopediaSync
{
    // Host-side: read Lua _G.xrr_collect_encyclopedia() (flat array of
    // unlocked section strings, notes + articles) and emit one
    // JOIN_ENCYCLOPEDIA packet to a joining peer. No-op if the collector is
    // missing or there is nothing to send.
    void emit_join_bulk(HSteamNetConnection conn, u64 netid, lua_State* L);

    // Peer-side receiver for JOIN_ENCYCLOPEDIA. Reads u16 count + sections,
    // builds a Lua array of strings, and calls _G.OnEncyclopediaBulk(sections).
    void handle_join_bulk(XrrReader& rd, lua_State* L);

    // Bidirectional receiver for ENCYCLOPEDIA_UNLOCKED. Reads u16 count +
    // sections and calls _G.OnEncyclopediaUnlocked(section) for each. On the
    // host it also re-broadcasts each section to every peer except `sender`.
    void handle_unlocked(XrrReader& rd, lua_State* L, HSteamNetConnection sender);

    // Outbound ENCYCLOPEDIA_UNLOCKED delta; same fan-out as ACHIEVEMENT_EARNED. No
    // reflexive guard needed — the Lua apply path calls the saved original
    // unlock_note/unlock_article, so it never re-enters the outbound wrapper.
    void send_unlocked(XrrNetManager* mgr, pcstr section,
                       HSteamNetConnection originator = k_HSteamNetConnection_Invalid);
}
