#pragma once
// A section name plus where in the world it sits: the shared middle of the task
// shadow meta (TASK_UPDATE, TASK_ENEMY_SPOT, JOIN_TASKS) and of the stash spot
// (MAP_SPOT_DELTA/STASH_ADD, JOIN_STASH_SPOTS).
// Empty section + zeros is a task's ordinary "no shadow" sentinel, but an error for a stash.
// section is borrowed (a live CSE's name, or the message buffer); never keep one past its handler.
#include "xrr_buf.h"

struct XrrSectionPlacement
{
    XrrStrView section{ "", 0 };
    Fvector    pos    { 0.f, 0.f, 0.f };
    u32        lvid   { 0 };
    u16        gvid   { 0 };

    void write(XrrWriter& writer) const
    {
        writer.w_str(section);
        writer.w_vec3(pos);
        writer.w_u32(lvid);
        writer.w_u16(gvid);
    }

    bool read(XrrReader& rd)
    {
        section = rd.r_str();
        pos     = rd.r_vec3();
        lvid    = rd.r_u32();
        gvid    = rd.r_u16();
        return rd.good();
    }
};
