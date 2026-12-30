/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_loop544: vertex-task probes for native integer loops on the SGX544.
 *
 * Draws a full-screen quad with attributes a_position, a_coords (constant
 * 0, 0.25, 0.5, 0.75) and a scalar a_one, and reads one pixel back for each
 * vertex shader variant:
 *   a  int(a_one + 0.5) converted back to float
 *   b  ui_three * int(a_one + 0.5)
 *   c1 a loop bounded by ui_three, counting iterations into red
 *   c2 a loop bounded by ui_three * int(a_one + 0.5), same count
 *   d  dEQP's for_dynamic_iterations.basic_lowp_int_vertex shader, a_one = 1
 *   d0 the same with a_one = 0 (zero trips)
 * The 101-iteration variants repeat dEQP's exact constant and dynamic loop
 * shapes with a small quad and with dEQP's vertex grid (92 cells a side,
 * 93 x 93 vertices):
 *   e  for_constant_iterations.101_iterations_vertex, quad
 *   f  the same, grid
 *   g  the same with 3 iterations, grid (control)
 *   h  for_dynamic_iterations.101_iterations_vertex, quad
 *   i  the same, grid
 *   j  the same with 3 iterations, grid (control)
 *   k  a 101-iteration constant loop with a tiny body, grid
 * and four integer-compare branch variants test test.and's conditions:
 *   l  one < ui_three
 *   m  one >= ui_three
 *   n  one == ui_three
 *   o  one != ui_three
 * a_coords is kept live in a/b/c by writing its x into blue (0), so a_one is
 * the third active attribute, at the pa register the loop shaders use.
 *
 * Run with EGL_PLATFORM=surfaceless and SGX_NATIVE_INTS=1 or unset.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define PROBE_SIDE_PX   16
#define PROBE_PIXEL     8
#define COORD_R         0.0f
#define COORD_G         0.25f
#define COORD_B         0.5f
#define COORD_A         0.75f
#define LOOP_BOUND      3
#define LOOP_BOUND_101  101
#define PROBE_GRID_CELLS 92
#define PROBE_GRID_VERTS_PER_SIDE (PROBE_GRID_CELLS + 1)
#define PROBE_GRID_VERTS (PROBE_GRID_VERTS_PER_SIDE * PROBE_GRID_VERTS_PER_SIDE)
#define PROBE_GRID_TRIS (PROBE_GRID_CELLS * PROBE_GRID_CELLS * 2)
#define PROBE_GRID_INDICES (PROBE_GRID_TRIS * 3)
#define PROBE_GRID_X_MIN (-1.0f)
#define PROBE_GRID_X_MAX 1.0f
#define PROBE_GRID_Y_MIN (-1.0f)
#define PROBE_GRID_Y_MAX 1.0f
#define COLOR_MAX       255
#define COLOR_TOL       2
#define BYTE_HALF       0.5f
#define EXPECT_A_R      255
#define EXPECT_A_G      0
#define EXPECT_A_B      0
#define EXPECT_B_R      255
#define EXPECT_B_G      0
#define EXPECT_B_B      0
#define EXPECT_C_R      255
#define EXPECT_C_G      0
#define EXPECT_C_B      0
#define EXPECT_D_R      191
#define EXPECT_D_G      0
#define EXPECT_D_B      64
#define EXPECT_D0_R     0
#define EXPECT_D0_G     64
#define EXPECT_D0_B     128
#define EXPECT_101_R    64
#define EXPECT_101_G    128
#define EXPECT_101_B    191
#define EXPECT_3_R      191
#define EXPECT_3_G      0
#define EXPECT_3_B      64
#define EXPECT_RED_R    255
#define EXPECT_RED_G    0
#define EXPECT_RED_B    0
#define EXPECT_GREEN_R  0
#define EXPECT_GREEN_G  255
#define EXPECT_GREEN_B  0
#define EXPECT_ALPHA    255
#define ENV_NATIVE_INTS "SGX_NATIVE_INTS"
#define UNIFORM_THREE   "ui_three"
#define UNIFORM_101     "ui_oneHundredOne"

static const char fs_src[] =
   "precision mediump float;\n"
   "varying mediump vec3 v_color;\n"
   "void main() { gl_FragColor = vec4(v_color, 1.0); }\n";

/* a: int(a_one + 0.5), with a_coords.x kept live in blue */
static const char vs_a_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    v_color = vec3(float(one), 0.0, a_coords.x);\n"
   "}\n";

