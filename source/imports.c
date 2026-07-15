/* imports.c -- .so import resolution for libchange.so
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 *
 * Maps the engine's imports to a shimmed libc subset, the NDK glue leaf APIs
 * (native_glue.c / asset.c), GLES2 + EGL (mesa, linked), and OpenSL ES.
 */

#define _GNU_SOURCE // vasprintf and friends

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <ctype.h>
#include <wchar.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <locale.h>
#include <setjmp.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <GLES2/gl2.h>
#include <EGL/egl.h>
#include <switch.h>

#include "config.h"
#include "so_util.h"
#include "util.h"
#include "libc_shim.h"
#include "opensles.h"
#include "native_glue.h"
#include "asset.h"
#include "input.h"

extern uintptr_t __cxa_atexit;

// newlib exposes these as macros AND functions; undef so we can take the
// address of the real function symbols for the import table.
#undef isalnum
#undef isspace
#undef isupper
#undef isxdigit
#undef tolower
#undef toupper
#undef putchar
#undef putc
#undef getc

// ---------------------------------------------------------------------------
// pthread wrappers: bionic statically zero-inits its opaque mutex/cond types,
// so we lazily back them with newlib objects stashed in the caller's slot.
// (0x4000 is bionic's static recursive-mutex initializer value.)
// ---------------------------------------------------------------------------

int pthread_mutex_init_fake(pthread_mutex_t **uid, const int *mutexattr) {
  pthread_mutex_t *m = calloc(1, sizeof(pthread_mutex_t));
  if (!m) return -1;
  const int recursive = (mutexattr && *mutexattr == 1);
  int ret;
  if (recursive) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    ret = pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
  } else {
    ret = pthread_mutex_init(m, NULL);
  }
  if (ret != 0) { free(m); return -1; }
  *uid = m;
  return 0;
}

static int ensure_mutex(pthread_mutex_t **uid) {
  if (!*uid) return pthread_mutex_init_fake(uid, NULL);
  if ((uintptr_t)*uid == 0x4000) { int a = 1; return pthread_mutex_init_fake(uid, &a); }
  return 0;
}

int pthread_mutex_lock_fake(pthread_mutex_t **uid) {
  int ret = ensure_mutex(uid);
  if (ret < 0) return ret;
  return pthread_mutex_lock(*uid);
}

int pthread_mutex_unlock_fake(pthread_mutex_t **uid) {
  int ret = ensure_mutex(uid);
  if (ret < 0) return ret;
  return pthread_mutex_unlock(*uid);
}

int pthread_mutex_destroy_fake(pthread_mutex_t **uid) {
  if (*uid && (uintptr_t)*uid != 0x4000) {
    pthread_mutex_destroy(*uid);
    free(*uid);
  }
  *uid = NULL;
  return 0;
}

int pthread_cond_init_fake(pthread_cond_t **cnd, const int *condattr) {
  (void)condattr;
  pthread_cond_t *c = calloc(1, sizeof(pthread_cond_t));
  if (!c) return -1;
  if (pthread_cond_init(c, NULL) != 0) { free(c); return -1; }
  *cnd = c;
  return 0;
}

static int ensure_cond(pthread_cond_t **cnd) {
  if (!*cnd) return pthread_cond_init_fake(cnd, NULL);
  return 0;
}

int pthread_cond_broadcast_fake(pthread_cond_t **cnd) {
  if (ensure_cond(cnd) < 0) return -1;
  return pthread_cond_broadcast(*cnd);
}

int pthread_cond_signal_fake(pthread_cond_t **cnd) {
  if (ensure_cond(cnd) < 0) return -1;
  return pthread_cond_signal(*cnd);
}

int pthread_cond_wait_fake(pthread_cond_t **cnd, pthread_mutex_t **mtx) {
  if (ensure_cond(cnd) < 0) return -1;
  if (ensure_mutex(mtx) < 0) return -1;
  return pthread_cond_wait(*cnd, *mtx);
}

int pthread_cond_destroy_fake(pthread_cond_t **cnd) {
  if (*cnd) { pthread_cond_destroy(*cnd); free(*cnd); }
  *cnd = NULL;
  return 0;
}

int pthread_once_fake(volatile int *once_control, void (*init_routine)(void)) {
  if (!once_control || !init_routine) return -1;
  if (__sync_lock_test_and_set(once_control, 1) == 0)
    (*init_routine)();
  return 0;
}

