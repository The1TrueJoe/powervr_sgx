/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_uniform_change: a fragment uniform changed between draws of the same program, each draw read
 * back before the next, must be read with its new value (the 4096-RT agent's depthu read every window
 * with the first window's offset). A surfaceless EGL context, OpenGL ES 3.0. Cases: plain (the
 * uniform as the color), coord (plus gl_FragCoord), depth (a depth texture read at the uniform plus
 * gl_FragCoord), all (the default). Prints one RESULT line; exit 0 when every pixel is right.
 * The first draw's offset is 0 (UC_FIRST_X, UC_FIRST_Y): the superoptimizer's ident rule folded
 * x + 0.0 away in the NIR and the uniform was then not in the program's key, so later draws kept the
 * program made for 0 (sgx2_so_identity, fixed by so_bake_uniform). Build: cc -O1 sgx_uniform_change.c
 * -lEGL -lm.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UC_EGL_PLATFORM_SURFACELESS 0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */
#define UC_PBUFFER_PX     16
#define UC_CHANNELS       4

#define UC_FUNCS(X)                                                                            \
   X(const GLubyte *, glGetString, (GLenum))                                                   \
   X(GLenum, glGetError, (void))                                                               \
   X(void, glGetIntegerv, (GLenum, GLint *))                                                   \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                       \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                 \
   X(void, glClearDepthf, (GLfloat))                                                           \
   X(void, glClear, (GLbitfield))                                                              \
   X(void, glEnable, (GLenum))                                                                 \
   X(void, glDisable, (GLenum))                                                                \
   X(void, glDepthFunc, (GLenum))                                                              \
   X(void, glFinish, (void))                                                                   \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))             \
   X(void, glPixelStorei, (GLenum, GLint))                                                     \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                 \
   X(void, glDeleteTextures, (GLsizei, const GLuint *))                                        \
   X(void, glBindTexture, (GLenum, GLuint))                                                    \
   X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,       \
                          const void *))                                                       \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                           \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                             \
   X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                    \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                    \
   X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                        \
   X(GLenum, glCheckFramebufferStatus, (GLenum))                                               \
   X(void, glGenRenderbuffers, (GLsizei, GLuint *))                                            \
   X(void, glDeleteRenderbuffers, (GLsizei, const GLuint *))                                   \
   X(void, glBindRenderbuffer, (GLenum, GLuint))                                               \
   X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))                          \
   X(GLuint, glCreateShader, (GLenum))                                                         \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))            \
   X(void, glCompileShader, (GLuint))                                                          \
   X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                           \
   X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                         \
   X(GLuint, glCreateProgram, (void))                                                          \
   X(void, glAttachShader, (GLuint, GLuint))                                                   \
   X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))                             \
   X(void, glLinkProgram, (GLuint))                                                            \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                          \
   X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                        \
   X(void, glUseProgram, (GLuint))                                                             \
   X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                    \
   X(void, glUniform1i, (GLint, GLint))                                                        \
   X(void, glUniform2f, (GLint, GLfloat, GLfloat))                                             \
   X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                           \
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))   \
   X(void, glEnableVertexAttribArray, (GLuint))                                                \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))

#define UC_DECL(ret, name, args) static ret(*p_##name) args;
UC_FUNCS(UC_DECL)

static int bad; /* wrong pixels and failed checks */

static void
load_funcs(void)
{
#define UC_LOAD(ret, name, args)                                                               \
   p_##name = (ret(*) args)eglGetProcAddress(#name);                                           \
   if (!p_##name) {                                                                            \
      fprintf(stderr, "no %s\n", #name);                                                       \
      exit(2);                                                                                 \
   }
   UC_FUNCS(UC_LOAD)
}

static int
context(void)
{
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(UC_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                              EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                              EGL_NONE};
   const EGLint pb_attr[] = {EGL_WIDTH, UC_PBUFFER_PX, EGL_HEIGHT, UC_PBUFFER_PX, EGL_NONE};
   const EGLint es3_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no surfaceless config\n");
      return 0;
   }
   EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, es3_attr);

   if (s == EGL_NO_SURFACE || c == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, s, s, c)) {
      fprintf(stderr, "no GL context (0x%x)\n", eglGetError());
      return 0;
   }
   load_funcs();
   return 1;
}

