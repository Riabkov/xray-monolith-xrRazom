#pragma once
#include "xrCore/_vector3d.h"           // Fvector
#include "xrCore/_stl_extensions.h"     // xr_string, xr_vector

struct XrrReader;

// ── Co-op ping/tag sync (PLAYER_TAG) ─────────────────────────────────────────
//
// A player aims at an NPC/monster or a world spot and presses the kXRR_TAG
// bind; every machine in the session shows a floating tag there.  Rules:
//   • one tag per owner — a new PLACE replaces the owner's previous tag
//   • one tag per target — tagging an entity/spot someone else tagged
//     replaces their tag (last tagger wins)
//   • re-tagging your own current target removes it (toggle)
//   • entity tags follow the entity and die with it; spot tags are static
//   • expiry runs per-machine from receive time (duration from the tagger's
//     MCM setting travels in the message; 0 = until replaced)
//
// All state lives on the main thread: mutations come from the keypress
// (CActor::IR_OnKeyboardPress) and the RPC dispatch (XrrNetManager::update),
// pruning + reads from xrr_render_tags (CHUDManager::RenderUI) — never from
// the alife secondary thread.

struct XrrTag
{
    u64       owner{ 0 };       // tagger identity: 0 = host, else peer snetid
    xr_string nick;             // tagger display name (carried on the wire)
    u8        kind{ 0 };        // 0 = spot, 1 = entity
    u8        hostile{ 0 };     // 1 = red (enemy), 0 = yellow (neutral)
    u16       host_id{ 0 };     // entity tags: host-space entity id
    Fvector   pos{};            // spot tags: world position
    u32       expire_at{ 0 };   // Device.dwTimeGlobal deadline (ms); 0 = never
};

// Live registry — render-side iteration + pruning (main thread only).
xr_vector<XrrTag>& xrr_tags();

// kXRR_TAG pressed (CActor::IR_OnKeyboardPress).  Resolves the crosshair
// target from the per-frame camera pick, applies the place/remove locally and
// sends PLAYER_TAG.  No-op outside an active session.
void xrr_tag_keypress();

// Parse + apply an inbound PLAYER_TAG payload.  Returns false on a malformed
// payload (caller must not relay it).  A spot tag for another level parses ok
// (relayable) but is not applied locally.
bool xrr_tag_apply_wire(XrrReader& rd);

// Drop all tags + release render resources.  Called from end_session and on
// level transition (entity host-ids and spot positions don't survive either).
void xrr_tags_clear();

// Release the icon shaders + head-bone cache (xrr_tag_render.cpp).  Invoked
// by xrr_tags_clear so render resources never outlive the session.
void xrr_tag_render_destroy();
