/* main.c -- FF Dimensions II Switch wrapper entry point
 *
 * libchange.so is a NativeActivity: it creates its own EGL/GLES2 context and
 * renders on a thread the glue spawns. So we load the .so, resolve its imports,
 * call ANativeActivity_onCreate and drive the lifecycle (native_glue.c); this
 * thread then just pumps input.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "saltynx.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <switch.h>
#include <SDL2/SDL.h>

#include "config.h"
#include "util.h"
#include "error.h"
#include "so_util.h"
#include "imports.h"
#include "jni_fake.h"
#include "native_glue.h"
#include "asset.h"
#include "input.h"
#include "obb.h"
#include "libc_shim.h"
#include "opensles.h"
#include "nx2_platform.h"

static void *heap_so_base = NULL;
static size_t heap_so_limit = 0;

so_module game_mod;

// provide a replacement heap init so the newlib heap is separate from the .so
void __libnx_initheap(void) {
  void *addr;
  size_t size = 0, fake_heap_size = 0;
  size_t mem_available = 0, mem_used = 0;

  if (envHasHeapOverride()) {
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (mem_available > mem_used + 0x200000)
      size = (mem_available - mem_used - 0x200000) & ~0x1FFFFF;
    if (size == 0)
      size = 0x2000000 * 16;
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  // give newlib the bulk of RAM (engine textures/scene/audio) and reserve a
  // fixed slice for the .so image itself
  size_t so_reserve = 320 * 1024 * 1024;
  if (so_reserve > size / 2)
    so_reserve = size / 2;

  extern char *fake_heap_start;
  extern char *fake_heap_end;
  fake_heap_size  = size - so_reserve;
  fake_heap_start = (char *)addr;
  fake_heap_end   = (char *)addr + fake_heap_size;

  heap_so_base = (char *)addr + fake_heap_size;
  heap_so_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base, 0x1000);
  heap_so_limit = (char *)addr + size - (char *)heap_so_base;
}

static void check_syscalls(void) {
#ifdef __SWITCH2__
  if (!nx2CanMapCode())
    fatal_error("Code mapping is unavailable.\nStart kaiHEN's Homebrew Menu by holding R while launching a game.");
#else
  if (!envIsSyscallHinted(0x77))
    fatal_error("svcMapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x78))
    fatal_error("svcUnmapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x73))
    fatal_error("svcSetProcessMemoryPermission is unavailable.");
  if (envGetOwnProcessHandle() == INVALID_HANDLE)
    fatal_error("Own process handle is unavailable.");
#endif
}

static void check_data(void) {
  struct stat st;
  const char *files[] = { SO_NAME, OBB_NAME };
  for (unsigned i = 0; i < sizeof(files) / sizeof(*files); i++)
    if (stat(files[i], &st) < 0)
      fatal_error("Could not find\n%s.\nCheck your data files.", files[i]);
}

static void set_screen_size(int w, int h) {
#ifdef __SWITCH2__
  if (w <= 0 || h <= 0 || w > NX2_MAX_WIDTH || h > NX2_MAX_HEIGHT) {
    nx2ModeSize(&screen_width, &screen_height);
#else
  if (w <= 0 || h <= 0 || w > 1920 || h > 1080) {
    if (appletGetOperationMode() == AppletOperationMode_Console) {
      screen_width = 1920;
      screen_height = 1080;
    } else {
      screen_width = 1280;
      screen_height = 720;
    }
#endif
  } else {
    screen_width = w;
    screen_height = h;
  }
}

int main(int argc, char **argv) {
  saltynx_start();
  atexit(saltynx_stop);
  cpu_boost(1);

  // Homebrew launchers do not guarantee a useful CWD. Derive it from the NRO
  // path so game data, configuration and saves consistently live together.
  game_dir_init(argc > 0 ? argv[0] : NULL);

  if (read_config(CONFIG_NAME) != 0)
    write_config(CONFIG_NAME);

  check_syscalls();
  check_data();
  set_screen_size(config.screen_width, config.screen_height);

  libc_shim_init();

  // SDL is used as a library (audio backend for the OpenSL ES shim only)
  SDL_SetMainReady();
  if (SDL_Init(SDL_INIT_AUDIO) < 0)
    debugPrintf("SDL_Init(audio) failed: %s\n", SDL_GetError());

  // the engine creates its EGL surface against this window (our ANativeWindow)
  NWindow *win = nwindowGetDefault();
  nwindowSetDimensions(win, screen_width, screen_height);

  if (so_load(&game_mod, SO_NAME, heap_so_base, heap_so_limit) < 0)
    fatal_error("Could not load\n%s.", SO_NAME);

  ffd_resolve_imports(&game_mod);

  // resolve the entry point before so_finalize locks the symbol table out
  void (*ANativeActivity_onCreate)(void *, void *, size_t) =
      (void *)so_try_find_addr_rx(&game_mod, "ANativeActivity_onCreate");
  if (!ANativeActivity_onCreate)
    fatal_error("Could not resolve ANativeActivity_onCreate.");

  so_finalize(&game_mod);
  so_flush_caches(&game_mod);

  // set up the stack-guard canary before any engine code runs (incl. ctors)
  tls_setup_guard();

  so_execute_init_array(&game_mod);
  so_free_temp(&game_mod);

  jni_init();
  ng_init();

  if (obb_open(OBB_NAME) < 0)
    fatal_error("Could not open\n%s.\nCheck your data files.", OBB_NAME);

  input_init();

  // run onCreate (spawns the engine thread) and drive the lifecycle; from here
  // the engine renders on its own thread and we only feed input
  ng_start_activity(ANativeActivity_onCreate, win);

  int boot_ticks = 0;
  while (appletMainLoop() && !ng_destroy_requested()) {
    input_update();

    if (boot_ticks < 1250 && ++boot_ticks == 1250)
      cpu_boost(0); // drop the load-time overclock once the game is up

    svcSleepThread(8 * 1000000ull); // ~125 Hz input polling
  }

  ng_stop_activity();
  opensles_shutdown();
  obb_close();
  SDL_Quit();

  extern void NX_NORETURN __libnx_exit(int rc);
  __libnx_exit(0);
  return 0;
}
