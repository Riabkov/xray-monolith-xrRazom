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
    u32       expire_at{ 0 };   // Device.dwTimeGlobal deadline (ms); 0 = never
};

// The renderer prunes expired tags from here.
xr_vector<XrrTag>& xrr_tags();

// No-op outside an active session.
void xrr_tag_keypress();

// Returns false on a malformed payload (caller must not relay it). A spot tag
// for another level parses ok (relayable) but is not applied locally.
bool xrr_tag_apply_wire(XrrReader& rd);

// Also on level transition: entity ids and spot positions don't survive it.
void xrr_tags_clear();

// Icon shaders + head-bone cache; called by xrr_tags_clear.
void xrr_tag_render_destroy();
