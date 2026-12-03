/* util.c -- misc utility functions
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

#include "util.h"
#include "config.h"
#include "nx2_platform.h"

#if DEBUG_LOG

static int s_nxlinkSock = -1;

static void initNxLink(void) {
  if (R_FAILED(socketInitializeDefault()))
    return;
  s_nxlinkSock = nxlinkStdio();
  if (s_nxlinkSock < 0)
    socketExit();
}

static void deinitNxLink(void) {
  if (s_nxlinkSock >= 0) {
    close(s_nxlinkSock);
    socketExit();
    s_nxlinkSock = -1;
  }
}

void userAppInit(void) {
  initNxLink();
}

void userAppExit(void) {
  deinitNxLink();
}

#endif

int debugPrintf(char *text, ...) {
#if DEBUG_LOG
  va_list list;

  FILE *f = fopen(LOG_NAME, "a");
  if (f) {
    va_start(list, text);
    vfprintf(f, text, list);
    va_end(list);
    fclose(f);
  }

  va_start(list, text);
  vprintf(text, list);
  va_end(list);
#else
  (void)text;
#endif
  return 0;
}

void cpu_boost(int on) {
#ifdef __SWITCH2__
  nx2SetCpuBoost(on);
#else
  appletSetCpuBoostMode(on ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);
#endif
}

// one shared block holds the stack-guard canary for every thread (it's constant)
static uint8_t s_tls_block[0x1000] __attribute__((aligned(16)));

void tls_setup_guard(void) {
  *(uint64_t *)(s_tls_block + 0x28) = 0x0123456789ABCDEFull;
  armSetTlsRw(s_tls_block);
}

#define PATH_BUFFER_SIZE 512

static char s_game_dir[PATH_BUFFER_SIZE];

static void trim_trailing_slash(char *path) {
  size_t n = strlen(path);
  while (n > 1 && path[n - 1] == '/') {
    // Keep the slash in a device root such as "sdmc:/".
    if (n >= 2 && path[n - 2] == ':')
      break;
    path[--n] = 0;
  }
}

void game_dir_init(const char *argv0) {
  char working_dir[PATH_BUFFER_SIZE];
  if (!getcwd(working_dir, sizeof(working_dir)) || !working_dir[0])
    strcpy(working_dir, ".");
  trim_trailing_slash(working_dir);

  snprintf(s_game_dir, sizeof(s_game_dir), "%s", working_dir);

  if (argv0 && argv0[0]) {
    char candidate[PATH_BUFFER_SIZE];
    int length;
    if (strchr(argv0, ':') || argv0[0] == '/')
      length = snprintf(candidate, sizeof(candidate), "%s", argv0);
    else
      length = snprintf(candidate, sizeof(candidate), "%s/%s",
                        working_dir, argv0);

    if (length > 0 && length < (int)sizeof(candidate)) {
      char *slash = strrchr(candidate, '/');
      if (slash) {
        // Preserve a device root ("sdmc:/app.nro" -> "sdmc:/").
        if (slash > candidate && slash[-1] == ':')
          slash[1] = 0;
        else
          *slash = 0;

        if (candidate[0] && chdir(candidate) == 0) {
          if (!getcwd(s_game_dir, sizeof(s_game_dir)) || !s_game_dir[0])
            snprintf(s_game_dir, sizeof(s_game_dir), "%s", candidate);
          trim_trailing_slash(s_game_dir);
        }
      }
    }
  }
}

const char *game_dir(void) {
  if (!s_game_dir[0])
    game_dir_init(NULL);
  return s_game_dir;
}

int ret0(void) { return 0; }
