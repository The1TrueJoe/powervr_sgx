/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 */

/*
 * glcube: Khronos vkcube's scene in OpenGL ES 3.0, to compare the GL driver with the Vulkan one
 * frame for frame. The same mesh and texture coordinates (taken from vkcube's cube.c when built,
 * glcube_mesh.h), the same lunarg texture as R8G8B8A8 sRGB (GL_SRGB8_ALPHA8), the same matrices
 * (linmath.h: 45 degree perspective at aspect 1, the eye at (0, 3, 5), the model turned about Y by
 * VKCUBE_SPIN degrees a frame, 4 by default, and orthonormalized) on vkcube's square viewport of
 * the shorter side, centered, the same clear color, a 16-bit
 * depth cleared each frame and never kept (glInvalidateFramebuffer), back faces culled, and the
 * same fragment shader as vkcube's, line for line in GLSL ES 3.00 (its own linearToSrgb). The
 * vertex stage takes the positions and coordinates as attributes, where vkcube's reads them from
 * its uniform buffer by gl_VertexIndex: the same outputs. Not flipped in Y: vkcube's projection
 * flip and Vulkan's downward Y cancel, so the pixels covered are the same.
 *
 *   glcube [--c FRAMES]
 *
 * On the display device's KMS node (GLCUBE_CARD, /dev/dri/card1 by default) fullscreen on the
 * connector GLCUBE_CONNECTOR (eDP-1) at its preferred mode, through GBM and EGL, a page flip a
 * frame (FIFO: the next frame's flip is queued once the last one is on screen, as a two-image
 * swapchain's). GLCUBE_OFFSCREEN=WxH renders into a framebuffer object of that size on EGL's
 * surfaceless platform instead (a PC check). GLCUBE_NODRAW=1 clears and stores only.
 * A line a frame in the Vulkan driver's SGXV_DEBUG=frametime form:
 * "acquire" is the wait for the previous flip, "submits" the GL calls and eglSwapBuffers,
 * "present" locking the front buffer and queueing its flip. Of "submits", "CPU waits" is the time the
 * thread did not run (blocked: a throttle or a buffer wait) and "replay" the CPU time it ran.
 */

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "linmath.h"

#include "glcube_mesh.h" /* g_vertex_buffer_data, g_uv_buffer_data: vkcube's, cube.c */
#include "lunarg.ppm.h"  /* lunarg_ppm, lunarg_ppm_len: vkcube's texture */

#define DEFAULT_CARD        "/dev/dri/card1"
#define DEFAULT_CONNECTOR   "eDP-1"
#define DEFAULT_FRAMES      300u
#define DEFAULT_SPIN_DEG    4.0f
#define FOV_DEG             45.0f
#define ASPECT              1.0f
#define VIEWPORT_CENTER_DIV 2 /* the square viewport's margin split evenly between the two sides */
#define Z_NEAR              0.1f
#define Z_FAR               100.0f
#define CLEAR_GRAY          0.2f
#define DEPTH_BITS          16
#define COLOR_BITS         8
#define POS_COMPS           3
#define UV_COMPS            2
#define ATTR_POS            0u
#define ATTR_UV             1u
#define MS_PER_S            1000.0
#define NS_PER_MS           1000000.0
#define FLIP_TIMEOUT_MS     2000
#define PPM_MAXVAL          255
#define TEXEL_BYTES         4u
#define ALPHA_OPAQUE        0xffu
#define LOG_SIZE            4096
#define CONNECTOR_NAME_MAX  32
#define DEG_PER_HALF_TURN   180.0f

static const char *const vs_src =
   "#version 300 es\n"
   "layout (location = 0) in vec4 pos;\n"
   "layout (location = 1) in vec4 attr;\n"
   "uniform mat4 MVP;\n"
   "out vec4 texcoord;\n"
   "out vec3 frag_pos;\n"
   "void main() {\n"
   "   texcoord = attr;\n"
   "   gl_Position = MVP * pos;\n"
   "   frag_pos = gl_Position.xyz;\n"
   "}\n";

