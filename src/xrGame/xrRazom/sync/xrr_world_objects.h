#pragma once
#include <steam/steamnetworkingtypes.h>

struct XrrReader;
class  CSE_Abstract;

// Host-authoritative replication for non-item dynamic visuals: anything
// CSE_PHSkeleton-derived that is neither an item nor a creature (destroyable-hull
// debris, physic props, lamps, vehicles).

bool xrr_is_world_object_se(CSE_Abstract* se);

// Host: online and offline edges voice only what creation rows don't carry (unsaved
// objects, debris); going offline releases the peer's copy.
void xrr_on_world_object_online(u16 object_id);

void xrr_on_world_object_destroy(u16 object_id);

void xrr_on_world_object_offline(u16 object_id);

void xrr_handle_world_object_spawn (XrrReader& rd);
void xrr_handle_world_object_remove(XrrReader& rd);

// Every frame: applies the deferred spawn transforms.
void xrr_world_objects_tick();
