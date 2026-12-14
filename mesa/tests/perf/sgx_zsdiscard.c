/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_zsdiscard: what a depth buffer nobody uses costs a frame, and what
 * discarding it saves (#309).  Each frame clears the colour of a W x H FBO
 * and draws one quad with the depth test off, then reads a pixel back (the
 * frame's render, waited for).  The FBO has a depth renderbuffer unless the
 * mode says otherwise:
 *
 *   keep     depth attached, never used: loaded and stored every render
 *   discard  the same, discarded after the quad (glDiscardFramebufferEXT, or
 *            glInvalidateFramebuffer on ES 3.0), as a swap discards a
 *            window's depth
 *   clear    the same, depth cleared every frame
 *   none     no depth buffer
 *   check    correctness: depth drawn, the FBO left and come back to, a quad
 *            behind it tested against it; then discarded and drawn into
 *            again, so what is drawn after a discard is kept
 *
 *   sgx_zsdiscard [-s SECONDS] [-w W] [-h H] [-3] MODE...
 *
 *   -3  an ES 3.0 context and glInvalidateFramebuffer
 *
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_zsdiscard
 * sgx_zsdiscard.c -lEGL -lGLESv2
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

typedef void (*discard_fn)(GLenum, GLsizei, const GLenum *);

static const char *vs = "attribute vec3 p; void main() { gl_Position = vec4(p, 1.0); }\n";
static const char *fs = "precision mediump float; uniform vec4 c;\n"
                        "void main() { gl_FragColor = c; }\n";
static discard_fn discard;
static GLint loc_c;

static double
now(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static void
quad(float z, float r, float g, float b)
{
   const GLfloat v[] = {-0.5f, -0.5f, z, 0.5f, -0.5f, z, -0.5f, 0.5f, z, 0.5f, 0.5f, z};

   glUniform4f(loc_c, r, g, b, 1.0f);
   glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, v);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static GLuint
fbo(int w, int h, int depth)
{
   GLuint f, rb[2];

   glGenFramebuffers(1, &f);
   glGenRenderbuffers(2, rb);
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_RGB565, w, h);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
   if (depth) {
      glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
      glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
   }
   return f;
}

static void
discard_depth(void)
{
   static const GLenum att = GL_DEPTH_ATTACHMENT;

   discard(GL_FRAMEBUFFER, 1, &att);
}

/* the centre pixel's red */
static int
red(int w, int h)
{
   unsigned char px[4];

   glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   return px[0];
}

/* bind an FBO and draw to all of it: the pbuffer's viewport is 16x16 */
static void
use_fbo(GLuint f, int w, int h)
{
   glBindFramebuffer(GL_FRAMEBUFFER, f);
   glViewport(0, 0, w, h);
}

/* 0 on success */
static int
check(int w, int h)
{
   GLuint a = fbo(w, h, 1), other = fbo(64, 64, 0);
   int bad = 0, r;

   /* depth at z 0 (0.5 in the buffer), kept across a switch to another FBO */
   use_fbo(a, w, h);
   glClearColor(0, 0, 0, 1);
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   quad(0.0f, 0, 1, 0);
   use_fbo(other, 64, 64);
   glClear(GL_COLOR_BUFFER_BIT);
   quad(0.0f, 0, 0, 1);
   red(64, 64);
   use_fbo(a, w, h);
   quad(0.5f, 1, 0, 0); /* behind: must fail */
   r = red(w, h);
   printf("check kept depth: red %d (want 0)\n", r);
   bad |= r != 0;

   /* a render that loads nothing (it starts with a depth clear), discarded,
    * then drawn into again: what was drawn after the discard is stored.  Were
    * the store dropped, the next render would load the 0.5 stored above */
   glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   quad(0.0f, 0, 1, 0);
   discard_depth();
   quad(-0.5f, 0, 1, 0); /* depth now 0.25 */
   use_fbo(other, 64, 64);
   quad(0.0f, 0, 0, 1);
   red(64, 64);
   use_fbo(a, w, h);
   quad(-0.25f, 1, 0, 0); /* 0.375 behind 0.25: must fail */
   r = red(w, h);
   printf("check depth drawn after a discard: red %d (want 0)\n", r);
   bad |= r != 0;

   /* discarded last: undefined after, so any result is right; 255 says the
    * next render loaded nothing and started at 1.0 */
   discard_depth();
   use_fbo(other, 64, 64);
   quad(0.0f, 0, 0, 1);
   red(64, 64);
   use_fbo(a, w, h);
   glClear(GL_COLOR_BUFFER_BIT); /* colour only */
   quad(0.9f, 1, 0, 0);
   r = red(w, h);
   printf("check depth after a discard: red %d (undefined; 255: not loaded)\n", r);
   glDisable(GL_DEPTH_TEST);
   printf("check: %s, GL error %#x\n", bad ? "FAIL" : "PASS", glGetError());
   return bad;
}

int
main(int argc, char **argv)
{
   double secs = 5;
   int w = 800, h = 480, es3 = 0, o, rc = 0;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint nc = 0;
   EGLConfig cfg;
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_NONE};
   EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};

   while ((o = getopt(argc, argv, "s:w:h:3")) != -1) {
      switch (o) {
      case 's': secs = atof(optarg); break;
      case 'w': w = atoi(optarg); break;
      case 'h': h = atoi(optarg); break;
      case '3': es3 = 1; break;
      default:
         fprintf(stderr, "sgx_zsdiscard [-s SECONDS] [-w W] [-h H] [-3] "
                         "keep|discard|clear|none|check...\n");
         return 2;
      }
   }
   if (es3)
      ctx_attr[1] = 3;
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      printf("no EGL config: %#x\n", eglGetError());
      return 2;
   }
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      printf("no context: %#x\n", eglGetError());
      return 2;
   }
   discard = (discard_fn)eglGetProcAddress(es3 ? "glInvalidateFramebuffer"
                                               : "glDiscardFramebufferEXT");
   if (!discard || (!es3 && !strstr((const char *)glGetString(GL_EXTENSIONS),
                                    "GL_EXT_discard_framebuffer"))) {
      printf("no %s\n", es3 ? "glInvalidateFramebuffer" : "EXT_discard_framebuffer");
      return 2;
   }

   GLuint p = glCreateProgram(), s;

   s = glCreateShader(GL_VERTEX_SHADER);
   glShaderSource(s, 1, &vs, NULL);
   glCompileShader(s);
   glAttachShader(p, s);
   s = glCreateShader(GL_FRAGMENT_SHADER);
   glShaderSource(s, 1, &fs, NULL);
   glCompileShader(s);
   glAttachShader(p, s);
   glBindAttribLocation(p, 0, "p");
   glLinkProgram(p);
   glUseProgram(p);
   loc_c = glGetUniformLocation(p, "c");
   glEnableVertexAttribArray(0);

   for (int m = optind; m < argc; m++) {
      const char *mode = argv[m];
      int depth = strcmp(mode, "none") != 0;
      long frames = 0;
      double t0, t1;

      if (!strcmp(mode, "check")) {
         rc |= check(w, h);
         continue;
      }
      glBindFramebuffer(GL_FRAMEBUFFER, fbo(w, h, depth));
      glViewport(0, 0, w, h);
      glDisable(GL_DEPTH_TEST);
      glClearColor(0.2f, 0.3f, 0.4f, 1.0f);
      red(w, h);
      t0 = now();
      do {
         glClear(GL_COLOR_BUFFER_BIT |
                 (!strcmp(mode, "clear") ? GL_DEPTH_BUFFER_BIT : 0));
         quad(0.0f, (frames & 255) / 255.0f, 0.5f, 0.5f);
         if (!strcmp(mode, "discard"))
            discard_depth();
         red(w, h);
         frames++;
      } while (now() - t0 < secs);
      t1 = now();
      printf("sgx_zsdiscard %s %dx%d%s: %ld frames, %.1f fps, %.3f ms a frame; GL error %#x\n",
             mode, w, h, es3 ? " (ES 3.0)" : "", frames, frames / (t1 - t0),
             (t1 - t0) * 1e3 / frames, glGetError());
   }
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return rc;
}