// bionic pthread_mutexattr_t: we only care about the type field (first int).
int pthread_mutexattr_init_fake(int *attr) { *attr = 0; return 0; }
int pthread_mutexattr_settype_fake(int *attr, int type) { *attr = type; return 0; }
int pthread_mutexattr_destroy_fake(int *attr) { (void)attr; return 0; }

// engine threads must also point tpidr_el0 at a stack-guard block before they
// run any guarded engine code (the canary lives at tpidr_el0 + 0x28). The attr
// is passed through so the engine's requested stack size / detach state hold.
typedef struct { void *(*entry)(void *); void *arg; } ThreadStart;

static void *thread_trampoline(void *p) {
  ThreadStart ts = *(ThreadStart *)p;
  free(p);
  tls_setup_guard();
  return ts.entry(ts.arg);
}

int pthread_create_fake(pthread_t *thread, const pthread_attr_t *attr,
                        void *(*entry)(void *), void *arg) {
  ThreadStart *ts = malloc(sizeof(*ts));
  if (!ts)
    return -1;
  ts->entry = entry;
  ts->arg = arg;
  int ret = pthread_create(thread, attr, thread_trampoline, ts);
  if (ret != 0)
    free(ts);
  return ret;
}

// ---------------------------------------------------------------------------
// small misc shims
// ---------------------------------------------------------------------------

static int getpid_fake(void) { return 1; }

// The engine sizes its GL viewport from eglQuerySurface(EGL_WIDTH/HEIGHT), but
// mesa's libnx window surface reports 0x0 (a 0x0 viewport renders nothing), so
// report the resolution we configured the NWindow with.
static unsigned int eglQuerySurface_fix(void *dpy, void *surf, int attr, int *val) {
  unsigned int r = eglQuerySurface((EGLDisplay)dpy, (EGLSurface)surf, attr, val);
  if (val) {
    if (attr == EGL_WIDTH)  { *val = screen_width;  return 1; }
    if (attr == EGL_HEIGHT) { *val = screen_height; return 1; }
  }
  return r;
}

// import table -------------------------------------------------------------

#define SYM(n)   { #n, (uintptr_t)&n }
#define MAP(s,f) { s, (uintptr_t)&f }
#define GL(n)    { #n, (uintptr_t)&n }

