# libopus 1.5.2 (vendored)

- Source: https://github.com/xiph/opus/releases/tag/v1.5.2 — `opus-1.5.2.tar.gz`
- sha256: `65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1`
- Licence: BSD 3-clause, see `COPYING`.

Every file under `celt/`, `silk/`, `src/` and `include/`, and `COPYING`, is
unmodified from the tarball (stored with its LF line endings). Authored here: `config.h`, `opus.vcxproj`, `opus.vcxproj.filters` and
this README.

## What is kept

The float build's sources as listed by upstream's `celt_sources.mk`
(`CELT_SOURCES`), `silk_sources.mk` (`SILK_SOURCES`, `SILK_SOURCES_FLOAT`) and
`opus_sources.mk` (`OPUS_SOURCES`, `OPUS_SOURCES_FLOAT`), plus the SSE/SSE2
files `celt/x86/pitch_sse.c`, `celt/x86/pitch_sse2.c`, `celt/x86/vq_sse2.c`.
Headers are exactly those the compiler opens for that set.

Left out: `dnn/` (deep PLC, DRED, OSCE and their model data), fixed-point,
ARM/MIPS, the SSE4.1/AVX2 files and runtime CPU detection, tests, demos, docs
and the autotools/CMake/meson build files.

## Build options

Equivalent to upstream's CMake build for x64 MSVC with `OPUS_X86_MAY_HAVE_SSE4_1`
and `OPUS_X86_MAY_HAVE_AVX2` off (a configuration upstream's CMake supports;
with no SIMD level left to detect it adds no runtime CPU detection):

| Define | Why |
|---|---|
| `OPUS_BUILD`, `HAVE_CONFIG_H` | building the library itself |
| `USE_ALLOCA` | MSVC C has no VLAs; CMake picks this for MSVC |
| `ENABLE_HARDENING` | upstream default (`OPUS_HARDENING=ON`); the decoder reads network input |
| `HAVE_LRINT`, `HAVE_LRINTF` | MSVC's `math.h` has both |
| `OPUS_X86_MAY_HAVE_SSE[2]`, `OPUS_X86_PRESUME_SSE[2]` | baseline on every x64 CPU; upstream presumes these on x64 too |
| `PACKAGE_VERSION "1.5.2"` | `opus_get_version_string()` |

Not enabled: SSE4.1/AVX2 (upstream's default adds them behind runtime CPU
detection, with `/arch:AVX2` on the AVX2 files), fixed point, custom modes,
DRED/OSCE/deep PLC. Compiled as C11 with `/GS`, matching upstream's MSVC flags.

## Updating

Replace the files above from the new tarball, re-derive the source list from
the `*_sources.mk` files, and re-run `cl /Zs /showIncludes` over it to get the
header set.
