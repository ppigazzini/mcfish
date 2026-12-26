#include "version.h"

#include <stdarg.h>
#include <stdio.h>

// Answer `compiler` in upstream's SHAPE: a leading blank line, four fields aligned
// on a 27-column label, and a trailing blank line (misc.cpp compiler_info).
//
// The CONTENT has to differ -- clang built this, not g++, and the ISA set is this
// tree's own -- but the LAYOUT is upstream's, because a bug report pastes this block
// verbatim and a reader should not have to learn a second layout to read it.
//
// The feature list is upstream's ORDER, not the compiler's: widest first, then BMI2,
// then the narrowing SSE tiers, POPCNT last. Each entry is gated on the macro the
// compiler defines for the flag build.sh passed, so the line describes THIS binary
// rather than what the tier is nominally supposed to have.
// Append to BUF at *POS, never past LEN. One helper so the block below reads as the
// sequence of fields it is rather than as bounds arithmetic.
[[gnu::format(printf, 4, 5)]] static void
append(char *buf, size_t len, size_t *pos, const char *fmt, ...) {
    if (*pos >= len)
        return;
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(buf + *pos, len - *pos, fmt, args);
    va_end(args);
    if (n > 0)
        *pos += (size_t) n < len - *pos ? (size_t) n : len - *pos - 1;
}

void version_compiler_info(char *buf, size_t buf_len) {
    size_t pos = 0;
    buf[0] = '\0';

    append(buf, buf_len, &pos, "\nCompiled by                : ");
#if defined(__clang__)
    append(buf, buf_len, &pos, "clang++ %d.%d.%d", __clang_major__, __clang_minor__,
           __clang_patchlevel__);
#elif defined(__GNUC__)
    append(buf, buf_len, &pos, "g++ (GNUC) %d.%d.%d", __GNUC__, __GNUC_MINOR__,
           __GNUC_PATCHLEVEL__);
#else
    append(buf, buf_len, &pos, "Unknown compiler (unknown version)");
#endif
#if defined(__linux__)
    append(buf, buf_len, &pos, " on Linux");
#elif defined(__APPLE__)
    append(buf, buf_len, &pos, " on Apple");
#elif defined(_WIN64)
    append(buf, buf_len, &pos, " on Microsoft Windows 64-bit");
#else
    append(buf, buf_len, &pos, " on unknown system");
#endif

    append(buf, buf_len, &pos, "\nCompilation architecture   : ");
#if defined(MCFISH_ARCH_STRING)
    append(buf, buf_len, &pos, "%s", MCFISH_ARCH_STRING);
#else
    append(buf, buf_len, &pos, "(undefined architecture)");
#endif

    append(buf, buf_len, &pos, "\nCompilation settings       : %s",
           sizeof(void *) == 8 ? "64bit" : "32bit");
#if defined(__AVX512VBMI2__) && defined(__AVX512BITALG__)
    append(buf, buf_len, &pos, " AVX512ICL");
#endif
#if defined(__AVX512VNNI__) || defined(__AVXVNNI__)
    append(buf, buf_len, &pos, " VNNI");
#endif
#if defined(__AVX512F__)
    append(buf, buf_len, &pos, " AVX512");
#endif
#if defined(__BMI2__)
    append(buf, buf_len, &pos, " BMI2");
#endif
#if defined(__AVX2__)
    append(buf, buf_len, &pos, " AVX2");
#endif
#if defined(__SSE4_1__)
    append(buf, buf_len, &pos, " SSE41");
#endif
#if defined(__SSSE3__)
    append(buf, buf_len, &pos, " SSSE3");
#endif
#if defined(__SSE2__)
    append(buf, buf_len, &pos, " SSE2");
#endif
#if defined(__POPCNT__)
    append(buf, buf_len, &pos, " POPCNT");
#endif
#if !defined(NDEBUG)
    append(buf, buf_len, &pos, " DEBUG");
#endif

    append(buf, buf_len, &pos, "\nCompiler __VERSION__ macro : ");
#ifdef __VERSION__
    append(buf, buf_len, &pos, "%s", __VERSION__);
#else
    append(buf, buf_len, &pos, "(undefined macro)");
#endif
    // ONE trailing newline, not two. Upstream's `compiler_info()` ends there and its
    // two callers add what they need: the `compiler` command's `sync_endl` makes the
    // blank line below, and `speedtest` writes its next field straight on.
    append(buf, buf_len, &pos, "\n");
}
