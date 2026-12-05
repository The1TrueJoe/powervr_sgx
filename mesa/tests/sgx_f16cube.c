/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * A 16x16 RGBA16F (GL_OES_texture_half_float) cube with five levels and an
 * 8x8 one with four: every face must sample its own texels at every level.
 *
 * The float formats are stored planar, an R32 chain a channel; a cube is a
 * "planar cube", each plane a whole cube of R32 chains (sgx_tex_plane_stride
 * in mesa/src/gallium/drivers/sgx/sgx_texture.c).  Face f level l of the
 * 16x16 cube holds (8f + l + 1) / 64 (its chain 0x554 puts the faces on
 * 0x800); the 8x8 one (8f + l + 1) / 128, its 0x154 chain packed face after
 * face on align(chain, 4) (docs/TEX.md section 8).
 *
 *   SGX_DEBUG=glsl130 sgx_f16cube   exit 0 when every face and level reads
 *                                   its own value
 *
 * The last part asks for a LINEAR filter on a 4x4 cube of a value a texel:
 * the bilinear mix of the four texels around the sampled point (halfway
 * between two, at the corner of four), and a tap at a face's edge, which
 * lands in the face beside it (seamless filtering, as this driver does:
 * lower_srgb_filter / lower_plane_filter take the four taps in the shader
 * as directions, the TPU not filtering the F32 words).
 *
 * zig cc -target x86-linux-gnu.2.36 -isystem <root>/usr/include \
 *   -o sgx_f16cube sgx_f16cube.c \
 *   <root>/usr/lib/i386-linux-gnu/libEGL.so.1 \
 *   <root>/usr/lib/i386-linux-gnu/libGLESv2.so.2
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_HALF_FLOAT_OES
#define GL_HALF_FLOAT_OES 0x8D61
#endif

#define SZ 64

static const float quad[16] = {-1, -1, 0, 1, 1, -1, 0, 1,
                               -1, 1,  0, 1, 1, 1,  0, 1};

static const char *vs =
   "attribute vec4 a; uniform vec3 n, u, v; varying vec3 d;"
   /* 0.9: the quad's corners stay inside the face (at 1.0 they are 45 degree
    * directions, where the major axis is a tie and the sampler may pick a
    * neighbour) */
   "void main(){ d = n + 0.9 * (u * a.x + v * a.y); gl_Position = a; }";
static const char *fs = "precision highp float; uniform samplerCube s;"
                        "varying vec3 d;"
                        "void main(){ gl_FragColor = textureCube(s, d); }";
/* (the LINEAR probe: a direction a draw, so the LOD the derivatives give is
 * the level 0 the 4x4 cube has) */
static const char *fs_dir = "precision highp float; uniform samplerCube s;"
                            "uniform vec3 dir;"
                            "void main(){ gl_FragColor = textureCube(s, dir); }";
/* the mip probe: k scales the direction's (or the uv's) footprint, so the
 * derivatives give log2(k) over the LOD a texel-wide footprint has; a 1x1
 * viewport samples the face's (or the texture's) centre */
static const char *vs_mip =
   "attribute vec4 a; uniform vec3 n, u, v; uniform float k; varying vec3 d;"
   "void main(){ d = n + k * (u * a.x + v * a.y); gl_Position = a; }";
static const char *fs_mip = "precision highp float; uniform samplerCube s;"
                            "varying vec3 d;"
                            "void main(){ gl_FragColor = textureCube(s, d); }";
static const char *vs_mip2 =
   "attribute vec4 a; uniform vec2 u, v; uniform float k; varying vec2 uv;"
   "void main(){ uv = vec2(0.5) + k * (u * a.x + v * a.y);"
   "gl_Position = a; }";
static const char *fs_mip2 = "precision highp float; uniform sampler2D s;"
                             "varying vec2 uv;"
                             "void main(){ gl_FragColor = texture2D(s, uv); }";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   GLint ok = 0;

   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];

      glGetShaderInfoLog(s, sizeof log, NULL, log);
      printf("compile: %s\n", log);
   }
   return s;
}

/* k / 2^d (0 < k <= 127, d 6 or 7) as a half, exactly: k = m * 2^e */
static unsigned short
half_k(unsigned k, unsigned d)
{
   unsigned e = 0, m = k;

   while (m > 1)
      m >>= 1, e++;
   return (unsigned short)(((e + 15 - (int)d) << 10) |
                           ((k << (10 - e)) & 0x3ff));
}

