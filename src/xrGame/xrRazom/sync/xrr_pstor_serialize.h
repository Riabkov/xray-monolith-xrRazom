#pragma once
#include "../core/xrr_buf.h"

struct lua_State;

// ── Writer-side utilities (also used by xrr_join_sync.cpp) ───────────────────

// Patch a u16 count in-place at a previously-reserved offset.
void pstor_patch_u16    (xr_vector<u8>& buf, size_t offset, u16 value);

// Write a Lua string (may contain embedded nulls) as a u16-length-prefixed blob.
void pstor_write_lua_str(XrrWriter& w, const char* s, size_t len);

// ── Writer: Lua → wire ────────────────────────────────────────────────────────

// Returns true if this top-level pstor key should be excluded from the NPC-pstor
// dialog-lock snapshot (its only caller). Actor-pstor keys classify through the
// ESSENTIALS allowlist in xrr_pstor_essentials.h instead.
bool pstor_strip_key(const char* k, size_t n);

// Recursively serialise a Lua value at stack index idx into w.
// depth_left prevents runaway on pathological tables.
void pstor_write_value(XrrWriter& w, lua_State* L, int idx, int depth_left = 3);

// ── Reader: wire → Lua ────────────────────────────────────────────────────────

// Reads one typed value from the wire and pushes it onto the Lua stack.
// Wave 5 removed the id-field rewrite this used to carry (target_id / item_2_id
// / squad_id were rewritten through the avatar id table): a host id IS the local
// id now, so the rewrite was the identity function.
void pstor_read_value(XrrReader& rd, lua_State* L);

// Reads one PSTOR value from rd and applies it as save_var(db.actor, key, v).
// Returns true when actually applied; false (consuming the value) when
// db.actor / save_var are missing — safe pre-actor. Shared by the
// JOIN_ACTOR_PSTOR apply and the PEER_PSTOR bucket restore.
bool pstor_apply_actor_var(lua_State* L, const char* key, size_t klen, XrrReader& rd);

// ── Reader: wire → shape ──────────────────────────────────────────────────────

// Copies one pstor value from rd into out byte for byte, MINUS the magnitude of
// every number used as a value. Two streams whose numbers merely drifted copy
// alike, so a hash of the result answers "did anything but a magnitude move?".
// A number used as a table KEY is identity, not magnitude, and is copied whole.
// Returns false on a malformed stream, leaving out junk, and on nesting past a
// fixed bound — a stream this side did not write must not recurse without one.
bool pstor_copy_value_shape(XrrReader& rd, xr_vector<u8>& out);
