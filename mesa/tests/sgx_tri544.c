/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_tri544: the SGX544's first Mesa triangle, and the cases that came after it. Clears an N x N RGBA texture (stored BGRA8888;
 * size=N, 64 by default, 128 or 256) to blue through an FBO, draws one red
 * triangle (8,8) (F,8) (8,F) with a constant-color program, reads the
 * pixels back and counts them. F is the far vertex of the blit's working
 * draw at that size: 60 at 64, 120 at 128, 250 at 256 (sgx544-a31.md
 * rounds 14, 15 and 25-27). 256 crosses all four macrotiles, which takes
 * the per-core region arrays. "full" draws (0,0) (2N,0) (0,2N) instead,
 * which covers every pixel and so every macrotile ("full=K": (KN,0) and
 * (0,KN), far past the target, which the TA clips; "slope=K" SLOPE_IN's).
 *
 * The vertex shader passes gl_Position through, and the TA maps it
 * to the target with the viewport (glViewport, gallium's scale and
 * translate), so the triangle's corners go in as clip coordinates: x and y
 * from the pixel as 2 * px / N - 1 (exact in binary), times w. z=<f> is the
 * window depth, 0.5 by default, the depth of the hardware's own working draw
 * of this triangle (the blit's j1, vz 0.5; 1.0, the far plane, drew 1404
 * pixels in sgx544-a31.md round 21), which comes in as 2 * z - 1 under the
 * default depth range. w=<f> (default 1) scales every clip coordinate and w
 * by f: the triangle must not move (the TA divides by w). w1 takes w
 * from the program, a literal 1.0, instead of the attribute. "uniform" takes the
 * color (red) from a fragment uniform and adds a vertex uniform (zero) to the
 * position: the programs are made for those values. By default the
 * draw is glDrawElements with the indices 1, 0, 2, the order the
 * hardware's own run drew this triangle in (sgx544-a31.md, round 14);
 * "arrays" draws 0, 1, 2 with glDrawArrays instead (the other winding);
 * "strip" and "fan" draw the same three vertices as a 3-vertex triangle
 * strip or fan (the triangle "arrays" draws, one draw each, the expected
 * pixels unchanged).
 * The varying modes check every pixel against the interpolated values
 * (SGX_TRI544_TOL, default 2): "color" a highp vec4 color, "mediump" the
 * same at mediump, "vec2" a vec2 as red and green, "three2" a vec3 times a vec2
 * (the second set at an odd pa register), "two" a vec4 color times
 * a vec2 (two sets), "two4" two vec4s summed, "lit" kmscube's lit vertex
 * program over the whole target (see vs_lit_src). "draw4" draws the triangle
 * three times and then a fourth triangle over the whole target (every pixel
 * red); "draw8" draws eight triangles in one frame, each its own color and
 * place (see DRAW8_*), and checks every pixel; "cull=back|front|none" (with
 * "cw" for glFrontFace(GL_CW)) draws a CCW and a CW triangle the same way
 * with that face culled; "depth=less|lequal" (with "dmask=0", "cdepth=<f>")
 * draws three overlapping triangles at different depths (see DEPTH_*).
 *
 *   sgx_tri544 [size=N|WxH] [full|full=K|slope=K] [frames=N] [arrays] [strip] [fan] [far=N] [z=<f>] [w=<f>]
 *              [w1] [uniform] [clear] [color|mediump|vec2|two|two4|three2|lit] [draw4|draw8]
 *              [cull=back|front|none [cw]] [depth=less|lequal [dmask=0] [cdepth=<f>]]
 *   sgx_tri544 tex=rgba8888|rgb888|565|4444|5551|la|l|a|etc1 [filter=nearest|linear]
 *              [wrap=repeat|mirror|clamp] [size=WxH] [mips]   [op=mul|dep|col|colm] [dep]   (the textured quad, see "tex=" below)
 *
 * Prints the pixels that differ from the clear color, the ones of the
 * triangle's color, and their box, then each row whose run differs from
 * the expected one. With legs of L = F - 8 pixels the fill rule takes
 * L (L - 1) / 2 pixels, box (8,8)-(F-2,F-2): 1326 and (8,8)-(58,58) at 64,
 * 6216 at 128, 29161 at 256; "full" takes N * N, box (0,0)-(N-1,N-1). Exit
 * 0 when that many differ and all of them are red. Rows are counted from
 * the top of the target's memory: (8,5)-(58,55) at 64 would be the
 * triangle read upside down.
 */

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <gbm.h>

#define SIZE_PX_DEFAULT 64
#define SIZE_PX_MAX    2048 /* a side: the panel's width */
#define TRI_NEAR_PX    8   /* the triangle's corner, x and y */
/* the last pixel inside a hypotenuse whose far vertex is at F: F - 2 */
#define TRI_HI_INSET   2
#define FULL_SCALE     2   /* "full": legs of twice the viewport */
/* each size and its far vertex, the blit's; any other target, square or not,
 * has its far vertex FAR_INSET_PX inside its shorter side */
static const struct {
   unsigned px, far;
} sizes[] = {{64, 60}, {128, 120}, {256, 250}};
#define FAR_INSET_PX   6
#define TILE_PX        32  /* a failed run's map: one character a render tile */
#define MAP_COLS_MAX   64
#define PROBE_PX       16  /* the pixel printed besides (0,0) */
#define ROWS_SHOWN_MAX 16
#define DEFAULT_Z      0.5f
/* the clip coordinate of window pixel p of a target n wide, the default
 * viewport inverted (x = (clip + 1) * n / 2), times w; a dyadic number for the
 * sizes here, so the viewport maps it back exactly */
#define CLIP_PER_PX_SCALE 2.0f
#define DEFAULT_W         1.0f

static const char vs_src[] =
   "attribute vec4 a_pos;\n"
   "void main() { gl_Position = a_pos; }\n";
static const char vs_w1_src[] =
   "attribute vec4 a_pos;\n"
   "void main() { gl_Position = vec4(a_pos.xyz, 1.0); }\n";
/* "uniform": the color from a fragment uniform and a position offset from a vertex
 * one (zero), loaded as the draw's values */
static const char vs_uni_src[] =
   "attribute vec4 a_pos;\n"
   "uniform vec4 u_off;\n"
   "void main() { gl_Position = a_pos + u_off; }\n";
static const char fs_uni_src[] =
   "precision highp float;\n"
   "uniform vec4 u_color;\n"
   "void main() { gl_FragColor = u_color; }\n";
static const char fs_src[] =
   "precision mediump float;\n"
   "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";
/* "blend=": the stock blend scenes' color, over the clear (0, 0, 0.5, 1) */
static const char fs_blend_src[] =
   "precision highp float;\n"
   "void main() { gl_FragColor = vec4(1.0, 0.25, 0.0, 0.5); }\n";
/* "color": a per-vertex color, one highp vec4 varying */
static const char vs_col_src[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a_v0;\n"
   "varying vec4 v0;\n"
   "void main() { gl_Position = a_pos; v0 = a_v0; }\n";
static const char fs_col_src[] =
   "precision highp float;\n"
   "varying vec4 v0;\n"
   "void main() { gl_FragColor = v0; }\n";
/* "two": a vec4 color and a vec2 that scales its red and green (two sets:
 * two DOUTIs, sgx544-a31.md round 34) */
static const char vs_two_src[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a_v0;\n"
   "attribute vec4 a_v1;\n"
   "varying vec4 v0;\n"
   "varying vec2 v1;\n"
   "void main() { gl_Position = a_pos; v0 = a_v0; v1 = a_v1.xy; }\n";
static const char fs_two_src[] =
   "precision highp float;\n"
   "varying vec4 v0;\n"
   "varying vec2 v1;\n"
   "void main() { gl_FragColor = v0 * vec4(v1, 1.0, 1.0); }\n";
/* "two4": two highp vec4 varyings, summed */
static const char vs_two4_src[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a_v0;\n"
   "attribute vec4 a_v1;\n"
   "varying vec4 v0;\n"
   "varying vec4 v1;\n"
   "void main() { gl_Position = a_pos; v0 = a_v0; v1 = a_v1; }\n";
static const char fs_two4_src[] =
   "precision highp float;\n"
   "varying vec4 v0;\n"
   "varying vec4 v1;\n"
   "void main() { gl_FragColor = v0 + v1; }\n";
/* "three2": a vec3 color and a vec2 that scales its red and green: the
 * second set's two registers start at pa3, an odd register (sgx544-a31.md,
 * the open issue of a fifth iterated register) */
static const char vs_three2_src[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a_v0;\n"
   "attribute vec4 a_v1;\n"
   "varying vec3 v0;\n"
   "varying vec2 v1;\n"
   "void main() { gl_Position = a_pos; v0 = a_v0.xyz; v1 = a_v1.xy; }\n";
static const char fs_three2_src[] =
   "precision highp float;\n"
   "varying vec3 v0;\n"
   "varying vec2 v1;\n"
   "void main() { gl_FragColor = vec4(v0 * vec3(v1, 1.0), 1.0); }\n";
/* "vec2": one vec2 varying as red and green */
static const char vs_vec2_src[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a_v0;\n"
   "varying vec2 v0;\n"
   "void main() { gl_Position = a_pos; v0 = a_v0.xy; }\n";
static const char fs_vec2_src[] =
   "precision highp float;\n"
   "varying vec2 v0;\n"
   "void main() { gl_FragColor = vec4(v0, 0.25, 1.0); }\n";
/* "mediump": "color" at mediump in the fragment program */
static const char fs_med_src[] =
   "precision mediump float;\n"
   "varying vec4 v0;\n"
   "void main() { gl_FragColor = v0; }\n";

/* "skip=a|b|c|d": the vertex program writes three varyings from one attribute,
 * v_in0 = a_v0, v_in1 = a_v0.yzwx, v_in2 = a_v0.zwxy; the fragment program reads a
 * subset that is not a prefix (a: v_in1 alone, b: v_in2 alone, c: v_in0 and v_in2) or
 * all three (d), and rebuilds a_v0 from it, so "color"'s reference holds. */
static const char vs_skip_src[] =
   "attribute vec4 a_pos;\nattribute vec4 a_v0;\n"
   "varying vec4 v_in0;\nvarying vec4 v_in1;\nvarying vec4 v_in2;\n"
   "void main() { gl_Position = a_pos; v_in0 = a_v0; v_in1 = a_v0.yzwx; v_in2 = a_v0.zwxy; }\n";
#define SKIP_FS_HEAD "precision highp float;\nvarying vec4 v_in0;\nvarying vec4 v_in1;\nvarying vec4 v_in2;\n"
static const char *const fs_skip_src[] = {
   SKIP_FS_HEAD "void main() { gl_FragColor = v_in1.wxyz; }\n",
   SKIP_FS_HEAD "void main() { gl_FragColor = v_in2.zwxy; }\n",
   SKIP_FS_HEAD "void main() { gl_FragColor = vec4(v_in0.xy, v_in2.xy); }\n",
   SKIP_FS_HEAD "void main() { gl_FragColor = vec4(v_in0.x, v_in1.x, v_in2.x, v_in0.w); }\n",
};
#define SKIP_VARIANTS (sizeof(fs_skip_src) / sizeof(fs_skip_src[0]))

/* "window=K": a vertex program of K vec4 temporaries, all live at once (defined
 * in order, summed in reverse), so its vertex task window is about 8 attribute
 * dwords + 4K temporaries. t_i = a_v0 * f_i + c_i, f_i alternating
 * WINDOW_F_LOW/WINDOW_F_HIGH and c_i i * WINDOW_C_STEP;
 * v0 = (sum t_i - sum c_i) / sum f_i, which is a_v0 again, so a
 * register the window loses shows as a wrong color. */
#define WINDOW_VEC4S_MIN  2u
#define WINDOW_VEC4S_MAX  16u
#define WINDOW_SRC_BYTES  8192u
#define WINDOW_F_LOW      0.5f
#define WINDOW_F_HIGH     1.5f
#define WINDOW_C_STEP     0.0625f

static const char *
vs_window_src(unsigned k)
{
   static char src[WINDOW_SRC_BYTES];
   size_t n = 0;
   float c_sum = 0.0f, f_sum = 0.0f;

   n += snprintf(src + n, sizeof(src) - n,
                 "attribute vec4 a_pos;\nattribute vec4 a_v0;\nvarying vec4 v0;\n"
                 "void main() {\n  gl_Position = a_pos;\n");
   for (unsigned i = 0; i < k; i++) {
      float f = (i & 1) ? WINDOW_F_HIGH : WINDOW_F_LOW, c = i * WINDOW_C_STEP;

      c_sum += c;
      f_sum += f;
      n += snprintf(src + n, sizeof(src) - n,
                    "  vec4 t%u = a_v0 * %.4f + vec4(%.4f, %.4f, %.4f, %.4f);\n", i, f, c,
                    c + WINDOW_C_STEP, c + 2 * WINDOW_C_STEP, c + 3 * WINDOW_C_STEP);
   }
   n += snprintf(src + n, sizeof(src) - n, "  vec4 s = t%u;\n", k - 1);
   for (unsigned i = k - 1; i-- > 0;)
      n += snprintf(src + n, sizeof(src) - n, "  s += t%u;\n", i);
   snprintf(src + n, sizeof(src) - n,
            "  v0 = (s - vec4(%.4f, %.4f, %.4f, %.4f)) * %.8f;\n}\n", c_sum,
            c_sum + k * WINDOW_C_STEP, c_sum + 2 * k * WINDOW_C_STEP,
            c_sum + 3 * k * WINDOW_C_STEP, 1.0 / f_sum);
   return src;
}

/* How a mode makes the color of its interpolated sets. */
enum vary_mode {
   VARY_NONE,
   VARY_COLOR,  /* "color", "mediump": set 0 */
   VARY_TWO,     /* set 0 times (set 1's x, y, 1, 1) */
   VARY_TWO4,    /* set 0 + set 1 */
   VARY_VEC2,    /* (set 0's x, y, 0.25, 1) */
   VARY_THREE2,  /* (set 0 times (set 1's x, y, 1), 1) */
};
#define VEC2_BLUE  0.25f

/* the varyings' values at the three vertices (8,8), (F,8), (8,F), set by set:
 * "color", "mediump" and "vec2" take set 0, "two" and "two4" both. None of the
 * pixels can come out as the clear (alpha below 1 towards the third vertex, or
 * blue 0.25). */
#define VARY_SETS_MAX 2
static const GLfloat vary_color[VARY_SETS_MAX][3][4] = {
   {{1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 0.5f}},
   {{0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 0.0f}},
};
static const GLfloat vary_med[VARY_SETS_MAX][3][4] = {
   {{0.0f, 0.75f, 0.25f, 1.0f}, {0.5f, 0.0f, 1.0f, 0.75f}, {1.0f, 0.5f, 0.0f, 1.0f}},
   {{0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 0.0f}},
};
static const GLfloat vary_two[VARY_SETS_MAX][3][4] = {
   {{1.0f, 1.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 0.0f, 1.0f, 0.5f}},
   {{0.25f, 1.0f, 0.0f, 0.0f}, {1.0f, 0.5f, 0.0f, 0.0f}, {0.5f, 0.0f, 0.0f, 0.0f}},
};
static const GLfloat vary_two4[VARY_SETS_MAX][3][4] = {
   {{0.5f, 0.0f, 0.0f, 0.5f}, {0.0f, 0.5f, 0.0f, 0.5f}, {0.0f, 0.0f, 0.5f, 0.25f}},
   {{0.0f, 0.0f, 0.5f, 0.5f}, {0.5f, 0.0f, 0.0f, 0.5f}, {0.0f, 0.5f, 0.0f, 0.25f}},
};
static const GLfloat vary_vec2[VARY_SETS_MAX][3][4] = {
   {{0.75f, 0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f, 0.0f}, {0.25f, 0.5f, 0.0f, 0.0f}},
   {{0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 0.0f}},
};
/* "lit": kmscube's smooth-shaded vertex program (two mat4 uniforms, a
 * position, a vec3 normal and a color; a diffuse light), with "full"'s
 * geometry so every pixel is covered. The matrices are dense (LIT_MVP_*,
 * LIT_MV): the positions handed in are the clip corners times the
 * projection's inverse, so it maps them back; the reference lights each
 * vertex on the CPU the same way and interpolates the result. */
static const char vs_lit_src[] =
   "uniform mat4 u_mv;\n"
   "uniform mat4 u_mvp;\n"
   "attribute vec4 a_pos;\n"
   "attribute vec3 a_v1;\n"
   "attribute vec4 a_v0;\n"
   "vec4 lightSource = vec4(2.0, 2.0, 20.0, 0.0);\n"
   "varying vec4 v0;\n"
   "void main() {\n"
   "   gl_Position = u_mvp * a_pos;\n"
   "   mat3 normalMatrix = mat3(u_mv);\n"
   "   vec3 vEyeNormal = normalMatrix * a_v1;\n"
   "   vec4 vPosition4 = u_mv * a_pos;\n"
   "   vec3 vPosition3 = vPosition4.xyz / vPosition4.w;\n"
   "   vec3 vLightDir = normalize(lightSource.xyz - vPosition3);\n"
   "   float diff = max(0.0, dot(vEyeNormal, vLightDir));\n"
   "   v0 = vec4(diff * a_v0.rgb, 1.0);\n"
   "}\n";
#define LIT_N 4
/* the projection: the identity plus LIT_MVP_FILL in every element */
#define LIT_MVP_FILL 0.0625
static const float lit_light[3] = {2.0f, 2.0f, 20.0f};
/* the model-view, column-major as glUniformMatrix4fv takes it */
static const GLfloat lit_mv[LIT_N * LIT_N] = {
   0.75f, 0.25f, -0.5f, 0.0f, -0.25f, 0.875f, 0.125f, 0.0f,
   0.5f, -0.125f, 0.75f, 0.0f, 0.25f, -0.5f, -4.0f, 1.0f,
};
/* the attributes: set 0 the colors, set 1 the normals */
static const GLfloat lit_attr[2][3][4] = {
   {{1.0f, 0.5f, 0.25f, 1.0f}, {0.25f, 1.0f, 0.5f, 1.0f}, {0.5f, 0.25f, 1.0f, 1.0f}},
   {{0.0f, 0.0f, 1.0f, 0.0f}, {0.6f, 0.0f, 0.8f, 0.0f}, {0.0f, 0.6f, 0.8f, 0.0f}},
};

/* the inverse of the n x n matrix m (row-major), by Gauss-Jordan */
static void
lit_invert(double m[LIT_N][LIT_N], double inv[LIT_N][LIT_N])
{
   for (unsigned r = 0; r < LIT_N; r++)
      for (unsigned c = 0; c < LIT_N; c++)
         inv[r][c] = r == c;
   for (unsigned c = 0; c < LIT_N; c++) {
      double piv = m[c][c];

      for (unsigned k = 0; k < LIT_N; k++)
         m[c][k] /= piv, inv[c][k] /= piv;
      for (unsigned r = 0; r < LIT_N; r++) {
         double f = m[r][c];

         if (r == c)
            continue;
         for (unsigned k = 0; k < LIT_N; k++)
            m[r][k] -= f * m[c][k], inv[r][k] -= f * inv[c][k];
      }
   }
}

/* the color kmscube's program gives a vertex at position p, normal n,
 * color col */
static void
lit_vertex(const GLfloat p[4], const GLfloat n[4], const GLfloat col[4], GLfloat out[4])
{
   float e[3], q[4], l[3], len = 0.0f, diff = 0.0f;

   for (unsigned r = 0; r < LIT_N; r++) {
      q[r] = 0.0f;
      for (unsigned k = 0; k < LIT_N; k++)
         q[r] += lit_mv[k * LIT_N + r] * p[k];
   }
   for (unsigned r = 0; r < 3; r++) {
      e[r] = 0.0f;
      for (unsigned k = 0; k < 3; k++)
         e[r] += lit_mv[k * LIT_N + r] * n[k];
      l[r] = lit_light[r] - q[r] / q[3];
      len += l[r] * l[r];
   }
   len = sqrtf(len);
   for (unsigned r = 0; r < 3; r++)
      diff += e[r] * l[r] / len;
   diff = diff > 0.0f ? diff : 0.0f;
   for (unsigned r = 0; r < 3; r++)
      out[r] = diff * col[r];
   out[3] = 1.0f;
}

/* a channel may be off by this much from the reference (the pack's rounding,
 * the interpolation's precision); SGX_TRI544_TOL overrides it */
#define VARY_TOL_DEFAULT 2

/* x, y (pixels), z (set from z=), w; x and y set from the size */
static GLfloat verts[4][4] = {
   {0, 0, DEFAULT_Z, 1.0f},
   {0, 0, DEFAULT_Z, 1.0f},
   {0, 0, DEFAULT_Z, 1.0f},
   {0, 0, DEFAULT_Z, 1.0f},
};
static const GLushort indices[3] = {1, 0, 2};
/* "full" past the TA's coordinate range: two triangles over the target, the
 * fourth vertex its far corner */
static const GLushort quad_indices[6] = {1, 0, 2, 1, 2, 3};
#define QUAD_VERTS 4
/* the TA takes window coordinates below this; past it a vertex is clamped, not
 * clipped (sgx544-a31.md round 32), so "full"'s one triangle of legs
 * FULL_SCALE * vp serves viewports to 1024. "full=K" draws the one triangle
 * with legs of K * vp whatever the size: the TA clips (round 38), so K = 64
 * puts two vertices far past that range and must still cover every pixel */
#define TA_COORD_PX_MAX 3072
/* "slope=K": the triangle (0,0), (K vp, K vp / 2), (0, K vp), its first edge
 * y = x / 2 from a vertex far past the target, so a vertex clamped to the TA's
 * range instead of clipped moves the edge inside it (K = 2 stays in range).
 * A pixel is in when its center is above the edge: y + 1/2 > (x + 1/2) / 2,
 * x <= 2y (never on it); the far edge is past the target for K >= 2 */
#define SLOPE_IN(x, y) ((x) <= 2 * (y))
static const unsigned char red_px[4] = {255, 0, 0, 255};
static const unsigned char clear_px[4] = {0, 0, 255, 255};

/* "draw8": eight draws of the uniform program in one frame, each its own
 * color (u_color) and offset (u_off), the triangle moved into one cell of
 * a 4 x 2 grid over the target, DRAW8_INSET pixels inside the cell, legs as
 * long as the smaller side less twice that. Every pixel is checked: inside a
 * cell's triangle (the fill rule's dx + dy <= L - 2) its draw's color,
 * elsewhere the clear. */
#define DRAW8_DRAWS    8
#define DRAW8_COLS     4
#define DRAW8_ROWS     2
#define DRAW8_INSET    2
#define DRAW8_LEGS_MIN 4
static const GLfloat draw8_color[DRAW8_DRAWS][4] = {
   {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 1.0f},
   {1.0f, 0.0f, 1.0f, 1.0f}, {0.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f},
   {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 0.0f},
};

/* "depth=less|lequal" ("dmask=0" depth writes off, "cdepth=<f>" the clear
 * depth, default 1.0): a depth buffer, a color and depth clear, then three
 * overlapping triangles of the uniform program, each its own color, place
 * (DEPTH_OFF_*, in sixteenths of the target) and depth. Legs are
 * DEPTH_LEGS_NUM / DEPTH_LEGS_DEN of the target, DEPTH_INSET pixels inside
 * the place. Every pixel is checked against the test run on the CPU: the
 * clear, then each draw in order where it covers the pixel and passes. */
#define DEPTH_DRAWS     3
#define DEPTH_INSET     2
#define DEPTH_LEGS_NUM  5
#define DEPTH_LEGS_DEN  8
#define DEPTH_OFF_DEN   16
static const unsigned depth_off[DEPTH_DRAWS][2] = {{0, 0}, {3, 3}, {5, 0}};
/* near first, then a farther one under it, then one at the middle */
static const float depth_z[DEPTH_DRAWS] = {0.25f, 0.75f, 0.5f};
static const GLfloat depth_color[DEPTH_DRAWS][4] = {
   {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f, 1.0f},
};

/* whether a fragment of depth z passes the test against the stored d */
static int
depth_pass(GLenum func, float z, float d)
{
   return func == GL_LESS ? z < d : z <= d;
}

/* "cull=": two draws in draw8's first two cells, the first wound CCW (in GL's
 * window coordinates, y up), the second CW; the culled one draws nothing */
#define CULL_DRAWS 2
static const GLushort cull_ccw_indices[3] = {0, 1, 2};
static const GLushort cull_cw_indices[3] = {0, 2, 1};

/* whether draw d of the cull test is culled: a draw is front facing when its
 * winding is the front face's */
static int
d8_culled(unsigned d, GLenum cull, int front_cw)
{
   int cw = d % 2, front = cw == front_cw;

   return (cull == GL_BACK && !front) || (cull == GL_FRONT && front);
}

/* the RGBA bytes the varyings give at pixel (x, y): each set interpolated
 * at the pixel's center from the corners pv (w is the same at every vertex,
 * so perspective-correct is linear), combined as the mode's program does,
 * clamped to [0, 1] */
static void
vary_ref(enum vary_mode mode, const GLfloat (*vary)[3][4], const float pv[3][2], unsigned x,
         unsigned y, unsigned char out[4])
{
   float cx = x + 0.5f, cy = y + 0.5f;
   float d = (pv[1][0] - pv[0][0]) * (pv[2][1] - pv[0][1]) -
             (pv[2][0] - pv[0][0]) * (pv[1][1] - pv[0][1]);
   float l1 = ((cx - pv[0][0]) * (pv[2][1] - pv[0][1]) - (pv[2][0] - pv[0][0]) * (cy - pv[0][1])) / d;
   float l2 = ((pv[1][0] - pv[0][0]) * (cy - pv[0][1]) - (cx - pv[0][0]) * (pv[1][1] - pv[0][1])) / d;
   float l0 = 1.0f - l1 - l2, s[VARY_SETS_MAX][4];

   for (unsigned k = 0; k < VARY_SETS_MAX; k++)
      for (unsigned c = 0; c < 4; c++)
         s[k][c] = l0 * vary[k][0][c] + l1 * vary[k][1][c] + l2 * vary[k][2][c];
   for (unsigned c = 0; c < 4; c++) {
      float v;

      switch (mode) {
      case VARY_TWO:
         v = s[0][c] * (c < 2 ? s[1][c] : 1.0f);
         break;
      case VARY_TWO4:
         v = s[0][c] + s[1][c];
         break;
      case VARY_THREE2:
         v = c == 3 ? 1.0f : s[0][c] * (c < 2 ? s[1][c] : 1.0f);
         break;
      case VARY_VEC2:
         v = c < 2 ? s[0][c] : c == 2 ? VEC2_BLUE : 1.0f;
         break;
      default:
         v = s[0][c];
         break;
      }
      v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
      out[c] = (unsigned char)(v * 255.0f + 0.5f);
   }
}

/* the largest channel difference of pixel p from the reference */
static unsigned
vary_off(enum vary_mode mode, const GLfloat (*vary)[3][4], const float pv[3][2], unsigned x,
         unsigned y, const unsigned char *p)
{
   unsigned char ref[4];
   unsigned off = 0;

   vary_ref(mode, vary, pv, x, y, ref);
   for (unsigned c = 0; c < 4; c++) {
      unsigned d = p[c] > ref[c] ? p[c] - ref[c] : ref[c] - p[c];

      off = d > off ? d : off;
   }
   return off;
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;
   char log[512];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "sgx_tri544: shader: %s\n", log);
      exit(2);
   }
   return s;
}

/*
 * "tex=": the textured quad (sgx544-a31.md round 45). A texture of the format
 * and size asked for, filled with a hash of its own coordinates (so every texel
 * differs, and every mip level too), is drawn over a TEX_TARGET_PX square target by
 * gl_FragColor = texture2D(s, v0), and every pixel is compared with a CPU
 * sampler working from the texture's own bytes: nearest exactly, linear within
 * one (SGX_TEX544_TOL overrides both). The coordinates run from TEX_UV_LO to
 * TEX_UV_HI over the target (0 to 1 with "mips"), a quarter texel off the
 * edges so that no pixel center sits on one.
 *
 *   sgx_tri544 tex=rgba8888|rgb888|565|4444|5551|la|l|a|etc1 [filter=nearest|linear]
 *              [wrap=repeat|mirror|clamp] [size=WxH] [mips]
 *
 * "mips" draws with the nearest level of the chain, the texture a power of two
 * times the target (size=128x128 reads level 1); every level has its own contents.
 */
#define TEX_TARGET_PX     64
#define TEX_TARGET_MAX_PX 256 /* "target=N" (the dEQP wrap tests draw 256 x 256) */
#define TEX_UV_LO         -0.5f
#define TEX_UV_HI         1.5f
#define TEX_EDGE_SHIFT_TEXELS 0.25f
#define TEX_TOL_NEAREST   0u
#define TEX_TOL_LINEAR    1u
#define TEX_ROWS_SHOWN    8
#define TEX_LEVELS_MAX    14
#define TEX_HASH_MUL_A    0x9e3779b1u
#define TEX_HASH_MUL_B    0x85ebca6bu
#define TEX_HASH_SHIFT    15
#define ETC1_BLOCK_PX     4
#define ETC1_BLOCK_BYTES  8
#define GL_ETC1_RGB8_OES_ 0x8D64

enum tex_kind { TEXK_RGBA8, TEXK_RGB8, TEXK_565, TEXK_4444, TEXK_5551, TEXK_LA, TEXK_L, TEXK_A, TEXK_ETC1 };

static const struct tex_fmt_info {
   const char *name;
   enum tex_kind kind;
   GLenum internal, format, type;
   unsigned bytes; /* per texel, 0 for ETC1 */
} tex_fmts[] = {
   {"rgba8888", TEXK_RGBA8, GL_RGBA, GL_RGBA, GL_UNSIGNED_BYTE, 4},
   {"rgb888", TEXK_RGB8, GL_RGB, GL_RGB, GL_UNSIGNED_BYTE, 3},
   {"565", TEXK_565, GL_RGB, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2},
   {"4444", TEXK_4444, GL_RGBA, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 2},
   {"5551", TEXK_5551, GL_RGBA, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2},
   {"la", TEXK_LA, GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, 2},
   {"l", TEXK_L, GL_LUMINANCE, GL_LUMINANCE, GL_UNSIGNED_BYTE, 1},
   {"a", TEXK_A, GL_ALPHA, GL_ALPHA, GL_UNSIGNED_BYTE, 1},
   {"etc1", TEXK_ETC1, GL_ETC1_RGB8_OES_, 0, 0, 0},
};
#define TEX_FMT_COUNT (sizeof(tex_fmts) / sizeof(tex_fmts[0]))

static const char vs_tex_src[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a_v0;\n"
   "varying vec2 v0;\n"
   "void main() { gl_Position = a_pos; v0 = a_v0.xy; }\n";
static const char fs_tex_src[] =
   "precision highp float;\n"
   "uniform sampler2D s;\n"
   "varying vec2 v0;\n"
   "void main() { gl_FragColor = texture2D(s, v0); }\n";

/* "op=mul": the texel times a constant (arithmetic on a sampled texel: its floats, and the wait
 * that marks them, are the probable bits of usse2-isa.md "A sampled texel as a float");
 * "op=dep" (or "dep"): the coordinate v * 2.0 - 0.5 (a dependent read: smp at a computed coordinate, the texture words loaded by the program). With the default uv range it covers the whole texture */
static const char fs_tex_mul_src[] =
   "precision highp float;\n"
   "uniform sampler2D s;\n"
   "varying vec2 v0;\n"
   "void main() { gl_FragColor = texture2D(s, v0) * vec4(0.5, 1.0, 0.25, 1.0); }\n";
static const char fs_tex_dep_src[] =
   "precision highp float;\n"
   "uniform sampler2D s;\n"
   "varying vec2 v0;\n"
   "void main() { gl_FragColor = texture2D(s, v0 * 2.0 - 0.5); }\n";
/* "op=depbias" and "op=deplod": the computed-coordinate read with a bias of 0 and at lod 0 (the
 * texture has its base level only, so both read the same texels as "op=dep"; smp's bias and lod modes) */
static const char fs_tex_depbias_src[] =
   "precision highp float;\n"
   "uniform sampler2D s;\n"
   "varying vec2 v0;\n"
   "uniform float b;\n"
   "void main() { gl_FragColor = texture2D(s, v0 * 2.0 - 0.5, b); }\n";
static const char fs_tex_deplod_src[] =
   "#version 120\n"
   "#extension GL_ARB_shader_texture_lod : enable\n"
   "uniform sampler2D s;\n"
   "varying vec2 v0;\n"
   "void main() { gl_FragColor = texture2DLod(s, v0 * 2.0 - 0.5, 0.0); }\n";
/* "op=col" and "op=colm": the texel times a per-vertex color varying (a varying iterated beside
 * the sample, sgx544-a31.md round 47): the color is the same at all four corners, so the
 * reference is the multiply of "op=mul"; "colm" declares it mediump */
static const char vs_tex_col_src[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a_v0;\n"
   "attribute vec4 a_c;\n"
   "varying vec2 v0;\n"
   "varying vec4 c;\n"
   "void main() { gl_Position = a_pos; v0 = a_v0.xy; c = a_c; }\n";
static const char fs_tex_col_src[] =
   "precision highp float;\n"
   "uniform sampler2D s;\n"
   "varying vec2 v0;\n"
   "varying vec4 c;\n"
   "void main() { gl_FragColor = texture2D(s, v0) * c; }\n";
static const char fs_tex_colm_src[] =
   "precision mediump float;\n"
   "uniform sampler2D s;\n"
   "varying mediump vec2 v0;\n"
   "varying mediump vec4 c;\n"
   "void main() { gl_FragColor = texture2D(s, v0) * c; }\n";
#define TEX_MUL_K0 0.5f
#define TEX_MUL_K2 0.25f
#define TEX_DEP_SCALE 2.0f
#define TEX_DEP_BIAS  -0.5f
#define TEX_TOL_OP    2u /* a multiply's rounding on top */
enum tex_op { TEXOP_PLAIN, TEXOP_MUL, TEXOP_DEP, TEXOP_COL, TEXOP_COLM, TEXOP_DEPBIAS, TEXOP_DEPLOD };
/* the reads at a computed coordinate: plain, with a zero bias, and at an explicit lod 0 */
#define TEXOP_IS_DEP(o) ((o) == TEXOP_DEP || (o) == TEXOP_DEPBIAS || (o) == TEXOP_DEPLOD)

struct tex_level {
   unsigned w, h;
   unsigned char *raw;    /* what is uploaded */
   unsigned raw_bytes;
   unsigned char *rgba;   /* what a texel reads as, w * h * 4 */
};

static unsigned
tex_hash(unsigned a, unsigned b, unsigned c)
{
   unsigned h = a * TEX_HASH_MUL_A ^ b * TEX_HASH_MUL_B ^ c * TEX_HASH_MUL_A;

   h ^= h >> TEX_HASH_SHIFT;
   h *= TEX_HASH_MUL_B;
   h ^= h >> TEX_HASH_SHIFT;
   return h;
}

static unsigned char
tex_expand(unsigned v, unsigned bits)
{
   /* the hardware widens by bit replication (5-bit 20 is 0xa5) */
   unsigned r = v << (8 - bits);

   for (unsigned s = bits; s < 8; s *= 2)
      r |= r >> s;
   return (unsigned char)r;
}

/* an ETC1 block's 4 x 4 texels: modes, tables and sign extension as the format's definition */
static void
etc1_decode(const unsigned char b[ETC1_BLOCK_BYTES], unsigned char out[16][4])
{
   static const int mod[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
   int diff = b[3] & 2, flip = b[3] & 1, base[2][3];
   unsigned lsb = b[6] << 8 | b[7], msb = b[4] << 8 | b[5];

   if (diff) {
      for (unsigned c = 0; c < 3; c++) {
         int c1 = b[c] >> 3, d = b[c] & 7;

         d -= d >= 4 ? 8 : 0;
         base[0][c] = c1 << 3 | c1 >> 2;
         base[1][c] = (c1 + d) << 3 | (c1 + d) >> 2;
      }
   } else {
      for (unsigned c = 0; c < 3; c++) {
         base[0][c] = (b[c] >> 4) * 17;
         base[1][c] = (b[c] & 15) * 17;
      }
   }
   for (unsigned x = 0; x < ETC1_BLOCK_PX; x++) {
      for (unsigned y = 0; y < ETC1_BLOCK_PX; y++) {
         unsigned i = x * ETC1_BLOCK_PX + y, sub = flip ? y >= 2 : x >= 2;
         unsigned cw = sub ? (b[3] >> 2) & 7 : (b[3] >> 5) & 7;
         int m = mod[cw][(lsb >> i) & 1], neg = (msb >> i) & 1;

         for (unsigned c = 0; c < 3; c++) {
            int v = base[sub][c] + (neg ? -m : m);

            out[y * ETC1_BLOCK_PX + x][c] = v < 0 ? 0 : v > 255 ? 255 : v;
         }
         out[y * ETC1_BLOCK_PX + x][3] = 255;
      }
   }
}

/* the level's upload bytes (hash-filled) and what each texel reads as */
/* "bias=B" (op=depbias): every level of the chain is one solid color, so the level a read chose shows in
 * the pixels; the table is the color of level 0, 1, 2 ... (wrapping) */
#define TEX_SOLID_LEVEL_COLORS 8u
static const unsigned char tex_solid_level[TEX_SOLID_LEVEL_COLORS][4] = {
   {255, 0, 0, 255},   {0, 255, 0, 255},     {0, 0, 255, 255},     {255, 255, 0, 255},
   {0, 255, 255, 255}, {255, 0, 255, 255},   {255, 255, 255, 255}, {128, 128, 128, 255}};
static int tex_solid_levels;

static void
tex_level_make(const struct tex_fmt_info *f, unsigned lvl, struct tex_level *l)
{
   unsigned n = l->w * l->h;

   if (f->kind == TEXK_ETC1) {
      unsigned bw = (l->w + 3) / 4, bh = (l->h + 3) / 4;

      l->raw_bytes = bw * bh * ETC1_BLOCK_BYTES;
      l->raw = malloc(l->raw_bytes);
      for (unsigned i = 0; i < l->raw_bytes; i++)
         l->raw[i] = (unsigned char)tex_hash(i, lvl, 7);
      for (unsigned k = 0; k < bw * bh; k++) {
         unsigned char *b = l->raw + k * ETC1_BLOCK_BYTES;

         for (unsigned c = 0; c < 3 && (b[3] & 2); c++) {
            int c1 = b[c] >> 3, d = b[c] & 7;

            d -= d >= 4 ? 8 : 0;
            if (c1 + d < 0 || c1 + d > 31)
               b[3] &= ~2; /* an overflowing differential block is not valid: individual */
         }
      }
   } else {
      l->raw_bytes = n * f->bytes;
      l->raw = malloc(l->raw_bytes);
      for (unsigned i = 0; i < l->raw_bytes; i++)
         l->raw[i] = (unsigned char)tex_hash(i, lvl, 3);
      if (tex_solid_levels && f->kind == TEXK_RGBA8)
         for (unsigned i = 0; i < n; i++)
            memcpy(l->raw + 4 * i, tex_solid_level[lvl % TEX_SOLID_LEVEL_COLORS], 4);
   }
   l->rgba = malloc(n * 4);
   for (unsigned y = 0; y < l->h; y++) {
      for (unsigned x = 0; x < l->w; x++) {
         unsigned char *o = l->rgba + 4 * (y * l->w + x);
         const unsigned char *p = l->raw + (y * l->w + x) * f->bytes;
         unsigned v = f->bytes == 2 ? p[0] | p[1] << 8 : 0;

         switch (f->kind) {
         case TEXK_RGBA8: memcpy(o, p, 4); break;
         case TEXK_RGB8: memcpy(o, p, 3), o[3] = 255; break;
         case TEXK_565:
            o[0] = tex_expand(v >> 11, 5), o[1] = tex_expand((v >> 5) & 63, 6),
            o[2] = tex_expand(v & 31, 5), o[3] = 255;
            break;
         case TEXK_4444:
            o[0] = tex_expand(v >> 12, 4), o[1] = tex_expand((v >> 8) & 15, 4),
            o[2] = tex_expand((v >> 4) & 15, 4), o[3] = tex_expand(v & 15, 4);
            break;
         case TEXK_5551:
            o[0] = tex_expand(v >> 11, 5), o[1] = tex_expand((v >> 6) & 31, 5),
            o[2] = tex_expand((v >> 1) & 31, 5), o[3] = (v & 1) ? 255 : 0;
            break;
         case TEXK_LA: o[0] = o[1] = o[2] = p[0], o[3] = p[1]; break;
         case TEXK_L: o[0] = o[1] = o[2] = p[0], o[3] = 255; break;
         case TEXK_A: o[0] = o[1] = o[2] = 0, o[3] = p[0]; break;
         case TEXK_ETC1: {
            unsigned char blk[16][4];
            unsigned bw = (l->w + 3) / 4;

            etc1_decode(l->raw + ((y / 4) * bw + x / 4) * ETC1_BLOCK_BYTES, blk);
            memcpy(o, blk[(y % 4) * 4 + x % 4], 4);
            break;
         }
         }
      }
   }
}

/* texel index i of an n-texel side under wrap mode m (GL_REPEAT, GL_MIRRORED_REPEAT, clamp) */
static int
tex_wrap(GLenum m, int i, int n)
{
   if (m == GL_REPEAT)
      return ((i % n) + n) % n;
   if (m == GL_MIRRORED_REPEAT) {
      int k = ((i % (2 * n)) + 2 * n) % (2 * n);

      return k < n ? k : 2 * n - 1 - k;
   }
   return i < 0 ? 0 : i >= n ? n - 1 : i;
}

/*
 * The linear filter on an NPOT texture, as the tablet does it: fitted to 14 whole 64 x 64 images of
 * the 17 x 13 texture (clamp, repeat and mirror, five coordinate ranges), every channel of every
 * pixel exact. Not a float computation:
 *  - the texel position t = u * size, less a hair (TEX_HW_SCALE_BIAS, relative: it settles the ties
 *    the test's positions sit on), is truncated to a fixed point of TEX_HW_FRAC_BITS bits;
 *  - mirror folds that fixed point: in the odd periods of 2 * size texels it is the period's top
 *    less one less the position in it (a bitwise not), so a position of u < 0 reflects as
 *    -1 - X; repeat takes it modulo the period; clamp leaves it;
 *  - less half a texel, its integer part picks the taps (wrapped for repeat, clamped otherwise)
 *    and its top TEX_HW_WEIGHT_BITS fraction bits are the weight (floored);
 *  - the lerp is in fixed point: along x each row (a * (64 - w) + b * w + 32) >> 6, then the same
 *    down y on the two results, each rounded half up.
 * A texture with both sides a power of two takes the exact floats (the 16 x 16 case matches
 * either, its weights being multiples of 1/4: not fitted). The models "alt" compares: exact floats
 * (0); the fixed-point model (1); the weights floored to 1/16 (2), 1/32 (3) and 1/64 (4) of the
 * float position everywhere.
 */
enum tex_alt { TEXALT_EXACT, TEXALT_HW, TEXALT_FLOOR16, TEXALT_FLOOR32, TEXALT_FLOOR64, TEXALT_COUNT };
#define TEX_WEIGHT_STEPS_16 16.0f
#define TEX_WEIGHT_STEPS_32 32.0f
#define TEX_WEIGHT_STEPS_64 64.0f
#define TEX_HW_FRAC_BITS    8    /* any of 6 and up fits; the weight takes the top TEX_HW_WEIGHT_BITS */
#define TEX_HW_WEIGHT_BITS  6
#define TEX_HW_SCALE_BIAS   1e-5 /* 2e-6 to 2e-5 fit */
#define TEX_HW_HALF_TEXEL   (1L << (TEX_HW_FRAC_BITS - 1))

static float
tex_floor_steps(float f, float steps)
{
   return floorf(f * steps) / steps;
}

static long
tex_floor_div(long a, long b)
{
   long q = a / b;

   return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

/* one axis of the hardware model: the two taps and the weight (of the second, 0 to 64) of
 * coordinate p over n texels */
static void
tex_hw_axis(GLenum wrap, float p, int n, int *i0, int *i1, int *w)
{
   const long one = 1L << TEX_HW_FRAC_BITS, period = (long)n * one;
   long x = (long)floor((double)one * p * n * (1.0 - TEX_HW_SCALE_BIAS));

   if (wrap == GL_MIRRORED_REPEAT) {
      long b = tex_floor_div(x, period), in = x - b * period;

      x = (b & 1) ? period - 1 - in : in;
   } else if (wrap == GL_REPEAT) {
      x -= tex_floor_div(x, period) * period;
   }
   long fx = x - TEX_HW_HALF_TEXEL, t0 = tex_floor_div(fx, one), fr = fx - t0 * one;

   *w = (int)(fr >> (TEX_HW_FRAC_BITS - TEX_HW_WEIGHT_BITS));
   *i0 = tex_wrap(wrap, (int)t0, n);
   *i1 = tex_wrap(wrap, (int)t0 + 1, n);
}

static void
tex_sample_hw(const struct tex_level *l, GLenum wrap, float u, float v, float out[4])
{
   const int one = 1 << TEX_HW_WEIGHT_BITS, half = one >> 1;
   int x0, x1, y0, y1, wx, wy;

   tex_hw_axis(wrap, u, l->w, &x0, &x1, &wx);
   tex_hw_axis(wrap, v, l->h, &y0, &y1, &wy);
   for (unsigned c = 0; c < 4; c++) {
      int a = (int)l->rgba[4 * (y0 * l->w + x0) + c], b = (int)l->rgba[4 * (y0 * l->w + x1) + c],
          d = (int)l->rgba[4 * (y1 * l->w + x0) + c], e = (int)l->rgba[4 * (y1 * l->w + x1) + c];
      int top = (a * (one - wx) + b * wx + half) >> TEX_HW_WEIGHT_BITS,
          bottom = (d * (one - wx) + e * wx + half) >> TEX_HW_WEIGHT_BITS;

      out[c] = (float)((top * (one - wy) + bottom * wy + half) >> TEX_HW_WEIGHT_BITS);
   }
}

/* the weight of the higher tap of an axis for the plain floor models */
static float
tex_weight(enum tex_alt alt, float f)
{
   switch (alt) {
   case TEXALT_FLOOR16:
      return tex_floor_steps(f, TEX_WEIGHT_STEPS_16);
   case TEXALT_FLOOR32:
      return tex_floor_steps(f, TEX_WEIGHT_STEPS_32);
   case TEXALT_FLOOR64:
      return tex_floor_steps(f, TEX_WEIGHT_STEPS_64);
   default:
      return f;
   }
}

static int
tex_is_pow2(unsigned n)
{
   return n && !(n & (n - 1));
}

static void
tex_sample_alt(const struct tex_level *l, GLenum wrap, int linear, float u, float v, float out[4],
               enum tex_alt alt)
{
   if (!linear) {
      int x = tex_wrap(wrap, (int)floorf(u * l->w), l->w), y = tex_wrap(wrap, (int)floorf(v * l->h), l->h);

      for (unsigned c = 0; c < 4; c++)
         out[c] = l->rgba[4 * (y * l->w + x) + c];
      return;
   }
   int npot = !tex_is_pow2(l->w) || !tex_is_pow2(l->h);

   if (alt == TEXALT_HW && npot) {
      tex_sample_hw(l, wrap, u, v, out);
      return;
   }
   float fx = u * l->w - 0.5f, fy = v * l->h - 0.5f;
   int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
   float ax = tex_weight(alt, fx - x0), ay = tex_weight(alt, fy - y0);

   for (unsigned c = 0; c < 4; c++) {
      float t[2][2];

      for (unsigned j = 0; j < 2; j++)
         for (unsigned i = 0; i < 2; i++)
            t[j][i] = l->rgba[4 * (tex_wrap(wrap, y0 + j, l->h) * l->w + tex_wrap(wrap, x0 + i, l->w)) + c];
      out[c] = (t[0][0] * (1 - ax) + t[0][1] * ax) * (1 - ay) + (t[1][0] * (1 - ax) + t[1][1] * ax) * ay;
   }
}

static void
tex_sample(const struct tex_level *l, GLenum wrap, int linear, float u, float v, float out[4])
{
   tex_sample_alt(l, wrap, linear, u, v, out, TEXALT_HW);
}

/*
 * "tex=cube": a cube map of RGBA8888 faces, each with its own hash pattern, sampled nearest
 * through textureCube(s, v0) with a vec3 varying (sgx544-a31.md round 47: the PDS takes the
 * vec3). One draw a face, the direction running over the face from -1 to 1 on both axes
 * (GL's face table: the major axis fixed, the other two the face's s and t), compared with a
 * CPU lookup. [size=N] (a power of two, 32 by default; the stock driver hung on a 64 cube
 * with a full chain) [mips] (the level the draw's footprint names, as for 2D). Linear filtering
 * and the seams are not run.
 */
#define CUBE_FACES        6u
#define CUBE_SIZE_DEFAULT 32u
#define CUBE_FACE_HASH    0x51u
#define CUBE_FACE_PX_BASE 3u

static const char vs_cube_src[] =
   "attribute vec4 a_pos;\n"
   "attribute vec4 a_v0;\n"
   "varying vec3 v0;\n"
   "void main() { gl_Position = a_pos; v0 = a_v0.xyz; }\n";
static const char fs_cube_src[] =
   "precision highp float;\n"
   "uniform samplerCube s;\n"
   "varying vec3 v0;\n"
   "void main() { gl_FragColor = textureCube(s, v0); }\n";

/* "dep": the direction scaled by a uniform, so the coordinate is computed and the read is a dependent
 * one (smp.3d, the face picked by the hardware); the scale keeps the face, so the reference is the same */
static const char fs_cube_dep_src[] =
   "precision highp float;\n"
   "uniform samplerCube s;\n"
   "uniform float k;\n"
   "varying vec3 v0;\n"
   "void main() { gl_FragColor = textureCube(s, v0 * k); }\n";

/* the direction of face f for the face's s, t in -1..1 (GL's table) */
static void
cube_dir(unsigned f, float s, float t, float d[3])
{
   switch (f) {
   case 0: d[0] = 1, d[1] = -t, d[2] = -s; break;
   case 1: d[0] = -1, d[1] = -t, d[2] = s; break;
   case 2: d[0] = s, d[1] = 1, d[2] = t; break;
   case 3: d[0] = s, d[1] = -1, d[2] = -t; break;
   case 4: d[0] = s, d[1] = -t, d[2] = 1; break;
   default: d[0] = -s, d[1] = -t, d[2] = -1; break;
   }
}

/* SGX_DEP_RAW: the readback holds the raw bits of a result register, so it is printed, not compared:
 * the first 4 rows by 8 columns, the center, and the last row's first 4 pixels, one RGBA word each (bytes
 * as read back, x then y from the bottom left) */
static void
dump_raw_pixels(const unsigned char *px, unsigned w, unsigned h)
{
   for (unsigned y = 0; y < 4 && y < h; y++) {
      printf("raw row %u:", y);
      for (unsigned x = 0; x < 8 && x < w; x++)
         printf(" %02x%02x%02x%02x", px[4 * (y * w + x)], px[4 * (y * w + x) + 1], px[4 * (y * w + x) + 2],
                px[4 * (y * w + x) + 3]);
      printf("\n");
   }
   {
      const unsigned char *c = px + 4 * ((h / 2) * w + w / 2), *l = px + 4 * ((h - 1) * w);

      printf("raw center: %02x%02x%02x%02x; last row:", c[0], c[1], c[2], c[3]);
      for (unsigned x = 0; x < 4 && x < w; x++)
         printf(" %02x%02x%02x%02x", l[4 * x], l[4 * x + 1], l[4 * x + 2], l[4 * x + 3]);
      printf("\n");
   }
}

static int
cube_main(int argc, char **argv)
{
   unsigned n = CUBE_SIZE_DEFAULT, n_levels = 1, lvl_ref = 0, bad = 0, worst = 0;
   int mips = 0;
   int cube_dep = 0;  /* "dep": a computed direction */
   static unsigned char px[TEX_TARGET_PX * TEX_TARGET_PX * 4];
   static unsigned char *face[CUBE_FACES][TEX_LEVELS_MAX];
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, TEX_TARGET_PX, EGL_HEIGHT, TEX_TARGET_PX, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const GLenum targets[CUBE_FACES] = {
      GL_TEXTURE_CUBE_MAP_POSITIVE_X, GL_TEXTURE_CUBE_MAP_NEGATIVE_X, GL_TEXTURE_CUBE_MAP_POSITIVE_Y,
      GL_TEXTURE_CUBE_MAP_NEGATIVE_Y, GL_TEXTURE_CUBE_MAP_POSITIVE_Z, GL_TEXTURE_CUBE_MAP_NEGATIVE_Z};
   static const GLushort idx[6] = {0, 1, 2, 2, 1, 3};
   const GLfloat quad_pos[4][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1}};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint nc = 0;
   GLuint tex, prog;

   for (int i = 1; i < argc; i++) {
      if (!strncmp(argv[i], "size=", 5))
         n = strtoul(argv[i] + 5, NULL, 10);
      else if (!strcmp(argv[i], "dep"))
         cube_dep = 1;
      else if (!strcmp(argv[i], "mips"))
         mips = 1;
   }
   if (!n || (n & (n - 1)) || n > SIZE_PX_MAX) {
      fprintf(stderr, "usage: sgx_tri544 tex=cube [size=N (a power of two)] [mips]\n");
      return 2;
   }
   if (mips) {
      float rho = (float)n / TEX_TARGET_PX;

      for (unsigned c = n; c > 1; c >>= 1)
         n_levels++;
      lvl_ref = rho <= 1.0f ? 0 : (unsigned)(log2f(rho) + 0.5f);
      lvl_ref = lvl_ref >= n_levels ? n_levels - 1 : lvl_ref;
   }
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_tri544: no EGL config\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_tri544: no context\n");
      return 2;
   }
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
   for (unsigned f = 0; f < CUBE_FACES; f++) {
      for (unsigned l = 0, c = n; l < n_levels; l++, c = c > 1 ? c / 2 : 1) {
         unsigned bytes = c * c * 4;

         face[f][l] = malloc(bytes);
         for (unsigned i = 0; i < bytes; i++)
            face[f][l][i] = (unsigned char)tex_hash(i, l * CUBE_FACES + f, CUBE_FACE_HASH);
         glTexImage2D(targets[f], l, GL_RGBA, c, c, 0, GL_RGBA, GL_UNSIGNED_BYTE, face[f][l]);
      }
   }
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                   mips ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, vs_cube_src));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, cube_dep ? fs_cube_dep_src : fs_cube_src));
   glBindAttribLocation(prog, 0, "a_pos");
   glBindAttribLocation(prog, 1, "a_v0");
   glLinkProgram(prog);
   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "s"), 0);
   if (cube_dep)
      glUniform1f(glGetUniformLocation(prog, "k"), 2.0f);
   glViewport(0, 0, TEX_TARGET_PX, TEX_TARGET_PX);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad_pos);
   glEnableVertexAttribArray(1);
   for (unsigned f = 0; f < CUBE_FACES; f++) {
      GLfloat uv[4][4] = {{0}};
      unsigned lw = n >> lvl_ref ? n >> lvl_ref : 1, face_bad = 0, face_worst = 0;

      for (unsigned k = 0; k < 4; k++) {
         float d[3];

         cube_dir(f, k & 1 ? 1.0f : -1.0f, k & 2 ? 1.0f : -1.0f, d);
         memcpy(uv[k], d, sizeof(d));
      }
      glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, uv);
      glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
      glReadPixels(0, 0, TEX_TARGET_PX, TEX_TARGET_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      if (getenv("SGX_DEP_RAW")) {
         printf("face %u\n", f);
         dump_raw_pixels(px, TEX_TARGET_PX, TEX_TARGET_PX);
         continue;
      }
      for (unsigned y = 0; y < TEX_TARGET_PX; y++) {
         for (unsigned x = 0; x < TEX_TARGET_PX; x++) {
            float s = -1.0f + 2.0f * (x + 0.5f) / TEX_TARGET_PX,
                  t = -1.0f + 2.0f * (y + 0.5f) / TEX_TARGET_PX;
            unsigned tx = (unsigned)floorf((s + 1.0f) * 0.5f * lw), ty = (unsigned)floorf((t + 1.0f) * 0.5f * lw);
            const unsigned char *want = face[f][lvl_ref] + 4 * (ty * lw + tx);
            const unsigned char *p = px + 4 * (y * TEX_TARGET_PX + x);
            unsigned off = 0;

            for (unsigned c = 0; c < 4; c++) {
               unsigned d = p[c] > want[c] ? p[c] - want[c] : want[c] - p[c];

               off = d > off ? d : off;
            }
            face_worst = off > face_worst ? off : face_worst;
            if (off > TEX_TOL_NEAREST && face_bad++ < TEX_ROWS_SHOWN && !bad)
               printf("  face %u (%u,%u) got %02x%02x%02x%02x, reference %02x%02x%02x%02x\n", f, x, y,
                      p[0], p[1], p[2], p[3], want[0], want[1], want[2], want[3]);
         }
      }
      printf("  face %u: %u of %u pixels off, the largest %u\n", f, face_bad, TEX_TARGET_PX * TEX_TARGET_PX,
             face_worst);
      bad += face_bad;
      worst = face_worst > worst ? face_worst : worst;
   }
   printf("sgx_tri544 (tex=cube %ux%u%s, level %u): %u pixels off over %u faces, the largest %u; glGetError %#x\n",
          n, n, mips ? ", mips" : "", lvl_ref, bad, CUBE_FACES, worst, glGetError());
   return bad ? 1 : 0;
}

