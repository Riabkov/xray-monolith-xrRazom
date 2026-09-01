#pragma once

// Typed-value tags for the JOIN_ACTOR_PSTOR wire format.
// Writer and reader both live in xrr_pstor_serialize.cpp.
// u8 is provided by stdafx.h in every including TU.
enum : u8
{
    PSTOR_NIL    = 0,
    PSTOR_BOOL   = 1,
    PSTOR_NUMBER = 2,
    PSTOR_STRING = 3,
    PSTOR_TABLE  = 4,
};
