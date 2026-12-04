/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Mipmapped NPOT textures (sgx_program.c npot_levels): the program picks
 * the level and samples it as a texture of its own.
 *  1. every texel of every level of NPOT 2D chains (RGBA8, L8, RGB565,
 *     float luminance: an R32F texture's strided rows), each texel a value
 *     of its own, drawn at its centre with NEAREST_MIPMAP_NEAREST in a
 *     viewport of the level's size;
 *  2. NEAREST_MIPMAP_LINEAR at an explicit LOD (texture2DLodEXT), each level
 *     one colour: a uniform LOD between two levels, then a LOD that changes
 *     across the quad (a varying: the per-quad path), every pixel against
 *     the blend of the two levels its LOD falls between;
 *  3. an NPOT volume (OES_texture_3D), each level one colour, every level
 *     drawn in a viewport of its size;
 *  4. rendering into each level of an NPOT RGBA8 chain (a flat chain:
 *     sgx_tex_flat_chain), a full pass then a half one, so the second reads
 *     the first back; and glGenerateMipmap of a level 0 drawn on the GPU.
 * RGBA8 and the 32-bit formats are a chain the sampler walks; L8 and RGB565
 * pick their level in the program, as volumes do.
 * GLES2; needs SGX_DEBUG=glsl130 (the native integers) on a tree without
 * the ES 3.0 switch, and tex3d for the volume.
 *
 *   sgx_npotmip
 *
 * zig cc -target x86_64-linux-gnu.2.36 -isystem <root>/usr/include -o
 * sgx_npotmip sgx_npotmip.c -lm <libEGL.so.1> <libGLESv2.so.2>
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 128

static PFNGLTEXIMAGE3DOESPROC tex_image_3d;

static unsigned
texel(unsigned x, unsigned y, unsigned l, unsigned c)
{
   switch (c) {
   case 0:
      return (x * 13 + y * 7 + l * 101) & 255;
   case 1:
      return (y * 5 + x * 3 + l * 67 + 17) & 255;
   case 2:
      return (x ^ y << 1 ^ l << 5) & 255;
   default:
      return 255 - ((x + y + l) & 127);
   }
}

static const unsigned char level_col[12][3] = {
   {255, 0, 0},   {0, 255, 0},   {0, 0, 255},     {255, 255, 0},
   {0, 255, 255}, {255, 0, 255}, {255, 255, 255}, {128, 0, 0},
   {0, 128, 0},   {0, 0, 128},   {128, 128, 0},   {0, 128, 128},
};

static GLuint
prog(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum ty[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(ty[i]);
      GLint ok;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char l[1024];
         glGetShaderInfoLog(s, sizeof l, NULL, l);
         printf("compile: %s\n", l);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "a");
   glLinkProgram(p);
   glUseProgram(p);
   glUniform1i(glGetUniformLocation(p, "s"), 0);
   return p;
}

static const char vs2d[] = "attribute vec2 a; varying vec2 uv;\n"
                           "void main(){ uv = a * 0.5 + 0.5;"
                           " gl_Position = vec4(a, 0.0, 1.0); }\n";

static void
draw(int vw, int vh, unsigned char *px)
{
   glViewport(0, 0, vw, vh);
   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLES, 0, 6);
   glReadPixels(0, 0, vw, vh, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static int
near(int a, int b, int tol)
{
   return abs(a - b) <= tol;
}

static unsigned
dim(unsigned n, unsigned l)
{
   return n >> l ? n >> l : 1;
}

static unsigned
levels_of(unsigned w, unsigned h)
{
   unsigned n = 1;

   while (dim(w, n - 1) > 1 || dim(h, n - 1) > 1)
      n++;
   return n;
}

static const struct fmt2d {
   const char *name;
   GLenum format, type;
} fmts2d[] = {
   {"rgba8", GL_RGBA, GL_UNSIGNED_BYTE},
   {"l8", GL_LUMINANCE, GL_UNSIGNED_BYTE},
   {"rgb565", GL_RGB, GL_UNSIGNED_SHORT_5_6_5},
   {"l32f", GL_LUMINANCE, GL_FLOAT},
};

/* the RGBA8 read back of texel (x, y, l) */
static void
expect2d(const struct fmt2d *f, unsigned x, unsigned y, unsigned l,
         unsigned e[4])
{
   unsigned r = texel(x, y, l, 0), g = texel(x, y, l, 1), b = texel(x, y, l, 2),
            a = texel(x, y, l, 3);

   if (f->type == GL_UNSIGNED_SHORT_5_6_5) {
      e[0] = (r >> 3) * 255 / 31;
      e[1] = (g >> 2) * 255 / 63;
      e[2] = (b >> 3) * 255 / 31;
      e[3] = 255;
   } else if (f->format == GL_LUMINANCE) {
      e[0] = e[1] = e[2] = r;
      e[3] = 255;
   } else {
      e[0] = r, e[1] = g, e[2] = b, e[3] = a;
   }
}

static void
upload2d(const struct fmt2d *f, unsigned w, unsigned h, unsigned n)
{
   void *buf = malloc((size_t)w * h * 16);

   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l);

      for (unsigned y = 0; y < lh; y++)
         for (unsigned x = 0; x < lw; x++) {
            size_t i = (size_t)y * lw + x;
            unsigned r = texel(x, y, l, 0), g = texel(x, y, l, 1),
                     b = texel(x, y, l, 2);

            if (f->type == GL_UNSIGNED_SHORT_5_6_5)
               ((uint16_t *)buf)[i] =
                  (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
            else if (f->type == GL_FLOAT)
               ((float *)buf)[i] = r / 255.0f;
            else if (f->format == GL_LUMINANCE)
               ((uint8_t *)buf)[i] = (uint8_t)r;
            else
               for (unsigned c = 0; c < 4; c++)
                  ((uint8_t *)buf)[4 * i + c] = (uint8_t)texel(x, y, l, c);
         }
      glTexImage2D(GL_TEXTURE_2D, l, f->format, lw, lh, 0, f->format, f->type,
                   buf);
   }
   free(buf);
}

static int
check_texels(const struct fmt2d *f, unsigned w, unsigned h)
{
   static unsigned char px[W * W * 4];
   unsigned n = levels_of(w, h);
   int bad = 0, total = 0;
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   upload2d(f, w, h, n);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l);

      draw(lw, lh, px);
      for (unsigned y = 0; y < lh; y++)
         for (unsigned x = 0; x < lw; x++) {
            const unsigned char *o = px + 4 * (y * lw + x);
            unsigned e[4];
            int ok = 1;

            expect2d(f, x, y, l, e);
            for (unsigned c = 0; c < 4; c++)
               ok &= near(o[c], e[c], f->type == GL_UNSIGNED_BYTE ? 0 : 1);
            if (!ok && bad < 4)
               printf("  %s %ux%u level %u (%u, %u): %u %u %u %u, want %u %u"
                      " %u %u\n",
                      f->name, w, h, l, x, y, o[0], o[1], o[2], o[3], e[0],
                      e[1], e[2], e[3]);
            bad += !ok;
            total++;
         }
   }
   glDeleteTextures(1, &t);
   printf("%-7s %3ux%-3u %2u levels, every texel: %6d, %d wrong: %s\n",
          f->name, w, h, n, total, bad, bad ? "FAIL" : "OK");
   return bad != 0;
}