static int
tex_main(int argc, char **argv)
{
   const struct tex_fmt_info *f = NULL;
   int linear = 0, mips = 0;
   float bias_val = 0.0f;  /* "bias=B": op=depbias reads with this bias, every level one solid color */
   enum tex_op op = TEXOP_PLAIN;
   GLenum wrap = GL_REPEAT;
   unsigned tp = TEX_TARGET_PX; /* "target=N": the pbuffer's side */
   unsigned w = TEX_TARGET_PX, h = TEX_TARGET_PX, n_levels = 1, bad = 0;
   float vt_lo = 0, vt_hi = 0;  /* "vt=LO,HI": the t range, when it is not the s one */
   int has_vt = 0;
   unsigned vp_x = 0, vp_w = 0;  /* "vpx=X,W": only this stripe of the target is drawn and checked */
   int split = 0;  /* "split": the other stripe is drawn and read back first, as dEQP's wrap test does, and must survive */
   static struct tex_level lv[TEX_LEVELS_MAX];
   int dump_row = -1, alts = 0;
   const char *raw_path = NULL;
   float uv_lo = TEX_UV_LO, uv_hi = TEX_UV_HI; /* "uv=LO,HI": the coordinate range over the target */
   unsigned alt_worst[TEXALT_COUNT] = {0}, alt_bad[TEXALT_COUNT] = {0};
   unsigned tol_nearest = TEX_TOL_NEAREST, tol_linear = TEX_TOL_LINEAR;
   static unsigned char px[TEX_TARGET_MAX_PX * TEX_TARGET_MAX_PX * 4];
   EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   EGLint sattr[] = {EGL_WIDTH, 0, EGL_HEIGHT, 0, EGL_NONE};
   EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint nc = 0;
   GLuint tex, prog;
   float u0, u1, v0, v1;
   unsigned lvl_ref = 0, worst = 0;
   GLfloat quad_pos[4][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1}};
   GLfloat quad_uv[4][4] = {{0}};
   static const GLushort idx[6] = {0, 1, 2, 2, 1, 3};

   if (getenv("SGX_TEX544_TOL"))
      tol_nearest = tol_linear = atoi(getenv("SGX_TEX544_TOL"));
   for (int i = 1; i < argc; i++) {
      if (!strncmp(argv[i], "tex=", 4)) {
         for (unsigned k = 0; k < TEX_FMT_COUNT; k++)
            if (!strcmp(argv[i] + 4, tex_fmts[k].name))
               f = &tex_fmts[k];
      } else if (!strcmp(argv[i], "filter=linear")) {
         linear = 1;
      } else if (!strcmp(argv[i], "filter=nearest")) {
         linear = 0;
      } else if (!strncmp(argv[i], "wrap=", 5)) {
         wrap = !strcmp(argv[i] + 5, "mirror") ? GL_MIRRORED_REPEAT
                : !strcmp(argv[i] + 5, "clamp") ? GL_CLAMP_TO_EDGE : GL_REPEAT;
      } else if (!strncmp(argv[i], "size=", 5)) {
         char *e;

         w = strtoul(argv[i] + 5, &e, 10);
         h = *e == 'x' ? strtoul(e + 1, NULL, 10) : w;
      } else if (!strcmp(argv[i], "mips")) {
         mips = 1;
      } else if (!strncmp(argv[i], "row=", 4)) {
         dump_row = (int)strtol(argv[i] + 4, NULL, 10);
      } else if (!strcmp(argv[i], "alt")) {
         alts = 1;
      } else if (!strncmp(argv[i], "uv=", 3)) {
         if (sscanf(argv[i] + 3, "%f,%f", &uv_lo, &uv_hi) != 2)
            uv_lo = TEX_UV_LO, uv_hi = TEX_UV_HI;
      } else if (!strncmp(argv[i], "target=", 7)) {
         tp = strtoul(argv[i] + 7, NULL, 10);
         if (tp < 8 || tp > TEX_TARGET_MAX_PX)
            tp = TEX_TARGET_PX;
      } else if (!strncmp(argv[i], "vt=", 3)) {
         has_vt = sscanf(argv[i] + 3, "%f,%f", &vt_lo, &vt_hi) == 2;
      } else if (!strcmp(argv[i], "split")) {
         split = 1;
      } else if (!strncmp(argv[i], "vpx=", 4)) {
         if (sscanf(argv[i] + 4, "%u,%u", &vp_x, &vp_w) != 2)
            vp_x = vp_w = 0;
      } else if (!strncmp(argv[i], "raw=", 4)) {
         raw_path = argv[i] + 4;
      } else if (!strcmp(argv[i], "op=mul")) {
         op = TEXOP_MUL;
      } else if (!strcmp(argv[i], "op=dep") || !strcmp(argv[i], "dep")) {
         op = TEXOP_DEP;
      } else if (!strncmp(argv[i], "bias=", 5)) {
         bias_val = strtof(argv[i] + 5, NULL);
         op = TEXOP_DEPBIAS;
         tex_solid_levels = 1;
      } else if (!strcmp(argv[i], "op=depbias")) {
         op = TEXOP_DEPBIAS;
      } else if (!strcmp(argv[i], "op=deplod")) {
         op = TEXOP_DEPLOD;
      } else if (!strcmp(argv[i], "op=col")) {
         op = TEXOP_COL;
      } else if (!strcmp(argv[i], "op=colm")) {
         op = TEXOP_COLM;
      }
   }
   if (!f || !w || !h || w > SIZE_PX_MAX || h > SIZE_PX_MAX ||
       (f->kind == TEXK_ETC1 && (w % 4 || h % 4 || mips))) {
      fprintf(stderr, "usage: sgx_tri544 tex=rgba8888|rgb888|565|4444|5551|la|l|a|etc1 "
                      "[filter=nearest|linear] [wrap=repeat|mirror|clamp] [size=WxH] [mips] [op=mul|dep|col|colm] [dep] [alt] [row=N] [raw=FILE] [uv=LO,HI] [vt=LO,HI] [target=N] [vpx=X,W]\n"
                      "  (etc1: sides a multiple of 4, no mips)\n");
      return 2;
   }
   if (mips) {
      /* the chain down to 1 x 1, and the level the reference reads: the one
       * a pixel's footprint in texels (a power of two) names */
      float rho = (float)(w > h ? w : h) / tp;

      for (unsigned cw = w, ch = h; cw > 1 || ch > 1; n_levels++)
         cw = cw > 1 ? cw / 2 : 1, ch = ch > 1 ? ch / 2 : 1;
      lvl_ref = rho <= 1.0f ? 0 : (unsigned)(log2f(rho) + 0.5f);
      lvl_ref = lvl_ref >= n_levels ? n_levels - 1 : lvl_ref;
   }
   u0 = mips ? 0.0f : uv_lo + TEX_EDGE_SHIFT_TEXELS / w;
   u1 = mips ? 1.0f : uv_hi + TEX_EDGE_SHIFT_TEXELS / w;
   v0 = mips ? 0.0f : (has_vt ? vt_lo : uv_lo) + TEX_EDGE_SHIFT_TEXELS / h;
   v1 = mips ? 1.0f : (has_vt ? vt_hi : uv_hi) + TEX_EDGE_SHIFT_TEXELS / h;
   for (unsigned k = 0; k < 4; k++)
      quad_uv[k][0] = k & 1 ? u1 : u0, quad_uv[k][1] = k & 2 ? v1 : v0;

   /* "op=deplod" is a desktop GL context: GL_EXT_shader_texture_lod does not exist on GLES2 in Mesa
    * (a fragment lod is ARB_shader_texture_lod, desktop only) */
   if (op == TEXOP_DEPLOD) {
      cattr[4] = EGL_OPENGL_BIT;
      xattr[0] = EGL_NONE;
   }
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_tri544: no EGL config\n");
      return 2;
   }
   eglBindAPI(op == TEXOP_DEPLOD ? EGL_OPENGL_API : EGL_OPENGL_ES_API);
   sattr[1] = sattr[3] = (EGLint)tp;
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_tri544: no context\n");
      return 2;
   }
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   for (unsigned k = 0, cw = w, ch = h; k < n_levels; k++) {
      lv[k].w = cw, lv[k].h = ch;
      tex_level_make(f, k, &lv[k]);
      if (f->kind == TEXK_ETC1)
         glCompressedTexImage2D(GL_TEXTURE_2D, k, f->internal, cw, ch, 0, lv[k].raw_bytes, lv[k].raw);
      else
         glTexImage2D(GL_TEXTURE_2D, k, f->internal, cw, ch, 0, f->format, f->type, lv[k].raw);
      cw = cw > 1 ? cw / 2 : 1, ch = ch > 1 ? ch / 2 : 1;
   }
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                   mips ? (linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST)
                        : (linear ? GL_LINEAR : GL_NEAREST));
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);

   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER, op == TEXOP_COL || op == TEXOP_COLM ? vs_tex_col_src : vs_tex_src));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, op == TEXOP_MUL ? fs_tex_mul_src : op == TEXOP_DEP ? fs_tex_dep_src : op == TEXOP_DEPBIAS ? fs_tex_depbias_src : op == TEXOP_DEPLOD ? fs_tex_deplod_src
                                                   : op == TEXOP_COL ? fs_tex_col_src : op == TEXOP_COLM ? fs_tex_colm_src
                                                   : fs_tex_src));
   glBindAttribLocation(prog, 0, "a_pos");
   glBindAttribLocation(prog, 1, "a_v0");
   glBindAttribLocation(prog, 2, "a_c");
   glLinkProgram(prog);
   glUseProgram(prog);
   glUniform1i(glGetUniformLocation(prog, "s"), 0);
   if (op == TEXOP_DEPBIAS)
      glUniform1f(glGetUniformLocation(prog, "b"), bias_val);
   if (!vp_w)
      vp_w = tp;
   glViewport(vp_x, 0, vp_w, tp);
   glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad_pos);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, quad_uv);
   if (op == TEXOP_COL || op == TEXOP_COLM) {
      static const GLfloat quad_col[4][4] = {{TEX_MUL_K0, 1.0f, TEX_MUL_K2, 1.0f}, {TEX_MUL_K0, 1.0f, TEX_MUL_K2, 1.0f},
                                             {TEX_MUL_K0, 1.0f, TEX_MUL_K2, 1.0f}, {TEX_MUL_K0, 1.0f, TEX_MUL_K2, 1.0f}};

      glEnableVertexAttribArray(2);
      glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 0, quad_col);
   }
   static unsigned char px_first[TEX_TARGET_MAX_PX * TEX_TARGET_MAX_PX * 4];
   unsigned o_lo = vp_x ? 0 : vp_w, o_hi = vp_x ? vp_x : tp; /* the other stripe */

   if (split && vp_w < tp) {
      glViewport(o_lo, 0, o_hi - o_lo, tp);
      glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
      glReadPixels(0, 0, tp, tp, GL_RGBA, GL_UNSIGNED_BYTE, px_first);
      glViewport(vp_x, 0, vp_w, tp);
   }
   glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
   glReadPixels(0, 0, tp, tp, GL_RGBA, GL_UNSIGNED_BYTE, px);
   if (tex_solid_levels) {
      /* the level a pixel read: its color against the chain's solid ones */
      for (unsigned p = 0; p < 3; p++) {
         unsigned x = p == 0 ? 0 : p == 1 ? tp / 2 : tp - 1, y = x;
         const unsigned char *c = px + 4 * (y * tp + x);
         int lvl = -1;

         for (unsigned k = 0; k < n_levels; k++)
            if (!memcmp(c, tex_solid_level[k % TEX_SOLID_LEVEL_COLORS], 3))
               lvl = (int)k;
         printf("bias %.2f: pixel (%u,%u) %02x%02x%02x%02x is level %d\n", bias_val, x, y, c[0], c[1], c[2], c[3], lvl);
      }
      return 0;
   }
   if (getenv("SGX_DEP_RAW")) {
      dump_raw_pixels(px, tp, tp);
      return 0;
   }
   if (split && vp_w < tp) {
      unsigned lost = 0;

      for (unsigned y = 0; y < tp; y++)
         for (unsigned x = o_lo; x < o_hi; x++)
            lost += memcmp(px + 4 * (y * tp + x), px_first + 4 * (y * tp + x), 4) != 0;
      printf("sgx_tri544 (split): %u of %u pixels of the first-drawn stripe changed after the second draw's readback\n",
             lost, (o_hi - o_lo) * tp);
   }

   if (raw_path) {
      /* every pixel as read back (RGBA bytes, rows from the bottom), for a fit on the PC */
      FILE *rf = fopen(raw_path, "wb");

      if (rf) {
         fwrite(px, 1, sizeof(px), rf);
         fclose(rf);
      }
   }
   for (unsigned y = 0; y < tp; y++) {
      for (unsigned x = vp_x; x < vp_x + vp_w; x++) {
         float s[4], u = u0 + (u1 - u0) * (x - vp_x + 0.5f) / vp_w,
               v = v0 + (v1 - v0) * (y + 0.5f) / tp;
         const unsigned char *p = px + 4 * (y * tp + x);
         unsigned off = 0, tol = linear ? tol_linear : tol_nearest;

         if (TEXOP_IS_DEP(op))
            u = u * TEX_DEP_SCALE + TEX_DEP_BIAS, v = v * TEX_DEP_SCALE + TEX_DEP_BIAS;
         tex_sample(&lv[lvl_ref], wrap, linear, u, v, s);
         if (op == TEXOP_MUL || op == TEXOP_COL || op == TEXOP_COLM)
            s[0] *= TEX_MUL_K0, s[2] *= TEX_MUL_K2;
         if (op != TEXOP_PLAIN)
            tol = tol < TEX_TOL_OP ? TEX_TOL_OP : tol;
         for (unsigned c = 0; c < 4; c++) {
            float d = fabsf(p[c] - s[c]);
            unsigned di = (unsigned)(d + (linear ? 0.0f : 0.5f));

            off = di > off ? di : off;
         }
         worst = off > worst ? off : worst;
         if (alts || (int)y == dump_row) {
            /* each alternative model's worst channel error against this pixel */
            float a[TEXALT_COUNT][4];

            for (unsigned m = 0; m < TEXALT_COUNT; m++) {
               unsigned o = 0;

               tex_sample_alt(&lv[lvl_ref], wrap, linear, u, v, a[m], (enum tex_alt)m);
               for (unsigned c = 0; c < 4; c++) {
                  float d = fabsf(p[c] - a[m][c]);

                  o = (unsigned)d > o ? (unsigned)d : o;
               }
               alt_worst[m] = o > alt_worst[m] ? o : alt_worst[m];
               alt_bad[m] += o > (linear ? tol_linear : tol_nearest);
            }
            if ((int)y == dump_row)
               printf("  row %u x %2u: got %3u,  exact %6.1f  hw %6.1f  f16 %6.1f  f32 %6.1f  f64 %6.1f  (red; u=%.4f)\n",
                      y, x, p[0], a[0][0], a[1][0], a[2][0], a[3][0], a[4][0], u);
         }
         if (off > tol && bad++ < TEX_ROWS_SHOWN)
            printf("  (%u,%u) got %02x%02x%02x%02x, reference %02x%02x%02x%02x\n", x, y, p[0], p[1],
                   p[2], p[3], (unsigned)(s[0] + 0.5f), (unsigned)(s[1] + 0.5f),
                   (unsigned)(s[2] + 0.5f), (unsigned)(s[3] + 0.5f));
      }
   }
   printf("sgx_tri544 (tex=%s %ux%u, filter=%s, wrap=%s%s, op=%s, level %u): %u of %u pixels off by more than %u, "
          "the largest %u; glGetError %#x\n", f->name, w, h, linear ? "linear" : "nearest",
          wrap == GL_REPEAT ? "repeat" : wrap == GL_MIRRORED_REPEAT ? "mirror" : "clamp",
          mips ? ", mips" : "", op == TEXOP_MUL ? "mul" : op == TEXOP_DEP ? "dep" : op == TEXOP_DEPBIAS ? "depbias" : op == TEXOP_DEPLOD ? "deplod" : op == TEXOP_COL ? "col" : op == TEXOP_COLM ? "colm" : "plain", lvl_ref, bad, tp * tp,
          linear ? tol_linear : tol_nearest, worst, glGetError());
   if (alts)
      for (unsigned m = 0; m < TEXALT_COUNT; m++)
         printf("  model %s: %u pixels off by more than %u, the largest %u\n",
                m == TEXALT_EXACT ? "exact" : m == TEXALT_HW ? "hardware" : m == TEXALT_FLOOR16 ? "floor-1/16"
                : m == TEXALT_FLOOR32 ? "floor-1/32" : "floor-1/64", alt_bad[m], linear ? tol_linear : tol_nearest, alt_worst[m]);
   return bad ? 1 : 0;
}

