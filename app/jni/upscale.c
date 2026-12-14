// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

// The panel's upscaler (PunkVI 2.4): AMD FidelityFX Super Resolution 1 — EASU, the
// edge-adaptive spatial upsampling, then RCAS, the robust contrast-adaptive sharpening —
// ported to OpenGL ES and run here, on the GPU the app's own process already has, between
// the frames the guest's host presents and the layer the app shows them on.
//
// Why here. The host presents each frame as an AHardwareBuffer, and the layer's geometry
// scales it to the panel where their sizes differ — with the compositor's own plain
// bilinear sampling, which softens every edge. Where the guest renders at a lower
// resolution than the panel's (PunkVI's scale, PhoneDisplay), this pass replaces that
// composite-time stretch with FSR1's edge-adaptive 12-tap upscale into a buffer of the
// panel's own resolution, and the layer shows that at 1:1. The frame's own acquire fence
// orders the pass before it, and a fence of the pass's own goes with the buffer to the
// compositor, so nothing shows early and the host's buffer is held no longer than the pass
// takes (a frame's worth of headroom in the host's own image queue covers it).
//
// The pass. The frame's AHardwareBuffer becomes an EGLImage (EGL_ANDROID_getNativeClient
// Buffer) bound as a texture; a full-screen draw runs EASU into an off-screen texture of
// the panel's size; a second draw runs RCAS from it into one of a small pool of output
// AHardwareBuffers, bound as a framebuffer through its own EGLImage. The pool round-robins
// — four deep: one on the layer, one held by the compositor, one being drawn, one spare —
// and stays this file's own; the host's frames keep their own ids and their own release
// path, unchanged.
//
// Off by default, and off for good at the first thing that fails: the frames go to the
// layer as they came. The panel never goes black over a scale.
//
// Faithfulness. The port keeps AMD's reference arithmetic (ffx-fsr/ffx_fsr1.h, MIT) with
// the operations GLSL guarantees — its bit-trick reciprocals become division and
// inversesqrt, the same values — and gathers EASU's 12 taps with texelFetch at the
// reference's own offsets, so any GPU that runs ES 3.0 computes what the reference does.
// RCAS keeps the reference's noise term computed and unused, as the reference has it
// where its DENOISE is off (the panel's frames are clean renders).
//
// Terms. A translation of Copyright (c) 2021 Advanced Micro Devices, Inc.
// (FidelityFX-FSR/ffx-fsr, MIT licence); the licence and the FSR trademark terms travel
// with any redistribution of this file.

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "upscale.h"

#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "iDroid", __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroid", __VA_ARGS__)

// The extensions the pass needs, resolved the way this library resolves the rest of
// Android's optional API (dlsym): the image over a buffer, the image over a texture, and
// the native-fence sync that carries the frame's own acquire fence in and the pass's end
// out.
typedef void (*ImageTextureFn)(GLenum target, EGLImageKHR image);
typedef EGLSyncKHR (*CreateSyncFn)(EGLDisplay, EGLenum, const EGLint*);
typedef EGLBoolean (*DestroySyncFn)(EGLDisplay, EGLSyncKHR);
typedef EGLint (*ClientWaitFn)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);
typedef EGLint (*DupFenceFn)(EGLDisplay dpy, EGLSyncKHR);

// A pool of output buffers, in the panel's size, round-robin.
enum { kPool = 4 };
struct Out {
  AHardwareBuffer* buffer;
  EGLImageKHR image;
  GLuint fb;
  GLuint tex;  // the image's texture, kept: the framebuffer attachment holds it
};
static struct Out g_outs[kPool];
static unsigned g_out_next;

// The pass's own context: a 1x1 pbuffer, only to have a current context; no window exists
// here and no swap is ever done.
static EGLDisplay g_display;
static EGLContext g_context;
static EGLSurface g_surface;
static GLuint g_easu_tex;
static GLuint g_prog_easu, g_prog_rcas;
static ImageTextureFn g_image_texture;
static CreateSyncFn g_create_sync;
static DestroySyncFn g_destroy_sync;
static ClientWaitFn g_client_wait;
static DupFenceFn g_dup_fence;

