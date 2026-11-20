#include "stdafx.h"
#include "xrr_info_filter.h"

namespace xrr::infofilter
{
namespace
{
    // Per-machine state. Replicated, a name re-derived from each machine's own
    // actor churns: every arrival rebuilds the other player's open talk window.
    const char* const kLocalInfoPortions[] =
    {
        // Actor-menu window flags: ui_ semantics without the prefix. Closing
        // disables the same name, so there is no *_closed portion to list.
        "inventory_wnd_open",
        "trade_wnd_open",
        "upgrade_wnd_open",
        "body_search_wnd_open",
        "dialog_wnd_open",

        // Sleep / physical state
        "actor_is_sleeping",
        "sleep_active",
        "tutorial_sleep",
        "force_slp",
        "force_slp2",
        // Replicated, it makes the other player immune too.
        "anabiotic_in_process",

        // Re-derived from each machine's own actor position
        "jup_b32_scanner_can_place",
        "zat_b18_reset_memory",

        // Per-machine one-shot latches
        "tourist_achievement_delay",
        "new_game_into_the_world",
        "ironman_flag_off",
        "ironman_flag_died",
        "diff_gameplay_flag_change",
        "diff_economy_flag_change",
        "jup_a10_avtosave",
        // The peer sets this itself: its inventory is host-restored.
        "start_equippment_handled",
        // A -dbg launch; replicated, it disqualifies the other player's hardcore
        // achievement.
        "debug_mode_flag_on",
        "remove_outfits_hack",   // bind_stalker_ext's first-load latch

        // Barrier defense: coupled to host-only mdata, so a peer copy walks
        // tasks_defense into a nil-state deref. barrier_defense_*_finished must
        // replicate: it gates the peer's hand-in dialog with Lukash.
        "barrier_defense_zombie_first_spawn",
        "barrier_defense_zombie_announced",
        "barrier_defense_monolith_first_spawn",
        "barrier_defense_monolith_announced",

        // Cordon intro scene flag, given and cleared rapidly
        "esc_skip_angry",

        // Door-state toggles no door logic reads back. A door that reads its own
        // toggle (pri_a16's paired leaves) must sync it: LOGIC_SECTION carries no effects.
        "jup_b41_inner_door_open",
        "jup_b41_outer_door_open",
        "yan_smart_terrain_6_4_inner_door_open",
        "yan_smart_terrain_6_4_outer_door_open",

        // Sidorovich greet/farewell VO latches, armed from own-actor distance
        "esc_trader_hello_played",
        "esc_trader_bye_played",
        "esc_trader_hello_search_played",
        "esc_trader_bye_search_played",
        "esc_player_sleeps",

        // GAMMA: Cypret's SafeSpawn, "my actor just transitioned"
        "safespawn_active_on_transition",
    };

    xr_vector<xr_string>& extras()
    {
        static xr_vector<xr_string> s_extras;
        return s_extras;
    }
}

bool is_local(pcstr name)
{
    if (!name || !*name) return false;

    // Vanilla reserves the ui_ prefix for transient window state.
    if (name[0] == 'u' && name[1] == 'i' && name[2] == '_') return true;

    for (const char* local : kLocalInfoPortions)
        if (0 == xr_strcmp(local, name)) return true;

    for (const auto& extra : extras())
        if (extra == name) return true;

    return false;
}

void block(pcstr name)
{
    if (!name || !*name) return;
    // Callers register from on_game_start, which re-fires on every load.
    if (is_local(name)) return;
    extras().emplace_back(name);
}
}
