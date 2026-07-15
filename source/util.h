/* util.h -- misc utility functions
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#ifndef __UTIL_H__
#define __UTIL_H__

#include <stdint.h>

int debugPrintf(char *text, ...);
void cpu_boost(int on);

// Resolve the game folder from argv[0] (the launched .nro) and make it the
// process working directory. Call once at the start of main().
void game_dir_init(const char *argv0);

// The folder containing the NRO (holds libchange.so, main.obb and saves).
const char *game_dir(void);

// libchange.so reads its stack-protector canary from TPIDR_EL0 + 0x28, which
// libnx leaves unset; run this on every thread that executes engine code.
void tls_setup_guard(void);

int ret0(void);

static inline void armSetTlsRw(void *addr) {
  __asm__("msr s3_3_c13_c0_2, %0" : : "r"(addr));
}

#endif