/* a texture of n levels, level l all level_col[l] */
static GLuint
solid2d(unsigned w, unsigned h, unsigned n)
{
   unsigned char *buf = malloc((size_t)w * h * 4);
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l);

      for (unsigned i = 0; i < lw * lh; i++) {
         memcpy(buf + 4 * i, level_col[l], 3);
         buf[4 * i + 3] = 255;
      }
      glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, lw, lh, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, buf);
   }
   free(buf);
   return t;
}

/* the blend NEAREST_MIPMAP_LINEAR gives at LOD lod of n levels */
static void
blend(float lod, unsigned n, float e[3])
{
   float top = (float)(n - 1);

   if (lod > top)
      lod = top;
   if (lod < 0)
      lod = 0;
   unsigned l0 = (unsigned)floorf(lod), l1 = l0 + 1 < n ? l0 + 1 : l0;
   float f = lod - floorf(lod);

   for (unsigned c = 0; c < 3; c++)
      e[c] = level_col[l0][c] * (1 - f) + level_col[l1][c] * f;
}

static int
check_lod_blend(unsigned w, unsigned h)
{
   static unsigned char px[W * W * 4];
   unsigned n = levels_of(w, h);
   GLuint t = solid2d(w, h, n), p;
   int fails = 0;

   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   /* a uniform LOD */
   p = prog(vs2d, "#extension GL_EXT_shader_texture_lod : require\n"
                  "precision mediump float; uniform sampler2D s;"
                  " uniform float lod; varying vec2 uv;\n"
                  "void main(){ gl_FragColor = texture2DLodEXT(s, uv, lod); }\n");
   static const float lods[] = {0.25f, 1.5f, 2.75f, 3.125f};
   for (unsigned k = 0; k < 4; k++) {
      float e[3];
      int bad = 0;

      glUniform1f(glGetUniformLocation(p, "lod"), lods[k]);
      draw(32, 32, px);
      blend(lods[k], n, e);
      for (unsigned i = 0; i < 32 * 32; i++)
         for (unsigned c = 0; c < 3; c++)
            bad += !near(px[4 * i + c], (int)lroundf(e[c]), 2);
      printf("lod %-5.3g %3ux%-3u NEAREST_MIPMAP_LINEAR, uniform LOD: %d of"
             " %d wrong: %s\n",
             lods[k], w, h, bad, 32 * 32 * 3, bad ? "FAIL" : "OK");
      fails += bad != 0;
   }
   glDeleteProgram(p);
   /* a LOD across the target, 0 to n - 1 left to right: quads straddle
    * levels */
   p = prog("attribute vec2 a; varying vec2 uv; varying float lod;"
            " uniform float top;\n"
            "void main(){ uv = a * 0.5 + 0.5; lod = uv.x * top;"
            " gl_Position = vec4(a, 0.0, 1.0); }\n",
            "#extension GL_EXT_shader_texture_lod : require\n"
            "precision highp float; uniform sampler2D s; varying vec2 uv;"
            " varying float lod;\n"
            "void main(){ gl_FragColor = texture2DLodEXT(s, uv, lod); }\n");
   glUniform1f(glGetUniformLocation(p, "top"), (float)(n - 1));
   {
      int bad = 0;

      draw(W, 8, px);
      for (unsigned y = 0; y < 8; y++)
         for (unsigned x = 0; x < W; x++) {
            float e[3];
            int ok = 1;

            blend((x + 0.5f) / W * (n - 1), n, e);
            for (unsigned c = 0; c < 3; c++)
               ok &= near(px[4 * (y * W + x) + c], (int)lroundf(e[c]), 3);
            if (!ok && bad < 4)
               printf("  per-pixel LOD (%u, %u): %u %u %u, want %.0f %.0f %.0f\n",
                      x, y, px[4 * (y * W + x)], px[4 * (y * W + x) + 1],
                      px[4 * (y * W + x) + 2], e[0], e[1], e[2]);
            bad += !ok;
         }
      printf("        %3ux%-3u NEAREST_MIPMAP_LINEAR, a LOD a pixel: %d of %d"
             " wrong: %s\n",
             w, h, bad, W * 8, bad ? "FAIL" : "OK");
      fails += bad != 0;
   }
   glDeleteProgram(p);
   glDeleteTextures(1, &t);
   return fails;
}