/* b: ui_three * int(a_one + 0.5) */
static const char vs_b_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_three;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    v_color = vec3(float(ui_three * one), 0.0, a_coords.x);\n"
   "}\n";

/* c1: loop bounded by the uniform only */
static const char vs_c1_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_three;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int n = 0;\n"
   "    for (mediump int i = 0; i < ui_three; i++)\n"
   "        n++;\n"
   "    v_color = vec3(float(n), 0.0, a_coords.x);\n"
   "}\n";

/* c2: loop bounded by ui_three * int(a_one + 0.5) */
static const char vs_c2_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_three;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    mediump int n = 0;\n"
   "    for (mediump int i = 0; i < ui_three * one; i++)\n"
   "        n++;\n"
   "    v_color = vec3(float(n), 0.0, a_coords.x);\n"
   "}\n";

/* d: dEQP-GLES2.functional.shaders.loops.for_dynamic_iterations.
 * basic_lowp_int_vertex, as generated */
static const char vs_d_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_three;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    mediump vec4 coords = a_coords;\n"
   "    mediump vec4 res = coords;\n"
   "    for (mediump int ndx = 0; ndx < ui_three*one; ndx++)\n"
   "        res = res.yzwx;\n"
   "    v_color = res.rgb;\n"
   "}\n";

/* e/f/g: dEQP-GLES2.functional.shaders.loops.for_constant_iterations.
 * 101_iterations_vertex (g: 3_iterations_vertex), as generated */
static const char vs_const_101_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_zero, ui_one, ui_two, ui_three, ui_four, ui_five, ui_six;\n"
   "uniform mediump int ui_oneHundredOne;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump vec4 coords = a_coords;\n"
   "    mediump vec4 res = coords;\n"
   "    for (mediump int i = 0; i < 101; i++) res = res.yzwx;\n"
   "    v_color = res.rgb;\n"
   "}\n";

static const char vs_const_3_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "varying mediump vec3 v_color;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump vec4 coords = a_coords;\n"
   "    mediump vec4 res = coords;\n"
   "    for (mediump int i = 0; i < 3; i++) res = res.yzwx;\n"
   "    v_color = res.rgb;\n"
   "}\n";

/* h/i/j: dEQP-GLES2.functional.shaders.loops.for_dynamic_iterations.
 * 101_iterations_vertex (j: 3_iterations_vertex), as generated */
static const char vs_dyn_101_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_zero, ui_one, ui_two, ui_three, ui_four, ui_five, ui_six;\n"
   "uniform mediump int ui_oneHundredOne;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    mediump vec4 coords = a_coords;\n"
   "    mediump vec4 res = coords;\n"
   "    for (mediump int i = 0; i < one*ui_oneHundredOne; i++) res = res.yzwx;\n"
   "    v_color = res.rgb;\n"
   "}\n";

/* k: a 101-iteration loop with a tiny body (counter increment only) */
static const char vs_const_101_tiny_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute highp vec4 a_coords;\n"
   "varying mediump vec3 v_color;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int n = 0;\n"
   "    for (mediump int i = 0; i < 101; i++) n++;\n"
   "    v_color = vec3(float(n) / 101.0, a_coords.x, 0.0);\n"
   "}\n";

/* l/m/n/o: integer compare branches, red when true, green when false */
static const char vs_if_lt_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_three;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    if (one < ui_three) v_color = vec3(1.0, 0.0, 0.0);\n"
   "    else v_color = vec3(0.0, 1.0, 0.0);\n"
   "}\n";

static const char vs_if_ge_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_three;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    if (one >= ui_three) v_color = vec3(1.0, 0.0, 0.0);\n"
   "    else v_color = vec3(0.0, 1.0, 0.0);\n"
   "}\n";

static const char vs_if_eq_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_three;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    if (one == ui_three) v_color = vec3(1.0, 0.0, 0.0);\n"
   "    else v_color = vec3(0.0, 1.0, 0.0);\n"
   "}\n";

static const char vs_if_ne_src[] =
   "attribute highp vec4 a_position;\n"
   "attribute mediump float a_one;\n"
   "varying mediump vec3 v_color;\n"
   "uniform mediump int ui_three;\n"
   "void main()\n"
   "{\n"
   "    gl_Position = a_position;\n"
   "    mediump int one = int(a_one + 0.5);\n"
   "    if (one != ui_three) v_color = vec3(1.0, 0.0, 0.0);\n"
   "    else v_color = vec3(0.0, 1.0, 0.0);\n"
   "}\n";

