/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_fbo3d: layers of a 3D texture as colour buffers.  A 64x64x4 RGBA8
 * volume gets a colour a layer from the CPU; then layer 2 is cleared whole,
 * layer 1 only its left half (scissor), and every layer is checked twice,
 * through glReadPixels of the layer attached to a framebuffer and through a
 * program sampling it (texture() of a sampler3D, NEAREST) into a 2D texture.
 * The untouched layers and layer 1's right half must keep their colours.
 * Controls first: a clear of a 2D texture, and both readbacks of the volume
 * as uploaded.  GL errors are reported with the step they follow.  Exit 0
 * when every check passes.
 *
 * Built for i386 with:
 *   zig cc -target x86-linux-gnu.2.36 -O2 -Wall -isystem <rootfs>/usr/include \
 *     -rdynamic -o sgx_fbo3d sgx_fbo3d.c -ldl
 * -rdynamic exports crt1's _IO_stdin_used, which the linker otherwise drops:
 * without it glibc gives the program its GLIBC_2.0 stdio objects, and this
 * test's output was lost and it crashed in exit().
 * Run with LD_LIBRARY_PATH pointing at the stack under test.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLES_PROTOTYPES 0
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#ifndef GL_TEXTURE_3D
#define GL_TEXTURE_3D 0x806F
#endif
#ifndef GL_TEXTURE_WRAP_R
#define GL_TEXTURE_WRAP_R 0x8072
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif

static PFNEGLGETPROCADDRESSPROC gpa;
#define L(f) do { \
   *(void **)&f_##f = (void *)gpa(#f); \
   if (!f_##f) { fprintf(stderr, "no %s\n", #f); exit(2); } \
} while (0)
static void (*f_glGenFramebuffers)(GLsizei, GLuint *);
static void (*f_glBindFramebuffer)(GLenum, GLuint);
static void (*f_glFramebufferTextureLayer)(GLenum, GLenum, GLuint, GLint, GLint);
static void (*f_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
static GLenum (*f_glCheckFramebufferStatus)(GLenum);
static void (*f_glGenTextures)(GLsizei, GLuint *);
static void (*f_glBindTexture)(GLenum, GLuint);
static void (*f_glActiveTexture)(GLenum);
static void (*f_glTexParameteri)(GLenum, GLenum, GLint);
static void (*f_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint,
                              GLenum, GLenum, const void *);
static void (*f_glTexImage3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei,
                              GLint, GLenum, GLenum, const void *);
static void (*f_glTexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLsizei,
                                 GLsizei, GLsizei, GLenum, GLenum, const void *);
static void (*f_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
static void (*f_glClear)(GLbitfield);
static void (*f_glScissor)(GLint, GLint, GLsizei, GLsizei);
static void (*f_glEnable)(GLenum);
static void (*f_glDisable)(GLenum);
static void (*f_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
static void (*f_glPixelStorei)(GLenum, GLint);
static const GLubyte *(*f_glGetString)(GLenum);
static GLenum (*f_glGetError)(void);
static void (*f_glViewport)(GLint, GLint, GLsizei, GLsizei);
static GLuint (*f_glCreateShader)(GLenum);
static void (*f_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
static void (*f_glCompileShader)(GLuint);
static void (*f_glGetShaderiv)(GLuint, GLenum, GLint *);
static void (*f_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
static GLuint (*f_glCreateProgram)(void);
static void (*f_glAttachShader)(GLuint, GLuint);
static void (*f_glBindAttribLocation)(GLuint, GLuint, const GLchar *);
static void (*f_glLinkProgram)(GLuint);
static void (*f_glGetProgramiv)(GLuint, GLenum, GLint *);
static void (*f_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
static void (*f_glUseProgram)(GLuint);
static GLint (*f_glGetUniformLocation)(GLuint, const GLchar *);
static void (*f_glUniform1i)(GLint, GLint);
static void (*f_glUniform1f)(GLint, GLfloat);
static void (*f_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
static void (*f_glEnableVertexAttribArray)(GLuint);
static void (*f_glDrawArrays)(GLenum, GLint, GLsizei);

#define FB 64
#define LAYERS 4
static uint8_t px[FB * FB * 4];
static int failures;
static GLuint fbo3, fbo2, tex2d, tex3d, prog;
static GLint u_z;

static void
load(void)
{
   L(glGenFramebuffers); L(glBindFramebuffer); L(glFramebufferTextureLayer);
   L(glFramebufferTexture2D); L(glCheckFramebufferStatus); L(glGenTextures);
   L(glBindTexture); L(glActiveTexture); L(glTexParameteri); L(glTexImage2D);
   L(glTexImage3D); L(glTexSubImage3D); L(glClearColor); L(glClear);
   L(glScissor); L(glEnable); L(glDisable); L(glReadPixels); L(glPixelStorei);
   L(glGetString); L(glGetError); L(glViewport); L(glCreateShader);
   L(glShaderSource); L(glCompileShader); L(glGetShaderiv);
   L(glGetShaderInfoLog); L(glCreateProgram); L(glAttachShader);
   L(glBindAttribLocation); L(glLinkProgram); L(glGetProgramiv);
   L(glGetProgramInfoLog); L(glUseProgram); L(glGetUniformLocation);
   L(glUniform1i); L(glUniform1f); L(glVertexAttribPointer);
   L(glEnableVertexAttribArray); L(glDrawArrays);
}

/* a GL error after a step: named, and counted as a failure */
static void
gl_check(const char *step)
{
   GLenum e = f_glGetError();

   if (e != GL_NO_ERROR) {
      printf("FAIL GL error %#x after %s\n", e, step);
      failures++;
   }
}

struct rgb {
   unsigned r, g, b;
};

/* the layer's colour as uploaded */
static struct rgb
initial(unsigned k)
{
   return (struct rgb){10 + k * 40, 20, 30};
}

/* px against the colour expected in the left (x < FB/2) and right halves */
static void
expect(const char *how, unsigned k, struct rgb left, struct rgb right)
{
   unsigned bad = 0, first = ~0u;

   for (unsigned i = 0; i < FB * FB; i++) {
      struct rgb w = (i % FB) < FB / 2 ? left : right;

      if (px[4 * i] != w.r || px[4 * i + 1] != w.g || px[4 * i + 2] != w.b ||
          px[4 * i + 3] != 255) {
         if (first == ~0u)
            first = i;
         bad++;
      }
   }
   printf("  %-8s layer %u: %4u/%u right", how, k, FB * FB - bad, FB * FB);
   if (bad)
      printf(" (first wrong at %u,%u: %u %u %u %u)", first % FB, first / FB,
             px[4 * first], px[4 * first + 1], px[4 * first + 2],
             px[4 * first + 3]);
   printf("\n");
   if (bad)
      failures++;
}

/* layer k through glReadPixels of a framebuffer it's attached to */
static void
read_layer(unsigned k, struct rgb left, struct rgb right)
{
   f_glBindFramebuffer(GL_FRAMEBUFFER, fbo3);
   f_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex3d, 0, k);
   GLenum st = f_glCheckFramebufferStatus(GL_FRAMEBUFFER);
   if (st != GL_FRAMEBUFFER_COMPLETE) {
      printf("FAIL layer %u framebuffer status %#x\n", k, st);
      failures++;
   }
   memset(px, 0xee, sizeof(px));
   f_glReadPixels(0, 0, FB, FB, GL_RGBA, GL_UNSIGNED_BYTE, px);
   gl_check("glReadPixels of a layer");
   expect("readback", k, left, right);
}

/* layer k through a program sampling the volume, into the 2D texture */
static void
sample_layer(unsigned k, struct rgb left, struct rgb right)
{
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

   f_glBindFramebuffer(GL_FRAMEBUFFER, fbo2);
   f_glViewport(0, 0, FB, FB);
   f_glUseProgram(prog);
   f_glUniform1f(u_z, (k + 0.5f) / LAYERS);
   f_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   f_glEnableVertexAttribArray(0);
   f_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   memset(px, 0xee, sizeof(px));
   f_glReadPixels(0, 0, FB, FB, GL_RGBA, GL_UNSIGNED_BYTE, px);
   gl_check("a draw sampling the volume");
   expect("sampled", k, left, right);
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = f_glCreateShader(type);
   GLint ok = 0;
   char log[1024];

   f_glShaderSource(s, 1, &src, NULL);
   f_glCompileShader(s);
   f_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      f_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
      exit(2);
   }
   return s;
}

static void
filter(GLenum t)
{
   f_glTexParameteri(t, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   f_glTexParameteri(t, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   f_glTexParameteri(t, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   f_glTexParameteri(t, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   if (t == GL_TEXTURE_3D)
      f_glTexParameteri(t, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
}

static void
clear(struct rgb c)
{
   f_glClearColor(c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, 1);
   f_glClear(GL_COLOR_BUFFER_BIT);
}

/* what each layer must hold after the clears */
static void
after(unsigned k, struct rgb c1, struct rgb c2, struct rgb *l, struct rgb *r)
{
   *l = k == 2 ? c2 : k == 1 ? c1 : initial(k);
   *r = k == 2 ? c2 : initial(k);
}

int
main(void)
{
   static const char *vs =
      "#version 300 es\n"
      "in vec2 p;\n"
      "out vec2 uv;\n"
      "void main() { uv = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }\n";
   static const char *fs =
      "#version 300 es\n"
      "precision highp float;\n"
      "precision highp sampler3D;\n"
      "uniform sampler3D s;\n"
      "uniform float z;\n"
      "in vec2 uv;\n"
      "out vec4 o;\n"
      "void main() { o = texture(s, vec3(uv, z)); }\n";
   static uint8_t data[FB * FB * 4];
   const struct rgb c2 = {200, 100, 50}, c1 = {60, 180, 90};
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   EGLint n = 0;
   EGLConfig cfg;

   setvbuf(stdout, NULL, _IONBF, 0);
   if (!egl) {
      fprintf(stderr, "no libEGL\n");
      return 2;
   }
   gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(egl, "eglGetProcAddress");
   PFNEGLGETDISPLAYPROC getdisplay = (void *)dlsym(egl, "eglGetDisplay");
   PFNEGLINITIALIZEPROC initialize = (void *)dlsym(egl, "eglInitialize");
   PFNEGLBINDAPIPROC bindapi = (void *)dlsym(egl, "eglBindAPI");
   PFNEGLCHOOSECONFIGPROC chooseconfig = (void *)dlsym(egl, "eglChooseConfig");
   PFNEGLCREATECONTEXTPROC createcontext =
      (void *)dlsym(egl, "eglCreateContext");
   PFNEGLCREATEPBUFFERSURFACEPROC createpbuffer =
      (void *)dlsym(egl, "eglCreatePbufferSurface");
   PFNEGLMAKECURRENTPROC makecurrent = (void *)dlsym(egl, "eglMakeCurrent");
   if (!gpa || !getdisplay || !initialize || !bindapi || !chooseconfig ||
       !createcontext || !createpbuffer || !makecurrent) {
      fprintf(stderr, "no EGL entry points\n");
      return 2;
   }
   load();

   EGLDisplay d = getdisplay(EGL_DEFAULT_DISPLAY);
   if (!initialize(d, NULL, NULL)) {
      fprintf(stderr, "eglInitialize\n");
      return 2;
   }
   bindapi(EGL_OPENGL_ES_API);
   {
      EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                     EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                     EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_NONE};
      EGLint cta[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
      EGLint pa[] = {EGL_WIDTH, FB, EGL_HEIGHT, FB, EGL_NONE};

      if (!chooseconfig(d, ca, &cfg, 1, &n) || !n) {
         fprintf(stderr, "no ES3 config\n");
         return 2;
      }
      EGLContext c = createcontext(d, cfg, EGL_NO_CONTEXT, cta);
      EGLSurface s = createpbuffer(d, cfg, pa);
      if (!c || !s || !makecurrent(d, s, s, c)) {
         fprintf(stderr, "no context\n");
         return 2;
      }
   }
   {
      const char *v = (const char *)f_glGetString(GL_VERSION);
      const char *r = (const char *)f_glGetString(GL_RENDERER);

      printf("%s | %s\n", v ? v : "(null)", r ? r : "(null)");
      if (!v || strncmp(v, "OpenGL ES 3.", 12)) {
         fprintf(stderr, "not an ES 3 context\n");
         return 2;
      }
   }
   f_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   f_glPixelStorei(GL_PACK_ALIGNMENT, 1);
   f_glViewport(0, 0, FB, FB);
   gl_check("context setup");

   /* the sampling program: the volume on unit 0 */
   prog = f_glCreateProgram();
   f_glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   f_glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   f_glBindAttribLocation(prog, 0, "p");
   f_glLinkProgram(prog);
   {
      GLint ok = 0;
      char log[1024];

      f_glGetProgramiv(prog, GL_LINK_STATUS, &ok);
      if (!ok) {
         f_glGetProgramInfoLog(prog, sizeof(log), NULL, log);
         fprintf(stderr, "link: %s\n", log);
         return 2;
      }
   }
   f_glUseProgram(prog);
   f_glUniform1i(f_glGetUniformLocation(prog, "s"), 0);
   u_z = f_glGetUniformLocation(prog, "z");
   gl_check("program setup");

   /* control: a 2D texture as colour buffer (the sampling draws' target),
    * on a unit of its own */
   f_glGenFramebuffers(1, &fbo2);
   f_glGenFramebuffers(1, &fbo3);
   f_glActiveTexture(GL_TEXTURE1);
   f_glGenTextures(1, &tex2d);
   f_glBindTexture(GL_TEXTURE_2D, tex2d);
   filter(GL_TEXTURE_2D);
   memset(data, 7, sizeof(data));
   f_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FB, FB, 0, GL_RGBA,
                  GL_UNSIGNED_BYTE, data);
   f_glBindFramebuffer(GL_FRAMEBUFFER, fbo2);
   f_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, tex2d, 0);
   if (f_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("FAIL 2D framebuffer incomplete\n");
      failures++;
   }
   clear(c2);
   f_glReadPixels(0, 0, FB, FB, GL_RGBA, GL_UNSIGNED_BYTE, px);
   gl_check("2D control clear and readback");
   printf("control, a 2D texture cleared:\n");
   expect("readback", 0, c2, c2);

   /* the volume: a uniform colour a layer, from the CPU */
   f_glActiveTexture(GL_TEXTURE0);
   f_glGenTextures(1, &tex3d);
   f_glBindTexture(GL_TEXTURE_3D, tex3d);
   filter(GL_TEXTURE_3D);
   f_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, FB, FB, LAYERS, 0, GL_RGBA,
                  GL_UNSIGNED_BYTE, NULL);
   for (unsigned k = 0; k < LAYERS; k++) {
      struct rgb c = initial(k);

      for (unsigned i = 0; i < FB * FB; i++) {
         data[4 * i] = c.r;
         data[4 * i + 1] = c.g;
         data[4 * i + 2] = c.b;
         data[4 * i + 3] = 255;
      }
      f_glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, k, FB, FB, 1, GL_RGBA,
                        GL_UNSIGNED_BYTE, data);
   }
   gl_check("volume upload");
   printf("controls, the volume as uploaded:\n");
   for (unsigned k = 0; k < LAYERS; k++)
      read_layer(k, initial(k), initial(k));
   for (unsigned k = 0; k < LAYERS; k++)
      sample_layer(k, initial(k), initial(k));

   /* layer 2 cleared whole, then layer 1's left half */
   f_glBindFramebuffer(GL_FRAMEBUFFER, fbo3);
   f_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex3d, 0, 2);
   clear(c2);
   gl_check("clear of layer 2");
   f_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex3d, 0, 1);
   f_glEnable(GL_SCISSOR_TEST);
   f_glScissor(0, 0, FB / 2, FB);
   clear(c1);
   f_glDisable(GL_SCISSOR_TEST);
   gl_check("scissored clear of layer 1");
   f_glBindFramebuffer(GL_FRAMEBUFFER, 0);

   printf("after the clears (layer 2 whole, layer 1 its left half):\n");
   for (unsigned k = 0; k < LAYERS; k++) {
      struct rgb l, r;

      after(k, c1, c2, &l, &r);
      read_layer(k, l, r);
   }
   for (unsigned k = 0; k < LAYERS; k++) {
      struct rgb l, r;

      after(k, c1, c2, &l, &r);
      sample_layer(k, l, r);
   }
   gl_check("the checks");
   printf("%d check(s) failed\n", failures);
   return failures != 0;
}
