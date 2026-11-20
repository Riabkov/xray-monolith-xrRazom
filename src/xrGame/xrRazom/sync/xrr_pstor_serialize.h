#pragma once
#include "../core/xrr_buf.h"

struct lua_State;

// Writer-side utilities

void pstor_patch_u16    (xr_vector<u8>& buf, size_t offset, u16 value);

// Write a Lua string (may contain embedded nulls) as a u16-length-prefixed blob.
void pstor_write_lua_str(XrrWriter& writer, const char* text, size_t len);

// Writer: Lua → wire

// Filter for the NPC-pstor dialog-lock snapshot only.
bool pstor_strip_key(const char* key, size_t len);

void pstor_write_value(XrrWriter& writer, lua_State* L, int idx, int depth_left = 3);

// As pstor_write_value, but a CTime writes as { __xrr_ctime = { Y, M, D, h, m, s, ms } }.
void pstor_write_mdata_value(XrrWriter& writer, lua_State* L, int idx, int depth_left);

// Reader: wire → Lua

void pstor_read_value(XrrReader& rd, lua_State* L);

// False on a malformed stream.
bool pstor_skip_value(XrrReader& rd);

// save_var(db.actor, key, value). The value is consumed even when this returns
// false, which it does before the actor exists.
bool pstor_apply_actor_var(lua_State* L, const char* key, size_t klen, XrrReader& rd);

// Reader: wire → shape

// Copies one value minus the magnitude of every number used as a value (keys stay
// whole), so a hash of it detects any change but numeric drift. False on a
// malformed or too-deep stream, leaving out as junk.
bool pstor_copy_value_shape(XrrReader& rd, xr_vector<u8>& out);
