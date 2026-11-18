#include "stdafx.h"
#include "xrr_lifetime.h"

// Zero-initialised before any dynamic initialiser, so registration order across
// translation units does not matter.
static XrrLifetimeEntry* s_heads[4];

static pcstr lifetime_name(XrrLifetime life)
{
    switch (life)
    {
    case XrrLifetime::Level:   return "level";
    case XrrLifetime::Objects: return "objects";
    case XrrLifetime::World:   return "world";
    case XrrLifetime::Session: return "session";
    }
    return "?";
}

void xrr_lifetime_register(XrrLifetime life, XrrLifetimeEntry& e)
{
    XrrLifetimeEntry*& head = s_heads[static_cast<u8>(life)];
    e.next = head;
    head = &e;
}

void xrr_lifetime_end(XrrLifetime life)
{
    u32 n = 0;
    for (XrrLifetimeEntry* e = s_heads[static_cast<u8>(life)]; e; e = e->next, ++n)
        e->reset(e);
    Msg("[xrRazom] lifetime end: %s (%u entries)", lifetime_name(life), n);
}