enum probe_draw {
   DRAW_QUAD = 0,
   DRAW_GRID = 1,
};

struct variant {
   const char *name;
   const char *vs;
   const char *uniform_name;
   int uniform_value;
   float a_one;
   enum probe_draw draw;
   unsigned char want[4];
};

static const struct variant variants[] = {
   {"a_one_to_int", vs_a_src, NULL, 0, 1.0f, DRAW_QUAD, {EXPECT_A_R, EXPECT_A_G, EXPECT_A_B, EXPECT_ALPHA}},
   {"b_imul", vs_b_src, UNIFORM_THREE, LOOP_BOUND, 1.0f, DRAW_QUAD, {EXPECT_B_R, EXPECT_B_G, EXPECT_B_B, EXPECT_ALPHA}},
   {"c1_loop_uniform", vs_c1_src, UNIFORM_THREE, LOOP_BOUND, 1.0f, DRAW_QUAD, {EXPECT_C_R, EXPECT_C_G, EXPECT_C_B, EXPECT_ALPHA}},
   {"c2_loop_dynamic", vs_c2_src, UNIFORM_THREE, LOOP_BOUND, 1.0f, DRAW_QUAD, {EXPECT_C_R, EXPECT_C_G, EXPECT_C_B, EXPECT_ALPHA}},
   {"d_deqp_dynamic", vs_d_src, UNIFORM_THREE, LOOP_BOUND, 1.0f, DRAW_QUAD, {EXPECT_D_R, EXPECT_D_G, EXPECT_D_B, EXPECT_ALPHA}},
   {"d_deqp_dynamic_a0", vs_d_src, UNIFORM_THREE, LOOP_BOUND, 0.0f, DRAW_QUAD, {EXPECT_D0_R, EXPECT_D0_G, EXPECT_D0_B, EXPECT_ALPHA}},
   {"e_const101_quad", vs_const_101_src, NULL, 0, 1.0f, DRAW_QUAD, {EXPECT_101_R, EXPECT_101_G, EXPECT_101_B, EXPECT_ALPHA}},
   {"f_const101_grid", vs_const_101_src, NULL, 0, 1.0f, DRAW_GRID, {EXPECT_101_R, EXPECT_101_G, EXPECT_101_B, EXPECT_ALPHA}},
   {"g_const3_grid", vs_const_3_src, NULL, 0, 1.0f, DRAW_GRID, {EXPECT_3_R, EXPECT_3_G, EXPECT_3_B, EXPECT_ALPHA}},
   {"h_dyn101_quad", vs_dyn_101_src, UNIFORM_101, LOOP_BOUND_101, 1.0f, DRAW_QUAD, {EXPECT_101_R, EXPECT_101_G, EXPECT_101_B, EXPECT_ALPHA}},
   {"i_dyn101_grid", vs_dyn_101_src, UNIFORM_101, LOOP_BOUND_101, 1.0f, DRAW_GRID, {EXPECT_101_R, EXPECT_101_G, EXPECT_101_B, EXPECT_ALPHA}},
   {"j_dyn3_grid", vs_dyn_101_src, UNIFORM_101, LOOP_BOUND, 1.0f, DRAW_GRID, {EXPECT_3_R, EXPECT_3_G, EXPECT_3_B, EXPECT_ALPHA}},
   {"k_const101_tiny_grid", vs_const_101_tiny_src, NULL, 0, 1.0f, DRAW_GRID, {EXPECT_RED_R, EXPECT_RED_G, EXPECT_RED_B, EXPECT_ALPHA}},
   {"l_if_lt", vs_if_lt_src, UNIFORM_THREE, LOOP_BOUND, 1.0f, DRAW_QUAD, {EXPECT_RED_R, EXPECT_RED_G, EXPECT_RED_B, EXPECT_ALPHA}},
   {"m_if_ge", vs_if_ge_src, UNIFORM_THREE, LOOP_BOUND, 1.0f, DRAW_QUAD, {EXPECT_GREEN_R, EXPECT_GREEN_G, EXPECT_GREEN_B, EXPECT_ALPHA}},
   {"n_if_eq", vs_if_eq_src, UNIFORM_THREE, LOOP_BOUND, 3.0f, DRAW_QUAD, {EXPECT_RED_R, EXPECT_RED_G, EXPECT_RED_B, EXPECT_ALPHA}},
   {"o_if_ne", vs_if_ne_src, UNIFORM_THREE, LOOP_BOUND, 1.0f, DRAW_QUAD, {EXPECT_RED_R, EXPECT_RED_G, EXPECT_RED_B, EXPECT_ALPHA}},
};

