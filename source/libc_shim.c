/* libc_shim.c -- bionic-compatible libc wrappers for libchange.so
 *
 * Where the bionic and newlib ABIs differ (struct layouts, flag values, missing
 * functions) we provide converting wrappers here; everything that matches is
 * passed straight through from imports.c.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <time.h>
#include <malloc.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "error.h"
#include "libc_shim.h"
#include "so_util.h"
#include "imports.h"

extern so_module game_mod;

// ---------------------------------------------------------------------------
// bionic _ctype_ table: classification flags indexed as _ctype_[c+1]
// ---------------------------------------------------------------------------

#define _CTU 0x01 // upper
#define _CTL 0x02 // lower
#define _CTN 0x04 // digit
#define _CTS 0x08 // space
#define _CTP 0x10 // punct
#define _CTC 0x20 // control
#define _CTX 0x40 // hex digit
#define _CTB 0x80 // blank (printable space)

unsigned char g_ctype[257];

// bionic declares `extern const char* _ctype_;` -- a POINTER to the table, not
// the table itself. The engine (its Lua lexer's isalnum, etc.) loads the pointer
// from the symbol and then indexes it, so the symbol must hold &g_ctype[0].
const unsigned char *g_ctype_ptr = g_ctype;

void libc_shim_init(void) {
  g_ctype[0] = 0; // EOF slot
  for (int c = 0; c < 256; c++) {
    unsigned char f = 0;
    if (c >= 'A' && c <= 'Z') f |= _CTU;
    if (c >= 'a' && c <= 'z') f |= _CTL;
    if (c >= '0' && c <= '9') f |= _CTN | _CTX;
    if ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) f |= _CTX;
    if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r') f |= _CTS;
    if (c == ' ') f |= _CTB;
    if (c < 0x20 || c == 0x7f) f |= _CTC;
    if (c >= 0x21 && c <= 0x7e && !(f & (_CTU | _CTL | _CTN))) f |= _CTP;
    g_ctype[c + 1] = f;
  }
}

// ---------------------------------------------------------------------------
// stack protector: the engine imports the guard value as a data symbol
// ---------------------------------------------------------------------------

uintptr_t __stack_chk_guard_val = 0x000a0b0c0000ULL ^ 0x2b7e151628aed2a6ULL;

void __stack_chk_fail_fake(void) {
  fatal_error("Error: stack smashing detected in the game engine.");
}

// ---------------------------------------------------------------------------
// fortify (_chk) wrappers: ignore the object-size argument(s)
// ---------------------------------------------------------------------------

void *__memcpy_chk_fake(void *dst, const void *src, size_t n, size_t dstlen) {
  (void)dstlen; return memcpy(dst, src, n);
}
void *__memmove_chk_fake(void *dst, const void *src, size_t n, size_t dstlen) {
  (void)dstlen; return memmove(dst, src, n);
}
char *__strcat_chk_fake(char *dst, const char *src, size_t dstlen) {
  (void)dstlen; return strcat(dst, src);
}
char *__strcpy_chk_fake(char *dst, const char *src, size_t dstlen) {
  (void)dstlen; return strcpy(dst, src);
}
char *__strncpy_chk2_fake(char *dst, const char *src, size_t n, size_t dstlen, size_t srclen) {
  (void)dstlen; (void)srclen; return strncpy(dst, src, n);
}
size_t __strlen_chk_fake(const char *s, size_t slen) {
  (void)slen; return strlen(s);
}
char *__strchr_chk_fake(const char *s, int c, size_t slen) {
  (void)slen; return strchr(s, c);
}
char *__strrchr_chk_fake(const char *s, int c, size_t slen) {
  (void)slen; return strrchr(s, c);
}
int __vsnprintf_chk_fake(char *s, size_t maxlen, int flag, size_t slen, const char *fmt, va_list va) {
  (void)flag; (void)slen; return vsnprintf(s, maxlen, fmt, va);
}
int __vsprintf_chk_fake(char *s, int flag, size_t slen, const char *fmt, va_list va) {
  (void)flag; (void)slen; return vsprintf(s, fmt, va);
}

// ---------------------------------------------------------------------------
// misc bionic
// ---------------------------------------------------------------------------

int __system_property_get_fake(const char *name, char *value) {
  (void)name; value[0] = '\0'; return 0;
}

unsigned long getauxval_fake(unsigned long type) {
  (void)type; return 0;
}

int gettid_fake(void) {
  u64 thread_id = 1;
  if (R_SUCCEEDED(svcGetThreadId(&thread_id, CUR_THREAD_HANDLE)) && thread_id)
    return (int)(thread_id & 0x7fffffff);
  return 1;
}

#define ARM64_SYS_GETTID 178

long syscall_fake(long number, ...) {
  if (number == ARM64_SYS_GETTID)
    return gettid_fake();
  errno = ENOSYS;
  return -1;
}

void sincosf_fake(float x, float *s, float *c) {
  *s = sinf(x); *c = cosf(x);
}

void android_set_abort_message_fake(const char *msg) {
  (void)msg;
}

int posix_memalign_fake(void **out, size_t align, size_t size) {
  void *p = memalign(align, size);
  if (!p) return ENOMEM;
  *out = p;
  return 0;
}

int __android_log_print_fake(int prio, const char *tag, const char *fmt, ...) {
  (void)prio; (void)tag;
#if DEBUG_LOG
  va_list va; va_start(va, fmt);
  FILE *f = fopen(LOG_NAME, "a");
  if (f) { vfprintf(f, fmt, va); fputc('\n', f); fclose(f); }
  va_end(va);
#else
  (void)fmt;
#endif
  return 0;
}

int __android_log_write_fake(int prio, const char *tag, const char *text) {
  (void)prio; (void)tag;
#if DEBUG_LOG
  FILE *f = fopen(LOG_NAME, "a");
  if (f) { fputs(text ? text : "", f); fputc('\n', f); fclose(f); }
#else
  (void)text;
#endif
  return 0;
}

// ---------------------------------------------------------------------------
// wall clock: newlib clock_gettime fails on Switch, and the engine seeds its
// RNG / timestamps from gettimeofday, so back it with the system tick.
// struct timeval on arm64 is two int64s (tv_sec, tv_usec).
// ---------------------------------------------------------------------------

int gettimeofday_fake(void *tv, void *tz) {
  (void)tz;
  if (tv) {
    // Derive BOTH tv_sec and tv_usec from the same monotonic microsecond clock,
    // anchored once to wall time. Mixing wall-clock seconds with tick-based
    // microseconds makes the combined time jump backwards ~once per second
    // (the two clocks' second boundaries drift), which the engine sees as a
    // negative frame delta -> a periodic stutter.
    static uint64_t base_us = 0;
    uint64_t mono_us = armTicksToNs(armGetSystemTick()) / 1000ull;
    if (base_us == 0) {
      int64_t sec = (int64_t)time(NULL);
      base_us = (sec > 0 ? (uint64_t)sec * 1000000ull : 0) - mono_us;
    }
    uint64_t us = base_us + mono_us;
    int64_t *t = (int64_t *)tv;
    t[0] = (int64_t)(us / 1000000ull);
    t[1] = (int64_t)(us % 1000000ull);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// dynamic loader: resolve the engine's own exports and the shimmed libc/GL
// ---------------------------------------------------------------------------

#define SELF_HANDLE ((void *)0x1)

void *dlopen_fake(const char *name, int flags) {
  (void)name; (void)flags;
  return SELF_HANDLE; // one flat namespace; everything resolves against it
}

void *dlsym_fake(void *handle, const char *name) {
  (void)handle;
  if (!name)
    return NULL;
  uintptr_t addr = so_try_find_addr_rx(&game_mod, name);
  if (addr)
    return (void *)addr;
  DynLibFunction *f = so_find_import(dynlib_functions, (int)dynlib_numfunctions, name);
  return f ? (void *)f->func : NULL;
}

int dlclose_fake(void *handle) { (void)handle; return 0; }
char *dlerror_fake(void) { return NULL; }

// ---------------------------------------------------------------------------
// trivial POSIX stubs
// ---------------------------------------------------------------------------

int system_fake(const char *cmd) { (void)cmd; return -1; }
int socket_fake(int a, int b, int c) { (void)a; (void)b; (void)c; errno = EAFNOSUPPORT; return -1; }
int connect_fake(int a, const void *b, unsigned c) { (void)a; (void)b; (void)c; errno = ENETUNREACH; return -1; }
int ioctl_fake(int fd, unsigned long req, ...) { (void)fd; (void)req; return -1; }
int getuid_fake(void) { return 0; }
void *signal_fake(int sig, void *h) { (void)sig; (void)h; return NULL; }
int sigaction_fake(int sig, const void *act, void *old) { (void)sig; (void)act; (void)old; return 0; }

// ---------------------------------------------------------------------------
// stdio over the fake bionic __sF (stdin/stdout/stderr). libc++_shared inits
// std::cout/cerr against &__sF[1]/&__sF[2]; these wrappers absorb those and
// forward everything else to real FILEs.
// ---------------------------------------------------------------------------

uint8_t fake_sF[3][0x100];

#define MIGRATION_PATH_MAX 768

// Older Switch builds put saves directly in /switch. Move the matching file
// from the NRO directory's parent the first time the game opens it.
static void migrate_old_switch_file(const char *path) {
  const char *new_dir = game_dir();
  if (!path || !path[0])
    return;

  char old_dir[MIGRATION_PATH_MAX];
  const int old_dir_length = snprintf(old_dir, sizeof(old_dir), "%s", new_dir);
  if (old_dir_length <= 0 || old_dir_length >= (int)sizeof(old_dir))
    return;
  char *slash = strrchr(old_dir, '/');
  if (!slash || (slash > old_dir && slash[-1] == ':'))
    return;
  *slash = 0;

  const char *relative = path;
  const size_t new_dir_length = strlen(new_dir);
  if (!strncmp(path, new_dir, new_dir_length) &&
      (path[new_dir_length] == 0 || path[new_dir_length] == '/')) {
    relative = path + new_dir_length;
    while (*relative == '/') relative++;
  } else if (path[0] == '/' || strchr(path, ':')) {
    return;
  } else {
    while (relative[0] == '.' && relative[1] == '/') relative += 2;
  }

  if (!relative[0] || !strcmp(relative, "..") ||
      !strncmp(relative, "../", 3) || strstr(relative, "/../"))
    return;

  struct stat destination_stat;
  if (stat(path, &destination_stat) == 0)
    return; // Never replace a file already present beside the NRO.

  char source[MIGRATION_PATH_MAX];
  const int length = snprintf(source, sizeof(source), "%s/%s",
                              old_dir, relative);
  if (length <= 0 || length >= (int)sizeof(source))
    return;

  struct stat source_stat;
  if (stat(source, &source_stat) != 0 || !S_ISREG(source_stat.st_mode))
    return;

  if (rename(source, path) == 0)
    debugPrintf("save migration: moved %s beside the NRO\n", relative);
}

int open_fake(const char *path, int flags, ...) {
  migrate_old_switch_file(path);
  return open(path, flags, 0666);
}

static int is_fake_file(const void *f) {
  const uint8_t *p = f;
  const uint8_t *base = (const uint8_t *)fake_sF;
  return p >= base && p < base + sizeof(fake_sF);
}

FILE *fopen_fake(const char *path, const char *mode) {
  migrate_old_switch_file(path);
  return fopen(path, mode);
}
FILE *freopen_fake(const char *path, const char *mode, FILE *f) {
  if (is_fake_file(f)) return f;
  migrate_old_switch_file(path);
  return freopen(path, mode, f);
}
size_t fwrite_fake(const void *ptr, size_t size, size_t n, FILE *f) {
  if (is_fake_file(f)) return n;
  return fwrite(ptr, size, n, f);
}
size_t fread_fake(void *ptr, size_t size, size_t n, FILE *f) {
  if (is_fake_file(f)) return 0;
  return fread(ptr, size, n, f);
}
int fputc_fake(int c, FILE *f) {
  if (is_fake_file(f)) return c;
  return fputc(c, f);
}
int fputs_fake(const char *s, FILE *f) {
  if (is_fake_file(f)) return 0;
  return fputs(s, f);
}
int fgetc_fake(FILE *f) {
  if (is_fake_file(f)) return -1;
  return fgetc(f);
}
char *fgets_fake(char *s, int n, FILE *f) {
  if (is_fake_file(f)) return NULL;
  return fgets(s, n, f);
}
int fflush_fake(FILE *f) {
  if (is_fake_file(f) || f == NULL) return 0;
  return fflush(f);
}
int fclose_fake(FILE *f) {
  if (is_fake_file(f)) return 0;
  return fclose(f);
}
int fseek_fake(FILE *f, long off, int whence) {
  if (is_fake_file(f)) return -1;
  return fseek(f, off, whence);
}
long ftell_fake(FILE *f) {
  if (is_fake_file(f)) return -1;
  return ftell(f);
}
int feof_fake(FILE *f) {
  if (is_fake_file(f)) return 1;
  return feof(f);
}
int ferror_fake(FILE *f) {
  if (is_fake_file(f)) return 0;
  return ferror(f);
}
void clearerr_fake(FILE *f) {
  if (is_fake_file(f)) return;
  clearerr(f);
}
int fileno_fake(FILE *f) {
  if (is_fake_file(f))
    return (int)(((const uint8_t *)f - (const uint8_t *)fake_sF) / 0x100);
  return fileno(f);
}
int fprintf_fake(FILE *f, const char *fmt, ...) {
  if (is_fake_file(f)) return 0;
  va_list va;
  va_start(va, fmt);
  int ret = vfprintf(f, fmt, va);
  va_end(va);
  return ret;
}
int vfprintf_fake(FILE *f, const char *fmt, va_list va) {
  if (is_fake_file(f)) return 0;
  return vfprintf(f, fmt, va);
}
int fscanf_fake(FILE *f, const char *fmt, ...) {
  if (is_fake_file(f)) return -1;
  va_list va;
  va_start(va, fmt);
  int ret = vfscanf(f, fmt, va);
  va_end(va);
  return ret;
}
int setvbuf_fake(FILE *f, char *buf, int mode, size_t size) {
  if (is_fake_file(f)) return 0;
  return setvbuf(f, buf, mode, size);
}

// ---------------------------------------------------------------------------
// pthread rwlocks: bionic allocates the opaque type inline, so we stash a
// pointer to a real libnx RwLock in the caller's storage (like the mutex fakes)
// ---------------------------------------------------------------------------

typedef struct { RwLock lock; } FakeRwLock;

static FakeRwLock *get_rwlock(void **storage) {
  if (!*storage) {
    FakeRwLock *l = calloc(1, sizeof(*l));
    rwlockInit(&l->lock);
    *storage = l;
  }
  return *storage;
}

int pthread_rwlock_rdlock_fake(void **rw) {
  rwlockReadLock(&get_rwlock(rw)->lock);
  return 0;
}

int pthread_rwlock_wrlock_fake(void **rw) {
  rwlockWriteLock(&get_rwlock(rw)->lock);
  return 0;
}

int pthread_rwlock_unlock_fake(void **rw) {
  FakeRwLock *l = get_rwlock(rw);
  if (rwlockIsWriteLockHeldByCurrentThread(&l->lock))
    rwlockWriteUnlock(&l->lock);
  else
    rwlockReadUnlock(&l->lock);
  return 0;
}
