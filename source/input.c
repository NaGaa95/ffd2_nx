/* input.c -- controller/touch -> Android touch events (FFD1-style emulation)
 *
 * FFD2, like FFD1, is touch-driven and ignores gamepad keys, so physical
 * controls are emulated as synthetic touches on the game's own on-screen
 * controls (enable the on-screen d-pad in the game's control settings). The
 * left stick / d-pad "press" the on-screen d-pad, the right stick drives a
 * pointer that A taps, X/+ hits the on-screen menu button, and B/- is BACK.
 * Real fingers (handheld) pass straight through. Everything is delivered as
 * proper multi-touch AMotionEvents (the engine reads pointer count + per-index
 * coordinates, with the pointer index in the POINTER_UP/DOWN action).
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <switch.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <math.h>

#include "input.h"
#include "config.h"
#include "native_glue.h"
#include "movie.h"
#include "util.h"

// on-screen control layout (fractions of the screen; taken from the FFD1 port
// and a good starting point for FFD2's very similar UI). The d-pad is a circle
// of radius DPAD_R*height centred at (DPAD_CX*width, DPAD_CY*height).
#define DPAD_CX 0.189f
#define DPAD_CY 0.709f
#define DPAD_R  0.192f
#define MENU_X  0.88125f
#define MENU_Y  0.06802f

// stable pointer ids for the mapped controls (kept distinct from finger ids 1..)
#define ID_DPAD   100
#define ID_MENU   101
#define ID_CURSOR 102

#define MAXP 6

static PadState pad;

// on-screen pointer (right stick), drawn by the swap hook
static volatile float cur_x, cur_y;
static volatile int cur_active;
static int prev_back;

// the touch points currently "down", in stable order (index == pointer index)
typedef struct { int id; float x, y; } TP;
static TP g_active[MAXP];
static int g_active_n;

static float clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

void input_init(void) {
  padConfigureInput(8, HidNpadStyleSet_NpadStandard);
  padInitializeAny(&pad);
  hidInitializeTouchScreen();
}

// send an AMotionEvent carrying the whole current g_active[] set with `action`
static void emit(int action) {
  float xs[MAXP], ys[MAXP];
  for (int i = 0; i < g_active_n; i++) { xs[i] = g_active[i].x; ys[i] = g_active[i].y; }
  ng_push_motion(action, g_active_n, xs, ys);
}

static int find_active(int id) {
  for (int i = 0; i < g_active_n; i++)
    if (g_active[i].id == id) return i;
  return -1;
}

// reconcile the desired touch set against what's down, emitting DOWN/POINTER_DOWN
// for new points, POINTER_UP/UP for lifted points, and one MOVE if any moved
static void reconcile(const TP *want, int want_n) {
  // lift points that are no longer wanted (high index first keeps indices valid)
  for (int i = g_active_n - 1; i >= 0; i--) {
    int keep = 0;
    for (int j = 0; j < want_n; j++)
      if (want[j].id == g_active[i].id) { keep = 1; break; }
    if (keep) continue;
    emit(g_active_n == 1 ? AMOTION_EVENT_ACTION_UP
                         : (AMOTION_EVENT_ACTION_POINTER_UP | (i << 8)));
    for (int k = i; k < g_active_n - 1; k++) g_active[k] = g_active[k + 1];
    g_active_n--;
  }

  // update positions of persisting points
  int moved = 0;
  for (int i = 0; i < g_active_n; i++)
    for (int j = 0; j < want_n; j++)
      if (want[j].id == g_active[i].id) {
        if (g_active[i].x != want[j].x || g_active[i].y != want[j].y) {
          g_active[i].x = want[j].x; g_active[i].y = want[j].y; moved = 1;
        }
        break;
      }

  // press new points
  int added = 0;
  for (int j = 0; j < want_n && g_active_n < MAXP; j++) {
    if (find_active(want[j].id) >= 0) continue;
    g_active[g_active_n] = want[j];
    g_active_n++;
    emit(g_active_n == 1 ? AMOTION_EVENT_ACTION_DOWN
                         : (AMOTION_EVENT_ACTION_POINTER_DOWN | ((g_active_n - 1) << 8)));
    added = 1;
  }

  if (moved && !added)
    emit(AMOTION_EVENT_ACTION_MOVE);
}

void input_update(void) {
  padUpdate(&pad);

  // while the FMV plays, any button / tap skips it; release any held touches
  if (movie_is_playing()) {
    const u64 pressed = padGetButtonsDown(&pad);
    HidTouchScreenState st = { 0 };
    int nt = hidGetTouchScreenStates(&st, 1) ? st.count : 0;
    if (nt > 0 || (pressed & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_X |
                              HidNpadButton_Y | HidNpadButton_Plus | HidNpadButton_Minus)))
      movie_request_skip();
    reconcile(NULL, 0);
    return;
  }

  const u64 d = padGetButtons(&pad);
  HidAnalogStickState ls = padGetStickPos(&pad, 0);
  HidAnalogStickState rs = padGetStickPos(&pad, 1);

  // B / - -> Android BACK key (the one key the engine acts on), on press edge
  int back = (d & (HidNpadButton_B | HidNpadButton_Minus)) != 0;
  if (back && !prev_back) {
    ng_push_key(AKEY_EVENT_ACTION_DOWN, AKEYCODE_BACK);
    ng_push_key(AKEY_EVENT_ACTION_UP, AKEYCODE_BACK);
  }
  prev_back = back;

  // right stick drives the on-screen pointer
  const float dead = 0.18f * 32767.0f;
  if (rs.x * rs.x + rs.y * rs.y > dead * dead) {
    if (!cur_active) { cur_active = 1; cur_x = screen_width * 0.5f; cur_y = screen_height * 0.5f; }
    const float speed = (config.cursor_speed > 0 ? config.cursor_speed : 32) * (screen_height / 720.0f);
    cur_x = clampf(cur_x + (rs.x / 32767.0f) * speed, 0, screen_width);
    cur_y = clampf(cur_y - (rs.y / 32767.0f) * speed, 0, screen_height);
  }

  // build the desired touch set for this frame -----------------------------
  TP want[MAXP];
  int wn = 0;

  // real fingers first (handheld touchscreen)
  HidTouchScreenState st = { 0 };
  int nt = hidGetTouchScreenStates(&st, 1) ? st.count : 0;
  if (nt > 0) cur_active = 0;
  for (int i = 0; i < nt && wn < MAXP; i++) {
    want[wn].id = 1 + i;
    want[wn].x = clampf(st.touches[i].x * (screen_width / 1280.0f), 0, screen_width);
    want[wn].y = clampf(st.touches[i].y * (screen_height / 720.0f), 0, screen_height);
    wn++;
  }

  // left stick / d-pad -> a touch on the on-screen d-pad ring
  float lx = 0, ly = 0;
  const float ldead = 0.35f * 32767.0f;
  if (ls.x * ls.x + ls.y * ls.y > ldead * ldead) { lx = ls.x / 32767.0f; ly = ls.y / 32767.0f; }
  if (d & HidNpadButton_Left)  lx -= 1.0f;
  if (d & HidNpadButton_Right) lx += 1.0f;
  if (d & HidNpadButton_Up)    ly += 1.0f;
  if (d & HidNpadButton_Down)  ly -= 1.0f;
  if ((lx != 0 || ly != 0) && wn < MAXP) {
    float m = sqrtf(lx * lx + ly * ly);
    if (m > 1.0f) { lx /= m; ly /= m; }
    const float R = DPAD_R * screen_height;
    want[wn].id = ID_DPAD;
    want[wn].x = clampf(DPAD_CX * screen_width + lx * R, 0, screen_width);
    want[wn].y = clampf(DPAD_CY * screen_height - ly * R, 0, screen_height);
    wn++;
  }

  // A taps the pointer (confirm / menu select)
  if ((d & HidNpadButton_A) && wn < MAXP) {
    if (!cur_active) { cur_active = 1; cur_x = screen_width * 0.5f; cur_y = screen_height * 0.5f; }
    want[wn].id = ID_CURSOR;
    want[wn].x = cur_x;
    want[wn].y = cur_y;
    wn++;
  }

  // X / + -> the on-screen menu button
  if ((d & (HidNpadButton_X | HidNpadButton_Plus)) && wn < MAXP) {
    want[wn].id = ID_MENU;
    want[wn].x = MENU_X * screen_width;
    want[wn].y = MENU_Y * screen_height;
    wn++;
  }

  reconcile(want, wn);
}

// draw the pointer as a small crosshair using scissored clears (needs no shader
// program), preserving the GL state the engine left bound
static void draw_cursor(void) {
  if (!cur_active)
    return;

  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  GLfloat cc[4];
  glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
  GLint sb[4];
  glGetIntegerv(GL_SCISSOR_BOX, sb);
  GLboolean se = glIsEnabled(GL_SCISSOR_TEST);

  const int cx = (int)cur_x;
  const int cy_gl = screen_height - (int)cur_y; // GL origin is bottom-left

  glEnable(GL_SCISSOR_TEST);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f); // black outline
  glScissor(cx - 8, cy_gl - 2, 16, 4); glClear(GL_COLOR_BUFFER_BIT);
  glScissor(cx - 2, cy_gl - 8, 4, 16); glClear(GL_COLOR_BUFFER_BIT);
  glClearColor(1.0f, 1.0f, 1.0f, 1.0f); // white centre
  glScissor(cx - 7, cy_gl - 1, 14, 2); glClear(GL_COLOR_BUFFER_BIT);
  glScissor(cx - 1, cy_gl - 7, 2, 14); glClear(GL_COLOR_BUFFER_BIT);

  glClearColor(cc[0], cc[1], cc[2], cc[3]);
  glScissor(sb[0], sb[1], sb[2], sb[3]);
  if (!se) glDisable(GL_SCISSOR_TEST);
}

unsigned int input_swap_hook(void *dpy, void *surface) {
  if (!movie_draw())
    draw_cursor();
  return (unsigned int)eglSwapBuffers((EGLDisplay)dpy, (EGLSurface)surface);
}
