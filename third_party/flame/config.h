/* What LAME's configure would write for x86-64 Windows with llvm-mingw, encoder only (no decoder). */
#ifndef LAME_CONFIG_H
#define LAME_CONFIG_H

#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIMITS_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define STDC_HEADERS 1

/* The routines are chosen by the processor at run time. */
#define HAVE_SSE2_INTRINSICS 1
#define HAVE_AVX2_INTRINSICS 1
#define HAVE_AVX512_INTRINSICS 1

#define LAME_LIBRARY_BUILD 1
#define PACKAGE "lame"
#define TAKEHIRO_IEEE754_HACK 0
#define USE_FAST_LOG 1

typedef float ieee754_float32_t;
typedef double ieee754_float64_t;

#endif