/*
 * "rtsample layout=0|3|6" [size=WxH]: does the sampler read a render target's own linear memory?
 * A texture of an NPOT size (64 x 60 by default: rendered linear) is drawn
 * into as a color ramp (red the column, green the row), read back, then sampled nearest at its
 * texel centers into the pbuffer and read back again; the two are compared. The driver (run with
 * SGX_RT_SAMPLE_LAYOUT set, as this sets it) builds the sampled texture's words over the render's
 * memory with T1 layout 3 (linear rows, the pitch derived from the width rounded to 8 texels) or 6
 * (strided, the pitch in T0 as pitch - 1: low 3 bits in b9-11, the rest in b17-26), the SGX545's
 * words, unconfirmed on the SGX544; layout 0 (twiddled) is the control, which reads a linear
 * buffer as if it were twiddled and should NOT match. The words it used are in stderr.
 */
#define RT_W_DEFAULT        64u /* the 544's end-of-tile pitch is the width: a multiple of 8, or no render */
#define RT_H_DEFAULT        60u /* NPOT, so rendered linear */
#define RT_RAMP_MIN_END     200u /* the ramp's far corner is bright in red and green, if it was drawn */
#define RT_PX_MAX           64u
#define RT_TOL              1u
#define RT_ROWS_SHOWN       8
#define RT_ENV_LAYOUT       "SGX_RT_SAMPLE_LAYOUT"
#define RT_ENV_OVERWRITE    1