static int
check_volume(unsigned w, unsigned h, unsigned d)
{
   static unsigned char px[W * W * 4];
   unsigned n = 1;
   GLuint t, p;
   int bad = 0, total = 0;

   while (dim(w, n - 1) > 1 || dim(h, n - 1) > 1 || dim(d, n - 1) > 1)
      n++;
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_3D_OES, t);
   unsigned char *buf = malloc((size_t)w * h * d * 4);
   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l), ld = dim(d, l);

      for (unsigned i = 0; i < lw * lh * ld; i++) {
         memcpy(buf + 4 * i, level_col[l], 3);
         buf[4 * i + 3] = 255;
      }
      tex_image_3d(GL_TEXTURE_3D_OES, l, GL_RGBA, lw, lh, ld, 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, buf);
   }
   free(buf);
   glTexParameteri(GL_TEXTURE_3D_OES, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_3D_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p = prog(vs2d, "#extension GL_OES_texture_3D : require\n"
                  "precision mediump float; uniform mediump sampler3D s;"
                  " varying vec2 uv;\n"
                  "void main(){ gl_FragColor = texture3D(s, vec3(uv, 0.5)); }\n");
   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l);

      /* (the LOD from x and y: at a level whose w and h are 1 the volume's
       * depth may still be more) */
      if (lw == 1 && lh == 1 && l + 1 < n)
         continue;
      draw(lw, lh, px);
      for (unsigned i = 0; i < lw * lh; i++) {
         int ok = 1;

         for (unsigned c = 0; c < 3; c++)
            ok &= px[4 * i + c] == level_col[l][c];
         if (!ok && bad < 4)
            printf("  volume %ux%ux%u level %u pixel %u: %u %u %u\n", w, h, d,
                   l, i, px[4 * i], px[4 * i + 1], px[4 * i + 2]);
         bad += !ok;
         total++;
      }
   }
   glDeleteProgram(p);
   glDeleteTextures(1, &t);
   printf("volume  %ux%ux%u %u levels: %d pixels, %d wrong: %s\n", w, h, d, n,
          total, bad, bad ? "FAIL" : "OK");
   return bad != 0;
}

