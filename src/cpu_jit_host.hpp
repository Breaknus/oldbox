#pragma once

// Native backends require a supported instruction set AND code-publication API.
// arm64e/ARM64EC have different pointer or calling-convention requirements.
#if (defined(__APPLE__) || defined(_WIN32) || defined(__linux__)) && \
    !defined(__arm64e__) && !defined(_M_ARM64EC) && !defined(__arm64ec__) && \
    !defined(__ILP32__) && !defined(__AARCH64EB__)
#if defined(__aarch64__) || defined(_M_ARM64)
#define OLDBOX_JIT_A64 1
#elif defined(__x86_64__) || defined(_M_X64)
#define OLDBOX_JIT_X64 1
#endif
#endif

#if defined(OLDBOX_JIT_A64) || defined(OLDBOX_JIT_X64)
#define OLDBOX_NATIVE_JIT 1
#endif