static const char fs_rt_ramp_src[] =
   "precision highp float;\n"
   "varying vec2 v0;\n"
   "void main() { gl_FragColor = vec4(v0, 0.5, 1.0); }\n";

static int
rtsample_main(int argc, char **argv)
{
   unsigned w = RT_W_DEFAULT, h = RT_H_DEFAULT, bad = 0, worst = 0;
   int layout = -1;
   static unsigned char first[RT_PX_MAX * RT_PX_MAX * 4], second[RT_PX_MAX * RT_PX_MAX * 4];
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, RT_PX_MAX, EGL_HEIGHT, RT_PX_MAX, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const GLushort idx[6] = {0, 1, 2, 2, 1, 3};
   const GLfloat quad_pos[4][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1}};
   const GLfloat quad_uv[4][4] = {{0, 0, 0, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}, {1, 1, 0, 0}};
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint nc = 0;
   GLuint tex, fbo, ramp, copy;

   for (int i = 1; i < argc; i++) {
      if (!strncmp(argv[i], "layout=", 7))
         layout = (int)strtol(argv[i] + 7, NULL, 10);
      else if (!strncmp(argv[i], "size=", 5))
         sscanf(argv[i] + 5, "%ux%u", &w, &h);
   }
   if ((layout != 0 && layout != 3 && layout != 6) || !w || !h || w > RT_PX_MAX || h > RT_PX_MAX) {
      fprintf(stderr, "usage: sgx_tri544 rtsample layout=0|3|6 [size=WxH (up to 64, W a multiple of 8)]\n");
      return 2;
   }
   char val[8];

   snprintf(val, sizeof val, "%d", layout);
   setenv(RT_ENV_LAYOUT, val, RT_ENV_OVERWRITE);
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_tri544: no EGL config\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_tri544: no context\n");
      return 2;
   }
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "sgx_tri544: the %ux%u texture is not a complete framebuffer\n", w, h);
      return 2;
   }
   ramp = glCreateProgram();
   glAttachShader(ramp, shader(GL_VERTEX_SHADER, vs_tex_src));
   glAttachShader(ramp, shader(GL_FRAGMENT_SHADER, fs_rt_ramp_src));
   glBindAttribLocation(ramp, 0, "a_pos");
   glBindAttribLocation(ramp, 1, "a_v0");
   glLinkProgram(ramp);
   copy = glCreateProgram();
   glAttachShader(copy, shader(GL_VERTEX_SHADER, vs_tex_src));
   glAttachShader(copy, shader(GL_FRAGMENT_SHADER, fs_tex_src));
   glBindAttribLocation(copy, 0, "a_pos");
   glBindAttribLocation(copy, 1, "a_v0");
   glLinkProgram(copy);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad_pos);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, quad_uv);
   /* pass 1: the ramp into the texture */
   glViewport(0, 0, w, h);
   glUseProgram(ramp);
   glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, first);
   glFinish();
   {
      /* the ramp's far corner is bright if the render happened (it is dropped when the target's
       * pitch is not its width: a width that is not a multiple of 8) */
      const unsigned char *end = first + 4 * ((h - 1) * w + w - 1);

      if (end[0] < RT_RAMP_MIN_END || end[1] < RT_RAMP_MIN_END) {
         printf("sgx_tri544 (rtsample layout=%d, %ux%u): the ramp was not drawn (corner %02x%02x%02x%02x); "
                "the compare would mean nothing\n", layout, w, h, end[0], end[1], end[2], end[3]);
         return 3;
      }
   }
   /* pass 2: the texture, nearest at its texel centers, into the pbuffer */
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glViewport(0, 0, w, h);
   glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(copy);
   glUniform1i(glGetUniformLocation(copy, "s"), 0);
   glBindTexture(GL_TEXTURE_2D, tex);
   glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
   glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, second);
   for (unsigned y = 0; y < h; y++) {
      for (unsigned x = 0; x < w; x++) {
         const unsigned char *g = second + 4 * (y * w + x), *e = first + 4 * (y * w + x);
         unsigned off = 0;

         for (unsigned c = 0; c < 4; c++) {
            unsigned d = g[c] > e[c] ? g[c] - e[c] : e[c] - g[c];

            off = d > off ? d : off;
         }
         worst = off > worst ? off : worst;
         if (off > RT_TOL && bad++ < RT_ROWS_SHOWN)
            printf("  (%u,%u) got %02x%02x%02x%02x, expected %02x%02x%02x%02x\n", x, y, g[0], g[1], g[2],
                   g[3], e[0], e[1], e[2], e[3]);
      }
   }
   printf("sgx_tri544 (rtsample layout=%d, %ux%u): %u of %u pixels off by more than %u, the largest %u; "
          "glGetError %#x\n", layout, w, h, bad, w * h, RT_TOL, worst, glGetError());
   return bad ? 1 : 0;
}

