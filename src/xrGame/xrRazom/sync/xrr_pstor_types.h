#pragma once

// Typed-value tags of the pstor wire format.
// u8 is provided by stdafx.h in every including TU.
enum : u8
{
    PSTOR_NIL    = 0,
    PSTOR_BOOL   = 1,
    PSTOR_NUMBER = 2,
    PSTOR_STRING = 3,
    PSTOR_TABLE  = 4,
};
