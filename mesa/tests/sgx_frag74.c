/* SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 */

/*
 * sgx_frag74: reduced shaders for the fragment.74 hang probe.
 *
 * Draws one full-screen quad into a 256 x 256 pbuffer with a 64 x 64
 * RGBA8888 texture bound to unit 0 (nearest, clamp to edge), so the
 * dependent read's wrap words and the compiled program match the case on
 * the tablet.  One variant per run, selected by name:
 *
 *   orig            the original fragment.74 fragment shader with
 *                   b = (0.25, 0.5, 0.75) (183 words, 20 temporaries + 6 pa,
 *                   window 28, one DOUTI, secondary)
 *   orig_nan        the same shader with b = (0, 0, 0): the projective
 *                   divide is 0/0 (NaN), which the wrap clamp may pass on
 *   orig_zero_proj  the same shader with b = (0.25, 0.5, 0): the projective
 *                   divide is infinite and the clamp brings it to the edge
 *   sum6_proj       texture2DProj + six independent vec4 sums (159 words,
 *                   same 20 + 6, window 28, one DOUTI, secondary)
 *   sum6_2set       two varying sets (vec4 + vec2) + texture2DProj + six sums
 *                   (164 words, 20 + 8, window 28, two DOUTIs, secondary)
 *   proj_only       gl_FragColor = texture2DProj(a, b) (21 words, 8 + 6,
 *                   window 16, one DOUTI, secondary)
 *   sum5_proj       texture2DProj + five sums (143 words, 18 + 6, window 24,
 *                   one DOUTI, secondary)
 *   atan_pds        atan(texture2D(a, b.xy)) (126 words, 24 + 2, window 28,
 *                   no secondary: the PDS samples)
 *   atan_const      atan(vec4(b, 1.0)) (123 words, 20 + 4, window 24, no
 *                   texture and no secondary)
 *
 * Run with EGL_PLATFORM=surfaceless.  A hang here is a job time-out in
 * dmesg; a pass prints the read-back pixel and exits 0.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define TARGET_SIDE_PX       256
#define PROBE_PIXEL_X        128
#define PROBE_PIXEL_Y        128
#define TEX_SIDE_PX          64
#define TEX_BYTES_PER_PIXEL  4
#define CHANNEL_BITS         8
#define GLES2_VERSION        2
#define TEX_CHANNEL_SHIFT_X  2
#define TEX_CHANNEL_SHIFT_Y  2
#define TEX_CHANNEL_R        0
#define TEX_CHANNEL_G        1
#define TEX_CHANNEL_B        2
#define TEX_CHANNEL_A        3
#define TEX_BLUE             0x80
#define TEX_ALPHA            0xff
#define TEX_LEVEL            0
#define ONE_TEXTURE          1
#define TEX_BORDER           0
#define ATTRIB_POS_SIZE      4
#define ATTRIB_VEC3_SIZE     3
#define ATTRIB_SCALAR_SIZE   1
#define ATTRIB_VEC4_SIZE     4
#define QUAD_VERTICES        4
#define QUAD_INDICES         6
#define QUAD_V0              0
#define QUAD_V1              1
#define QUAD_V2              2
#define QUAD_V3              3
#define ATTRIB_POS_Z         0.0f
#define ATTRIB_POS_W         1.0f
#define ATTR_B_X             0.25f
#define ATTR_B_Y             0.5f
#define ATTR_B_Z             0.75f
#define ATTR_ZERO            0.0f
#define ATTR_F_VALUE         1.0f
#define ATTR_V_W             0.25f
#define CLEAR_R              0.0f
#define CLEAR_G              0.0f
#define CLEAR_B              0.0f
#define CLEAR_A              0.0f
#define QUAD_MIN             -1.0f
#define QUAD_MAX             1.0f
#define PIXEL_BYTES          4
#define PIXEL_INIT           0
#define VIEWPORT_X           0
#define VIEWPORT_Y           0
#define PIXEL_READ_WIDTH     1
#define PIXEL_READ_HEIGHT    1
#define LOG_BYTES            1024
#define SAMPLER_UNIT         0
#define UNIFORM_VALUE_ZERO   0
#define LOC_NONE             -1
#define VARIANT_NOT_FOUND    -1
#define ARGV_FIRST_VARIANT   1
#define ARGV_MIN_COUNT       2
#define NO_ERROR_VALUE       0
#define ONE_SET              0
#define TWO_SETS             1
#define BAD_NONE             0
#define EXIT_OK              0
#define EXIT_FAIL            1
#define EXIT_USAGE           2

static const char vs_common[] =
   "attribute vec4 dEQP_Position;\n"
   "attribute vec3 a_b;\n"
   "attribute float a_f;\n"
   "varying mediump vec3 b;\n"
   "varying mediump float f;\n"
   "\n"
   "void main()\n"
   "{\n"
   "\tgl_Position = dEQP_Position;\n"
   "\tb = a_b;\n"
   "\tf = a_f;\n"
   "}\n";

static const char vs_two_sets[] =
   "attribute vec4 dEQP_Position;\n"
   "attribute vec4 a_v;\n"
   "varying mediump vec4 v0;\n"
   "varying mediump vec2 v1;\n"
   "\n"
   "void main()\n"
   "{\n"
   "\tgl_Position = dEQP_Position;\n"
   "\tv0 = a_v;\n"
   "\tv1 = a_v.xy;\n"
   "}\n";

static const char fs_orig[] =
   "precision mediump float;\n"
   "uniform sampler2D a;\n"
   "varying mediump vec3 b;\n"
   "uniform mediump int c;\n"
   "const bool d = ivec3((float(-3)), log2(40.625), float(-1) < float(2)).r != int((int(true)) <= ivec3(true, true, 6.25).z);\n"
   "varying mediump float f;\n"
   "int g = (int(164.5)) * int(int(1)) * 1 + int(float(-3) * float(-1) + float(int(true)));\n"
   "uniform mediump int h;\n"
   "int i = int(-5 * (ivec3(1, 3.5, -2.75)).s);\n"
   "ivec4 j = ivec4(-15, int(true), int(d), d) * ivec4(1, 5.5, -3, 8.0).stqp * (ivec4(d, 14, -5.0, 9) * ivec4(true, -1, d, true)) + ivec4((int(-1)) + -4, sqrt((float(d))), log((float(313))), (int(d)) - (int(true)));\n"
   "\n"
   "void main()\n"
   "{\n"
   "\tint e = j.s - (i - (int(h)));\n"
   "\tgl_FragColor = vec4(float(log(float(f)) - log2(float(f))), exp(log(log(float(g)))), log2(f) + 0.001 >= log(float(c)), int(e) * int(d) - c + int(c));\n"
   "\tgl_FragColor = atan(texture2DProj(a, b));\n"
   "}\n";

static const char fs_sum6_proj[] =
   "precision mediump float;\n"
   "uniform sampler2D a;\n"
   "varying mediump vec3 b;\n"
   "void main()\n"
   "{\n"
   "  vec4 t = texture2DProj(a, b);\n"
   "  vec4 p0 = t * 1.1 + 0.1;\n"
   "  vec4 p1 = t * 1.2 + 0.2;\n"
   "  vec4 p2 = t * 1.3 + 0.3;\n"
   "  vec4 p3 = t * 1.4 + 0.4;\n"
   "  vec4 p4 = t * 1.5 + 0.5;\n"
   "  vec4 p5 = t * 1.6 + 0.6;\n"
   "  gl_FragColor = p0 + p1 + p2 + p3 + p4 + p5;\n"
   "}\n";

static const char fs_sum6_2set[] =
   "precision mediump float;\n"
   "uniform sampler2D a;\n"
   "varying mediump vec4 v0;\n"
   "varying mediump vec2 v1;\n"
   "void main()\n"
   "{\n"
   "  vec4 t = texture2DProj(a, v0.xyz);\n"
   "  vec4 p0 = t * 1.1 + 0.1;\n"
   "  vec4 p1 = t * 1.2 + 0.2;\n"
   "  vec4 p2 = t * 1.3 + 0.3;\n"
   "  vec4 p3 = t * 1.4 + 0.4;\n"
   "  vec4 p4 = t * 1.5 + 0.5;\n"
   "  vec4 p5 = t * 1.6 + 0.6;\n"
   "  gl_FragColor = p0 + p1 + p2 + p3 + p4 + p5 + vec4(v1.x, v1.y, 0.0, 0.0);\n"
   "}\n";

static const char fs_proj_only[] =
   "precision mediump float;\n"
   "uniform sampler2D a;\n"
   "varying mediump vec3 b;\n"
   "void main() { gl_FragColor = texture2DProj(a, b); }\n";

static const char fs_sum5_proj[] =
   "precision mediump float;\n"
   "uniform sampler2D a;\n"
   "varying mediump vec3 b;\n"
   "void main()\n"
   "{\n"
   "  vec4 t = texture2DProj(a, b);\n"
   "  vec4 p0 = t * 1.1 + 0.1;\n"
   "  vec4 p1 = t * 1.2 + 0.2;\n"
   "  vec4 p2 = t * 1.3 + 0.3;\n"
   "  vec4 p3 = t * 1.4 + 0.4;\n"
   "  vec4 p4 = t * 1.5 + 0.5;\n"
   "  gl_FragColor = p0 + p1 + p2 + p3 + p4;\n"
   "}\n";

static const char fs_atan_pds[] =
   "precision mediump float;\n"
   "uniform sampler2D a;\n"
   "varying mediump vec3 b;\n"
   "void main() { gl_FragColor = atan(texture2D(a, b.xy)); }\n";

static const char fs_atan_const[] =
   "precision mediump float;\n"
   "varying mediump vec3 b;\n"
   "void main() { gl_FragColor = atan(vec4(b, 1.0)); }\n";

enum attr_mode {
   ATTR_MODE_NORMAL = 0,
   ATTR_MODE_ZERO = 1,
   ATTR_MODE_ZERO_PROJECTOR = 2,
};

struct variant {
   const char *name;
   const char *vs;
   const char *fs;
   int two_sets;
   enum attr_mode attr_mode;
};

static const struct variant variants[] = {
   {"orig", vs_common, fs_orig, ONE_SET, ATTR_MODE_NORMAL},
   {"orig_nan", vs_common, fs_orig, ONE_SET, ATTR_MODE_ZERO},
   {"orig_zero_proj", vs_common, fs_orig, ONE_SET, ATTR_MODE_ZERO_PROJECTOR},
   {"sum6_proj", vs_common, fs_sum6_proj, ONE_SET, ATTR_MODE_NORMAL},
   {"sum6_2set", vs_two_sets, fs_sum6_2set, TWO_SETS, ATTR_MODE_NORMAL},
   {"proj_only", vs_common, fs_proj_only, ONE_SET, ATTR_MODE_NORMAL},
   {"sum5_proj", vs_common, fs_sum5_proj, ONE_SET, ATTR_MODE_NORMAL},
   {"atan_pds", vs_common, fs_atan_pds, ONE_SET, ATTR_MODE_NORMAL},
   {"atan_const", vs_common, fs_atan_const, ONE_SET, ATTR_MODE_NORMAL},
};

#define VARIANT_COUNT (sizeof(variants) / sizeof(variants[0]))

static GLuint
make_shader(GLenum type, const char *src, const char *name, const char *stage)
{
   GLuint sh = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(sh, 1, &src, NULL);
   glCompileShader(sh);
   glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[LOG_BYTES];

      glGetShaderInfoLog(sh, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_frag74: %s %s compile failed: %s\n", name, stage, log);
   }
   return sh;
}

static GLuint
make_program(const char *vs, const char *fs, const char *name)
{
   GLuint vsh = make_shader(GL_VERTEX_SHADER, vs, name, "vertex");
   GLuint fsh = make_shader(GL_FRAGMENT_SHADER, fs, name, "fragment");
   GLuint prog = glCreateProgram();
   GLint ok = 0;

   glAttachShader(prog, vsh);
   glAttachShader(prog, fsh);
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[LOG_BYTES];

      glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_frag74: %s link failed: %s\n", name, log);
   }
   glDeleteShader(vsh);
   glDeleteShader(fsh);
   return prog;
}

static GLuint
make_texture(void)
{
   static unsigned char tex[TEX_SIDE_PX * TEX_SIDE_PX * TEX_BYTES_PER_PIXEL];
   GLuint id;

   for (unsigned y = 0; y < TEX_SIDE_PX; y++) {
      for (unsigned x = 0; x < TEX_SIDE_PX; x++) {
         unsigned char *p = &tex[(y * TEX_SIDE_PX + x) * TEX_BYTES_PER_PIXEL];

         p[TEX_CHANNEL_R] = (unsigned char)(x << TEX_CHANNEL_SHIFT_X);
         p[TEX_CHANNEL_G] = (unsigned char)(y << TEX_CHANNEL_SHIFT_Y);
         p[TEX_CHANNEL_B] = TEX_BLUE;
         p[TEX_CHANNEL_A] = TEX_ALPHA;
      }
   }
   glGenTextures(ONE_TEXTURE, &id);
   glBindTexture(GL_TEXTURE_2D, id);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexImage2D(GL_TEXTURE_2D, TEX_LEVEL, GL_RGBA, TEX_SIDE_PX, TEX_SIDE_PX,
                TEX_BORDER, GL_RGBA, GL_UNSIGNED_BYTE, tex);
   return id;
}

static int
find_variant(const char *name)
{
   for (unsigned i = 0; i < VARIANT_COUNT; i++)
      if (!strcmp(variants[i].name, name))
         return (int)i;
   return VARIANT_NOT_FOUND;
}

static int
run_variant(const struct variant *va)
{
   static const GLfloat pos[QUAD_VERTICES][ATTRIB_POS_SIZE] = {
      {QUAD_MIN, QUAD_MIN, ATTRIB_POS_Z, ATTRIB_POS_W},
      {QUAD_MAX, QUAD_MIN, ATTRIB_POS_Z, ATTRIB_POS_W},
      {QUAD_MIN, QUAD_MAX, ATTRIB_POS_Z, ATTRIB_POS_W},
      {QUAD_MAX, QUAD_MAX, ATTRIB_POS_Z, ATTRIB_POS_W},
   };
   static const GLfloat b_attr_normal[QUAD_VERTICES][ATTRIB_VEC3_SIZE] = {
      {ATTR_B_X, ATTR_B_Y, ATTR_B_Z},
      {ATTR_B_X, ATTR_B_Y, ATTR_B_Z},
      {ATTR_B_X, ATTR_B_Y, ATTR_B_Z},
      {ATTR_B_X, ATTR_B_Y, ATTR_B_Z},
   };
   static const GLfloat b_attr_zero[QUAD_VERTICES][ATTRIB_VEC3_SIZE] = {
      {ATTR_ZERO, ATTR_ZERO, ATTR_ZERO},
      {ATTR_ZERO, ATTR_ZERO, ATTR_ZERO},
      {ATTR_ZERO, ATTR_ZERO, ATTR_ZERO},
      {ATTR_ZERO, ATTR_ZERO, ATTR_ZERO},
   };
   static const GLfloat b_attr_zero_proj[QUAD_VERTICES][ATTRIB_VEC3_SIZE] = {
      {ATTR_B_X, ATTR_B_Y, ATTR_ZERO},
      {ATTR_B_X, ATTR_B_Y, ATTR_ZERO},
      {ATTR_B_X, ATTR_B_Y, ATTR_ZERO},
      {ATTR_B_X, ATTR_B_Y, ATTR_ZERO},
   };
   const GLfloat (*b_attr)[ATTRIB_VEC3_SIZE] =
      va->attr_mode == ATTR_MODE_ZERO ? b_attr_zero
      : va->attr_mode == ATTR_MODE_ZERO_PROJECTOR ? b_attr_zero_proj
      : b_attr_normal;
   static const GLfloat f_attr[QUAD_VERTICES] = {
      ATTR_F_VALUE, ATTR_F_VALUE, ATTR_F_VALUE, ATTR_F_VALUE,
   };
   static const GLfloat v_attr[QUAD_VERTICES][ATTRIB_VEC4_SIZE] = {
      {ATTR_B_X, ATTR_B_Y, ATTR_B_Z, ATTR_V_W},
      {ATTR_B_X, ATTR_B_Y, ATTR_B_Z, ATTR_V_W},
      {ATTR_B_X, ATTR_B_Y, ATTR_B_Z, ATTR_V_W},
      {ATTR_B_X, ATTR_B_Y, ATTR_B_Z, ATTR_V_W},
   };
   static const GLushort idx[QUAD_INDICES] = {QUAD_V0, QUAD_V1, QUAD_V2, QUAD_V2, QUAD_V1, QUAD_V3};
   GLuint prog = make_program(va->vs, va->fs, va->name);
   GLint pos_loc = glGetAttribLocation(prog, "dEQP_Position");
   GLint b_loc = va->two_sets ? LOC_NONE : glGetAttribLocation(prog, "a_b");
   GLint f_loc = va->two_sets ? LOC_NONE : glGetAttribLocation(prog, "a_f");
   GLint v_loc = va->two_sets ? glGetAttribLocation(prog, "a_v") : LOC_NONE;
   GLint sampler_loc = glGetUniformLocation(prog, "a");
   GLint c_loc = glGetUniformLocation(prog, "c");
   GLint h_loc = glGetUniformLocation(prog, "h");
   unsigned char px[PIXEL_BYTES] = {PIXEL_INIT, PIXEL_INIT, PIXEL_INIT, PIXEL_INIT};
   GLenum err;
   int drawn = 0;

   glUseProgram(prog);
   if (sampler_loc >= 0)
      glUniform1i(sampler_loc, SAMPLER_UNIT);
   if (c_loc >= 0)
      glUniform1i(c_loc, UNIFORM_VALUE_ZERO);
   if (h_loc >= 0)
      glUniform1i(h_loc, UNIFORM_VALUE_ZERO);
   glClearColor(CLEAR_R, CLEAR_G, CLEAR_B, CLEAR_A);
   glClear(GL_COLOR_BUFFER_BIT);
   if (pos_loc >= 0) {
      glEnableVertexAttribArray((GLuint)pos_loc);
      glVertexAttribPointer((GLuint)pos_loc, ATTRIB_POS_SIZE, GL_FLOAT, GL_FALSE, 0, pos);
   }
   if (b_loc >= 0) {
      glEnableVertexAttribArray((GLuint)b_loc);
      glVertexAttribPointer((GLuint)b_loc, ATTRIB_VEC3_SIZE, GL_FLOAT, GL_FALSE, 0, b_attr);
   }
   if (f_loc >= 0) {
      glEnableVertexAttribArray((GLuint)f_loc);
      glVertexAttribPointer((GLuint)f_loc, ATTRIB_SCALAR_SIZE, GL_FLOAT, GL_FALSE, 0, f_attr);
   }
   if (v_loc >= 0) {
      glEnableVertexAttribArray((GLuint)v_loc);
      glVertexAttribPointer((GLuint)v_loc, ATTRIB_VEC4_SIZE, GL_FLOAT, GL_FALSE, 0, v_attr);
   }
   while (glGetError() != GL_NO_ERROR)
      ;
   glDrawElements(GL_TRIANGLES, QUAD_INDICES, GL_UNSIGNED_SHORT, idx);
   glFinish();
   err = glGetError();
   glReadPixels(PROBE_PIXEL_X, PROBE_PIXEL_Y, PIXEL_READ_WIDTH, PIXEL_READ_HEIGHT,
                GL_RGBA, GL_UNSIGNED_BYTE, px);
   drawn = px[0] || px[1] || px[2] || px[3];
   printf("%-14s pixel %3u,%3u,%3u,%3u error 0x%04x %s\n",
          va->name, px[0], px[1], px[2], px[3], (unsigned)err,
          (err == NO_ERROR_VALUE && drawn) ? "PASS" : "FAIL");
   if (pos_loc >= 0)
      glDisableVertexAttribArray((GLuint)pos_loc);
   if (b_loc >= 0)
      glDisableVertexAttribArray((GLuint)b_loc);
   if (f_loc >= 0)
      glDisableVertexAttribArray((GLuint)f_loc);
   if (v_loc >= 0)
      glDisableVertexAttribArray((GLuint)v_loc);
   glDeleteProgram(prog);
   return (err == NO_ERROR_VALUE && drawn) ? EXIT_OK : EXIT_FAIL;
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                  EGL_RED_SIZE, CHANNEL_BITS,
                                  EGL_GREEN_SIZE, CHANNEL_BITS,
                                  EGL_BLUE_SIZE, CHANNEL_BITS,
                                  EGL_ALPHA_SIZE, CHANNEL_BITS, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, TARGET_SIDE_PX,
                                  EGL_HEIGHT, TARGET_SIDE_PX, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, GLES2_VERSION, EGL_NONE};
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint nc = 0;
   EGLSurface surf;
   EGLContext ctx;
   GLuint tex;
   int bad = BAD_NONE;

   if (argc < ARGV_MIN_COUNT) {
      fprintf(stderr, "usage: sgx_frag74 VARIANT...\nvariants:");
      for (unsigned i = 0; i < VARIANT_COUNT; i++)
         fprintf(stderr, " %s", variants[i].name);
      fprintf(stderr, "\n");
      return EXIT_USAGE;
   }
   for (int a = ARGV_FIRST_VARIANT; a < argc; a++) {
      if (find_variant(argv[a]) == VARIANT_NOT_FOUND) {
         fprintf(stderr, "sgx_frag74: unknown variant '%s'\n", argv[a]);
         return EXIT_USAGE;
      }
   }
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_frag74: no EGL config\n");
      return EXIT_USAGE;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_frag74: no context\n");
      return EXIT_USAGE;
   }
   glDisable(GL_DITHER);
   glViewport(VIEWPORT_X, VIEWPORT_Y, TARGET_SIDE_PX, TARGET_SIDE_PX);
   glActiveTexture(GL_TEXTURE0);
   tex = make_texture();
   for (int a = ARGV_FIRST_VARIANT; a < argc; a++) {
      int v = find_variant(argv[a]);

      bad += run_variant(&variants[v]) != EXIT_OK;
   }
   glDeleteTextures(ONE_TEXTURE, &tex);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);
   return bad ? EXIT_FAIL : EXIT_OK;
}