/* "blend=": the GL blend factors and equations sgx_tri544 can name */
struct blend_name {
   const char *name;
   GLenum value;
};
static const struct blend_name blend_factor_names[] = {
   {"ZERO", GL_ZERO},
   {"ONE", GL_ONE},
   {"SRC_COLOR", GL_SRC_COLOR},
   {"ONE_MINUS_SRC_COLOR", GL_ONE_MINUS_SRC_COLOR},
   {"SRC_ALPHA", GL_SRC_ALPHA},
   {"ONE_MINUS_SRC_ALPHA", GL_ONE_MINUS_SRC_ALPHA},
   {"DST_COLOR", GL_DST_COLOR},
   {"ONE_MINUS_DST_COLOR", GL_ONE_MINUS_DST_COLOR},
   {"DST_ALPHA", GL_DST_ALPHA},
   {"ONE_MINUS_DST_ALPHA", GL_ONE_MINUS_DST_ALPHA},
   {"SRC_ALPHA_SATURATE", GL_SRC_ALPHA_SATURATE},
   {"CONSTANT_COLOR", GL_CONSTANT_COLOR},
   {"ONE_MINUS_CONSTANT_COLOR", GL_ONE_MINUS_CONSTANT_COLOR},
   {"CONSTANT_ALPHA", GL_CONSTANT_ALPHA},
   {"ONE_MINUS_CONSTANT_ALPHA", GL_ONE_MINUS_CONSTANT_ALPHA},
};
static const struct blend_name blend_equation_names[] = {
   {"ADD", GL_FUNC_ADD},
   {"SUBTRACT", GL_FUNC_SUBTRACT},
   {"REVERSE_SUBTRACT", GL_FUNC_REVERSE_SUBTRACT},
};

static int
blend_lookup(const struct blend_name *t, unsigned n, const char *s, GLenum *out)
{
   for (unsigned k = 0; k < n; k++)
      if (!strcmp(t[k].name, s)) {
         *out = t[k].value;
         return 1;
      }
   return 0;
}

static const char *
blend_name_of(const struct blend_name *t, unsigned n, GLenum v)
{
   for (unsigned k = 0; k < n; k++)
      if (t[k].value == v)
         return t[k].name;
   return "?";
}

/* float to the 8-bit unorm the hardware packs (round to nearest) */
#define BLEND_BYTE_MAX 255u
#define BLEND_UNORM_MAX 255.0f
#define BLEND_UNORM_HALF 0.5f
#define BLEND_PRODUCT_ROUND 127u

static unsigned
blend_byte(float v)
{
   return v <= 0.0f ? 0
          : v >= 1.0f ? BLEND_BYTE_MAX
                      : (unsigned)(v * BLEND_UNORM_MAX + BLEND_UNORM_HALF);
}

/* one channel of a GL blend factor, as a byte 0-255 */
static unsigned
blend_factor_value(GLenum f, const unsigned s[4], const unsigned d[4],
                   const unsigned k[4], unsigned c, int alpha)
{
   switch (f) {
   case GL_ZERO:
      return 0;
   case GL_ONE:
      return BLEND_BYTE_MAX;
   case GL_SRC_COLOR:
      return alpha ? s[3] : s[c];
   case GL_ONE_MINUS_SRC_COLOR:
      return BLEND_BYTE_MAX - (alpha ? s[3] : s[c]);
   case GL_SRC_ALPHA:
      return s[3];
   case GL_ONE_MINUS_SRC_ALPHA:
      return BLEND_BYTE_MAX - s[3];
   case GL_DST_COLOR:
      return alpha ? d[3] : d[c];
   case GL_ONE_MINUS_DST_COLOR:
      return BLEND_BYTE_MAX - (alpha ? d[3] : d[c]);
   case GL_DST_ALPHA:
      return d[3];
   case GL_ONE_MINUS_DST_ALPHA:
      return BLEND_BYTE_MAX - d[3];
   case GL_SRC_ALPHA_SATURATE:
      return alpha ? BLEND_BYTE_MAX : (s[3] < BLEND_BYTE_MAX - d[3] ? s[3] : BLEND_BYTE_MAX - d[3]);
   case GL_CONSTANT_COLOR:
      return alpha ? k[3] : k[c];
   case GL_ONE_MINUS_CONSTANT_COLOR:
      return BLEND_BYTE_MAX - (alpha ? k[3] : k[c]);
   case GL_CONSTANT_ALPHA:
      return k[3];
   case GL_ONE_MINUS_CONSTANT_ALPHA:
      return BLEND_BYTE_MAX - k[3];
   default:
      return 0;
   }
}

/* the hardware's sop2 arithmetic: each product rounded to nearest, then
 * the equation with per-byte clamping */
static unsigned
blend_product(unsigned a, unsigned b)
{
   return (a * b + BLEND_PRODUCT_ROUND) / BLEND_BYTE_MAX;
}

static unsigned
blend_channel(GLenum eq, const unsigned s[4], const unsigned d[4],
              const unsigned k[4], GLenum sf, GLenum df, unsigned c, int alpha)
{
   unsigned ps = blend_product(s[c], blend_factor_value(sf, s, d, k, c, alpha));
   unsigned pd = blend_product(d[c], blend_factor_value(df, s, d, k, c, alpha));

   if (eq == GL_FUNC_SUBTRACT)
      return ps > pd ? ps - pd : 0;
   if (eq == GL_FUNC_REVERSE_SUBTRACT)
      return pd > ps ? pd - ps : 0;
   return ps + pd > BLEND_BYTE_MAX ? BLEND_BYTE_MAX : ps + pd;
}

/* Check every pixel of a blended triangle against the reference: the clear
 * outside the triangle, the blend inside. Prints the expected pixel. */
static int
blend_check(const unsigned char *px, unsigned size, unsigned height, unsigned lo,
            unsigned hi, GLenum src, GLenum dst, GLenum eq, const float bcol[4])
{
   static const unsigned clear[4] = {0, 0, 128, 255}; /* clear (0, 0, 0.5, 1) */
   static const unsigned src_col[4] = {255, 64, 0, 128}; /* (1, 0.25, 0, 0.5) */
   unsigned k[4], expected[4];
   unsigned bad = 0, shown = 0, inside = 0;

   for (unsigned c = 0; c < 4; c++)
      k[c] = blend_byte(bcol[c]);
   for (unsigned c = 0; c < 4; c++)
      expected[c] = blend_channel(eq, src_col, clear, k, src, dst, c, c == 3);
   for (unsigned y = 0; y < height; y++) {
      for (unsigned x = 0; x < size; x++) {
         const unsigned char *p = px + 4 * (y * size + x);
         int in = x >= lo && x <= hi && y >= lo && y <= hi && x + y <= lo + hi;
         const unsigned *ref = in ? expected : clear;

         inside += in;
         if (p[0] == ref[0] && p[1] == ref[1] && p[2] == ref[2] && p[3] == ref[3])
            continue;
         if (shown++ < 8)
            printf("  (%u,%u) %02x%02x%02x%02x, expected %02x%02x%02x%02x\n", x, y, p[0],
                   p[1], p[2], p[3], ref[0], ref[1], ref[2], ref[3]);
         bad++;
      }
   }
   printf("sgx_tri544 (%ux%u, blend %s/%s %s, bcol %g,%g,%g,%g): expected pixel "
          "0x%02x%02x%02x%02x (%u,%u,%u,%u) inside %u px, clear 0x%02x%02x%02x%02x; "
          "%u of %u pixels wrong; glGetError %#x\n",
          size, height, blend_name_of(blend_factor_names,
                                      sizeof(blend_factor_names) / sizeof(blend_factor_names[0]), src),
          blend_name_of(blend_factor_names,
                        sizeof(blend_factor_names) / sizeof(blend_factor_names[0]), dst),
          blend_name_of(blend_equation_names,
                        sizeof(blend_equation_names) / sizeof(blend_equation_names[0]), eq),
          bcol[0], bcol[1], bcol[2], bcol[3], expected[0], expected[1], expected[2],
          expected[3], expected[0], expected[1], expected[2], expected[3], inside, clear[0],
          clear[1], clear[2], clear[3], bad, size * height, glGetError());
   return bad ? 1 : 0;
}

/* -------------------------------------------------------------------------
 * "glitch": the missing-pixel probe (docs/porting/cores/sgx544-a31.md, the clear's pixel
 * task ending on its output).
 *
 * A target (an EGL pbuffer, the window-style y flip dEQP's surface has, or an
 * RGBA texture FBO, the positive y scale sgx_tri544's other modes use) is
 * cleared to dEQP's clear color and a quad is drawn over a viewport placed at
 * (vpx, vpy), then the whole target is read back and every pixel is checked
 * against the quad's expected coverage. A pixel inside the quad that is still
 * the clear color is a missing pixel. The vertex clip coordinates are
 * +-quad, so quad=1.0 puts the quad's edge exactly on the viewport edge (the
 * dEQP case) and quad>1 moves the edge outside the viewport.
 *
 *   sgx_tri544 glitch [target=N] [fbo|pbuf] [vp=WxH] [vpx=X]
 *                     [vpy=Y | vpy=LO,HI[,STEP]] [quad=S] [runs=N]
 *                     [tri=two|one] [twopass] [nodraw] [scissor] [quiet]
 *
 * Prints one line per run that lost pixels and one summary line per vpy:
 * runs, failing runs, missing pixels, the row counts (GL top row, GL bottom
 * row, elsewhere) and the missing pixels' memory-row residues mod 16.
 * Exit 0 when no run lost a pixel.
 */
#define GLITCH_TARGET_DEFAULT 256u
#define GLITCH_TARGET_MAX     1024u
#define GLITCH_VP_DEFAULT     128u
#define GLITCH_RUNS_DEFAULT   1u
#define GLITCH_QUAD_DEFAULT   1.0f
#define GLITCH_ZWIN_DEFAULT   0.5f
#define GLITCH_Z_CLIP_SCALE   2.0f
#define GLITCH_Z_CLIP_OFFSET  -1.0f
#define GLITCH_COORD_DEFAULT  0.0f
#define GLITCH_STEP_DEFAULT   1u
#define GLITCH_SHOWN_MAX      8u
#define GLITCH_CLEAR_R        32u  /* glClearColor(0.125, 0.25, 0.5, 1.0) */
#define GLITCH_CLEAR_G        64u
#define GLITCH_CLEAR_B        128u
#define GLITCH_CLEAR_A        255u
#define GLITCH_DRAW_R         255u /* vec4(1.0) */
#define GLITCH_DRAW_G         255u
#define GLITCH_DRAW_B         255u
#define GLITCH_DRAW_A         255u
#define GLITCH_PIXEL_BYTES    4u
#define GLITCH_MOD16          16u
#define GLITCH_TRI_VERTS      3u
#define GLITCH_QUAD_VERTS     4u
#define GLITCH_QUAD_INDICES   6u
#define GLITCH_VP_MAX_PX      2048u

struct glitch_missing {
   unsigned x, y, mem_y; /* GL window x/y and the target's memory row */
};

static int
glitch_tri_contains(double px, double py, const double v[GLITCH_TRI_VERTS][2])
{
   double c0 = (v[1][0] - v[0][0]) * (py - v[0][1]) - (v[1][1] - v[0][1]) * (px - v[0][0]);
   double c1 = (v[2][0] - v[1][0]) * (py - v[1][1]) - (v[2][1] - v[1][1]) * (px - v[1][0]);
   double c2 = (v[0][0] - v[2][0]) * (py - v[2][1]) - (v[0][1] - v[2][1]) * (px - v[2][0]);

   return (c0 >= 0.0 && c1 >= 0.0 && c2 >= 0.0) ||
          (c0 <= 0.0 && c1 <= 0.0 && c2 <= 0.0);
}

