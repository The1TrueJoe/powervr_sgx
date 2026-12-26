/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_discard544: the discard test (the two-phase kill, docs/porting/cores/usse2-isa.md).
 * One full-target quad over a target cleared to (0, 0, 0, 0), a varying v whose x
 * runs 0..1 left to right, and one of these fragment programs:
 *
 *   base   red, no discard (P0)
 *   kill   if (v.x < 0.5) discard; red: the left half killed, the right half red
 *   ideas  glmark2's ideas-logo-shadow: an RGBA texture read at gl_FragCoord.xy / 32, with
 *          alpha 0.25 in the left half and 0.75 in the right, discarded where alpha < 0.5 (P6)
 *   late   a computed value tested and then used in the color: the kill after the color
 *   two    two discards, a quarter of the target each, which make the left half
 *   loop   the discard in a loop bounded by a uniform
 *   branch the discard in a branch on a uniform, and the color computed before it
 *
 *   sgx_discard544 base|kill|ideas|late|two|loop|branch
 *
 * The target is 64x64 (32x32 for ideas, so the shader's / 32 spans 0..1). Prints one row
 * across the middle of the target, a character a pixel ('R' red, 'T' the texture's right
 * color, '.' the clear, '?' anything else), then the counts of each over the whole target,
 * split into the left and right halves, and the GL error. Exit 0 when the frame finished
 * without a GL error.
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_discard544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -lGLESv2 -o sgx_discard544
 * Run with EGL_PLATFORM=surfaceless. (SGX_DISCARD=0: the driver refuses a discard.)
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* EGL_PLATFORM_SURFACELESS_MESA's value */
#define PROBE_EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define PROBE_TARGET_PX                     64
#define PROBE_IDEAS_TARGET_PX               32 /* the ideas shader divides gl_FragCoord by 32 */
#define PROBE_TEX_PX                        32
#define PROBE_CHANNELS                      4
/* the texture: alpha 0.25 left (discarded), 0.75 right (kept) */
#define PROBE_TEX_LEFT_ALPHA                64u
#define PROBE_TEX_RIGHT_ALPHA               191u
#define PROBE_TEX_LEFT_GREEN                255u
#define PROBE_TEX_RIGHT_BLUE                255u
#define PROBE_FULL                          255u
#define PROBE_POS_ATTRIB                    0
#define PROBE_LOOPS                         2 /* loop's and branch's uniform */

enum probe_px { PX_CLEAR, PX_RED, PX_TEX, PX_OTHER, PX_KINDS };
static const char px_char[PX_KINDS] = {'.', 'R', 'T', '?'};

static const char *vs_src =
   "attribute highp vec2 pos;\n"
   "varying highp vec4 v;\n"
   "void main() {\n"
   "   v = vec4(pos * 0.5 + 0.5, 0.0, 1.0);\n"
   "   gl_Position = vec4(pos, 0.0, 1.0);\n"
   "}\n";

static const char *fs_base =
   "varying highp vec4 v;\n"
   "void main() {\n"
   "   gl_FragColor = vec4(1.0, 0.0, 0.0, v.w);\n"
   "}\n";

static const char *fs_kill =
   "varying highp vec4 v;\n"
   "void main() {\n"
   "   if (v.x < 0.5) discard;\n"
   "   gl_FragColor = vec4(1.0, 0.0, 0.0, v.w);\n"
   "}\n";

/* glmark2's ideas-logo-shadow.frag (glmark2 prepends the precision line) */
static const char *fs_ideas =
   "precision mediump float;\n"
   "uniform sampler2D tex;\n"
   "void main() {\n"
   "   vec2 curPos = gl_FragCoord.xy / 32.0;\n"
   "   vec4 color = texture2D(tex, curPos);\n"
   "   if (color.w < 0.5) discard;\n"
   "   gl_FragColor = color;\n"
   "}\n";

/* y is in both the test and the color, and every kept pixel's red saturates */
static const char *fs_late =
   "varying highp vec4 v;\n"
   "void main() {\n"
   "   highp vec4 y = v * v * 4.0;\n"
   "   if (y.x < 1.0) discard;\n"
   "   gl_FragColor = vec4(y.x, y.z, 0.0, y.w);\n"
   "}\n";

static const char *fs_two =
   "varying highp vec4 v;\n"
   "void main() {\n"
   "   if (v.x < 0.25) discard;\n"
   "   if (v.x >= 0.25 && v.x < 0.5) discard;\n"
   "   gl_FragColor = vec4(1.0, 0.0, 0.0, v.w);\n"
   "}\n";

static const char *fs_loop =
   "varying highp vec4 v;\n"
   "uniform int n;\n"
   "void main() {\n"
   "   for (int i = 0; i < n; i++)\n"
   "      if (i > 0 && v.x < 0.5) discard;\n"
   "   gl_FragColor = vec4(1.0, 0.0, 0.0, v.w);\n"
   "}\n";

static const char *fs_branch =
   "varying highp vec4 v;\n"
   "uniform int n;\n"
   "void main() {\n"
   "   highp vec4 y = v * v * 4.0;\n"
   "   if (n > 1) {\n"
   "      if (y.x < 1.0) discard;\n"
   "   }\n"
   "   gl_FragColor = vec4(y.x, y.z, 0.0, y.w);\n"
   "}\n";

static const struct {
   const char *name, *const *src;
} forms[] = {
   {"base", &fs_base}, {"kill", &fs_kill}, {"ideas", &fs_ideas}, {"late", &fs_late},
   {"two", &fs_two},   {"loop", &fs_loop}, {"branch", &fs_branch},
};

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;
   char log[1024];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_discard544: compile: %s\n", log);
   }
   return s;
}

