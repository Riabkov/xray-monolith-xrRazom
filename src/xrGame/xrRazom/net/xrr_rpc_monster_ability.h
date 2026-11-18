#pragma once
#include "xrCore/_types.h"
#include "../core/xrr_engine_bridge.h"

void xrr_tick_gravi_waves();

// Undoes the psy-hit and vampire blocks on the local actor and stops the
// telekinesis particles on mirrors.
void xrr_monster_ability_end_objects();
void xrr_monster_ability_release_sounds();
