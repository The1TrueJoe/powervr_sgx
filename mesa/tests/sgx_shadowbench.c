/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * A shadow map rendered and sampled every frame, the way a game's shadow pass
 * uses a depth texture: the cost of a depth texture a render stores into and
 * the next render samples, and a check of what it samples.
 *
 * Each frame renders a tilted plane into an S x S depth texture (depth only,
 * cleared to 1 first), its depth 0.1 + f % 10 * 0.02 + 0.5 * (0.75 u +
 * 0.25 v) at texel (u, v), then a full-window quad into the 256 x 256 window
 * that samples it at the same (u, v): with shadow2D (LEQUAL against 0.5,
 * white where the plane is at 0.5 or beyond) or, with -p, the depth itself
 * as gray.
 *
 *   sgx_shadowbench [-s seconds] [-z size] [-f 16|24|24s8|32f] [-p] [-l]
 *     -s  timed run length (default 3)
 *     -z  shadow map size (default 512)
 *     -f  depth format (default 16)
 *     -p  sample the depth (sampler2D), not the compare
 *     -l  LINEAR, not NEAREST
 *
 * Before and after the timed run, 20 frames are each read back at 16 x 16
 * points away from the compare's edge.  Prints the frame time and
 * "N of M probes wrong: PASS|FAIL", exit 0 on PASS.
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define W 256

static GLuint caster, lit, u_base;
static GLuint fbo, tex;
static int probes, wrong, size = 512;
static bool plain, linear;