/* each level of an NPOT RGBA8 chain drawn into: all of it in a's colour,
 * then its left half in b's in a second render (the right half loaded
 * back), each level read back through the sampler; then level 0 drawn and
 * the rest generated from it */
static int
check_render(unsigned w, unsigned h)
{
   static unsigned char px[W * W * 4];
   unsigned n = levels_of(w, h);
   GLuint t = solid2d(w, h, n), fb, p, draw_p;
   int bad = 0, total = 0, gbad = 0;
   const char *sample_fs = "precision mediump float; uniform sampler2D s;"
                           " varying vec2 uv;\n"
                           "void main(){ gl_FragColor = texture2D(s, uv); }\n";

   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                   GL_NEAREST_MIPMAP_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &fb);
   draw_p = prog("attribute vec2 a;"
                 " void main(){ gl_Position = vec4(a, 0.0, 1.0); }\n",
                 "precision mediump float; uniform vec4 c;\n"
                 "void main(){ gl_FragColor = c; }\n");
   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l);
      const unsigned char *a = level_col[(l + 3) % 12],
                          *b = level_col[(l + 7) % 12];

      glBindFramebuffer(GL_FRAMEBUFFER, fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, t, l);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         printf("  render %ux%u level %u: incomplete framebuffer\n", w, h, l);
         bad++;
         continue;
      }
      glViewport(0, 0, lw, lh);
      glUniform4f(glGetUniformLocation(draw_p, "c"), a[0] / 255.0f,
                  a[1] / 255.0f, a[2] / 255.0f, 1.0f);
      glDrawArrays(GL_TRIANGLES, 0, 6);
      glFinish();
      if (lw > 1) {
         glEnable(GL_SCISSOR_TEST);
         glScissor(0, 0, lw / 2, lh);
         glUniform4f(glGetUniformLocation(draw_p, "c"), b[0] / 255.0f,
                     b[1] / 255.0f, b[2] / 255.0f, 1.0f);
         glDrawArrays(GL_TRIANGLES, 0, 6);
         glDisable(GL_SCISSOR_TEST);
      }
      glFinish();
   }
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p = prog(vs2d, sample_fs);
   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l);
      const unsigned char *a = level_col[(l + 3) % 12],
                          *b = level_col[(l + 7) % 12];

      draw(lw, lh, px);
      for (unsigned y = 0; y < lh; y++)
         for (unsigned x = 0; x < lw; x++) {
            const unsigned char *e = lw > 1 && x < lw / 2 ? b : a;
            const unsigned char *o = px + 4 * (y * lw + x);
            int ok = o[0] == e[0] && o[1] == e[1] && o[2] == e[2];

            if (!ok && bad < 4)
               printf("  render %ux%u level %u (%u, %u): %u %u %u,"
                      " want %u %u %u\n",
                      w, h, l, x, y, o[0], o[1], o[2], e[0], e[1], e[2]);
            bad += !ok;
            total++;
         }
   }
   printf("render  %3ux%-3u %2u levels, drawn into each: %d texels,"
          " %d wrong: %s\n",
          w, h, n, total, bad, bad ? "FAIL" : "OK");
   glDeleteProgram(p);

   glBindFramebuffer(GL_FRAMEBUFFER, fb);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                          t, 0);
   glUseProgram(draw_p);
   glViewport(0, 0, w, h);
   glUniform4f(glGetUniformLocation(draw_p, "c"), 0.0f, 1.0f, 0.0f, 1.0f);
   glDrawArrays(GL_TRIANGLES, 0, 6);
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glGenerateMipmap(GL_TEXTURE_2D);
   p = prog(vs2d, sample_fs);
   for (unsigned l = 0; l < n; l++) {
      unsigned lw = dim(w, l), lh = dim(h, l);

      draw(lw, lh, px);
      for (unsigned i = 0; i < lw * lh; i++)
         gbad += px[4 * i] != 0 || px[4 * i + 1] != 255 || px[4 * i + 2] != 0;
   }
   printf("mipgen  %3ux%-3u %2u levels from a drawn level 0: %d wrong: %s\n",
          w, h, n, gbad, gbad ? "FAIL" : "OK");
   glDeleteProgram(p);
   glDeleteProgram(draw_p);
   glDeleteFramebuffers(1, &fb);
   glDeleteTextures(1, &t);
   return (bad != 0) + (gbad != 0);
}