/* vkcube's cube.frag, line for line (GLSL ES: precision, and the output declared) */
static const char *const fs_src =
   "#version 300 es\n"
   "precision highp float;\n"
   "uniform sampler2D tex;\n"
   "in vec4 texcoord;\n"
   "in vec3 frag_pos;\n"
   "layout (location = 0) out vec4 uFragColor;\n"
   "const vec3 lightDir= vec3(0.424, 0.566, 0.707);\n"
   "float linearToSrgb(float linear) {\n"
   "   if (linear <= 0.0031308) {\n"
   "      return linear * 12.92;\n"
   "   } else {\n"
   "      return (1.055 * pow(linear, 1.0/2.4)) - 0.055;\n"
   "   }\n"
   "}\n"
   "vec3 linearToSrgb(vec3 linear) {\n"
   "   return vec3(linearToSrgb(linear.r), linearToSrgb(linear.g), linearToSrgb(linear.b));\n"
   "}\n"
   "vec4 linearToSrgb(vec4 linear) {\n"
   "   return vec4(linearToSrgb(linear.rgb), linear.a);\n"
   "}\n"
   "void main() {\n"
   "   vec3 dX = dFdx(frag_pos);\n"
   "   vec3 dY = dFdy(frag_pos);\n"
   "   vec3 normal = normalize(cross(dX,dY));\n"
   "   float light = max(0.0, dot(lightDir, normal));\n"
   "   uFragColor = linearToSrgb(light * texture(tex, texcoord.xy));\n"
   "}\n";

/* GLCUBE_FRAG=const, tex, light, litex or texenc: the pixel program cut down as tools/vkcube-frag/NAME.frag
 * are for vkcube (VKCUBE_FRAG), line for line, to compare the two drivers part by part */
#define FS_HEAD \
   "#version 300 es\n" \
   "precision highp float;\n" \
   "uniform sampler2D tex;\n" \
   "in vec4 texcoord;\n" \
   "in vec3 frag_pos;\n" \
   "layout (location = 0) out vec4 uFragColor;\n"
#define FS_FUNCS \
   "const vec3 lightDir = vec3(0.424, 0.566, 0.707);\n" \
   "const vec4 GRAY = vec4(0.8, 0.8, 0.8, 1.0);\n" \
   "const float SRGB_KNEE = 0.0031308, SRGB_SLOPE = 12.92, SRGB_SCALE = 1.055, SRGB_OFFSET = 0.055, " \
   "SRGB_GAMMA = 2.4;\n" \
   "float enc(float l) { return l <= SRGB_KNEE ? l * SRGB_SLOPE : SRGB_SCALE * pow(l, 1.0 / SRGB_GAMMA) - " \
   "SRGB_OFFSET; }\n" \
   "vec4 enc(vec4 l) { return vec4(enc(l.r), enc(l.g), enc(l.b), l.a); }\n" \
   "float lit() { vec3 n = normalize(cross(dFdx(frag_pos), dFdy(frag_pos))); " \
   "return max(0.0, dot(lightDir, n)); }\n"
static const char *const fs_const_src = FS_HEAD "void main() { uFragColor = vec4(0.8, 0.8, 0.8, 1.0); }\n";
static const char *const fs_tex_src = FS_HEAD "void main() { uFragColor = texture(tex, texcoord.xy); }\n";
static const char *const fs_light_src = FS_HEAD FS_FUNCS "void main() { uFragColor = enc(lit() * GRAY); }\n";
static const char *const fs_litex_src =
   FS_HEAD FS_FUNCS "void main() { uFragColor = lit() * texture(tex, texcoord.xy); }\n";
static const char *const fs_texenc_src =
   FS_HEAD FS_FUNCS "void main() { uFragColor = enc(texture(tex, texcoord.xy)); }\n";

