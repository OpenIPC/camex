/*
 *
 * Copyright (c) OpenIPC  https://openipc.org  MIT License
 *
 * chacha_neon_ok.c — whether the CPU has NEON, for chacha_neon.c.
 *
 * Built with the plain flags of the target, not chacha_neon.c's
 * -march=armv7-a: the check runs on every CPU, and on ARMv5 and ARMv6 an
 * ARMv7 instruction in it is an Illegal instruction (#228).
 *
 */

#include "chacha_neon.h"

#include <stdio.h>

#if defined(__arm__) && !defined(__aarch64__)

/* AT_HWCAP & HWCAP_NEON from the kernel's auxiliary vector: no libc
 * function needed (old uClibc has no getauxval) */
#define AUX_AT_HWCAP 16UL
#define AUX_HWCAP_NEON (1UL << 12)

int camex_chacha_neon_ok(void)
{
    static int state = -1;

    if (state < 0) {
        FILE *fp = fopen("/proc/self/auxv", "rb");
        unsigned long pair[2];

        state = 0;
        if (fp != NULL) {
            while (fread(pair, sizeof(pair), 1U, fp) == 1U && pair[0] != 0UL) {
                if (pair[0] == AUX_AT_HWCAP) {
                    state = (pair[1] & AUX_HWCAP_NEON) != 0UL;
                    break;
                }
            }
            fclose(fp);
        }
    }
    return state;
}

#else   /* not 32-bit ARM: no NEON code to take */

int camex_chacha_neon_ok(void)
{
    return 0;
}

#endif
