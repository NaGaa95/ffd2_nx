/* movie.c -- ffmpeg-backed FMV player for MainActivity.playAssertMedia
 *
 * A decode thread demuxes movie_00{e,j}.mp4 (H.264 + AAC); audio is resampled to
 * the OpenSL ES device rate and pushed to the movie ring (opensles_movie_*),
 * whose playback position is the A/V clock, and video is scaled to RGBA and
 * queued. movie_draw() (from the eglSwapBuffers hook, where the GL context is
 * current) presents the frame due at the audio clock as a letterboxed quad.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <switch.h>
#include <GLES2/gl2.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>

#include "movie.h"
#include "config.h"
#include "opensles.h"
#include "util.h"

#define VQ_CAP 12

typedef struct { uint8_t *rgba; size_t cap; double pts; } Slot;

static Mutex g_mtx;
static CondVar g_cond;

static volatile int g_active, g_stop, g_decode_done;
static int g_finished; // engine thread only

static pthread_t g_thread;
static int g_thread_ok;
static char g_path[512];

static Slot g_slots[VQ_CAP];
static int g_head, g_tail, g_count;

static int g_vw, g_vh;
static int g_have_audio;
static int g_dev_rate = 44100;
static uint64_t g_start_tick;      // fallback clock when there is no audio
static double g_last_enqueued_pts;

// GL state, created once on the engine thread and kept for the app's lifetime
static int g_gl_ready, g_gl_failed;
static GLuint g_prog, g_tex;
static GLint g_a_pos, g_a_uv, g_u_tex;
static int g_tex_w, g_tex_h;
static double g_last_pts = -1.0;
static int g_have_frame;

static double now_s(void) {
  return (double)(armTicksToNs(armGetSystemTick()) - g_start_tick) / 1e9;
}

// scale a decoded frame to RGBA and enqueue it (blocks while the queue is full)
static int enqueue_video(struct SwsContext *sws, AVCodecContext *vctx, AVFrame *fr, double pts) {
  mutexLock(&g_mtx);
  while (g_count >= VQ_CAP && !g_stop)
    condvarWait(&g_cond, &g_mtx);
  if (g_stop) { mutexUnlock(&g_mtx); return -1; }
  int slot = g_tail;
  mutexUnlock(&g_mtx);

  Slot *s = &g_slots[slot];
  size_t need = (size_t)g_vw * g_vh * 4;
  if (s->cap < need) {
    uint8_t *nb = realloc(s->rgba, need);
    if (!nb) return -1;
    s->rgba = nb;
    s->cap = need;
  }
  uint8_t *dst[4] = { s->rgba, NULL, NULL, NULL };
  int dstride[4] = { g_vw * 4, 0, 0, 0 };
  sws_scale(sws, (const uint8_t *const *)fr->data, fr->linesize, 0, vctx->height, dst, dstride);
  s->pts = pts;

  mutexLock(&g_mtx);
  g_tail = (g_tail + 1) % VQ_CAP;
  g_count++;
  if (pts > g_last_enqueued_pts) g_last_enqueued_pts = pts;
  condvarWakeAll(&g_cond);
  mutexUnlock(&g_mtx);
  return 0;
}

static void decode_audio(AVCodecContext *actx, SwrContext *swr, AVFrame *fr,
                         uint8_t **outbuf, int *outcap) {
  int out_samples = (int)av_rescale_rnd(swr_get_delay(swr, actx->sample_rate) + fr->nb_samples,
                                        g_dev_rate, actx->sample_rate, AV_ROUND_UP);
  int need = out_samples * 2 * 2; // stereo S16
  if (*outcap < need) {
    uint8_t *nb = realloc(*outbuf, need);
    if (!nb) return;
    *outbuf = nb; *outcap = need;
  }
  int n = swr_convert(swr, outbuf, out_samples,
                      (const uint8_t **)fr->extended_data, fr->nb_samples);
  if (n > 0)
    opensles_movie_queue((const int16_t *)*outbuf, n);
}

static void *decode_thread(void *arg) {
  (void)arg;
  AVFormatContext *fmt = NULL;
  AVCodecContext *vctx = NULL, *actx = NULL;
  struct SwsContext *sws = NULL;
  SwrContext *swr = NULL;
  AVPacket *pkt = NULL;
  AVFrame *frame = NULL;
  uint8_t *outbuf = NULL;
  int outcap = 0;

  if (avformat_open_input(&fmt, g_path, NULL, NULL) < 0)
    goto done;
  if (avformat_find_stream_info(fmt, NULL) < 0)
    goto done;

  int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
  int as = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
  if (vs < 0)
    goto done;

  const AVCodec *vc = avcodec_find_decoder(fmt->streams[vs]->codecpar->codec_id);
  vctx = avcodec_alloc_context3(vc);
  avcodec_parameters_to_context(vctx, fmt->streams[vs]->codecpar);
  if (avcodec_open2(vctx, vc, NULL) < 0)
    goto done;

  g_vw = vctx->width;
  g_vh = vctx->height;
  sws = sws_getContext(vctx->width, vctx->height, vctx->pix_fmt,
                       g_vw, g_vh, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
  if (!sws)
    goto done;

  if (as >= 0) {
    const AVCodec *ac = avcodec_find_decoder(fmt->streams[as]->codecpar->codec_id);
    actx = avcodec_alloc_context3(ac);
    avcodec_parameters_to_context(actx, fmt->streams[as]->codecpar);
    if (avcodec_open2(actx, ac, NULL) == 0) {
      g_dev_rate = opensles_movie_begin(actx->sample_rate);
      if (g_dev_rate <= 0) g_dev_rate = actx->sample_rate;
      AVChannelLayout out_ch;
      av_channel_layout_default(&out_ch, 2);
      if (swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, g_dev_rate,
                              &actx->ch_layout, actx->sample_fmt, actx->sample_rate,
                              0, NULL) == 0 && swr_init(swr) == 0) {
        g_have_audio = 1;
        opensles_movie_set_paused(0); // the ring begins paused; start it
      }
      av_channel_layout_uninit(&out_ch);
    }
  }

  pkt = av_packet_alloc();
  frame = av_frame_alloc();
  const AVRational vtb = fmt->streams[vs]->time_base;
  double vcount = 0;

  while (!g_stop && av_read_frame(fmt, pkt) >= 0) {
    if (pkt->stream_index == vs) {
      if (avcodec_send_packet(vctx, pkt) == 0) {
        while (avcodec_receive_frame(vctx, frame) == 0) {
          int64_t ts = frame->best_effort_timestamp;
          double pts = (ts == AV_NOPTS_VALUE) ? (vcount / 30.0) : ts * av_q2d(vtb);
          vcount++;
          if (enqueue_video(sws, vctx, frame, pts) < 0) { av_packet_unref(pkt); goto flush; }
        }
      }
    } else if (g_have_audio && pkt->stream_index == as) {
      if (avcodec_send_packet(actx, pkt) == 0)
        while (avcodec_receive_frame(actx, frame) == 0)
          decode_audio(actx, swr, frame, &outbuf, &outcap);
    }
    av_packet_unref(pkt);
  }

flush:
  if (!g_stop && avcodec_send_packet(vctx, NULL) == 0) {
    while (avcodec_receive_frame(vctx, frame) == 0) {
      int64_t ts = frame->best_effort_timestamp;
      double pts = (ts == AV_NOPTS_VALUE) ? (vcount / 30.0) : ts * av_q2d(vtb);
      vcount++;
      if (enqueue_video(sws, vctx, frame, pts) < 0) break;
    }
  }

done:
  free(outbuf);
  if (frame) av_frame_free(&frame);
  if (pkt) av_packet_free(&pkt);
  if (swr) swr_free(&swr);
  if (sws) sws_freeContext(sws);
  if (actx) avcodec_free_context(&actx);
  if (vctx) avcodec_free_context(&vctx);
  if (fmt) avformat_close_input(&fmt);
  g_decode_done = 1;
  mutexLock(&g_mtx);
  condvarWakeAll(&g_cond);
  mutexUnlock(&g_mtx);
  return NULL;
}

// build a plain path to a movie: at the game folder root, else in res/raw (the
// apk layout). ffmpeg treats a leading "sdmc:" as a protocol, so it is stripped.
static int resolve_path(char *out, size_t n, int index) {
  const char *dir = game_dir();
  const char *colon = strchr(dir, ':');
  if (colon) dir = colon + 1;
  const char *file = index != 0 ? "movie_00e.mp4" : "movie_00j.mp4";

  const char *fmts[] = { "%s/%s", "%s/res/raw/%s" };
  for (unsigned i = 0; i < sizeof(fmts) / sizeof(*fmts); i++) {
    snprintf(out, n, fmts[i], dir, file);
    FILE *f = fopen(out, "rb");
    if (f) { fclose(f); return 1; }
  }
  return 0; // decode_thread will fail to open and the movie is skipped
}

int movie_play(int index, int progress) {
  (void)progress;
  if (g_active)
    return 0;

  static int inited;
  if (!inited) { mutexInit(&g_mtx); condvarInit(&g_cond); inited = 1; }

  resolve_path(g_path, sizeof(g_path), index);

  g_stop = 0;
  g_decode_done = 0;
  g_finished = 0;
  g_head = g_tail = g_count = 0;
  g_have_audio = 0;
  g_have_frame = 0;
  g_last_pts = -1.0;
  g_last_enqueued_pts = 0.0;
  g_start_tick = armTicksToNs(armGetSystemTick());
  g_active = 1;

  g_thread_ok = (pthread_create(&g_thread, NULL, decode_thread, NULL) == 0);
  if (!g_thread_ok)
    g_active = 0;
  return 0;
}

// only ever called on the engine thread (movie_draw / is_playing / stop)
static void finish(void) {
  if (g_finished)
    return;
  g_finished = 1;
  g_stop = 1;
  opensles_movie_end();
  mutexLock(&g_mtx);
  condvarWakeAll(&g_cond);
  mutexUnlock(&g_mtx);
  if (g_thread_ok) {
    pthread_join(g_thread, NULL);
    g_thread_ok = 0;
  }
  for (int i = 0; i < VQ_CAP; i++) {
    free(g_slots[i].rgba);
    g_slots[i].rgba = NULL;
    g_slots[i].cap = 0;
  }
  g_head = g_tail = g_count = 0;
  g_active = 0;
}

// the drawer keeps the last frame on screen, so completion is driven by the
// audio drain (or, with no audio, the wall clock passing the final frame)
static int complete(void) {
  if (g_stop)
    return 1;
  if (!g_decode_done)
    return 0;
  if (g_have_audio)
    return opensles_movie_samples_played() >= opensles_movie_samples_queued();
  return now_s() >= g_last_enqueued_pts;
}

int movie_is_playing(void) {
  if (g_active && complete())
    finish();
  return g_active;
}

void movie_stop(void) {
  finish();
}

void movie_request_skip(void) {
  if (!g_active)
    return;
  g_stop = 1;
  opensles_movie_end();
  mutexLock(&g_mtx);
  condvarWakeAll(&g_cond);
  mutexUnlock(&g_mtx);
}

static GLuint compile_shader(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) { glDeleteShader(s); return 0; }
  return s;
}

static void ensure_gl(void) {
  if (g_gl_ready || g_gl_failed)
    return;

  static const char *vs_src =
      "attribute vec2 a_pos;\n"
      "attribute vec2 a_uv;\n"
      "varying vec2 v_uv;\n"
      "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n";
  static const char *fs_src =
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform sampler2D u_tex;\n"
      "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";

  GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
  GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
  if (!vs || !fs) { g_gl_failed = 1; return; }

  g_prog = glCreateProgram();
  glAttachShader(g_prog, vs);
  glAttachShader(g_prog, fs);
  glLinkProgram(g_prog);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
  if (!ok) { g_gl_failed = 1; return; }

  g_a_pos = glGetAttribLocation(g_prog, "a_pos");
  g_a_uv  = glGetAttribLocation(g_prog, "a_uv");
  g_u_tex = glGetUniformLocation(g_prog, "u_tex");

  glGenTextures(1, &g_tex);
  glBindTexture(GL_TEXTURE_2D, g_tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  g_gl_ready = 1;
}

int movie_draw(void) {
  if (!g_active)
    return 0;

  ensure_gl();

  const double at = g_have_audio
      ? (double)opensles_movie_samples_played() / (g_dev_rate > 0 ? g_dev_rate : 44100)
      : now_s();

  // pick the newest frame that is due; the head buffer stays valid until we
  // advance past it, so it is safe to upload after unlocking
  const uint8_t *upload = NULL;
  int uw = 0, uh = 0;
  mutexLock(&g_mtx);
  while (g_count > 1 && g_slots[(g_head + 1) % VQ_CAP].pts <= at) {
    g_head = (g_head + 1) % VQ_CAP;
    g_count--;
  }
  if (g_count > 0 && (g_slots[g_head].pts <= at + 0.10 || !g_have_frame)) {
    Slot *cur = &g_slots[g_head];
    if (cur->pts != g_last_pts) {
      upload = cur->rgba;
      uw = g_vw; uh = g_vh;
      g_last_pts = cur->pts;
    }
  }
  condvarWakeAll(&g_cond);
  mutexUnlock(&g_mtx);

  // save engine GL state (texture work is on unit 0)
  GLint prev_prog = 0, prev_ab = 0, prev_active = 0, prev_tex0 = 0, prev_vp[4] = { 0 };
  glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
  glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_ab);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
  glGetIntegerv(GL_VIEWPORT, prev_vp);
  GLboolean pd = glIsEnabled(GL_DEPTH_TEST), pb = glIsEnabled(GL_BLEND),
            pc = glIsEnabled(GL_CULL_FACE), ps = glIsEnabled(GL_SCISSOR_TEST);
  GLfloat pcc[4];
  glGetFloatv(GL_COLOR_CLEAR_VALUE, pcc);
  glActiveTexture(GL_TEXTURE0);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex0);

  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glViewport(0, 0, screen_width, screen_height);
  glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND);
  glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  if (g_gl_ready) {
    if (upload) {
      glBindTexture(GL_TEXTURE_2D, g_tex);
      glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
      if (uw != g_tex_w || uh != g_tex_h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, uw, uh, 0, GL_RGBA, GL_UNSIGNED_BYTE, upload);
        g_tex_w = uw; g_tex_h = uh;
      } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, uw, uh, GL_RGBA, GL_UNSIGNED_BYTE, upload);
      }
      g_have_frame = 1;
    }

    if (g_have_frame) {
      // letterbox, preserving aspect
      float va = (float)g_tex_w / (g_tex_h ? g_tex_h : 1);
      float sa = (float)screen_width / (screen_height ? screen_height : 1);
      float xh = 1.0f, yh = 1.0f;
      if (va >= sa) yh = sa / va; else xh = va / sa;
      const float pos[8] = { -xh, -yh,  xh, -yh,  -xh, yh,  xh, yh };
      const float uv[8]  = {  0,   1,    1,   1,    0,   0,   1,  0  }; // V flipped

      glUseProgram(g_prog);
      glBindTexture(GL_TEXTURE_2D, g_tex);
      glUniform1i(g_u_tex, 0);
      glBindBuffer(GL_ARRAY_BUFFER, 0);
      glVertexAttribPointer(g_a_pos, 2, GL_FLOAT, GL_FALSE, 0, pos);
      glEnableVertexAttribArray(g_a_pos);
      glVertexAttribPointer(g_a_uv, 2, GL_FLOAT, GL_FALSE, 0, uv);
      glEnableVertexAttribArray(g_a_uv);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glDisableVertexAttribArray(g_a_pos);
      glDisableVertexAttribArray(g_a_uv);
    }
  }

  glUseProgram((GLuint)prev_prog);
  glBindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_ab);
  glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex0);
  glActiveTexture((GLenum)prev_active);
  glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
  glClearColor(pcc[0], pcc[1], pcc[2], pcc[3]);
  if (pd) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
  if (pb) glEnable(GL_BLEND); else glDisable(GL_BLEND);
  if (pc) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
  if (ps) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);

  if (complete())
    finish();
  return 1;
}
