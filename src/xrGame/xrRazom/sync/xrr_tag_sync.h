#pragma once
#include "xrCore/_vector3d.h"
#include "xrCore/_stl_extensions.h"

struct XrrReader;

// Co-op ping/tag sync (PLAYER_TAG): one tag per owner and one per target, last
// tagger wins. All state is main-thread only, never touched from the alife thread.

struct XrrTag
{
    u64       owner{ 0 };       // tagger identity: 0 = host, else peer snetid
    xr_string nick;             // tagger display name
    u8        kind{ 0 };        // 0 = spot, 1 = entity
    u8        hostile{ 0 };     // 1 = red (enemy), 0 = yellow (neutral)
    u16       host_id{ 0 };     // entity tags: host-space entity id
    Fvector   pos{};            // spot tags: world position
    xr_string level;            // spot tags: the level pos belongs to
    bool      map_only{ false };// spot tag on another level: a map spot, no 3D tag
    u32       expire_at{ 0 };   // Device.dwTimeGlobal deadline (ms); 0 = never
    u32       arrow_until{ 0 }; // map arrow on until then; 0 = off
    u32       color{ 0 };       // the owner's colour on the map arrow; 0 until the roster has it
};

// xrr_tag_update owns the lifetime.
const xr_vector<XrrTag>& xrr_tags();

// No-op outside an active session.
void xrr_tag_keypress();

// Returns false on a malformed payload (caller must not relay it).
bool xrr_tag_apply_wire(XrrReader& rd);

// Every frame: expiry and death drop, each tag's map spot style, the ping arrows.
void xrr_tag_update();

// Level transition: entity ids don't survive it; a spot tag carries its level and stays.
void xrr_tags_end_level();
void xrr_tags_end_session();

// Icon shaders + head-bone cache; called by both of the above.
void xrr_tag_render_destroy();
