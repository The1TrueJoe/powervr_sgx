/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Alpha-tested cards that write depth (issues #692, #693): games draw
 * foliage as quads whose texture has alpha 0 around the leaves, with an
 * alpha test (a discard in the fragment program) and depth writes on, and
 * often blending too. A discarded pixel must write neither color nor depth,
 * or the card hides what is drawn behind it later (a sky drawn last shows
 * the clear color: black cards; buildings drawn later go missing).
 *
 * A 64x64 RGBA target with a depth buffer, cleared to black and depth 1.
 * Card: a full-screen quad at window depth 0.5, green, whose left half is
 * discarded. Then a red quad at window depth 0.75, depth test LESS: the left
 * half must be red (the card wrote nothing there), the right half the card's
 * green. Every combination of:
 *
 *   blend   off, or SRC_ALPHA / ONE_MINUS_SRC_ALPHA on the card
 *   kill    tex: alpha < 0.5 of an RGBA texture sampled at the varying
 *           (alpha 0 in the left half: wined3d's alpha test),
 *           ref: a < ref.x || a >= ref.y with ref a uniform (librw's),
 *           u: the varying itself, no texture
 *   target  the pbuffer (24-bit depth), an FBO with a 16-bit depth buffer
 *
 *   sgx_alphacards
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define W 64

static int failures;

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
      fprintf(stderr, "compile: %s\n%s\n", log, src);
      exit(2);
   }
   return s;
}

static GLuint
program(const char *fs)
{
   static const char *vs = "attribute vec2 p;\n"
                           "uniform float z;\n"
                           "varying vec2 uv;\n"
                           "void main() {\n"
                           "   uv = p * 0.5 + 0.5;\n"
                           "   gl_Position = vec4(p, z, 1.0);\n"
                           "}\n";
   GLuint p = glCreateProgram();
   GLint ok = 0;

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "p");
   glLinkProgram(p);
   glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      fprintf(stderr, "link failed\n");
      exit(2);
   }
   return p;
}

static void
quad(GLuint prog, float z)
{
   static const float v[] = {-1, -1, 1, -1, -1, 1, 1, 1};

   glUseProgram(prog);
   glUniform1f(glGetUniformLocation(prog, "z"), z);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static const char *kills[] = {"tex", "ref", "u"};
static const char *fss[] = {
   "precision mediump float;\n"
   "uniform sampler2D t;\n"
   "varying vec2 uv;\n"
   "void main() {\n"
   "   vec4 c = texture2D(t, uv);\n"
   "   if (c.a < 0.5) discard;\n"
   "   gl_FragColor = c;\n"
   "}\n",
   "precision mediump float;\n"
   "uniform sampler2D t;\n"
   "uniform vec4 ref;\n"
   "varying vec2 uv;\n"
   "void main() {\n"
   "   vec4 c = texture2D(t, uv);\n"
   "   if (c.a < ref.x || c.a >= ref.y) discard;\n"
   "   gl_FragColor = c;\n"
   "}\n",
   "precision mediump float;\n"
   "varying vec2 uv;\n"
   "void main() {\n"
   "   if (uv.x < 0.5) discard;\n"
   "   gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0);\n"
   "}\n",
};

static void
run(const char *target, GLuint *progs, GLuint red)
{
   for (int blend = 0; blend < 2; blend++) {
      for (int k = 0; k < 3; k++) {
         unsigned char px[W * W * 4];
         char name[96], detail[160] = "";
         int bad = 0;

         glClearColor(0, 0, 0, 0);
         glClearDepthf(1.0f);
         glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
         glEnable(GL_DEPTH_TEST);
         glDepthFunc(GL_LESS);
         glDepthMask(GL_TRUE);
         if (blend) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
         }
         if (k == 1) {
            glUseProgram(progs[k]);
            glUniform4f(glGetUniformLocation(progs[k], "ref"), 0.5f, 1000.0f,
                        0, 0);
         }
         quad(progs[k], 0.0f); /* window depth 0.5 */
         glDisable(GL_BLEND);
         quad(red, 0.5f); /* window depth 0.75 */
         glReadPixels(0, 0, W, W, GL_RGBA, GL_UNSIGNED_BYTE, px);
         for (int y = 2; y < W - 2 && !bad; y += 4) {
            for (int x = 2; x < W - 2; x += 4) {
               const unsigned char *c = px + (y * W + x) * 4;
               int left = x < W / 2;
               /* left: red; right: the card's green */
               int ok = left ? c[0] > 240 && c[1] < 16 && c[2] < 16
                             : c[0] < 16 && c[1] > 240 && c[2] < 16;

               if (!ok && (x < W / 2 - 3 || x > W / 2 + 2)) {
                  snprintf(detail, sizeof(detail),
                           "(%d,%d) = %u,%u,%u, expected %s", x, y, c[0],
                           c[1], c[2], left ? "red" : "green");
                  bad = 1;
                  break;
               }
            }
         }
         snprintf(name, sizeof(name), "%s blend=%s kill=%s", target,
                  blend ? "on" : "off", kills[k]);
         printf("%s %s%s%s\n", bad ? "FAIL" : "PASS", name,
                bad ? ": " : "", detail);
         failures += bad;
      }
   }
}

int
main(void)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                  EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                  EGL_DEPTH_SIZE, 24, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, W, EGL_HEIGHT, W, EGL_NONE};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n = 0;
   EGLSurface surf;
   EGLContext ctx;
   GLuint progs[3], red, tex, fbo, rb[2];
   unsigned char texels[W * 4];

   setvbuf(stdout, NULL, _IONBF, 0);
   if (!eglInitialize(dpy, NULL, NULL) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || n < 1) {
      printf("no GLES2 pbuffer config with depth\n");
      return 2;
   }
   surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      printf("context failed: %#x\n", eglGetError());
      return 2;
   }

   /* a W x 1 texture: left half green with alpha 0, right half opaque green */
   for (int x = 0; x < W; x++) {
      texels[x * 4 + 0] = 0;
      texels[x * 4 + 1] = 255;
      texels[x * 4 + 2] = 0;
      texels[x * 4 + 3] = x < W / 2 ? 0 : 255;
   }
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                texels);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

   for (int k = 0; k < 3; k++)
      progs[k] = program(fss[k]);
   red = program("precision mediump float;\n"
                 "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n");
   glViewport(0, 0, W, W);

   run("pbuffer", progs, red);

   glGenFramebuffers(1, &fbo);
   glGenRenderbuffers(2, rb);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA4, W, W);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, W, W);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_RENDERBUFFER, rb[0]);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                             GL_RENDERBUFFER, rb[1]);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("FAIL fbo: incomplete\n");
      failures++;
   } else {
      run("fbo-d16", progs, red);
   }

   printf("%s: %d failed\n", failures ? "FAIL" : "PASS", failures);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return failures ? 1 : 0;
}