static void
gl_check(const char *what)
{
   GLenum e = p_glGetError();

   if (e != GL_NO_ERROR) {
      printf("GL error 0x%x at %s\n", e, what);
      bad++;
   }
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = p_glCreateShader(type);
   GLint ok = 0;
   char log[1024];

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile failed: %s\n", log);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[1024];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glBindAttribLocation(p, 1, "tc");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link failed: %s\n", log);
      exit(2);
   }
   return p;
}


#define UC_TARGET_PX  32      /* the color target, a side */
#define UC_DEPTH_W    64      /* the depth texture */
#define UC_DEPTH_H    32
#define UC_HALF_PX    (UC_DEPTH_W / 2)
#define UC_SLACK      3       /* in 16-bit depth units, or bytes for the color cases */
#define UC_DEPTH_UNITS 65535.0
#define UC_BYTE_MAX   255.0f
#define UC_BYTE_BITS  8
#define UC_BYTE_MASK  0xffu
#define UC_DRAWS      3       /* draws a case, each with its own uniform, each read back */
/* the first draw's offset (UC_FIRST_X=0 UC_FIRST_Y=0 at build time: the first value 0, folded away) */
#ifndef UC_FIRST_X
#define UC_FIRST_X    0.0f
#endif
#ifndef UC_FIRST_Y
#define UC_FIRST_Y    0.0f
#endif

static const char *vs = "#version 300 es\n"
                        "in vec3 pos;\n"
                        "void main() { gl_Position = vec4(pos, 1.0); }\n";
/* color: the uniform alone, as bytes */
static const char *fs_plain = "#version 300 es\n"
                              "precision highp float;\n"
                              "uniform vec2 offset;\n"
                              "out vec4 o;\n"
                              "void main() { o = vec4(offset / 255.0, 0.0, 1.0); }\n";
/* color: the uniform plus the window position, as bytes */
static const char *fs_coord = "#version 300 es\n"
                              "precision highp float;\n"
                              "uniform vec2 offset;\n"
                              "out vec4 o;\n"
                              "void main() { o = vec4((offset + floor(gl_FragCoord.xy)) / 255.0, 0.0, 1.0); }\n";
/* depth: a depth texture read at the uniform plus the window position (the 4096-RT agent's depthu) */
static const char *fs_depth = "#version 300 es\n"
                              "precision highp float;\n"
                              "uniform highp sampler2D depth;\n"
                              "uniform vec2 offset, size;\n"
                              "out vec4 o;\n"
                              "void main() {\n"
                              "   float d = texture(depth, (offset + gl_FragCoord.xy) / size).r * 65535.0 + 0.5;\n"
                              "   float hi = floor(d / 256.0);\n"
                              "   o = vec4(hi, floor(d - hi * 256.0), 0.0, 255.0) / 255.0;\n"
                              "}\n";
static const char *fs_white = "#version 300 es\n"
                              "precision highp float;\n"
                              "out vec4 o;\n"
                              "void main() { o = vec4(1.0); }\n";

static void
quad(float z0, float z1)
{
   const float v[] = {-1, -1, z0, 1, -1, z1, -1, 1, z0, 1, -1, z1, 1, 1, z1, -1, 1, z0};

   p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, v);
   p_glEnableVertexAttribArray(0);
   p_glDrawArrays(GL_TRIANGLES, 0, 6);
}

/* the depth texture's value at texel x: a ramp along x, d = (x + 0.5) / w, from a quad whose clip z
 * runs from -1 to 1 across it */
static double
ramp(unsigned x)
{
   return (x + 0.5) / UC_DEPTH_W;
}