static const char *
fs_pick(void)
{
   const char *e = getenv("GLCUBE_FRAG");

   if (e && !strcmp(e, "const"))
      return fs_const_src;
   if (e && !strcmp(e, "tex"))
      return fs_tex_src;
   if (e && !strcmp(e, "light"))
      return fs_light_src;
   if (e && !strcmp(e, "litex"))
      return fs_litex_src;
   if (e && !strcmp(e, "texenc"))
      return fs_texenc_src;
   return fs_src;
}

#define VERTICES (sizeof(g_vertex_buffer_data) / sizeof(g_vertex_buffer_data[0]) / POS_COMPS)

struct kms {
   int fd;
   uint32_t conn, crtc;
   drmModeModeInfo mode;
   struct gbm_device *gbm;
   struct gbm_surface *surf;
   struct gbm_bo *shown, *pending;
   bool flip_pending, crtc_set;
};

static double
clock_ms(clockid_t clock)
{
   struct timespec t;

   clock_gettime(clock, &t);
   return t.tv_sec * MS_PER_S + t.tv_nsec / NS_PER_MS;
}

static double
now_ms(void)
{
   return clock_ms(CLOCK_MONOTONIC);
}

/* the CPU time this thread has run (a submit's wall time less this is its waiting) */
static double
cpu_ms(void)
{
   return clock_ms(CLOCK_THREAD_CPUTIME_ID);
}

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;
   char log[LOG_SIZE];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "glcube: %s shader: %s\n", kind == GL_VERTEX_SHADER ? "vertex" : "fragment",
              log);
      return 0;
   }
   return s;
}

/* the PPM's pixels as RGBA, alpha opaque (vkcube's loadTexture) */
static uint8_t *
texture_rgba(int *w, int *h)
{
   const char *p = (const char *)lunarg_ppm;
   int maxval = 0, n = 0;

   if (sscanf(p, "P6 %d %d %d%n", w, h, &maxval, &n) != 3 || maxval != PPM_MAXVAL)
      return NULL;
   const uint8_t *src = lunarg_ppm + n + 1; /* (one white space after the header) */
   uint8_t *rgba = malloc((size_t)*w * *h * TEXEL_BYTES);

   if (!rgba)
      return NULL;
   for (int i = 0; i < *w * *h; i++) {
      rgba[TEXEL_BYTES * i + 0] = src[3 * i + 0];
      rgba[TEXEL_BYTES * i + 1] = src[3 * i + 1];
      rgba[TEXEL_BYTES * i + 2] = src[3 * i + 2];
      rgba[TEXEL_BYTES * i + 3] = ALPHA_OPAQUE;
   }
   return rgba;
}

static bool
kms_open(struct kms *k)
{
   const char *card = getenv("GLCUBE_CARD") ? getenv("GLCUBE_CARD") : DEFAULT_CARD;
   const char *want = getenv("GLCUBE_CONNECTOR") ? getenv("GLCUBE_CONNECTOR") : DEFAULT_CONNECTOR;
   drmModeRes *res;

   k->fd = open(card, O_RDWR | O_CLOEXEC);
   if (k->fd < 0 || !(res = drmModeGetResources(k->fd))) {
      fprintf(stderr, "glcube: %s: %s\n", card, strerror(errno));
      return false;
   }
   for (int i = 0; i < res->count_connectors && !k->conn; i++) {
      drmModeConnector *c = drmModeGetConnector(k->fd, res->connectors[i]);
      char name[CONNECTOR_NAME_MAX];

      if (!c)
         continue;
      snprintf(name, sizeof(name), "%s-%u", drmModeGetConnectorTypeName(c->connector_type),
               c->connector_type_id);
      if (!strcmp(name, want) && c->connection == DRM_MODE_CONNECTED && c->count_modes) {
         int m = 0;

         for (int j = 0; j < c->count_modes; j++)
            if (c->modes[j].type & DRM_MODE_TYPE_PREFERRED)
               m = j;
         k->mode = c->modes[m];
         k->conn = c->connector_id;
         /* a CRTC its encoders may use */
         for (int e = 0; e < c->count_encoders && !k->crtc; e++) {
            drmModeEncoder *enc = drmModeGetEncoder(k->fd, c->encoders[e]);

            for (int r = 0; enc && r < res->count_crtcs && !k->crtc; r++)
               if (enc->possible_crtcs & (1u << r))
                  k->crtc = res->crtcs[r];
            drmModeFreeEncoder(enc);
         }
      }
      drmModeFreeConnector(c);
   }
   drmModeFreeResources(res);
   if (!k->conn || !k->crtc) {
      fprintf(stderr, "glcube: %s is not connected, or has no CRTC\n", want);
      return false;
   }
   k->gbm = gbm_create_device(k->fd);
   k->surf = k->gbm ? gbm_surface_create(k->gbm, k->mode.hdisplay, k->mode.vdisplay,
                                         GBM_FORMAT_XRGB8888,
                                         GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING)
                    : NULL;
   if (!k->surf) {
      fprintf(stderr, "glcube: no GBM surface\n");
      return false;
   }
   printf("glcube: %s %ux%u@%u on CRTC %u\n", want, k->mode.hdisplay, k->mode.vdisplay,
          k->mode.vrefresh, k->crtc);
   return true;
}

