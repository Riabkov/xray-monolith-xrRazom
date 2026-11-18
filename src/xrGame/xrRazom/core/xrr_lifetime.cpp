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

void xrr_lifetime_register(XrrLifetime life, XrrLifetimeEntry& entry)
{
    XrrLifetimeEntry*& head = s_heads[static_cast<u8>(life)];
    entry.next = head;
    head = &entry;
}

void xrr_lifetime_end(XrrLifetime life)
{
    u32 count = 0;
    for (XrrLifetimeEntry* entry = s_heads[static_cast<u8>(life)]; entry; entry = entry->next, ++count)
        entry->reset(entry);
    Msg("[xrRazom] lifetime end: %s (%u entries)", lifetime_name(life), count);
}
