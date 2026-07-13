/* jni_fake.c -- fake JNI environment for the engine's MainActivity calls
 *
 * The engine caches the JNIEnv + MainActivity object from the ANativeActivity
 * and calls Java services by name (GetStaticMethodID + Call*Method); we resolve
 * each to native C here.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <malloc.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "jni_fake.h"
#include "obb.h"
#include "gfx.h"
#include "movie.h"

#define JNI_OK 0
#define JNI_VERSION_1_6 0x00010006

typedef uint64_t juint;

// ---------------------------------------------------------------------------
// fake object model (tagged heap objects; IDs and classes are pooled/singleton)
// ---------------------------------------------------------------------------

enum {
  TAG_OBJECT = 0x4f424a31, // 'OBJ1'
  TAG_STRING = 0x53545231, // 'STR1'
  TAG_OBJARR = 0x4f415231, // 'OAR1'
  TAG_PRIARR = 0x50415231, // 'PAR1'
  TAG_ID     = 0x4d494431, // 'MID1'
  TAG_CLASS  = 0x434c5331, // 'CLS1'
};

typedef struct { uint32_t tag; char label[64]; } FakeObject;
typedef struct { uint32_t tag; char *utf; } FakeString;
typedef struct { uint32_t tag; int len; void **items; } FakeObjArray;
typedef struct { uint32_t tag; int len; int elem_size; void *data; } FakePriArray;
typedef struct { uint32_t tag; char name[64]; char sig[96]; } FakeID;

volatile int jni_quit_requested = 0;

// ---------------------------------------------------------------------------
// local reference registry (honours DeleteLocalRef / Push+PopLocalFrame)
// ---------------------------------------------------------------------------

#define MAX_LOCALS 16384
#define MAX_FRAMES 64
static void *locals[MAX_LOCALS];
static int locals_top = 0;
static int frames[MAX_FRAMES];
static int frame_top = 0;
static Mutex locals_lock;

static void *reg_local(void *ref) {
  if (ref) {
    mutexLock(&locals_lock);
    if (locals_top < MAX_LOCALS)
      locals[locals_top++] = ref;
    else
      debugPrintf("JNI: local ref table full, leaking %p\n", ref);
    mutexUnlock(&locals_lock);
  }
  return ref;
}

static void free_ref(void *ref) {
  if (!ref)
    return;
  switch (*(uint32_t *)ref) {
    case TAG_STRING: { FakeString *s = ref; free(s->utf); free(s); break; }
    case TAG_PRIARR: { FakePriArray *a = ref; free(a->data); free(a); break; }
    case TAG_OBJARR: { FakeObjArray *a = ref; free(a->items); free(a); break; }
    case TAG_OBJECT: free(ref); break;
    default: break; // TAG_ID / TAG_CLASS are never freed
  }
}

static void delete_local(void *ref) {
  if (!ref)
    return;
  mutexLock(&locals_lock);
  for (int i = locals_top - 1; i >= 0; i--) {
    if (locals[i] == ref) {
      locals[i] = locals[--locals_top];
      free_ref(ref);
      break;
    }
  }
  mutexUnlock(&locals_lock);
}

// ---------------------------------------------------------------------------
// fake object constructors
// ---------------------------------------------------------------------------

void *jni_make_string(const char *utf) {
  FakeString *s = calloc(1, sizeof(*s));
  s->tag = TAG_STRING;
  s->utf = strdup(utf ? utf : "");
  return reg_local(s);
}

static void *make_pri_array_adopt(void *data, int len, int elem_size) {
  FakePriArray *a = calloc(1, sizeof(*a));
  a->tag = TAG_PRIARR;
  a->len = len;
  a->elem_size = elem_size;
  a->data = data;
  return reg_local(a);
}

static const char *obj_str(void *jstr) {
  FakeString *s = jstr;
  if (s && s->tag == TAG_STRING)
    return s->utf;
  return "";
}

// ---------------------------------------------------------------------------
// software keyboard (createEditText / getEditText / isEditTextExec)
// ---------------------------------------------------------------------------

static char g_edit_text[256] = "";

static void show_switch_keyboard(const char *initial, int numeric) {
  SwkbdConfig swkbd;
  char out[sizeof(g_edit_text)];
  snprintf(out, sizeof(out), "%s", initial ? initial : "");

  if (R_FAILED(swkbdCreate(&swkbd, 0))) {
    debugPrintf("swkbdCreate failed\n");
    snprintf(g_edit_text, sizeof(g_edit_text), "%s", out);
    return;
  }
  swkbdConfigMakePresetDefault(&swkbd);
  if (numeric)
    swkbdConfigSetType(&swkbd, SwkbdType_NumPad);
  swkbdConfigSetInitialText(&swkbd, out);
  swkbdConfigSetStringLenMax(&swkbd, (u32)sizeof(g_edit_text) - 1);

  if (R_SUCCEEDED(swkbdShow(&swkbd, out, sizeof(out))))
    snprintf(g_edit_text, sizeof(g_edit_text), "%s", out);
  else
    snprintf(g_edit_text, sizeof(g_edit_text), "%s", initial ? initial : "");
  swkbdClose(&swkbd);
}

// singletons (never freed)
static FakeObject *g_class = NULL;
static FakeObject *g_thiz = NULL;

void *jni_make_thiz(void) {
  if (!g_thiz) {
    g_thiz = calloc(1, sizeof(*g_thiz));
    g_thiz->tag = TAG_CLASS;
    strcpy(g_thiz->label, "MainActivity");
  }
  return g_thiz;
}

static void *get_class(void) {
  if (!g_class) {
    g_class = calloc(1, sizeof(*g_class));
    g_class->tag = TAG_CLASS;
    strcpy(g_class->label, "MainActivityClass");
  }
  return g_class;
}

// ---------------------------------------------------------------------------
// method/field ID pool
// ---------------------------------------------------------------------------

#define MAX_IDS 256
static FakeID id_pool[MAX_IDS];
static int id_count = 0;

static FakeID *get_id(const char *name, const char *sig) {
  for (int i = 0; i < id_count; i++)
    if (!strcmp(id_pool[i].name, name) && !strcmp(id_pool[i].sig, sig))
      return &id_pool[i];
  if (id_count >= MAX_IDS) {
    debugPrintf("JNI: id pool exhausted (%s)\n", name);
    return &id_pool[0];
  }
  FakeID *id = &id_pool[id_count++];
  id->tag = TAG_ID;
  strncpy(id->name, name, sizeof(id->name) - 1);
  strncpy(id->sig, sig, sizeof(id->sig) - 1);
  return id;
}

static uint64_t now_ms(void) {
  return armTicksToNs(armGetSystemTick()) / 1000000ull;
}

// createFolder(path): the engine makes save subfolders under internalDataPath,
// which we point at the game folder.
static void create_folder(const char *rel) {
  while (*rel == '/') rel++;
  char path[512];
  snprintf(path, sizeof(path), "%s/%s", game_dir(), rel);
  // create each path component in turn
  for (char *p = path + strlen(game_dir()) + 1; *p; p++) {
    if (*p == '/') { *p = 0; mkdir(path, 0777); *p = '/'; }
  }
  mkdir(path, 0777);
}

// ---------------------------------------------------------------------------
// MainActivity method dispatch (by name; static and instance share handlers)
// ---------------------------------------------------------------------------

static juint call_int(const char *name, va_list va) {
  if (!strcmp(name, "getLanguage"))   return (juint)config.language;
  if (!strcmp(name, "getVersionCode")) return 10700; // 1.0.7

  // movie playback (see movie.c)
  if (!strcmp(name, "playAssertMedia")) {
    int index = va_arg(va, int);
    int progress = va_arg(va, int);
    return (juint)movie_play(index, progress);
  }
  if (!strcmp(name, "isPlayMedia")) return (juint)movie_is_playing();

  // keyboard: modal, so never "in progress" on poll
  if (!strcmp(name, "isEditTextExec")) return 0;

  // key lock (screen lock) -- never locked
  if (!strcmp(name, "getKeyLock")) return 0;

  // google play / cloud / achievements: all offline
  if (!strcmp(name, "isOKAchievement") || !strcmp(name, "isConnectedGoogleClientApi"))
    return 0;

  (void)va;
  return 0;
}

static juint call_long(const char *name, va_list va) {
  if (!strcmp(name, "getCurrentTime")) {
    // epoch-anchored but monotonic (from the boot tick), so frame deltas are stable
    static uint64_t base_ms = 0;
    uint64_t mono = now_ms();
    if (base_ms == 0) {
      int64_t sec = (int64_t)time(NULL);
      base_ms = (sec > 0 ? (uint64_t)sec * 1000ull : 0) - mono;
    }
    return (juint)(base_ms + mono);
  }
  if (!strcmp(name, "getUseMemory")) {
    struct mallinfo mi = mallinfo();
    return (juint)(uint32_t)mi.uordblks;
  }
  (void)va;
  return 0;
}

static void *call_object(const char *name, va_list va) {
  // OBB access: the engine reads byte ranges out of main.obb
  if (!strcmp(name, "loadFileDataFromObb")) {
    int offset = va_arg(va, int);
    int length = va_arg(va, int);
    if (offset < 0 || length < 0)
      return NULL;
    size_t got = 0;
    void *buf = obb_read_range((size_t)offset, (size_t)length, &got);
    if (!buf)
      return NULL;
    // Java returns a byte[length]; match it even if the file read short
    if ((int)got < length) {
      void *fixed = realloc(buf, length ? length : 1);
      if (fixed) { buf = fixed; memset((char *)buf + got, 0, length - got); }
    }
    return make_pri_array_adopt(buf, length, 1);
  }

  // PNG decode -> int[] { w, h, ARGB... }
  if (!strcmp(name, "loadTexture")) {
    FakePriArray *in = va_arg(va, void *);
    if (!in || in->tag != TAG_PRIARR)
      return NULL;
    int count = 0;
    int *pix = gfx_load_texture(in->data, in->len, &count);
    return pix ? make_pri_array_adopt(pix, count, 4) : NULL;
  }

  // paths / identity
  if (!strcmp(name, "getObbPath")) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", game_dir(), OBB_NAME);
    return jni_make_string(path);
  }
  if (!strcmp(name, "getVersionName"))
    return jni_make_string("1.0.7");
  if (!strcmp(name, "GetUUID") || !strcmp(name, "getUUID"))
    return jni_make_string("00000000-0000-0000-0000-000000000000");

  // date/time
  if (!strcmp(name, "getCalender")) {
    time_t t = time(NULL);
    struct tm tmv;
    char buf[64] = "2020/1/1 0:0:0";
    if (t > 0 && localtime_r(&t, &tmv)) {
      snprintf(buf, sizeof(buf), "%d/%d/%d %d:%d:%d",
               tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
               tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    }
    return jni_make_string(buf);
  }

  // launch options / web links: none
  if (!strcmp(name, "getLaunchOption") || !strcmp(name, "getWebViewLinkURL"))
    return jni_make_string("");

  // keyboard result
  if (!strcmp(name, "getEditText"))
    return jni_make_string(g_edit_text);

  // cloud save/load: report a clean offline / no-data state
  if (!strcmp(name, "loadarr"))
    return NULL; // no cloud save present
  if (!strcmp(name, "savearr")) {
    (void)va_arg(va, void *); // the byte[] payload; ignored offline
    return jni_make_string("NG");
  }
  if (!strcmp(name, "cloud_load_first"))  return jni_make_string("NG");
  if (!strcmp(name, "cloud_load_second")) return jni_make_string("ANDSTX");
  if (!strcmp(name, "cloud_save_check"))  return jni_make_string("NONE");
  if (!strcmp(name, "logincheck"))        return jni_make_string("IOX");
  if (!strcmp(name, "cl_storage_check"))  return jni_make_string("OK");

  (void)va;
  return NULL;
}

static void call_void(const char *name, va_list va) {
  // keyboard
  if (!strcmp(name, "createEditText")) {
    const char *initial = obj_str(va_arg(va, void *));
    int type = va_arg(va, int);
    show_switch_keyboard(initial, type != 0);
    return;
  }

  // movie
  if (!strcmp(name, "stopMedia")) { movie_stop(); return; }

  // filesystem
  if (!strcmp(name, "createFolder")) {
    create_folder(obj_str(va_arg(va, void *)));
    return;
  }

  // launch option / power / clipboard: harmless no-ops
  if (!strcmp(name, "setLaunchOption") || !strcmp(name, "sleepIdleTimerDisabled") ||
      !strcmp(name, "copyText"))
    return;

  // lifecycle
  if (!strcmp(name, "finish") || !strcmp(name, "appEnd")) {
    jni_quit_requested = 1;
    return;
  }

  // web / store / cloud / achievements: all disabled
  if (!strcmp(name, "webTo") || !strcmp(name, "openLink") || !strcmp(name, "openFFP") ||
      !strcmp(name, "openChange") || !strcmp(name, "popupWebView") ||
      !strcmp(name, "popupLastWebView") || !strcmp(name, "signIn") ||
      !strcmp(name, "silentSignIn") || !strcmp(name, "unlockAchievement") ||
      !strcmp(name, "showAchievements"))
    return;

  (void)va;
}

// ---------------------------------------------------------------------------
// JNIEnv function implementations
// ---------------------------------------------------------------------------

static juint j_GetVersion(void *env) { (void)env; return JNI_VERSION_1_6; }
static void *j_FindClass(void *env, const char *name) { (void)env; (void)name; return get_class(); }
static void *j_GetObjectClass(void *env, void *obj) { (void)env; (void)obj; return get_class(); }
static void *j_GetMethodID(void *env, void *cls, const char *name, const char *sig) {
  (void)env; (void)cls; return get_id(name, sig);
}

static void *j_NewGlobalRef(void *env, void *obj) {
  (void)env;
  mutexLock(&locals_lock);
  for (int i = locals_top - 1; i >= 0; i--)
    if (locals[i] == obj) { locals[i] = locals[--locals_top]; break; }
  mutexUnlock(&locals_lock);
  return obj;
}
static void j_DeleteGlobalRef(void *env, void *obj) { (void)env; free_ref(obj); }
static void j_DeleteLocalRef(void *env, void *obj) { (void)env; delete_local(obj); }
static void *j_NewLocalRef(void *env, void *obj) { (void)env; return obj; }
static juint j_IsSameObject(void *env, void *a, void *b) { (void)env; return a == b; }
static juint j_EnsureLocalCapacity(void *env, int cap) { (void)env; (void)cap; return 0; }

static juint j_PushLocalFrame(void *env, int cap) {
  (void)env; (void)cap;
  mutexLock(&locals_lock);
  if (frame_top < MAX_FRAMES)
    frames[frame_top++] = locals_top;
  mutexUnlock(&locals_lock);
  return 0;
}
static void *j_PopLocalFrame(void *env, void *result) {
  (void)env;
  mutexLock(&locals_lock);
  const int mark = frame_top > 0 ? frames[--frame_top] : 0;
  for (int i = mark; i < locals_top; i++)
    if (locals[i] != result)
      free_ref(locals[i]);
  locals_top = mark;
  if (result && locals_top < MAX_LOCALS)
    locals[locals_top++] = result;
  mutexUnlock(&locals_lock);
  return result;
}

// --- Call<type>Method (instance + static share name dispatch) ---------------

#define CALL_VARIADIC(fn, ret_t, dispatch) \
  static ret_t fn(void *env, void *recv, FakeID *id, ...) { \
    (void)env; (void)recv; va_list va; va_start(va, id); \
    ret_t r = dispatch(id->name, va); va_end(va); return r; } \
  static ret_t fn##V(void *env, void *recv, FakeID *id, va_list va) { \
    (void)env; (void)recv; return dispatch(id->name, va); }

CALL_VARIADIC(j_CallObjectMethod, void *, call_object)
CALL_VARIADIC(j_CallIntMethod, juint, call_int)
CALL_VARIADIC(j_CallBooleanMethod, juint, call_int)
CALL_VARIADIC(j_CallLongMethod, juint, call_long)

static void j_CallVoidMethod(void *env, void *recv, FakeID *id, ...) {
  (void)env; (void)recv; va_list va; va_start(va, id); call_void(id->name, va); va_end(va);
}
static void j_CallVoidMethodV(void *env, void *recv, FakeID *id, va_list va) {
  (void)env; (void)recv; call_void(id->name, va);
}

// static variants reuse the same dispatchers
#define j_CallStaticObjectMethod   j_CallObjectMethod
#define j_CallStaticObjectMethodV  j_CallObjectMethodV
#define j_CallStaticIntMethod      j_CallIntMethod
#define j_CallStaticIntMethodV     j_CallIntMethodV
#define j_CallStaticBooleanMethod  j_CallBooleanMethod
#define j_CallStaticBooleanMethodV j_CallBooleanMethodV
#define j_CallStaticLongMethod     j_CallLongMethod
#define j_CallStaticLongMethodV    j_CallLongMethodV
#define j_CallStaticVoidMethod     j_CallVoidMethod
#define j_CallStaticVoidMethodV    j_CallVoidMethodV

// --- strings ----------------------------------------------------------------

static void *j_NewStringUTF(void *env, const char *utf) { (void)env; return jni_make_string(utf); }
static const char *j_GetStringUTFChars(void *env, void *jstr, uint8_t *is_copy) {
  (void)env; if (is_copy) *is_copy = 0; return obj_str(jstr);
}
static void j_ReleaseStringUTFChars(void *env, void *jstr, const char *utf) { (void)env; (void)jstr; (void)utf; }
static juint j_GetStringUTFLength(void *env, void *jstr) { (void)env; return strlen(obj_str(jstr)); }
static juint j_GetStringLength(void *env, void *jstr) { (void)env; return strlen(obj_str(jstr)); }

// --- arrays -----------------------------------------------------------------

static juint j_GetArrayLength(void *env, void *arr) {
  (void)env;
  FakeObjArray *a = arr; // len is at the same offset in FakeObjArray/FakePriArray
  if (a && (a->tag == TAG_PRIARR || a->tag == TAG_OBJARR))
    return a->len;
  return 0;
}

static void *new_pri_array(int len, int elem_size) {
  void *data = calloc(len ? len : 1, elem_size);
  return make_pri_array_adopt(data, len, elem_size);
}
static void *j_NewByteArray(void *env, int len) { (void)env; return new_pri_array(len, 1); }
static void *j_NewIntArray(void *env, int len) { (void)env; return new_pri_array(len, 4); }
static void *j_NewFloatArray(void *env, int len) { (void)env; return new_pri_array(len, 4); }

static void *j_GetPriArrayElements(void *env, void *arr, uint8_t *is_copy) {
  (void)env; if (is_copy) *is_copy = 0;
  FakePriArray *a = arr;
  return (a && a->tag == TAG_PRIARR) ? a->data : NULL;
}
static void j_ReleasePriArrayElements(void *env, void *arr, void *elems, int mode) {
  (void)env; (void)arr; (void)elems; (void)mode;
}
static void j_GetPriArrayRegion(void *env, void *arr, int start, int len, void *buf) {
  (void)env;
  FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR && start >= 0 && start + len <= a->len)
    memcpy(buf, (char *)a->data + (size_t)start * a->elem_size, (size_t)len * a->elem_size);
}
static void j_SetPriArrayRegion(void *env, void *arr, int start, int len, const void *buf) {
  (void)env;
  FakePriArray *a = arr;
  if (a && a->tag == TAG_PRIARR && start >= 0 && start + len <= a->len)
    memcpy((char *)a->data + (size_t)start * a->elem_size, buf, (size_t)len * a->elem_size);
}

// --- misc -------------------------------------------------------------------

static juint j_RegisterNatives(void *env, void *cls, void *methods, int n) {
  (void)env; (void)cls; (void)methods; (void)n;
  return 0;
}
static juint j_GetJavaVM(void *env, void **vm) { (void)env; *vm = fake_vm; return JNI_OK; }
static juint j_ExceptionCheck(void *env) { (void)env; return 0; }
static void *j_ExceptionOccurred(void *env) { (void)env; return NULL; }
static void j_void1(void *env) { (void)env; }
static juint j_unimplemented(void) { return 0; }

// ---------------------------------------------------------------------------
// table assembly (indices per the JNI specification)
// ---------------------------------------------------------------------------

static void *env_table[233];
static void **env_table_ptr = env_table;
void *fake_env = &env_table_ptr;

static juint vm_DestroyJavaVM(void *vm) { (void)vm; return JNI_OK; }
static juint vm_AttachCurrentThread(void *vm, void **env, void *args) {
  (void)vm; (void)args; if (env) *env = fake_env; return JNI_OK;
}
static juint vm_DetachCurrentThread(void *vm) { (void)vm; return JNI_OK; }
static juint vm_GetEnv(void *vm, void **env, int version) {
  (void)vm; (void)version; if (env) *env = fake_env; return JNI_OK;
}
static void *vm_table[8];
static void **vm_table_ptr = vm_table;
void *fake_vm = &vm_table_ptr;

void jni_init(void) {
  mutexInit(&locals_lock);

  for (int i = 0; i < 233; i++)
    env_table[i] = (void *)j_unimplemented;

  env_table[4]   = (void *)j_GetVersion;
  env_table[6]   = (void *)j_FindClass;
  env_table[15]  = (void *)j_ExceptionOccurred;
  env_table[16]  = (void *)j_void1; // ExceptionDescribe
  env_table[17]  = (void *)j_void1; // ExceptionClear
  env_table[19]  = (void *)j_PushLocalFrame;
  env_table[20]  = (void *)j_PopLocalFrame;
  env_table[21]  = (void *)j_NewGlobalRef;
  env_table[22]  = (void *)j_DeleteGlobalRef;
  env_table[23]  = (void *)j_DeleteLocalRef;
  env_table[24]  = (void *)j_IsSameObject;
  env_table[25]  = (void *)j_NewLocalRef;
  env_table[26]  = (void *)j_EnsureLocalCapacity;
  env_table[31]  = (void *)j_GetObjectClass;
  env_table[33]  = (void *)j_GetMethodID;
  env_table[34]  = (void *)j_CallObjectMethod;
  env_table[35]  = (void *)j_CallObjectMethodV;
  env_table[37]  = (void *)j_CallBooleanMethod;
  env_table[38]  = (void *)j_CallBooleanMethodV;
  env_table[49]  = (void *)j_CallIntMethod;
  env_table[50]  = (void *)j_CallIntMethodV;
  env_table[53]  = (void *)j_CallLongMethod;
  env_table[54]  = (void *)j_CallLongMethodV;
  env_table[61]  = (void *)j_CallVoidMethod;
  env_table[62]  = (void *)j_CallVoidMethodV;
  env_table[113] = (void *)j_GetMethodID;            // GetStaticMethodID
  env_table[114] = (void *)j_CallStaticObjectMethod;
  env_table[115] = (void *)j_CallStaticObjectMethodV;
  env_table[117] = (void *)j_CallStaticBooleanMethod;
  env_table[118] = (void *)j_CallStaticBooleanMethodV;
  env_table[129] = (void *)j_CallStaticIntMethod;
  env_table[130] = (void *)j_CallStaticIntMethodV;
  env_table[132] = (void *)j_CallStaticLongMethod;
  env_table[133] = (void *)j_CallStaticLongMethodV;
  env_table[141] = (void *)j_CallStaticVoidMethod;
  env_table[142] = (void *)j_CallStaticVoidMethodV;
  env_table[144] = (void *)j_GetMethodID;            // GetStaticFieldID
  env_table[164] = (void *)j_GetStringLength;
  env_table[167] = (void *)j_NewStringUTF;
  env_table[168] = (void *)j_GetStringUTFLength;
  env_table[169] = (void *)j_GetStringUTFChars;
  env_table[170] = (void *)j_ReleaseStringUTFChars;
  env_table[171] = (void *)j_GetArrayLength;
  env_table[176] = (void *)j_NewByteArray;
  env_table[179] = (void *)j_NewIntArray;
  env_table[181] = (void *)j_NewFloatArray;
  for (int i = 183; i <= 190; i++) env_table[i] = (void *)j_GetPriArrayElements;
  for (int i = 191; i <= 198; i++) env_table[i] = (void *)j_ReleasePriArrayElements;
  for (int i = 199; i <= 206; i++) env_table[i] = (void *)j_GetPriArrayRegion;
  for (int i = 207; i <= 214; i++) env_table[i] = (void *)j_SetPriArrayRegion;
  env_table[215] = (void *)j_RegisterNatives;
  env_table[219] = (void *)j_GetJavaVM;
  env_table[222] = (void *)j_GetPriArrayElements;     // GetPrimitiveArrayCritical
  env_table[223] = (void *)j_ReleasePriArrayElements; // ReleasePrimitiveArrayCritical
  env_table[226] = (void *)j_NewGlobalRef;            // NewWeakGlobalRef
  env_table[227] = (void *)j_DeleteGlobalRef;         // DeleteWeakGlobalRef
  env_table[228] = (void *)j_ExceptionCheck;

  vm_table[3] = (void *)vm_DestroyJavaVM;
  vm_table[4] = (void *)vm_AttachCurrentThread;
  vm_table[5] = (void *)vm_DetachCurrentThread;
  vm_table[6] = (void *)vm_GetEnv;
  vm_table[7] = (void *)vm_AttachCurrentThread;
}