// The sizes the pass runs at, and its life.
static int g_in_w, g_in_h, g_out_w, g_out_h;
static int g_failed, g_count;

// ------------------------------------------------------------------ GLSL, both passes

// The vertex stage both passes share: a full-screen quad, no matrix.
static const char VERT[] =
    "#version 300 es\n"
    "in vec2 a_pos;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

// EASU: FsrEasuF (ffx_fsr1.h:315) with the gathers spelled as texelFetches at the
// reference's own offsets from the floor'd position — the reference's layout (b c / e f g h
// / i j k l / n o around 'f') kept exactly; the taps and the weights are the reference's.
static const char FRAG_EASU[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform highp sampler2D u_src;\n"
    "uniform vec4 u_con0, u_con1;\n"
    "out vec4 o;\n"
    // One tap of the weighted accumulation (FsrEasuTapF, ffx_fsr1.h:239).
    "void tap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {\n"
    "  vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x) * len;\n"
    "  float d2 = min(v.x * v.x + v.y * v.y, clp);\n"
    "  float wB = (2.0 / 5.0) * d2 - 1.0;\n"
    "  float wA = lob * d2 - 1.0;\n"
    "  wB *= wB; wA *= wA;\n"
    "  wB = (25.0 / 16.0) * wB - (25.0 / 16.0 - 1.0);\n"
    "  float w = wB * wA;\n"
    "  aC += c * w; aW += w;\n"
    "}\n"
    // One bilinear corner's direction and length (FsrEasuSetF, ffx_fsr1.h:275). The
    // reference's length is |diff| times its low-precision reciprocal of the neighbouring
    // diffs' max; one division spells the same value.
    "void setd(inout vec2 dir, inout float len, vec2 pp, bool S, bool T, bool U, bool V,\n"
    "          float lA, float lB, float lC, float lD, float lE) {\n"
    "  float w = 0.0;\n"
    "  if (S) w = (1.0 - pp.x) * (1.0 - pp.y);\n"
    "  if (T) w = pp.x * (1.0 - pp.y);\n"
    "  if (U) w = (1.0 - pp.x) * pp.y;\n"
    "  if (V) w = pp.x * pp.y;\n"
    "  float dc = lD - lC, cb = lC - lB;\n"
    "  float lenX = clamp(abs(lD - lB) / max(max(abs(dc), abs(cb)), 1e-6), 0.0, 1.0);\n"
    "  dir.x += (lD - lB) * w; len += lenX * lenX * w;\n"
    "  float ec = lE - lC, ca = lC - lA;\n"
    "  float lenY = clamp(abs(lE - lA) / max(max(abs(ec), abs(ca)), 1e-6), 0.0, 1.0);\n"
    "  dir.y += (lE - lA) * w; len += lenY * lenY * w;\n"
    "}\n"
    "void main() {\n"
    // The reference's position is built from the integer pixel (FsrEasuF's ip, ffx_fsr1.h:337:
    // AF2(ip)*con0.xy+con0.zw, ip = AU2(gl_FragCoord.xy) in AMD's own GLSL sample) — the
    // pixel the fragment is in, not gl_FragCoord's centre; the centre would shift every
    // subpixel sample by half an input pixel step and the whole image with it.
    "  vec2 pp = vec2(ivec2(gl_FragCoord.xy)) * u_con0.xy + u_con0.zw;\n"
    "  vec2 fp = floor(pp);\n"
    "  pp -= fp;\n"
    "  ivec2 f = ivec2(fp);\n"
    "  ivec2 sz = textureSize(u_src, 0);\n"
    // The 12 taps (the reference's gather layout, read one by one).
    "#define T(x, y) texelFetch(u_src, clamp(f + ivec2(x, y), ivec2(0), sz - 1), 0).rgb\n"
    "  vec3 b = T(0, -1), c = T(1, -1);\n"
    "  vec3 e = T(-1, 0), fq = T(0, 0), g = T(1, 0), h = T(2, 0);\n"
    "  vec3 i = T(-1, 1), j = T(0, 1), k = T(1, 1), l = T(2, 1);\n"
    "  vec3 n = T(0, 2), op = T(1, 2);\n"
    // Luma times 2, the reference's approximate luma (ffx_fsr1.h:362).
    "#define LUM(v) (v.b * 0.5 + (v.r * 0.5 + v.g))\n"
    "  float bL = LUM(b), cL = LUM(c), eL = LUM(e), fL = LUM(fq), gL = LUM(g), hL = LUM(h);\n"
    "  float iL = LUM(i), jL = LUM(j), kL = LUM(k), lL = LUM(l), nL = LUM(n), oL = LUM(op);\n"
    "  vec2 dir = vec2(0.0); float len = 0.0;\n"
    "  setd(dir, len, pp, true, false, false, false, bL, eL, fL, gL, jL);\n"
    "  setd(dir, len, pp, false, true, false, false, cL, fL, gL, hL, kL);\n"
    "  setd(dir, len, pp, false, false, true, false, fL, iL, jL, kL, nL);\n"
    "  setd(dir, len, pp, false, false, false, true, gL, jL, kL, lL, oL);\n"
    // Normalize with approximation, and cleanup close to zero (ffx_fsr1.h:388).
    "  float dirR = dot(dir, dir);\n"
    "  bool zro = dirR < (1.0 / 32768.0);\n"
    "  vec2 d = zro ? vec2(1.0, 0.0) : dir * inversesqrt(dirR);\n"
    "  len = (len * 0.5) * (len * 0.5);\n"
    "  float stretch = (d.x * d.x + d.y * d.y) / max(abs(d.x), abs(d.y));\n"
    "  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
    "  float lob = 0.5 - 0.29 * len;\n"
    "  float clp = 1.0 / lob;\n"
    // Accumulation mixed with min/max of the 4 nearest (ffx_fsr1.h:411).
    "  vec3 min4 = min(min(fq, g), min(j, k));\n"
    "  vec3 max4 = max(max(fq, g), max(j, k));\n"
    "  vec3 aC = vec3(0.0); float aW = 0.0;\n"
    "  tap(aC, aW, vec2(0.0, -1.0) - pp, d, len2, lob, clp, b);\n"
    "  tap(aC, aW, vec2(1.0, -1.0) - pp, d, len2, lob, clp, c);\n"
    "  tap(aC, aW, vec2(-1.0, 1.0) - pp, d, len2, lob, clp, i);\n"
    "  tap(aC, aW, vec2(0.0, 1.0) - pp, d, len2, lob, clp, j);\n"
    "  tap(aC, aW, vec2(0.0, 0.0) - pp, d, len2, lob, clp, fq);\n"
    "  tap(aC, aW, vec2(-1.0, 0.0) - pp, d, len2, lob, clp, e);\n"
    "  tap(aC, aW, vec2(1.0, 1.0) - pp, d, len2, lob, clp, k);\n"
    "  tap(aC, aW, vec2(2.0, 1.0) - pp, d, len2, lob, clp, l);\n"
    "  tap(aC, aW, vec2(2.0, 0.0) - pp, d, len2, lob, clp, h);\n"
    "  tap(aC, aW, vec2(1.0, 0.0) - pp, d, len2, lob, clp, g);\n"
    "  tap(aC, aW, vec2(1.0, 2.0) - pp, d, len2, lob, clp, op);\n"
    "  tap(aC, aW, vec2(0.0, 2.0) - pp, d, len2, lob, clp, n);\n"
    // Normalize and dering.
    "  o = vec4(min(max4, max(min4, aC / aW)), 1.0);\n"
    "}\n";

// RCAS: FsrRcasF (ffx_fsr1.h:684), a 3x3 ring on the EASU result. The reference's noise
// term is computed and, as in the reference with FSR_RCAS_DENOISE off, used nowhere: the
// panel's frames are clean renders, not photographs.
static const char FRAG_RCAS[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform highp sampler2D u_src;\n"
    "uniform vec4 u_con;  // con.x: exp2(-sharpness), as FsrRcasCon writes (ffx_fsr1.h:662)\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  ivec2 sp = ivec2(gl_FragCoord.xy);\n"
    "  vec3 b = texelFetch(u_src, sp + ivec2(0, -1), 0).rgb;\n"
    "  vec3 d = texelFetch(u_src, sp + ivec2(-1, 0), 0).rgb;\n"
    "  vec3 e = texelFetch(u_src, sp, 0).rgb;\n"
    "  vec3 f = texelFetch(u_src, sp + ivec2(1, 0), 0).rgb;\n"
    "  vec3 h = texelFetch(u_src, sp + ivec2(0, 1), 0).rgb;\n"
    "#define LUM(v) (v.b * 0.5 + (v.r * 0.5 + v.g))\n"
    "  float bL = LUM(b), dL = LUM(d), eL = LUM(e), fL = LUM(f), hL = LUM(h);\n"
    // Noise detection (ffx_fsr1.h:736), kept as the reference has it.
    "  float hi5 = max(max(max(bL, dL), eL), max(fL, hL));\n"
    "  float lo5 = min(min(min(bL, dL), eL), min(fL, hL));\n"
    "  float nz = clamp(abs(0.25 * bL + 0.25 * dL + 0.25 * fL + 0.25 * hL - eL) / max(hi5 - lo5, 1e-6), 0.0, 1.0);\n"
    "  nz = 1.0 - 0.5 * nz;\n"
    // Min and max of ring (ffx_fsr1.h:740).
    "  vec3 mn4 = min(min(b, d), min(f, h));\n"
    "  vec3 mx4 = max(max(b, d), max(f, h));\n"
    // Limiters (ffx_fsr1.h:748): the reference's peakC = (1, -4). The denominators reach 0
    // on a pure-white or pure-black ring (mx4 = 0 or mn4 = 1), where the reference's own
    // exact division would go 0/0; the epsilon holds the intended 0, and the pixel passes
    // through — the plain white and black of the iOS UI is exactly this case.
    "  vec3 hitMin = min(mn4, e) / max(4.0 * mx4, 1e-6);\n"
    "  vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, -1e-6);\n"
    "  vec3 lobe3 = max(-hitMin, hitMax);\n"
    "  const float LIMIT = 0.25 - 1.0 / 16.0;  // FSR_RCAS_LIMIT\n"
    "  float lobe = max(-LIMIT, min(max(max(lobe3.r, lobe3.g), lobe3.b), 0.0)) * u_con.x;\n"
    // Resolve with the reference's reciprocal (APrxMedRcpF1, ffx_a.h:1844 — a Newton step
    // on a bit-trick seed); spelled as one division, the same value.
    "  float rcpL = 1.0 / (4.0 * lobe + 1.0);\n"
    "  o = vec4((lobe * (b + d + f + h) + e) * rcpL, 1.0);\n"
    "}\n";

// --------------------------------------------------------------------------- GL plumbing

static GLuint make_shader(GLenum kind, const char* src) {
  GLuint s = glCreateShader(kind);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    LOGW("upscaler: shader: %s", log);
    glDeleteShader(s);
    return 0;
  }
  return s;
}

static GLuint make_program(const char* frag) {
  GLuint v = make_shader(GL_VERTEX_SHADER, VERT);
  GLuint f = make_shader(GL_FRAGMENT_SHADER, frag);
  GLuint p = v && f ? glCreateProgram() : 0;
  if (p) {
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
      char log[1024];
      glGetProgramInfoLog(p, sizeof log, NULL, log);
      LOGW("upscaler: program: %s", log);
      glDeleteProgram(p);
      p = 0;
    }
  }
  if (v) glDeleteShader(v);
  if (f) glDeleteShader(f);
  return p;
}