static GLuint
make_shader(GLenum type, const char *src, const char *name)
{
   GLuint sh = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(sh, 1, &src, NULL);
   glCompileShader(sh);
   glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];

      glGetShaderInfoLog(sh, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_loop544: %s shader compile failed: %s\n", name, log);
   }
   return sh;
}

static GLuint
make_program(const char *vs, const char *name)
{
   GLuint vsh = make_shader(GL_VERTEX_SHADER, vs, name);
   GLuint fsh = make_shader(GL_FRAGMENT_SHADER, fs_src, name);
   GLuint prog = glCreateProgram();
   GLint ok = 0;

   glAttachShader(prog, vsh);
   glAttachShader(prog, fsh);
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[512];

      glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_loop544: %s program link failed: %s\n", name, log);
   }
   glDeleteShader(vsh);
   glDeleteShader(fsh);
   return prog;
}

static void
make_grid(GLfloat *pos, GLfloat *coords, GLfloat *one, GLushort *idx)
{
   const unsigned side = PROBE_GRID_VERTS_PER_SIDE;
   unsigned v = 0;

   for (unsigned y = 0; y < side; y++) {
      for (unsigned x = 0; x < side; x++, v++) {
         pos[v * 4 + 0] = PROBE_GRID_X_MIN +
            (PROBE_GRID_X_MAX - PROBE_GRID_X_MIN) * (float)x / (float)PROBE_GRID_CELLS;
         pos[v * 4 + 1] = PROBE_GRID_Y_MIN +
            (PROBE_GRID_Y_MAX - PROBE_GRID_Y_MIN) * (float)y / (float)PROBE_GRID_CELLS;
         pos[v * 4 + 2] = 0.0f;
         pos[v * 4 + 3] = 1.0f;
         coords[v * 4 + 0] = COORD_R;
         coords[v * 4 + 1] = COORD_G;
         coords[v * 4 + 2] = COORD_B;
         coords[v * 4 + 3] = COORD_A;
         one[v] = 1.0f;
      }
   }
   unsigned k = 0;
   for (unsigned y = 0; y < PROBE_GRID_CELLS; y++) {
      for (unsigned x = 0; x < PROBE_GRID_CELLS; x++) {
         GLushort i00 = (GLushort)(y * side + x);
         GLushort i10 = (GLushort)(y * side + x + 1);
         GLushort i01 = (GLushort)((y + 1) * side + x);
         GLushort i11 = (GLushort)((y + 1) * side + x + 1);

         idx[k++] = i00;
         idx[k++] = i10;
         idx[k++] = i01;
         idx[k++] = i10;
         idx[k++] = i11;
         idx[k++] = i01;
      }
   }
}