static int
glitch_main(int argc, char **argv)
{
   unsigned target = GLITCH_TARGET_DEFAULT, vw = GLITCH_VP_DEFAULT, vh = GLITCH_VP_DEFAULT;
   unsigned vpx = 0, vpy_lo = 0, vpy_hi = 0, vpy_step = GLITCH_STEP_DEFAULT;
   unsigned runs = GLITCH_RUNS_DEFAULT;
   int fbo = 0, twopass = 0, nodraw = 0, scissor = 0, quiet = 0, tri_one = 0, vary = 0;
   float quad = GLITCH_QUAD_DEFAULT;
   float zwin = GLITCH_ZWIN_DEFAULT;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   EGLint sattr[] = {EGL_WIDTH, 0, EGL_HEIGHT, 0, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static unsigned char px[GLITCH_TARGET_MAX * GLITCH_TARGET_MAX * GLITCH_PIXEL_BYTES];
   EGLConfig cfg;
   EGLSurface surf;
   EGLContext ctx;
   EGLint n = 0;
   GLuint tex = 0, fbo_id = 0, prog;
   unsigned total_runs = 0, total_fail = 0, total_missing = 0, total_extra = 0, total_wrong = 0;

   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "glitch"))
         continue;
      else if (!strncmp(argv[i], "target=", 7))
         target = strtoul(argv[i] + 7, NULL, 10);
      else if (!strcmp(argv[i], "fbo"))
         fbo = 1;
      else if (!strcmp(argv[i], "pbuf"))
         fbo = 0;
      else if (!strncmp(argv[i], "vp=", 3)) {
         char *e;

         vw = strtoul(argv[i] + 3, &e, 10);
         vh = *e == 'x' ? strtoul(e + 1, NULL, 10) : vw;
      } else if (!strncmp(argv[i], "vpx=", 4))
         vpx = strtoul(argv[i] + 4, NULL, 10);
      else if (!strncmp(argv[i], "vpy=", 4)) {
         char *e;

         vpy_lo = strtoul(argv[i] + 4, &e, 10);
         vpy_hi = *e == ',' ? strtoul(e + 1, &e, 10) : vpy_lo;
         vpy_step = *e == ',' ? strtoul(e + 1, NULL, 10) : GLITCH_STEP_DEFAULT;
         if (!vpy_step)
            vpy_step = GLITCH_STEP_DEFAULT;
      } else if (!strncmp(argv[i], "quad=", 5))
         quad = strtof(argv[i] + 5, NULL);
      else if (!strncmp(argv[i], "zwin=", 5))
         zwin = strtof(argv[i] + 5, NULL);
      else if (!strncmp(argv[i], "runs=", 5))
         runs = strtoul(argv[i] + 5, NULL, 10);
      else if (!strcmp(argv[i], "tri=one"))
         tri_one = 1;
      else if (!strcmp(argv[i], "tri=two"))
         tri_one = 0;
      else if (!strcmp(argv[i], "twopass"))
         twopass = 1;
      else if (!strcmp(argv[i], "nodraw"))
         nodraw = 1;
      else if (!strcmp(argv[i], "scissor"))
         scissor = 1;
      else if (!strcmp(argv[i], "vary"))
         vary = 1;
      else if (!strcmp(argv[i], "quiet"))
         quiet = 1;
      else {
         fprintf(stderr, "sgx_tri544 glitch: unknown option %s\n", argv[i]);
         return 2;
      }
   }
   if (!target || target > GLITCH_TARGET_MAX || !vw || !vh || vw > GLITCH_VP_MAX_PX ||
       vh > GLITCH_VP_MAX_PX || vpx + vw > target || vpy_lo + vh > target ||
       vpy_hi + vh > target || vpy_lo > vpy_hi || !runs || quad <= 0.0f) {
      fprintf(stderr, "usage: sgx_tri544 glitch [target=N] [fbo|pbuf] [vp=WxH] [vpx=X] "
                      "[vpy=Y|vpy=LO,HI[,STEP]] [quad=S] [zwin=F] [runs=N] [tri=two|one] "
                      "[twopass] [nodraw] [scissor] [vary] [quiet]\n");
      return 2;
   }
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "sgx_tri544 glitch: no EGL config\n");
      return 2;
   }
   sattr[1] = sattr[3] = (EGLint)target;
   eglBindAPI(EGL_OPENGL_ES_API);
   surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_tri544 glitch: no context\n");
      return 2;
   }
   if (fbo) {
      glGenTextures(1, &tex);
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, target, target, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      glGenFramebuffers(1, &fbo_id);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo_id);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         fprintf(stderr, "sgx_tri544 glitch: the FBO is incomplete\n");
         return 2;
      }
   }
   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER,
                               vary ? vs_col_src
                                    : "attribute vec4 a_pos;\n"
                                      "void main() { gl_Position = a_pos; }\n"));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER,
                               vary ? fs_col_src
                                    : "precision mediump float;\n"
                                      "void main() { gl_FragColor = vec4(1.0, 1.0, 1.0, 1.0); }\n"));
   glBindAttribLocation(prog, 0, "a_pos");
   glBindAttribLocation(prog, 1, "a_v0");
   glLinkProgram(prog);
   glUseProgram(prog);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_CULL_FACE);
   glDisable(GL_BLEND);
   glClearColor(0.125f, 0.25f, 0.5f, 1.0f);
   glPixelStorei(GL_PACK_ALIGNMENT, 1);
   if (scissor)
      glEnable(GL_SCISSOR_TEST);
   glEnableVertexAttribArray(0);
   if (vary) {
      static const GLfloat vcol[4][4] = {{1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f},
                                         {1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}};

      glEnableVertexAttribArray(1);
      glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, vcol);
   }
   printf("sgx_tri544 glitch: target=%u %s, viewport %ux%u at x=%u, quad=%g, runs=%u, %s%s%s%s%s\n",
          target, fbo ? "fbo" : "pbuf", vw, vh, vpx, quad, runs,
          tri_one ? "one triangle" : "two triangles", twopass ? ", twopass" : "",
          nodraw ? ", nodraw" : "", scissor ? ", scissor" : "", vary ? ", varying" : "");
   for (unsigned vpy = vpy_lo; vpy <= vpy_hi; vpy += vpy_step) {
      unsigned y_runs = 0, y_fail = 0, y_missing = 0, y_max = 0, y_extra = 0, y_wrong = 0;
      unsigned y_top = 0, y_bottom = 0, y_other = 0;
      unsigned mod16[GLITCH_MOD16] = {0};

      for (unsigned r = 0; r < runs; r++) {
         static GLfloat verts[GLITCH_QUAD_VERTS][4];
         static const GLushort two_indices[GLITCH_QUAD_INDICES] = {0, 1, 2, 1, 3, 2};
         static const GLushort one_indices[GLITCH_TRI_VERTS] = {0, 1, 2};
         double tri[GLITCH_TRI_VERTS][2];
         unsigned missing = 0, extra = 0, wrong = 0, shown = 0;
         struct glitch_missing first[GLITCH_SHOWN_MAX];
         unsigned run_top = 0, run_bottom = 0, run_other = 0;

         if (tri_one) {
            verts[0][0] = verts[0][1] = -quad;
            verts[1][0] = 3.0f * quad, verts[1][1] = -quad;
            verts[2][0] = -quad, verts[2][1] = 3.0f * quad;
            verts[0][2] = verts[1][2] = verts[2][2] =
               zwin * GLITCH_Z_CLIP_SCALE + GLITCH_Z_CLIP_OFFSET;
            verts[0][3] = verts[1][3] = verts[2][3] = 1.0f;
            for (unsigned k = 0; k < GLITCH_TRI_VERTS; k++) {
               tri[k][0] = vpx + vw * 0.5 + verts[k][0] * vw * 0.5;
               tri[k][1] = vpy + vh * 0.5 + verts[k][1] * vh * 0.5;
            }
         } else {
            verts[0][0] = verts[0][1] = -quad;
            verts[1][0] = -quad, verts[1][1] = quad;
            verts[2][0] = quad, verts[2][1] = -quad;
            verts[3][0] = verts[3][1] = quad;
            for (unsigned k = 0; k < GLITCH_QUAD_VERTS; k++)
               verts[k][2] = zwin * GLITCH_Z_CLIP_SCALE + GLITCH_Z_CLIP_OFFSET, verts[k][3] = 1.0f;
         }
         glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, verts);
         glViewport((GLint)vpx, (GLint)vpy, (GLsizei)vw, (GLsizei)vh);
         if (scissor)
            glScissor((GLint)vpx, (GLint)vpy, (GLsizei)vw, (GLsizei)vh);
         glClear(GL_COLOR_BUFFER_BIT);
         if (twopass)
            glReadPixels(0, 0, (GLsizei)target, (GLsizei)target, GL_RGBA, GL_UNSIGNED_BYTE, px);
         if (!nodraw) {
            if (tri_one)
               glDrawElements(GL_TRIANGLES, GLITCH_TRI_VERTS, GL_UNSIGNED_SHORT, one_indices);
            else
               glDrawElements(GL_TRIANGLES, GLITCH_QUAD_INDICES, GL_UNSIGNED_SHORT,
                              two_indices);
         }
         glReadPixels(0, 0, (GLsizei)target, (GLsizei)target, GL_RGBA, GL_UNSIGNED_BYTE, px);
         for (unsigned y = 0; y < target; y++) {
            for (unsigned x = 0; x < target; x++) {
               const unsigned char *p = px + GLITCH_PIXEL_BYTES * (y * target + x);
               int in_vp = x >= vpx && x < vpx + vw && y >= vpy && y < vpy + vh;
               int exp;

               if (nodraw)
                  exp = 0;
               else if (tri_one)
                  exp = glitch_tri_contains(x + 0.5, y + 0.5, tri) &&
                        (!scissor || in_vp);
               else {
                  double dx = (x + 0.5) - (vpx + vw * 0.5);
                  double dy = (y + 0.5) - (vpy + vh * 0.5);

                  exp = fabs(dx) < quad * vw * 0.5 && fabs(dy) < quad * vh * 0.5 &&
                        (!scissor || in_vp);
               }
               int isdraw = p[0] == GLITCH_DRAW_R && p[1] == GLITCH_DRAW_G &&
                            p[2] == GLITCH_DRAW_B && p[3] == GLITCH_DRAW_A;
               int isclear = p[0] == GLITCH_CLEAR_R && p[1] == GLITCH_CLEAR_G &&
                             p[2] == GLITCH_CLEAR_B && p[3] == GLITCH_CLEAR_A;

               if (nodraw) {
                  if (!isclear) {
                     wrong++;
                     if (shown < GLITCH_SHOWN_MAX)
                        first[shown++] = (struct glitch_missing){x, y, fbo ? y : target - 1 - y};
                  }
                  continue;
               }
               if (exp) {
                  if (!isdraw) {
                     unsigned gy = y - vpy, mem_y = fbo ? y : target - 1 - y;

                     missing++;
                     if (gy == vh - 1)
                        run_top++;
                     else if (gy == 0)
                        run_bottom++;
                     else
                        run_other++;
                     mod16[mem_y % GLITCH_MOD16]++;
                     if (shown < GLITCH_SHOWN_MAX)
                        first[shown++] = (struct glitch_missing){x, y, mem_y};
                     if (!isclear)
                        wrong++;
                  }
               } else if (!isclear) {
                  extra++;
               }
            }
         }
         y_runs++;
         y_missing += missing;
         y_extra += extra;
         y_wrong += wrong;
         y_top += run_top;
         y_bottom += run_bottom;
         y_other += run_other;
         if (missing > y_max)
            y_max = missing;
         if (missing || extra || wrong) {
            y_fail++;
            if (!quiet) {
               printf("vpy=%u run=%u: missing=%u extra=%u wrong=%u%s", vpy, r, missing, extra,
                      wrong, shown ? " first:" : "\n");
               for (unsigned k = 0; k < shown; k++)
                  printf(" (gx=%u,gy=%u,mem_y=%u)", first[k].x - vpx, first[k].y - vpy,
                         first[k].mem_y);
               if (shown)
                  printf("\n");
            }
         }
      }
      total_runs += y_runs;
      total_fail += y_fail;
      total_missing += y_missing;
      total_extra += y_extra;
      total_wrong += y_wrong;
      printf("vpy=%u: runs=%u fail=%u missing=%u max=%u extra=%u wrong=%u "
             "top=%u bottom=%u other=%u mod16:",
             vpy, y_runs, y_fail, y_missing, y_max, y_extra, y_wrong, y_top, y_bottom, y_other);
      for (unsigned k = 0; k < GLITCH_MOD16; k++)
         if (mod16[k])
            printf(" %u:%u", k, mod16[k]);
      printf("\n");
      fflush(stdout);
   }
   printf("glitch total: runs=%u fail=%u missing=%u extra=%u wrong=%u glGetError %#x\n",
          total_runs, total_fail, total_missing, total_extra, total_wrong, glGetError());
   return total_fail ? 1 : 0;
}

/*
 * "dmabuf": an imported linear dma-buf sampled in place (sgx_draw544.c, sgx_tex544.h).
 * A linear GBM BO of our driver (exported with gbm_bo_get_fd) is imported as an EGLImage,
 * rendered into through an FBO with a coordinate pattern, read back as the reference, then
 * imported again as a second EGLImage/texture and drawn over a second target with NEAREST or
 * LINEAR and CLAMP_TO_EDGE; the pixels are compared (the X formats' X byte is written 0 and
 * read back as alpha 1).  The BO's rows are 32 pixels rounded up (our export's pitch), so a
 * width that is a multiple of 32 samples with layout 3 and another width with layout 6.
 *
 *   sgx_tri544 dmabuf [filter=nearest|linear|both] [fmt=xrgb8888|argb8888|xbgr8888|abgr8888|all]
 *                     [size=WxH (up to 255)]
 */
#define DMABUF_W_DEFAULT     64u
#define DMABUF_H_DEFAULT     60u
#define DMABUF_PX_MAX        255u
#define DMABUF_TOL           1u
#define DMABUF_MISMATCH_SHOWN 8
#define DMABUF_NODE_FIRST    128
#define DMABUF_NODE_LAST     192
#define DMABUF_PATH_MAX      64
#define DMABUF_LINK_MAX      256

/* render_fourcc is the renderable BGR(A)8 format the buffer is rendered in;
 * sample_fourcc is the format the second image imports it as: the XBGR/ABGR cases
 * read the same bytes as R,G,B,X/A and expect red and blue traded. */
struct dmabuf_fmt {
   const char *name;
   uint32_t gbm_format, render_fourcc, sample_fourcc;
   int has_alpha, swap_rb;
};

static const struct dmabuf_fmt dmabuf_fmts[] = {
   {"xrgb8888", GBM_FORMAT_XRGB8888, DRM_FORMAT_XRGB8888, DRM_FORMAT_XRGB8888, 0, 0},
   {"argb8888", GBM_FORMAT_ARGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_ARGB8888, 1, 0},
   {"xbgr8888", GBM_FORMAT_XRGB8888, DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888, 0, 1},
   {"abgr8888", GBM_FORMAT_ARGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR8888, 1, 1},
};
#define DMABUF_FMT_COUNT (sizeof(dmabuf_fmts) / sizeof(dmabuf_fmts[0]))

static const char fs_dmabuf_pat_src[] =
   "precision highp float;\n"
   "uniform float xfmt;\n"
   "void main() {\n"
   "   float x = floor(gl_FragCoord.x), y = floor(gl_FragCoord.y);\n"
   "   float r = x / 255.0, g = y / 255.0;\n"
   "   float b = floor((x + y) * 0.5) / 255.0;\n"
   "   float a = xfmt > 0.5 ? 0.0 : (128.0 + floor((x + y) * 0.25)) / 255.0;\n"
   "   gl_FragColor = vec4(r, g, b, a);\n"
   "}\n";

/* the render node whose device driver is powervr_sgx */
static int
dmabuf_open_sgx(void)
{
   char path[DMABUF_PATH_MAX], link[DMABUF_LINK_MAX];

   for (int i = DMABUF_NODE_FIRST; i < DMABUF_NODE_LAST; i++) {
      snprintf(path, sizeof(path), "/sys/class/drm/renderD%d/device/driver", i);
      ssize_t len = readlink(path, link, sizeof(link) - 1);

      if (len < 0)
         continue;
      link[len] = 0;
      const char *name = strrchr(link, '/');

      if (strcmp(name ? name + 1 : link, "powervr_sgx"))
         continue;
      snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
      return open(path, O_RDWR | O_CLOEXEC);
   }
   return -1;
}

static int
dmabuf_case(struct gbm_device *gbm, EGLDisplay dpy, const struct dmabuf_fmt *fmt, unsigned w,
            unsigned h, int linear, GLuint pat_prog, GLuint copy_prog)
{
   static const GLfloat quad_pos[4][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1}};
   static const GLfloat quad_uv[4][4] = {{0, 0, 0, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}, {1, 1, 0, 0}};
   static const GLushort idx[6] = {0, 1, 2, 2, 1, 3};
   PFNEGLCREATEIMAGEKHRPROC create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
   PFNEGLDESTROYIMAGEKHRPROC destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
   PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target =
      (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
   const char *filt = linear ? "linear" : "nearest";
   struct gbm_bo *bo = NULL;
   EGLImageKHR img_a = EGL_NO_IMAGE_KHR, img_b = EGL_NO_IMAGE_KHR;
   GLuint tex_a = 0, tex_b = 0, tex_c = 0, fb_a = 0, fb_c = 0;
   uint8_t *ref = NULL, *got = NULL;
   uint32_t stride;
   int fd = -1, fails = 0, bad = 0, drawn = 0;
   unsigned worst = 0, tol = DMABUF_TOL;

   if (!create_image || !destroy_image || !target) {
      printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): no EGLImage entry points\n", fmt->name, w, h,
             filt);
      return 1;
   }
   bo = gbm_bo_create(gbm, w, h, fmt->gbm_format, GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
   if (!bo) {
      printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): gbm_bo_create failed\n", fmt->name, w, h, filt);
      return 1;
   }
   stride = gbm_bo_get_stride(bo);
   fd = gbm_bo_get_fd(bo);
   if (fd < 0) {
      printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): gbm_bo_get_fd failed\n", fmt->name, w, h, filt);
      gbm_bo_destroy(bo);
      return 1;
   }
   ref = malloc((size_t)w * h * 4);
   got = malloc((size_t)w * h * 4);
   if (!ref || !got) {
      printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): out of memory\n", fmt->name, w, h, filt);
      fails = 1;
      goto out;
   }
   {
      EGLint ia[] = {EGL_WIDTH, (EGLint)w,
                     EGL_HEIGHT, (EGLint)h,
                     EGL_LINUX_DRM_FOURCC_EXT, (EGLint)fmt->render_fourcc,
                     EGL_DMA_BUF_PLANE0_FD_EXT, fd,
                     EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                     EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)stride,
                     EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,
                     EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
                     EGL_NONE};

      img_a = create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, ia);
      if (img_a == EGL_NO_IMAGE_KHR) {
         printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): eglCreateImageKHR failed (0x%x)\n",
                fmt->name, w, h, filt, eglGetError());
         fails = 1;
         goto out;
      }
      glGenTextures(1, &tex_a);
      glBindTexture(GL_TEXTURE_2D, tex_a);
      target(GL_TEXTURE_2D, img_a);
      if (glGetError()) {
         printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): glEGLImageTargetTexture2DOES failed\n",
                fmt->name, w, h, filt);
         fails = 1;
         goto out;
      }
      glGenFramebuffers(1, &fb_a);
      glBindFramebuffer(GL_FRAMEBUFFER, fb_a);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_a, 0);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): render FBO incomplete\n", fmt->name, w, h,
                filt);
         fails = 1;
         goto out;
      }
      glViewport(0, 0, (GLsizei)w, (GLsizei)h);
      glDisable(GL_BLEND);
      glDisable(GL_DEPTH_TEST);
      glDisable(GL_CULL_FACE);
      glDisable(GL_SCISSOR_TEST);
      glUseProgram(pat_prog);
      glUniform1f(glGetUniformLocation(pat_prog, "xfmt"), fmt->has_alpha ? 0.0f : 1.0f);
      glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad_pos);
      glEnableVertexAttribArray(0);
      glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
      glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, ref);
      glFinish();
      for (unsigned i = 0; i < w * h; i++) {
         if (!fmt->has_alpha)
            ref[i * 4 + 3] = 255;
         if (fmt->swap_rb) {
            uint8_t t = ref[i * 4];

            ref[i * 4] = ref[i * 4 + 2];
            ref[i * 4 + 2] = t;
         }
         if (ref[i * 4] || ref[i * 4 + 1] || ref[i * 4 + 2])
            drawn = 1;
      }
      if (!drawn) {
         printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): the pattern was not drawn\n", fmt->name,
                w, h, filt);
         fails = 1;
         goto out;
      }
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      {
         EGLint ib[] = {EGL_WIDTH, (EGLint)w,
                        EGL_HEIGHT, (EGLint)h,
                        EGL_LINUX_DRM_FOURCC_EXT, (EGLint)fmt->sample_fourcc,
                        EGL_DMA_BUF_PLANE0_FD_EXT, fd,
                        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                        EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)stride,
                        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,
                        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
                        EGL_NONE};

         img_b = create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, ib);
      }
      if (img_b == EGL_NO_IMAGE_KHR) {
         printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): second eglCreateImageKHR failed (0x%x)\n",
                fmt->name, w, h, filt, eglGetError());
         fails = 1;
         goto out;
      }
      glGenTextures(1, &tex_b);
      glBindTexture(GL_TEXTURE_2D, tex_b);
      target(GL_TEXTURE_2D, img_b);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

      glGenTextures(1, &tex_c);
      glBindTexture(GL_TEXTURE_2D, tex_c);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, NULL);
      glGenFramebuffers(1, &fb_c);
      glBindFramebuffer(GL_FRAMEBUFFER, fb_c);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_c, 0);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         printf("sgx_tri544 (dmabuf %s %ux%u filter=%s): second FBO incomplete\n", fmt->name, w, h,
                filt);
         fails = 1;
         goto out;
      }
      glViewport(0, 0, (GLsizei)w, (GLsizei)h);
      glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      glUseProgram(copy_prog);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, tex_b);
      glUniform1i(glGetUniformLocation(copy_prog, "s"), 0);
      glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad_pos);
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, quad_uv);
      glEnableVertexAttribArray(1);
      glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
      glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, got);
      glFinish();
      for (unsigned y = 0; y < h; y++)
         for (unsigned x = 0; x < w; x++) {
            const uint8_t *g = got + 4 * ((size_t)y * w + x), *e = ref + 4 * ((size_t)y * w + x);
            unsigned off = 0;

            for (unsigned c = 0; c < 4; c++) {
               unsigned d = g[c] > e[c] ? g[c] - e[c] : e[c] - g[c];

               off = d > off ? d : off;
            }
            worst = off > worst ? off : worst;
            if (off > tol) {
               if (bad < DMABUF_MISMATCH_SHOWN)
                  printf("  (%u,%u) got %02x%02x%02x%02x, expected %02x%02x%02x%02x\n", x, y,
                         g[0], g[1], g[2], g[3], e[0], e[1], e[2], e[3]);
               bad++;
            }
         }
      printf("sgx_tri544 (dmabuf %s %ux%u stride %u pitch %u filter=%s): %u of %u pixels off by more "
             "than %u, the largest %u; glGetError %#x\n",
             fmt->name, w, h, stride, stride / 4, filt, (unsigned)bad, w * h, tol, worst,
             glGetError());
      if (bad)
         fails = 1;
   }
out:
   if (fb_c)
      glDeleteFramebuffers(1, &fb_c);
   if (tex_c)
      glDeleteTextures(1, &tex_c);
   if (fb_a)
      glDeleteFramebuffers(1, &fb_a);
   if (tex_b)
      glDeleteTextures(1, &tex_b);
   if (tex_a)
      glDeleteTextures(1, &tex_a);
   if (img_b != EGL_NO_IMAGE_KHR)
      destroy_image(dpy, img_b);
   if (img_a != EGL_NO_IMAGE_KHR)
      destroy_image(dpy, img_a);
   free(ref);
   free(got);
   close(fd);
   gbm_bo_destroy(bo);
   return fails;
}

