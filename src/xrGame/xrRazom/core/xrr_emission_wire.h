#pragma once
// The surge / psi-storm state a host hands its peers (EMISSION, and the tail of
// EMISSION_SYNC_WITH for a joiner). `inited` is the phase of a running emission;
// `delta` + `last` is the countdown to the next one, shipped even at rest;
// last.year == 0 means the host has no schedule.
// Times cross as components, never as an offset: generate_time() rejects a negative one.
#include "xrr_buf.h"

struct XrrGameTimeAnchor
{
    u32 year{ 0 }, month{ 0 }, day{ 0 }, hour{ 0 }, minute{ 0 }, second{ 0 };

    void write(XrrWriter& writer) const
    {
        writer.w_u16(static_cast<u16>(year));
        writer.w_u8 (static_cast<u8> (month));
        writer.w_u8 (static_cast<u8> (day));
        writer.w_u8 (static_cast<u8> (hour));
        writer.w_u8 (static_cast<u8> (minute));
        writer.w_u8 (static_cast<u8> (second));
    }

    void read(XrrReader& rd)
    {
        year = rd.r_u16(); month = rd.r_u8(); day = rd.r_u8();
        hour = rd.r_u8();  minute = rd.r_u8(); second = rd.r_u8();
    }
};

struct XrrEmissionWire
{
    bool              is_psy{ false };
    bool              active{ false };
    XrrGameTimeAnchor inited;
    u32               delta { 0 };     // game seconds
    XrrGameTimeAnchor last;

    void write(XrrWriter& writer) const
    {
        writer.w_bool(is_psy);
        writer.w_bool(active);
        inited.write(writer);
        writer.w_u32(delta);
        last.write(writer);
    }

    void read(XrrReader& rd)
    {
        is_psy = rd.r_bool();
        active = rd.r_bool();
        inited.read(rd);
        delta = rd.r_u32();
        last.read(rd);
    }
};