static GLuint
mk_prog(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
      GLint ok;

      glShaderSource(s, 1, i ? &fs : &vs, NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char log[512];

         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         fprintf(stderr, "shader %d did not compile: %s\n", i, log);
         exit(2);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a_pos");
   glLinkProgram(p);
   return p;
}

static double
now(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

/* the plane's depth at (u, v) in frame f */
static float
depth_at(int f, float u, float v)
{
   return 0.1f + (f % 10) * 0.02f + 0.5f * (0.75f * u + 0.25f * v);
}

static void
frame(int f)
{
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glViewport(0, 0, size, size);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   glClear(GL_DEPTH_BUFFER_BIT);
   glUseProgram(caster);
   glUniform1f(u_base, 0.1f + (f % 10) * 0.02f);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glViewport(0, 0, W, W);
   glDisable(GL_DEPTH_TEST);
   glUseProgram(lit);
   glBindTexture(GL_TEXTURE_2D, tex);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* 16 x 16 points of the window, each against the plane under it */
static void
check(int f)
{
   static unsigned char px[W * W * 4];

   glReadPixels(0, 0, W, W, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int j = 0; j < 16; j++)
      for (int i = 0; i < 16; i++) {
         int x = i * 16 + 7, y = j * 16 + 7;
         float u = (x + 0.5f) / W, v = (y + 0.5f) / W;
         float d = depth_at(f, u, v);
         int got = px[(y * W + x) * 4];
         int want;

         if (plain) {
            want = (int)lroundf(d * 255.0f);
         } else {
            /* (not near the edge, where a texel either side may win) */
            if (fabsf(d - 0.5f) < 0.02f)
               continue;
            want = d >= 0.5f ? 255 : 0;
         }
         probes++;
         if (abs(got - want) > 2) {
            if (wrong < 8)
               fprintf(stderr, "frame %d (%d, %d): got %d, want %d\n", f, x,
                       y, got, want);
            wrong++;
         }
      }
}

int
main(int argc, char **argv)
{
   double secs = 3.0;
   const char *fmt = "16";
   int o;

   while ((o = getopt(argc, argv, "s:z:f:pl")) != -1) {
      switch (o) {
      case 's': secs = atof(optarg); break;
      case 'z': size = atoi(optarg); break;
      case 'f': fmt = optarg; break;
      case 'p': plain = true; break;
      case 'l': linear = true; break;
      default:
         fprintf(stderr, "usage: %s [-s secs] [-z size] [-f 16|24|24s8|32f] [-p] [-l]\n",
                 argv[0]);
         return 2;
      }
   }

   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig c;
   EGLint n;

   if (!eglInitialize(d, NULL, NULL)) {
      fprintf(stderr, "no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   static const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                               EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                               EGL_RED_SIZE, 8, EGL_NONE};
   static const EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, W, EGL_NONE};
   static const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1) {
      fprintf(stderr, "no ES3 pbuffer config\n");
      return 2;
   }
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);
   if (!eglMakeCurrent(d, sf, sf, x)) {
      fprintf(stderr, "no ES3 context (%#x)\n", eglGetError());
      return 2;
   }

   caster = mk_prog("#version 300 es\n"
                    "in vec2 a_pos; uniform float u_base;\n"
                    "void main(){ vec2 uv = a_pos * 0.5 + 0.5;\n"
                    "  float d = u_base + 0.5 * (0.75 * uv.x + 0.25 * uv.y);\n"
                    "  gl_Position = vec4(a_pos, 2.0 * d - 1.0, 1.0); }\n",
                    "#version 300 es\nvoid main(){}\n");
   u_base = glGetUniformLocation(caster, "u_base");
   lit = mk_prog("#version 300 es\n"
                 "in vec2 a_pos; out vec2 v_uv;\n"
                 "void main(){ v_uv = a_pos * 0.5 + 0.5;\n"
                 "  gl_Position = vec4(a_pos, 0.0, 1.0); }\n",
                 plain ? "#version 300 es\nprecision highp float;\n"
                         "uniform highp sampler2D s; in vec2 v_uv; out vec4 o;\n"
                         "void main(){ o = vec4(vec3(texture(s, v_uv).r), 1.0); }\n"
                       : "#version 300 es\nprecision highp float;\n"
                         "uniform highp sampler2DShadow s; in vec2 v_uv; out vec4 o;\n"
                         "void main(){ o = vec4(vec3(texture(s, vec3(v_uv, 0.5))), 1.0); }\n");

   GLenum ifmt = GL_DEPTH_COMPONENT16, f = GL_DEPTH_COMPONENT,
          ty = GL_UNSIGNED_SHORT;
   GLenum att = GL_DEPTH_ATTACHMENT;

   if (!strcmp(fmt, "24")) {
      ifmt = GL_DEPTH_COMPONENT24;
      ty = GL_UNSIGNED_INT;
   } else if (!strcmp(fmt, "24s8")) {
      ifmt = GL_DEPTH24_STENCIL8;
      f = GL_DEPTH_STENCIL;
      ty = GL_UNSIGNED_INT_24_8;
      att = GL_DEPTH_STENCIL_ATTACHMENT;
   } else if (!strcmp(fmt, "32f")) {
      ifmt = GL_DEPTH_COMPONENT32F;
      ty = GL_FLOAT;
   }
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, ifmt, size, size, 0, f, ty, NULL);
   GLint filt = linear ? GL_LINEAR : GL_NEAREST;
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   if (!plain) {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE,
                      GL_COMPARE_REF_TO_TEXTURE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
   }
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, att, GL_TEXTURE_2D, tex, 0);
   GLenum none = GL_NONE;
   glDrawBuffers(1, &none);
   glReadBuffer(GL_NONE);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "shadow framebuffer incomplete\n");
      return 2;
   }
   glEnableVertexAttribArray(0);

   for (int i = 0; i < 20; i++) {
      frame(i);
      check(i);
   }
   glFinish();
   int frames = 0;
   double t0 = now(), t;

   do {
      frame(frames++);
      if (!(frames & 15))
         glFlush();
   } while ((t = now() - t0) < secs || frames < 20);
   glFinish();
   t = now() - t0;
   for (int i = 0; i < 20; i++) {
      frame(frames + i);
      check(frames + i);
   }

   GLenum e = glGetError();

   printf("sgx_shadowbench: %dx%d depth%s %s %s, %d frames in %.2f s: %.3f ms a "
          "frame; %d of %d probes wrong, GL error %#x: %s\n",
          size, size, fmt, plain ? "sampled" : "compared",
          linear ? "linear" : "nearest", frames, t, 1e3 * t / frames, wrong,
          probes, e, wrong || e ? "FAIL" : "PASS");
   eglTerminate(d);
   return wrong || e ? 1 : 0;
}