static int
dmabuf_main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   unsigned w = DMABUF_W_DEFAULT, h = DMABUF_H_DEFAULT;
   int want_nearest = 1, want_linear = 1, want_all = 1, want_fmt[DMABUF_FMT_COUNT] = {0};
   int fd, fails = 0, nc = 0;
   struct gbm_device *gbm;
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLSurface surf;
   EGLContext ctx;
   GLuint pat_prog, copy_prog;

   for (unsigned i = 0; i < DMABUF_FMT_COUNT; i++)
      want_fmt[i] = 0;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "dmabuf"))
         continue;
      else if (!strncmp(argv[i], "filter=", 7)) {
         const char *f = argv[i] + 7;

         want_nearest = !strcmp(f, "nearest") || !strcmp(f, "both");
         want_linear = !strcmp(f, "linear") || !strcmp(f, "both");
         if (!want_nearest && !want_linear) {
            fprintf(stderr, "sgx_tri544 dmabuf: filter=nearest|linear|both\n");
            return 2;
         }
      } else if (!strncmp(argv[i], "fmt=", 4)) {
         const char *f = argv[i] + 4;

         want_all = !strcmp(f, "all");
         if (!want_all) {
            int found = 0;

            for (unsigned k = 0; k < DMABUF_FMT_COUNT; k++)
               if (!strcmp(f, dmabuf_fmts[k].name)) {
                  want_fmt[k] = 1;
                  found = 1;
               }
            if (!found) {
               fprintf(stderr, "sgx_tri544 dmabuf: fmt=xrgb8888|argb8888|xbgr8888|abgr8888|all\n");
               return 2;
            }
         }
      } else if (!strncmp(argv[i], "size=", 5)) {
         if (sscanf(argv[i] + 5, "%ux%u", &w, &h) != 2) {
            fprintf(stderr, "sgx_tri544 dmabuf: size=WxH\n");
            return 2;
         }
      } else {
         fprintf(stderr, "usage: sgx_tri544 dmabuf [filter=nearest|linear|both] "
                         "[fmt=xrgb8888|argb8888|xbgr8888|abgr8888|all] [size=WxH (up to 255)]\n");
         return 2;
      }
   }
   if (!w || !h || w > DMABUF_PX_MAX || h > DMABUF_PX_MAX) {
      fprintf(stderr, "sgx_tri544 dmabuf: size up to %ux%u\n", DMABUF_PX_MAX, DMABUF_PX_MAX);
      return 2;
   }
   fd = dmabuf_open_sgx();
   if (fd < 0) {
      fprintf(stderr, "sgx_tri544 dmabuf: no powervr_sgx render node\n");
      return 2;
   }
   gbm = gbm_create_device(fd);
   if (!gbm) {
      fprintf(stderr, "sgx_tri544 dmabuf: gbm_create_device failed\n");
      close(fd);
      return 2;
   }
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_tri544 dmabuf: no EGL config\n");
      gbm_device_destroy(gbm);
      close(fd);
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_tri544 dmabuf: no context\n");
      gbm_device_destroy(gbm);
      close(fd);
      return 2;
   }
   pat_prog = glCreateProgram();
   glAttachShader(pat_prog, shader(GL_VERTEX_SHADER, vs_src));
   glAttachShader(pat_prog, shader(GL_FRAGMENT_SHADER, fs_dmabuf_pat_src));
   glBindAttribLocation(pat_prog, 0, "a_pos");
   glLinkProgram(pat_prog);
   copy_prog = glCreateProgram();
   glAttachShader(copy_prog, shader(GL_VERTEX_SHADER, vs_tex_src));
   glAttachShader(copy_prog, shader(GL_FRAGMENT_SHADER, fs_tex_src));
   glBindAttribLocation(copy_prog, 0, "a_pos");
   glBindAttribLocation(copy_prog, 1, "a_v0");
   glLinkProgram(copy_prog);
   for (unsigned k = 0; k < DMABUF_FMT_COUNT; k++) {
      if (!want_all && !want_fmt[k])
         continue;
      if (want_nearest)
         fails += dmabuf_case(gbm, dpy, &dmabuf_fmts[k], w, h, 0, pat_prog, copy_prog);
      if (want_linear)
         fails += dmabuf_case(gbm, dpy, &dmabuf_fmts[k], w, h, 1, pat_prog, copy_prog);
   }
   glDeleteProgram(pat_prog);
   glDeleteProgram(copy_prog);
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(dpy, ctx);
   eglDestroySurface(dpy, surf);
   gbm_device_destroy(gbm);
   close(fd);
   return fails ? 1 : 0;
}