static void
flip_done(int fd, unsigned seq, unsigned sec, unsigned usec, void *data)
{
   struct kms *k = data;

   (void)fd, (void)seq, (void)sec, (void)usec;
   if (k->shown)
      gbm_surface_release_buffer(k->surf, k->shown);
   k->shown = k->pending;
   k->pending = NULL;
   k->flip_pending = false;
}

/* wait for a queued flip to be on screen */
static bool
kms_wait_flip(struct kms *k)
{
   drmEventContext ev = {.version = 2, .page_flip_handler = flip_done};
   struct pollfd p = {.fd = k->fd, .events = POLLIN};

   while (k->flip_pending) {
      if (poll(&p, 1, FLIP_TIMEOUT_MS) <= 0) {
         fprintf(stderr, "glcube: no flip event\n");
         return false;
      }
      drmHandleEvent(k->fd, &ev);
   }
   return true;
}

static void
fb_destroy(struct gbm_bo *bo, void *data)
{
   uint32_t fb = (uint32_t)(uintptr_t)data;

   drmModeRmFB(gbm_device_get_fd(gbm_bo_get_device(bo)), fb);
}

/* the front buffer's flip queued (the first one sets the CRTC) */
static bool
kms_present(struct kms *k)
{
   struct gbm_bo *bo = gbm_surface_lock_front_buffer(k->surf);
   uint32_t fb = bo ? (uint32_t)(uintptr_t)gbm_bo_get_user_data(bo) : 0;

   if (!bo)
      return false;
   if (!fb) {
      const uint32_t handles[4] = {gbm_bo_get_handle(bo).u32};
      const uint32_t pitches[4] = {gbm_bo_get_stride(bo)};
      const uint32_t offsets[4] = {0};

      if (drmModeAddFB2(k->fd, gbm_bo_get_width(bo), gbm_bo_get_height(bo),
                        gbm_bo_get_format(bo), handles, pitches, offsets, &fb, 0)) {
         fprintf(stderr, "glcube: AddFB2: %s\n", strerror(errno));
         return false;
      }
      gbm_bo_set_user_data(bo, (void *)(uintptr_t)fb, fb_destroy);
   }
   if (!k->crtc_set) {
      if (drmModeSetCrtc(k->fd, k->crtc, fb, 0, 0, &k->conn, 1, &k->mode)) {
         fprintf(stderr, "glcube: SetCrtc: %s\n", strerror(errno));
         return false;
      }
      k->crtc_set = true;
      k->shown = bo;
      return true;
   }
   k->pending = bo;
   k->flip_pending = true;
   if (drmModePageFlip(k->fd, k->crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, k)) {
      fprintf(stderr, "glcube: PageFlip: %s\n", strerror(errno));
      return false;
   }
   return true;
}

