#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
class  CSE_Abstract;

// Host-authoritative replication for non-item dynamic visuals: anything
// CSE_PHSkeleton-derived that is neither an item nor a creature (destroyable-hull
// debris, physic props, lamps, vehicles).

bool xrr_is_world_object_se(CSE_Abstract* se);

// Beds are the stash channel's; this channel and the world seed both exclude them.
bool xrr_is_sleep_deployable_section(pcstr sec);

// Host: a seed fixture goes out as a seed delta, a world object as WORLD_OBJECT_SPAWN.
void xrr_on_world_object_online(u16 object_id);

void xrr_on_world_object_destroy(u16 object_id);

// Host: the host's copy going offline releases the peer's mirror too.
void xrr_on_world_object_offline(u16 object_id);

void xrr_handle_world_object_spawn (XrrReader& rd);
void xrr_handle_world_object_remove(XrrReader& rd);

// Every frame: applies the deferred spawn transforms.
void xrr_world_objects_tick();

// Bookkeeping only: session end kicks the peer to the menu, and net_Stop/Unload
// destroys these mirrors.
void xrr_world_objects_clear();

void xrr_world_objects_reset_maps();
