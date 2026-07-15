/* native_glue.c -- android_native_app_glue emulation for libchange.so
 *
 * libchange.so links the standard glue, so ANativeActivity_onCreate spawns a
 * thread running android_main, which polls an ALooper for lifecycle commands
 * (a pipe) and input events (an AInputQueue). We implement the NDK leaf APIs
 * those need, then drive the ANativeActivity callbacks from the main thread.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <switch.h>

#include "native_glue.h"
#include "jni_fake.h"
#include "asset.h"
#include "config.h"
#include "util.h"

// ANativeActivity ABI (stable NDK layout)

typedef struct ANativeActivityCallbacks {
  void (*onStart)(void *);
  void (*onResume)(void *);
  void *(*onSaveInstanceState)(void *, size_t *);
  void (*onPause)(void *);
  void (*onStop)(void *);
  void (*onDestroy)(void *);
  void (*onWindowFocusChanged)(void *, int);
  void (*onNativeWindowCreated)(void *, void *);
  void (*onNativeWindowResized)(void *, void *);
  void (*onNativeWindowRedrawNeeded)(void *, void *);
  void (*onNativeWindowDestroyed)(void *, void *);
  void (*onInputQueueCreated)(void *, void *);
  void (*onInputQueueDestroyed)(void *, void *);
  void (*onContentRectChanged)(void *, const void *);
  void (*onConfigurationChanged)(void *);
  void (*onLowMemory)(void *);
} ANativeActivityCallbacks;

typedef struct ANativeActivity {
  ANativeActivityCallbacks *callbacks; // 0x00
  void *vm;                            // 0x08
  void *env;                           // 0x10
  void *clazz;                         // 0x18
  const char *internalDataPath;        // 0x20
  const char *externalDataPath;        // 0x28
  int32_t sdkVersion;                  // 0x30
  void *instance;                      // 0x38  (android_app*, glue-owned)
  void *assetManager;                  // 0x40
  const char *obbPath;                 // 0x48
} ANativeActivity;

static ANativeActivity g_activity;
static ANativeActivityCallbacks g_callbacks; // filled by the engine's glue
static char g_obb_path[512];
static char g_internal_path[512];

// one lock guards the pipe FIFOs, the input FIFO and the looper sources; pollAll
// waits on g_cond and every enqueue wakes it
static Mutex g_mtx;
static CondVar g_cond;

// virtual pipe layer (read/write/close/poll/pipe over high fd numbers)

#define VFD_BASE   0x50000000
#define NUM_VPIPES 8
#define VPIPE_CAP  4096

typedef struct {
  uint8_t buf[VPIPE_CAP];
  int head, len;
  int used, r_open, w_open;
} VPipe;
static VPipe g_vpipes[NUM_VPIPES];

static int vfd_is(int fd) { return fd >= VFD_BASE && fd < VFD_BASE + NUM_VPIPES * 2; }
static int vfd_slot(int fd) { return (fd - VFD_BASE) / 2; }
static int vfd_is_write(int fd) { return (fd - VFD_BASE) & 1; }

// caller holds g_mtx
static int vpipe_readable(int rfd) {
  if (!vfd_is(rfd) || vfd_is_write(rfd))
    return 0;
  return g_vpipes[vfd_slot(rfd)].len > 0;
}

int ng_pipe(int fds[2]) {
  mutexLock(&g_mtx);
  int slot = -1;
  for (int i = 0; i < NUM_VPIPES; i++)
    if (!g_vpipes[i].used) { slot = i; break; }
  if (slot < 0) { mutexUnlock(&g_mtx); return -1; }
  VPipe *p = &g_vpipes[slot];
  p->head = p->len = 0;
  p->used = p->r_open = p->w_open = 1;
  mutexUnlock(&g_mtx);
  fds[0] = VFD_BASE + slot * 2;     // read end
  fds[1] = VFD_BASE + slot * 2 + 1; // write end
  return 0;
}

// non-pipe fds fall through to newlib (read/write/close from <unistd.h>)
long ng_read(int fd, void *buf, size_t n) {
  if (!vfd_is(fd))
    return read(fd, buf, n);
  if (vfd_is_write(fd))
    return -1;
  VPipe *p = &g_vpipes[vfd_slot(fd)];
  mutexLock(&g_mtx);
  size_t k = (size_t)p->len < n ? (size_t)p->len : n;
  for (size_t i = 0; i < k; i++)
    ((uint8_t *)buf)[i] = p->buf[(p->head + i) % VPIPE_CAP];
  p->head = (p->head + (int)k) % VPIPE_CAP;
  p->len -= (int)k;
  mutexUnlock(&g_mtx);
  return (long)k;
}

long ng_write(int fd, const void *buf, size_t n) {
  if (!vfd_is(fd))
    return write(fd, buf, n);
  if (!vfd_is_write(fd))
    return -1;
  VPipe *p = &g_vpipes[vfd_slot(fd)];
  mutexLock(&g_mtx);
  size_t space = VPIPE_CAP - (size_t)p->len;
  size_t k = n < space ? n : space;
  for (size_t i = 0; i < k; i++)
    p->buf[(p->head + p->len + i) % VPIPE_CAP] = ((const uint8_t *)buf)[i];
  p->len += (int)k;
  condvarWakeAll(&g_cond); // wake the looper: a command byte is waiting
  mutexUnlock(&g_mtx);
  return (long)k;
}

int ng_close(int fd) {
  if (!vfd_is(fd))
    return close(fd);
  mutexLock(&g_mtx);
  VPipe *p = &g_vpipes[vfd_slot(fd)];
  if (vfd_is_write(fd)) p->w_open = 0; else p->r_open = 0;
  if (!p->r_open && !p->w_open) p->used = 0;
  mutexUnlock(&g_mtx);
  return 0;
}

struct ng_pollfd { int fd; short events; short revents; };
#define NG_POLLIN 0x0001

int ng_poll(void *fds_, unsigned nfds, int timeout) {
  (void)timeout;
  struct ng_pollfd *fds = fds_;
  int ready = 0;
  mutexLock(&g_mtx);
  for (unsigned i = 0; i < nfds; i++) {
    fds[i].revents = 0;
    if ((fds[i].events & NG_POLLIN) && vpipe_readable(fds[i].fd)) {
      fds[i].revents = NG_POLLIN;
      ready++;
    }
  }
  mutexUnlock(&g_mtx);
  return ready;
}

// ---------------------------------------------------------------------------
// input events + queue
// ---------------------------------------------------------------------------

typedef struct {
  int32_t type;
  int32_t action;
  int32_t keycode;
  int32_t count;
  float x[NG_MAX_POINTERS];
  float y[NG_MAX_POINTERS];
} FakeEvent;

#define INPUT_FIFO 128
static FakeEvent *g_events[INPUT_FIFO];
static int g_ev_head, g_ev_len; // guarded by g_mtx

static int g_queue_tag;   // the AInputQueue* sentinel handed to the engine
static int g_looper_tag;  // the ALooper* sentinel

static void enqueue_event(FakeEvent *e) {
  mutexLock(&g_mtx);
  if (g_ev_len < INPUT_FIFO) {
    g_events[(g_ev_head + g_ev_len) % INPUT_FIFO] = e;
    g_ev_len++;
    condvarWakeAll(&g_cond);
    mutexUnlock(&g_mtx);
  } else {
    mutexUnlock(&g_mtx);
    free(e); // overflow: drop
  }
}

void ng_push_motion(int action, int pointer_count, const float *xs, const float *ys) {
  if (pointer_count < 0) pointer_count = 0;
  if (pointer_count > NG_MAX_POINTERS) pointer_count = NG_MAX_POINTERS;
  FakeEvent *e = calloc(1, sizeof(*e));
  if (!e) return;
  e->type = AINPUT_EVENT_TYPE_MOTION;
  e->action = action;
  e->count = pointer_count;
  for (int i = 0; i < pointer_count; i++) { e->x[i] = xs[i]; e->y[i] = ys[i]; }
  enqueue_event(e);
}

// ---- AInputQueue ----------------------------------------------------------

static int g_input_active;
static int g_input_ident;
static void *g_input_data;

int AInputQueue_getEvent(void *queue, void **outEvent) {
  (void)queue;
  mutexLock(&g_mtx);
  if (g_ev_len <= 0) { mutexUnlock(&g_mtx); return -1; }
  *outEvent = g_events[g_ev_head];
  g_ev_head = (g_ev_head + 1) % INPUT_FIFO;
  g_ev_len--;
  mutexUnlock(&g_mtx);
  return 0;
}

int AInputQueue_preDispatchEvent(void *queue, void *event) {
  (void)queue; (void)event;
  return 0; // 0 = not pre-dispatched, engine should handle it
}

void AInputQueue_finishEvent(void *queue, void *event, int handled) {
  (void)queue; (void)handled;
  free(event);
}

void AInputQueue_attachLooper(void *queue, void *looper, int ident, void *cb, void *data) {
  (void)queue; (void)looper; (void)cb;
  mutexLock(&g_mtx);
  g_input_active = 1;
  g_input_ident = ident;
  g_input_data = data;
  condvarWakeAll(&g_cond);
  mutexUnlock(&g_mtx);
}

void AInputQueue_detachLooper(void *queue) {
  (void)queue;
  mutexLock(&g_mtx);
  g_input_active = 0;
  mutexUnlock(&g_mtx);
}

// ---- AInputEvent / AKeyEvent / AMotionEvent getters -----------------------

int AInputEvent_getType(const void *e) { return ((const FakeEvent *)e)->type; }
int AKeyEvent_getAction(const void *e) { return ((const FakeEvent *)e)->action; }
int AKeyEvent_getKeyCode(const void *e) { return ((const FakeEvent *)e)->keycode; }
int AMotionEvent_getAction(const void *e) { return ((const FakeEvent *)e)->action; }
size_t AMotionEvent_getPointerCount(const void *e) { return (size_t)((const FakeEvent *)e)->count; }
float AMotionEvent_getX(const void *e, size_t idx) {
  const FakeEvent *m = e;
  return idx < (size_t)m->count ? m->x[idx] : 0.0f;
}
float AMotionEvent_getY(const void *e, size_t idx) {
  const FakeEvent *m = e;
  return idx < (size_t)m->count ? m->y[idx] : 0.0f;
}

// ---------------------------------------------------------------------------
// ALooper
// ---------------------------------------------------------------------------

#define ALOOPER_POLL_TIMEOUT (-3)
#define ALOOPER_EVENT_INPUT  1

typedef int (*ALooper_callbackFunc)(int fd, int events, void *data);

typedef struct {
  int active, fd, ident, events;
  ALooper_callbackFunc cb;
  void *data;
} LSource;
static LSource g_lsources[8];

void *ALooper_prepare(int opts) {
  (void)opts;
  return &g_looper_tag;
}

int ALooper_addFd(void *looper, int fd, int ident, int events, void *cb, void *data) {
  (void)looper;
  mutexLock(&g_mtx);
  int slot = -1;
  for (int i = 0; i < 8; i++)
    if (!g_lsources[i].active) { slot = i; break; }
  if (slot >= 0) {
    g_lsources[slot] = (LSource){ 1, fd, ident, events, (ALooper_callbackFunc)cb, data };
    condvarWakeAll(&g_cond);
  }
  mutexUnlock(&g_mtx);
  return 1;
}

int ALooper_pollAll(int timeoutMillis, int *outFd, int *outEvents, void **outData) {
  mutexLock(&g_mtx);
  for (;;) {
    // command-pipe (and any other fd) sources
    for (int i = 0; i < 8; i++) {
      LSource *s = &g_lsources[i];
      if (!s->active || !vpipe_readable(s->fd))
        continue;
      if (s->cb) {
        ALooper_callbackFunc cb = s->cb;
        int fd = s->fd, ev = s->events;
        void *d = s->data;
        mutexUnlock(&g_mtx);
        int r = cb(fd, ev, d);
        mutexLock(&g_mtx);
        if (r == 0) s->active = 0;
        goto recheck;
      }
      if (outFd) *outFd = s->fd;
      if (outEvents) *outEvents = s->events;
      if (outData) *outData = s->data;
      int id = s->ident;
      mutexUnlock(&g_mtx);
      return id;
    }
    // input queue
    if (g_input_active && g_ev_len > 0) {
      if (outFd) *outFd = -1;
      if (outEvents) *outEvents = ALOOPER_EVENT_INPUT;
      if (outData) *outData = g_input_data;
      int id = g_input_ident;
      mutexUnlock(&g_mtx);
      return id;
    }
    // nothing ready
    if (timeoutMillis == 0) {
      mutexUnlock(&g_mtx);
      return ALOOPER_POLL_TIMEOUT;
    }
    if (timeoutMillis < 0) {
      condvarWait(&g_cond, &g_mtx);
    } else {
      Result rc = condvarWaitTimeout(&g_cond, &g_mtx, (u64)timeoutMillis * 1000000ULL);
      if (rc != 0) { // timed out
        mutexUnlock(&g_mtx);
        return ALOOPER_POLL_TIMEOUT;
      }
    }
  recheck:;
  }
}

// ---------------------------------------------------------------------------
// AConfiguration (language/country come from the port config)
// ---------------------------------------------------------------------------

typedef struct { int dummy; } AConfiguration;

void *AConfiguration_new(void) { return calloc(1, sizeof(AConfiguration)); }
void AConfiguration_delete(void *c) { free(c); }
void AConfiguration_fromAssetManager(void *c, void *mgr) { (void)c; (void)mgr; }

void AConfiguration_getLanguage(void *c, char *out) {
  (void)c;
  static const char *codes[LANG_COUNT] =
      { "ja", "en", "fr", "de", "it", "es", "zh", "zh", "ko" };
  const char *l = (config.language >= 0 && config.language < LANG_COUNT)
                      ? codes[config.language] : "en";
  out[0] = l[0]; out[1] = l[1];
}

void AConfiguration_getCountry(void *c, char *out) {
  (void)c;
  out[0] = 'U'; out[1] = 'S';
}

// ---------------------------------------------------------------------------
// ANativeWindow / ANativeActivity_finish
// ---------------------------------------------------------------------------

// the window is the libnx NWindow (sized by main.c); nothing to reconfigure
int ANativeWindow_setBuffersGeometry(void *window, int w, int h, int format) {
  (void)window; (void)w; (void)h; (void)format;
  return 0;
}

void ANativeActivity_finish(void *activity) {
  (void)activity;
  jni_quit_requested = 1;
}

// ---------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------

void ng_init(void) {
  mutexInit(&g_mtx);
  condvarInit(&g_cond);
}

int ng_start_activity(void (*onCreate)(void *, void *, size_t), void *native_window) {
  snprintf(g_obb_path, sizeof(g_obb_path), "%s/%s", game_dir(), OBB_NAME);
  // Android supplies a files directory here. FFD2 takes its parent as the
  // save root, so the synthetic /files component keeps saves beside the NRO.
  snprintf(g_internal_path, sizeof(g_internal_path), "%s/files", game_dir());

  memset(&g_callbacks, 0, sizeof(g_callbacks));
  memset(&g_activity, 0, sizeof(g_activity));
  g_activity.callbacks = &g_callbacks;
  g_activity.vm = fake_vm;
  g_activity.env = fake_env;
  g_activity.clazz = jni_make_thiz();
  g_activity.internalDataPath = g_internal_path;
  g_activity.externalDataPath = g_internal_path;
  g_activity.sdkVersion = 29; // Android 10
  g_activity.instance = NULL; // glue fills this
  g_activity.assetManager = g_asset_manager;
  g_activity.obbPath = g_obb_path;

  // spawns the engine thread and blocks until it signals "running"
  onCreate(&g_activity, NULL, 0);

  // drive the startup lifecycle in the platform's order (gives it window+input)
  if (g_callbacks.onStart)             g_callbacks.onStart(&g_activity);
  if (g_callbacks.onResume)            g_callbacks.onResume(&g_activity);
  if (g_callbacks.onInputQueueCreated) g_callbacks.onInputQueueCreated(&g_activity, &g_queue_tag);
  if (g_callbacks.onNativeWindowCreated) g_callbacks.onNativeWindowCreated(&g_activity, native_window);
  if (g_callbacks.onWindowFocusChanged)  g_callbacks.onWindowFocusChanged(&g_activity, 1);
  return 0;
}

void ng_stop_activity(void) {
  if (g_callbacks.onWindowFocusChanged)   g_callbacks.onWindowFocusChanged(&g_activity, 0);
  if (g_callbacks.onNativeWindowDestroyed) g_callbacks.onNativeWindowDestroyed(&g_activity, NULL);
  if (g_callbacks.onInputQueueDestroyed)   g_callbacks.onInputQueueDestroyed(&g_activity, &g_queue_tag);
  if (g_callbacks.onPause)                 g_callbacks.onPause(&g_activity);
  if (g_callbacks.onStop)                  g_callbacks.onStop(&g_activity);
  if (g_callbacks.onDestroy)               g_callbacks.onDestroy(&g_activity);
}

int ng_destroy_requested(void) {
  return jni_quit_requested;
}