int
main(int argc, char **argv)
{
   unsigned frames = DEFAULT_FRAMES;
   const char *off = getenv("GLCUBE_OFFSCREEN");
   const bool nodraw = getenv("GLCUBE_NODRAW") && atoi(getenv("GLCUBE_NODRAW"));
   const float spin = getenv("VKCUBE_SPIN") ? (float)atof(getenv("VKCUBE_SPIN")) : DEFAULT_SPIN_DEG;
   struct kms k = {.fd = -1};
   int w = 0, h = 0;

   for (int i = 1; i + 1 < argc; i++)
      if (!strcmp(argv[i], "--c"))
         frames = (unsigned)atoi(argv[++i]);

   /* EGL: a window surface on the GBM surface, or nothing (an FBO) on surfaceless */
   PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy;

   if (off) {
      if (sscanf(off, "%dx%d", &w, &h) != 2)
         return 2;
      dpy = get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   } else {
      if (!kms_open(&k))
         return 1;
      w = k.mode.hdisplay;
      h = k.mode.vdisplay;
      dpy = get_display(EGL_PLATFORM_GBM_KHR, k.gbm, NULL);
   }
   EGLint major, minor, n = 0;
   /* (off screen the framebuffer object has the color and depth: any config) */
   const EGLint off_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
   const EGLint win_attr[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                              EGL_RED_SIZE, COLOR_BITS, EGL_GREEN_SIZE, COLOR_BITS,
                              EGL_BLUE_SIZE, COLOR_BITS, EGL_DEPTH_SIZE, DEPTH_BITS,
                              EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
   const EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
   EGLConfig cfgs[64], cfg = NULL;

   if (!dpy || !eglInitialize(dpy, &major, &minor) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, off ? off_attr : win_attr, cfgs, 64, &n) || !n) {
      fprintf(stderr, "glcube: no EGL config (0x%x)\n", eglGetError());
      return 1;
   }
   /* the config whose visual is the GBM surface's format */
   cfg = cfgs[0];
   for (int i = 0; !off && i < n; i++) {
      EGLint id = 0;

      if (eglGetConfigAttrib(dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &id) && id == GBM_FORMAT_XRGB8888) {
         cfg = cfgs[i];
         break;
      }
   }
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   EGLSurface surf = off ? EGL_NO_SURFACE
                         : eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)k.surf, NULL);

   if (!ctx || (!off && surf == EGL_NO_SURFACE) || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "glcube: no context or surface (0x%x)\n", eglGetError());
      return 1;
   }
   if (off) {
      GLuint fbo, rb[2];

      glGenFramebuffers(1, &fbo);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      glGenRenderbuffers(2, rb);
      glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
      glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
      glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
      glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         fprintf(stderr, "glcube: framebuffer incomplete\n");
         return 1;
      }
   }
   printf("glcube: EGL %d.%d, %s, %s, %ux%u, %u frames%s\n", major, minor,
          (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION), w, h,
          frames, nodraw ? ", nothing drawn" : "");

   /* the program, the mesh and the texture */
   GLuint vs = shader(GL_VERTEX_SHADER, vs_src), fs = shader(GL_FRAGMENT_SHADER, fs_pick());
   GLuint prog = glCreateProgram(), buf[2], tex;
   GLint ok = 0;
   int tw, th;
   uint8_t *rgba = texture_rgba(&tw, &th);

   if (!vs || !fs || !rgba)
      return 1;
   glAttachShader(prog, vs);
   glAttachShader(prog, fs);
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[LOG_SIZE];

      glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      fprintf(stderr, "glcube: link: %s\n", log);
      return 1;
   }
   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "tex"), 0);
   const GLint mvp_loc = glGetUniformLocation(prog, "MVP");

   glGenBuffers(2, buf);
   glBindBuffer(GL_ARRAY_BUFFER, buf[0]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(g_vertex_buffer_data), g_vertex_buffer_data,
                GL_STATIC_DRAW);
   glVertexAttribPointer(ATTR_POS, POS_COMPS, GL_FLOAT, GL_FALSE, 0, 0);
   glEnableVertexAttribArray(ATTR_POS);
   glBindBuffer(GL_ARRAY_BUFFER, buf[1]);
   glBufferData(GL_ARRAY_BUFFER, sizeof(g_uv_buffer_data), g_uv_buffer_data, GL_STATIC_DRAW);
   glVertexAttribPointer(ATTR_UV, UV_COMPS, GL_FLOAT, GL_FALSE, 0, 0);
   glEnableVertexAttribArray(ATTR_UV);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   free(rgba);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LEQUAL);
   glEnable(GL_CULL_FACE);
   glCullFace(GL_BACK);
   glFrontFace(GL_CCW);
   /* vkcube's viewport: a square of the shorter side, centered (demo_draw_build_cmd), so the cube
    * covers the same pixels as vkcube's and not 4/3 as many stretched over a 4:3 target */
   const int side = w < h ? w : h;

   glViewport((w - side) / VIEWPORT_CENTER_DIV, (h - side) / VIEWPORT_CENTER_DIV, side, side);
   glClearColor(CLEAR_GRAY, CLEAR_GRAY, CLEAR_GRAY, CLEAR_GRAY);
   glClearDepthf(1.0f);

   /* vkcube's matrices (demo_init, demo_update_data_buffer), without its Vulkan Y flip */
   vec3 eye = {0.0f, 3.0f, 5.0f}, origin = {0, 0, 0}, up = {0.0f, 1.0f, 0.0};
   mat4x4 projection, view, model, vp, mvp, m;

   mat4x4_perspective(projection, FOV_DEG * (float)M_PI / DEG_PER_HALF_TURN, ASPECT, Z_NEAR, Z_FAR);
   mat4x4_look_at(view, eye, origin, up);
   mat4x4_identity(model);
   const GLenum discard[] = {off ? GL_DEPTH_ATTACHMENT : GL_DEPTH};
   double last = now_ms();

   for (unsigned f = 0; f < frames; f++) {
      const double t0 = now_ms(), c0 = cpu_ms(), p0 = clock_ms(CLOCK_PROCESS_CPUTIME_ID);

      mat4x4_mul(vp, projection, view);
      mat4x4_dup(m, model);
      mat4x4_rotate_Y(model, m, spin * (float)M_PI / DEG_PER_HALF_TURN);
      mat4x4_orthonormalize(model, model);
      mat4x4_mul(mvp, vp, model);
      glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      if (!nodraw) {
         glUniformMatrix4fv(mvp_loc, 1, GL_FALSE, &mvp[0][0]);
         glDrawArrays(GL_TRIANGLES, 0, VERTICES);
      }
      glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, discard);
      if (off)
         glFlush();
      else
         eglSwapBuffers(dpy, surf);
      const double t1 = now_ms(), c1 = cpu_ms(), p1 = clock_ms(CLOCK_PROCESS_CPUTIME_ID);
      /* the previous flip on screen before the next is queued (FIFO) */
      if (!off && !kms_wait_flip(&k))
         return 1;
      const double t2 = now_ms();
      if (!off && !kms_present(&k))
         return 1;
      const double t3 = now_ms();
      printf("sgxv frametime: frame %u: %.2f since the last; acquire %.2f; submits 1 %.2f "
             "(CPU waits %.2f, replay %.2f, CPU commands waiting 0.00); present %.2f; "
             "winsys flush 0.00 (kick 0.00), slot wait 0.00, sync wait 0.00, fence wait 0.00, "
             "latency 0.00 (glcube: the submit's process CPU %.2f)\n",
             f, f ? t3 - last : 0.0, t2 - t1, t1 - t0, (t1 - t0) - (c1 - c0), c1 - c0, t3 - t2, p1 - p0);
      last = t3;
   }
   if (!off)
      kms_wait_flip(&k);
   glFinish();
   if (off) {
      uint8_t px[TEXEL_BYTES];

      glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      printf("glcube: center pixel %02x %02x %02x %02x\n", px[0], px[1], px[2], px[3]);
   }
   printf("glcube: %u frames done\n", frames);
   /* the context's end: the driver's last reports (SGX_DEBUG=stats) */
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglTerminate(dpy);
   return 0;
}
