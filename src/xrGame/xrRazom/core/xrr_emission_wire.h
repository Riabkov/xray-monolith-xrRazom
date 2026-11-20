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

    void write(XrrWriter& w) const
    {
        w.w_u16(static_cast<u16>(year));
        w.w_u8 (static_cast<u8> (month));
        w.w_u8 (static_cast<u8> (day));
        w.w_u8 (static_cast<u8> (hour));
        w.w_u8 (static_cast<u8> (minute));
        w.w_u8 (static_cast<u8> (second));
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

    void write(XrrWriter& w) const
    {
        w.w_bool(is_psy);
        w.w_bool(active);
        inited.write(w);
        w.w_u32(delta);
        last.write(w);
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