int
main(int argc, char **argv)
{
   int arrays = 0, w1 = 0, full = 0, shown = 0, uniform = 0;
   unsigned full_scale = 0; /* "full=K": legs of K times the viewport */
   unsigned slope = 0;      /* "slope=K" */
   unsigned frames = 1;     /* "frames=N" */
   int strip = 0, fan = 0, clear_only = 0;
   int draw4 = 0; /* "draw4": the triangle three times, then a fourth draw covering the target */
   int draw8 = 0, whole = 0; /* whole: the expected pixels are the whole target */
   unsigned d8_cw = 0, d8_ch = 0, d8_legs = 0, d8_n = DRAW8_DRAWS;
   /* "cull=back|front|none" (and "cw": glFrontFace(GL_CW)): draw8's layout with two
    * draws, the first wound CCW, the second CW */
   GLenum cull = 0;
   int cull_test = 0, front_cw = 0;
   GLenum dfunc = 0; /* "depth=": GL_LESS or GL_LEQUAL */
   int dmask = 1;
   float cdepth = 1.0f;
   unsigned dlegs = 0;
   /* "blend=SRC,DST[,EQ]" and "bcol=r,g,b,a": a known color over the clear */
   const char *blend_arg = NULL;
   float bcol[4] = {0.0f, 0.0f, 0.0f, 0.0f};
   GLenum blend_src = GL_ONE, blend_dst = GL_ZERO, blend_eq = GL_FUNC_ADD;
   int blend_on = 0;
   /* "color", "mediump", "vec2", "two", "two4": per-vertex values through n_vary
    * varyings, combined as mode says */
   const GLfloat(*vary)[3][4] = NULL;
   /* the values the reference interpolates: the varyings, or "lit"'s lit colors */
   const GLfloat(*vref)[3][4] = NULL;
   static GLfloat lit_ref[VARY_SETS_MAX][3][4];
   int lit = 0;
   enum vary_mode mode = VARY_NONE;
   const char *vs_vary = NULL, *fs_vary = NULL;
   unsigned n_vary = 0, worst = 0, worst_x = 0, worst_y = 0;
   int tol = getenv("SGX_TRI544_TOL") ? atoi(getenv("SGX_TRI544_TOL")) : VARY_TOL_DEFAULT;
   unsigned size = SIZE_PX_DEFAULT, height = 0, far = 0, far_arg = 0, lo, hi, want, vp;
   char *end;
   float z = DEFAULT_Z;
   float w = DEFAULT_W;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, SIZE_PX_DEFAULT, EGL_HEIGHT, SIZE_PX_DEFAULT,
                                  EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static unsigned char px[SIZE_PX_MAX * SIZE_PX_MAX * 4];
   unsigned differ = 0, red = 0, x0, y0, x1 = 0, y1 = 0;
   unsigned nverts = 3, quad = 0;
   float pv[3][2];
   EGLConfig cfg;
   EGLSurface surf;
   EGLContext ctx;
   EGLint n = 0;
   GLuint tex, fbo, prog;

   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], "glitch"))
         return glitch_main(argc, argv);
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], "rtsample"))
         return rtsample_main(argc, argv);
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], "dmabuf"))
         return dmabuf_main(argc, argv);
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], "tex=cube"))
         return cube_main(argc, argv);
      else if (!strncmp(argv[i], "tex=", 4))
         return tex_main(argc, argv);
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "arrays"))
         arrays = 1;
      else if (!strcmp(argv[i], "strip"))
         strip = 1;
      else if (!strcmp(argv[i], "fan"))
         fan = 1;
      else if (!strcmp(argv[i], "w1"))
         w1 = 1;
      else if (!strcmp(argv[i], "uniform"))
         uniform = 1;
      else if (!strcmp(argv[i], "color"))
         vary = vary_color, n_vary = 1, mode = VARY_COLOR, vs_vary = vs_col_src,
         fs_vary = fs_col_src;
      else if (!strcmp(argv[i], "mediump"))
         vary = vary_med, n_vary = 1, mode = VARY_COLOR, vs_vary = vs_col_src,
         fs_vary = fs_med_src;
      else if (!strcmp(argv[i], "vec2"))
         vary = vary_vec2, n_vary = 1, mode = VARY_VEC2, vs_vary = vs_vec2_src,
         fs_vary = fs_vec2_src;
      else if (!strcmp(argv[i], "two"))
         vary = vary_two, n_vary = 2, mode = VARY_TWO, vs_vary = vs_two_src,
         fs_vary = fs_two_src;
      else if (!strcmp(argv[i], "three2"))
         vary = vary_two, n_vary = 2, mode = VARY_THREE2, vs_vary = vs_three2_src,
         fs_vary = fs_three2_src;
      else if (!strncmp(argv[i], "skip=", 5) && argv[i][5] >= 'a' &&
               (unsigned)(argv[i][5] - 'a') < SKIP_VARIANTS)
         vary = vary_color, n_vary = 1, mode = VARY_COLOR, vs_vary = vs_skip_src,
         fs_vary = fs_skip_src[argv[i][5] - 'a'];
      else if (!strncmp(argv[i], "window=", 7)) {
         unsigned k = strtoul(argv[i] + 7, NULL, 0);

         if (k < WINDOW_VEC4S_MIN || k > WINDOW_VEC4S_MAX) {
            fprintf(stderr, "window=K: K %u..%u\n", WINDOW_VEC4S_MIN, WINDOW_VEC4S_MAX);
            return 2;
         }
         vary = vary_color, n_vary = 1, mode = VARY_COLOR, vs_vary = vs_window_src(k),
         fs_vary = fs_col_src;
         if (getenv("SGX_TRI544_SHOW_VS"))
            fputs(vs_vary, stderr);
      }
      else if (!strcmp(argv[i], "clear"))
         clear_only = 1;
      else if (!strcmp(argv[i], "lit"))
         vary = lit_attr, n_vary = 2, mode = VARY_COLOR, vs_vary = vs_lit_src,
         fs_vary = fs_med_src, lit = full = 1;
      else if (!strcmp(argv[i], "two4"))
         vary = vary_two4, n_vary = 2, mode = VARY_TWO4, vs_vary = vs_two4_src,
         fs_vary = fs_two4_src;
      else if (!strncmp(argv[i], "cull=", 5)) {
         cull_test = draw8 = uniform = 1, d8_n = CULL_DRAWS;
         cull = !strcmp(argv[i] + 5, "back")    ? GL_BACK
                : !strcmp(argv[i] + 5, "front") ? GL_FRONT
                                                : 0;
      } else if (!strncmp(argv[i], "depth=", 6)) {
         dfunc = !strcmp(argv[i] + 6, "lequal") ? GL_LEQUAL : GL_LESS;
         uniform = 1;
      } else if (!strcmp(argv[i], "dmask=0"))
         dmask = 0;
      else if (!strncmp(argv[i], "cdepth=", 7))
         cdepth = strtof(argv[i] + 7, NULL);
      else if (!strcmp(argv[i], "cw"))
         front_cw = 1;
      else if (!strcmp(argv[i], "draw8"))
         draw8 = uniform = 1;
      else if (!strcmp(argv[i], "draw4"))
         draw4 = 1;
      else if (!strcmp(argv[i], "full"))
         full = 1;
      else if (!strncmp(argv[i], "frames=", 7))
         frames = strtoul(argv[i] + 7, NULL, 10);
      else if (!strncmp(argv[i], "slope=", 6))
         full = 1, slope = strtoul(argv[i] + 6, NULL, 10);
      else if (!strncmp(argv[i], "full=", 5))
         full = 1, full_scale = strtoul(argv[i] + 5, NULL, 10);
      else if (!strncmp(argv[i], "z=", 2))
         z = strtof(argv[i] + 2, NULL);
      else if (!strncmp(argv[i], "w=", 2))
         w = strtof(argv[i] + 2, NULL);
      else if (!strncmp(argv[i], "far=", 4))
         far_arg = strtoul(argv[i] + 4, NULL, 10);
      else if (!strncmp(argv[i], "blend=", 6))
         blend_arg = argv[i] + 6;
      else if (!strncmp(argv[i], "bcol=", 5)) {
         if (sscanf(argv[i] + 5, "%f,%f,%f,%f", &bcol[0], &bcol[1], &bcol[2], &bcol[3]) != 4) {
            fprintf(stderr, "sgx_tri544: bcol=r,g,b,a\n");
            return 2;
         }
      } else if (!strncmp(argv[i], "size=", 5)) {
         size = strtoul(argv[i] + 5, &end, 10);
         height = *end == 'x' ? strtoul(end + 1, NULL, 10) : 0;
      } else
         size = 0;
   }
   if (blend_arg) {
      char buf[160];
      char *p[4];

      if (strlen(blend_arg) >= sizeof(buf)) {
         fprintf(stderr, "sgx_tri544: blend= argument too long\n");
         return 2;
      }
      strcpy(buf, blend_arg);
      p[0] = strtok(buf, ",");
      p[1] = p[0] ? strtok(NULL, ",") : NULL;
      p[2] = p[1] ? strtok(NULL, ",") : NULL;
      p[3] = p[2] ? strtok(NULL, ",") : NULL;
      if (!p[0] || !p[1] || p[3] ||
          !blend_lookup(blend_factor_names,
                        sizeof(blend_factor_names) / sizeof(blend_factor_names[0]), p[0],
                        &blend_src) ||
          !blend_lookup(blend_factor_names,
                        sizeof(blend_factor_names) / sizeof(blend_factor_names[0]), p[1],
                        &blend_dst) ||
          (p[2] && !blend_lookup(blend_equation_names,
                                 sizeof(blend_equation_names) / sizeof(blend_equation_names[0]),
                                 p[2], &blend_eq))) {
         fprintf(stderr, "sgx_tri544: blend=SRC,DST[,ADD|SUBTRACT|REVERSE_SUBTRACT]\n");
         return 2;
      }
      blend_on = 1;
   }
   /* (a literal w of 1.0 in the program can't be scaled) */
   if (w1)
      w = DEFAULT_W;
   if (!height)
      height = size;
   for (unsigned k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++)
      if (sizes[k].px == size && height == size)
         far = sizes[k].far;
   if (far_arg)
      far = far_arg > TRI_NEAR_PX + 1 && far_arg <= size && far_arg <= height ? far_arg : 0;
   if (!far && size > TRI_NEAR_PX + FAR_INSET_PX && height > TRI_NEAR_PX + FAR_INSET_PX)
      far = (size < height ? size : height) - FAR_INSET_PX;
   if (!far || size > SIZE_PX_MAX || height > SIZE_PX_MAX) {
      fprintf(stderr, "usage: sgx_tri544 [size=N|WxH] [full|full=K|slope=K] [frames=N] [arrays] [strip] [fan] [far=N] "
                      "[z=<f>] [w=<f>] [w1] [uniform] [clear] [color|mediump|vec2|two|two4|three2|lit] "
                      "[draw4|draw8] [cull=back|front|none [cw]]\n"
                      "  [depth=less|lequal [dmask=0] [cdepth=<f>]]\n"
                      "  [blend=SRC,DST[,ADD|SUBTRACT|REVERSE_SUBTRACT] [bcol=r,g,b,a]]\n"
                      "  sgx_tri544 glitch [target=N] [fbo|pbuf] [vp=WxH] [vpx=X] [vpy=Y|LO,HI[,STEP]]\n"
                      "                   [quad=S] [zwin=F] [runs=N] [tri=two|one] [twopass]\n"
                      "                   [nodraw] [scissor] [vary] [quiet]\n"
                      "  sgx_tri544 dmabuf [filter=nearest|linear|both] [fmt=xrgb8888|argb8888|xbgr8888|abgr8888|all] [size=WxH]\n");
      return 2;
   }
   if (blend_on && (full || draw8 || draw4 || dfunc || vary || slope || quad)) {
      fprintf(stderr, "sgx_tri544: blend= draws the default triangle only\n");
      return 2;
   }
   /* the viewport: a square of a power of two from (0,0), over the target, so that the
    * clip coordinates below are exact */
   for (vp = 1; vp < size || vp < height; vp <<= 1)
      ;
   /* the triangle and what it should cover: the fill rule's L (L - 1) / 2
    * for legs of L, or the whole target */
   if (full) {
      lo = 0, hi = size - 1, want = size * height;
      if (slope) {
         /* (0,0), (K vp, K vp / 2), (0, K vp): the first edge is y = x / 2 */
         want = 0;
         verts[1][0] = verts[2][1] = (GLfloat)(slope * vp);
         verts[1][1] = (GLfloat)(slope * vp / 2);
         for (unsigned y = 0; y < height; y++)
            for (unsigned x = 0; x < size; x++)
               want += SLOPE_IN(x, y);
      } else if (full_scale) {
         verts[1][0] = verts[2][1] = (GLfloat)(full_scale * vp);
      } else if (FULL_SCALE * vp < TA_COORD_PX_MAX) {
         verts[1][0] = verts[2][1] = (GLfloat)(FULL_SCALE * vp);
      } else {
         quad = 1, nverts = QUAD_VERTS;
         verts[1][0] = verts[3][0] = (GLfloat)size;
         verts[2][1] = verts[3][1] = (GLfloat)height;
      }
   } else {
      unsigned legs = far - TRI_NEAR_PX;

      lo = TRI_NEAR_PX, hi = far - TRI_HI_INSET, want = legs * (legs - 1) / 2;
      verts[0][0] = verts[0][1] = verts[1][1] = verts[2][0] = TRI_NEAR_PX;
      verts[1][0] = verts[2][1] = (GLfloat)far;
   }
   if (draw8) {
      /* cell 0's triangle; the draws move it by whole cells */
      d8_cw = size / DRAW8_COLS, d8_ch = height / DRAW8_ROWS;
      d8_legs = (d8_cw < d8_ch ? d8_cw : d8_ch) - 2 * DRAW8_INSET;
      if (d8_cw < DRAW8_LEGS_MIN + 2 * DRAW8_INSET || d8_ch < DRAW8_LEGS_MIN + 2 * DRAW8_INSET) {
         fprintf(stderr, "sgx_tri544: draw8 needs a larger target\n");
         return 2;
      }
      lo = DRAW8_INSET, hi = DRAW8_INSET + d8_legs - TRI_HI_INSET;
      want = d8_n * d8_legs * (d8_legs - 1) / 2;
      verts[0][0] = verts[0][1] = verts[1][1] = verts[2][0] = DRAW8_INSET;
      verts[1][0] = verts[2][1] = (GLfloat)(DRAW8_INSET + d8_legs);
   }
   if (dfunc) {
      /* the first draw's triangle; the others move it by their places */
      dlegs = (size < height ? size : height) * DEPTH_LEGS_NUM / DEPTH_LEGS_DEN;
      verts[0][0] = verts[0][1] = verts[1][1] = verts[2][0] = DEPTH_INSET;
      verts[1][0] = verts[2][1] = (GLfloat)(DEPTH_INSET + dlegs);
   }
   /* draw4's fourth draw covers the target */
   whole = full || draw4;
   if (draw4)
      lo = 0, hi = size - 1, want = size * height;
   x0 = size, y0 = height;
   if (vary && (quad || draw4 || draw8)) {
      fprintf(stderr, "sgx_tri544: the varying modes draw one triangle (no draw4, draw8, full past "
                      "%u pixels)\n", TA_COORD_PX_MAX / FULL_SCALE / 2);
      return 2;
   }
   /* the triangle's window corners, for the varyings' reference */
   for (unsigned v = 0; v < 3; v++)
      pv[v][0] = verts[v][0], pv[v][1] = verts[v][1];
   /* window pixels and depth to clip coordinates (the viewport maps them back) */
   for (unsigned v = 0; v < nverts; v++) {
      verts[v][0] =(verts[v][0] * CLIP_PER_PX_SCALE / (float)vp - 1.0f) * w;
      verts[v][1] = (verts[v][1] * CLIP_PER_PX_SCALE / (float)vp - 1.0f) * w;
      verts[v][2] = (z * CLIP_PER_PX_SCALE - 1.0f) * w;
      verts[v][3] = w;
   }
   vref = vary;
   if (lit) {
      /* hand in the clip corners times the projection's inverse, and light
       * each on the CPU */
      double m[LIT_N][LIT_N], inv[LIT_N][LIT_N];

      for (unsigned r = 0; r < LIT_N; r++)
         for (unsigned c = 0; c < LIT_N; c++)
            m[r][c] = (r == c) + LIT_MVP_FILL;
      lit_invert(m, inv);
      for (unsigned v = 0; v < 3; v++) {
         GLfloat c[LIT_N];

         memcpy(c, verts[v], sizeof(c));
         for (unsigned r = 0; r < LIT_N; r++) {
            double s = 0.0;

            for (unsigned k = 0; k < LIT_N; k++)
               s += inv[r][k] * c[k];
            verts[v][r] = (GLfloat)s;
         }
         lit_vertex(verts[v], lit_attr[1][v], lit_attr[0][v], lit_ref[0][v]);
      }
      vref = (const GLfloat(*)[3][4])lit_ref;
   }

   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "sgx_tri544: no EGL config\n");
      return 2;
   }
   if (dfunc) {
      /* a window-system depth buffer's config, as es2gears asks for one */
      static const EGLint zattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                     EGL_OPENGL_ES2_BIT, EGL_DEPTH_SIZE, 1, EGL_NONE};
      EGLConfig zcfg;
      EGLint zn = 0, zbits = 0;

      if (!eglChooseConfig(dpy, zattr, &zcfg, 1, &zn) || !zn) {
         fprintf(stderr, "sgx_tri544: no EGL config with a depth buffer\n");
         return 2;
      }
      eglGetConfigAttrib(dpy, zcfg, EGL_DEPTH_SIZE, &zbits);
      printf("sgx_tri544: an EGL config with %d depth bits\n", zbits);
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_tri544: no context\n");
      return 2;
   }

   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (dfunc) {
      GLuint rb;

      glGenRenderbuffers(1, &rb);
      glBindRenderbuffer(GL_RENDERBUFFER, rb);
      glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, size, height);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
   }
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "sgx_tri544: the FBO is incomplete\n");
      return 2;
   }

   prog = glCreateProgram();
   glAttachShader(prog, shader(GL_VERTEX_SHADER,
                               vs_vary ? vs_vary
                               : uniform   ? vs_uni_src
                               : w1        ? vs_w1_src
                                           : vs_src));
   glAttachShader(prog, shader(GL_FRAGMENT_SHADER, fs_vary ? fs_vary
                                                   : uniform   ? fs_uni_src
                                                   : blend_on  ? fs_blend_src
                                                               : fs_src));
   glBindAttribLocation(prog, 0, "a_pos");
   glBindAttribLocation(prog, 1, "a_v0");
   glBindAttribLocation(prog, 2, "a_v1");
   glLinkProgram(prog);
   glUseProgram(prog);
   if (lit) {
      GLfloat mvp[LIT_N * LIT_N];

      for (unsigned k = 0; k < LIT_N * LIT_N; k++)
         mvp[k] = (GLfloat)((k % (LIT_N + 1) == 0) + LIT_MVP_FILL);
      glUniformMatrix4fv(glGetUniformLocation(prog, "u_mvp"), 1, GL_FALSE, mvp);
      glUniformMatrix4fv(glGetUniformLocation(prog, "u_mv"), 1, GL_FALSE, lit_mv);
   }
   if (uniform) {
      glUniform4f(glGetUniformLocation(prog, "u_off"), 0.0f, 0.0f, 0.0f, 0.0f);
      if (draw8)
         glUniform4fv(glGetUniformLocation(prog, "u_color"), 1, draw8_color[0]);
      else
         glUniform4f(glGetUniformLocation(prog, "u_color"), 1.0f, 0.0f, 0.0f, 1.0f);
   }

   glViewport(0, 0, vp, vp);
   if (blend_on) {
      glClearColor(0.0f, 0.0f, 0.5f, 1.0f);
      glEnable(GL_BLEND);
      glBlendColor(bcol[0], bcol[1], bcol[2], bcol[3]);
      glBlendFunc(blend_src, blend_dst);
      glBlendEquation(blend_eq);
   } else {
      glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
   }
   glClearDepthf(cdepth);
   glClear(GL_COLOR_BUFFER_BIT | (dfunc ? GL_DEPTH_BUFFER_BIT : 0));
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, verts);
   for (unsigned k = 0; k < n_vary; k++) {
      glEnableVertexAttribArray(1 + k);
      glVertexAttribPointer(1 + k, 4, GL_FLOAT, GL_FALSE, 0, vary[k]);
   }
   /* "frames=N": N - 1 frames of the triangle first, each read back (one
    * render each, through the context's next slot), then the mode's own */
   for (unsigned k = 1; k < frames; k++) {
      glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, indices);
      glReadPixels(0, 0, size, height, GL_RGBA, GL_UNSIGNED_BYTE, px);
      glClear(GL_COLOR_BUFFER_BIT | (dfunc ? GL_DEPTH_BUFFER_BIT : 0));
   }
   if (dfunc) {
      unsigned bad = 0, got[DEPTH_DRAWS] = {0};

      glEnable(GL_DEPTH_TEST);
      glDepthFunc(dfunc);
      glDepthMask(dmask ? GL_TRUE : GL_FALSE);
      for (unsigned d = 0; d < DEPTH_DRAWS; d++) {
         float ox = (float)(depth_off[d][0] * size / DEPTH_OFF_DEN),
               oy = (float)(depth_off[d][1] * height / DEPTH_OFF_DEN);

         /* the vertices sit at window depth z: move them to depth_z */
         glUniform4f(glGetUniformLocation(prog, "u_off"), ox * CLIP_PER_PX_SCALE / vp * w,
                     oy * CLIP_PER_PX_SCALE / vp * w, (depth_z[d] - z) * CLIP_PER_PX_SCALE * w,
                     0.0f);
         glUniform4fv(glGetUniformLocation(prog, "u_color"), 1, depth_color[d]);
         glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, indices);
      }
      glReadPixels(0, 0, size, height, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned y = 0; y < height; y++) {
         for (unsigned x = 0; x < size; x++) {
            const unsigned char *p = px + 4 * (y * size + x);
            unsigned char ref[4] = {0, 0, 255, 255};
            float dz = cdepth;
            int top = -1;

            for (unsigned d = 0; d < DEPTH_DRAWS; d++) {
               int dx = (int)x - (int)(depth_off[d][0] * size / DEPTH_OFF_DEN) - DEPTH_INSET;
               int dy = (int)y - (int)(depth_off[d][1] * height / DEPTH_OFF_DEN) - DEPTH_INSET;

               if (dx < 0 || dy < 0 || dx + dy > (int)dlegs - TRI_HI_INSET ||
                   !depth_pass(dfunc, depth_z[d], dz))
                  continue;
               top = (int)d;
               if (dmask)
                  dz = depth_z[d];
            }
            if (top >= 0)
               for (unsigned c = 0; c < 4; c++)
                  ref[c] = (unsigned char)(depth_color[top][c] * 255.0f + 0.5f);
            if (memcmp(p, ref, 4)) {
               if (bad++ < ROWS_SHOWN_MAX)
                  printf("  (%u,%u) %02x%02x%02x%02x, expected %02x%02x%02x%02x\n", x, y, p[0],
                         p[1], p[2], p[3], ref[0], ref[1], ref[2], ref[3]);
            } else if (top >= 0) {
               got[top]++;
            }
         }
      }
      printf("sgx_tri544 (%ux%u, depth %s, mask %d, clear depth %g, legs %u): %u pixels "
             "wrong; pixels right per draw: %u %u %u; glGetError %#x\n",
             size, height, dfunc == GL_LESS ? "less" : "lequal", dmask, cdepth, dlegs, bad,
             got[0], got[1], got[2], glGetError());
      return bad ? 1 : 0;
   }
   if (clear_only) {
      /* "clear": the clear alone, a frame with no draw; every pixel the
       * clear's blue */
      unsigned bad = 0;

      glReadPixels(0, 0, size, height, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned i = 0; i < size * height; i++)
         bad += px[4 * i] != 0 || px[4 * i + 1] != 0 || px[4 * i + 2] != 255 ||
                px[4 * i + 3] != 255;
      printf("sgx_tri544 (%ux%u, clear only): %u of %u pixels not the clear; glGetError %#x\n",
             size, height, bad, size * height, glGetError());
      return bad ? 1 : 0;
   }
   if (quad)
      glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, quad_indices);
   else if (strip)
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 3);
   else if (fan)
      glDrawArrays(GL_TRIANGLE_FAN, 0, 3);
   else if (arrays)
      glDrawArrays(GL_TRIANGLES, 0, 3);
   else if (!cull_test)
      glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, indices);
   if (draw8) {
      /* the other seven draws, each moved by whole cells (exact in clip
       * coordinates) with its own color; the first is drawn above */
      if (cull)
         glEnable(GL_CULL_FACE), glCullFace(cull);
      glFrontFace(front_cw ? GL_CW : GL_CCW);
      for (unsigned d = cull_test ? 0 : 1; d < d8_n; d++) {
         float ox = (float)(d % DRAW8_COLS * d8_cw), oy = (float)(d / DRAW8_COLS * d8_ch);

         glUniform4f(glGetUniformLocation(prog, "u_off"), ox * CLIP_PER_PX_SCALE / vp * w,
                     oy * CLIP_PER_PX_SCALE / vp * w, 0.0f, 0.0f);
         glUniform4fv(glGetUniformLocation(prog, "u_color"), 1, draw8_color[d]);
         glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT,
                        !cull_test ? indices : d % 2 ? cull_cw_indices : cull_ccw_indices);
      }
   }
   if (draw4) {
      /* draws 2 and 3 repeat the triangle; draw 4 covers the whole target, so every
       * pixel is red (the frame holds every draw in one TA kick) */
      static GLfloat cover[3][4];

      for (unsigned v = 0; v < 3; v++) {
         cover[v][0] = v == 1 ? 3.0f : -1.0f;
         cover[v][1] = v == 2 ? 3.0f : -1.0f;
         cover[v][2] = verts[v][2] / verts[v][3];
         cover[v][3] = 1.0f;
      }
      for (unsigned d = 0; d < 2; d++)
         glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, indices);
      glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, cover);
      glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, indices);
   }
   glReadPixels(0, 0, size, height, GL_RGBA, GL_UNSIGNED_BYTE, px);
   if (blend_on)
      return blend_check(px, size, height, lo, hi, blend_src, blend_dst, blend_eq, bcol);
   if (slope) {
      /* every pixel: red where its center is above the edge y = x / 2 */
      unsigned bad = 0, n_red = 0;

      for (unsigned y = 0; y < height; y++) {
         for (unsigned x = 0; x < size; x++) {
            const unsigned char *p = px + 4 * (y * size + x);
            int in = SLOPE_IN(x, y);
            const unsigned char *ref = in ? red_px : clear_px;

            if (memcmp(p, ref, 4)) {
               if (bad++ < ROWS_SHOWN_MAX)
                  printf("  (%u,%u) %02x%02x%02x%02x, expected %02x%02x%02x%02x\n", x, y, p[0],
                         p[1], p[2], p[3], ref[0], ref[1], ref[2], ref[3]);
            } else {
               n_red += in;
            }
         }
      }
      printf("sgx_tri544 (%ux%u, slope %u, far vertex at %u px): %u pixels wrong, %u red of "
             "%u; glGetError %#x\n", size, height, slope, slope * vp, bad, n_red, want,
             glGetError());
      return bad ? 1 : 0;
   }

   if (draw8) {
      /* every pixel against its cell's triangle */
      unsigned bad = 0, got[DRAW8_DRAWS] = {0};

      for (unsigned y = 0; y < height; y++) {
         for (unsigned x = 0; x < size; x++) {
            const unsigned char *p = px + 4 * (y * size + x);
            unsigned cx = x / d8_cw, cy = y / d8_ch, d = cy * DRAW8_COLS + cx;
            int dx = (int)(x % d8_cw) - DRAW8_INSET, dy = (int)(y % d8_ch) - DRAW8_INSET;
            int in = cx < DRAW8_COLS && cy < DRAW8_ROWS && d < d8_n &&
                     !d8_culled(d, cull, front_cw) &&
                     dx >= 0 && dy >= 0 &&
                     dx + dy <= (int)d8_legs - TRI_HI_INSET;
            unsigned char ref[4] = {0, 0, 255, 255};

            if (in)
               for (unsigned c = 0; c < 4; c++)
                  ref[c] = (unsigned char)(draw8_color[d][c] * 255.0f + 0.5f);
            if (memcmp(p, ref, 4)) {
               if (bad++ < ROWS_SHOWN_MAX)
                  printf("  (%u,%u) %02x%02x%02x%02x, expected %02x%02x%02x%02x\n", x, y, p[0],
                         p[1], p[2], p[3], ref[0], ref[1], ref[2], ref[3]);
            } else if (in) {
               got[d]++;
            }
         }
      }
      printf("sgx_tri544 (%ux%u, %s, legs %u): %u pixels wrong; per draw right:", size,
             height,
             !cull_test         ? "draw8"
             : cull == GL_BACK  ? "cull back"
             : cull == GL_FRONT ? "cull front"
                                : "cull none",
             d8_legs, bad);
      for (unsigned d = 0; d < d8_n; d++)
         printf(" %u", got[d]);
      printf(" (each drawn %u); glGetError %#x\n", d8_legs * (d8_legs - 1) / 2, glGetError());
      return bad ? 1 : 0;
   }

   for (unsigned y = 0; y < height; y++) {
      for (unsigned x = 0; x < size; x++) {
         const unsigned char *p = px + 4 * (y * size + x);

         if (p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255)
            continue; /* the clear */
         differ++;
         if (vary) {
            unsigned off = vary_off(mode, vref, pv, x, y, p);

            red += off <= (unsigned)tol;
            if (off > worst)
               worst = off, worst_x = x, worst_y = y;
         } else {
            red += p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255;
         }
         x0 = x < x0 ? x : x0, y0 = y < y0 ? y : y0;
         x1 = x > x1 ? x : x1, y1 = y > y1 ? y : y1;
      }
   }
   printf("sgx_tri544 (%ux%u%s, %s, z %g, w %g%s): %u pixels differ from the clear, %u red, "
          "box (%u,%u)-(%u,%u); expected %u, box (%u,%u)-(%u,%u); pixel (0,0) %02x%02x%02x%02x, "
          "(%u,%u) %02x%02x%02x%02x; glGetError %#x\n",
          size, height, full ? ", full" : draw4 ? ", draw4" : "",
          strip ? "glDrawArrays strip 0 1 2"
                : fan   ? "glDrawArrays fan 0 1 2"
                        : arrays ? "glDrawArrays 0 1 2" : "glDrawElements 1 0 2",
          z, w, w1 ? ", w 1.0 in the program" : "", differ, red, x0, y0, x1, y1, want, lo, lo, hi,
          whole ? height - 1 : hi, px[0], px[1], px[2], px[3], PROBE_PX, PROBE_PX,
          px[4 * (PROBE_PX * size + PROBE_PX)], px[4 * (PROBE_PX * size + PROBE_PX) + 1],
          px[4 * (PROBE_PX * size + PROBE_PX) + 2], px[4 * (PROBE_PX * size + PROBE_PX) + 3],
          glGetError());
   if (vary) {
      /* ("red" above counts the pixels within tol of the reference) */
      const unsigned probe[][2] = {{lo, lo}, {hi, lo}, {lo, hi}, {worst_x, worst_y}};

      printf("sgx_tri544: %u varying%s: %u of %u pixels within %d of the reference, the "
             "largest error %u at (%u,%u)\n", n_vary, n_vary > 1 ? "s" : "", red, differ, tol,
             worst, worst_x, worst_y);
      for (unsigned k = 0; k < sizeof(probe) / sizeof(probe[0]); k++) {
         unsigned char ref[4];
         const unsigned char *p = px + 4 * (probe[k][1] * size + probe[k][0]);

         vary_ref(mode, vref, pv, probe[k][0], probe[k][1], ref);
         printf("  (%u,%u) %02x%02x%02x%02x, reference %02x%02x%02x%02x\n", probe[k][0],
                probe[k][1], p[0], p[1], p[2], p[3], ref[0], ref[1], ref[2], ref[3]);
      }
   }
   /* the rows whose run of differing pixels isn't the expected one: row y
    * runs from lo to hi - (y - lo) for the triangle, lo to hi for full */
   for (unsigned y = 0; y < height && shown < ROWS_SHOWN_MAX; y++) {
      int r_lo = -1, r_hi = -1, n_row = 0;
      int want_lo = y >= lo && (whole ? y < height : y <= hi) ? (int)lo : -1;
      int want_hi = want_lo < 0 ? -1 : whole ? (int)hi : (int)(lo + hi) - (int)y;

      for (unsigned x = 0; x < size; x++) {
         const unsigned char *p = px + 4 * (y * size + x);

         if (p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255)
            continue;
         r_lo = r_lo < 0 ? (int)x : r_lo;
         r_hi = (int)x;
         n_row++;
      }
      if (r_lo == want_lo && r_hi == want_hi && n_row == (r_lo < 0 ? 0 : r_hi - r_lo + 1))
         continue;
      printf("  row %u: %d differ, x %d-%d (expected %d-%d)\n", y, n_row, r_lo, r_hi, want_lo,
             want_hi);
      shown++;
   }
   if (differ == want && (x0 != lo || x1 != hi || y0 != lo || y1 != (whole ? height - 1 : hi)))
      printf("sgx_tri544: the count is right, the box (%u,%u)-(%u,%u) not\n", lo, lo, hi,
             whole ? height - 1 : hi);
   /* a failed run's tiles: . all the clear, # all red, + both, x another color */
   for (unsigned ty = 0; (differ != want || red != want) && ty * TILE_PX < height; ty++) {
      char line[MAP_COLS_MAX + 1];
      unsigned tx;

      for (tx = 0; tx * TILE_PX < size && tx < MAP_COLS_MAX; tx++) {
         unsigned n_clear = 0, n_red = 0, n_px = 0;

         for (unsigned y = ty * TILE_PX; y < (ty + 1) * TILE_PX && y < height; y++)
            for (unsigned x = tx * TILE_PX; x < (tx + 1) * TILE_PX && x < size; x++) {
               const unsigned char *p = px + 4 * (y * size + x);

               n_px++;
               n_clear += p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255;
               n_red += p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255;
            }
         line[tx] = n_clear == n_px ? '.'
                    : n_red == n_px ? '#'
                    : n_clear + n_red == n_px ? '+'
                                              : 'x';
      }
      line[tx] = 0;
      printf("  map %2u %s\n", ty, line);
   }
   return differ == want && red == want ? 0 : 1;
}