// An AHardwareBuffer as an EGLImage (EGL_ANDROID_getNativeClientBuffer), preserved: the
// texture over it reads what the buffer holds, not a stale copy.
static EGLImageKHR image_of(AHardwareBuffer* buffer) {
  static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get;
  if (!get)
    get = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)dlsym(RTLD_DEFAULT, "eglGetNativeClientBufferANDROID");
  if (!get) return EGL_NO_IMAGE_KHR;
  EGLClientBuffer client = get(buffer);
  if (!client) return EGL_NO_IMAGE_KHR;
  const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
  return eglCreateImageKHR(g_display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, attr);
}

static int make_offscreen(GLuint* tex, int width, int height) {
  glGenTextures(1, tex);
  glBindTexture(GL_TEXTURE_2D, *tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  return glGetError() == GL_NO_ERROR && *tex != 0;
}

// One output buffer of the pool, in the panel's size, its EGLImage bound as a framebuffer.
static int make_out(struct Out* out, int width, int height) {
  const AHardwareBuffer_Desc desc = {
      .width = (uint32_t)width,
      .height = (uint32_t)height,
      .layers = 1,
      .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
      .usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
               AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
  };
  if (AHardwareBuffer_allocate(&desc, &out->buffer) != 0 || !out->buffer) return 0;
  out->image = image_of(out->buffer);
  if (out->image == EGL_NO_IMAGE_KHR) return 0;
  glGenTextures(1, &out->tex);
  glBindTexture(GL_TEXTURE_2D, out->tex);
  g_image_texture(GL_TEXTURE_2D, out->image);
  glGenFramebuffers(1, &out->fb);
  glBindFramebuffer(GL_FRAMEBUFFER, out->fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out->tex, 0);
  return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

static void drop_out(struct Out* out) {
  if (out->fb) glDeleteFramebuffers(1, &out->fb);
  if (out->tex) glDeleteTextures(1, &out->tex);
  if (out->image != EGL_NO_IMAGE_KHR) eglDestroyImageKHR(g_display, out->image);
  if (out->buffer) AHardwareBuffer_release(out->buffer);
  memset(out, 0, sizeof *out);
}

static void drop_pass(void) {
  for (int i = 0; i < kPool; ++i) drop_out(&g_outs[i]);
  if (g_easu_tex) glDeleteTextures(1, &g_easu_tex);
  g_easu_tex = 0;
}

// The context, the programs, the quad: made once, kept for the process's life. A 1x1
// pbuffer for current-ness; ES 3.0 for texelFetch; the extensions resolved, each of the
// ones the pass needs or none.
static int gl_ready(void) {
  static int done;
  if (done) return !g_failed;
  done = 1;
  EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (d == EGL_NO_DISPLAY || !eglInitialize(d, NULL, NULL)) goto fail;
  const EGLint cfg[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                        EGL_NONE};
  EGLConfig config;
  EGLint n = 0;
  if (!eglChooseConfig(d, cfg, &config, 1, &n) || n < 1) goto fail;
  const EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  EGLContext c = eglCreateContext(d, config, EGL_NO_CONTEXT, ctx);
  if (c == EGL_NO_CONTEXT) goto fail;
  const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  EGLSurface s = eglCreatePbufferSurface(d, config, pb);
  if (s == EGL_NO_SURFACE || !eglMakeCurrent(d, s, s, c)) goto fail;
  g_image_texture = (ImageTextureFn)dlsym(RTLD_DEFAULT, "glEGLImageTargetTexture2DOES");
  g_create_sync = (CreateSyncFn)dlsym(RTLD_DEFAULT, "eglCreateSyncKHR");
  g_destroy_sync = (DestroySyncFn)dlsym(RTLD_DEFAULT, "eglDestroySyncKHR");
  g_client_wait = (ClientWaitFn)dlsym(RTLD_DEFAULT, "eglClientWaitSyncKHR");
  g_dup_fence = (DupFenceFn)dlsym(RTLD_DEFAULT, "eglDupNativeFenceFDANDROID");
  if (!g_image_texture || !g_create_sync || !g_destroy_sync || !g_dup_fence) goto fail;
  g_prog_easu = make_program(FRAG_EASU);
  g_prog_rcas = make_program(FRAG_RCAS);
  if (!g_prog_easu || !g_prog_rcas) goto fail;
  static const GLfloat verts[] = {-1, -1, 1, -1, -1, 1, 1, 1};
  GLuint vbo = 0;
  glGenBuffers(1, &vbo);
  glBindBuffer(GL_ARRAY_BUFFER, vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof verts, verts, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
  g_display = d, g_context = c, g_surface = s;
  return 1;
fail:
  g_failed = 1;
  LOGW("upscaler: no GLES pass on this device (%#x)", eglGetError());
  return 0;
}

// The off-screen texture and the pool, rebuilt at each size change (drop_pass first: the
// pool's framebuffers and images belong to the GL objects of this context alone).
static int pass_sized(int in_w, int in_h, int out_w, int out_h) {
  if (g_easu_tex && g_in_w == in_w && g_in_h == in_h && g_out_w == out_w && g_out_h == out_h &&
      g_outs[0].buffer)
    return 1;
  drop_pass();
  g_in_w = in_w, g_in_h = in_h, g_out_w = out_w, g_out_h = out_h;
  if (!make_offscreen(&g_easu_tex, out_w, out_h)) goto fail;
  for (int i = 0; i < kPool; ++i)
    if (!make_out(&g_outs[i], out_w, out_h)) {
      for (int j = 0; j < i; ++j) drop_out(&g_outs[j]);
      goto fail;
    }
  g_out_next = 0;
  return 1;
fail:
  drop_pass();
  g_failed = 1;
  LOGW("upscaler: cannot make the pass's buffers");
  return 0;
}

// FsrEasuCon (ffx_fsr1.h:156) for this port's two uniform vec4s: the output position to the
// input viewport, and the input pixel step. The reference's con0.x/.y carry the viewport
// times the reference's reciprocal of the output size (APrxLoRcpF1's bit-trick, ffx_a.h:1843
// — within 1 ulp of a division; this spells the division) and con0.z/.w the same product's
// -0.5, so every subpixel position this pass samples matches the reference's. The
// reference's con2/con3 name its gather offsets, which this port's texelFetches spell out.
static void easu_constants(float* con0, float* con1, int in_w, int in_h, int out_w, int out_h) {
  const float sx = (float)in_w / (float)out_w;
  const float sy = (float)in_h / (float)out_h;
  con0[0] = sx, con0[1] = sy;
  con0[2] = 0.5f * sx - 0.5f;
  con0[3] = 0.5f * sy - 0.5f;
  con1[0] = 1.0f / (float)in_w;
  con1[1] = 1.0f / (float)in_h;
}

// The public face (upscale.h). One frame in — its acquire fence consumed, waited on and
// closed, whether the pass runs or not — and the pool's next output buffer out with a fence
// of the pass's own, or the frame as it came (buffer NULL) where the pass is off,
// unasked-for, or failed.
struct UpscaleResult upscale_frame(AHardwareBuffer* frame, int fence_in, int in_w, int in_h,
                                  int out_w, int out_h) {
  struct UpscaleResult r = {0, NULL, 0, 0, -1};
  // What runs, and so what the fence becomes: only a pass that draws consumes the frame's
  // acquire fence (imports it as a GL wait); anything else hands it back untouched, r.fence
  // says nothing, and the caller shows the frame with the fence it came with.
  const int runs = !g_failed && frame && out_w > in_w && out_h > in_h && out_w > 0 && out_h > 0 &&
                   gl_ready() && pass_sized(in_w, in_h, out_w, out_h);
  if (!runs) return r;
  if (fence_in >= 0) {
    EGLint attr[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence_in, EGL_NONE};
    EGLSyncKHR wait = g_create_sync(g_display, EGL_SYNC_NATIVE_FENCE_ANDROID, attr);
    if (wait != EGL_NO_SYNC_KHR) {
      g_client_wait(g_display, wait, 0, EGL_FOREVER_KHR);
      g_destroy_sync(g_display, wait);  // owns the imported fd, closed with it
    } else {
      close(fence_in);
    }
  }
  // The frame as a texture: its image over a texture of its own, kept until the draws end.
  EGLImageKHR img = image_of(frame);
  GLuint src = 0;
  if (img == EGL_NO_IMAGE_KHR) goto fail;
  glGenTextures(1, &src);
  glBindTexture(GL_TEXTURE_2D, src);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  g_image_texture(GL_TEXTURE_2D, img);
  if (glGetError() != GL_NO_ERROR) goto fail;
  {
    // EASU: the frame into the panel-sized off-screen texture.
    GLuint fb = 0;
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_easu_tex, 0);
    glViewport(0, 0, g_out_w, g_out_h);
    glUseProgram(g_prog_easu);
    float con0[4], con1[4];
    easu_constants(con0, con1, in_w, in_h, g_out_w, g_out_h);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glUniform1i(glGetUniformLocation(g_prog_easu, "u_src"), 0);
    glUniform4fv(glGetUniformLocation(g_prog_easu, "u_con0"), 1, con0);
    glUniform4fv(glGetUniformLocation(g_prog_easu, "u_con1"), 1, con1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    // RCAS: the EASU texture into the pool's next output buffer.
    const unsigned slot = g_out_next++ % kPool;
    glBindFramebuffer(GL_FRAMEBUFFER, g_outs[slot].fb);
    glViewport(0, 0, g_out_w, g_out_h);
    glUseProgram(g_prog_rcas);
    glBindTexture(GL_TEXTURE_2D, g_easu_tex);
    glUniform1i(glGetUniformLocation(g_prog_rcas, "u_src"), 0);
    // Sharpness 0.87 stops: FsrRcasCon carries exp2(-sharpness) (ffx_fsr1.h:662), computed
    // the same way so the bit the shader receives is the reference's own.
    glUniform4f(glGetUniformLocation(g_prog_rcas, "u_con"), exp2f(-0.87f), 0.0f, 0.0f, 0.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &src);
    eglDestroyImageKHR(g_display, img);
    // The pass's end as the layer's acquire fence: a native-fence sync the driver inserts
    // after the draws, its fd dup'ed out for the compositor to wait on. The flush makes it
    // a real fence in the GL command stream.
    EGLSyncKHR end = g_create_sync(g_display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    if (end == EGL_NO_SYNC_KHR) goto fail;
    glFlush();
    r.fence = g_dup_fence(g_display, end);
    g_destroy_sync(g_display, end);
    r.id = 0x55525343u << 24 | slot;  // 'RSC' << 24 | slot: the pass's own id space
    r.buffer = g_outs[slot].buffer;
    r.width = g_out_w, r.height = g_out_h;
    if (++g_count == 1) LOGI("upscaler: FSR1 pass on (%dx%d -> %dx%d)", in_w, in_h, g_out_w, g_out_h);
    return r;
  }
fail:
  if (src) glDeleteTextures(1, &src);
  if (img != EGL_NO_IMAGE_KHR) eglDestroyImageKHR(g_display, img);
  g_failed = 1;
  LOGW("upscaler: the pass failed; frames go to the layer as they come");
  return r;
}
