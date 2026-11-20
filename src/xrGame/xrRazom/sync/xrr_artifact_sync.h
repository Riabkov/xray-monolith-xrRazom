#pragma once
#include "../core/xrr_buf.h"

struct lua_State;
struct XrrUp;
struct XrrDown;
struct XrrHost;

void xrr_artifact_pos_host_tick(XrrHost& host, u32 dt_ms);
void xrr_handle_artifact_pos(XrrReader& rd);

void xrr_artifact_register(u16 id);
void xrr_artifact_unregister(u16 id);

void xrr_on_artifact_revealed(u16 id);
void xrr_handle_artifact_reveal_up(XrrUp& up);
void xrr_handle_artifact_reveal_down(XrrDown& down);
void xrr_reveal_keepalive(u16 id);

void xrr_on_detector_beep();
void xrr_handle_detector_beep_up(XrrUp& up);
void xrr_handle_detector_beep_down(XrrDown& down);

void xrr_artifact_end_level();
void xrr_artifact_release_sound();

bool xrr_is_remote_reveal(u16 id);

// JOIN_ARTIFACT_PATHS entry: one wild artifact's FollowByPath assignment.
struct XrrArtifactPathWire
{
    u32        host_id { 0 };
    XrrStrView path    { "", 0 };   // borrowed: Lua stack or message buffer, never outlives the handler
    u16        waypoint{ 0 };
    float      force_xz{ 0.f };
    float      force_y { 0.f };

    void write(XrrWriter& writer) const
    {
        writer.w_u32(host_id);
        writer.w_str(path);
        writer.w_u16(waypoint);
        writer.w_f32(force_xz);
        writer.w_f32(force_y);
    }

    bool read(XrrReader& rd)
    {
        host_id  = rd.r_u32();
        path     = rd.r_str();
        waypoint = rd.r_u16();
        force_xz = rd.r_f32();
        force_y  = rd.r_f32();
        return rd.good();
    }
};

// Pulls the next five values off the flat table at the top of L's stack and
// writes them in the same call: the path is borrowed from the stack.
void xrr_write_artifact_path_entry(lua_State* L, int& idx, XrrWriter& writer);