/* one cube: side, levels, the value (8f + l + 1) / 2^d a face and level holds,
 * and the byte GL stores that value as, after the sample and the RGBA8 write */
static int
probe(GLuint prog, int side, int levels, unsigned d, int with_mips)
{
   static unsigned short tex[SZ * SZ * 4];
   static const float basis[6][3][3] = {
      {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}},   {{-1, 0, 0}, {0, 1, 0}, {0, 0, 1}},
      {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}},   {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
      {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},   {{0, 0, -1}, {1, 0, 0}, {0, 1, 0}}};
   unsigned char px[4];
   GLuint t;
   int fails = 0;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int f = 0; f < 6; f++) {
      int s = side;

      for (int l = 0; l < levels; l++) {
         unsigned short v = half_k(8 * f + l + 1, d);

         for (int i = 0; i < s * s; i++) {
            tex[i * 4 + 0] = v;
            tex[i * 4 + 1] = v;
            tex[i * 4 + 2] = v;
            tex[i * 4 + 3] = 0x3c00; /* 1 */
         }
         glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, s, s, 0,
                      GL_RGBA, GL_HALF_FLOAT_OES, tex);
         s = s > 1 ? s / 2 : 1;
      }
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   with_mips ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   printf("sgx_f16cube: %dx%d RGBA16F, %d levels, %s filter%s\n", side, side,
          levels, with_mips ? "NEAREST_MIPMAP_NEAREST" : "NEAREST",
          with_mips ? "" : " (the level-0 copy: cube0)");
   for (int f = 0; f < 6; f++) {
      glUniform3f(glGetUniformLocation(prog, "n"), basis[f][0][0],
                  basis[f][0][1], basis[f][0][2]);
      glUniform3f(glGetUniformLocation(prog, "u"), basis[f][1][0],
                  basis[f][1][1], basis[f][1][2]);
      glUniform3f(glGetUniformLocation(prog, "v"), basis[f][2][0],
                  basis[f][2][1], basis[f][2][2]);
      printf("  face %d:", f);
      /* (without mipmapping only level 0 is read) */
      for (int l = 0; l < (with_mips ? levels : 1); l++) {
         float want = (float)(8 * f + l + 1) / (float)(1u << d);
         int wb = (int)(want * 255.0f + 0.5f);
         int vp = side >> l > 0 ? side >> l : 1;

         /* the level's texels over vp pixels: 2^l texels a pixel is the LOD
          * the derivatives give */
         glViewport(0, 0, vp, vp);
         glClearColor(0, 0, 1, 1);
         glClear(GL_COLOR_BUFFER_BIT);
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
         glFinish();
         glReadPixels(vp / 2, vp / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         printf(" %3d/%3d%s", px[0], wb,
                abs((int)px[0] - wb) <= 2 ? " " : "!");
         if (abs((int)px[0] - wb) > 2)
            fails++;
      }
      printf("\n");
   }
   glDeleteTextures(1, &t);
   return fails;
}

/* the value of texel (x, y) of face f of the 4x4 LINEAR probe cube:
 * (16f + 4y + x + 1) / 128, an exact half, all 96 different */
static float
lin_texel(int f, int x, int y)
{
   return (float)(16 * f + 4 * y + x + 1) / 128.0f;
}

/* the direction of face f at texel coordinates (u, v) of a w x h face: GL's
 * cube map, d = n + s * U + t * V, s = 2u/w - 1, t = 2v/h - 1 */
static void
face_dir(int f, float u, float v, float w, float h, float d[3])
{
   static const float nrm[6][3] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                   {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};
   static const float ua[6][3] = {{0, 0, -1}, {0, 0, 1},  {1, 0, 0},
                                  {1, 0, 0},  {1, 0, 0},  {-1, 0, 0}};
   static const float va[6][3] = {{0, -1, 0}, {0, -1, 0}, {0, 0, 1},
                                  {0, 0, -1}, {0, -1, 0}, {0, -1, 0}};
   float s = 2 * u / w - 1, t = 2 * v / h - 1;

   for (int k = 0; k < 3; k++)
      d[k] = nrm[f][k] + s * ua[f][k] + t * va[f][k];
}

