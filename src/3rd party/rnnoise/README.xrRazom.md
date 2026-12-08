# RNNoise 0.2 (vendored)

- Source: https://github.com/xiph/rnnoise/releases/tag/v0.2 — `rnnoise-0.2.tar.gz`
- sha256: `90fce4b00b9ff24c08dbfe31b82ffd43bae383d85c5535676d28b0a2b11c0d37`
- Licence: BSD 3-clause, see `COPYING`.

Every file under `src/` and `include/`, and `COPYING`, is unmodified from the
tarball (stored with its LF line endings). Authored here: `config.h`,
`rnnoise.vcxproj`, `rnnoise.vcxproj.filters` and this README.

## What is kept

The library sources as listed by upstream's `Makefile.am` (`RNNOISE_SOURCES`),
which include the default model `src/rnnoise_data.c` as shipped in the release
tarball (tag v0.2's `model_version` names model `0b50c45`). Its weights are
1,398,788 bytes of `const` data (int8 GRU/conv matrices plus float biases,
scales and the two float dense layers). Headers are exactly those the compiler
opens for that set.

Left out: the x86 runtime CPU detection and its SSE4.1/AVX2 files
(`src/x86/*.c`, `x86cpu.h`, `dnn_x86.h`), the NEON path, the training and
weight-dump tools (`dump_features.c`, `write_weights.c`), the example, docs and
the autotools build files. Upstream's README offers a smaller
`rnnoise_data_little.c` model; the release tarball does not contain it.

## Build options

Equivalent to upstream's `./configure` defaults (x86 RTCD off), compiled with
the same MSVC flags as `src/3rd party/opus`:

| Define | Why |
|---|---|
| `HAVE_CONFIG_H`, `RNNOISE_BUILD` | building the library itself |
| `DISABLE_DEBUG_FLOAT` | configure's default; no v0.2 source reads it |
| `OPUS_X86_MAY_HAVE_SSE[2]` | `x86/x86_arch_macros.h` turns them into `__SSE__`/`__SSE2__`, which MSVC never defines; without them `vec.h` takes its generic path, which does not compile in v0.2 (it includes a missing `os_support.h`) |

The vector code is `vec_avx.h`: SSE2 emulation of the 256-bit operations in
the plain configurations, the real AVX float path where the project's
`Release-AVX` configuration sets `/arch:AVX` (as opus does). The int8 products
use the SSE2 path in both, since MSVC defines neither `__SSSE3__` nor
`__AVX2__` there.

## Symbol renames

Upstream's `nnet.h` already prefixes its DNN helpers with `rnn_` so they do not
collide with libopus. `config.h` renames the five external names it leaves
unprefixed the same way: `kf_factor`, `compute_bitrev_table`, `compute_rnn`,
`eband20ms`, `init_rnnoise`. Every `.c` includes `config.h` first, so the
renames apply to definitions and uses alike. Of these, `kf_factor` and
`compute_bitrev_table` are also defined by libopus's `celt/kiss_fft.c`, though
only under `CUSTOM_MODES`, which the vendored opus build leaves off. With the
renames, every external name the library defines starts with `rnn_` or
`rnnoise_`, and libopus defines none with either prefix.

## Updating

Replace the files above from the new tarball, re-derive the source list from
`Makefile.am`, re-run `cl /Zs /showIncludes` over it to get the header set,
and re-check the external names against libopus.