static enum probe_px
classify(const uint8_t *p)
{
   if (!p[0] && !p[1] && !p[2] && !p[3])
      return PX_CLEAR;
   if (p[0] == PROBE_FULL && !p[1] && !p[2] && p[3] == PROBE_FULL)
      return PX_RED;
   if (!p[0] && !p[1] && p[2] == PROBE_TEX_RIGHT_BLUE && p[3] == PROBE_TEX_RIGHT_ALPHA)
      return PX_TEX;
   return PX_OTHER;
}

int
main(int argc, char **argv)
{
   const char *mode = argc > 1 ? argv[1] : "kill";
   bool ideas = !strcmp(mode, "ideas");
   const char *fs_src = NULL;

   for (unsigned k = 0; k < sizeof(forms) / sizeof(forms[0]); k++)
      if (!strcmp(mode, forms[k].name))
         fs_src = *forms[k].src;
   if (!fs_src) {
      fprintf(stderr, "sgx_discard544: no form %s\n", mode);
      return 1;
   }
   unsigned size = ideas ? PROBE_IDEAS_TARGET_PX : PROBE_TARGET_PX;
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(PROBE_EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL)
                        : eglGetDisplay(EGL_DEFAULT_DISPLAY);
   static const EGLint cattr[] = {
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
   };
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLint sattr[] = {EGL_WIDTH, (EGLint)size, EGL_HEIGHT, (EGLint)size, EGL_NONE};
   EGLConfig cfg;
   EGLint nc = 0;
   EGLSurface surf;
   EGLContext ctx;
   unsigned count[2][PX_KINDS] = {{0}};
   uint8_t *px;
   GLuint prog, tex = 0;
   GLint linked = 0;
   GLenum err;

   if (!dpy || !eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) ||
       !nc) {
      fprintf(stderr, "sgx_discard544: no EGL display or config\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_discard544: no context\n");
      return 1;
   }
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs_src));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs_src));
   glBindAttribLocation(prog, PROBE_POS_ATTRIB, "pos");
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &linked);
   if (!linked) {
      fprintf(stderr, "sgx_discard544: link failed\n");
      return 1;
   }
   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "n"), PROBE_LOOPS); /* (-1, which is ignored, if unused) */
   if (ideas) {
      uint8_t texels[PROBE_TEX_PX * PROBE_TEX_PX * PROBE_CHANNELS];

      for (unsigned y = 0; y < PROBE_TEX_PX; y++)
         for (unsigned x = 0; x < PROBE_TEX_PX; x++) {
            uint8_t *t = texels + (y * PROBE_TEX_PX + x) * PROBE_CHANNELS;
            bool right = x >= PROBE_TEX_PX / 2;

            t[0] = 0;
            t[1] = right ? 0 : PROBE_TEX_LEFT_GREEN;
            t[2] = right ? PROBE_TEX_RIGHT_BLUE : 0;
            t[3] = right ? PROBE_TEX_RIGHT_ALPHA : PROBE_TEX_LEFT_ALPHA;
         }
      glGenTextures(1, &tex);
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, PROBE_TEX_PX, PROBE_TEX_PX, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, texels);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glUniform1i(glGetUniformLocation(prog, "tex"), 0);
   }
   glViewport(0, 0, size, size);
   glDisable(GL_DEPTH_TEST);
   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glVertexAttribPointer(PROBE_POS_ATTRIB, 2, GL_FLOAT, GL_FALSE, 0, quad);
   glEnableVertexAttribArray(PROBE_POS_ATTRIB);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   px = malloc(size * size * PROBE_CHANNELS);
   if (!px)
      return 1;
   glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, px);
   err = glGetError();
   printf("%s %ux%u row %u: ", mode, size, size, size / 2);
   for (unsigned x = 0; x < size; x++)
      putchar(px_char[classify(px + ((size / 2) * size + x) * PROBE_CHANNELS)]);
   putchar('\n');
   for (unsigned y = 0; y < size; y++)
      for (unsigned x = 0; x < size; x++)
         count[x >= size / 2][classify(px + (y * size + x) * PROBE_CHANNELS)]++;
   for (unsigned h = 0; h < 2; h++)
      printf("%s: clear %u red %u tex %u other %u\n", h ? "right" : "left", count[h][PX_CLEAR],
             count[h][PX_RED], count[h][PX_TEX], count[h][PX_OTHER]);
   {
      const uint8_t *o = NULL;

      for (unsigned i = 0; i < size * size && !o; i++)
         if (classify(px + i * PROBE_CHANNELS) == PX_OTHER)
            o = px + i * PROBE_CHANNELS;
      if (o)
         printf("first other pixel: %02x %02x %02x %02x\n", o[0], o[1], o[2], o[3]);
   }
   printf("glGetError 0x%x\n", err);
   free(px);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);
   return err != GL_NO_ERROR;
}