/*
 * A 4x4 RGBA16F cube sampled with LINEAR at (u, v) texels of face f through
 * a uniform direction: GL mixes the four texels around the point; a tap
 * past a face's edge lands in the neighbouring face (seamless filtering).
 * The bytes compared: want * 255.
 */
static int
probe_linear(GLuint prog, GLuint t, int f, float u, float v, float want)
{
   unsigned char px[4];
   float dir[3];
   int wb = (int)(want * 255.0f + 0.5f);

   face_dir(f, u, v, 4, 4, dir);
   glUseProgram(prog);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   glUniform3f(glGetUniformLocation(prog, "dir"), dir[0], dir[1], dir[2]);
   glViewport(0, 0, 8, 8);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("  face %d (%g,%g) dir (%g,%g,%g): %3d/%3d%s\n", f, u, v, dir[0],
          dir[1], dir[2], px[0], wb, abs((int)px[0] - wb) <= 2 ? " " : " !");
   return abs((int)px[0] - wb) <= 2 ? 0 : 1;
}

/* one draw of prog at direction dir: the red byte the sample returns */
static int
probe_dir(GLuint prog, GLuint t, const float dir[3])
{
   unsigned char px[4];

   glUseProgram(prog);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   glUniform3f(glGetUniformLocation(prog, "dir"), dir[0], dir[1], dir[2]);
   glViewport(0, 0, 8, 8);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   return px[0];
}

/* the 4x4 cube of lin_texel, LINEAR/NEAREST without mipmaps, and the four
 * probes: between two texels in u, between four, between two in v, and at a
 * face's edge (3.999 of 4: the tap lands in the neighbouring face, and the
 * seamless mix reads 93/255 here, where clamping at the edge read 48) */
static int
linear_probe(GLuint prog)
{
   static unsigned short tex[4 * 4 * 4];
   static const float axes[6][3] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                    {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};
   unsigned int fails = 0;
   GLuint t, flat;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (int f = 0; f < 6; f++) {
      for (int y = 0; y < 4; y++)
         for (int x = 0; x < 4; x++) {
            unsigned short h = half_k((unsigned)(16 * f + 4 * y + x + 1), 7);
            size_t i = ((size_t)y * 4 + x) * 4;

            tex[i + 0] = tex[i + 1] = tex[i + 2] = h;
            tex[i + 3] = 0x3c00;
         }
      glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, 4, 4, 0,
                   GL_RGBA, GL_HALF_FLOAT_OES, tex);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   printf("sgx_f16cube: 4x4 RGBA16F, LINEAR (four taps in the shader)\n");
   fails += probe_linear(prog, t, 0, 2.0f, 1.5f,
                         (lin_texel(0, 1, 1) + lin_texel(0, 2, 1)) * 0.5f);
   fails += probe_linear(
      prog, t, 2, 2.0f, 2.0f,
      (lin_texel(2, 1, 1) + lin_texel(2, 2, 1) + lin_texel(2, 1, 2) +
       lin_texel(2, 2, 2)) * 0.25f);
   fails += probe_linear(prog, t, 4, 2.0f, 1.5f,
                         (lin_texel(4, 1, 1) + lin_texel(4, 2, 1)) * 0.5f);
   fails += probe_linear(prog, t, 1, 3.999f, 1.5f, 93.0f / 255.0f);
   glDeleteTextures(1, &t);

   /* a face a constant (f + 1) / 8: the LINEAR sample of a face's centre
    * reads that constant whatever way the taps move inside it, so the byte
    * says which face the filter's four taps landed in (NEAREST: which face
    * the direction alone selects, as a check of the direction path) */
   glGenTextures(1, &flat);
   glBindTexture(GL_TEXTURE_CUBE_MAP, flat);
   for (int f = 0; f < 6; f++) {
      unsigned short h = half_k((unsigned)(f + 1), 3);

      for (int i = 0; i < 16; i++) {
         tex[i * 4 + 0] = tex[i * 4 + 1] = tex[i * 4 + 2] = h;
         tex[i * 4 + 3] = 0x3c00;
      }
      glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, 4, 4, 0,
                   GL_RGBA, GL_HALF_FLOAT_OES, tex);
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   printf("sgx_f16cube: 4x4 RGBA16F, face f = (f+1)/8, LINEAR then NEAREST\n");
   for (int f = 0; f < 6; f++) {
      int want = (int)((f + 1) / 8.0f * 255 + 0.5f);
      int lin = probe_dir(prog, flat, axes[f]);

      glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      int near = probe_dir(prog, flat, axes[f]);

      glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      printf("  face %d centre: LINEAR %3d/%3d%s  NEAREST %3d/%3d%s\n", f, lin,
             want, abs(lin - want) <= 2 ? " " : " !", near, want,
             abs(near - want) <= 2 ? " " : " !");
   }
   glDeleteTextures(1, &flat);
   return (int)fails;
}

