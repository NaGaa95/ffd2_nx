/* native_glue.h -- android_native_app_glue emulation for libchange.so (see .c)
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __NATIVE_GLUE_H__
#define __NATIVE_GLUE_H__

#include <stddef.h>
#include <stdint.h>

// AInputEvent types / actions / keycodes we synthesise
#define AINPUT_EVENT_TYPE_KEY    1
#define AINPUT_EVENT_TYPE_MOTION 2

#define AKEY_EVENT_ACTION_DOWN 0
#define AKEY_EVENT_ACTION_UP   1
#define AKEYCODE_BACK          4
#define AKEYCODE_DPAD_UP       19
#define AKEYCODE_DPAD_DOWN     20
#define AKEYCODE_DPAD_LEFT     21
#define AKEYCODE_DPAD_RIGHT    22
#define AKEYCODE_DPAD_CENTER   23

#define AMOTION_EVENT_ACTION_DOWN         0
#define AMOTION_EVENT_ACTION_UP           1
#define AMOTION_EVENT_ACTION_MOVE         2
#define AMOTION_EVENT_ACTION_CANCEL       3
#define AMOTION_EVENT_ACTION_POINTER_DOWN 5
#define AMOTION_EVENT_ACTION_POINTER_UP   6

#define NG_MAX_POINTERS 8

// ---- control API (called from main) ---------------------------------------

// initialise looper/queue/pipe state; call once before ng_start_activity
void ng_init(void);

// build the fake ANativeActivity and run the engine's ANativeActivity_onCreate,
// then drive onStart/onResume/onInputQueueCreated/onNativeWindowCreated/
// onWindowFocusChanged(true). native_window is passed straight to the engine
// (it must be the libnx NWindow* the engine will hand to eglCreateWindowSurface).
// returns 0 on success.
int ng_start_activity(void (*onCreate)(void *activity, void *savedState, size_t savedStateSize),
                      void *native_window);

// drive focus-lost + window/queue destroyed + pause/stop/destroy on shutdown
void ng_stop_activity(void);

// push one input event from the main thread (coords in render pixels)
void ng_push_motion(int action, int pointer_count, const float *xs, const float *ys);
void ng_push_key(int action, int keycode);

// the engine asked to finish (ANativeActivity_finish / android_main returned)
int ng_destroy_requested(void);

// ---- import entry points (referenced by imports.c) ------------------------

// virtual pipe / fd layer used by the glue's command channel
int  ng_pipe(int fds[2]);
long ng_read(int fd, void *buf, size_t n);
long ng_write(int fd, const void *buf, size_t n);
int  ng_close(int fd);
int  ng_poll(void *fds, unsigned nfds, int timeout);

// ALooper
void *ALooper_prepare(int opts);
int   ALooper_addFd(void *looper, int fd, int ident, int events, void *cb, void *data);
int   ALooper_pollAll(int timeoutMillis, int *outFd, int *outEvents, void **outData);

// AInputQueue
int  AInputQueue_getEvent(void *queue, void **outEvent);
int  AInputQueue_preDispatchEvent(void *queue, void *event);
void AInputQueue_finishEvent(void *queue, void *event, int handled);
void AInputQueue_attachLooper(void *queue, void *looper, int ident, void *cb, void *data);
void AInputQueue_detachLooper(void *queue);

// AInputEvent / AKeyEvent / AMotionEvent
int    AInputEvent_getType(const void *e);
int    AKeyEvent_getAction(const void *e);
int    AKeyEvent_getKeyCode(const void *e);
int    AMotionEvent_getAction(const void *e);
size_t AMotionEvent_getPointerCount(const void *e);
float  AMotionEvent_getX(const void *e, size_t idx);
float  AMotionEvent_getY(const void *e, size_t idx);

// AConfiguration
void *AConfiguration_new(void);
void  AConfiguration_delete(void *c);
void  AConfiguration_fromAssetManager(void *c, void *mgr);
void  AConfiguration_getLanguage(void *c, char *out);
void  AConfiguration_getCountry(void *c, char *out);

// ANativeWindow / ANativeActivity
int  ANativeWindow_setBuffersGeometry(void *window, int w, int h, int format);
void ANativeActivity_finish(void *activity);

#endif
