/* Hand-written stand-in for the config.h that upstream's configure generates
   for a default (no x86 RTCD) build, plus MSVC's SSE switches. */
#ifndef RNNOISE_CONFIG_H
#define RNNOISE_CONFIG_H

#define RNNOISE_BUILD
#define DISABLE_DEBUG_FLOAT 1

/* MSVC never defines __SSE__/__SSE2__; x86/x86_arch_macros.h derives them from
   these. Without them vec.h takes its generic path, which v0.2 cannot compile. */
#define OPUS_X86_MAY_HAVE_SSE
#define OPUS_X86_MAY_HAVE_SSE2

/* External names upstream leaves unprefixed, renamed the way nnet.h renames
   the rest. kf_factor and compute_bitrev_table also exist in libopus. */
#define kf_factor rnn_kf_factor
#define compute_bitrev_table rnn_compute_bitrev_table
#define compute_rnn rnn_compute_rnn
#define eband20ms rnn_eband20ms
#define init_rnnoise rnn_init_rnnoise

#endif