/* a 3-level RGBA16F texture's texel: level l's (x, y) worth
 * (16l + 4x + y + 4) / 128, exact halves, a range a level */
static float
mip_texel(int l, int x, int y)
{
   return (float)(16 * l + 4 * x + y + 4) / 128.0f;
}

/* the four texels a LINEAR filter mixes at the centre of level l (sides 8,
 * 4 and 2), 1:1 */
static float
mip_center(int l)
{
   int i = (8 >> l) / 2 - 1;

   return (mip_texel(l, i, i) + mip_texel(l, i + 1, i) +
           mip_texel(l, i, i + 1) + mip_texel(l, i + 1, i + 1)) *
          0.25f;
}

/* the value a LOD's sample of the centre takes: round(lod)'s level a NEAREST
 * mip filter, floor(lod) and floor(lod)+1 mixed by lod's fraction a LINEAR */
static float
mip_want(float lod, int mip_lin)
{
   if (!mip_lin)
      return mip_center((int)floorf(lod + 0.5f));
   int f = (int)floorf(lod);
   float w = lod - (float)f;

   return mip_center(f) * (1.0f - w) + mip_center(f + 1) * w;
}

/* the texture: 8x8, 4x4, 2x2 and 1x1 (a level 0 8x8's chain is complete
 * only with all four), a level's texels mip_texel's */
static void
mip_texture(GLuint t, int cube)
{
   static unsigned short tex[8 * 8 * 4];

   glBindTexture(cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, t);
   for (int l = 0; l < 4; l++) {
      int s = 8 >> l;

      for (int y = 0; y < s; y++)
         for (int x = 0; x < s; x++) {
            unsigned short h = half_k(
               (unsigned)(16 * l + 4 * x + y + 4) * 2u, 8); /* (16l+..)/128 */
            size_t i = ((size_t)y * s + x) * 4;

            tex[i + 0] = tex[i + 1] = tex[i + 2] = h;
            tex[i + 3] = 0x3c00;
         }
      if (cube) {
         for (int f = 0; f < 6; f++)
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, s, s,
                         0, GL_RGBA, GL_HALF_FLOAT_OES, tex);
      } else {
         glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, s, s, 0, GL_RGBA,
                      GL_HALF_FLOAT_OES, tex);
      }
   }
}

/* one mip probe: the sampler's filters and the LOD the footprint gives; a
 * 1x1 viewport, so the sample is the centre and da/dx is 2 */
static int
mip_sample(GLuint prog, GLuint t, int cube, GLenum minf, GLenum magf, float lod,
           float want)
{
   unsigned char px[4];
   float k = exp2f(lod - (cube ? 3.0f : 4.0f));
   int wb = (int)(want * 255.0f + 0.5f);
   GLenum tt = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;

   glUseProgram(prog);
   glBindTexture(tt, t);
   glTexParameteri(tt, GL_TEXTURE_MIN_FILTER, minf);
   glTexParameteri(tt, GL_TEXTURE_MAG_FILTER, magf);
   if (cube) {
      glUniform3f(glGetUniformLocation(prog, "n"), 1, 0, 0);
      glUniform3f(glGetUniformLocation(prog, "u"), 0, 1, 0);
      glUniform3f(glGetUniformLocation(prog, "v"), 0, 0, 1);
   } else {
      glUniform2f(glGetUniformLocation(prog, "u"), 1, 0);
      glUniform2f(glGetUniformLocation(prog, "v"), 0, 1);
   }
   glUniform1i(glGetUniformLocation(prog, "s"), 0);
   glUniform1f(glGetUniformLocation(prog, "k"), k);
   glViewport(0, 0, 1, 1);
   glClearColor(0, 0, 1, 1);
   glClear(GL_COLOR_BUFFER_BIT);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glFinish();
   glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("  %s min %2d mag %2d lod %4.1f: %3d/%3d (rgb %d,%d,%d)%s\n",
          cube ? "cube" : " 2D", (int)minf, (int)magf, lod, px[0], wb, px[0],
          px[1], px[2], abs((int)px[0] - wb) <= 2 ? " " : " !");
   return abs((int)px[0] - wb) <= 2 ? 0 : 1;
}

