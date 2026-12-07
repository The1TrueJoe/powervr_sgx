/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * texture2DProj with a LOD bias: the sample is dependent (the hardware's
 * projected read, the PDS's, has no bias), and a dependent sample's implicit
 * LOD comes from the quad's coordinate registers, which is not the LOD of a
 * value the program computed: the whole quad took the chain's last level.
 * dEQP-GLES2 functional.shaders.texture_functions.fragment.
 * texture2dproj_vec4_bias failed that way (two extreme colours, the
 * coarsest level).
 *
 * The LOD of a projected coordinate is the divided one's (GL 2.0 §3.8.11:
 * the derivatives are of s/q, t/q), so the divide has to happen in the
 * program and the sample take the divided coordinate with explicit
 * gradients - what lower_dep_lod does for every other implicit-LOD sample.
 *
 *   sgx_projbias   exit 0 when every row samples level 0
 *
 * The texture has five levels and each its own colour (level 0 red, 1 blue,
 * 2 green, 3 white, 4 yellow), so the sampled colour names the level: a
 * quad over the whole face with a derivative of one texel per pixel gives
 * LOD log2(16/64) = -2 at the outer level, i.e. level 0, whatever the w.
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_projbias sgx_projbias.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define SZ 64

static const char *vs = "attribute vec4 a_pos; attribute vec4 a_uv;"
                        "varying highp vec4 v_uv;"
                        "void main(){ gl_Position = a_pos; v_uv = a_uv; }";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   return s;
}

static GLuint
program(const char *fs)
{
   GLuint p = glCreateProgram();

   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "a_pos");
   glBindAttribLocation(p, 1, "a_uv");
   glLinkProgram(p);
   return p;
}

/* level 0 red, 1 blue, 2 green, 3 white, 4 yellow */
static GLuint
texture(void)
{
   static unsigned char lvl[16 * 16 * 4];
   static const unsigned char cols[5][4] = {{255, 0, 0, 255},
                                            {0, 0, 255, 255},
                                            {0, 255, 0, 255},
                                            {255, 255, 255, 255},
                                            {255, 255, 0, 255}};
   GLuint t;
   int side = 16;

   glGenTextures(1, &t);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, t);
   for (int l = 0; l < 5; l++) {
      for (int i = 0; i < side * side; i++) {
         lvl[4 * i] = cols[l][0];
         lvl[4 * i + 1] = cols[l][1];
         lvl[4 * i + 2] = cols[l][2];
         lvl[4 * i + 3] = cols[l][3];
      }
      glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, side, side, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, lvl);
      side = side > 1 ? side / 2 : 1;
   }
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   return t;
}

/* one row: the quad's uv (the projector is w) and the fragment shader */
static int
row(GLuint prog, const char *what, float sx, float sy, float w, float bias,
    const char *want)
{
   /* the quad covers the whole face: uv in [0,1] after the divide */
   const float pos[24] = {-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1,
                          1,  -1, 0, 1, 1, 1,  0, 1, -1, 1, 0, 1};
   float uv[24];
   unsigned char px[4];
   GLint ub = glGetUniformLocation(prog, "u_bias");

   /* attribute i: (x*sx, y*sy, 0, w) */
   for (int v = 0; v < 6; v++) {
      const float *p = pos + 4 * v;
      uv[4 * v] = (p[0] + 1.0f) * 0.5f * sx;
      uv[4 * v + 1] = (p[1] + 1.0f) * 0.5f * sy;
      uv[4 * v + 2] = 0.0f;
      uv[4 * v + 3] = w;
   }
   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "s"), 0);
   glUniform1f(ub, bias);
   glClearColor(0.25f, 0.25f, 0.25f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, pos);
   glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, uv);
   glDrawArrays(GL_TRIANGLES, 0, 6);
   glFinish();
   {
      /* every pixel of the 16x16 viewport, not the middle one: the wrong
       * LOD shows in part of the quad (the level the sample took is the
       * chain's last, a different colour) */
      static unsigned char all[16 * 16 * 4];
      int bad = 0;

      glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, all);
      for (int i = 0; i < 16 * 16; i++) {
         const unsigned char *p = all + 4 * i;

         if (!strcmp(want, "red"))
            bad += !(p[0] > 200 && p[2] < 60);
         else if (!strcmp(want, "blue"))
            bad += !(p[2] > 200 && p[0] < 60);
      }
      memcpy(px, all + 4 * (8 * 16 + 8), 4);
      printf("  %-46s -> %3d %3d %3d (want %-5s) %d bad px %s\n", what, px[0],
             px[1], px[2], want, bad, bad ? "MISMATCH" : "ok");
      return bad ? 1 : 0;
   }
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   static const char *fs_proj4 =
      "precision mediump float; varying highp vec4 v_uv;"
      "uniform sampler2D s; uniform float u_bias;"
      "void main(){ gl_FragColor = texture2DProj(s, v_uv, u_bias); }";
   static const char *fs_proj3 =
      "precision mediump float; varying highp vec4 v_uv;"
      "uniform sampler2D s; uniform float u_bias;"
      "void main(){ gl_FragColor = texture2DProj(s, v_uv.xyz, u_bias); }";
   static const char *fs_2d =
      "precision mediump float; varying highp vec4 v_uv;"
      "uniform sampler2D s; uniform float u_bias;"
      "void main(){ gl_FragColor = texture2D(s, v_uv.xy, u_bias); }";
   GLuint p4, p3, p2;
   int fails = 0;

   if (!eglInitialize(d, &major, &minor)) {
      printf("no EGL\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                  EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                  EGL_NONE};
   EGLConfig c;

   if (!eglChooseConfig(d, ca, &c, 1, &n) || n < 1)
      return 2;
   EGLint pa[] = {EGL_WIDTH, SZ, EGL_HEIGHT, SZ, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLSurface sf = eglCreatePbufferSurface(d, c, pa);
   EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, xa);

   if (!eglMakeCurrent(d, sf, sf, x)) {
      printf("no context (%#x)\n", eglGetError());
      return 2;
   }
   /* a 16x16 viewport: the quad's derivative is one texel per pixel, LOD 0,
    * so the level the bug took (the chain's last) is a different colour */
   glViewport(0, 0, 16, 16);
   glDisable(GL_DEPTH_TEST);
   texture();
   p4 = program(fs_proj4);
   p3 = program(fs_proj3);
   p2 = program(fs_2d);

   fails += row(p2, "texture2D(uv, 0.0), the control", 1, 1, 1, 0.0f, "red");
   fails += row(p4, "texture2DProj(vec4(uv,0,1), 0.0)", 1, 1, 1, 0.0f, "red");
   fails += row(p4, "texture2DProj(vec4(2uv,0,2), 0.0) (same LOD)", 2, 2, 2,
                0.0f, "red");
   fails += row(p3, "texture2DProj(vec3(uv,1), 0.0)", 1, 1, 1, 0.0f, "red");
   fails += row(p4, "texture2DProj(vec4(uv,0,1), -1.0)", 1, 1, 1, -1.0f, "red");
   printf("sgx_projbias: %d failed\n", fails);
   return fails ? 1 : 0;
}