DynLibFunction dynlib_functions[] = {
  // ---- C runtime / bionic / fortify --------------------------------------
  { "__sF", (uintptr_t)&fake_sF },
  { "__cxa_atexit", (uintptr_t)&__cxa_atexit },
  { "__cxa_finalize", (uintptr_t)&ret0 },
  { "__errno", (uintptr_t)&__errno },
  { "__stack_chk_fail", (uintptr_t)&__stack_chk_fail_fake },
  { "__stack_chk_guard", (uintptr_t)&__stack_chk_guard_val },
  { "_ctype_", (uintptr_t)&g_ctype_ptr },
  MAP("__memcpy_chk", __memcpy_chk_fake),
  MAP("__memmove_chk", __memmove_chk_fake),
  MAP("__strcpy_chk", __strcpy_chk_fake),
  MAP("__strcat_chk", __strcat_chk_fake),
  MAP("__strncpy_chk2", __strncpy_chk2_fake),
  MAP("__strlen_chk", __strlen_chk_fake),
  MAP("__strchr_chk", __strchr_chk_fake),
  MAP("__strrchr_chk", __strrchr_chk_fake),
  MAP("__vsnprintf_chk", __vsnprintf_chk_fake),
  MAP("__vsprintf_chk", __vsprintf_chk_fake),
  MAP("__system_property_get", __system_property_get_fake),
  MAP("__android_log_print", __android_log_print_fake),
  MAP("__android_log_write", __android_log_write_fake),
  MAP("android_set_abort_message", android_set_abort_message_fake),
  MAP("getauxval", getauxval_fake),
  MAP("syscall", syscall_fake),
  { "dl_iterate_phdr", (uintptr_t)&so_dl_iterate_phdr },
  { "openlog", (uintptr_t)&ret0 },
  { "closelog", (uintptr_t)&ret0 },
  { "syslog", (uintptr_t)&ret0 },
  SYM(abort),
  SYM(exit),

  // ---- dynamic loader ----------------------------------------------------
  MAP("dlopen", dlopen_fake),
  MAP("dlsym", dlsym_fake),
  MAP("dlclose", dlclose_fake),
  MAP("dlerror", dlerror_fake),

  // ---- memory ------------------------------------------------------------
  SYM(malloc), SYM(calloc), SYM(realloc), SYM(free),
  MAP("posix_memalign", posix_memalign_fake),

  // ---- mem / str ---------------------------------------------------------
  SYM(memchr), SYM(memcmp), SYM(memcpy), SYM(memmove), SYM(memset),
  SYM(strcat), SYM(strchr), SYM(strcmp), SYM(strcpy), SYM(strlen),
  SYM(strncmp), SYM(strncat), SYM(strncpy), SYM(strrchr), SYM(strstr),
  SYM(strcasecmp), SYM(strncasecmp), SYM(strcoll), SYM(strcspn),
  SYM(strpbrk), SYM(strtok), SYM(strerror),
  SYM(qsort), SYM(rand), SYM(srand),

  // ---- ctype (functions; the table _ctype_ is above) ---------------------
  SYM(isalnum), SYM(isspace), SYM(isupper), SYM(isxdigit), SYM(tolower), SYM(toupper),

  // ---- number parsing ----------------------------------------------------
  SYM(atof), SYM(atoi), SYM(strtod), SYM(strtof), SYM(strtol),
  SYM(strtoll), SYM(strtoul), SYM(strtoull), SYM(strtold),

  // ---- wide char ---------------------------------------------------------
  SYM(wcslen), SYM(wmemchr), SYM(wmemcmp), SYM(wmemcpy), SYM(wmemmove), SYM(wmemset),
  SYM(swprintf), SYM(wcstod), SYM(wcstof), SYM(wcstol), SYM(wcstold),
  SYM(wcstoll), SYM(wcstoul), SYM(wcstoull),

  // ---- printf / scanf family ---------------------------------------------
  SYM(printf), SYM(snprintf), SYM(sprintf), SYM(sscanf),
  SYM(vsnprintf), SYM(vsprintf), SYM(vasprintf),
  SYM(puts), SYM(putchar),

  // ---- stdio (over the fake bionic __sF) ---------------------------------
  MAP("fopen", fopen_fake),
  MAP("freopen", freopen_fake),
  MAP("fclose", fclose_fake),
  MAP("fread", fread_fake),
  MAP("fwrite", fwrite_fake),
  MAP("fseek", fseek_fake),
  MAP("ftell", ftell_fake),
  { "fgetpos", (uintptr_t)&fgetpos },
  MAP("fflush", fflush_fake),
  MAP("fprintf", fprintf_fake),
  MAP("fscanf", fscanf_fake),
  MAP("fputc", fputc_fake),
  MAP("fputs", fputs_fake),
  MAP("fgetc", fgetc_fake),
  MAP("fgets", fgets_fake),
  MAP("getc", fgetc_fake),
  { "ungetc", (uintptr_t)&ungetc },
  MAP("feof", feof_fake),
  MAP("ferror", ferror_fake),
  MAP("clearerr", clearerr_fake),
  MAP("fileno", fileno_fake),
  MAP("vfprintf", vfprintf_fake),
  MAP("setvbuf", setvbuf_fake),
  SYM(remove), SYM(rename), SYM(tmpfile), SYM(tmpnam),

  // ---- math --------------------------------------------------------------
  SYM(acos), SYM(acosf), SYM(asin), SYM(atan), SYM(atan2), SYM(atan2f),
  SYM(cos), SYM(cosf), SYM(cosh), SYM(exp), SYM(fmodf), SYM(frexp),
  SYM(ldexp), SYM(log), SYM(log10), SYM(log10l), SYM(modf),
  SYM(pow), SYM(powf), SYM(sin), SYM(sinf), SYM(sinh),
  SYM(tan), SYM(tanf), SYM(tanh),
  MAP("sincosf", sincosf_fake),

  // ---- time --------------------------------------------------------------
  SYM(clock), SYM(difftime), SYM(gmtime), SYM(gmtime_r), SYM(localtime),
  SYM(mktime), SYM(strftime), SYM(time), SYM(usleep),
  MAP("gettimeofday", gettimeofday_fake),

  // ---- locale ------------------------------------------------------------
  SYM(setlocale),

  // ---- setjmp ------------------------------------------------------------
  SYM(setjmp), SYM(longjmp),

  // ---- signals (stubbed) -------------------------------------------------
  MAP("signal", signal_fake),
  MAP("sigaction", sigaction_fake),

  // ---- posix / fs / process ----------------------------------------------
  MAP("open", open_fake), SYM(lseek), SYM(fstat),
  MAP("read", ng_read),
  MAP("write", ng_write),
  MAP("close", ng_close),
  MAP("pipe", ng_pipe),
  MAP("poll", ng_poll),
  MAP("ioctl", ioctl_fake),
  MAP("getpid", getpid_fake),
  MAP("getuid", getuid_fake),
  MAP("system", system_fake),
  SYM(getenv),

  // ---- net (stubbed) -----------------------------------------------------
  MAP("socket", socket_fake),
  MAP("connect", connect_fake),

  // ---- pthread -----------------------------------------------------------
  MAP("pthread_create", pthread_create_fake),
  { "pthread_join", (uintptr_t)&pthread_join },
  { "pthread_exit", (uintptr_t)&pthread_exit },
  { "pthread_key_create", (uintptr_t)&pthread_key_create },
  { "pthread_key_delete", (uintptr_t)&pthread_key_delete },
  { "pthread_getspecific", (uintptr_t)&pthread_getspecific },
  { "pthread_setspecific", (uintptr_t)&pthread_setspecific },
  { "pthread_attr_init", (uintptr_t)&pthread_attr_init },
  { "pthread_attr_destroy", (uintptr_t)&pthread_attr_destroy },
  { "pthread_attr_setdetachstate", (uintptr_t)&pthread_attr_setdetachstate },
  { "pthread_attr_setstacksize", (uintptr_t)&pthread_attr_setstacksize },
  MAP("pthread_once", pthread_once_fake),
  MAP("pthread_mutex_init", pthread_mutex_init_fake),
  MAP("pthread_mutex_destroy", pthread_mutex_destroy_fake),
  MAP("pthread_mutex_lock", pthread_mutex_lock_fake),
  MAP("pthread_mutex_unlock", pthread_mutex_unlock_fake),
  MAP("pthread_mutexattr_init", pthread_mutexattr_init_fake),
  MAP("pthread_mutexattr_settype", pthread_mutexattr_settype_fake),
  MAP("pthread_mutexattr_destroy", pthread_mutexattr_destroy_fake),
  MAP("pthread_cond_init", pthread_cond_init_fake),
  MAP("pthread_cond_destroy", pthread_cond_destroy_fake),
  MAP("pthread_cond_broadcast", pthread_cond_broadcast_fake),
  MAP("pthread_cond_signal", pthread_cond_signal_fake),
  MAP("pthread_cond_wait", pthread_cond_wait_fake),
  MAP("pthread_rwlock_rdlock", pthread_rwlock_rdlock_fake),
  MAP("pthread_rwlock_wrlock", pthread_rwlock_wrlock_fake),
  MAP("pthread_rwlock_unlock", pthread_rwlock_unlock_fake),

  // ---- NDK native-app-glue (native_glue.c) -------------------------------
  MAP("ALooper_prepare", ALooper_prepare),
  MAP("ALooper_addFd", ALooper_addFd),
  MAP("ALooper_pollAll", ALooper_pollAll),
  MAP("AInputQueue_attachLooper", AInputQueue_attachLooper),
  MAP("AInputQueue_detachLooper", AInputQueue_detachLooper),
  MAP("AInputQueue_getEvent", AInputQueue_getEvent),
  MAP("AInputQueue_preDispatchEvent", AInputQueue_preDispatchEvent),
  MAP("AInputQueue_finishEvent", AInputQueue_finishEvent),
  MAP("AInputEvent_getType", AInputEvent_getType),
  MAP("AKeyEvent_getAction", AKeyEvent_getAction),
  MAP("AKeyEvent_getKeyCode", AKeyEvent_getKeyCode),
  MAP("AMotionEvent_getAction", AMotionEvent_getAction),
  MAP("AMotionEvent_getPointerCount", AMotionEvent_getPointerCount),
  MAP("AMotionEvent_getX", AMotionEvent_getX),
  MAP("AMotionEvent_getY", AMotionEvent_getY),
  MAP("AConfiguration_new", AConfiguration_new),
  MAP("AConfiguration_delete", AConfiguration_delete),
  MAP("AConfiguration_fromAssetManager", AConfiguration_fromAssetManager),
  MAP("AConfiguration_getLanguage", AConfiguration_getLanguage),
  MAP("AConfiguration_getCountry", AConfiguration_getCountry),
  MAP("ANativeWindow_setBuffersGeometry", ANativeWindow_setBuffersGeometry),
  MAP("ANativeActivity_finish", ANativeActivity_finish),

  // ---- NDK AAssetManager (asset.c) ---------------------------------------
  MAP("AAssetManager_open", AAssetManager_open),
  MAP("AAsset_read", AAsset_read),
  MAP("AAsset_seek", AAsset_seek),
  MAP("AAsset_getLength", AAsset_getLength),
  MAP("AAsset_close", AAsset_close),

  // ---- EGL (mesa, linked) ------------------------------------------------
  GL(eglBindAPI), GL(eglChooseConfig), GL(eglCreateContext),
  GL(eglCreatePixmapSurface), GL(eglCreateWindowSurface), GL(eglDestroyContext),
  GL(eglDestroySurface), GL(eglGetConfigAttrib), GL(eglGetDisplay),
  GL(eglGetError), GL(eglGetProcAddress), GL(eglInitialize), GL(eglMakeCurrent),
  GL(eglQueryContext), GL(eglQueryString),
  MAP("eglQuerySurface", eglQuerySurface_fix),
  // eglSwapBuffers is hooked to draw the on-screen pointer before presenting
  MAP("eglSwapBuffers", input_swap_hook),
  GL(eglSwapInterval), GL(eglTerminate), GL(eglWaitGL),

  // ---- GLES2 (mesa, linked) ----------------------------------------------
  GL(glActiveTexture), GL(glAttachShader), GL(glBindAttribLocation),
  GL(glBindBuffer), GL(glBindFramebuffer), GL(glBindRenderbuffer),
  GL(glBindTexture), GL(glBlendEquation), GL(glBlendFunc), GL(glBufferData),
  GL(glBufferSubData), GL(glCheckFramebufferStatus), GL(glClear),
  GL(glClearColor), GL(glColorMask), GL(glCompileShader),
  GL(glCompressedTexImage2D), GL(glCreateProgram), GL(glCreateShader),
  GL(glCullFace), GL(glDeleteBuffers), GL(glDeleteFramebuffers),
  GL(glDeleteProgram), GL(glDeleteRenderbuffers), GL(glDeleteShader),
  GL(glDeleteTextures), GL(glDepthFunc), GL(glDepthMask), GL(glDisable),
  GL(glDisableVertexAttribArray), GL(glDrawArrays), GL(glDrawElements),
  GL(glEnable), GL(glEnableVertexAttribArray), GL(glFlush),
  GL(glFramebufferRenderbuffer), GL(glFramebufferTexture2D), GL(glFrontFace),
  GL(glGenBuffers), GL(glGenFramebuffers), GL(glGenRenderbuffers),
  GL(glGenTextures), GL(glGetAttribLocation), GL(glGetError), GL(glGetIntegerv),
  GL(glGetProgramInfoLog), GL(glGetProgramiv), GL(glGetShaderInfoLog),
  GL(glGetShaderiv), GL(glGetString), GL(glGetUniformLocation), GL(glIsEnabled),
  GL(glLineWidth), GL(glLinkProgram), GL(glPixelStorei), GL(glReadPixels),
  GL(glRenderbufferStorage), GL(glShaderBinary), GL(glShaderSource),
  GL(glStencilFunc), GL(glStencilOp), GL(glTexImage2D), GL(glTexParameterf),
  GL(glTexParameteri), GL(glTexSubImage2D), GL(glUniform1f), GL(glUniform1i),
  GL(glUniform2f), GL(glUniform3f), GL(glUniform4f), GL(glUniform4fv),
  GL(glUniform4i), GL(glUniformMatrix3fv), GL(glUniformMatrix4fv),
  GL(glUseProgram), GL(glVertexAttribPointer), GL(glViewport),

  // ---- OpenSL ES (opensles.c) --------------------------------------------
  { "slCreateEngine", (uintptr_t)&slCreateEngine },
  #define SL_IID(n) { "SL_IID_" #n, (uintptr_t)&SL_IID_##n }
  SL_IID(ANDROIDSIMPLEBUFFERQUEUE), SL_IID(BUFFERQUEUE),
  SL_IID(ENGINE), SL_IID(PLAY), SL_IID(VOLUME),
  #undef SL_IID
};

size_t dynlib_numfunctions = sizeof(dynlib_functions) / sizeof(*dynlib_functions);

void ffd_resolve_imports(so_module *mod) {
  so_relocate(mod);
  so_resolve(mod, dynlib_functions, dynlib_numfunctions, 1);
}
