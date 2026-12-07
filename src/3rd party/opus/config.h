/* Hand-written stand-in for the config.h that upstream's CMake generates for
   an x64 MSVC float build, plus the defines CMake passes on the command line. */
#ifndef OPUS_CONFIG_H
#define OPUS_CONFIG_H

#define PACKAGE_VERSION "1.5.2"

#define OPUS_BUILD
#define USE_ALLOCA
#define ENABLE_HARDENING
#define HAVE_LRINT 1
#define HAVE_LRINTF 1

/* Every x64 CPU has SSE and SSE2, so these paths are compiled in without
   runtime CPU detection; SSE4.1/AVX2 would need RTCD and per-file /arch. */
#define OPUS_X86_MAY_HAVE_SSE
#define OPUS_X86_PRESUME_SSE
#define OPUS_X86_MAY_HAVE_SSE2
#define OPUS_X86_PRESUME_SSE2

#endif
