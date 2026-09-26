#pragma once

// NPC-mirror spine roll (Q/E lean) from NET torso data. Mirror-only: peer
// avatars lean natively through CActor's r_torso bone chain.

class CObject;

// Idempotent; call on every state bulk until the visual has loaded.
void xrr_install_mirror_lean(CObject* mon);

// Call before a visual swap (it clears bone callbacks) and on destroy.
void xrr_invalidate_mirror_lean(u16 id);
