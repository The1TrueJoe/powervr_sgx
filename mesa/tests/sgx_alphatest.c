/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * The fixed-function alpha test as Wine's Direct3D draws it (issues #692,
 * #693): on a compatibility context wined3d sets glAlphaFunc and enables
 * GL_ALPHA_TEST, with its own GLSL program or none; st makes the test a
 * discard against a uniform reference. Foliage cards rely on it: a pixel
 * that fails must write neither color nor depth.
 *
 * A 64x64 RGBA8 FBO with a 24-bit depth buffer, cleared to black and depth
 * 1. Card: a full-target quad at window depth 0.5, a green texture whose
 * left half has alpha 0 and right half alpha 0.7 (RGBA8) or 1 (DXT1 with
 * punch-through), modulated by a white vertex color. Then a red quad at
 * window depth 0.75, depth test LESS. Every combination of:
 *
 *   path    ff: fixed function, glsl120: a GLSL 1.20 program writing
 *           gl_FragColor, glsl130: GLSL 1.30 writing gl_FragData[0]
 *           (wined3d's form on a compatibility context)
 *   blend   off, or SRC_ALPHA / ONE_MINUS_SRC_ALPHA on the card
 *   test    GEQUAL 0.5: the left half discarded (red), the right the card;
 *           GEQUAL 0.9: on RGBA8 every pixel discarded (red), on DXT1 as
 *           0.5; the reference changes between the two, nothing else
 *   texture rgba8, dxt1
 *
 *   sgx_alphatest
 *
 * GL and EGL through libEGL.so.1 (glvnd) and eglGetProcAddress:
 * cc -I<mesa include> -o sgx_alphatest sgx_alphatest.c -ldl
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EGL_EGL_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GL/gl.h>
#include <GL/glext.h>

#define W 64

static PFNEGLGETPROCADDRESSPROC gpa;

static void *
L(const char *n)
{
   void *p = (void *)gpa(n);
   if (!p) {
      fprintf(stderr, "no %s\n", n);
      exit(2);
   }
   return p;
}
#define G(n) static __typeof__(&n) n##_
#define GET(n) n##_ = L(#n)

G(glClearColor);
G(glClear);
G(glClearDepth);
G(glViewport);
G(glEnable);
G(glDisable);
G(glDepthFunc);
G(glDepthMask);
G(glAlphaFunc);
G(glBlendFunc);
G(glDrawArrays);
G(glReadPixels);
G(glGetString);
G(glGetError);
G(glGenFramebuffers);
G(glBindFramebuffer);
G(glGenRenderbuffers);
G(glBindRenderbuffer);
G(glRenderbufferStorage);
G(glFramebufferRenderbuffer);
G(glCheckFramebufferStatus);
G(glCreateShader);
G(glShaderSource);
G(glCompileShader);
G(glGetShaderiv);
G(glGetShaderInfoLog);
G(glCreateProgram);
G(glAttachShader);
G(glLinkProgram);
G(glGetProgramiv);
G(glUseProgram);
G(glGetUniformLocation);
G(glUniform1i);
G(glGenTextures);
G(glBindTexture);
G(glTexImage2D);
G(glCompressedTexImage2D);
G(glTexParameteri);
G(glTexEnvi);
G(glVertexPointer);
G(glColorPointer);
G(glTexCoordPointer);
G(glEnableClientState);
G(glDisableClientState);

static int failures;

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader_(type);
   GLint ok = 0;
   char log[1024];

   glShaderSource_(s, 1, &src, NULL);
   glCompileShader_(s);
   glGetShaderiv_(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog_(s, sizeof(log), NULL, log);
      fprintf(stderr, "compile: %s\n%s\n", log, src);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram_();
   GLint ok = 0;

   glAttachShader_(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader_(p, shader(GL_FRAGMENT_SHADER, fs));
   glLinkProgram_(p);
   glGetProgramiv_(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      exit(2);
   }
   glUseProgram_(p);
   glUniform1i_(glGetUniformLocation_(p, "t"), 0);
   glUseProgram_(0);
   return p;
}

/* the fixed-function attributes, as wined3d's legacy programs read them;
 * fog and specular as its programs carry them */
static const char *vs120 =
   "#version 120\n"
   "varying vec4 tc0;\n"
   "varying vec4 spec;\n"
   "varying float fogc;\n"
   "void main() {\n"
   "   gl_Position = gl_Vertex;\n"
   "   gl_FrontColor = gl_Color;\n"
   "   tc0 = gl_MultiTexCoord0;\n"
   "   spec = vec4(0.0);\n"
   "   fogc = 1.0;\n"
   "}\n";
static const char *fs120 =
   "#version 120\n"
   "uniform sampler2D t;\n"
   "varying vec4 tc0;\n"
   "varying vec4 spec;\n"
   "varying float fogc;\n"
   "void main() {\n"
   "   vec4 c = texture2D(t, tc0.xy) * gl_Color;\n"
   "   c.rgb += spec.rgb;\n"
   "   c.rgb = mix(vec3(0.5), c.rgb, clamp(fogc, 0.0, 1.0));\n"
   "   gl_FragColor = c;\n"
   "}\n";
static const char *vs130 =
   "#version 130\n"
   "out vec4 tc0;\n"
   "out vec4 diffuse;\n"
   "out vec4 spec;\n"
   "out float fogc;\n"
   "void main() {\n"
   "   gl_Position = gl_Vertex;\n"
   "   diffuse = gl_Color;\n"
   "   tc0 = gl_MultiTexCoord0;\n"
   "   spec = vec4(0.0);\n"
   "   fogc = 1.0;\n"
   "}\n";
static const char *fs130 =
   "#version 130\n"
   "uniform sampler2D t;\n"
   "in vec4 tc0;\n"
   "in vec4 diffuse;\n"
   "in vec4 spec;\n"
   "in float fogc;\n"
   "void main() {\n"
   "   vec4 c = texture(t, tc0.xy) * diffuse;\n"
   "   c.rgb += spec.rgb;\n"
   "   c.rgb = mix(vec3(0.5), c.rgb, clamp(fogc, 0.0, 1.0));\n"
   "   gl_FragData[0] = c;\n"
   "}\n";

static void
quad(float z, int textured, float r, float g, float b)
{
   GLfloat v[] = {-1, -1, z, 1, -1, z, -1, 1, z, 1, 1, z};
   static const GLfloat tc[] = {0, 0, 1, 0, 0, 1, 1, 1};
   GLubyte c[16];

   for (int i = 0; i < 4; i++) {
      c[i * 4 + 0] = r * 255, c[i * 4 + 1] = g * 255, c[i * 4 + 2] = b * 255;
      c[i * 4 + 3] = 255;
   }
   glVertexPointer_(3, GL_FLOAT, 0, v);
   glColorPointer_(4, GL_UNSIGNED_BYTE, 0, c);
   glTexCoordPointer_(2, GL_FLOAT, 0, tc);
   glEnableClientState_(GL_VERTEX_ARRAY);
   glEnableClientState_(GL_COLOR_ARRAY);
   if (textured)
      glEnableClientState_(GL_TEXTURE_COORD_ARRAY);
   else
      glDisableClientState_(GL_TEXTURE_COORD_ARRAY);
   glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4);
}

int
main(void)
{
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   if (!egl) {
      fprintf(stderr, "%s\n", dlerror());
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

   EGLDisplay dpy = getdisplay(EGL_DEFAULT_DISPLAY);
   if (!initialize(dpy, NULL, NULL)) {
      fprintf(stderr, "eglInitialize\n");
      return 2;
   }
   bindapi(EGL_OPENGL_API);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                  EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!chooseconfig(dpy, ca, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no config\n");
      return 2;
   }
   EGLint sa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   EGLSurface s = createpbuffer(dpy, cfg, sa);
   EGLContext c = createcontext(dpy, cfg, EGL_NO_CONTEXT, NULL);
   if (!s || !c || !makecurrent(dpy, s, s, c)) {
      fprintf(stderr, "context\n");
      return 2;
   }
   GET(glClearColor);
   GET(glClear);
   GET(glClearDepth);
   GET(glViewport);
   GET(glEnable);
   GET(glDisable);
   GET(glDepthFunc);
   GET(glDepthMask);
   GET(glAlphaFunc);
   GET(glBlendFunc);
   GET(glDrawArrays);
   GET(glReadPixels);
   GET(glGetString);
   GET(glGetError);
   GET(glGenFramebuffers);
   GET(glBindFramebuffer);
   GET(glGenRenderbuffers);
   GET(glBindRenderbuffer);
   GET(glRenderbufferStorage);
   GET(glFramebufferRenderbuffer);
   GET(glCheckFramebufferStatus);
   GET(glCreateShader);
   GET(glShaderSource);
   GET(glCompileShader);
   GET(glGetShaderiv);
   GET(glGetShaderInfoLog);
   GET(glCreateProgram);
   GET(glAttachShader);
   GET(glLinkProgram);
   GET(glGetProgramiv);
   GET(glUseProgram);
   GET(glGetUniformLocation);
   GET(glUniform1i);
   GET(glGenTextures);
   GET(glBindTexture);
   GET(glTexImage2D);
   GET(glCompressedTexImage2D);
   GET(glTexParameteri);
   GET(glTexEnvi);
   GET(glVertexPointer);
   GET(glColorPointer);
   GET(glTexCoordPointer);
   GET(glEnableClientState);
   GET(glDisableClientState);

   setvbuf(stdout, NULL, _IONBF, 0);
   printf("renderer: %s\n", glGetString_(GL_RENDERER));

   GLuint fb, rb[2], tex[2], prog[3];
   glGenFramebuffers_(1, &fb);
   glBindFramebuffer_(GL_FRAMEBUFFER, fb);
   glGenRenderbuffers_(2, rb);
   glBindRenderbuffer_(GL_RENDERBUFFER, rb[0]);
   glRenderbufferStorage_(GL_RENDERBUFFER, GL_RGBA8, W, W);
   glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_RENDERBUFFER, rb[0]);
   glBindRenderbuffer_(GL_RENDERBUFFER, rb[1]);
   glRenderbufferStorage_(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, W);
   glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                              GL_RENDERBUFFER, rb[1]);
   if (glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("FAIL framebuffer incomplete\n");
      return 1;
   }

   /* RGBA8, W x 1: green, alpha 0 on the left, 0.7 on the right */
   unsigned char texels[W * 4];
   for (int x = 0; x < W; x++) {
      texels[x * 4 + 0] = 0;
      texels[x * 4 + 1] = 255;
      texels[x * 4 + 2] = 0;
      texels[x * 4 + 3] = x < W / 2 ? 0 : 178;
   }
   glGenTextures_(2, tex);
   glBindTexture_(GL_TEXTURE_2D, tex[0]);
   glTexImage2D_(GL_TEXTURE_2D, 0, GL_RGBA8, W, 1, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, texels);
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

   /* DXT1, W x 4, mipmapped: left-half blocks 3-color mode, every index 3
    * (transparent black), right-half blocks opaque green */
   unsigned char blocks[(W / 4) * 8];
   glBindTexture_(GL_TEXTURE_2D, tex[1]);
   for (int l = 0, w = W; w >= 1; l++, w /= 2) {
      int nb = (w + 3) / 4;

      for (int b = 0; b < nb; b++) {
         unsigned char *k = blocks + b * 8;
         int left = (b * 4 + 2) * (W / w) < W / 2;

         k[0] = left ? 0x00 : 0xe0, k[1] = left ? 0x00 : 0x07;
         k[2] = left ? 0xe0 : 0x00, k[3] = left ? 0x07 : 0x00;
         memset(k + 4, left ? 0xff : 0x00, 4);
      }
      glCompressedTexImage2D_(GL_TEXTURE_2D, l,
                              GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, w,
                              l < 2 ? 4 >> l : 1, 0, nb * 8, blocks);
   }
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    GL_LINEAR_MIPMAP_LINEAR);
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   if (glGetError_() != GL_NO_ERROR) {
      printf("FAIL texture setup: GL error\n");
      failures++;
   }
   glTexEnvi_(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

   prog[0] = 0;
   prog[1] = program(vs120, fs120);
   prog[2] = program(vs130, fs130);
   static const char *paths[] = {"ff", "glsl120", "glsl130"};
   static const float refs[] = {0.5f, 0.9f};

   glViewport_(0, 0, W, W);
   for (int t = 0; t < 2; t++) {
      for (int p = 0; p < 3; p++) {
         for (int blend = 0; blend < 2; blend++) {
            for (int r = 0; r < 2; r++) {
               static unsigned char px[W * W * 4];
               char detail[160] = "";
               int bad = 0;
               /* every pixel discarded: RGBA8 at 0.9 */
               int all = t == 0 && r == 1;

               glClearColor_(0, 0, 0, 1);
               glClearDepth_(1.0);
               glDepthMask_(GL_TRUE);
               glClear_(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
               glEnable_(GL_DEPTH_TEST);
               glDepthFunc_(GL_LESS);

               glBindTexture_(GL_TEXTURE_2D, tex[t]);
               glUseProgram_(prog[p]);
               if (!p)
                  glEnable_(GL_TEXTURE_2D);
               glEnable_(GL_ALPHA_TEST);
               glAlphaFunc_(GL_GEQUAL, refs[r]);
               if (blend) {
                  glEnable_(GL_BLEND);
                  glBlendFunc_(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
               }
               quad(0.0f, 1, 1, 1, 1); /* window depth 0.5 */
               glDisable_(GL_BLEND);
               glDisable_(GL_ALPHA_TEST);
               glDisable_(GL_TEXTURE_2D);
               glUseProgram_(0);
               quad(0.5f, 0, 1, 0, 0); /* window depth 0.75, red */

               glReadPixels_(0, 0, W, W, GL_RGBA, GL_UNSIGNED_BYTE, px);
               for (int y = 2; y < W - 2 && !bad; y += 4) {
                  for (int x = 2; x < W - 2; x += 4) {
                     const unsigned char *c = px + (y * W + x) * 4;
                     int red = all || x < W / 2;
                     int ok = red ? c[0] > 240 && c[1] < 16 && c[2] < 16
                                  : c[0] < 16 && c[1] > 150 && c[2] < 16;

                     if (!ok && (x < W / 2 - 3 || x > W / 2 + 2)) {
                        snprintf(detail, sizeof(detail),
                                 ": (%d,%d) = %u,%u,%u, expected %s", x, y,
                                 c[0], c[1], c[2], red ? "red" : "green");
                        bad = 1;
                        break;
                     }
                  }
               }
               printf("%s %s %s blend=%s GEQUAL %.1f%s\n",
                      bad ? "FAIL" : "PASS", t ? "dxt1" : "rgba8", paths[p],
                      blend ? "on" : "off", refs[r], detail);
               failures += bad;
            }
         }
      }
   }
   GLenum e = glGetError_();
   if (e) {
      printf("FAIL glGetError %#x\n", e);
      failures++;
   }
   printf("%s: %d failure%s\n", failures ? "FAIL" : "PASS", failures,
          failures == 1 ? "" : "s");
   return failures ? 1 : 0;
}