static void
run(const char *name)
{
   const int depth = !strcmp(name, "depth"), coord = !strcmp(name, "coord");
   GLuint dtex = 0, ctex, cfb, dfb, prog;
   uint8_t px[UC_TARGET_PX * UC_TARGET_PX * UC_CHANNELS];
   unsigned wrong = 0;

   if (depth) {
      p_glGenTextures(1, &dtex);
      p_glBindTexture(GL_TEXTURE_2D, dtex);
      p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, UC_DEPTH_W, UC_DEPTH_H, 0, GL_DEPTH_COMPONENT,
                     GL_UNSIGNED_INT, NULL);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      p_glGenFramebuffers(1, &dfb);
      p_glBindFramebuffer(GL_FRAMEBUFFER, dfb);
      p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
      p_glViewport(0, 0, UC_DEPTH_W, UC_DEPTH_H);
      p_glClearDepthf(1.0f);
      p_glClear(GL_DEPTH_BUFFER_BIT);
      p_glUseProgram(program(vs, fs_white));
      p_glEnable(GL_DEPTH_TEST);
      p_glDepthFunc(GL_ALWAYS);
      quad(-1.0f, 1.0f);
      p_glDisable(GL_DEPTH_TEST);
   }
   p_glGenTextures(1, &ctex);
   p_glBindTexture(GL_TEXTURE_2D, ctex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, UC_TARGET_PX, UC_TARGET_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   p_glGenFramebuffers(1, &cfb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, cfb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctex, 0);
   prog = program(vs, depth ? fs_depth : coord ? fs_coord : fs_plain);
   p_glUseProgram(prog);
   if (depth) {
      p_glBindTexture(GL_TEXTURE_2D, dtex);
      p_glUniform1i(p_glGetUniformLocation(prog, "depth"), 0);
      p_glUniform2f(p_glGetUniformLocation(prog, "size"), UC_DEPTH_W, UC_DEPTH_H);
   }
   p_glViewport(0, 0, UC_TARGET_PX, UC_TARGET_PX);
   p_glPixelStorei(GL_PACK_ALIGNMENT, 1);
   for (unsigned k = 0; k < UC_DRAWS; k++) {
      /* (each draw's offset its own: 5 and 9, then half the depth texture across, then 7 and 3) */
      const float ox = k == 0 ? UC_FIRST_X : k == 1 ? UC_HALF_PX : 7.0f, oy = k == 0 ? UC_FIRST_Y : k == 2 ? 3.0f : 0.0f;

      p_glUniform2f(p_glGetUniformLocation(prog, "offset"), ox, oy);
      quad(0.0f, 0.0f);
      p_glReadPixels(0, 0, UC_TARGET_PX, UC_TARGET_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned y = 0; y < UC_TARGET_PX; y++)
         for (unsigned x = 0; x < UC_TARGET_PX; x++) {
            const uint8_t *g = px + ((size_t)y * UC_TARGET_PX + x) * UC_CHANNELS;
            long want[2], got[2] = {g[0], g[1]};
            unsigned n = 2;

            if (depth) {
               want[0] = (long)(ramp((unsigned)ox + x) * UC_DEPTH_UNITS + 0.5);
               got[0] = (long)g[0] << UC_BYTE_BITS | g[1];
               n = 1;
            } else {
               want[0] = (long)ox + (coord ? (long)x : 0);
               want[1] = (long)oy + (coord ? (long)y : 0);
            }
            for (unsigned i = 0; i < n; i++)
               if (labs(got[i] - want[i]) > UC_SLACK) {
                  if (wrong++ < 4)
                     printf("draw %u (%u, %u): got %ld, want %ld\n", k, x, y, got[i], want[i]);
                  break;
               }
         }
   }
   gl_check(name);
   printf("%s: %u wrong\n", name, wrong);
   bad += wrong;
}

int
main(int argc, char **argv)
{
   const char *c = argc > 1 ? argv[1] : "all";

   if (!context())
      return 2;
   if (!strcmp(c, "all") || !strcmp(c, "plain"))
      run("plain");
   if (!strcmp(c, "all") || !strcmp(c, "coord"))
      run("coord");
   if (!strcmp(c, "all") || !strcmp(c, "depth"))
      run("depth");
   printf("RESULT %s: %s\n", c, bad ? "FAIL" : "PASS");
   return bad ? 1 : 0;
}
