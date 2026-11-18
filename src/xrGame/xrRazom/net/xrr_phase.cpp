#include "stdafx.h"
#include "xrr_phase.h"
#include "../core/xrr_engine_bridge.h"

int g_xrr_phase_assert = 1;

void xrr_phase_log(pcstr machine, pcstr from, pcstr to, pcstr why, bool legal)
{
    if (legal)
    {
        Msg("[xrRazom][phase] %s %s -> %s (%s)", machine, from, to, why);
        return;
    }

    string512 line;
    xr_sprintf(line, "![xrRazom][phase] illegal edge: %s %s -> %s (%s) - taken", machine, from, to, why);
    Msg("%s", line);
    if (g_xrr_phase_assert)
        R_ASSERT2(false, line);
}