static int
variant_selected(int argc, char **argv, const char *name)
{
   if (argc <= 1)
      return 1;
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], name))
         return 1;
   return 0;
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                  EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, PROBE_SIDE_PX,
                                  EGL_HEIGHT, PROBE_SIDE_PX, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const GLfloat pos[4][4] = {{-1.0f, -1.0f, 0.0f, 1.0f},
                                     {1.0f, -1.0f, 0.0f, 1.0f},
                                     {-1.0f, 1.0f, 0.0f, 1.0f},
                                     {1.0f, 1.0f, 0.0f, 1.0f}};
   static const GLfloat coords[4][4] = {{COORD_R, COORD_G, COORD_B, COORD_A},
                                        {COORD_R, COORD_G, COORD_B, COORD_A},
                                        {COORD_R, COORD_G, COORD_B, COORD_A},
                                        {COORD_R, COORD_G, COORD_B, COORD_A}};
   static const GLushort idx[6] = {0, 1, 2, 2, 1, 3};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint nc = 0;
   unsigned bad = 0;
   GLfloat *grid_pos = calloc(PROBE_GRID_VERTS * 4, sizeof(GLfloat));
   GLfloat *grid_coords = calloc(PROBE_GRID_VERTS * 4, sizeof(GLfloat));
   GLfloat *grid_one = calloc(PROBE_GRID_VERTS, sizeof(GLfloat));
   GLushort *grid_idx = calloc(PROBE_GRID_INDICES, sizeof(GLushort));

   printf("sgx_loop544: %s=%s\n", ENV_NATIVE_INTS,
          getenv(ENV_NATIVE_INTS) ? getenv(ENV_NATIVE_INTS) : "(unset)");
   if (!grid_pos || !grid_coords || !grid_one || !grid_idx) {
      fprintf(stderr, "sgx_loop544: out of memory\n");
      return 2;
   }
   make_grid(grid_pos, grid_coords, grid_one, grid_idx);
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_loop544: no EGL config\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_loop544: no context\n");
      return 2;
   }
   glDisable(GL_DITHER);
   glViewport(0, 0, PROBE_SIDE_PX, PROBE_SIDE_PX);

   for (unsigned v = 0; v < sizeof(variants) / sizeof(variants[0]); v++) {
      const struct variant *va = &variants[v];
      if (!variant_selected(argc, argv, va->name))
         continue;
      GLuint prog = make_program(va->vs, va->name);
      GLint pos_loc = glGetAttribLocation(prog, "a_position");
      GLint coords_loc = glGetAttribLocation(prog, "a_coords");
      GLint one_loc = glGetAttribLocation(prog, "a_one");
      GLint uni_loc = va->uniform_name ? glGetUniformLocation(prog, va->uniform_name) : -1;
      GLfloat one_vals[4] = {va->a_one, va->a_one, va->a_one, va->a_one};
      unsigned char px[4] = {0, 0, 0, 0};
      int pass = 1;
      GLenum err;

      glUseProgram(prog);
      if (uni_loc >= 0)
         glUniform1i(uni_loc, va->uniform_value);
      glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      if (pos_loc >= 0) {
         glEnableVertexAttribArray((GLuint)pos_loc);
         glVertexAttribPointer((GLuint)pos_loc, 4, GL_FLOAT, GL_FALSE, 0,
                               va->draw == DRAW_GRID ? grid_pos : (const GLfloat *)pos);
      }
      if (coords_loc >= 0) {
         glEnableVertexAttribArray((GLuint)coords_loc);
         glVertexAttribPointer((GLuint)coords_loc, 4, GL_FLOAT, GL_FALSE, 0,
                               va->draw == DRAW_GRID ? grid_coords : (const GLfloat *)coords);
      }
      if (one_loc >= 0) {
         glEnableVertexAttribArray((GLuint)one_loc);
         glVertexAttribPointer((GLuint)one_loc, 1, GL_FLOAT, GL_FALSE, 0,
                               va->draw == DRAW_GRID ? grid_one : one_vals);
      }
      while (glGetError() != GL_NO_ERROR)
         ;
      if (va->draw == DRAW_GRID)
         glDrawElements(GL_TRIANGLES, PROBE_GRID_INDICES, GL_UNSIGNED_SHORT, grid_idx);
      else
         glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
      glFinish();
      err = glGetError();
      glReadPixels(PROBE_PIXEL, PROBE_PIXEL, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned c = 0; c < 4; c++) {
         int d = (int)px[c] - (int)va->want[c];

         if (d < 0)
            d = -d;
         if (d > COLOR_TOL)
            pass = 0;
      }
      if (err != GL_NO_ERROR)
         pass = 0;
      printf("%-22s want %3u,%3u,%3u,%3u got %3u,%3u,%3u,%3u %s (glGetError %#x)\n",
             va->name, va->want[0], va->want[1], va->want[2], va->want[3],
             px[0], px[1], px[2], px[3], pass ? "PASS" : "FAIL", err);
      bad += !pass;
      if (pos_loc >= 0)
         glDisableVertexAttribArray((GLuint)pos_loc);
      if (coords_loc >= 0)
         glDisableVertexAttribArray((GLuint)coords_loc);
      if (one_loc >= 0)
         glDisableVertexAttribArray((GLuint)one_loc);
      glDeleteProgram(prog);
   }
   free(grid_pos);
   free(grid_coords);
   free(grid_one);
   free(grid_idx);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   eglTerminate(dpy);
   printf("sgx_loop544: %u of %zu variants failed\n", bad,
          sizeof(variants) / sizeof(variants[0]));
   return bad ? 1 : 0;
}