int
main(void)
{
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8,
                  EGL_NONE};
   EGLint pa[] = {EGL_WIDTH, W, EGL_HEIGHT, W, EGL_NONE};
   EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig c;
   EGLint n;

   if (!eglInitialize(dpy, NULL, NULL)) {
      printf("eglInitialize failed\n");
      return 1;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   eglChooseConfig(dpy, ca, &c, 1, &n);
   EGLSurface s = eglCreatePbufferSurface(dpy, c, pa);
   EGLContext x = eglCreateContext(dpy, c, EGL_NO_CONTEXT, xa);
   if (!eglMakeCurrent(dpy, s, s, x)) {
      printf("no context 0x%x\n", eglGetError());
      return 1;
   }
   const char *ext = (const char *)glGetString(GL_EXTENSIONS);
   int has_float = ext && strstr(ext, "GL_OES_texture_float");
   int has_lod = ext && strstr(ext, "GL_EXT_shader_texture_lod");
   int has_3d = ext && strstr(ext, "GL_OES_texture_3D");

   tex_image_3d =
      (PFNGLTEXIMAGE3DOESPROC)eglGetProcAddress("glTexImage3DOES");
   has_3d = has_3d && tex_image_3d;

   static const float q[] = {-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   glEnableVertexAttribArray(0);

   static const unsigned sizes[][2] = {{63, 29}, {13, 9}, {100, 30},
                                       {5, 7},   {1, 17}, {20, 16}};
   int fails = 0, runs = 0;
   GLuint p = prog(vs2d, "precision mediump float; uniform sampler2D s;"
                         " varying vec2 uv;\n"
                         "void main(){ gl_FragColor = texture2D(s, uv); }\n");

   for (unsigned k = 0; k < sizeof(fmts2d) / sizeof(fmts2d[0]); k++) {
      if (fmts2d[k].type == GL_FLOAT && !has_float) {
         printf("%-7s skipped: no OES_texture_float\n", fmts2d[k].name);
         continue;
      }
      for (unsigned z = 0; z < sizeof(sizes) / sizeof(sizes[0]); z++) {
         glUseProgram(p);
         fails += check_texels(&fmts2d[k], sizes[z][0], sizes[z][1]);
         runs++;
      }
   }
   glDeleteProgram(p);
   if (has_lod) {
      fails += check_lod_blend(63, 29);
      fails += check_lod_blend(100, 30);
      runs += 10;
   } else {
      printf("explicit LOD skipped: no EXT_shader_texture_lod\n");
   }
   fails += check_render(63, 29);
   fails += check_render(13, 9);
   fails += check_render(100, 30);
   runs += 6;
   if (has_3d) {
      fails += check_volume(13, 9, 5);
      fails += check_volume(5, 7, 3);
      fails += check_volume(24, 40, 20);
      runs += 3;
   } else {
      printf("volumes skipped: no OES_texture_3D\n");
   }
   GLenum e = glGetError();
   printf("GL error 0x%x\n", e);
   printf("result: %d of %d failed\n", fails + (e != GL_NO_ERROR), runs);
   return fails || e != GL_NO_ERROR;
}