/* the cube and the 2D texture at LOD 0.5, 1.0 and 1.5 with both mip modes,
 * and the magnification rule (a LINEAR mag filter under NEAREST_MIPMAP_*:
 * the level-0 footprint up to half a level: at 0.4 the mix of levels 1 and 0
 * without it, level 0 alone with) */
static int
mip_probe(void)
{
   static const float lods[3] = {0.5f, 1.0f, 1.5f};
   int fails = 0;
   GLuint cp, p2, ct, t2;

   cp = glCreateProgram();
   glAttachShader(cp, shader(GL_VERTEX_SHADER, vs_mip));
   glAttachShader(cp, shader(GL_FRAGMENT_SHADER, fs_mip));
   glBindAttribLocation(cp, 0, "a");
   glLinkProgram(cp);
   {
      GLint ok = 0;
      char log[512];

      glGetProgramiv(cp, GL_LINK_STATUS, &ok);
      if (!ok) {
         glGetProgramInfoLog(cp, sizeof log, NULL, log);
         printf("cube mip program: %s\n", log);
      }
   }
   p2 = glCreateProgram();
   glAttachShader(p2, shader(GL_VERTEX_SHADER, vs_mip2));
   glAttachShader(p2, shader(GL_FRAGMENT_SHADER, fs_mip2));
   glBindAttribLocation(p2, 0, "a");
   glLinkProgram(p2);
   {
      GLint ok = 0;
      char log[512];

      glGetProgramiv(p2, GL_LINK_STATUS, &ok);
      if (!ok) {
         glGetProgramInfoLog(p2, sizeof log, NULL, log);
         printf("2D mip program: %s\n", log);
      }
   }
   printf("mip textures: gl error %#x\n", glGetError());
   glGenTextures(1, &ct);
   mip_texture(ct, 1);
   glGenTextures(1, &t2);
   mip_texture(t2, 0);
   printf("sgx_f16cube: 8x8 RGBA16F, three levels, a level's range\n");
   for (int lin = 0; lin < 2; lin++)
      for (int i = 0; i < 3; i++) {
         GLenum m = lin ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST;

         fails += mip_sample(cp, ct, 1, m, GL_LINEAR, lods[i],
                             mip_want(lods[i], lin));
         fails += mip_sample(p2, t2, 0, m, GL_LINEAR, lods[i],
                             mip_want(lods[i], lin));
      }
   /* magnified (lod -1): the mag filter at level 0 */
   fails += mip_sample(cp, ct, 1, GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST, -1.0f,
                       mip_texel(0, 4, 4));
   fails += mip_sample(cp, ct, 1, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, -1.0f,
                       mip_center(0));
   glDeleteTextures(1, &ct);
   glDeleteTextures(1, &t2);
   return fails;
}

int
main(void)
{
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n;
   GLuint prog;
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
   glDisable(GL_DEPTH_TEST);
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(prog, 0, "a");
   glLinkProgram(prog);
   glUseProgram(prog);
   glActiveTexture(GL_TEXTURE0);
   glUniform1i(glGetUniformLocation(prog, "s"), 0);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad);
   if (!strstr((const char *)glGetString(GL_EXTENSIONS),
               "GL_OES_texture_half_float")) {
      printf("sgx_f16cube: GL_OES_texture_half_float not advertised\n");
      return 2;
   }
   fails += probe(prog, 16, 5, 6, 1);
   fails += probe(prog, 16, 5, 6, 0);
   fails += probe(prog, 8, 4, 7, 1);
   {
      GLuint prog2 = glCreateProgram();

      glAttachShader(prog2, shader(GL_VERTEX_SHADER, vs));
      glAttachShader(prog2, shader(GL_FRAGMENT_SHADER, fs_dir));
      glBindAttribLocation(prog2, 0, "a");
      glLinkProgram(prog2);
      glUseProgram(prog2);
      glUniform1i(glGetUniformLocation(prog2, "s"), 0);
      fails += linear_probe(prog2);
   }
   fails += mip_probe();
   printf("sgx_f16cube: %d failed\n", fails);
   return fails ? 1 : 0;
}
