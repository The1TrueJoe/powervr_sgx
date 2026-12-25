/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_gl21_544: desktop OpenGL 2.1 on the SGX544 through a surfaceless EGL context (no window,
 * a 64 x 64 pbuffer), one case a run:
 *
 *   version   GL_VERSION and GL_SHADING_LANGUAGE_VERSION are at least 2.1 and 1.20, and the
 *             extensions their gates need are there (ARB_shadow, EXT_texture_sRGB, ...)
 *   quads     glBegin(GL_QUADS), GL_QUAD_STRIP and GL_POLYGON with fixed-function colors,
 *             and a glDrawArrays of GL_QUADS from a client array: each fills its cell
 *   varyfit   the built-in varyings past eight vec4s: eight coordinates of two components, both colors
 *             and fog, each component shown by itself, for every vertex stage (fixed function, GLSL,
 *             ARB program) with every pixel stage, one of them swapped at a time
 *   varyfitback, varyfitinterp, varyfitsprite
 *             the same two-sided; interpolated in perspective, smooth and flat; with each coordinate
 *             replaced by a point sprite's
 *   depthtex  a GL_DEPTH_COMPONENT24 texture of four depths sampled by a GLSL 1.20 program as a
 *             sampler2D (DEPTH_TEXTURE_MODE LUMINANCE: the depth in R, G and B)
 *   depthrt   a depth texture rendered into, a plane sloped both ways over several blocks of the
 *             stored depth, then sampled: each pixel's depth (needs SGX_DEPTH_RT_TEXTURE=1)
 *   shadow    the same texture through sampler2DShadow / shadow2D with GL_COMPARE_R_TO_TEXTURE,
 *             LEQUAL and GREATER: 1 where the reference passes, 0 where it fails
 *   flat      glShadeModel(GL_FLAT): triangles and a quad whose vertices have different
 *             colors take their provoking (last) vertex's color in every pixel
 *   zls       depth and stencil kept across renders: a red quad behind the first render's
 *             green stays hidden, and a stencil-EQUAL blue quad lands only where it wrote
 *   border    CLAMP_TO_BORDER: outside the texture is the border color, inside the texture, with
 *             NEAREST and LINEAR filters, and LINEAR is half of each on the edge
 *   logicop   glLogicOp: all sixteen, four at a time, over a clear color, and one with a color
 *             mask
 *   stipple   glPolygonStipple: every pixel of a full quad against a pattern with no symmetry (not
 *             with SGX_DISCARD=0)
 *   tex3d     3D textures: the nearest slice, two mixed, r repeated, and s at its edge for each wrap
 *   tex3dmip  a mipmapped 3D texture, each level its own red and each slice its own green: every filter,
 *             an uneven size, a base level, a bias, generated levels, against the same worked out here
 *   rect, tex1d  a rectangle texture and a 1D one, by the fixed function and by GLSL
 *   grad      texture2DGradARB, textureCubeGradARB and texture2DRectGradARB: the level a gradient asks for
 *   packed3d  3D textures of the packed types (8_8_8_8, 4_4_4_4, 5_5_5_1, 5_6_5)
 *   rtmip     every level of a mipmapped texture rendered into, read back and sampled
 *   rtcube    every face of a cube map rendered into, read back and sampled, with mipmaps and without
 *   rtkeep    every level and face uploaded, drawn into at one pixel and read back: the rest unchanged
 *   varyings  programs of one to eight varying vec4s, as quads and as points of the default size
 *   arbtemps  an ARB fragment program of 16 temporaries
 *   attribs   a program of 12 vertex attributes
 *   uarrN     a uniform array of N vec4s read at an index of the vertex's, every element, new values between
 *             two draws of a frame; uarrfsN: by the pixel program; uarrmany: several arrays; uarrwildN:
 *             indices out of the array; uarrdraws: 600 draws a frame with new values each
 *   skinN     ms a frame of 6144 vertices, each moved by four of N bones (rigidN: by one)
 *   pickN, pickfsN  ms a frame of four weighted reads of an array of N vec4s (N at most 16) at indices known
 *             only at run time, in each of 6144 vertices, or in each pixel of 64 blended layers
 *   depthonly a framebuffer of a depth texture alone (a shadow map), then sampled
 *   zlsread1600x1200, zlstime1600x1200  (any size) a rendered depth texture's stored words read in place
 *             (SGX_DEPTH_RAW), each against the CPU's view of them; and the time of such a read. Without
 *             the switch: the same on a texture of its own, and the time over the sampled copy
 *   depthin, depthin1600x1200  (any size) a rendered depth texture read with every wrap, filter and compare,
 *             plain and projected, against glReadPixels' depths. In place (SGX_DEPTH_INPLACE=1, the default)
 *             and from the sampled copy (0) must both pass. G21_DEPTHIN="S T F C P" draws one of them
 *   depthinsteady  60 frames that render a shadow map, some of them empty, and read it in three draws: right
 *             in every frame, and after the first ones no program is made (the driver's statistics)
 *   pcf, pcfWxH, pcfes, pcfesWxH  a depth texture of known depths, rendered and uploaded, read with a compare
 *             (shadow2D; pcfes: OpenGL ES 2.0 and shadow2DEXT), NEAREST and LINEAR, four functions and four
 *             references, against the nearest compare and GL's 2 x 2 filter of four worked out here
 *   pcftime, pcftimeWxH  the time of a full draw over a rendered depth texture: plain reads and compares,
 *             NEAREST and LINEAR, plain and projected (1024 x 1024); never fails
 *   pcfscene, pcfsceneN  frames of a shadow-mapped scene, a depth pass into N x N (1024) and a lit pass of
 *             800 x 600 through shadow2DProj, compare NEAREST then LINEAR: the time of a frame and the lit part
 *   keptcoord  a read at a varying's own s or t beside a worked out one, for a compiler fault it had
 *   fborows   framebuffers of depth and stencil alone, and targets first written by an upload, a copy or a
 *             blit: what a render writes into them, and what it leaves
 *   manydraws eight frames of 12000 draws, each with its own texture state and constant
 *   edgeflag  glEdgeFlag: an outline without the edge that is flagged off (not done by the driver)
 *   derivs    dFdx, dFdy and fwidth of computed values, the same in every pixel of two triangles
 *   linestipple  glLineStipple: along each axis both ways, at a slope, with a factor, in perspective,
 *             blended, and each segment of a strip from its own start
 *   discardlines  lines and points whose alpha test fails for half of them, over a clear color, and
 *             with a depth buffer written
 *   polymode  glPolygonMode: GL_LINE draws a quad's outline with no diagonal and a triangle
 *             strip's with it, GL_POINT its corners alone, and GL_FILL again fills
 *   zlsflat   a depth clear nothing wrote over, which no render stores: still there in the next ones
 *             (a process of its own: the pbuffer's first render)
 *   polyoffset  glPolygonOffset: units and factor, each way, by how much, and off again after
 *
 *   query     occlusion queries: drawn, hidden, half hidden, nothing drawn, over two renders, more in a
 *             frame than the hardware has result words, and draws outside a query
 *   msaa64, msaa256, msaa1024  a 4x renderbuffer of that size resolved by glBlitFramebuffer: a
 *             checker of 16 x 16 colors over all of it, edges a quarter of a pixel apart on both
 *             axes, and depth kept over renders. Prints the edges' pixels
 *   pounits   prints how far a unit of glPolygonOffset moves a flat quad, in float32 steps, at four
 *             depths; never fails
 *   intvary   GLSL ES 3.00 flat integer varyings: a highp ivec2 and uint (negative values, values
 *             past 24 bits, words that are NaNs as floats) and a mediump int, from uniforms (an ES
 *             context: MESA_GLES_VERSION_OVERRIDE=3.0, and SGX_NATIVE_INTS=1 on the SGX544)
 *   flatbits  the same for a flat highp vec4 float whose bits must come through: a NaN with a
 *             payload, a denormal, an infinity and -0, compared as bits
 *
 *   npotseam  a 63 x 57 mipmapped texture read across the wrap with every filter and level, against the
 *             filter worked out here (SGX_LEVEL_READS=1: the mipmaps read a level at a time)
 *   npotkept, npotcycle, npotnew, npotrespec, npotfill  the time of a frame drawing with such a texture:
 *             one kept, eight in turn, a new one or new images each frame, one over 1024 x 1024; never fails
 *   costtab   the time of a frame of one pixel program over 1024 x 1024, an ingredient of a program each
 *             (reads plain, dependent, at a LOD, biased, 2 to 8 at once; arithmetic; registers; branches)
 *   wrapcost  the same for a plain read of NPOT REPEAT textures as the driver draws them (SGX_NPOT_WRAP);
 *             both never fail
 *   xfb       transform feedback (SGX_ES3=1, MESA_GLES_VERSION_OVERRIDE=3.0): every captured word, the
 *             primitives' query, and the captured buffer drawn from at once
 *   xfblong   the same for XFB_LONG_VERTS vertices (70001), XFB_LONG_TIMES times (1), until one is wrong
 *   xfbplain  the same points with no transform feedback, outside the view, and whether they end
 *   npotmip   prints the texel a NEAREST read at a fixed level of a 63 x 57 mipmapped texture takes,
 *             each texel its own x in red and y in green, with REPEAT and MIRRORED_REPEAT across s = 1:
 *             the level size the sampler scales and wraps by; never fails
 *   visindex  one visible quad in a query of its own, a render each, for SGX544_PROBE_VIS_INDEX and the
 *             module's probe_vis_log (the results are in dmesg); never fails
 *   viscost   prints the time of a frame of 8 draws with no query, one around them all and one each,
 *             small draws and full ones; never fails
 *   mscost    prints the time of a frame of 8 full draws at 1x and at 4x, 64, 256 and 1024 pixels a
 *             side (sgx544_msaa=1); never fails
 *   miplevel  the mip level a read takes, every level its own gray, as the texels a pixel grow by an
 *             eighth of a level a step: plain, at a computed coordinate, projected, and with biases,
 *             of a 2D texture and a cube map. Prints each read's levels; a step within a quarter of a
 *             level of a switch may go either way
 *
 * Prints each wrong cell and one RESULT line; exit 0 when every cell is right and no GL error
 * was raised.
 *
 * Build (armhf, musl, against an -Dopengl=true Mesa):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 \
 *     -I<mesa armhf install>/usr/include mesa/tests/sgx_gl21_544.c \
 *     -L<mesa armhf install>/usr/lib -lEGL -o sgx_gl21_544
 * Run with EGL_PLATFORM=surfaceless:
 *   sgx_gl21_544 CASE
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define G21_EGL_PLATFORM_SURFACELESS 0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */
#define G21_SIZE_PX     64
#define G21_CHANNELS    4
#define G21_CELLS       4                     /* a row of four cells, each a quarter wide */
#define G21_CELL_PX     (G21_SIZE_PX / G21_CELLS)
#define G21_BORDER_PX   2                     /* cell edges not checked */
#define G21_TOL         2                     /* per channel, of 255 */
#define G21_FULL        0xff
/* the texture unit's LINEAR weight is 6 bits of a position a hair low (sgx544-a31.md "NPOT linear
 * filtering is a fixed-point lerp"): halfway between two texels it is 32 or 31 */
#define G21_FILTER_ONE  64
#define G21_FILTER_HALF 32
#define G21_WANT_MAJOR  2
#define G21_WANT_MINOR  1
#define G21_WANT_GLSL_MAJOR 1
#define G21_WANT_GLSL_MINOR 20
/* the depth texture: 4 x 1 texels, one a cell, as 24-bit depths */
#define G21_DEPTH_TEXELS 4
#define G21_DEPTH_MAX_U32 0xffffffffu         /* GL_UNSIGNED_INT's 1.0 */
/* the shadow case's reference, between the second and third texel's depths */
#define G21_SHADOW_REF  0.5f
/* the ZLS case: its two depths (clip z; window 0.5 and 0.75) and its stencil reference */
#define G21_ZLS_NEAR_Z  0.0f
#define G21_ZLS_FAR_Z   0.5f
#define G21_ZLS_STENCIL_REF  1
#define G21_ZLS_STENCIL_MASK 0xff
/* the depth-bias probe: its rows, the base window depth, the sloped cells' depth change across
 * a cell, and the offsets (units, factor) its cells use */
#define G21_ZLSFLAT_FAR_Z  0.5f /* eye z: window depths 0.75, 0.4 and 0.25 */
#define G21_ZLSFLAT_MID_Z  -0.2f
#define G21_ZLSFLAT_NEAR_Z -0.5f
#define G21_PO_DEPTH 0.5f
#define G21_QUERIES      20   /* in one frame: past the winsys's 8 result words, twice */
#define G21_VC_DRAWS     8u   /* the cost case: a query each is the winsys's 8 result words */
#define G21_VC_WARMUP    20
#define G21_VC_FRAMES    200
#define G21_QUERY_POLLS  2000 /* 1 ms apart */
#define G21_PU_MAX_STEPS (1l << 20) /* the largest shift tried, in float32 steps at the depth */
#define G21_PO_SLOPE 0.0625f /* over a cell */
#define G21_PO_STEPS 3
#define G21_PO_UNIT_LOG2 (-21) /* a unit from 0.5 up: 8 float32 steps of 2^-24 (the kernel's SGX544_DEPTH_BIAS_OURS) */
/* the 4x case: the samples asked for, its checker's cells a side, the pixel its edges cross and how
 * far from a quarter a pixel's value may be */
#define G21_MS_SAMPLES 4
#define G21_MS_CELLS   16
#define G21_MS_EDGE_PX 9
#define G21_MS_TOL     6
#define G21_MS_LEVELS  7 /* the checker's values a channel */
/* the mip level case: the texture's side and levels, the steps tried and how many a level, the
 * grays between two levels, and how near a switch (in levels) a step is not judged */
#define G21_ML_SIZE       64
#define G21_ML_LEVELS     7
#define G21_ML_STEPS      49
#define G21_ML_PER_LEVEL  8
#define G21_ML_CUBE_STEPS 33 /* to level 4: past it the next pixel is on another face */
#define G21_ML_GRAY       36
#define G21_ML_MARGIN     0.25f
#define G21_CUBE_FACES    6
/* the rendered depth texture: its size, and its plane's depth at the origin and rise over each side */
#define G21_DRT_W     96
#define G21_DRT_H     64
#define G21_DRT_BASE  0.1f
#define G21_DRT_RISE  0.4f
/* the 3D texture case's textures, texels a side */
#define G21_3D_SIZE 4
/* the rectangle texture's rows; the gradient case's texture and the render target cases' */
#define G21_RECT_ROWS   2
#define G21_GRAD_SIZE   16
#define G21_GRAD_LEVELS 5
#define G21_RT_SIZE     64
#define G21_RT_LEVELS   7
/* the many draws case: a frame's, past the 10,909 one held (2026-12-21), and enough frames for each of
 * the winsys's slots to have grown */
#define G21_MANY_DRAWS  12000
#define G21_MANY_FRAMES 8
/* the edge flag case's quads: from their cell's sides, and up and down from the middle */
#define G21_EDGE_INSET  0.125f
#define G21_EDGE_Y      0.515625f /* (a pixel's center) */
/* the stipple case's pattern: its rows and columns, and the bytes of a row */
#define G21_STIPPLE_PX  32
#define G21_STIPPLE_ROW (G21_STIPPLE_PX / 8)
/* the logic op case: how many ops there are */
#define G21_LOP_OPS 16
/* the border case's texture, a square */
#define G21_BORDER_TEX 4
/* the polygon mode case: how far inside its cell each quad is, a point's size and how near an edge
 * or a corner its pixels are */
#define G21_PM_INSET_PX 4
#define G21_PM_POINT_PX 3.0f
#define G21_PM_NEAR_PX  2
/* the alpha test case's reference */
#define G21_ALPHA_REF 0.5f
/* the point coordinate case's point */
#define G21_POINT_PX 32
/* the half-float case: a texel value v is drawn as v * scale + bias; its type; a channel not stored */
#define G21_HF_SCALE 0.25f
#define G21_HF_BIAS  0.5f
#define G21_HF_ZERO  (-1)
#define G21_HF_ONE   (-2)
#define G21_HALF_FLOAT_OES 0x8D61 /* GL_HALF_FLOAT_OES */
/* an IEEE half */
#define G21_HALF_SIGN_SHIFT 15
#define G21_HALF_EXP_SHIFT  10
#define G21_HALF_EXP_BIAS   15

/* the GL entry points, from eglGetProcAddress (no libGL in an EGL-only build) */
#define G21_FUNCS(X)                                                                           \
   X(const GLubyte *, glGetString, (GLenum))                                                   \
   X(GLenum, glGetError, (void))                                                               \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                       \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                 \
   X(void, glClear, (GLbitfield))                                                              \
   X(void, glFinish, (void))                                                                   \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))             \
   X(void, glBegin, (GLenum))                                                                  \
   X(void, glEnd, (void))                                                                      \
   X(void, glVertex2f, (GLfloat, GLfloat))                                                     \
   X(void, glVertex3f, (GLfloat, GLfloat, GLfloat))                                            \
   X(void, glEnable, (GLenum))                                                                 \
   X(void, glGenQueries, (GLsizei, GLuint *))                                                  \
   X(void, glDeleteQueries, (GLsizei, const GLuint *))                                         \
   X(void, glBeginQuery, (GLenum, GLuint))                                                     \
   X(void, glEndQuery, (GLenum))                                                               \
   X(void, glGetQueryObjectuiv, (GLuint, GLenum, GLuint *))                                    \
   X(void, glFlush, (void))                                                                    \
   X(void, glDisable, (GLenum))                                                                \
   X(void, glCopyTexSubImage2D, (GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei))  \
   X(void, glDrawBuffer, (GLenum))                                                              \
   X(void, glGenerateMipmap, (GLenum))                                                          \
   X(void, glReadBuffer, (GLenum))                                                              \
   X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))                           \
   X(void, glScissor, (GLint, GLint, GLsizei, GLsizei))                                         \
   X(void, glDepthFunc, (GLenum))                                                              \
   X(void, glDepthMask, (GLboolean))                                                           \
   X(void, glClearDepth, (GLdouble))                                                           \
   X(void, glClearStencil, (GLint))                                                            \
   X(void, glStencilFunc, (GLenum, GLint, GLuint))                                             \
   X(void, glStencilOp, (GLenum, GLenum, GLenum))                                              \
   X(void, glPolygonOffset, (GLfloat, GLfloat))                                                \
   X(void, glFrontFace, (GLenum))                                                              \
   X(void, glColor4f, (GLfloat, GLfloat, GLfloat, GLfloat))                                    \
   X(void, glAlphaFunc, (GLenum, GLfloat))                                                     \
   X(void, glClipPlane, (GLenum, const GLdouble *))                                            \
   X(void, glColor3f, (GLfloat, GLfloat, GLfloat))                                             \
   X(void, glShadeModel, (GLenum))                                                             \
   X(void, glPolygonMode, (GLenum, GLenum))                                                    \
   X(void, glPolygonStipple, (const GLubyte *))                                                \
   X(void, glTexImage1D, (GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const void *))  \
   X(void, glVertexAttrib4f, (GLuint, GLfloat, GLfloat, GLfloat, GLfloat))                     \
   X(void, glGetProgramivARB, (GLenum, GLenum, GLint *))                                       \
   X(void, glGenProgramsARB, (GLsizei, GLuint *))                                              \
   X(void, glBindProgramARB, (GLenum, GLuint))                                                 \
   X(void, glProgramStringARB, (GLenum, GLenum, GLsizei, const void *))                        \
   X(void, glScissor, (GLint, GLint, GLsizei, GLsizei))                                        \
   X(void, glEdgeFlag, (GLboolean))                                                            \
   X(void, glDrawBuffer, (GLenum))                                                             \
   X(void, glReadBuffer, (GLenum))                                                             \
   X(void, glTexCoord3f, (GLfloat, GLfloat, GLfloat))                                          \
   X(void, glTexImage3D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
   X(void, glLogicOp, (GLenum))                                                                \
   X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                          \
   X(void, glEnableClientState, (GLenum))                                                      \
   X(void, glDisableClientState, (GLenum))                                                     \
   X(void, glVertexPointer, (GLint, GLenum, GLsizei, const void *))                            \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                             \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                 \
   X(void, glBindTexture, (GLenum, GLuint))                                                    \
   X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,       \
                          const void *))                                                       \
   X(void, glPointSize, (GLfloat))                                                             \
   X(void, glTexEnvi, (GLenum, GLenum, GLint))                                                 \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                             \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                    \
   X(GLenum, glCheckFramebufferStatus, (GLenum))                                               \
   X(void, glPixelStorei, (GLenum, GLint))                                                     \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                           \
   X(void, glTexParameterfv, (GLenum, GLenum, const GLfloat *))                                \
   X(void, glTexCoord2f, (GLfloat, GLfloat))                                                   \
   X(void, glBlendFunc, (GLenum, GLenum)) \
   X(void, glVertex4f, (GLfloat, GLfloat, GLfloat, GLfloat)) \
   X(void, glLineStipple, (GLint, GLushort)) \
   X(void, glDeleteTextures, (GLsizei, const GLuint *))                                        \
   X(void, glDeleteRenderbuffers, (GLsizei, const GLuint *))                                   \
   X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                    \
   X(void, glGenRenderbuffers, (GLsizei, GLuint *))                                            \
   X(void, glBindRenderbuffer, (GLenum, GLuint))                                               \
   X(void, glRenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))      \
   X(void, glGetRenderbufferParameteriv, (GLenum, GLenum, GLint *))                            \
   X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                        \
   X(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
   X(void, glGetIntegerv, (GLenum, GLint *))                                                   \
   X(GLuint, glCreateShader, (GLenum))                                                         \
   X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))            \
   X(void, glCompileShader, (GLuint))                                                          \
   X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                           \
   X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                         \
   X(GLuint, glCreateProgram, (void))                                                          \
   X(void, glAttachShader, (GLuint, GLuint))                                                   \
   X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))                             \
   X(void, glLinkProgram, (GLuint))                                                            \
   X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                          \
   X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                        \
   X(void, glUseProgram, (GLuint))                                                             \
   X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                    \
   X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))                             \
   X(void, glUniform1fv, (GLint, GLsizei, const GLfloat *))                                     \
   X(void, glUniform4fv, (GLint, GLsizei, const GLfloat *))                                     \
   X(void, glUniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat *))                    \
   X(void, glUniform1i, (GLint, GLint))                                                        \
   X(void, glActiveTexture, (GLenum)) \
   X(void, glMultiTexCoord2f, (GLenum, GLfloat, GLfloat)) \
   X(void, glSecondaryColor3f, (GLfloat, GLfloat, GLfloat)) \
   X(void, glFogCoordf, (GLfloat)) \
   X(void, glFogf, (GLenum, GLfloat)) \
   X(void, glFogi, (GLenum, GLint)) \
   X(void, glProgramLocalParameter4fARB, (GLenum, GLuint, GLfloat, GLfloat, GLfloat, GLfloat)) \
   X(void, glGetQueryiv, (GLenum, GLenum, GLint *))                                            \
   X(void, glUniform1f, (GLint, GLfloat))                                                      \
   X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                           \
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))   \
   X(void, glDisableVertexAttribArray, (GLuint))                                               \
   X(void, glEnableVertexAttribArray, (GLuint))

#define G21_DECL(ret, name, args) static ret(*p_##name) args;
G21_FUNCS(G21_DECL)

static int bad_cells;

static void
load_funcs(void)
{
#define G21_LOAD(ret, name, args)                                                              \
   p_##name = (ret(*) args)eglGetProcAddress(#name);                                           \
   if (!p_##name) {                                                                            \
      fprintf(stderr, "no %s\n", #name);                                                       \
      exit(2);                                                                                 \
   }
   G21_FUNCS(G21_LOAD)
}

static int
context(int es2)
{
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(G21_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL)
                        : EGL_NO_DISPLAY;
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                              es2 ? EGL_OPENGL_ES2_BIT : EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                              EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24,
                              EGL_STENCIL_SIZE, 8, EGL_NONE};
   const EGLint pb_attr[] = {EGL_WIDTH, G21_SIZE_PX, EGL_HEIGHT, G21_SIZE_PX, EGL_NONE};
   const EGLint es2_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) ||
       !eglBindAPI(es2 ? EGL_OPENGL_ES_API : EGL_OPENGL_API) || !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) {
      fprintf(stderr, "no surfaceless config\n");
      return 0;
   }
   EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, es2 ? es2_attr : NULL);

   if (s == EGL_NO_SURFACE || c == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, s, s, c)) {
      fprintf(stderr, "no GL context (0x%x)\n", eglGetError());
      return 0;
   }
   load_funcs();
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   return 1;
}

/* every pixel of cell k (away from its edges) is want (R, G, B), within G21_TOL */
static void
check_cell(const char *what, unsigned k, const unsigned char want[3])
{
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   unsigned wrong = 0, first = 0;

   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned y = G21_BORDER_PX; y < G21_SIZE_PX - G21_BORDER_PX; y++) {
      for (unsigned x = k * G21_CELL_PX + G21_BORDER_PX;
           x < (k + 1) * G21_CELL_PX - G21_BORDER_PX; x++) {
         const unsigned char *p = px + (y * G21_SIZE_PX + x) * G21_CHANNELS;

         for (unsigned c = 0; c < 3; c++) {
            if (abs((int)p[c] - (int)want[c]) > G21_TOL) {
               if (!wrong++)
                  first = (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16;
               break;
            }
         }
      }
   }
   if (wrong) {
      printf("%s cell %u: %u pixels wrong, first 0x%06x, want 0x%02x%02x%02x (BGR)\n", what,
             k, wrong, first, want[2], want[1], want[0]);
      bad_cells++;
   }
}

/* cell k's x range in NDC */
static float
cell_x(unsigned k, unsigned edge)
{
   return -1.0f + 2.0f * (float)(k + edge) / G21_CELLS;
}

static int
case_version(void)
{
   const char *v = (const char *)p_glGetString(GL_VERSION);
   const char *sl = (const char *)p_glGetString(GL_SHADING_LANGUAGE_VERSION);
   const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
   static const char *const need[] = {"GL_ARB_shadow", "GL_ARB_depth_texture",
                                      "GL_EXT_texture_sRGB", "GL_ARB_vertex_shader",
                                      "GL_ARB_fragment_shader",
                                      "GL_ARB_texture_non_power_of_two",
                                      "GL_EXT_blend_equation_separate",
                                      "GL_EXT_stencil_two_side", "GL_ARB_point_sprite",
                                      "GL_ARB_pixel_buffer_object"};
   int major = 0, minor = 0, smaj = 0, smin = 0;

   printf("GL_VERSION %s\nGL_SHADING_LANGUAGE_VERSION %s\nGL_RENDERER %s\n", v ? v : "-",
          sl ? sl : "-", (const char *)p_glGetString(GL_RENDERER));
   if (!v || sscanf(v, "%d.%d", &major, &minor) != 2 || !sl ||
       sscanf(sl, "%d.%d", &smaj, &smin) != 2)
      return 0;
   if (major * 10 + minor < G21_WANT_MAJOR * 10 + G21_WANT_MINOR) {
      printf("version %d.%d below 2.1\n", major, minor);
      bad_cells++;
   }
   if (smaj * 100 + smin < G21_WANT_GLSL_MAJOR * 100 + G21_WANT_GLSL_MINOR) {
      printf("GLSL %d.%d below 1.20\n", smaj, smin);
      bad_cells++;
   }
   for (unsigned i = 0; i < sizeof(need) / sizeof(need[0]); i++) {
      const char *p = ext ? strstr(ext, need[i]) : NULL;
      size_t l = strlen(need[i]);

      while (p && p[l] && p[l] != ' ')
         p = strstr(p + l, need[i]);
      if (!p) {
         printf("missing %s\n", need[i]);
         bad_cells++;
      }
   }
   return 1;
}

static int
case_quads(void)
{
   static const unsigned char red[3] = {G21_FULL, 0, 0}, green[3] = {0, G21_FULL, 0},
                              blue[3] = {0, 0, G21_FULL}, white[3] = {G21_FULL, G21_FULL, G21_FULL};
   float arr[8];

   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   /* cell 0: GL_QUADS, two quads splitting the cell top and bottom */
   p_glColor3f(1, 0, 0);
   p_glBegin(GL_QUADS);
   p_glVertex2f(cell_x(0, 0), -1);
   p_glVertex2f(cell_x(0, 1), -1);
   p_glVertex2f(cell_x(0, 1), 0);
   p_glVertex2f(cell_x(0, 0), 0);
   p_glVertex2f(cell_x(0, 0), 0);
   p_glVertex2f(cell_x(0, 1), 0);
   p_glVertex2f(cell_x(0, 1), 1);
   p_glVertex2f(cell_x(0, 0), 1);
   p_glEnd();
   /* cell 1: GL_QUAD_STRIP of two quads */
   p_glColor3f(0, 1, 0);
   p_glBegin(GL_QUAD_STRIP);
   p_glVertex2f(cell_x(1, 0), -1);
   p_glVertex2f(cell_x(1, 1), -1);
   p_glVertex2f(cell_x(1, 0), 0);
   p_glVertex2f(cell_x(1, 1), 0);
   p_glVertex2f(cell_x(1, 0), 1);
   p_glVertex2f(cell_x(1, 1), 1);
   p_glEnd();
   /* cell 2: GL_POLYGON, a pentagon covering the cell (the fifth vertex on its right edge) */
   p_glColor3f(0, 0, 1);
   p_glBegin(GL_POLYGON);
   p_glVertex2f(cell_x(2, 0), -1);
   p_glVertex2f(cell_x(2, 1), -1);
   p_glVertex2f(cell_x(2, 1), 0);
   p_glVertex2f(cell_x(2, 1), 1);
   p_glVertex2f(cell_x(2, 0), 1);
   p_glEnd();
   /* cell 3: glDrawArrays(GL_QUADS) from a client array */
   arr[0] = cell_x(3, 0), arr[1] = -1, arr[2] = cell_x(3, 1), arr[3] = -1;
   arr[4] = cell_x(3, 1), arr[5] = 1, arr[6] = cell_x(3, 0), arr[7] = 1;
   p_glColor3f(1, 1, 1);
   p_glEnableClientState(GL_VERTEX_ARRAY);
   p_glVertexPointer(2, GL_FLOAT, 0, arr);
   p_glDrawArrays(GL_QUADS, 0, 4);
   p_glDisableClientState(GL_VERTEX_ARRAY);
   p_glFinish();
   check_cell("quads", 0, red);
   check_cell("quad_strip", 1, green);
   check_cell("polygon", 2, blue);
   check_cell("drawarrays_quads", 3, white);
   return 1;
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = p_glCreateShader(type);
   GLint ok = 0;
   char log[512];

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
   }
   return s;
}

static GLuint
program(const char *fs)
{
   static const char *vs = "#version 120\n"
                           "attribute vec2 pos;\n"
                           "varying vec2 uv;\n"
                           "void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n";
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[512];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      return 0;
   }
   return p;
}

/* a 4 x 1 depth texture, depths 0.125, 0.375, 0.625 and 0.875 (one a cell) */
static const float depth_vals[G21_DEPTH_TEXELS] = {0.125f, 0.375f, 0.625f, 0.875f};

static void
depth_texture(void)
{
   GLuint t;
   unsigned d[G21_DEPTH_TEXELS];

   for (unsigned i = 0; i < G21_DEPTH_TEXELS; i++)
      d[i] = (unsigned)(depth_vals[i] * (double)G21_DEPTH_MAX_U32);
   p_glGenTextures(1, &t);
   p_glBindTexture(GL_TEXTURE_2D, t);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, G21_DEPTH_TEXELS, 1, 0,
                  GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, d);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_TEXTURE_MODE, GL_LUMINANCE);
}

static void
draw_full(void)
{
   static const float q[8] = {-1, -1, 1, -1, -1, 1, 1, 1};

   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   p_glEnableVertexAttribArray(0);
   p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   p_glFinish();
}

static int
case_depthtex(void)
{
   GLuint p = program("#version 120\n"
                      "uniform sampler2D s;\n"
                      "varying vec2 uv;\n"
                      "void main() { gl_FragColor = vec4(texture2D(s, uv).rgb, 1.0); }\n");

   if (!p)
      return 0;
   depth_texture();
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   draw_full();
   for (unsigned k = 0; k < G21_CELLS; k++) {
      unsigned char v = (unsigned char)(depth_vals[k] * G21_FULL + 0.5f);
      const unsigned char want[3] = {v, v, v};

      check_cell("depthtex", k, want);
   }
   return 1;
}

/* the plane's window depth at (u, v) of the target, both 0 to 1 */
static float
drt_depth(float u, float v)
{
   return G21_DRT_BASE + G21_DRT_RISE * (u + v);
}

static int
case_depthrt(void)
{
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   static const float corner[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
   GLuint p = program("#version 120\n"
                      "uniform sampler2D s;\n"
                      "varying vec2 uv;\n"
                      "void main() { gl_FragColor = vec4(texture2D(s, uv).rgb, 1.0); }\n");
   GLuint fbo, t[2];
   unsigned wrong = 0;

   if (!p)
      return 0;
   p_glGenTextures(2, t);
   for (unsigned i = 0; i < 2; i++) {
      p_glBindTexture(GL_TEXTURE_2D, t[i]);
      p_glTexImage2D(GL_TEXTURE_2D, 0, i ? GL_DEPTH_COMPONENT24 : GL_RGBA, G21_DRT_W, G21_DRT_H, 0,
                     i ? GL_DEPTH_COMPONENT : GL_RGBA, i ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE, NULL);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   }
   p_glGenFramebuffers(1, &fbo);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[0], 0);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, t[1], 0);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("depthrt: no framebuffer with a depth texture\n");
      return 0;
   }
   p_glViewport(0, 0, G21_DRT_W, G21_DRT_H);
   p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   p_glBegin(GL_QUADS);
   for (unsigned i = 0; i < 4; i++)
      p_glVertex3f(2.0f * corner[i][0] - 1.0f, 2.0f * corner[i][1] - 1.0f,
                   2.0f * drt_depth(corner[i][0], corner[i][1]) - 1.0f);
   p_glEnd();
   p_glDisable(GL_DEPTH_TEST);
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   draw_full();
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned y = 0; y < G21_SIZE_PX; y++)
      for (unsigned x = 0; x < G21_SIZE_PX; x++) {
         const unsigned tx = (2 * x + 1) * G21_DRT_W / (2 * G21_SIZE_PX);
         const unsigned ty = (2 * y + 1) * G21_DRT_H / (2 * G21_SIZE_PX);
         const float d = drt_depth((tx + 0.5f) / G21_DRT_W, (ty + 0.5f) / G21_DRT_H);
         const int want = (int)(d * G21_FULL + 0.5f);
         const int got = px[(y * G21_SIZE_PX + x) * G21_CHANNELS];

         if (abs(got - want) > G21_TOL && !wrong++)
            printf("depthrt: first wrong pixel %u, %u (texel %u, %u): %d, want %d\n", x, y, tx, ty,
                   got, want);
      }
   printf("depthrt: %u of %u pixels wrong\n", wrong, G21_SIZE_PX * G21_SIZE_PX);
   bad_cells += wrong != 0;
   return 1;
}

static int
case_miplevel(void)
{
   static const struct {
      const char *name, *read;
      int cube;
      float bias;
   } t[] = {
      {"2D plain", "texture2D(s, uv)", 0, 0.0f},
      {"2D computed", "texture2D(s, uv * one)", 0, 0.0f},
      {"2D projected", "texture2DProj(s, vec3(uv * 1.5, 1.5 * one))", 0, 0.0f},
      {"2D bias 0", "texture2D(s, uv, bias)", 0, 0.0f},
      {"2D bias 1", "texture2D(s, uv, bias)", 0, 1.0f},
      {"2D bias -1", "texture2D(s, uv, bias)", 0, -1.0f},
      {"2D bias 2.5", "texture2D(s, uv, bias)", 0, 2.5f},
      {"cube computed", "textureCube(c, vec3(one, uv))", 1, 0.0f},
      {"cube bias 1", "textureCube(c, vec3(one, uv), bias)", 1, 1.0f},
      {"cube bias -1", "textureCube(c, vec3(one, uv), bias)", 1, -1.0f},
   };
   static const char *vs = "#version 120\n"
                           "attribute vec2 pos;\n"
                           "uniform float scale;\n"
                           "varying vec2 uv;\n"
                           "void main() { uv = pos * scale; gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static unsigned char gray[G21_ML_SIZE * G21_ML_SIZE * G21_CHANNELS];
   GLuint tex[2];

   p_glGenTextures(2, tex);
   for (unsigned i = 0; i < 2; i++) {
      const GLenum target = i ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;

      p_glBindTexture(target, tex[i]);
      for (unsigned l = 0; l < G21_ML_LEVELS; l++) {
         memset(gray, G21_ML_GRAY * l, sizeof(gray));
         for (unsigned face = 0; face < (i ? G21_CUBE_FACES : 1u); face++)
            p_glTexImage2D(i ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D, l, GL_RGBA,
                           G21_ML_SIZE >> l, G21_ML_SIZE >> l, 0, GL_RGBA, GL_UNSIGNED_BYTE, gray);
      }
      p_glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
      p_glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   }
   for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
      char fs[512], got[G21_ML_STEPS + 1];
      GLuint p = p_glCreateProgram();
      GLint ok = 0;
      const unsigned steps = t[i].cube ? G21_ML_CUBE_STEPS : G21_ML_STEPS;
      unsigned wrong = 0;

      snprintf(fs, sizeof(fs), "#version 120\nuniform sampler2D s;\nuniform samplerCube c;\n"
                               "uniform float one, bias;\nvarying vec2 uv;\n"
                               "void main() { gl_FragColor = %s; }\n", t[i].read);
      p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
      p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
      p_glBindAttribLocation(p, 0, "pos");
      p_glLinkProgram(p);
      p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
      if (!ok) {
         printf("miplevel: %s does not link\n", t[i].name);
         return 0;
      }
      p_glUseProgram(p);
      p_glBindTexture(t[i].cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, tex[t[i].cube]);
      p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
      p_glUniform1i(p_glGetUniformLocation(p, "c"), 0);
      p_glUniform1f(p_glGetUniformLocation(p, "one"), 1.0f);
      p_glUniform1f(p_glGetUniformLocation(p, "bias"), t[i].bias);
      for (unsigned n = 0; n < steps; n++) {
         const float lod = (float)n / G21_ML_PER_LEVEL, at = lod + t[i].bias;
         const float below = floorf(at + 0.5f - G21_ML_MARGIN), above = floorf(at + 0.5f + G21_ML_MARGIN);
         unsigned char px[G21_CHANNELS];
         int level;

         /* uv runs over 2 * scale in the viewport, that is 2^lod texels a pixel; a cube's face is two
          * wide, and only its part in reach is seen (the middle pixel, at 0) */
         p_glUniform1f(p_glGetUniformLocation(p, "scale"),
                       powf(2.0f, lod) * G21_SIZE_PX / G21_ML_SIZE * (t[i].cube ? 1.0f : 0.5f));
         p_glClear(GL_COLOR_BUFFER_BIT);
         draw_full();
         p_glReadPixels(G21_SIZE_PX / 2, G21_SIZE_PX / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
         level = (px[0] + G21_ML_GRAY / 2) / G21_ML_GRAY;
         got[n] = '0' + level;
         wrong += abs(px[0] - level * G21_ML_GRAY) > G21_TOL ||
                  (level != (int)fminf(fmaxf(below, 0.0f), G21_ML_LEVELS - 1) &&
                   level != (int)fminf(fmaxf(above, 0.0f), G21_ML_LEVELS - 1));
      }
      got[steps] = 0;
      printf("miplevel %-13s %s%s\n", t[i].name, got, wrong ? " WRONG" : "");
      bad_cells += wrong != 0;
   }
   return 1;
}

static int
case_shadow(GLenum func, const char *name)
{
   GLuint p = program("#version 120\n"
                      "uniform sampler2DShadow s;\n"
                      "uniform float ref;\n"
                      "varying vec2 uv;\n"
                      "void main() { gl_FragColor = vec4(shadow2D(s, vec3(uv, ref)).rgb, 1.0); }\n");

   if (!p)
      return 0;
   depth_texture();
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_R_TO_TEXTURE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, func);
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   p_glUniform1f(p_glGetUniformLocation(p, "ref"), G21_SHADOW_REF);
   draw_full();
   for (unsigned k = 0; k < G21_CELLS; k++) {
      /* GL: the result is 1 when ref FUNC texel holds */
      int pass = func == GL_LEQUAL ? G21_SHADOW_REF <= depth_vals[k]
                                   : G21_SHADOW_REF > depth_vals[k];
      unsigned char v = pass ? G21_FULL : 0;
      const unsigned char want[3] = {v, v, v};

      check_cell(name, k, want);
   }
   return 1;
}

static void
flat_tri(unsigned k, const float c[3][3])
{
   /* two triangles covering cell k, each with three colors, the last the provoking one */
   p_glBegin(GL_TRIANGLES);
   for (unsigned t = 0; t < 2; t++) {
      p_glColor3f(c[0][0], c[0][1], c[0][2]);
      p_glVertex2f(cell_x(k, t), t ? 1.0f : -1.0f);
      p_glColor3f(c[1][0], c[1][1], c[1][2]);
      p_glVertex2f(cell_x(k, 1), -1.0f);
      p_glColor3f(c[2][0], c[2][1], c[2][2]);
      p_glVertex2f(cell_x(k, 0), 1.0f);
   }
   p_glEnd();
}

static int
case_flat(void)
{
   static const float rgb[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
   static const float bgr[3][3] = {{0, 0, 1}, {0, 1, 0}, {1, 0, 0}};
   static const unsigned char blue[3] = {0, 0, G21_FULL}, red[3] = {G21_FULL, 0, 0},
                              green[3] = {0, G21_FULL, 0};

   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glShadeModel(GL_FLAT);
   flat_tri(0, rgb);
   flat_tri(1, bgr);
   /* cell 2: a quad, provoking vertex its fourth (green) */
   p_glBegin(GL_QUADS);
   p_glColor3f(1, 0, 0);
   p_glVertex2f(cell_x(2, 0), -1);
   p_glColor3f(0, 0, 1);
   p_glVertex2f(cell_x(2, 1), -1);
   p_glColor3f(1, 1, 1);
   p_glVertex2f(cell_x(2, 1), 1);
   p_glColor3f(0, 1, 0);
   p_glVertex2f(cell_x(2, 0), 1);
   p_glEnd();
   p_glFinish();
   check_cell("flat_triangles", 0, blue);
   check_cell("flat_triangles_bgr", 1, red);
   check_cell("flat_quad", 2, green);
   return 1;
}

/* a quad over cells [k0, k1) at depth z (window depth (z + 1) / 2), in color c */
static void
zls_quad(unsigned k0, unsigned k1, float z, const float c[3])
{
   p_glColor3f(c[0], c[1], c[2]);
   p_glBegin(GL_QUADS);
   p_glVertex3f(cell_x(k0, 0), -1, z);
   p_glVertex3f(cell_x(k1 - 1, 1), -1, z);
   p_glVertex3f(cell_x(k1 - 1, 1), 1, z);
   p_glVertex3f(cell_x(k0, 0), 1, z);
   p_glEnd();
}

/*
 * Depth and stencil kept across renders (ZLS): each readback ends a render. Render 1 draws
 * green at depth 0.5 everywhere, writing stencil 1 in cells 0 and 1; render 2 draws red at 0.75
 * with LESS, which the loaded depth rejects; render 3 draws blue with stencil EQUAL 1 and no
 * depth test, which the loaded stencil passes in cells 0 and 1 only. Without the load, render 2
 * is red everywhere and render 3 draws nothing.
 */
static int
case_zls(void)
{
   static const float green_f[3] = {0, 1, 0}, red_f[3] = {1, 0, 0}, blue_f[3] = {0, 0, 1};
   static const unsigned char green[3] = {0, G21_FULL, 0}, blue[3] = {0, 0, G21_FULL};

   p_glClearColor(0, 0, 0, 1);
   p_glClearDepth(1.0);
   p_glClearStencil(0);
   p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   p_glEnable(GL_STENCIL_TEST);
   p_glStencilFunc(GL_ALWAYS, G21_ZLS_STENCIL_REF, G21_ZLS_STENCIL_MASK);
   p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
   zls_quad(0, G21_CELLS / 2, G21_ZLS_NEAR_Z, green_f);
   p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
   zls_quad(G21_CELLS / 2, G21_CELLS, G21_ZLS_NEAR_Z, green_f);
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("zls_render1", k, green);
   zls_quad(0, G21_CELLS, G21_ZLS_FAR_Z, red_f);
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("zls_depth_loaded", k, green);
   p_glDisable(GL_DEPTH_TEST);
   p_glStencilFunc(GL_EQUAL, G21_ZLS_STENCIL_REF, G21_ZLS_STENCIL_MASK);
   zls_quad(0, G21_CELLS, G21_ZLS_FAR_Z, blue_f);
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("zls_stencil_loaded", k, k < G21_CELLS / 2 ? blue : green);
   p_glDisable(GL_STENCIL_TEST);
   return 1;
}

/*
 * A depth buffer that only a clear wrote (sgxws_zls_flat): render 1 clears depth to 0.5 and draws
 * nothing; render 2 draws red at 0.75 with LESS, rejected by that depth; render 3 draws green at
 * 0.25 where the stencil is 0, as it is where nothing wrote it, in cells 0 and 1, and writes its
 * depth; render 4 draws blue at 0.4, rejected there and not in cells 2 and 3.
 */
static int
case_zlsflat(void)
{
   static const float green_f[3] = {0, 1, 0}, red_f[3] = {1, 0, 0}, blue_f[3] = {0, 0, 1};
   static const unsigned char black[3] = {0, 0, 0}, green[3] = {0, G21_FULL, 0},
                              blue[3] = {0, 0, G21_FULL};

   p_glClearColor(0, 0, 0, 1);
   p_glClearDepth(0.5);
   p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("zlsflat_cleared", k, black);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   p_glDepthMask(GL_FALSE);
   zls_quad(0, G21_CELLS, G21_ZLSFLAT_FAR_Z, red_f);
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("zlsflat_kept", k, black);
   p_glDepthMask(GL_TRUE);
   p_glEnable(GL_STENCIL_TEST);
   p_glStencilFunc(GL_EQUAL, 0, G21_ZLS_STENCIL_MASK);
   p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
   zls_quad(0, G21_CELLS / 2, G21_ZLSFLAT_NEAR_Z, green_f);
   p_glDisable(GL_STENCIL_TEST);
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("zlsflat_stencil", k, k < G21_CELLS / 2 ? green : black);
   zls_quad(0, G21_CELLS, G21_ZLSFLAT_MID_Z, blue_f);
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("zlsflat_stored", k, k < G21_CELLS / 2 ? green : blue);
   p_glDisable(GL_DEPTH_TEST);
   return 1;
}

/* a quad over cell k, window depth d0 at its left edge and d0 + slope at its right */
static void
offset_quad(unsigned k, float d0, float slope)
{
   const float z0 = 2.0f * d0 - 1.0f, z1 = 2.0f * (d0 + slope) - 1.0f;

   p_glBegin(GL_QUADS);
   p_glVertex3f(cell_x(k, 0), -1, z0);
   p_glVertex3f(cell_x(k, 1), -1, z1);
   p_glVertex3f(cell_x(k, 1), 1, z1);
   p_glVertex3f(cell_x(k, 0), 1, z0);
   p_glEnd();
}

/*
 * glPolygonOffset: in each cell a green quad, then a red one with the cell's offset (4 units nearer,
 * 4 farther, a factor of 1 nearer, 1 farther; the factor's quads slope along x) and depth writes
 * off, its own depth moved the other way by nothing, half the offset and twice it: red for the first
 * two, green for the third. Then a blue one without an offset at the green one's depth, which must
 * lose: a draw's offset does not stay for the next.
 */
static int
case_polyoffset(void)
{
   static const unsigned char green[3] = {0, G21_FULL, 0}, red[3] = {G21_FULL, 0, 0};
   static const struct {
      float factor, units;
      GLenum func;
   } t[G21_CELLS] = {{0, -4, GL_LESS}, {0, 4, GL_GREATER}, {-1, 0, GL_LESS}, {1, 0, GL_GREATER}};
   static const float part[G21_PO_STEPS] = {0.0f, 0.5f, 2.0f};

   p_glEnable(GL_DEPTH_TEST);
   p_glClearColor(0, 0, 0, 1);
   for (unsigned i = 0; i < G21_PO_STEPS; i++) {
      p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      for (unsigned k = 0; k < G21_CELLS; k++) {
         /* (the sloped quads lie above 0.5 too) */
         const float slope = t[k].factor != 0 ? G21_PO_SLOPE : 0.0f;
         const float moved = t[k].units * ldexpf(1.0f, G21_PO_UNIT_LOG2) + t[k].factor * slope / G21_CELL_PX;
         const float base = G21_PO_DEPTH + ldexpf(1.0f, -6);

         p_glDepthFunc(GL_ALWAYS);
         p_glColor3f(0, 1, 0);
         offset_quad(k, base, slope);
         p_glDepthFunc(t[k].func);
         p_glDepthMask(GL_FALSE);
         p_glEnable(GL_POLYGON_OFFSET_FILL);
         p_glPolygonOffset(t[k].factor, t[k].units);
         p_glColor3f(1, 0, 0);
         offset_quad(k, base - part[i] * moved, slope);
         p_glDisable(GL_POLYGON_OFFSET_FILL);
         p_glColor3f(0, 0, 1);
         offset_quad(k, base, slope);
         p_glDepthMask(GL_TRUE);
      }
      p_glFinish();
      for (unsigned k = 0; k < G21_CELLS; k++) {
         char what[40];

         snprintf(what, sizeof(what), "polyoffset moved back %.1f", part[i]);
         check_cell(what, k, part[i] < 1.0f ? red : green);
      }
   }
   p_glDisable(GL_DEPTH_TEST);
   return 1;
}

/* the cells of pounits: each one's window depth, and a float32's step there as a power of two */
static const struct {
   float depth;
   int ulp_log2;
} pu_cell[G21_CELLS] = {{0.515625f, -24}, {0.265625f, -25}, {0.140625f, -26}, {0.765625f, -24}};

/* in each cell a red quad with that many units, moved by steps[k] float32 steps, over a green one,
 * depth LESS: the cells red wins, a bit each */
static unsigned
pounits_win(int units, const long steps[G21_CELLS])
{
   unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   unsigned win = 0;

   p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      p_glDepthFunc(GL_ALWAYS);
      p_glColor3f(0, 1, 0);
      offset_quad(k, pu_cell[k].depth, 0.0f);
      p_glDepthFunc(GL_LESS);
      if (units)
         p_glEnable(GL_POLYGON_OFFSET_FILL);
      p_glPolygonOffset(0.0f, units);
      p_glColor3f(1, 0, 0);
      offset_quad(k, pu_cell[k].depth + ldexpf(steps[k], pu_cell[k].ulp_log2), 0.0f);
      p_glDisable(GL_POLYGON_OFFSET_FILL);
   }
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const unsigned x = G21_CELL_PX * k + G21_CELL_PX / 2;

      win |= (px[(G21_SIZE_PX / 2 * G21_SIZE_PX + x) * G21_CHANNELS] == G21_FULL) << k;
   }
   return win;
}

/* by bisection in each cell. Units 0, the control: the fewest steps nearer that win, which is the
 * smallest difference the depth test sees. Fewer units: the most steps farther that still win */
static int
case_pounits(void)
{
   static const int units[] = {0, -1, -2, -4, -8, -16};

   p_glEnable(GL_DEPTH_TEST);
   p_glClearColor(0, 0, 0, 1);
   for (unsigned u = 0; u < sizeof(units) / sizeof(units[0]); u++) {
      const long sign = units[u] ? 1 : -1;
      /* lo wins and hi loses, or for the control the other way */
      long lo[G21_CELLS] = {0}, hi[G21_CELLS], at[G21_CELLS];
      unsigned first, end;

      for (unsigned k = 0; k < G21_CELLS; k++)
         at[k] = 0, hi[k] = G21_PU_MAX_STEPS;
      first = pounits_win(units[u], at);
      for (unsigned k = 0; k < G21_CELLS; k++)
         at[k] = sign * hi[k];
      end = pounits_win(units[u], at);
      for (long span = G21_PU_MAX_STEPS; span > 1; span /= 2) {
         unsigned win;

         for (unsigned k = 0; k < G21_CELLS; k++)
            at[k] = sign * ((lo[k] + hi[k]) / 2);
         win = pounits_win(units[u], at);
         for (unsigned k = 0; k < G21_CELLS; k++) {
            if ((win >> k & 1) == (units[u] != 0))
               lo[k] = (lo[k] + hi[k]) / 2;
            else
               hi[k] = (lo[k] + hi[k]) / 2;
         }
      }
      printf("POUNITS units %d (unmoved wins 0x%x, moved most 0x%x): %s", units[u], first, end,
             units[u] ? "wins up to" : "fewest steps nearer that win");
      for (unsigned k = 0; k < G21_CELLS; k++)
         printf(" %ld at %g%s", units[u] ? lo[k] : hi[k], pu_cell[k].depth,
                k + 1 < G21_CELLS ? "," : "\n");
   }
   p_glDisable(GL_DEPTH_TEST);
   return 1;
}

static void
check_query(const char *what, GLuint q, unsigned want)
{
   GLuint got = ~0u;

   p_glGetQueryObjectuiv(q, GL_QUERY_RESULT, &got);
   if ((got != 0) != want) {
      printf("query %s: %u, want %s\n", what, got, want ? "a sample passed" : "0");
      bad_cells++;
   }
}

/* cells k0 to k1 - 1 at window depth d, without ending the render */
static void
query_quads(unsigned k0, unsigned k1, float d)
{
   for (unsigned k = k0; k < k1; k++)
      offset_quad(k, d, 0.0f);
}

/*
 * Occlusion queries over a green wall at depth 0.5 in cells 0 and 1. SAMPLES_PASSED and
 * ANY_SAMPLES_PASSED both, as either is 0 or not 0 whatever the hardware counts.
 */
static int
case_query(void)
{
   static const GLenum target[2] = {GL_SAMPLES_PASSED, GL_ANY_SAMPLES_PASSED};
   GLuint q[G21_QUERIES], ready = 0;
   GLint bits[2] = {-1, -1};

   /* the hardware does not count: no bits for a count, and one for whether any passed */
   p_glGetQueryiv(GL_SAMPLES_PASSED, GL_QUERY_COUNTER_BITS, &bits[0]);
   p_glGetQueryiv(GL_ANY_SAMPLES_PASSED, GL_QUERY_COUNTER_BITS, &bits[1]);
   if (bits[0] != 0 || bits[1] != 1) {
      printf("query: %d and %d counter bits, want 0 and 1\n", bits[0], bits[1]);
      bad_cells++;
   }
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   p_glClearColor(0, 0, 0, 1);
   for (unsigned i = 0; i < 2; i++) {
      /* (a query object keeps the target it was first begun with) */
      p_glGenQueries(G21_QUERIES, q);
      p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      p_glColor3f(0, 1, 0);
      query_quads(0, 2, 0.5f);
      p_glBeginQuery(target[i], q[0]); /* hidden */
      query_quads(0, 2, 0.75f);
      p_glEndQuery(target[i]);
      query_quads(2, 3, 0.75f); /* seen, in no query */
      p_glBeginQuery(target[i], q[1]); /* in front */
      query_quads(0, 1, 0.25f);
      p_glEndQuery(target[i]);
      p_glBeginQuery(target[i], q[2]); /* a hidden quad and one beside the wall */
      query_quads(1, 2, 0.75f);
      query_quads(3, 4, 0.75f);
      p_glEndQuery(target[i]);
      p_glBeginQuery(target[i], q[3]); /* nothing */
      p_glEndQuery(target[i]);
      /* over two renders: seen in the first alone, then hidden in both */
      p_glBeginQuery(target[i], q[4]);
      query_quads(1, 2, 0.4f);
      p_glFlush();
      query_quads(1, 2, 0.75f);
      p_glEndQuery(target[i]);
      p_glBeginQuery(target[i], q[5]);
      query_quads(1, 2, 0.75f);
      p_glFlush();
      query_quads(1, 2, 0.75f);
      p_glEndQuery(target[i]);
      /* the result comes without being waited for */
      for (unsigned n = 0; n < G21_QUERY_POLLS && !ready; n++) {
         p_glGetQueryObjectuiv(q[5], GL_QUERY_RESULT_AVAILABLE, &ready);
         usleep(1000);
      }
      if (!ready) {
         printf("query: not available after %u ms\n", G21_QUERY_POLLS);
         bad_cells++;
      }
      ready = 0;
      check_query("hidden", q[0], 0);
      check_query("in front", q[1], 1);
      check_query("half hidden", q[2], 1);
      check_query("empty", q[3], 0);
      check_query("two renders, the first seen", q[4], 1);
      check_query("two renders, hidden", q[5], 0);
      /* every third one seen */
      p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      query_quads(0, 2, 0.5f);
      for (unsigned n = 0; n < G21_QUERIES; n++) {
         p_glBeginQuery(target[i], q[n]);
         query_quads(0, 1, n % 3 ? 0.75f : 0.45f - 0.01f * n);
         p_glEndQuery(target[i]);
      }
      for (unsigned n = 0; n < G21_QUERIES; n++) {
         char what[32];

         snprintf(what, sizeof(what), "%u of %u", n, G21_QUERIES);
         check_query(what, q[n], n % 3 == 0);
      }
      p_glDeleteQueries(G21_QUERIES, q);
   }
   p_glDisable(GL_DEPTH_TEST);
   return 1;
}

static int
case_visindex(void)
{
   GLuint q[G21_QUERIES];

   p_glGenQueries(G21_QUERIES, q);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   for (unsigned n = 0; n < G21_QUERIES; n++) {
      p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      p_glBeginQuery(GL_ANY_SAMPLES_PASSED, q[n]);
      query_quads(0, 1, 0.5f);
      p_glEndQuery(GL_ANY_SAMPLES_PASSED);
      p_glFinish();
   }
   p_glDisable(GL_DEPTH_TEST);
   return 1;
}

/* the time of a frame, waited for, in microseconds: G21_VC_DRAWS draws of cells k0 to k1 - 1, with a
 * query around every per_query of them (0: none) */
static double
viscost_us(unsigned k0, unsigned k1, unsigned per_query, const GLuint *q)
{
   struct timespec a, b;

   for (unsigned f = 0; f < G21_VC_WARMUP + G21_VC_FRAMES; f++) {
      if (f == G21_VC_WARMUP)
         clock_gettime(CLOCK_MONOTONIC, &a);
      p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      for (unsigned n = 0; n < G21_VC_DRAWS; n++) {
         if (per_query && n % per_query == 0)
            p_glBeginQuery(GL_ANY_SAMPLES_PASSED, q[n / per_query]);
         query_quads(k0, k1, 0.9f - 0.1f * n);
         if (per_query && n % per_query == per_query - 1)
            p_glEndQuery(GL_ANY_SAMPLES_PASSED);
      }
      p_glFinish();
   }
   clock_gettime(CLOCK_MONOTONIC, &b);
   return ((b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) * 1e-3) / G21_VC_FRAMES;
}

static int
case_viscost(void)
{
   GLuint q[G21_VC_DRAWS];

   p_glGenQueries(G21_VC_DRAWS, q);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   /* each set twice, so that the spread shows */
   for (unsigned pass = 0; pass < 2; pass++)
      for (unsigned full = 0; full < 2; full++) {
         const unsigned k1 = full ? G21_CELLS : 1;

         printf("VISCOST %s: no query %.1f us, one %.1f us, %u %.1f us\n", full ? "full draws" : "quarter draws",
                viscost_us(0, k1, 0, q), viscost_us(0, k1, G21_VC_DRAWS, q), G21_VC_DRAWS,
                viscost_us(0, k1, 1, q));
      }
   p_glDisable(GL_DEPTH_TEST);
   return 1;
}

/* vertex texture fetch: a 4 x 1 RGBA texture of red, green, blue and white, read in the vertex
 * program at each cell's texel (texture2DLod in cells 0-1, texture2D in cells 2-3) and passed on
 * as the color */
static const unsigned char vtf_texels[G21_CELLS][G21_CHANNELS] = {
   {G21_FULL, 0, 0, G21_FULL}, {0, G21_FULL, 0, G21_FULL},
   {0, 0, G21_FULL, G21_FULL}, {G21_FULL, G21_FULL, G21_FULL, G21_FULL}};
/* ... and the same in another order, for the second texture */
static const unsigned char vtf_swapped[G21_CELLS][G21_CHANNELS] = {
   {0, 0, G21_FULL, G21_FULL}, {G21_FULL, G21_FULL, G21_FULL, G21_FULL},
   {G21_FULL, 0, 0, G21_FULL}, {0, G21_FULL, 0, G21_FULL}};

static int
case_vtf(void)
{
   static const char *vs[2] = {
      "#version 120\n"
      "attribute vec2 pos;\n"
      "uniform sampler2D s;\n"
      "uniform float u;\n"
      "varying vec4 col;\n"
      "void main() { col = texture2DLod(s, vec2(u, 0.5), 0.0); gl_Position = vec4(pos, 0.0, 1.0); }\n",
      "#version 120\n"
      "attribute vec2 pos;\n"
      "uniform sampler2D s;\n"
      "uniform float u;\n"
      "varying vec4 col;\n"
      "void main() { col = texture2D(s, vec2(u, 0.5)); gl_Position = vec4(pos, 0.0, 1.0); }\n"};
   static const char *fs = "#version 120\n"
                           "varying vec4 col;\n"
                           "void main() { gl_FragColor = col; }\n";
   GLuint t, t2, p[2];

   for (unsigned v = 0; v < 2; v++) {
      GLint ok = 0;
      char log[512];

      p[v] = p_glCreateProgram();
      p_glAttachShader(p[v], shader(GL_VERTEX_SHADER, vs[v]));
      p_glAttachShader(p[v], shader(GL_FRAGMENT_SHADER, fs));
      p_glBindAttribLocation(p[v], 0, "pos");
      p_glLinkProgram(p[v]);
      p_glGetProgramiv(p[v], GL_LINK_STATUS, &ok);
      if (!ok) {
         p_glGetProgramInfoLog(p[v], sizeof(log), NULL, log);
         printf("link: %s\n", log);
         return 0;
      }
   }
   p_glGenTextures(1, &t);
   p_glBindTexture(GL_TEXTURE_2D, t);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, G21_CELLS, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, vtf_texels);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const GLuint pk = p[k >= G21_CELLS / 2];
      const float q[8] = {cell_x(k, 0), -1, cell_x(k, 1), -1, cell_x(k, 0), 1, cell_x(k, 1), 1};

      p_glUseProgram(pk);
      p_glUniform1i(p_glGetUniformLocation(pk, "s"), 0);
      p_glUniform1f(p_glGetUniformLocation(pk, "u"), ((float)k + 0.5f) / G21_CELLS);
      p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
      p_glEnableVertexAttribArray(0);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell(k < G21_CELLS / 2 ? "vtf_lod" : "vtf", k, vtf_texels[k]);
   /* the same program and uniforms with another texture a draw: texel 0 of the first, red, and of
    * the second, which holds blue there */
   p_glGenTextures(1, &t2);
   p_glBindTexture(GL_TEXTURE_2D, t2);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, G21_CELLS, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                  vtf_swapped);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glUseProgram(p[0]);
   p_glUniform1f(p_glGetUniformLocation(p[0], "u"), 0.5f / G21_CELLS);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const float q[8] = {cell_x(k, 0), -1, cell_x(k, 1), -1, cell_x(k, 0), 1, cell_x(k, 1), 1};

      p_glBindTexture(GL_TEXTURE_2D, k & 1 ? t2 : t);
      p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("vtf_rebind", k, k & 1 ? vtf_swapped[0] : vtf_texels[0]);
   return 1;
}

/* cell k as a quad wound counter-clockwise, or clockwise */
static void
facing_quad(unsigned k, int ccw)
{
   p_glBegin(GL_QUADS);
   p_glVertex2f(cell_x(k, 0), -1);
   p_glVertex2f(cell_x(k, ccw ? 1 : 0), ccw ? -1.0f : 1.0f);
   p_glVertex2f(cell_x(k, 1), 1);
   p_glVertex2f(cell_x(k, ccw ? 0 : 1), ccw ? 1.0f : -1.0f);
   p_glEnd();
}

/* counter-clockwise and clockwise quads with glFrontFace(GL_CCW), cells 0-1, then GL_CW, cells
 * 2-3: the front color (green) in cells 0 and 3, the back color (red) in cells 1 and 2.
 * two_side: the colors are gl_FrontColor and gl_BackColor with GL_VERTEX_PROGRAM_TWO_SIDE, else
 * the pixel program selects on gl_FrontFacing */
static int
case_facing(int two_side)
{
   static const unsigned char green[3] = {0, G21_FULL, 0}, red[3] = {G21_FULL, 0, 0};
   static const char *vs_face = "#version 120\n"
                                "void main() { gl_Position = gl_Vertex; }\n";
   static const char *fs_face = "#version 120\n"
                                "void main() { gl_FragColor = gl_FrontFacing ?\n"
                                "   vec4(0.0, 1.0, 0.0, 1.0) : vec4(1.0, 0.0, 0.0, 1.0); }\n";
   static const char *vs_side = "#version 120\n"
                                "void main() { gl_Position = gl_Vertex;\n"
                                "   gl_FrontColor = vec4(0.0, 1.0, 0.0, 1.0);\n"
                                "   gl_BackColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";
   static const char *fs_side = "#version 120\n"
                                "void main() { gl_FragColor = gl_Color; }\n";
   GLuint p = p_glCreateProgram();
   GLint ok = 0;

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, two_side ? vs_side : vs_face));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, two_side ? fs_side : fs_face));
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      return 0;
   }
   p_glUseProgram(p);
   if (two_side)
      p_glEnable(GL_VERTEX_PROGRAM_TWO_SIDE);
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      p_glFrontFace(k < G21_CELLS / 2 ? GL_CCW : GL_CW);
      facing_quad(k, !(k & 1));
   }
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell(two_side ? "two_side" : "facing", k, k == 0 || k == 3 ? green : red);
   return 1;
}

/* a value a half holds exactly (zero, or normal with at most ten mantissa bits) as its bits */
static unsigned short
half(float v)
{
   int e;
   float m = frexpf(fabsf(v), &e); /* 0.5 <= m < 1 */

   if (v == 0.0f)
      return 0;
   return (unsigned short)((v < 0.0f) << G21_HALF_SIGN_SHIFT |
                           (e - 1 + G21_HALF_EXP_BIAS) << G21_HALF_EXP_SHIFT |
                           (int)((m * 2.0f - 1.0f) * (1 << G21_HALF_EXP_SHIFT)));
}

/* a half-float texture of each GL_OES_texture_half_float format (an ES 2 context): four texels,
 * one a cell, with values past 1.0 and below 0, drawn as value * G21_HF_SCALE + G21_HF_BIAS; linear:
 * with LINEAR and half a texel on, so a cell has the mean of its texel and the next (the last one's
 * is its own, clamped) */
static int
case_hfloat(int linear)
{
   static const char *vs = "attribute vec2 pos;\n"
                           "varying vec2 tc;\n"
                           "void main() { tc = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static const char *fs = "precision highp float;\n"
                           "uniform sampler2D s;\n"
                           "uniform float alpha, shift;\n"
                           "varying vec2 tc;\n"
                           "void main() {\n"
                           "   vec2 at = vec2((floor(tc.x * 4.0) + 0.5 + shift) / 4.0, 0.5);\n"
                           "   vec4 t = texture2D(s, at) * 0.25 + 0.5;\n"
                           "   gl_FragColor = vec4(mix(t.rgb, t.aaa, alpha), 1.0); }\n";
   static const float value[G21_CELLS][G21_CHANNELS] = {
      {2.0f, -2.0f, 0.0f, 1.0f}, {-1.0f, 1.5f, 1.0f, -2.0f},
      {0.5f, 2.0f, -1.5f, 2.0f}, {-2.0f, 0.0f, 2.0f, -0.5f}};
   static const struct {
      const char *name;
      GLenum format;
      unsigned n;
      int from[G21_CHANNELS]; /* the stored channel each of R, G, B, A reads, or G21_HF_ZERO/ONE */
   } fmt[] = {
      {"rgba16f", GL_RGBA, 4, {0, 1, 2, 3}},
      {"rgb16f", GL_RGB, 3, {0, 1, 2, G21_HF_ONE}},
      {"la16f", GL_LUMINANCE_ALPHA, 2, {0, 0, 0, 1}},
      {"l16f", GL_LUMINANCE, 1, {0, 0, 0, G21_HF_ONE}},
      {"a16f", GL_ALPHA, 1, {G21_HF_ZERO, G21_HF_ZERO, G21_HF_ZERO, 0}},
   };
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
   GLuint p = p_glCreateProgram(), t;
   GLint ok = 0;

   if (!ext || !strstr(ext, "GL_OES_texture_half_float")) {
      printf("no GL_OES_texture_half_float\n");
      return 0;
   }
   if (linear && !strstr(ext, "GL_OES_texture_half_float_linear")) {
      printf("no GL_OES_texture_half_float_linear\n");
      return 0;
   }
   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      return 0;
   }
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   p_glUniform1f(p_glGetUniformLocation(p, "shift"), linear ? 0.5f : 0.0f);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   p_glEnableVertexAttribArray(0);
   p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   p_glGenTextures(1, &t);
   p_glBindTexture(GL_TEXTURE_2D, t);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   for (unsigned f = 0; f < sizeof(fmt) / sizeof(fmt[0]); f++) {
      unsigned short h[G21_CELLS * G21_CHANNELS];

      for (unsigned k = 0; k < G21_CELLS; k++)
         for (unsigned c = 0; c < fmt[f].n; c++)
            h[k * fmt[f].n + c] = half(value[k][c]);
      p_glTexImage2D(GL_TEXTURE_2D, 0, (GLint)fmt[f].format, G21_CELLS, 1, 0, fmt[f].format,
                     G21_HALF_FLOAT_OES, h);
      for (unsigned alpha = 0; alpha < 2; alpha++) {
         p_glUniform1f(p_glGetUniformLocation(p, "alpha"), (float)alpha);
         p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
         p_glFinish();
         for (unsigned k = 0; k < G21_CELLS; k++) {
            const unsigned next = linear && k + 1 < G21_CELLS ? k + 1 : k;
            unsigned char want[3];
            char what[32];

            for (unsigned c = 0; c < 3; c++) {
               int from = fmt[f].from[alpha ? 3 : c];
               float v = from == G21_HF_ZERO  ? 0.0f
                         : from == G21_HF_ONE ? 1.0f
                                              : (value[k][from] + value[next][from]) / 2.0f;

               want[c] = (unsigned char)lrintf((v * G21_HF_SCALE + G21_HF_BIAS) * G21_FULL);
            }
            snprintf(what, sizeof(what), "%s%s%s", fmt[f].name, linear ? ".linear" : "",
                     alpha ? ".a" : "");
            check_cell(what, k, want);
         }
      }
   }
   return 1;
}

/* a GLSL ES 3.00 program of a flat varying pair's test (an ES context, run with
 * MESA_GLES_VERSION_OVERRIDE=3.0 and, on the SGX544, SGX_NATIVE_INTS=1): one cell a set of
 * uniform values, drawn green where every bit came through, red where not */
static int
draw_vary_cells(const char *what, const char *vs, const char *fs,
                void (*set)(GLuint p, unsigned k))
{
   static const unsigned char green[3] = {0, G21_FULL, 0};
   GLuint p = p_glCreateProgram();
   GLint ok = 0;

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("%s: link failed\n", what);
      return 0;
   }
   p_glUseProgram(p);
   p_glEnableVertexAttribArray(0);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const float x0 = -1.0f + 2.0f * k / G21_CELLS, x1 = x0 + 2.0f / G21_CELLS;
      const float quad[] = {x0, -1, x1, -1, x0, 1, x1, 1};

      set(p, k);
      p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      p_glFinish();
   }
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell(what, k, green);
   return 1;
}

/* intvary's values: negative ones, ones past a float's 24 bits, and words that are NaNs as floats */
static const int intvary_a[G21_CELLS][2] = {
   {0, -1}, {123456789, -123456789}, {INT32_MAX, INT32_MIN}, {65536, -65537}};
static const unsigned intvary_b[G21_CELLS] = {1u, 0xffffffffu, 0x7fc00001u, 0x80000001u};

static void
intvary_set(GLuint p, unsigned k)
{
   PFNGLUNIFORM1UIPROC uniform1ui = (PFNGLUNIFORM1UIPROC)eglGetProcAddress("glUniform1ui");
   PFNGLUNIFORM2IPROC uniform2i = (PFNGLUNIFORM2IPROC)eglGetProcAddress("glUniform2i");

   uniform2i(p_glGetUniformLocation(p, "a"), intvary_a[k][0], intvary_a[k][1]);
   uniform1ui(p_glGetUniformLocation(p, "b"), intvary_b[k]);
}

/* GLSL ES 3.00's integer varyings: a flat highp ivec2 and uint (two 16-bit halves each), and a
 * mediump int (one row), from uniforms */
static int
case_intvary(void)
{
   static const char *vs = "#version 300 es\n"
                           "in vec2 pos;\n"
                           "uniform ivec2 a;\n"
                           "uniform uint b;\n"
                           "flat out highp ivec2 va;\n"
                           "flat out highp uint vb;\n"
                           "flat out mediump int vm;\n"
                           "void main() { va = a; vb = b; vm = a.x & 0x3ff;\n"
                           "              gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static const char *fs = "#version 300 es\n"
                           "precision highp float;\n"
                           "precision highp int;\n"
                           "uniform ivec2 a;\n"
                           "uniform uint b;\n"
                           "flat in highp ivec2 va;\n"
                           "flat in highp uint vb;\n"
                           "flat in mediump int vm;\n"
                           "out vec4 color;\n"
                           "void main() { color = va == a && vb == b && vm == (a.x & 0x3ff)\n"
                           "                      ? vec4(0.0, 1.0, 0.0, 1.0) : vec4(1.0, 0.0, 0.0, 1.0); }\n";

   return draw_vary_cells("intvary", vs, fs, intvary_set);
}

/* flatbits' float words: a quiet NaN with a payload, a denormal, an infinity, -0 */
static const unsigned flatbits_w[G21_CELLS] = {0x7fc12345u, 0x00000001u, 0x7f800000u, 0x80000000u};

static void
flatbits_set(GLuint p, unsigned k)
{
   PFNGLUNIFORM1UIPROC uniform1ui = (PFNGLUNIFORM1UIPROC)eglGetProcAddress("glUniform1ui");

   uniform1ui(p_glGetUniformLocation(p, "w"), flatbits_w[k]);
}

/* a flat highp vec4 float whose bits must come through (sgx_split_flat_float: two 16-bit halves
 * a component); compared as bits in the pixel program */
static int
case_flatbits(void)
{
   static const char *vs = "#version 300 es\n"
                           "in vec2 pos;\n"
                           "uniform uint w;\n"
                           "flat out highp vec4 vf;\n"
                           "void main() { vf = uintBitsToFloat(uvec4(w, ~w, w ^ 0x55u, 1u));\n"
                           "              gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static const char *fs = "#version 300 es\n"
                           "precision highp float;\n"
                           "precision highp int;\n"
                           "uniform uint w;\n"
                           "flat in highp vec4 vf;\n"
                           "out vec4 color;\n"
                           "void main() { color = floatBitsToUint(vf) == uvec4(w, ~w, w ^ 0x55u, 1u)\n"
                           "                      ? vec4(0.0, 1.0, 0.0, 1.0) : vec4(1.0, 0.0, 0.0, 1.0); }\n";

   return draw_vary_cells("flatbits", vs, fs, flatbits_set);
}

/* The bits of 32-bit float texels through a NEAREST read (an ES 3 context, SGX_ES3=1 and
 * MESA_GLES_VERSION_OVERRIDE=3.0): words that are NaNs, infinities, denormals and integers, as R32F
 * and as each channel of RG32F, each drawn to its own pixel a byte a channel. Whether integer
 * texels of 4 and 8 bytes can be read with the float codes (T1 0x12, 0x1e) */
#define TEXBITS_SIDE  8
#define TEXBITS_WORDS (TEXBITS_SIDE * TEXBITS_SIDE)
#define TEXBITS_SEED  0x9e3779b9u /* the words after the chosen ones: multiples of it */
static int
case_texbits(void)
{
   static const uint32_t chosen[] = {
      0, 0x80000000u, 1, 0x80000001u, 0x007fffffu, 0x00800000u, 0x7f7fffffu, 0x7f800000u,
      0xff800000u, 0x7f800001u, 0xff800001u, 0x7fc00000u, 0x7fc00001u, 0xffc00000u, 0xffffffffu,
      0x7fffffffu, 0x7fbfffffu, 255, 256, 65535, 65536, 0xffff0000u, 0x3f800000u, 0x3f800001u,
      0x01020304u, 0x00ff00ffu, 0xff00ff00u, 0x12345678u};
   static const char *vs = "#version 300 es\n"
                           "in vec2 pos;\n"
                           "out highp vec2 t;\n"
                           "void main() { t = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static const char *fs = "#version 300 es\n"
                           "precision highp float;\n"
                           "precision highp int;\n"
                           "uniform highp sampler2D s;\n"
                           "uniform int c;\n"
                           "in highp vec2 t;\n"
                           "out vec4 color;\n"
                           "void main() {\n"
                           "   vec4 v = texture(s, t);\n"
                           "   uint w = floatBitsToUint(c == 0 ? v.x : v.y);\n"
                           "   color = vec4(uvec4(w, w >> 8, w >> 16, w >> 24) & 255u) / 255.0;\n"
                           "}\n";
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   uint32_t words[2 * TEXBITS_WORDS], got[TEXBITS_WORDS], one[TEXBITS_WORDS];
   GLuint p = p_glCreateProgram(), tex;
   GLint ok = 0;

   for (unsigned i = 0; i < TEXBITS_WORDS; i++) {
      const unsigned n = sizeof(chosen) / sizeof(chosen[0]);

      one[i] = words[2 * i] = i < n ? chosen[i] : i * TEXBITS_SEED;
      words[2 * i + 1] = ~words[2 * i];
   }
   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link failed\n");
      return 0;
   }
   p_glUseProgram(p);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   p_glViewport(0, 0, TEXBITS_SIDE, TEXBITS_SIDE);
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   /* R32F; then RG32F's red and green */
   for (unsigned pass = 0; pass < 3; pass++) {
      const int rg = pass > 0, c = pass == 2;
      unsigned bad = 0;

      p_glTexImage2D(GL_TEXTURE_2D, 0, rg ? GL_RG32F : GL_R32F, TEXBITS_SIDE, TEXBITS_SIDE, 0,
                     rg ? GL_RG : GL_RED, GL_FLOAT, rg ? words : one);
      p_glUniform1i(p_glGetUniformLocation(p, "c"), c);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      p_glReadPixels(0, 0, TEXBITS_SIDE, TEXBITS_SIDE, GL_RGBA, GL_UNSIGNED_BYTE, got);
      for (unsigned i = 0; i < TEXBITS_WORDS; i++) {
         const uint32_t want = rg ? words[2 * i + c] : one[i];

         if (got[i] != want) {
            bad++;
            printf("texbits: %s %c: word %08x read as %08x\n", rg ? "RG32F" : "R32F",
                   c ? 'g' : 'r', want, got[i]);
         }
      }
      printf("texbits: %s %c: %u of %u words wrong\n", rg ? "RG32F" : "R32F", c ? 'g' : 'r', bad,
             TEXBITS_WORDS);
      bad_cells += bad;
   }
   return 1;
}

/* fixed function, the alpha test: four green quads whose alpha is below, at and above the
 * reference, over a red clear; GL_GREATER passes the last two cells only */
static int
case_alphatest(void)
{
   static const float alpha[G21_CELLS] = {0.0f, 0.25f, 0.75f, 1.0f};
   static const unsigned char green[3] = {0, G21_FULL, 0}, red[3] = {G21_FULL, 0, 0};

   p_glClearColor(1, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glEnable(GL_ALPHA_TEST);
   p_glAlphaFunc(GL_GREATER, G21_ALPHA_REF);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      p_glColor4f(0, 1, 0, alpha[k]);
      facing_quad(k, 1);
   }
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("alphatest", k, alpha[k] > G21_ALPHA_REF ? green : red);
   return 1;
}

/* fixed function, glPolygonStipple: a green quad over red, its rows bottom up and each byte's
 * highest bit leftmost, checked pixel by pixel */
static int
case_stipple(void)
{
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   unsigned char pattern[G21_STIPPLE_PX * G21_STIPPLE_ROW];
   unsigned wrong = 0, wx = 0, wy = 0;

   for (unsigned i = 0; i < sizeof(pattern); i++)
      pattern[i] = (unsigned char)((i + 1) * 0x9e3779b1u >> 24);
   p_glClearColor(1, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glPolygonStipple(pattern);
   p_glEnable(GL_POLYGON_STIPPLE);
   p_glColor3f(0, 1, 0);
   for (unsigned k = 0; k < G21_CELLS; k++)
      facing_quad(k, 1);
   p_glFinish();
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned y = 0; y < G21_SIZE_PX; y++) {
      for (unsigned x = 0; x < G21_SIZE_PX; x++) {
         const unsigned char *p = px + (y * G21_SIZE_PX + x) * G21_CHANNELS;
         const unsigned sx = x % G21_STIPPLE_PX, sy = y % G21_STIPPLE_PX;
         const int drawn = pattern[sy * G21_STIPPLE_ROW + sx / 8] >> (7 - sx % 8) & 1;

         if (p[drawn] != G21_FULL || p[!drawn] != 0) {
            if (!wrong++)
               wx = x, wy = y;
         }
      }
   }
   printf("stipple: %u pixels wrong", wrong);
   printf(wrong ? ", first at %u, %u\n" : "\n", wx, wy);
   bad_cells += wrong != 0;
   return 1;
}

/* fixed function, 3D textures of G21_3D_SIZE texels a side. The first has a color a slice (red,
 * green, blue, white): the nearest slice, two mixed, r past 1 repeated, and the last and first slices
 * mixed at r = 0. The second has a color a column (red, green, green, green), read at s = 0 with a
 * LINEAR filter: half of each edge's column when s repeats, the first one alone otherwise. */
/* the unit's mix of a and b with weight w of b */
static int
unit_lerp(int a, int b, int w)
{
   return (a * (G21_FILTER_ONE - w) + b * w + G21_FILTER_HALF) / G21_FILTER_ONE;
}

/* the color at cell k's middle is halfway between red and green as the unit mixes them */
static void
check_half(const char *what, unsigned k)
{
   unsigned char px[G21_CHANNELS];
   int ok = 0;

   p_glReadPixels(G21_CELL_PX * k + G21_CELL_PX / 2, G21_SIZE_PX / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int w = G21_FILTER_HALF - 1; w <= G21_FILTER_HALF; w++)
      ok |= (abs(px[0] - unit_lerp(G21_FULL, 0, w)) <= 1 && abs(px[1] - unit_lerp(0, G21_FULL, w)) <= 1) ||
            (abs(px[0] - unit_lerp(0, G21_FULL, w)) <= 1 && abs(px[1] - unit_lerp(G21_FULL, 0, w)) <= 1);
   printf("%s: %u, %u, %u%s\n", what, px[0], px[1], px[2], ok && px[2] <= 1 ? "" : " WRONG");
   bad_cells += !ok || px[2] > 1;
}

static int
case_tex3d(void)
{
   static const struct {
      GLint filter, wrap;
      float s, r;
      unsigned char want[3];
   } t[2][G21_CELLS] = {
      {{GL_NEAREST, GL_CLAMP_TO_EDGE, 0.5f, 0.375f, {0, G21_FULL, 0}},
       {GL_LINEAR, GL_CLAMP_TO_EDGE, 0.5f, 0.25f, {G21_FULL / 2, G21_FULL / 2, 0}},
       {GL_NEAREST, GL_REPEAT, 0.5f, 1.625f, {0, 0, G21_FULL}},
       {GL_LINEAR, GL_REPEAT, 0.5f, 0.0f, {G21_FULL, G21_FULL / 2, G21_FULL / 2}}},
      {{GL_LINEAR, GL_REPEAT, 0.0f, 0.5f, {G21_FULL / 2, G21_FULL / 2, 0}},
       {GL_LINEAR, GL_CLAMP_TO_EDGE, 0.0f, 0.5f, {G21_FULL, 0, 0}},
       {GL_LINEAR, GL_MIRRORED_REPEAT, 0.0f, 0.5f, {G21_FULL, 0, 0}},
       {GL_NEAREST, GL_REPEAT, 0.375f, 0.5f, {0, G21_FULL, 0}}},
   };
   static const unsigned char slice[G21_3D_SIZE][3] = {
      {G21_FULL, 0, 0}, {0, G21_FULL, 0}, {0, 0, G21_FULL}, {G21_FULL, G21_FULL, G21_FULL}};
   unsigned char texel[G21_3D_SIZE * G21_3D_SIZE * G21_3D_SIZE][G21_CHANNELS];
   GLuint tex[2], control;

   p_glGenTextures(2, tex);
   p_glGenTextures(1, &control);
   p_glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
   p_glEnable(GL_TEXTURE_3D);
   p_glClearColor(0, 0, 0, 1);
   for (unsigned n = 0; n < 2; n++) {
      for (unsigned i = 0; i < G21_3D_SIZE * G21_3D_SIZE * G21_3D_SIZE; i++) {
         const unsigned x = i % G21_3D_SIZE, z = i / (G21_3D_SIZE * G21_3D_SIZE);

         memcpy(texel[i], slice[n ? x != 0 : z], sizeof(slice[0]));
         texel[i][3] = G21_FULL;
      }
      p_glBindTexture(GL_TEXTURE_3D, tex[n]);
      p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA, G21_3D_SIZE, G21_3D_SIZE, G21_3D_SIZE, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, texel);
      p_glClear(GL_COLOR_BUFFER_BIT);
      for (unsigned k = 0; k < G21_CELLS; k++) {
         p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, t[n][k].filter);
         p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, t[n][k].filter);
         p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, t[n][k].wrap);
         p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, t[n][k].wrap);
         p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, t[n][k].wrap);
         p_glTexCoord3f(t[n][k].s, 0.5f, t[n][k].r);
         facing_quad(k, 1);
      }
      p_glFinish();
      for (unsigned k = 0; k < G21_CELLS; k++) {
         /* the columns' half is the texture unit's mix, the slices' the pixel program's */
         if (n && !k)
            check_half("tex3d columns, halfway", k);
         else
            check_cell(n ? "tex3d columns" : "tex3d slices", k, t[n][k].want);
      }
   }
   /* the same lookup of the same columns in a 2D texture, the control */
   p_glDisable(GL_TEXTURE_3D);
   p_glEnable(GL_TEXTURE_2D);
   p_glBindTexture(GL_TEXTURE_2D, control);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, G21_3D_SIZE, G21_3D_SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   p_glTexCoord2f(0.0f, 0.5f);
   facing_quad(0, 1);
   check_half("tex3d 2D control, halfway", 0);
   p_glDisable(GL_TEXTURE_2D);
   return 1;
}

/* a pixel of the last glReadPixels of the whole window */
static unsigned char window_px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];

static int
px_is(int x, int y, int r, int g, int b)
{
   const unsigned char *p = window_px + (y * G21_SIZE_PX + x) * G21_CHANNELS;

   return abs(p[0] - r) <= G21_TOL && abs(p[1] - g) <= G21_TOL && abs(p[2] - b) <= G21_TOL;
}

/* window coordinates at clip w */
static void
window_vertex(float x, float y, float w)
{
   p_glVertex4f((x * 2.0f / G21_SIZE_PX - 1.0f) * w, (y * 2.0f / G21_SIZE_PX - 1.0f) * w, 0.0f, w);
}

/* each line: its pixels one after another along its longer axis, all but the last, follow the pattern
 * from its start; where the two axes tie on a slope the pixel may be either side. Only pixels the same
 * line covers without a stipple count: with its ends on pixel centers the SGX544 leaves out the one
 * at the right or lower end, whichever the line's direction */
static int
case_linestipple(void)
{
#define LS_PATTERN 0x1c47 /* no symmetry */
   static const struct {
      const char *name;
      float x0, y0, x1, y1;
      int factor;
      float w0, w1;
      int blend, strip;
   } t[] = {
      {"right", 4.5f, 10.5f, 60.5f, 10.5f, 1, 1, 1},
      {"left", 60.5f, 20.5f, 4.5f, 20.5f, 1, 1, 1},
      {"up", 10.5f, 4.5f, 10.5f, 60.5f, 1, 1, 1},
      {"down", 20.5f, 60.5f, 20.5f, 4.5f, 1, 1, 1},
      {"a factor of 3", 4.5f, 10.5f, 60.5f, 10.5f, 3, 1, 1},
      {"a slope", 4.5f, 10.5f, 60.5f, 31.5f, 2, 1, 1},
      {"a steep slope, down", 40.5f, 60.5f, 26.5f, 4.5f, 1, 1, 1},
      {"in perspective", 4.5f, 10.5f, 60.5f, 10.5f, 2, 1, 4},
      {"blended", 4.5f, 10.5f, 60.5f, 10.5f, 1, 1, 1, 1},
      {"a strip", 4.5f, 10.5f, 34.5f, 10.5f, 1, 1, 1, 0, 1},
   };

   p_glClearColor(0, 0, 1, 1);
   p_glEnable(GL_LINE_STIPPLE);
   for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
      const float dx = t[i].x1 - t[i].x0, dy = t[i].y1 - t[i].y0;
      const int n = (int)(fabsf(dx) > fabsf(dy) ? fabsf(dx) : fabsf(dy));
      const int red = t[i].blend ? G21_FULL / 2 : G21_FULL, blue = t[i].blend ? G21_FULL / 2 : 0;
      static unsigned char solid[G21_SIZE_PX][G21_SIZE_PX];
      int wrong = 0, first = -1, lit = 0, total = 0, left_out = 0;

      p_glLineStipple(t[i].factor, LS_PATTERN);
      if (t[i].blend) {
         p_glEnable(GL_BLEND);
         p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
      }
      p_glColor4f(1, 0, 0, t[i].blend ? 0.5f : 1.0f);
      for (int stippled = 0; stippled < 2; stippled++) {
         if (stippled)
            p_glEnable(GL_LINE_STIPPLE);
         else
            p_glDisable(GL_LINE_STIPPLE);
         p_glClear(GL_COLOR_BUFFER_BIT);
         p_glBegin(t[i].strip ? GL_LINE_STRIP : GL_LINES);
         window_vertex(t[i].x0, t[i].y0, t[i].w0);
         window_vertex(t[i].x1, t[i].y1, t[i].w1);
         if (t[i].strip)
            window_vertex(t[i].x1, t[i].y1 + n, t[i].w1);
         p_glEnd();
         p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, window_px);
         for (int k = 0; !stippled && k < G21_SIZE_PX * G21_SIZE_PX; k++)
            solid[k / G21_SIZE_PX][k % G21_SIZE_PX] =
               !px_is(k % G21_SIZE_PX, k / G21_SIZE_PX, 0, 0, G21_FULL);
      }
      p_glDisable(GL_BLEND);
      for (int s = 0; s < t[i].strip + 1; s++) {
         for (int k = 0; k < n; k++) {
            const float x = s ? t[i].x1 : t[i].x0 + dx * k / n;
            const float y = s ? t[i].y1 + k : t[i].y0 + dy * k / n;
            const int on = LS_PATTERN >> k / t[i].factor % 16 & 1;
            int drawn = 0, covered = 0;

            /* (either side of the line on the shorter axis, where it is half way) */
            for (int side = -1; side <= 1; side += 2) {
               const float o = side * 0.01f;
               const int px = (int)floorf(x + (fabsf(dx) > fabsf(dy) && !s ? 0 : o));
               const int py = (int)floorf(y + (fabsf(dx) > fabsf(dy) && !s ? o : 0));

               drawn |= px_is(px, py, red, 0, blue);
               covered |= solid[py][px];
            }
            left_out += !covered;
            if (drawn != (on && covered) && !wrong++)
               first = k + s * n;
         }
      }
      for (int k = 0; k < G21_SIZE_PX * G21_SIZE_PX; k++)
         lit += !px_is(k % G21_SIZE_PX, k / G21_SIZE_PX, 0, 0, G21_FULL);
      for (int k = 0; k < n * (t[i].strip + 1); k++)
         total += LS_PATTERN >> k % n / t[i].factor % 16 & 1;
      printf("linestipple %s: ", t[i].name);
      /* (the last pixel may be drawn, and a tie's first one not) */
      if (wrong || abs(lit - total) > 1 || left_out > 1)
         printf("WRONG at %d of %d, the first %d; %d pixels drawn, not %d\n", wrong,
                n * (t[i].strip + 1), first, lit, total);
      else
         printf("%d pixels drawn of %d\n", lit, n * (t[i].strip + 1));
      bad_cells += wrong || abs(lit - total) > 1 || left_out > 1;
   }
   p_glDisable(GL_LINE_STIPPLE);
   return 1;
#undef LS_PATTERN
}

/* alpha runs from 0 to 1 along the line, and the points have 0 or 1: the test passes above a half */
static int
case_discardlines(void)
{
   p_glEnable(GL_ALPHA_TEST);
   p_glAlphaFunc(GL_GREATER, 0.5f);
   p_glClearColor(0, 0, 1, 1);
   for (int depth = 0; depth < 2; depth++) {
      int wrong = 0;

      if (depth)
         p_glEnable(GL_DEPTH_TEST);
      p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      p_glBegin(GL_LINES);
      p_glColor4f(1, 0, 0, 0);
      window_vertex(2.5f, 10.5f, 1);
      p_glColor4f(1, 0, 0, 1);
      window_vertex(62.5f, 10.5f, 1);
      p_glEnd();
      p_glBegin(GL_POINTS);
      for (int k = 0; k < G21_SIZE_PX / 2; k++) {
         p_glColor4f(0, 1, 0, k & 1);
         window_vertex(2 * k + 0.5f, 30.5f, 1);
      }
      p_glEnd();
      p_glDisable(GL_DEPTH_TEST);
      p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, window_px);
      for (int x = 3; x < 62; x++) {
         const int at = x - 2; /* of 60 */

         if (abs(at - 30) > 1)
            wrong += at > 30 ? !px_is(x, 10, G21_FULL, 0, 0) : !px_is(x, 10, 0, 0, G21_FULL);
      }
      for (int x = 0; x < G21_SIZE_PX; x++)
         wrong += x % 4 == 2 ? !px_is(x, 30, 0, G21_FULL, 0) : !px_is(x, 30, 0, 0, G21_FULL);
      printf("discardlines%s: %d pixels wrong%s\n", depth ? ", depth written" : "", wrong,
             wrong ? " WRONG" : "");
      bad_cells += wrong != 0;
   }
   p_glDisable(GL_ALPHA_TEST);
   return 1;
}

/* dFdx of a value that grows by an eighth a pixel, dFdy of one that falls by a quarter, and fwidth */
static int
case_derivs(void)
{
   static const unsigned char want[3] = {64, 191, G21_FULL};
   GLuint p = program("#version 120\n"
                      "varying vec2 uv;\n"
                      "void main() { vec2 v = uv * vec2(8.0, -16.0);\n"
                      "   gl_FragColor = vec4(dFdx(v.x) * 2.0, dFdy(v.y) * -3.0,\n"
                      "                       fwidth(uv.x + uv.y) * 32.0, 1.0); }\n");

   p_glUseProgram(p);
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   draw_full();
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("derivs", k, want);
   p_glUseProgram(0);
   return 1;
}

/* A program of 12 vertex attributes, each from an array of its own (a vertex task holds 64 registers,
 * four an attribute, its temporaries too: with 16 attributes none is
 * left): the color is the sum of the 11 after the position, a cell's own value in each */
#define G21_ATTRIBS       12
#define G21_ATTRIB_STEP   4 /* attribute i of cell k holds (k + 1) times this many 255ths of red */
#define G21_ATTRIB_SOURCE 2048

static int
case_attribs(void)
{
   static float v[G21_ATTRIBS][4][4];
   char vs[G21_ATTRIB_SOURCE] = "#version 120\nattribute vec4 a0;\n", sum[G21_ATTRIB_SOURCE / 4] = "";
   GLuint p = p_glCreateProgram();
   GLint ok = 0;

   for (unsigned i = 1; i < G21_ATTRIBS; i++) {
      sprintf(vs + strlen(vs), "attribute vec4 a%u;\n", i);
      sprintf(sum + strlen(sum), "%sa%u", i > 1 ? " + " : "", i);
   }
   sprintf(vs + strlen(vs), "varying vec4 c;\nvoid main() { c = %s; gl_Position = a0; }\n", sum);
   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, "#version 120\nvarying vec4 c;\n"
                                                  "void main() { gl_FragColor = c; }\n"));
   for (unsigned i = 0; i < G21_ATTRIBS; i++) {
      char name[8];

      sprintf(name, "a%u", i);
      p_glBindAttribLocation(p, i, name);
      p_glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 0, v[i]);
      p_glEnableVertexAttribArray(i);
   }
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      printf("link: a program of %u attributes\n", G21_ATTRIBS);
      return 0;
   }
   p_glUseProgram(p);
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      for (unsigned n = 0; n < 4; n++) {
         v[0][n][0] = cell_x(k, n & 1);
         v[0][n][1] = n < 2 ? -1 : 1;
         v[0][n][3] = 1;
         for (unsigned i = 1; i < G21_ATTRIBS; i++) {
            v[i][n][0] = (float)((k + 1) * G21_ATTRIB_STEP) / G21_FULL;
            v[i][n][2] = i == G21_ATTRIBS - 1; /* blue is the last one's alone */
         }
      }
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const unsigned char want[3] = {(k + 1) * G21_ATTRIB_STEP * (G21_ATTRIBS - 1), 0, G21_FULL};

      check_cell("attribs", k, want);
   }
   p_glUseProgram(0);
   return 1;
}

/* An ARB fragment program that uses the 16 temporaries the extension promises, each a sixteenth of the
 * color (GL_MAX_PROGRAM_TEMPORARIES_ARB may be no less), and how many are reported */
#define G21_ARB_TEMPS   16
#define G21_ARB_SOURCE  2048
#define G21_ARB_WANT    240

static int
case_arbtemps(void)
{
   const unsigned char want[3] = {G21_ARB_WANT, 0, G21_ARB_WANT};
   char s[G21_ARB_SOURCE] = "!!ARBfp1.0\nTEMP c;\nPARAM k = {0.0625, 0.0625, 0.0625, 1.0};\n";
   GLint most = 0, at = -1;
   GLuint p;

   /* c is one of them */
   for (unsigned i = 0; i < G21_ARB_TEMPS - 1; i++)
      sprintf(s + strlen(s), "TEMP t%u;\nMUL t%u, fragment.color, k;\n", i, i);
   sprintf(s + strlen(s), "MUL c, fragment.color, k;\n");
   for (unsigned i = 0; i < G21_ARB_TEMPS - 1; i++)
      sprintf(s + strlen(s), "ADD c, c, t%u;\n", i);
   sprintf(s + strlen(s), "MOV result.color, c;\nEND\n");
   p_glGetProgramivARB(GL_FRAGMENT_PROGRAM_ARB, GL_MAX_PROGRAM_TEMPORARIES_ARB, &most);
   p_glGenProgramsARB(1, &p);
   p_glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, p);
   p_glProgramStringARB(GL_FRAGMENT_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)strlen(s), s);
   p_glGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &at);
   if (at != -1) {
      printf("compile: %s at character %d (%d temporaries reported)\n",
             (const char *)p_glGetString(GL_PROGRAM_ERROR_STRING_ARB), at, most);
      return 0;
   }
   p_glEnable(GL_FRAGMENT_PROGRAM_ARB);
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glColor3f((float)G21_ARB_WANT / G21_FULL, 0, (float)G21_ARB_WANT / G21_FULL);
   p_glBegin(GL_QUADS);
   p_glVertex2f(-1, -1), p_glVertex2f(1, -1), p_glVertex2f(1, 1), p_glVertex2f(-1, 1);
   p_glEnd();
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("arbtemps", k, want);
   p_glDisable(GL_FRAGMENT_PROGRAM_ARB);
   return 1;
}

/* Programs of one to eight varying vec4s, all read, of the program's own names or gl_TexCoord's, which
 * desktop GL links by the core's own limits (OpenGL ES has a minimum). The color is the largest of
 * them, which no compiler can work out before the varyings. A quad a cell; then points of the default
 * size, which nothing sets, on each of its pixels. */
#define G21_VARY_SOURCE   1024
#define G21_VARY_STEP     31 /* varying i holds i + 1 times this many 255ths of red */
#define G21_VARY_VALUE    1  /* the attribute they come from (a constant would not stay a varying) */
#define G21_VARY_PROGRAMS 8

static int
case_varyings(void)
{
   static float at[G21_CELL_PX * G21_SIZE_PX][2];

   p_glVertexAttrib4f(G21_VARY_VALUE, (float)G21_VARY_STEP / G21_FULL, 0, 1, 1);
   p_glClearColor(0, 0, 0, 1);
   p_glEnableVertexAttribArray(0);
   for (unsigned n = 1; n <= 2 * G21_VARY_PROGRAMS; n++) {
      const unsigned sets = (n - 1) % G21_VARY_PROGRAMS + 1, k = (n - 1) % G21_CELLS;
      const unsigned builtin = n > G21_VARY_PROGRAMS;
      const unsigned char want[3] = {sets * G21_VARY_STEP, 0, G21_FULL};
      const float q[8] = {cell_x(k, 0), -1, cell_x(k, 1), -1, cell_x(k, 0), 1, cell_x(k, 1), 1};
      char decl[G21_VARY_SOURCE / 4] = "", set[G21_VARY_SOURCE / 2] = "", most[G21_VARY_SOURCE / 2] = "";
      char vs[G21_VARY_SOURCE], fs[G21_VARY_SOURCE], log[512];
      GLuint p = p_glCreateProgram();
      GLint ok = 0;

      for (unsigned i = 0; i < sets; i++) {
         char v[32];

         sprintf(v, builtin ? "gl_TexCoord[%u]" : "v%u", i);
         if (!builtin)
            sprintf(decl + strlen(decl), "varying vec4 %s;\n", v);
         sprintf(set + strlen(set), "%s = value * %u.0; ", v, i + 1);
         sprintf(most + strlen(most), "c = max(c, %s); ", v);
      }
      snprintf(vs, sizeof(vs), "#version 120\nattribute vec2 pos;\nattribute vec4 value;\n%s"
               "void main() { %sgl_Position = vec4(pos, 0.0, 1.0); }\n", decl, set);
      snprintf(fs, sizeof(fs), "#version 120\n%svoid main() { vec4 c = vec4(0.0); %s"
               "gl_FragColor = c; }\n", decl, most);
      p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
      p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
      p_glBindAttribLocation(p, 0, "pos");
      p_glBindAttribLocation(p, G21_VARY_VALUE, "value");
      p_glLinkProgram(p);
      p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
      if (!ok) {
         p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
         printf("link: %u varyings%s: %s\n", sets, builtin ? " of gl_TexCoord" : "", log);
         bad_cells++;
         continue;
      }
      for (unsigned i = 0; i < G21_CELL_PX * G21_SIZE_PX; i++) {
         at[i][0] = -1.0f + (2.0f * (k * G21_CELL_PX + i % G21_CELL_PX) + 1.0f) / G21_SIZE_PX;
         at[i][1] = -1.0f + (2.0f * (i / G21_CELL_PX) + 1.0f) / G21_SIZE_PX;
      }
      p_glUseProgram(p);
      for (unsigned points = 0; points < 2; points++) {
         p_glClear(GL_COLOR_BUFFER_BIT);
         p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, points ? at[0] : q);
         p_glDrawArrays(points ? GL_POINTS : GL_TRIANGLE_STRIP, 0,
                        points ? G21_CELL_PX * G21_SIZE_PX : 4);
         p_glFinish();
         check_cell(points ? "varypoint" : "varyings", k, want);
      }
   }
   p_glUseProgram(0);
   return 1;
}
/* Built-in varyings past eight vec4s. Every component a program reads has a value of its own, and uniform
 * weights show one of them a cell, so a component from the wrong place is a wrong color. The inputs:
 * eight coordinates, the two colors and fog */
#define G21_FIT_COORDS   8u
#define G21_FIT_COLOR   8u
#define G21_FIT_SECOND   9u
#define G21_FIT_FOG      10u
#define G21_FIT_INPUTS   11u
#define G21_FIT_ALL_MASK ((1u << G21_FIT_INPUTS) - 1)
#define G21_FIT_STEP     10u                   /* of 255: value k is (k + 1) steps */
#define G21_FIT_SOURCE   4096
#define G21_FIT_WEIGHT   100u                  /* a single draw's weights: from this up, by one */
#define G21_FIT_RAMP     256                   /* the fixed-function units' texture: texel i is i */
#define G21_FIT_FOG_END  4.0f
/* an indexed array's coordinates, and the two that a small program reads */
#define G21_FIT_INDEXED_MASK 0xfu
#define G21_FIT_FEW_MASK     (1u << 1 | 1u << 5 | 1u << G21_FIT_COLOR)

enum fit_stage {
   FIT_FIXED,
   FIT_GLSL,
   FIT_ARB,
   FIT_STAGES,
};

static const char *const fit_name[FIT_STAGES] = {"fixed", "glsl", "arb"};

/* components read of an input, and where its values start */
static unsigned
fit_comps(unsigned i)
{
   return i < G21_FIT_COORDS ? 2 : i == G21_FIT_COLOR ? 4 : i == G21_FIT_SECOND ? 3 : 1;
}

static float
fit_value(unsigned i, unsigned c)
{
   unsigned at = c;

   for (unsigned k = 0; k < i; k++)
      at += fit_comps(k);
   return (float)((at + 1) * G21_FIT_STEP) / G21_FULL;
}

static void
fit_attribs(void)
{
   for (unsigned i = 0; i < G21_FIT_COORDS; i++)
      p_glMultiTexCoord2f(GL_TEXTURE0 + i, fit_value(i, 0), fit_value(i, 1));
   p_glColor4f(fit_value(G21_FIT_COLOR, 0), fit_value(G21_FIT_COLOR, 1), fit_value(G21_FIT_COLOR, 2),
               fit_value(G21_FIT_COLOR, 3));
   p_glSecondaryColor3f(fit_value(G21_FIT_SECOND, 0), fit_value(G21_FIT_SECOND, 1),
                        fit_value(G21_FIT_SECOND, 2));
   p_glFogCoordf(fit_value(G21_FIT_FOG, 0));
}

static void
fit_cell(unsigned k)
{
   p_glBegin(GL_QUADS);
   p_glVertex2f(cell_x(k, 0), -1), p_glVertex2f(cell_x(k, 1), -1);
   p_glVertex2f(cell_x(k, 1), 1), p_glVertex2f(cell_x(k, 0), 1);
   p_glEnd();
}

static const char fit_vs[] =
   "#version 120\n"
   "void main() { gl_Position = gl_Vertex; gl_FrontColor = gl_Color;\n"
   " gl_FrontSecondaryColor = gl_SecondaryColor; gl_FogFragCoord = gl_FogCoord;\n"
   " gl_TexCoord[0] = gl_MultiTexCoord0; gl_TexCoord[1] = gl_MultiTexCoord1;\n"
   " gl_TexCoord[2] = gl_MultiTexCoord2; gl_TexCoord[3] = gl_MultiTexCoord3;\n"
   " gl_TexCoord[4] = gl_MultiTexCoord4; gl_TexCoord[5] = gl_MultiTexCoord5;\n"
   " gl_TexCoord[6] = gl_MultiTexCoord6; gl_TexCoord[7] = gl_MultiTexCoord7; }\n";

/* a program of either stage, or both (NULL for none) */
static GLuint
fit_link(const char *vs, const char *fs)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[512];

   if (vs)
      p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   if (fs)
      p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (ok)
      return p;
   p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
   printf("link: %s\n", log);
   return 0;
}

static void
fit_glsl_fs(char *s, unsigned mask, int indexed)
{
   strcpy(s, "#version 120\nuniform vec4 w[11];\nuniform int from;\n");
   if (indexed)
      strcat(s, "varying vec4 gl_TexCoord[4];\n");
   strcat(s, "void main() { float c = 0.0;\n");
   if (indexed)
      strcat(s, "for (int i = 0; i < 4; i++) c += dot(gl_TexCoord[i + from].xy, w[i].xy);\n");
   for (unsigned i = 0; i < G21_FIT_INPUTS; i++) {
      if (!(mask & 1u << i) || (indexed && i < G21_FIT_COORDS))
         continue;
      if (i < G21_FIT_COORDS)
         sprintf(s + strlen(s), "c += dot(gl_TexCoord[%u].xy, w[%u].xy);\n", i, i);
      else if (i == G21_FIT_COLOR)
         sprintf(s + strlen(s), "c += dot(gl_Color, w[%u]);\n", i);
      else if (i == G21_FIT_SECOND)
         sprintf(s + strlen(s), "c += dot(gl_SecondaryColor.rgb, w[%u].rgb);\n", i);
      else
         sprintf(s + strlen(s), "c += gl_FogFragCoord * w[%u].x;\n", i);
   }
   strcat(s, "gl_FragColor = vec4(c, 1.0 - c, 0.0, 1.0); }\n");
}

static int
fit_arb(GLenum target, const char *s)
{
   GLint at;
   GLuint p;

   p_glGenProgramsARB(1, &p);
   p_glBindProgramARB(target, p);
   p_glProgramStringARB(target, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)strlen(s), s);
   p_glGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &at);
   if (at == -1)
      return 1;
   printf("compile: %s at character %d\n", (const char *)p_glGetString(GL_PROGRAM_ERROR_STRING_ARB), at);
   return 0;
}

static int
fit_arb_vs(void)
{
   char s[G21_FIT_SOURCE] = "!!ARBvp1.0\nMOV result.position, vertex.position;\n"
                            "MOV result.color, vertex.color;\n"
                            "MOV result.color.secondary, vertex.color.secondary;\n"
                            "MOV result.fogcoord, vertex.fogcoord;\n";

   for (unsigned i = 0; i < G21_FIT_COORDS; i++)
      sprintf(s + strlen(s), "MOV result.texcoord[%u], vertex.texcoord[%u];\n", i, i);
   strcat(s, "END\n");
   return fit_arb(GL_VERTEX_PROGRAM_ARB, s);
}

static int
fit_arb_fs(unsigned mask)
{
   char s[G21_FIT_SOURCE] = "!!ARBfp1.0\nTEMP c;\nMOV c, 0.0;\n";

   for (unsigned i = 0; i < G21_FIT_INPUTS; i++) {
      char in[32];

      if (!(mask & 1u << i))
         continue;
      sprintf(in, i < G21_FIT_COORDS ? "texcoord[%u]" : i == G21_FIT_COLOR ? "color"
                  : i == G21_FIT_SECOND ? "color.secondary" : "fogcoord", i);
      for (unsigned c = 0; c < fit_comps(i); c++)
         sprintf(s + strlen(s), "MAD c.x, fragment.%s.%c, program.local[%u].%c, c.x;\n", in, "xyzw"[c], i,
                 "xyzw"[c]);
   }
   strcat(s, "SUB c.y, 1.0, c.x;\nMOV c.w, 1.0;\nMOV result.color, c;\nEND\n");
   return fit_arb(GL_FRAGMENT_PROGRAM_ARB, s);
}

/* the pixel program shows each component of each input; back: the colors are the back face's */
static void
fit_check(const char *what, GLuint p, unsigned mask, int back, int once)
{
   if (once) {
      /* each component's weight is its own, so that the program's constants tell them apart */
      float w[G21_FIT_INPUTS][4] = {{0}};
      unsigned at = 0;

      for (unsigned i = 0; i < G21_FIT_INPUTS; i++) {
         for (unsigned c = 0; c < 4; c++)
            w[i][c] = c < fit_comps(i) ? (float)(G21_FIT_WEIGHT + at++) : 0;
      }
      if (p) {
         p_glUniform4fv(p_glGetUniformLocation(p, "w"), G21_FIT_INPUTS, w[0]);
      } else {
         for (unsigned n = 0; n < G21_FIT_INPUTS; n++)
            p_glProgramLocalParameter4fARB(GL_FRAGMENT_PROGRAM_ARB, n, w[n][0], w[n][1], w[n][2], w[n][3]);
      }
      fit_attribs();
      fit_cell(0);
      p_glFinish();
      return;
   }
   unsigned k = 0;

   for (unsigned i = 0; i < G21_FIT_INPUTS; i++) {
      for (unsigned c = 0; c < fit_comps(i); c++) {
         float w[G21_FIT_INPUTS][4] = {{0}};
         const unsigned from = back && (i == G21_FIT_COLOR || i == G21_FIT_SECOND) ? fit_comps(i) - 1 - c : c;
         const float v = mask & 1u << i ? fit_value(i, from) : 0;
         const unsigned char want[3] = {(unsigned char)(v * G21_FULL + 0.5f),
                                        (unsigned char)((1 - v) * G21_FULL + 0.5f), 0};
         char name[96];

         w[i][c] = 1;
         if (p) {
            p_glUniform4fv(p_glGetUniformLocation(p, "w"), G21_FIT_INPUTS, w[0]);
         } else {
            for (unsigned n = 0; n < G21_FIT_INPUTS; n++)
               p_glProgramLocalParameter4fARB(GL_FRAGMENT_PROGRAM_ARB, n, w[n][0], w[n][1], w[n][2], w[n][3]);
         }
         p_glClear(GL_COLOR_BUFFER_BIT);
         fit_attribs();
         fit_cell(k);
         p_glFinish();
         snprintf(name, sizeof(name), "%s input %u.%c", what, i, "xyzw"[c]);
         check_cell(name, k, want);
         k = (k + 1) % G21_CELLS;
      }
   }
}

/* the fixed-function pixel stage: units 0 to the cell's, added, then the second color's and fog */
static void
fit_check_fixed(const char *what)
{
   /* (no sum of them passes one, before fog) */
   static const float first[3] = {0.1f, 0.2f, 0.3f}, second[3] = {0.1f, 0.3f, 0.2f};
   static unsigned char ramp[G21_FIT_RAMP][4];
   GLuint t;

   for (unsigned i = 0; i < G21_FIT_RAMP; i++)
      ramp[i][0] = (unsigned char)i, ramp[i][3] = G21_FULL;
   p_glGenTextures(1, &t);
   p_glEnable(GL_COLOR_SUM);
   p_glEnable(GL_FOG);
   p_glClear(GL_COLOR_BUFFER_BIT);
   fit_attribs();
   p_glColor4f(first[0], first[1], first[2], 1);
   p_glSecondaryColor3f(second[0], second[1], second[2]);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const float fog = 1 - fit_value(G21_FIT_FOG, 0) / G21_FIT_FOG_END;
      unsigned char want[3];
      float ramps = 0;

      p_glActiveTexture(GL_TEXTURE0 + k);
      p_glBindTexture(GL_TEXTURE_2D, t);
      if (!k)
         p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, G21_FIT_RAMP, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, ramp);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      p_glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_ADD);
      p_glEnable(GL_TEXTURE_2D);
      for (unsigned u = 0; u <= k; u++)
         ramps += floorf(fit_value(u, 0) * G21_FIT_RAMP) / G21_FULL;
      for (unsigned c = 0; c < 3; c++)
         want[c] = (unsigned char)((first[c] + (c ? 0 : ramps) + second[c]) * fog * G21_FULL + 0.5f);
      fit_cell(k);
      p_glFinish();
      check_cell(what, k, want);
   }
   for (unsigned k = 0; k < G21_CELLS; k++) {
      p_glActiveTexture(GL_TEXTURE0 + k);
      p_glDisable(GL_TEXTURE_2D);
   }
   p_glActiveTexture(GL_TEXTURE0);
   p_glDisable(GL_COLOR_SUM);
   p_glDisable(GL_FOG);
}

/* every vertex stage with every pixel stage, in an order that swaps one of them at a time; only: the
 * pair of that number alone, drawn once (varyfit0 and up, for tools/usc/tests/varyfit) */
static int
case_varyfit(int only)
{
   static const struct {
      const char *name;
      enum fit_stage stage;
      unsigned mask;
      int indexed;
   } fs[] = {
      {"all", FIT_GLSL, G21_FIT_ALL_MASK, 0},
      {"few", FIT_GLSL, G21_FIT_FEW_MASK, 0},
      {"indexed", FIT_GLSL, G21_FIT_INDEXED_MASK | 1u << G21_FIT_COLOR, 1},
      {"all", FIT_ARB, G21_FIT_ALL_MASK, 0},
      {"few", FIT_ARB, G21_FIT_FEW_MASK, 0},
      {"fixed", FIT_FIXED, 0, 0},
   };

   p_glClearColor(0, 0, 0, 1);
   p_glFogi(GL_FOG_COORD_SRC, GL_FOG_COORD);
   p_glFogi(GL_FOG_MODE, GL_LINEAR);
   p_glFogf(GL_FOG_START, 0);
   p_glFogf(GL_FOG_END, G21_FIT_FOG_END);
   for (unsigned f = 0; f < sizeof(fs) / sizeof(fs[0]); f++) {
      if (only >= 0 && f != (unsigned)only / FIT_STAGES)
         continue;
      char src[G21_FIT_SOURCE];

      fit_glsl_fs(src, fs[f].mask, fs[f].indexed);
      if (fs[f].stage == FIT_ARB && !fit_arb_fs(fs[f].mask))
         return 0;
      for (unsigned v = 0; v < FIT_STAGES; v++) {
         const int glsl_fs = fs[f].stage == FIT_GLSL, glsl_vs = v == FIT_GLSL;
         GLuint p = 0;
         char what[64];

         if (only >= 0 && v != (unsigned)only % FIT_STAGES)
            continue;
         snprintf(what, sizeof(what), "varyfit: %s vertex, %s %s pixel", fit_name[v], fit_name[fs[f].stage],
                  fs[f].name);
         if (v == FIT_ARB && !fit_arb_vs())
            return 0;
         if (glsl_vs || glsl_fs) {
            p = fit_link(glsl_vs ? fit_vs : NULL, glsl_fs ? src : NULL);
            if (!p) {
               printf("%s: no program\n", what);
               bad_cells++;
               continue;
            }
         }
         p_glUseProgram(p);
         if (v == FIT_ARB)
            p_glEnable(GL_VERTEX_PROGRAM_ARB);
         if (fs[f].stage == FIT_ARB)
            p_glEnable(GL_FRAGMENT_PROGRAM_ARB);
         if (fs[f].stage == FIT_FIXED)
            fit_check_fixed(what);
         else
            fit_check(what, glsl_fs ? p : 0, fs[f].mask, 0, only >= 0);
         p_glDisable(GL_VERTEX_PROGRAM_ARB);
         p_glDisable(GL_FRAGMENT_PROGRAM_ARB);
         p_glUseProgram(0);
      }
   }
   return 1;
}

/* the same, two-sided: the back face's colors, then the front's */
static int
case_varyfit_twoside(int once)
{
   /* (the vertex task's 64 registers don't hold twelve attributes and what this program works with, so
    * the coordinates come from the first: two steps apart) */
   static const char vs[] =
      "#version 120\n"
      "void main() { gl_Position = gl_Vertex; gl_FrontColor = gl_Color;\n"
      " gl_FrontSecondaryColor = gl_SecondaryColor; gl_FogFragCoord = gl_FogCoord;\n"
      " gl_BackColor = gl_Color.wzyx; gl_BackSecondaryColor = gl_SecondaryColor.zyxw;\n"
      " vec4 t = gl_MultiTexCoord0; float s = 20.0 / 255.0;\n"
      " gl_TexCoord[0] = t; gl_TexCoord[1] = t + s; gl_TexCoord[2] = t + s * 2.0; gl_TexCoord[3] = t + s * 3.0;\n"
      " gl_TexCoord[4] = t + s * 4.0; gl_TexCoord[5] = t + s * 5.0; gl_TexCoord[6] = t + s * 6.0;\n"
      " gl_TexCoord[7] = t + s * 7.0; }\n";
   char src[G21_FIT_SOURCE];
   GLuint p;

   fit_glsl_fs(src, G21_FIT_ALL_MASK, 0);
   p = fit_link(vs, src);
   if (!p)
      return 0;
   p_glClearColor(0, 0, 0, 1);
   p_glUseProgram(p);
   p_glEnable(GL_VERTEX_PROGRAM_TWO_SIDE);
   p_glFrontFace(GL_CW);
   fit_check("varyfit: back face", p, G21_FIT_ALL_MASK, 1, once);
   p_glFrontFace(GL_CCW);
   if (!once)
      fit_check("varyfit: front face", p, G21_FIT_ALL_MASK, 0, 0);
   p_glDisable(GL_VERTEX_PROGRAM_TWO_SIDE);
   p_glUseProgram(0);
   return 1;
}

/* Interpolated in perspective: coordinate i is (i + 1) * (clip x, clip w), so its ratio is the pixel's place;
 * with the flat shade model the colors are the last vertex's, and the coordinates stay as they were. A wrong
 * pixel is red */
static int
case_varyfit_interp(void)
{
   static const char vs[] =
      "#version 120\n"
      "void main() { gl_Position = gl_Vertex; gl_FrontColor = gl_Color; gl_FrontSecondaryColor = gl_SecondaryColor;\n"
      " vec4 v = vec4(gl_Vertex.x, gl_Vertex.w, 0.0, 1.0);\n"
      " gl_TexCoord[0] = v; gl_TexCoord[1] = v * 2.0; gl_TexCoord[2] = v * 3.0; gl_TexCoord[3] = v * 4.0;\n"
      " gl_TexCoord[4] = v * 5.0; gl_TexCoord[5] = v * 6.0; gl_TexCoord[6] = v * 7.0; gl_TexCoord[7] = v * 8.0; }\n";
   static const float at[6][2] = {{0, -1}, {1, -1}, {1, 1}, {1, 1}, {0, 1}, {0, -1}};
   char fs[G21_FIT_SOURCE] = "#version 120\nvoid main() { float x = gl_FragCoord.x / 32.0 - 1.0, d = 0.0;\n"
                             " float w = gl_TexCoord[0].y;\n";
   const unsigned char want[3] = {G21_FULL / 5, G21_FULL * 3 / 5, G21_FULL};
   GLuint p;

   for (unsigned i = 0; i < G21_FIT_COORDS; i++)
      sprintf(fs + strlen(fs), " d = max(d, abs(gl_TexCoord[%u].x - x * gl_TexCoord[%u].y));\n"
              " d = max(d, abs(gl_TexCoord[%u].y - w * %u.0));\n", i, i, i, i + 1);
   strcat(fs, " gl_FragColor = d < 0.05 ? vec4(gl_Color.rg, gl_SecondaryColor.b, 1.0) : vec4(1.0, 0.0, 0.0, 1.0); }\n");
   p = fit_link(vs, fs);
   if (!p)
      return 0;
   p_glClearColor(0, 0, 0, 1);
   p_glUseProgram(p);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const int flat = k & 1;

      p_glShadeModel(flat ? GL_FLAT : GL_SMOOTH);
      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glBegin(GL_TRIANGLES);
      for (unsigned v = 0; v < 6; v++) {
         const float w = at[v][0] > 0 ? 3.0f : 1.0f;
         const int last = !flat || v % 3 == 2;

         p_glColor3f(last ? 0.2f : 1, last ? 0.6f : 0, 0);
         p_glSecondaryColor3f(0, 0, last ? 1 : 0);
         p_glVertex4f(cell_x(k, at[v][0] > 0) * w, at[v][1] * w, 0, w);
      }
      p_glEnd();
      p_glFinish();
      check_cell(flat ? "varyfit: flat" : "varyfit: perspective", k, want);
   }
   p_glShadeModel(GL_SMOOTH);
   p_glUseProgram(0);
   return 1;
}

/* A point sprite over the whole target: unit k's coordinate is the point's, the others the vertex's */
static int
case_varyfit_sprite(void)
{
   GLint most[2] = {0};

   p_glGetIntegerv(GL_ALIASED_POINT_SIZE_RANGE, most);
   if (most[1] < G21_SIZE_PX) {
      printf("points of at most %d pixels\n", most[1]);
      return 0;
   }
   p_glClearColor(0, 0, 0, 1);
   p_glPointSize(G21_SIZE_PX);
   p_glEnable(GL_POINT_SPRITE);
   for (unsigned k = 0; k < G21_FIT_COORDS; k++) {
      static const unsigned char want[3] = {0, G21_FULL, 0};
      char fs[G21_FIT_SOURCE] = "#version 120\nvoid main() { vec2 at = gl_FragCoord.xy / 64.0; float d = 0.0;\n"
                                " at.y = 1.0 - at.y;\n";
      char what[64];
      GLuint p;

      for (unsigned i = 0; i < G21_FIT_COORDS; i++) {
         if (i == k)
            sprintf(fs + strlen(fs), " d = max(d, distance(gl_TexCoord[%u].xy, at));\n", i);
         else
            sprintf(fs + strlen(fs), " d = max(d, distance(gl_TexCoord[%u].xy, vec2(%f, %f)));\n", i,
                    fit_value(i, 0), fit_value(i, 1));
      }
      sprintf(fs + strlen(fs), " d = max(d, abs(gl_Color.r - %f)); d = max(d, abs(gl_FogFragCoord - %f));\n",
              fit_value(G21_FIT_COLOR, 0), fit_value(G21_FIT_FOG, 0));
      strcat(fs, " gl_FragColor = d < 0.02 ? vec4(0.0, 1.0, 0.0, 1.0) : vec4(1.0, 0.0, d, 1.0); }\n");
      p = fit_link(fit_vs, fs);
      if (!p)
         return 0;
      p_glUseProgram(p);
      p_glActiveTexture(GL_TEXTURE0 + k);
      p_glTexEnvi(GL_POINT_SPRITE, GL_COORD_REPLACE, GL_TRUE);
      p_glClear(GL_COLOR_BUFFER_BIT);
      fit_attribs();
      p_glBegin(GL_POINTS);
      p_glVertex2f(0, 0);
      p_glEnd();
      p_glFinish();
      p_glTexEnvi(GL_POINT_SPRITE, GL_COORD_REPLACE, GL_FALSE);
      snprintf(what, sizeof(what), "varyfit: sprite coordinate %u", k);
      for (unsigned c = 0; c < G21_CELLS; c++)
         check_cell(what, c, want);
   }
   p_glActiveTexture(GL_TEXTURE0);
   p_glDisable(GL_POINT_SPRITE);
   p_glPointSize(1);
   p_glUseProgram(0);
   return 1;
}


/* the mipmapped 3D texture case: level l's texels have red G21_MIP3_RED * l, and slice z of d the
 * green (2z + 1) / 2d */
#define G21_MIP3_RED    36
#define G21_MIP3_SIDE   16
#define G21_MIP3_TOL    4 /* a level of detail 1/10 off, with LINEAR between levels */

static int
mip3_side(int n, int l)
{
   return n >> l > 1 ? n >> l : 1;
}

/* what level l has at r (GL_REPEAT): its red and green */
static void
mip3_level(const int size[3], int l, float r, int linear, float out[2])
{
   const int d = mip3_side(size[2], l);
   const float p = (r - floorf(r)) * d - (linear ? 0.5f : 0.0f);
   const int z = (int)floorf(p), z0 = (z + d) % d, z1 = (z0 + 1) % d;
   const float w = linear ? p - z : 0.0f;

   out[0] = G21_MIP3_RED * l;
   out[1] = G21_FULL * ((1.0f - w) * (2 * z0 + 1) + w * (2 * z1 + 1)) / (2 * d);
}

static int
case_tex3dmip(void)
{
   static const struct {
      const char *name;
      int size[3];
      GLint min, mag;
      float lod, r; /* of level 0's texels, before the bias */
      float bias;
      int base, generated;
   } t[] = {
#define CUBE {G21_MIP3_SIDE, G21_MIP3_SIDE, G21_MIP3_SIDE}
#define UNEVEN {12, 10, 7}
      {"nearest, level 0", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, -0.5f, 0.3f},
      {"nearest, 0.75", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, 0.75f, 0.3f},
      {"nearest, 1.25", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, 1.25f, 0.3f},
      {"nearest, 2", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, 2.0f, 0.3f},
      {"nearest, 3", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, 3.0f, 0.3f},
      {"nearest, past the last", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, 5.5f, 0.3f},
      {"linear, 1", CUBE, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR, 1.0f, 0.3f},
      {"linear, r at 0", CUBE, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR, 2.0f, 0.0f},
      {"linear, between 1 and 2", CUBE, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, 1.5f, 0.3f},
      {"linear, 2.25", CUBE, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, 2.25f, 0.7f},
      {"nearest between levels, 1.5", CUBE, GL_NEAREST_MIPMAP_LINEAR, GL_NEAREST, 1.5f, 0.3f},
      {"magnified LINEAR, else nearest: 0.25", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR, 0.25f, 0.3f},
      {"magnified LINEAR, else nearest: 1", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR, 1.0f, 0.3f},
      {"magnified nearest, else LINEAR: -1", CUBE, GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST, -1.0f, 0.3f},
      {"magnified nearest, else LINEAR: 1.5", CUBE, GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST, 1.5f, 0.3f},
      {"no mipmap, magnified LINEAR: -1", CUBE, GL_NEAREST, GL_LINEAR, -1.0f, 0.3f},
      {"no mipmap, minified nearest: 1", CUBE, GL_NEAREST, GL_LINEAR, 1.0f, 0.3f},
      {"a bias of 1", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, 1.0f, 0.3f, 1.0f},
      {"a base level of 1", CUBE, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, 2.0f, 0.3f, 0.0f, 1},
      {"a base level of 2, no mipmap", CUBE, GL_NEAREST, GL_NEAREST, 0.0f, 0.3f, 0.0f, 2},
      {"12 x 10 x 7, level 1", UNEVEN, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, 1.0f, 0.5f},
      {"12 x 10 x 7, linear, 1.5", UNEVEN, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, 1.5f, 0.4f},
      {"generated, 2", CUBE, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR, 2.0f, 0.5f, 0.0f, 0, 1},
   };
   static unsigned char texel[G21_MIP3_SIDE * G21_MIP3_SIDE * G21_MIP3_SIDE][G21_CHANNELS];
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   GLuint p = program("#version 120\n"
                      "varying vec2 uv;\n"
                      "uniform sampler3D t;\n"
                      "uniform float scale, r, bias;\n"
                      "void main() { gl_FragColor = texture3D(t, vec3(uv * scale, r), bias); }\n");

   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "t"), 0);
   p_glClearColor(0, 0, 1, 1);
   for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
      const int *n = t[i].size;
      const int linear_min = t[i].min == GL_LINEAR || t[i].min == GL_LINEAR_MIPMAP_NEAREST ||
                             t[i].min == GL_LINEAR_MIPMAP_LINEAR;
      const int mips = t[i].min != GL_NEAREST && t[i].min != GL_LINEAR;
      const int between = t[i].min == GL_LINEAR_MIPMAP_LINEAR || t[i].min == GL_NEAREST_MIPMAP_LINEAR;
      const int longest = n[0] > n[2] ? n[0] : n[2];
      int levels = 1, wrong = 0, first[2] = {0, 0};
      GLuint tex;

      while (longest >> levels)
         levels++;
      p_glGenTextures(1, &tex);
      p_glBindTexture(GL_TEXTURE_3D, tex);
      p_glTexParameteri(GL_TEXTURE_3D, GL_GENERATE_MIPMAP, t[i].generated);
      for (int l = 0; l < (t[i].generated ? 1 : levels); l++) {
         const int w = mip3_side(n[0], l), h = mip3_side(n[1], l), d = mip3_side(n[2], l);

         for (int k = 0; k < w * h * d; k++) {
            float c[2];

            mip3_level(n, l, (k / (w * h) + 0.5f) / d, 0, c);
            texel[k][0] = (unsigned char)c[0];
            texel[k][1] = (unsigned char)(c[1] + 0.5f);
            texel[k][2] = 0;
            texel[k][3] = G21_FULL;
         }
         p_glTexImage3D(GL_TEXTURE_3D, l, GL_RGBA, w, h, d, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
      }
      p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, t[i].min);
      p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, t[i].mag);
      p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_BASE_LEVEL, t[i].base);

      /* the wider side gives the level of detail, from the base level's texels */
      const float lod = t[i].lod - t[i].base + t[i].bias;
      const float c = t[i].mag == GL_LINEAR && mips && !linear_min ? 0.5f : 0.0f;
      const int magnified = lod <= c, linear = magnified ? t[i].mag == GL_LINEAR : linear_min;
      const float top = levels - 1 - t[i].base;
      const float at = magnified || !mips ? 0.0f : lod < 0.0f ? 0.0f : lod > top ? top : lod;
      const int l0 = t[i].base + (int)(between ? floorf(at) : floorf(at + 0.5f));
      const int l1 = l0 + 1 < levels ? l0 + 1 : l0;
      const float w = between ? at - floorf(at) : 0.0f;
      float a[2], b[2];
      int want[2];

      mip3_level(n, l0, t[i].r, linear, a);
      mip3_level(n, l1, t[i].r, linear, b);
      for (int k = 0; k < 2; k++)
         want[k] = (int)(a[k] * (1.0f - w) + b[k] * w + 0.5f);
      if (t[i].generated)
         want[0] = 0; /* (all made from level 0) */
      p_glUniform1f(p_glGetUniformLocation(p, "scale"), G21_SIZE_PX * exp2f(t[i].lod) / n[0]);
      p_glUniform1f(p_glGetUniformLocation(p, "r"), t[i].r);
      p_glUniform1f(p_glGetUniformLocation(p, "bias"), t[i].bias);
      p_glClear(GL_COLOR_BUFFER_BIT);
      draw_full();
      p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (int k = 0; k < G21_SIZE_PX * G21_SIZE_PX; k++) {
         const unsigned char *q = px + k * G21_CHANNELS;

         if (abs(q[0] - want[0]) > G21_MIP3_TOL || abs(q[1] - want[1]) > G21_MIP3_TOL || q[2]) {
            if (!wrong++) {
               first[0] = q[0];
               first[1] = q[1];
            }
         }
      }
      printf("tex3dmip %s: ", t[i].name);
      if (wrong)
         printf("WRONG in %d pixels, the first %d, %d, not %d, %d\n", wrong, first[0], first[1], want[0],
                want[1]);
      else
         printf("%d, %d\n", want[0], want[1]);
      bad_cells += wrong != 0;
      p_glDeleteTextures(1, &tex);
   }
   p_glUseProgram(0);
   return 1;
#undef CUBE
#undef UNEVEN
}

/* fixed function, a user clip plane: x >= 0 keeps the right two cells of a full quad */
static int
case_clipplane(void)
{
   static const GLdouble plane[4] = {1, 0, 0, 0};
   static const unsigned char green[3] = {0, G21_FULL, 0}, red[3] = {G21_FULL, 0, 0};

   p_glClearColor(1, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glClipPlane(GL_CLIP_PLANE0, plane);
   p_glEnable(GL_CLIP_PLANE0);
   p_glColor3f(0, 1, 0);
   p_glBegin(GL_QUADS);
   p_glVertex2f(-1, -1);
   p_glVertex2f(1, -1);
   p_glVertex2f(1, 1);
   p_glVertex2f(-1, 1);
   p_glEnd();
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("clipplane", k, k >= G21_CELLS / 2 ? green : red);
   return 1;
}

/* one point of G21_POINT_PX at the target's center, colored (s, t, 0) from gl_PointCoord or from
 * a replaced gl_TexCoord[0]; t is 0 at the point's top edge (GL_UPPER_LEFT), in the window and
 * in a framebuffer object (whose rows gallium holds the other way up) */
static void
check_point(const char *what)
{
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   const int lo = (G21_SIZE_PX - G21_POINT_PX) / 2;
   unsigned wrong = 0;
   int bad[4] = {0};

   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (int y = 0; y < G21_SIZE_PX; y++) {
      for (int x = 0; x < G21_SIZE_PX; x++) {
         const unsigned char *p = px + (y * G21_SIZE_PX + x) * G21_CHANNELS;
         int in = x >= lo && x < lo + G21_POINT_PX && y >= lo && y < lo + G21_POINT_PX;
         int s = in ? (int)lrintf((x - lo + 0.5f) / G21_POINT_PX * G21_FULL) : 0;
         int t = in ? (int)lrintf((1.0f - (y - lo + 0.5f) / G21_POINT_PX) * G21_FULL) : 0;

         if ((abs(p[0] - s) > G21_TOL || abs(p[1] - t) > G21_TOL) && !wrong++) {
            bad[0] = x;
            bad[1] = y;
            bad[2] = p[0] | p[1] << 8;
            bad[3] = s | t << 8;
         }
      }
   }
   if (wrong) {
      printf("%s: %u pixels wrong, first (%d, %d) 0x%04x, want 0x%04x (t, s)\n", what, wrong,
             bad[0], bad[1], bad[2], bad[3]);
      bad_cells++;
   }
}

static int
case_pointcoord(void)
{
   static const char *vs = "#version 120\n"
                           "void main() { gl_Position = gl_Vertex; gl_TexCoord[0] = vec4(0.25); }\n";
   static const char *fs[2] = {
      "#version 120\n"
      "void main() { gl_FragColor = vec4(gl_PointCoord, 0.0, 1.0); }\n",
      "#version 120\n"
      "void main() { gl_FragColor = vec4(gl_TexCoord[0].st, 0.0, 1.0); }\n"};
   static const char *name[2][2] = {{"pointcoord", "coord_replace"},
                                    {"pointcoord.fbo", "coord_replace.fbo"}};
   GLuint fbo, t;

   p_glGenTextures(1, &t);
   p_glBindTexture(GL_TEXTURE_2D, t);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, G21_SIZE_PX, G21_SIZE_PX, 0, GL_RGBA,
                  GL_UNSIGNED_BYTE, NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glGenFramebuffers(1, &fbo);
   p_glPointSize(G21_POINT_PX);
   p_glEnable(GL_POINT_SPRITE);
   p_glTexEnvi(GL_POINT_SPRITE, GL_COORD_REPLACE, GL_TRUE);
   p_glClearColor(0, 0, 0, 1);
   for (unsigned f = 0; f < 2; f++) {
      if (f) {
         p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
         p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
         if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            printf("framebuffer incomplete\n");
            return 0;
         }
      }
      for (unsigned k = 0; k < 2; k++) {
         GLuint p = p_glCreateProgram();

         p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
         p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs[k]));
         p_glLinkProgram(p);
         p_glUseProgram(p);
         p_glClear(GL_COLOR_BUFFER_BIT);
         p_glBegin(GL_POINTS);
         p_glVertex2f(0, 0);
         p_glEnd();
         p_glFinish();
         check_point(name[f][k]);
      }
   }
   return 1;
}

/* whether a pixel within G21_PM_NEAR_PX of (x, y) was drawn (the clear is black) */
static int
drawn_near(const unsigned char *px, int x, int y)
{
   for (int j = y - G21_PM_NEAR_PX; j <= y + G21_PM_NEAR_PX; j++)
      for (int i = x - G21_PM_NEAR_PX; i <= x + G21_PM_NEAR_PX; i++)
         if (i >= 0 && j >= 0 && i < G21_SIZE_PX && j < G21_SIZE_PX &&
             px[(j * G21_SIZE_PX + i) * G21_CHANNELS + 1] > G21_FULL / 2)
            return 1;
   return 0;
}

/* fixed function, glLogicOp: a quad a cell, every op in turn, its color's bytes G21_LOP_SRC over a
 * clear to G21_LOP_DST; GL_CLEAR to GL_SET are 0x1500 to 0x150f, in the order GL's table 4.2 lists
 * them, so the wanted bits are worked out from the table. Then GL_XOR with green masked off. */
static int
case_logicop(void)
{
   /* GL's result for (source, destination) bits 00, 01, 10, 11, from GL_CLEAR on, as bits 0 to 3 */
   static const unsigned char table[G21_LOP_OPS] = {0x0, 0x8, 0x4, 0xc, 0x2, 0xa, 0x6, 0xe,
                                                    0x1, 0x9, 0x5, 0xd, 0x3, 0xb, 0x7, 0xf};
   static const unsigned char src[3] = {0xcc, 0xf0, 0x33}, dst[3] = {0xaa, 0x3c, 0x0f};

   p_glEnable(GL_COLOR_LOGIC_OP);
   p_glClearColor((float)dst[0] / G21_FULL, (float)dst[1] / G21_FULL, (float)dst[2] / G21_FULL, 1);
   p_glColor3f((float)src[0] / G21_FULL, (float)src[1] / G21_FULL, (float)src[2] / G21_FULL);
   for (unsigned op = 0; op <= G21_LOP_OPS; op += G21_CELLS) {
      const int masked = op == G21_LOP_OPS;

      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glColorMask(1, !masked, 1, 1);
      for (unsigned k = 0; k < G21_CELLS; k++) {
         p_glLogicOp(masked ? GL_XOR : GL_CLEAR + op + k);
         facing_quad(k, 1);
      }
      p_glColorMask(1, 1, 1, 1);
      p_glFinish();
      for (unsigned k = 0; k < G21_CELLS; k++) {
         const unsigned char f = table[masked ? GL_XOR - GL_CLEAR : op + k];
         unsigned char want[3] = {0, 0, 0};
         char what[32];

         for (unsigned c = 0; c < 3; c++)
            for (unsigned bit = 0; bit < 8; bit++)
               want[c] |= (f >> ((src[c] >> bit & 1) << 1 | (dst[c] >> bit & 1)) & 1) << bit;
         if (masked)
            want[1] = dst[1];
         snprintf(what, sizeof(what), masked ? "logicop masked" : "logicop 0x%x", GL_CLEAR + op + k);
         check_cell(what, k, want);
      }
   }
   return 1;
}

/* fixed function, a 4x4 red texture with a green border, a cell each: all outside it (NEAREST),
 * all outside it (LINEAR), inside it (LINEAR), and on its left edge (LINEAR), where half of each
 * texel is the border */
static int
case_border(void)
{
   static const struct {
      GLint filter;
      float s0, s1;
      unsigned char want[3];
   } t[G21_CELLS] = {
      {GL_NEAREST, -0.9f, -0.5f, {0, G21_FULL, 0}},
      {GL_LINEAR, 1.5f, 1.9f, {0, G21_FULL, 0}},
      {GL_LINEAR, 0.3f, 0.7f, {G21_FULL, 0, 0}},
      {GL_LINEAR, 0.0f, 0.0f, {G21_FULL / 2, G21_FULL / 2, 0}},
   };
   static const GLfloat green[4] = {0, 1, 0, 1};
   unsigned char texel[G21_BORDER_TEX * G21_BORDER_TEX][G21_CHANNELS];
   GLuint tex;

   for (unsigned i = 0; i < G21_BORDER_TEX * G21_BORDER_TEX; i++) {
      texel[i][0] = texel[i][3] = G21_FULL;
      texel[i][1] = texel[i][2] = 0;
   }
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, G21_BORDER_TEX, G21_BORDER_TEX, 0, GL_RGBA,
                  GL_UNSIGNED_BYTE, texel);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
   p_glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, green);
   p_glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
   p_glEnable(GL_TEXTURE_2D);
   p_glClearColor(0, 0, 1, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, t[k].filter);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, t[k].filter);
      p_glBegin(GL_QUADS);
      p_glTexCoord2f(t[k].s0, 0.5f);
      p_glVertex2f(cell_x(k, 0), -1);
      p_glTexCoord2f(t[k].s1, 0.5f);
      p_glVertex2f(cell_x(k, 1), -1);
      p_glTexCoord2f(t[k].s1, 0.5f);
      p_glVertex2f(cell_x(k, 1), 1);
      p_glTexCoord2f(t[k].s0, 0.5f);
      p_glVertex2f(cell_x(k, 0), 1);
      p_glEnd();
   }
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell("border", k, t[k].want);
   return 1;
}

/* fixed function, glPolygonMode: a quad as lines, a two-triangle strip as lines, a quad as points
 * and a filled one, a cell each, G21_PM_INSET_PX inside it */
static int
case_polymode(void)
{
   static const struct {
      const char *what;
      GLenum mode, prim;
      int sides, middle, corners;
   } t[G21_CELLS] = {
      {"line quad", GL_LINE, GL_QUADS, 1, 0, 1},
      {"line strip", GL_LINE, GL_TRIANGLE_STRIP, 1, 1, 1},
      {"point quad", GL_POINT, GL_QUADS, 0, 0, 1},
      {"filled quad", GL_FILL, GL_QUADS, 1, 1, 1},
   };
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   const int y0 = G21_PM_INSET_PX, y1 = G21_SIZE_PX - G21_PM_INSET_PX;
   const float ny0 = -1.0f + 2.0f * (float)y0 / G21_SIZE_PX, ny1 = -ny0;

   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glColor3f(0, 1, 0);
   p_glPointSize(G21_PM_POINT_PX);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const float inset = 2.0f * (float)G21_PM_INSET_PX / G21_SIZE_PX;
      const float x0 = cell_x(k, 0) + inset, x1 = cell_x(k, 1) - inset;
      const int strip = t[k].prim == GL_TRIANGLE_STRIP;

      p_glPolygonMode(GL_FRONT_AND_BACK, t[k].mode);
      p_glBegin(t[k].prim);
      p_glVertex2f(x0, ny0);
      p_glVertex2f(x1, ny0);
      p_glVertex2f(strip ? x0 : x1, ny1);
      p_glVertex2f(strip ? x1 : x0, ny1);
      p_glEnd();
   }
   p_glFinish();
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const int x0 = (int)(k * G21_CELL_PX) + G21_PM_INSET_PX;
      const int x1 = (int)((k + 1) * G21_CELL_PX) - G21_PM_INSET_PX;
      const int xm = (x0 + x1) / 2, ym = (y0 + y1) / 2, yq = (y0 + ym) / 2;
      /* (the sides away from the corners and from the strip's diagonal) */
      const int sides = drawn_near(px, x0, yq) + drawn_near(px, x1, ym + ym - yq);
      const int corners = drawn_near(px, x0, y0) + drawn_near(px, x1, y0) +
                          drawn_near(px, x0, y1) + drawn_near(px, x1, y1);
      const int center = (ym * G21_SIZE_PX + xm) * G21_CHANNELS + 1;
      int middle = 0;

      /* the middle column and those beside it, the height of the cell but its ends */
      for (int y = y0 + G21_PM_INSET_PX; y < y1 - G21_PM_INSET_PX; y++)
         middle += px[(y * G21_SIZE_PX + xm) * G21_CHANNELS + 1] > G21_FULL / 2;
      if (sides != 2 * t[k].sides || corners != 4 * t[k].corners || !!middle != t[k].middle) {
         printf("polymode %s: %d of 2 sides, %d of 4 corners, %d middle pixels (center %u)\n",
                t[k].what, sides, corners, middle, px[center]);
         bad_cells++;
      }
   }
   return 1;
}

/* a rectangle in pixels of an n x n target, at window depth d */
static void
ms_rect(unsigned n, float x0, float y0, float x1, float y1, float d)
{
   const float s = 2.0f / n, z = 2.0f * d - 1.0f;

   p_glBegin(GL_QUADS);
   p_glVertex3f(x0 * s - 1.0f, y0 * s - 1.0f, z);
   p_glVertex3f(x1 * s - 1.0f, y0 * s - 1.0f, z);
   p_glVertex3f(x1 * s - 1.0f, y1 * s - 1.0f, z);
   p_glVertex3f(x0 * s - 1.0f, y1 * s - 1.0f, z);
   p_glEnd();
}

/* the 4x framebuffer fbo[0] resolved into fbo[1] and read */
static void
ms_read(const GLuint fbo[2], unsigned n, unsigned char *px)
{
   p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[0]);
   p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[1]);
   p_glBlitFramebuffer(0, 0, n, n, 0, 0, n, n, GL_COLOR_BUFFER_BIT, GL_NEAREST);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo[1]);
   p_glReadPixels(0, 0, n, n, GL_RGBA, GL_UNSIGNED_BYTE, px);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
}

static void
ms_color(unsigned i, unsigned j, unsigned char c[3])
{
   c[0] = i * G21_FULL / (G21_MS_CELLS - 1);
   c[1] = j * G21_FULL / (G21_MS_CELLS - 1);
   c[2] = (i + j) % G21_MS_LEVELS * G21_FULL / (G21_MS_LEVELS - 1);
}

static void
ms_check(const char *what, unsigned got, unsigned want)
{
   printf("msaa %s: %u, want %u\n", what, got, want);
   if (abs((int)got - (int)want) > G21_MS_TOL)
      bad_cells++;
}

/* the time of a frame, waited for, in microseconds: G21_VC_DRAWS full draws with depth into an n x n
 * buffer of that many samples (0: one), or a negative number without one */
static double
mscost_us(unsigned n, unsigned samples)
{
   struct timespec a, b;
   GLuint fbo, rb[2];
   double us = -1.0;

   p_glGenFramebuffers(1, &fbo);
   p_glGenRenderbuffers(2, rb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
   p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, n, n);
   p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
   p_glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
   p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, n, n);
   p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
      p_glViewport(0, 0, n, n);
      for (unsigned f = 0; f < G21_VC_WARMUP + G21_VC_FRAMES; f++) {
         if (f == G21_VC_WARMUP) {
            p_glFinish();
            clock_gettime(CLOCK_MONOTONIC, &a);
         }
         p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
         for (unsigned d = 0; d < G21_VC_DRAWS; d++) {
            p_glColor3f(d & 1, 1, 0);
            ms_rect(n, 0, 0, n, n, 0.9f - 0.1f * d);
         }
         p_glFinish();
      }
      clock_gettime(CLOCK_MONOTONIC, &b);
      us = ((b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) * 1e-3) / G21_VC_FRAMES;
   }
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glDeleteRenderbuffers(2, rb);
   p_glDeleteFramebuffers(1, &fbo);
   return us;
}

static int
case_mscost(void)
{
   static const unsigned size[] = {64, 256, 1024};

   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   for (unsigned i = 0; i < sizeof(size) / sizeof(size[0]); i++) {
      const double one = mscost_us(size[i], 0), four = mscost_us(size[i], G21_MS_SAMPLES);

      printf("MSCOST %u x %u: 1x %.1f us, 4x %.1f us\n", size[i], size[i], one, four);
   }
   p_glDisable(GL_DEPTH_TEST);
   return 1;
}

static int
case_msaa(unsigned n)
{
   unsigned char *px = malloc((size_t)n * n * G21_CHANNELS);
   const unsigned cell = n / G21_MS_CELLS;
   unsigned wrong = 0;
   GLuint fbo[2], rb[3];
   GLint max = 0, got = 0;

   if (!px)
      return 0;
   p_glGetIntegerv(GL_MAX_SAMPLES, &max);
   p_glGenFramebuffers(2, fbo);
   p_glGenRenderbuffers(3, rb);
   for (unsigned i = 0; i < 2; i++) {
      p_glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
      p_glBindRenderbuffer(GL_RENDERBUFFER, rb[i]);
      p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, i ? 0 : G21_MS_SAMPLES, GL_RGBA8, n, n);
      p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[i]);
   }
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
   p_glBindRenderbuffer(GL_RENDERBUFFER, rb[2]);
   p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, G21_MS_SAMPLES, GL_DEPTH24_STENCIL8, n, n);
   p_glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &got);
   p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[2]);
   printf("msaa %u x %u: GL_MAX_SAMPLES %d, the buffer's samples %d\n", n, n, max, got);
   if (got != G21_MS_SAMPLES ||
       p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("no complete 4x framebuffer\n");
      free(px);
      return 0;
   }
   p_glViewport(0, 0, n, n);

   /* every tile in its place: a checker */
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
   for (unsigned j = 0; j < G21_MS_CELLS; j++)
      for (unsigned i = 0; i < G21_MS_CELLS; i++) {
         unsigned char c[3];

         ms_color(i, j, c);
         p_glColor3f(c[0] / (float)G21_FULL, c[1] / (float)G21_FULL, c[2] / (float)G21_FULL);
         ms_rect(n, i * cell, j * cell, (i + 1) * cell, (j + 1) * cell, 0.5f);
      }
   ms_read(fbo, n, px);
   for (unsigned y = 0; y < n; y++)
      for (unsigned x = 0; x < n; x++) {
         const unsigned char *p = px + (y * n + x) * G21_CHANNELS;
         unsigned char c[3];

         ms_color(x / cell, y / cell, c);
         for (unsigned k = 0; k < 3; k++)
            if (abs((int)p[k] - (int)c[k]) > G21_TOL) {
               if (!wrong++)
                  printf("msaa checker: first wrong pixel %u, %u: %u %u %u, want %u %u %u\n", x, y,
                         p[0], p[1], p[2], c[0], c[1], c[2]);
               break;
            }
      }
   printf("msaa checker: %u of %u pixels wrong\n", wrong, n * n);
   bad_cells += wrong != 0;

   /* an edge q quarters into a pixel leaves 4 - q of its samples covered, on each axis */
   for (unsigned axis = 0; axis < 2; axis++)
      for (unsigned q = 0; q < G21_MS_SAMPLES; q++) {
         const float e = G21_MS_EDGE_PX + q / (float)G21_MS_SAMPLES;
         const unsigned x = axis ? n / 2 : G21_MS_EDGE_PX, y = axis ? G21_MS_EDGE_PX : n / 2;
         char what[32];

         p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
         p_glColor3f(1, 1, 1);
         ms_rect(n, axis ? 0 : e, axis ? e : 0, n, n, 0.5f);
         ms_read(fbo, n, px);
         snprintf(what, sizeof(what), "edge %c + %u/4", axis ? 'y' : 'x', q);
         ms_check(what, px[(y * n + x) * G21_CHANNELS], (G21_MS_SAMPLES - q) * G21_FULL / G21_MS_SAMPLES);
      }

   /* depth kept: near red in the left half, read (which ends the render), then far green over all */
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
   p_glColor3f(1, 0, 0);
   ms_rect(n, 0, 0, n / 2, n, 0.25f);
   ms_read(fbo, n, px);
   p_glColor3f(0, 1, 0);
   ms_rect(n, 0, 0, n, n, 0.75f);
   ms_read(fbo, n, px);
   p_glDisable(GL_DEPTH_TEST);
   wrong = 0;
   for (unsigned y = 0; y < n; y++)
      for (unsigned x = 0; x < n; x++)
         wrong += (px[(y * n + x) * G21_CHANNELS + (x >= n / 2)] != G21_FULL);
   printf("msaa depth over two renders: %u of %u pixels wrong\n", wrong, n * n);
   bad_cells += wrong != 0;
   free(px);
   return 1;
}

/* an NPOT chain: 63 x 57 (levels 31 x 28, 15 x 14, 7 x 7, ...) */
#define NPOTMIP_W          63u
#define NPOTMIP_H          57u
#define NPOTMIP_LEVEL_STEP 40u /* blue, a level */

/* npotseam: LINEAR and NEAREST reads of the same NPOT chain across the wrap, along s and along t, with
 * every mip filter, pair of filters and level, against the filter worked out here. The end texels are
 * the darkest and the brightest, so a tap that is not wrapped shows. SGX_LEVEL_READS=1 has
 * the mipmaps read a level at a time. OpenGL ES 2.0 has no lookup with a LOD here, so a uniform bias picks it */
#define NPOTSEAM_TEXELS     3.0f  /* the coordinates' span, the wrap in its middle */
#define NPOTSEAM_TOLERANCE  7.0f  /* of 255: the sampler's weights are in 64ths */
#define NPOTSEAM_EDGE       0.06f /* of a texel: a NEAREST read this near a texel's edge is not judged */
#define NPOTSEAM_MAG_LOD    (-1.0f)
#define NPOTSEAM_MIN0_LOD   0.75f /* past both magnification limits: level 0's and 1's share, or level 1 */
#define NPOTSEAM_LEVEL_MAX  5u
#define NPOTSEAM_SIZE(n, l) ((n) >> (l) ? (n) >> (l) : 1u)

static float
npotseam_value(unsigned i, unsigned n)
{
   return n > 1 ? (float)(i * G21_FULL / (n - 1)) : 0.0f;
}

/* texel position c (in periods) of an axis of n texels, REPEAT */
static float
npotseam_read(float c, unsigned n, int linear, int *near_edge)
{
   const float p = (c - floorf(c)) * n;

   if (!linear) {
      const float part = p - floorf(p);

      *near_edge |= n > 1 && (part < NPOTSEAM_EDGE || part > 1.0f - NPOTSEAM_EDGE);
      return npotseam_value((unsigned)p % n, n);
   }
   const int k = (int)floorf(p - 0.5f);
   const float w = p - 0.5f - k;

   return npotseam_value((k + (int)n) % (int)n, n) * (1.0f - w) + npotseam_value((k + 1) % (int)n, n) * w;
}

static int
case_npotseam(void)
{
   static const char *vs = "attribute vec2 pos;\n"
                           "uniform vec4 span;\n" /* s and t at x = 0, and their growth to x = 1 */
                           "varying highp vec2 uv;\n"
                           "void main() { uv = span.xy + span.zw * (pos.x * 0.5 + 0.5); "
                           "gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static const char *fs = "precision highp float;\n"
                           "uniform highp sampler2D s;\n"
                           "uniform float bias;\n"
                           "varying highp vec2 uv;\n"
                           "void main() { gl_FragColor = texture2D(s, uv, bias); }\n";
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   static const char *const mip_names[] = {"no mipmap", "nearest mip", "linear mip"};
   static const GLenum mins[3][2] = {{GL_NEAREST, GL_LINEAR},
                                     {GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST},
                                     {GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR}};
   static const float lods[] = {NPOTSEAM_MAG_LOD, NPOTSEAM_MIN0_LOD, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f};
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   unsigned char *texels = malloc(NPOTMIP_W * NPOTMIP_H * G21_CHANNELS);
   GLuint p = p_glCreateProgram(), tex;
   GLint ok = 0;

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok || !texels) {
      printf("npotseam: link failed\n");
      return 0;
   }
   p_glUseProgram(p);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   for (unsigned l = 0; l <= NPOTSEAM_LEVEL_MAX; l++) {
      const unsigned w = NPOTSEAM_SIZE(NPOTMIP_W, l), h = NPOTSEAM_SIZE(NPOTMIP_H, l);

      for (unsigned i = 0; i < w * h; i++) {
         unsigned char *c = texels + i * G21_CHANNELS;

         c[0] = (unsigned char)npotseam_value(i % w, w);
         c[1] = (unsigned char)npotseam_value(i / w, h);
         c[2] = l * NPOTMIP_LEVEL_STEP;
         c[3] = G21_FULL;
      }
      p_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
   }
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
   for (unsigned k = 0; k < 3 * 4; k++) {
      const unsigned mip = k / 4, min_linear = k & 1, mag_linear = k >> 1 & 1;

      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mins[mip][min_linear]);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag_linear ? GL_LINEAR : GL_NEAREST);
      for (unsigned i = 0; i < (mip ? sizeof(lods) / sizeof(lods[0]) : 2); i++) {
         const int linear = lods[i] > 0.0f ? min_linear : mag_linear;
         const float lod = mip && lods[i] > 0.0f ? lods[i] : 0.0f;
         const unsigned l0 = mip == 2 ? (unsigned)lod : (unsigned)(lod + 0.5f);
         const float part = mip == 2 ? lod - l0 : 0.0f;
         const unsigned l1 = part > 0.0f ? l0 + 1 : l0;

         for (unsigned axis = 0; axis < 2; axis++) {
            const unsigned size = axis ? NPOTMIP_H : NPOTMIP_W, other = axis ? NPOTMIP_W : NPOTMIP_H;
            const unsigned n0 = NPOTSEAM_SIZE(size, l0), n1 = NPOTSEAM_SIZE(size, l1);
            const float span = NPOTSEAM_TEXELS / n0, from = 1.0f - span / 2;
            const float still = 0.5f / NPOTSEAM_SIZE(other, l0);
            unsigned judged = 0, wrong = 0, last = 0, first_x = 0, first_got = 0;
            float first_want = 0.0f;

            p_glUniform4f(p_glGetUniformLocation(p, "span"), axis ? still : from, axis ? from : still,
                          axis ? 0.0f : span, axis ? span : 0.0f);
            /* (the coordinates' own LOD is that of their growth over a pixel) */
            p_glUniform1f(p_glGetUniformLocation(p, "bias"), lods[i] - log2f(span * size / G21_SIZE_PX));
            p_glClear(GL_COLOR_BUFFER_BIT);
            p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
            for (unsigned x = 0; x < G21_SIZE_PX; x++) {
               const unsigned char *c = px + (G21_SIZE_PX / 2 * G21_SIZE_PX + x) * G21_CHANNELS;
               const float at = from + span * (x + 0.5f) / G21_SIZE_PX;
               int near_edge = 0;
               const float a = npotseam_read(at, n0, linear, &near_edge);
               const float b = l1 != l0 ? npotseam_read(at, n1, linear, &near_edge) : a;
               const float want = a + (b - a) * part, level = (l0 + part) * NPOTMIP_LEVEL_STEP;
               const float pos = (at - floorf(at)) * n0;

               if (near_edge)
                  continue;
               judged++;
               if (fabsf(c[axis] - want) <= NPOTSEAM_TOLERANCE && fabsf(c[2] - level) <= NPOTSEAM_TOLERANCE)
                  continue;
               if (!wrong++) {
                  first_x = x;
                  first_got = c[axis];
                  first_want = want;
               }
               last += pos >= n0 - 0.5f;
            }
            printf("npotseam %s, min %s mag %s, lod %5.2f, %c: %u of %u wrong", mip_names[mip],
                   min_linear ? "linear" : "nearest", mag_linear ? "linear" : "nearest", lods[i],
                   axis ? 't' : 's', wrong, judged);
            if (wrong)
               printf(" (%u in the last half texel), first at %u: %u for %.0f", last, first_x, first_got,
                      first_want);
            printf("\n");
            bad_cells += wrong != 0;
         }
      }
   }
   free(texels);
   return 1;
}

/* npotkept, npotcycle, npotnew, npotrespec: the time of a frame that draws with a repeated NPOT mipmap,
 * whose address the program holds (sgx544_tex_level_reads): one texture kept, NPOTCOST_TEXTURES taken in
 * turn, one made anew and one given its images again each frame. With SGX_LEVEL_READS=1; without it the
 * sampler has the address; the compiles are in SGX_DEBUG=stats. npotfill: one texture kept, drawn over
 * NPOTCOST_FILL_PX squared, for what the longer program costs a pixel */
#define NPOTCOST_TEXTURES 8u
#define NPOTCOST_WARMUP   16u
#define NPOTCOST_FILL_PX  1024u /* npotfill's target, a side */
#define NPOTCOST_US       5e6 /* long enough for SGX_DEBUG=stats, printed every 2 s */

static void
npotcost_images(const unsigned char *texels)
{
   for (unsigned l = 0; l <= NPOTSEAM_LEVEL_MAX; l++)
      p_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, NPOTSEAM_SIZE(NPOTMIP_W, l), NPOTSEAM_SIZE(NPOTMIP_H, l), 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, texels);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

static int
case_npotcost(const char *which)
{
   static const char *vs = "attribute vec2 pos;\n"
                           "varying highp vec2 uv;\n"
                           "void main() { uv = pos * 2.0; gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static const char *fs = "precision highp float;\n"
                           "uniform highp sampler2D s;\n"
                           "varying highp vec2 uv;\n"
                           "void main() { gl_FragColor = texture2D(s, uv); }\n";
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   const int cycle = !strcmp(which, "npotcycle"), anew = !strcmp(which, "npotnew");
   const int respec = !strcmp(which, "npotrespec");
   const int fill = !strcmp(which, "npotfill");
   const unsigned n = cycle ? NPOTCOST_TEXTURES : 1;
   unsigned char *texels = malloc(NPOTMIP_W * NPOTMIP_H * G21_CHANNELS);
   GLuint p = p_glCreateProgram(), tex[NPOTCOST_TEXTURES];
   struct timespec a, b;
   double us = 0.0;
   unsigned f;
   GLint ok = 0;

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok || !texels) {
      printf("%s: link failed\n", which);
      free(texels);
      return 0;
   }
   memset(texels, G21_FULL / 2, NPOTMIP_W * NPOTMIP_H * G21_CHANNELS);
   p_glUseProgram(p);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   if (fill) {
      GLuint rt, fbo;

      p_glGenTextures(1, &rt);
      p_glBindTexture(GL_TEXTURE_2D, rt);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, NPOTCOST_FILL_PX, NPOTCOST_FILL_PX, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, NULL);
      p_glGenFramebuffers(1, &fbo);
      p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
      if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
         printf("%s: no framebuffer\n", which);
         free(texels);
         return 0;
      }
      p_glViewport(0, 0, NPOTCOST_FILL_PX, NPOTCOST_FILL_PX);
   }
   p_glGenTextures(n, tex);
   for (unsigned i = 0; i < n; i++) {
      p_glBindTexture(GL_TEXTURE_2D, tex[i]);
      npotcost_images(texels);
   }
   for (f = 0; us < NPOTCOST_US; f++) {
      if (f == NPOTCOST_WARMUP) {
         p_glFinish();
         clock_gettime(CLOCK_MONOTONIC, &a);
      }
      if (anew) {
         p_glDeleteTextures(1, tex);
         p_glGenTextures(1, tex);
      }
      p_glBindTexture(GL_TEXTURE_2D, tex[f % n]);
      if (anew || respec)
         npotcost_images(texels);
      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      p_glFinish();
      if (f < NPOTCOST_WARMUP)
         continue;
      clock_gettime(CLOCK_MONOTONIC, &b);
      us = (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) * 1e-3;
   }
   printf("NPOTCOST %s: %.1f us a frame, %u frames\n", which, us / (f - NPOTCOST_WARMUP), f - NPOTCOST_WARMUP);
   p_glDeleteTextures(n, tex);
   free(texels);
   return 1;
}


/* costtab and wrapcost: the time of a frame filling NPOTCOST_FILL_PX squared with one pixel program, for
 * what each ingredient of a pixel program costs on its own (sgx_lower_npot_wrap's in particular).
 * costtab: a 64 x 64 POT mipmap (REPEAT, so no program of the driver's own), magnified 4 times as
 * npotfill's is: one plain read (the PDS's), one dependent, one at an explicit LOD, one with a bias;
 * 2, 4 and 8 NEAREST reads and 8 LINEAR ones; 8 NEAREST ones at an explicit LOD; the LOD's arithmetic
 * beside a plain read; chains of 16 and 32 scalar steps (two instructions each); 16 vec4 temporaries live at once; a branch over
 * 4 reads never taken, taken on about one pixel in 50 (a thin column a texel), and always. wrapcost: a
 * plain read of an NPOT REPEAT texture as the driver draws it (SGX_NPOT_WRAP picks the program): one NPOT
 * axis without mipmaps (63 x 64), two (63 x 57), two with LINEAR_MIPMAP_LINEAR magnified (npotfill) and
 * minified about 3 texels a pixel, and NEAREST_MIPMAP_LINEAR. Each prints "COSTTAB NAME: MS ms a frame";
 * never fails */
#define COSTTAB_US       1.5e6 /* a case's time */
#define COSTTAB_WARMUP   8u
#define COSTTAB_POT      64u   /* costtab's texture, a side */
#define COSTTAB_POT_TOP  6u    /* its last level, 1 x 1 */
#define COSTTAB_MAG_UV   2.0f  /* the coordinates' reach, -it to it over the target: 4 periods magnified */
#define COSTTAB_MIN_UV   24.0f /* ... minified: 63 x 24 x 2 texels over 1024 pixels, about 3 a pixel */
#define COSTTAB_STEP     0.001f /* the uniform offsets between reads, of a period */
#define COSTTAB_LOD      0.25f /* the explicit LOD and the bias */
#define COSTTAB_RARE     0.98f /* the branch's test: the last 2 % of each texel column */

struct costtab_case {
   const char *name;
   const char *body; /* the pixel program's main, after the declarations below */
   GLenum min, mag;
};

static const char costtab_head[] = "#version 120\n"
                                   "#extension GL_ARB_shader_texture_lod : require\n"
                                   "uniform sampler2D s;\n"
                                   "uniform vec4 k;\n" /* the offset step, the LOD, the branch's limit */
                                   "varying vec2 uv;\n";

/* the time of a frame of program p over the bound target and texture, in ms */
static double
costtab_time(GLuint p)
{
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   struct timespec a, b;
   double us = 0.0;
   unsigned f;

   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   p_glUniform4f(p_glGetUniformLocation(p, "k"), COSTTAB_STEP, COSTTAB_LOD, COSTTAB_RARE, 0.0f);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   for (f = 0; us < COSTTAB_US; f++) {
      if (f == COSTTAB_WARMUP) {
         p_glFinish();
         clock_gettime(CLOCK_MONOTONIC, &a);
      }
      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      p_glFinish();
      if (f < COSTTAB_WARMUP)
         continue;
      clock_gettime(CLOCK_MONOTONIC, &b);
      us = (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) * 1e-3;
   }
   return us / (f - COSTTAB_WARMUP) * 1e-3;
}

/* a program of the vertex program below (its coordinates reach) and fs */
static GLuint
costtab_program(const char *fs, float reach)
{
   char vs[256];
   GLuint p = p_glCreateProgram();
   GLint ok = 0;

   snprintf(vs, sizeof(vs), "#version 120\nattribute vec2 pos;\nvarying vec2 uv;\n"
                            "void main() { uv = pos * %.1f; gl_Position = vec4(pos, 0.0, 1.0); }\n", reach);
   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   return ok ? p : 0;
}

/* the target, NPOTCOST_FILL_PX squared */
static int
costtab_target(const char *which)
{
   GLuint rt, fbo;

   p_glGenTextures(1, &rt);
   p_glBindTexture(GL_TEXTURE_2D, rt);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, NPOTCOST_FILL_PX, NPOTCOST_FILL_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   p_glGenFramebuffers(1, &fbo);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("%s: no framebuffer\n", which);
      return 0;
   }
   p_glViewport(0, 0, NPOTCOST_FILL_PX, NPOTCOST_FILL_PX);
   return 1;
}

/* a w x h texture with levels up to top (0: none), gray ramps, REPEAT */
static GLuint
costtab_texture(unsigned w, unsigned h, unsigned top)
{
   unsigned char *texels = malloc(w * h * G21_CHANNELS);
   GLuint tex;

   for (unsigned i = 0; texels && i < w * h * G21_CHANNELS; i++)
      texels[i] = (unsigned char)(i * 7u);
   p_glGenTextures(1, &tex);
   p_glActiveTexture(GL_TEXTURE0);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   for (unsigned l = 0; texels && l <= top; l++)
      p_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, NPOTSEAM_SIZE(w, l), NPOTSEAM_SIZE(h, l), 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, texels);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, top);
   free(texels);
   return tex;
}

static void
costtab_filters(GLenum min, GLenum mag)
{
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag);
}

#define COSTTAB_READS(n, filter)                                                                    \
   "vec4 c = vec4(0.0); for (int i = 1; i <= " #n "; i++) c += " filter "; gl_FragColor = c * (1.0 / " #n ".0);"
#define COSTTAB_STEPS(n) "for (int i = 0; i < " #n "; i++) a = fract(a * 1.37 + uv.x);"
#define COSTTAB_CHAIN(steps) "float a = texture2D(s, uv).x; " steps " gl_FragColor = vec4(a);"
#define COSTTAB_BRANCH(test)                                                                        \
   "vec4 c = texture2D(s, uv); if (" test ") { for (int i = 1; i <= 4; i++) "                       \
   "c += texture2D(s, uv + k.x * float(i)); } gl_FragColor = c;"

static int
case_costtab(void)
{
   static const struct costtab_case cases[] = {
      {"plain", "gl_FragColor = texture2D(s, uv);", GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"dep", "gl_FragColor = texture2D(s, uv + k.x);", GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"txl", "gl_FragColor = texture2DLod(s, uv, k.y);", GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"bias", "gl_FragColor = texture2D(s, uv, k.y);", GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"near2", COSTTAB_READS(2, "texture2D(s, uv + k.x * float(i))"), GL_NEAREST, GL_NEAREST},
      {"near4", COSTTAB_READS(4, "texture2D(s, uv + k.x * float(i))"), GL_NEAREST, GL_NEAREST},
      {"near8", COSTTAB_READS(8, "texture2D(s, uv + k.x * float(i))"), GL_NEAREST, GL_NEAREST},
      {"lin8", COSTTAB_READS(8, "texture2D(s, uv + k.x * float(i))"), GL_LINEAR, GL_LINEAR},
      {"txl8", COSTTAB_READS(8, "texture2DLod(s, uv + k.x * float(i), k.y)"), GL_NEAREST_MIPMAP_NEAREST,
       GL_NEAREST},
      {"lodmath",
       "vec2 x = dFdx(uv) * 64.0, y = dFdy(uv) * 64.0;"
       " float l = clamp(0.5 * log2(max(dot(x, x), dot(y, y))) + k.y, 0.0, 6.0);"
       " gl_FragColor = texture2D(s, uv) + vec4(l * 0.001);",
       GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"alu16", COSTTAB_CHAIN(COSTTAB_STEPS(16)), GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"alu32", COSTTAB_CHAIN(COSTTAB_STEPS(16) COSTTAB_STEPS(16)), GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"regs",
       "vec4 t[16]; for (int i = 0; i < 16; i++) t[i] = fract(uv.xyxy * (1.0 + float(i) * 0.37));"
       " vec4 c = texture2D(s, uv); for (int i = 0; i < 16; i++) c += t[i] * t[15 - i];"
       " gl_FragColor = c;",
       GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"brnever", COSTTAB_BRANCH("uv.x > 100.0"), GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"brrare", COSTTAB_BRANCH("fract(uv.x * 64.0) > k.z"), GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"bralways", COSTTAB_BRANCH("uv.x > -100.0"), GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
   };
   char fs[1024];

   if (!costtab_target("costtab"))
      return 0;
   costtab_texture(COSTTAB_POT, COSTTAB_POT, COSTTAB_POT_TOP);
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      snprintf(fs, sizeof(fs), "%svoid main() { %s }\n", costtab_head, cases[i].body);
      const GLuint p = costtab_program(fs, COSTTAB_MAG_UV);

      if (!p) {
         printf("COSTTAB %s: link failed\n", cases[i].name);
         continue;
      }
      costtab_filters(cases[i].min, cases[i].mag);
      printf("COSTTAB %s: %.2f ms a frame\n", cases[i].name, costtab_time(p));
      fflush(stdout);
   }
   return 1;
}

static int
case_wrapcost(void)
{
   static const struct {
      const char *name;
      unsigned w, h, top;
      float reach;
      GLenum min, mag;
   } cases[] = {
      {"wrap-s", NPOTMIP_W, COSTTAB_POT, 0, COSTTAB_MAG_UV, GL_LINEAR, GL_LINEAR},
      {"wrap-st", NPOTMIP_W, NPOTMIP_H, 0, COSTTAB_MAG_UV, GL_LINEAR, GL_LINEAR},
      {"wrap-st-mips", NPOTMIP_W, NPOTMIP_H, NPOTSEAM_LEVEL_MAX, COSTTAB_MAG_UV, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
      {"wrap-st-mips-min", NPOTMIP_W, NPOTMIP_H, NPOTSEAM_LEVEL_MAX, COSTTAB_MIN_UV, GL_LINEAR_MIPMAP_LINEAR,
       GL_LINEAR},
      {"wrap-st-nearlin-min", NPOTMIP_W, NPOTMIP_H, NPOTSEAM_LEVEL_MAX, COSTTAB_MIN_UV, GL_NEAREST_MIPMAP_LINEAR,
       GL_NEAREST},
      {"pot-mips-min", COSTTAB_POT, COSTTAB_POT, COSTTAB_POT_TOP, COSTTAB_MIN_UV, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR},
   };
   char fs[256];

   if (!costtab_target("wrapcost"))
      return 0;
   snprintf(fs, sizeof(fs), "%svoid main() { gl_FragColor = texture2D(s, uv); }\n", costtab_head);
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      const GLuint p = costtab_program(fs, cases[i].reach);
      GLuint tex;

      if (!p) {
         printf("COSTTAB %s: link failed\n", cases[i].name);
         continue;
      }
      tex = costtab_texture(cases[i].w, cases[i].h, cases[i].top);
      costtab_filters(cases[i].min, cases[i].mag);
      printf("COSTTAB %s: %.2f ms a frame\n", cases[i].name, costtab_time(p));
      fflush(stdout);
      p_glDeleteTextures(1, &tex);
   }
   return 1;
}
/* ------------------------------------------------------------------ the desktop texture targets */

/* one color a cell */
static const unsigned char cell_color[G21_CELLS][3] = {
   {G21_FULL, 0, 0}, {0, G21_FULL, 0}, {0, 0, G21_FULL}, {G21_FULL, G21_FULL, 0}};

static void
check_cell_colors(const char *what)
{
   p_glFinish();
   for (unsigned k = 0; k < G21_CELLS; k++)
      check_cell(what, k, cell_color[k]);
}

/* the four colors as n texels each */
static void
color_texels(unsigned char (*t)[G21_CHANNELS], unsigned n)
{
   for (unsigned i = 0; i < G21_CELLS * n; i++) {
      memcpy(t[i], cell_color[i / n], sizeof(cell_color[0]));
      t[i][3] = G21_FULL;
   }
}

/* A rectangle texture of 4 x 2 texels, the lower row black, read at its upper one: coordinates count
 * texels. From the fixed function and from GLSL; and a 1D texture the same two ways. */
static int
case_rect(int one_d)
{
   const GLenum target = one_d ? GL_TEXTURE_1D : GL_TEXTURE_RECTANGLE_ARB;
   const char *name = one_d ? "tex1d" : "rect";
   const float across = one_d ? 1.0f : G21_CELLS, up = G21_RECT_ROWS - 0.5f;
   unsigned char t[G21_RECT_ROWS * G21_CELLS][G21_CHANNELS] = {{0}};
   GLuint tex, p;
   char what[32];

   color_texels(one_d ? t : t + G21_CELLS, 1);
   p_glGenTextures(1, &tex);
   p_glBindTexture(target, tex);
   if (one_d)
      p_glTexImage1D(target, 0, GL_RGBA, G21_CELLS, 0, GL_RGBA, GL_UNSIGNED_BYTE, t);
   else
      p_glTexImage2D(target, 0, GL_RGBA, G21_CELLS, G21_RECT_ROWS, 0, GL_RGBA, GL_UNSIGNED_BYTE, t);
   p_glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
   p_glClearColor(1, 1, 1, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glEnable(target);
   p_glBegin(GL_QUADS);
   p_glTexCoord2f(0, up), p_glVertex2f(-1, -1);
   p_glTexCoord2f(across, up), p_glVertex2f(1, -1);
   p_glTexCoord2f(across, up), p_glVertex2f(1, 1);
   p_glTexCoord2f(0, up), p_glVertex2f(-1, 1);
   p_glEnd();
   p_glDisable(target);
   snprintf(what, sizeof(what), "%s, fixed function", name);
   check_cell_colors(what);
   p = program(one_d ? "#version 120\n"
                       "uniform sampler1D s;\n"
                       "varying vec2 uv;\n"
                       "void main() { gl_FragColor = texture1D(s, uv.x); }\n"
                     : "#version 120\n"
                       "#extension GL_ARB_texture_rectangle : require\n"
                       "uniform sampler2DRect s;\n"
                       "varying vec2 uv;\n"
                       "void main() { gl_FragColor = texture2DRect(s, vec2(uv.x * 4.0, 1.5)); }\n");
   if (!p)
      return 0;
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   draw_full();
   p_glUseProgram(0);
   snprintf(what, sizeof(what), "%s, GLSL", name);
   check_cell_colors(what);
   return 1;
}

/* a mipmapped image a level a color: level l is cell_color[l % 4] */
static void
level_images(GLenum target, unsigned size, unsigned levels)
{
   static unsigned char t[G21_GRAD_SIZE * G21_GRAD_SIZE][G21_CHANNELS];

   for (unsigned l = 0; l < levels; l++) {
      const unsigned s = size >> l;

      for (unsigned i = 0; i < s * s; i++) {
         memcpy(t[i], cell_color[l % G21_CELLS], sizeof(cell_color[0]));
         t[i][3] = G21_FULL;
      }
      p_glTexImage2D(target, l, GL_RGBA, s, s, 0, GL_RGBA, GL_UNSIGNED_BYTE, t);
   }
}

/* GL_ARB_shader_texture_lod's reads with gradients: cell k's gradient crosses 2^k texels a pixel, so
 * it shows level k: of a 2D texture along x and along y, and of a cube map's +X face. And a
 * rectangle texture's, whose gradient counts texels and which has one level. */
static int
case_grad(void)
{
   static const char *fs[] = {
      "#version 120\n#extension GL_ARB_shader_texture_lod : require\n"
      "uniform sampler2D s; uniform float g; varying vec2 uv;\n"
      "void main() { gl_FragColor = texture2DGradARB(s, uv, vec2(g, 0.0), vec2(0.0)); }\n",
      "#version 120\n#extension GL_ARB_shader_texture_lod : require\n"
      "uniform sampler2D s; uniform float g; varying vec2 uv;\n"
      "void main() { gl_FragColor = texture2DGradARB(s, uv, vec2(0.0), vec2(0.0, g)); }\n",
      /* (a face's coordinate is half of the direction's over its major axis) */
      "#version 120\n#extension GL_ARB_shader_texture_lod : require\n"
      "uniform samplerCube s; uniform float g; varying vec2 uv;\n"
      "void main() { gl_FragColor = textureCubeGradARB(s, vec3(1.0, uv.y * 0.5, 0.25),\n"
      "                                                vec3(0.0, 2.0 * g, 0.0), vec3(0.0)); }\n",
      "#version 120\n#extension GL_ARB_shader_texture_lod : require\n"
      "#extension GL_ARB_texture_rectangle : require\n"
      "uniform sampler2DRect s; uniform float g; varying vec2 uv;\n"
      "void main() { gl_FragColor = texture2DRectGradARB(s, vec2(uv.x * 4.0, 0.5), vec2(g, 0.0), vec2(0.0)); }\n"};
   static const char *name[] = {"grad 2D along x", "grad 2D along y", "grad cube", "grad rectangle"};
   static const GLenum target[] = {GL_TEXTURE_2D, GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP,
                                   GL_TEXTURE_RECTANGLE_ARB};
   unsigned char t[G21_CELLS][G21_CHANNELS];

   for (unsigned n = 0; n < sizeof(fs) / sizeof(fs[0]); n++) {
      const int rect = target[n] == GL_TEXTURE_RECTANGLE_ARB;
      GLuint p = program(fs[n]), tex;

      if (!p)
         return 0;
      p_glGenTextures(1, &tex);
      p_glBindTexture(target[n], tex);
      if (rect) {
         color_texels(t, 1);
         p_glTexImage2D(target[n], 0, GL_RGBA, G21_CELLS, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, t);
      } else if (target[n] == GL_TEXTURE_CUBE_MAP) {
         for (unsigned f = 0; f < G21_CUBE_FACES; f++)
            level_images(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, G21_GRAD_SIZE, G21_GRAD_LEVELS);
      } else {
         level_images(target[n], G21_GRAD_SIZE, G21_GRAD_LEVELS);
      }
      p_glTexParameteri(target[n], GL_TEXTURE_MIN_FILTER, rect ? GL_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
      p_glTexParameteri(target[n], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      p_glClearColor(1, 1, 1, 1);
      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glUseProgram(p);
      p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
      for (unsigned k = 0; k < G21_CELLS; k++) {
         p_glUniform1f(p_glGetUniformLocation(p, "g"),
                       (float)(1 << k) / (rect ? 1.0f : (float)G21_GRAD_SIZE));
         p_glViewport(k * G21_CELL_PX, 0, G21_CELL_PX, G21_SIZE_PX);
         if (rect) /* (a cell of the window, the whole of uv: one texel a cell needs the window) */
            p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
         draw_full();
      }
      p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
      p_glUseProgram(0);
      check_cell_colors(name[n]);
   }
   return 1;
}

/* GL_RGBA and GL_RGB 3D textures of the packed types, a type a cell, each one color */
static int
case_packed3d(void)
{
   static const struct {
      GLenum format, type;
      unsigned bytes, texel; /* the cell's color, alpha 1 */
   } t[G21_CELLS] = {{GL_RGBA, GL_UNSIGNED_INT_8_8_8_8, 4, 0xff0000ff},
                     {GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 2, 0x0f0f},
                     {GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2, 0x003f},
                     {GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2, 0xffe0}};
   unsigned char texels[G21_3D_SIZE * G21_3D_SIZE * G21_3D_SIZE * sizeof(unsigned)];
   GLuint tex[G21_CELLS];

   p_glGenTextures(G21_CELLS, tex);
   p_glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
   p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   p_glClearColor(1, 1, 1, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glEnable(GL_TEXTURE_3D);
   p_glTexCoord3f(0.375f, 0.375f, 0.375f);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      const unsigned short half = (unsigned short)t[k].texel;

      for (unsigned i = 0; i < G21_3D_SIZE * G21_3D_SIZE * G21_3D_SIZE; i++)
         memcpy(texels + i * t[k].bytes, t[k].bytes == 4 ? (const void *)&t[k].texel : &half, t[k].bytes);
      p_glBindTexture(GL_TEXTURE_3D, tex[k]);
      p_glTexImage3D(GL_TEXTURE_3D, 0, t[k].format, G21_3D_SIZE, G21_3D_SIZE, G21_3D_SIZE, 0, t[k].format,
                     t[k].type, texels);
      p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      facing_quad(k, 1);
   }
   p_glDisable(GL_TEXTURE_3D);
   check_cell_colors("packed3d");
   return 1;
}

/* ------------------------------------------------------------------ rendering into textures */

/* the bound framebuffer, size x size, all one color but for its lower left quarter in another: drawn,
 * not cleared alone. The quarter shows a row or a pitch gone wrong */
static void
paint_quarter(unsigned size, const unsigned char *rest, const unsigned char *quarter)
{
   p_glViewport(0, 0, size, size);
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   for (unsigned q = 0; q < 2; q++) {
      const unsigned char *c = q ? quarter : rest;
      const float to = q ? 0.0f : 1.0f;

      p_glColor3f(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f);
      p_glBegin(GL_QUADS);
      p_glVertex2f(-1, -1), p_glVertex2f(to, -1), p_glVertex2f(to, to), p_glVertex2f(-1, to);
      p_glEnd();
   }
}

/* what paint_quarter made, read back; at one texel the quarter's edge is on its center: not checked */
static void
check_quarter(const char *what, unsigned n, unsigned size, const unsigned char *rest,
              const unsigned char *quarter)
{
   static unsigned char px[G21_RT_SIZE * G21_RT_SIZE * G21_CHANNELS];
   unsigned wrong = 0;

   if (size < 2)
      return;
   p_glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < size * size; i++) {
      const unsigned char *want = i % size < size / 2 && i / size < size / 2 ? quarter : rest;

      for (unsigned c = 0; c < 3; c++)
         if (abs((int)px[i * G21_CHANNELS + c] - (int)want[c]) > G21_TOL) {
            wrong++;
            break;
         }
   }
   if (wrong) {
      printf("%s %u (%u x %u): %u pixels wrong\n", what, n, size, size, wrong);
      bad_cells++;
   }
}

/* Each level of a mipmapped texture rendered into, read back, and then sampled by minification: cell
 * k reads at one texel of level k a pixel. The levels past the fourth in a second picture. */
static int
case_rtmip(void)
{
   static const unsigned char black[3] = {0, 0, 0};
   GLuint tex, fbo;

   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   for (unsigned l = 0; l < G21_RT_LEVELS; l++)
      p_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, G21_RT_SIZE >> l, G21_RT_SIZE >> l, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glGenFramebuffers(1, &fbo);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   for (unsigned pass = 0; pass < 2; pass++) {
      /* first with a quarter in black, to look at the rows; then whole, to be sampled */
      for (unsigned l = 0; l < G21_RT_LEVELS; l++) {
         const unsigned char *c = cell_color[l % G21_CELLS];

         p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, l);
         if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            printf("rtmip: level %u is not a render target\n", l);
            return 0;
         }
         paint_quarter(G21_RT_SIZE >> l, c, pass ? c : black);
         if (!pass)
            check_quarter("rtmip level", l, G21_RT_SIZE >> l, c, black);
      }
   }
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   p_glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
   p_glEnable(GL_TEXTURE_2D);
   for (unsigned first = 0; first < G21_RT_LEVELS; first += G21_CELLS) {
      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glBegin(GL_QUADS);
      for (unsigned k = 0; k < G21_CELLS; k++) {
         const float texels = (float)(1u << (first + k)) / G21_RT_SIZE; /* a pixel, of the texture */

         p_glTexCoord2f(0, 0), p_glVertex2f(cell_x(k, 0), -1);
         p_glTexCoord2f(texels * G21_CELL_PX, 0), p_glVertex2f(cell_x(k, 1), -1);
         p_glTexCoord2f(texels * G21_CELL_PX, texels * G21_SIZE_PX), p_glVertex2f(cell_x(k, 1), 1);
         p_glTexCoord2f(0, texels * G21_SIZE_PX), p_glVertex2f(cell_x(k, 0), 1);
      }
      p_glEnd();
      p_glFinish();
      for (unsigned k = 0; k < G21_CELLS; k++) {
         const unsigned l = first + k < G21_RT_LEVELS ? first + k : G21_RT_LEVELS - 1;

         check_cell(first ? "rtmip sampled, levels 4 on" : "rtmip sampled", k, cell_color[l % G21_CELLS]);
      }
   }
   p_glDisable(GL_TEXTURE_2D);
   return 1;
}

/* Each face of a cube map rendered into, read back, and then sampled along its axis; without mipmaps,
 * and with them but a filter that uses level 0 alone. */
static int
case_rtcube(void)
{
   static const unsigned char black[3] = {0, 0, 0};
   static const float dir[G21_CUBE_FACES][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0},
                                                {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
   GLuint p = program("#version 120\n"
                      "uniform samplerCube s;\n"
                      "uniform vec4 dir;\n"
                      "void main() { gl_FragColor = textureCube(s, dir.xyz); }\n");
   GLuint tex[2], fbo;

   if (!p)
      return 0;
   p_glGenTextures(2, tex);
   p_glGenFramebuffers(1, &fbo);
   for (unsigned mips = 0; mips < 2; mips++) {
      p_glBindTexture(GL_TEXTURE_CUBE_MAP, tex[mips]);
      for (unsigned f = 0; f < G21_CUBE_FACES; f++)
         for (unsigned l = 0; l < (mips ? G21_RT_LEVELS : 1); l++)
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA, G21_RT_SIZE >> l,
                           G21_RT_SIZE >> l, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      for (unsigned f = 0; f < G21_CUBE_FACES; f++) {
         p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                  GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, tex[mips], 0);
         if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            printf("rtcube: face %u is not a render target\n", f);
            return 0;
         }
         /* (a face's middle, which is sampled, is the rest's corner) */
         paint_quarter(G21_RT_SIZE, cell_color[f % G21_CELLS], black);
         check_quarter(mips ? "rtcube mipmapped, face" : "rtcube face", f, G21_RT_SIZE,
                       cell_color[f % G21_CELLS], black);
         paint_quarter(G21_RT_SIZE, cell_color[f % G21_CELLS], cell_color[f % G21_CELLS]);
      }
      p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
      p_glUseProgram(p);
      p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
      for (unsigned first = 0; first < G21_CUBE_FACES; first += G21_CELLS) {
         for (unsigned k = 0; k < G21_CELLS && first + k < G21_CUBE_FACES; k++) {
            const float *d = dir[first + k];

            p_glUniform4f(p_glGetUniformLocation(p, "dir"), d[0], d[1], d[2], 0.0f);
            p_glViewport(k * G21_CELL_PX, 0, G21_CELL_PX, G21_SIZE_PX);
            draw_full();
         }
         for (unsigned k = 0; k < G21_CELLS && first + k < G21_CUBE_FACES; k++)
            check_cell(mips ? "rtcube mipmapped, sampled" : "rtcube sampled", k,
                       cell_color[(first + k) % G21_CELLS]);
      }
      p_glUseProgram(0);
      p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   }
   return 1;
}

/* Every level of a mipmapped texture and of a cube map's faces uploaded, each texel its own color,
 * then drawn into with one point's worth at the origin and read back: the rest is as uploaded. (Over
 * a GPU that draws nothing this still checks where the levels and faces lie.) */
static unsigned char
keep_channel(unsigned f, unsigned l, unsigned x, unsigned y, unsigned c)
{
   return (unsigned char)(c == 0 ? x * 4 + l : c == 1 ? y * 4 + f * 3 : (f * 7 + l) * 5 + x + y);
}

static int
case_rtkeep(void)
{
   static const struct {
      const char *name;
      unsigned w, h, levels, faces;
   } t[] = {{"64 x 64", 64, 64, 7, 1}, {"48 x 20", 48, 20, 6, 1}, {"cube", 32, 32, 6, G21_CUBE_FACES}};
   static unsigned char up[G21_RT_SIZE * G21_RT_SIZE * G21_CHANNELS], px[sizeof(up)];
   GLuint fbo;

   p_glGenFramebuffers(1, &fbo);
   p_glEnable(GL_SCISSOR_TEST);
   p_glColor3f(1, 1, 1);
   for (unsigned n = 0; n < sizeof(t) / sizeof(t[0]); n++) {
      const GLenum bind = t[n].faces > 1 ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
      GLuint tex;

      p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
      p_glGenTextures(1, &tex);
      p_glBindTexture(bind, tex);
      for (unsigned read = 0; read < 2; read++) {
         for (unsigned i = 0; i < t[n].faces * t[n].levels; i++) {
            const unsigned f = i / t[n].levels, l = i % t[n].levels;
            const unsigned w = t[n].w >> l ? t[n].w >> l : 1, h = t[n].h >> l ? t[n].h >> l : 1;
            const GLenum target = t[n].faces > 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : GL_TEXTURE_2D;
            unsigned wrong = 0;

            for (unsigned k = 0; k < w * h * G21_CHANNELS; k++)
               up[k] = k % G21_CHANNELS == 3 ? G21_FULL
                          : keep_channel(f, l, k / G21_CHANNELS % w, k / G21_CHANNELS / w, k % G21_CHANNELS);
            if (!read) {
               p_glTexImage2D(target, l, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, up);
               continue;
            }
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, tex, l);
            if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
               printf("rtkeep %s: level %u of face %u is not a render target\n", t[n].name, l, f);
               return 0;
            }
            p_glViewport(0, 0, w, h);
            p_glScissor(0, 0, 1, 1);
            p_glBegin(GL_QUADS);
            p_glVertex2f(-1, -1), p_glVertex2f(1, -1), p_glVertex2f(1, 1), p_glVertex2f(-1, 1);
            p_glEnd();
            p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
            for (unsigned k = 1; k < w * h; k++)
               wrong += memcmp(px + k * G21_CHANNELS, up + k * G21_CHANNELS, 3) != 0;
            if (wrong) {
               printf("rtkeep %s: level %u of face %u: %u of %u texels changed\n", t[n].name, l, f, wrong,
                      w * h);
               bad_cells++;
            }
         }
      }
   }
   p_glDisable(GL_SCISSOR_TEST);
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   return 1;
}

/* A framebuffer of a depth texture alone, as a shadow map is made: a quad a cell at its own depth, the
 * last cell the clear's, then sampled as depthtex does. */
static int
case_depthonly(void)
{
   GLuint p = program("#version 120\n"
                      "uniform sampler2D s;\n"
                      "varying vec2 uv;\n"
                      "void main() { gl_FragColor = vec4(texture2D(s, uv).rgb, 1.0); }\n");
   GLuint fbo, t;

   if (!p)
      return 0;
   p_glGenTextures(1, &t);
   p_glBindTexture(GL_TEXTURE_2D, t);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, G21_SIZE_PX, G21_SIZE_PX, 0, GL_DEPTH_COMPONENT,
                  GL_UNSIGNED_INT, NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glGenFramebuffers(1, &fbo);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, t, 0);
   p_glDrawBuffer(GL_NONE);
   p_glReadBuffer(GL_NONE);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("depthonly: no framebuffer of a depth texture alone\n");
      return 0;
   }
   p_glClearDepth(depth_vals[G21_CELLS - 1]);
   p_glClear(GL_DEPTH_BUFFER_BIT);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   p_glBegin(GL_QUADS);
   for (unsigned k = 0; k < G21_CELLS; k++) {
      /* (the last one behind the clear) */
      const float z = 2.0f * (k == G21_CELLS - 1 ? 1.0f : depth_vals[k]) - 1.0f;

      p_glVertex3f(cell_x(k, 0), -1, z), p_glVertex3f(cell_x(k, 1), -1, z);
      p_glVertex3f(cell_x(k, 1), 1, z), p_glVertex3f(cell_x(k, 0), 1, z);
   }
   p_glEnd();
   p_glDisable(GL_DEPTH_TEST);
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   draw_full();
   for (unsigned k = 0; k < G21_CELLS; k++) {
      unsigned char v = (unsigned char)(depth_vals[k] * G21_FULL + 0.5f);
      const unsigned char want[3] = {v, v, v};

      check_cell("depthonly", k, want);
   }
   return 1;
}

/* Frames of more draws than a frame's memory holds, each with a texture state and a constant of its
 * own; the last picture is the last frame's. */
static int
case_manydraws(void)
{
   GLuint p = program("#version 120\n"
                      "uniform sampler2D s;\n"
                      "uniform vec4 c;\n"
                      "varying vec2 uv;\n"
                      "void main() { gl_FragColor = texture2D(s, uv) * c; }\n");
   static const float q[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
   const unsigned char white[G21_CHANNELS] = {G21_FULL, G21_FULL, G21_FULL, G21_FULL};
   GLuint tex;

   if (!p)
      return 0;
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   const GLint loc = p_glGetUniformLocation(p, "c");

   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   p_glEnableVertexAttribArray(0);
   for (unsigned f = 0; f < G21_MANY_FRAMES; f++) {
      p_glClear(GL_COLOR_BUFFER_BIT);
      for (unsigned i = 0; i < G21_MANY_DRAWS; i++) {
         const unsigned k = i % G21_CELLS;
         const unsigned char *c = cell_color[(k + G21_MANY_FRAMES - 1 - f) % G21_CELLS];

         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, i & 1 ? GL_REPEAT : GL_CLAMP_TO_EDGE);
         p_glUniform4f(loc, c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, (float)i / G21_MANY_DRAWS);
         p_glViewport(k * G21_CELL_PX, 0, G21_CELL_PX, G21_SIZE_PX);
         p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      }
      p_glFlush();
   }
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   p_glUseProgram(0);
   check_cell_colors("manydraws");
   return 1;
}

/* glEdgeFlag: an outline drawn by glPolygonMode leaves out the edges whose first vertex says so. Cell
 * 1's quad has no bottom edge; cell 2's, beside it, has all four. */
static int
case_edgeflag(void)
{
   p_glClearColor(0, 0, 0, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glColor3f(1, 1, 1);
   p_glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
   p_glBegin(GL_QUADS);
   for (unsigned k = 1; k < G21_CELLS - 1; k++) {
      const float l = cell_x(k, 0) + G21_EDGE_INSET, r = cell_x(k, 1) - G21_EDGE_INSET;

      p_glEdgeFlag(k == 1 ? GL_FALSE : GL_TRUE);
      p_glVertex2f(l, -G21_EDGE_Y);
      p_glEdgeFlag(GL_TRUE);
      p_glVertex2f(r, -G21_EDGE_Y), p_glVertex2f(r, G21_EDGE_Y), p_glVertex2f(l, G21_EDGE_Y);
   }
   p_glEnd();
   p_glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
   p_glFinish();
   for (unsigned k = 1; k < G21_CELLS - 1; k++) {
      unsigned char px[G21_SIZE_PX][G21_CHANNELS];
      unsigned lit[2] = {0, 0};

      p_glReadPixels(k * G21_CELL_PX + G21_CELL_PX / 2, 0, 1, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned y = 0; y < G21_SIZE_PX; y++)
         lit[y >= G21_SIZE_PX / 2] += px[y][0] > G21_FULL / 2;
      if (lit[0] != (k == 1 ? 0u : 1u) || lit[1] != 1) {
         printf("edgeflag cell %u: %u pixels of the bottom edge and %u of the top one\n", k, lit[0], lit[1]);
         bad_cells++;
      }
   }
   return 1;
}

/*
 * Uniform arrays read at an index known only at run time. The picture is a grid of UARR_CELLS cells, cell
 * i drawn by an index of its own; an element's red and green say which it is, blue which upload.
 */
#define UARR_GRID       16u /* cells a side */
#define UARR_CELLS      (UARR_GRID * UARR_GRID)
#define UARR_CELL_PX    (G21_SIZE_PX / UARR_GRID)
#define UARR_VERTS      6u  /* a cell's */
#define UARR_LEVEL(k)   ((k) * 16u + 8u)
#define UARR_UPLOADS    4u
#define UARR_UPLOAD_LEVEL(u) (40u + 50u * (u))
#define UARR_TOLERANCE  1
#define UARR_SOURCE     1600
#define UARR_FLOATS_MAX (UARR_CELLS * 4)
#define UARR_MANY_VEC4  70u /* uarrmany's arrays */
#define UARR_MANY_FLOAT 90u
#define UARR_MANY_MAT4  20u
#define UARR_DRAWS      600u /* uarrdraws: draws a frame, each with an upload of its own */
#define UARR_DRAWS_SIZE 65u

struct uarr_vertex {
   float pos[2], index;
};

static GLuint
uarr_program(const char *what, const char *vs, const char *fs)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[512];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glBindAttribLocation(p, 1, "index");
   p_glBindAttribLocation(p, 2, "bone");
   p_glBindAttribLocation(p, 3, "weight");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("%s: link: %s\n", what, log);
      return 0;
   }
   p_glUseProgram(p);
   return p;
}

/* the cells' vertices, cell i with index at(i) */
static void
uarr_grid(struct uarr_vertex v[UARR_CELLS * UARR_VERTS], const float index[UARR_CELLS])
{
   static const unsigned char corner[UARR_VERTS][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}};

   for (unsigned i = 0; i < UARR_CELLS * UARR_VERTS; i++) {
      const unsigned c = i / UARR_VERTS;

      v[i].pos[0] = 2.0f * (c % UARR_GRID + corner[i % UARR_VERTS][0]) / UARR_GRID - 1.0f;
      v[i].pos[1] = 2.0f * (c / UARR_GRID + corner[i % UARR_VERTS][1]) / UARR_GRID - 1.0f;
      v[i].index = index[c];
   }
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(*v), v[0].pos);
   p_glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, sizeof(*v), &v[0].index);
   p_glEnableVertexAttribArray(0);
   p_glEnableVertexAttribArray(1);
}

static void
uarr_values(float *e, unsigned n, unsigned upload)
{
   for (unsigned i = 0; i < n; i++) {
      e[4 * i] = UARR_LEVEL(i % UARR_GRID) / 255.0f;
      e[4 * i + 1] = UARR_LEVEL(i / UARR_GRID) / 255.0f;
      e[4 * i + 2] = UARR_UPLOAD_LEVEL(upload) / 255.0f;
      e[4 * i + 3] = 1.0f;
   }
}

/* cell c's pixels against want; prints the first few that are wrong */
static int
uarr_cell(const char *what, const unsigned char *px, unsigned c, const unsigned want[3], unsigned *wrong)
{
   for (unsigned i = 0; i < UARR_CELL_PX * UARR_CELL_PX; i++) {
      const unsigned x = c % UARR_GRID * UARR_CELL_PX + i % UARR_CELL_PX;
      const unsigned y = c / UARR_GRID * UARR_CELL_PX + i / UARR_CELL_PX;
      const unsigned char *g = px + (y * G21_SIZE_PX + x) * G21_CHANNELS;

      if (abs(g[0] - (int)want[0]) <= UARR_TOLERANCE && abs(g[1] - (int)want[1]) <= UARR_TOLERANCE &&
          abs(g[2] - (int)want[2]) <= UARR_TOLERANCE)
         continue;
      if ((*wrong)++ < 4)
         printf("%s: cell %u: %u %u %u, not %u %u %u\n", what, c, g[0], g[1], g[2], want[0], want[1],
                want[2]);
      return 0;
   }
   return 1;
}

/* uarrN, uarrfsN: an array of N vec4s read by the vertex or the pixel program, every element; the even
 * cells' draw and the odd ones' in one frame, with new values between them, over two frames */
static int
case_uarr(const char *what, unsigned n, int fragment)
{
   static struct uarr_vertex v[UARR_CELLS * UARR_VERTS];
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   static float e[UARR_FLOATS_MAX], index[UARR_CELLS];
   static uint16_t half[2][UARR_CELLS / 2 * UARR_VERTS];
   char vs[UARR_SOURCE], fs[UARR_SOURCE];
   unsigned wrong = 0, n_half[2] = {0, 0};

   if (!n || n > UARR_CELLS)
      return 0;
   snprintf(vs, sizeof(vs), "#version 120\nattribute vec2 pos;\nattribute float index;\nvarying vec4 c;\n"
                            "%s"
                            "void main() { gl_Position = vec4(pos, 0.0, 1.0); c = %s; }\n",
            fragment ? "" : "uniform vec4 e[SIZE];\n", fragment ? "vec4(index)" : "e[int(index)]");
   snprintf(fs, sizeof(fs), "#version 120\nvarying vec4 c;\n%s"
                            "void main() { gl_FragColor = %s; }\n",
            fragment ? "uniform vec4 e[SIZE];\n" : "", fragment ? "e[int(c.x + 0.5)]" : "c");
   char *at = strstr(fragment ? fs : vs, "SIZE"), rest[UARR_SOURCE];

   strcpy(rest, at + strlen("SIZE"));
   snprintf(at, UARR_SOURCE - (at - (fragment ? fs : vs)), "%u%s", n, rest);
   GLuint p = uarr_program(what, vs, fs);

   if (!p)
      return 0;
   for (unsigned c = 0; c < UARR_CELLS; c++) {
      index[c] = c % n;
      for (unsigned k = 0; k < UARR_VERTS; k++)
         half[c & 1][n_half[c & 1]++] = c * UARR_VERTS + k;
   }
   uarr_grid(v, index);
   for (unsigned frame = 0; frame < UARR_UPLOADS / 2; frame++) {
      p_glClear(GL_COLOR_BUFFER_BIT);
      for (unsigned k = 0; k < 2; k++) {
         uarr_values(e, n, 2 * frame + k);
         p_glUniform4fv(p_glGetUniformLocation(p, "e"), n, e);
         p_glDrawElements(GL_TRIANGLES, n_half[k], GL_UNSIGNED_SHORT, half[k]);
      }
      p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned c = 0; c < UARR_CELLS; c++) {
         const unsigned i = c % n;
         const unsigned want[3] = {UARR_LEVEL(i % UARR_GRID), UARR_LEVEL(i / UARR_GRID),
                                   UARR_UPLOAD_LEVEL(2 * frame + (c & 1))};

         uarr_cell(what, px, c, want, &wrong);
      }
   }
   printf("%s: %u of %u cells wrong\n", what, wrong, UARR_CELLS * UARR_UPLOADS / 2);
   bad_cells += wrong != 0;
   return 1;
}

/* uarrmany: arrays of vec4s, floats and matrices in one program, with uniforms of other kinds between them,
 * one also read at constant indices */
static int
case_uarrmany(void)
{
   static const char *vs =
      "#version 120\n"
      "attribute vec2 pos;\nattribute float index;\nvarying vec4 c;\n"
      "uniform vec4 first;\nuniform vec4 a[70];\nuniform vec4 middle;\nuniform float f[90];\n"
      "uniform mat4 m[20];\nuniform vec4 last;\n"
      "void main() {\n"
      "   int i = int(index);\n"
      "   int k = i - i / 20 * 20;\n"
      "   gl_Position = vec4(pos, 0.0, 1.0);\n"
      "   c = vec4(a[i - i / 70 * 70].x * first.x, f[i - i / 90 * 90] * middle.y, m[k][2].z * last.z, 1.0);\n"
      "   c.x += a[0].y + a[69].z;\n"
      "}\n";
   static struct uarr_vertex v[UARR_CELLS * UARR_VERTS];
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   static float a[UARR_MANY_VEC4 * 4], f[UARR_MANY_FLOAT], m[UARR_MANY_MAT4 * 16], index[UARR_CELLS];
   const GLuint p = uarr_program("uarrmany", vs, "#version 120\nvarying vec4 c;\n"
                                                 "void main() { gl_FragColor = c; }\n");
   unsigned wrong = 0;

   if (!p)
      return 0;
   for (unsigned i = 0; i < UARR_MANY_VEC4; i++)
      a[4 * i] = (100 + i) / 255.0f / 2;
   a[1] = 20 / 255.0f;
   a[4 * (UARR_MANY_VEC4 - 1) + 2] = 10 / 255.0f;
   for (unsigned i = 0; i < UARR_MANY_FLOAT; i++)
      f[i] = (50 + 2 * i) / 255.0f / 4;
   for (unsigned i = 0; i < UARR_MANY_MAT4; i++)
      m[16 * i + 10] = (30 + 11 * i) / 255.0f / 8;
   p_glUniform4f(p_glGetUniformLocation(p, "first"), 2, 0, 0, 0);
   p_glUniform4f(p_glGetUniformLocation(p, "middle"), 0, 4, 0, 0);
   p_glUniform4f(p_glGetUniformLocation(p, "last"), 0, 0, 8, 0);
   p_glUniform4fv(p_glGetUniformLocation(p, "a"), UARR_MANY_VEC4, a);
   p_glUniform1fv(p_glGetUniformLocation(p, "f"), UARR_MANY_FLOAT, f);
   p_glUniformMatrix4fv(p_glGetUniformLocation(p, "m"), UARR_MANY_MAT4, GL_FALSE, m);
   for (unsigned c = 0; c < UARR_CELLS; c++)
      index[c] = c;
   uarr_grid(v, index);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glDrawArrays(GL_TRIANGLES, 0, UARR_CELLS * UARR_VERTS);
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned c = 0; c < UARR_CELLS; c++) {
      const unsigned want[3] = {130 + c % UARR_MANY_VEC4, 50 + 2 * (c % UARR_MANY_FLOAT),
                                30 + 11 * (c % UARR_MANY_MAT4)};

      uarr_cell("uarrmany", px, c, want, &wrong);
   }
   printf("uarrmany: %u of %u cells wrong\n", wrong, UARR_CELLS);
   bad_cells += wrong != 0;
   return 1;
}

/* uarrwildN: indices out of the array in the first cells. Their colors are nobody's promise, and are
 * printed (one past the end reads the last element here), but the other cells must be right */
static int
case_uarrwild(const char *what, unsigned n)
{
   static const float wild[] = {-1.0f, -100.0f, -1e6f, -3e9f, 1e6f, 3e9f, 1e30f, -1e30f, 16384.0f, 4194304.0f};
   const unsigned n_wild = sizeof(wild) / sizeof(wild[0]) + 3;
   static struct uarr_vertex v[UARR_CELLS * UARR_VERTS];
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   static float e[UARR_FLOATS_MAX], index[UARR_CELLS];
   char vs[UARR_SOURCE];
   unsigned wrong = 0;

   if (!n || n > UARR_CELLS)
      return 0;
   snprintf(vs, sizeof(vs), "#version 120\nattribute vec2 pos;\nattribute float index;\nvarying vec4 c;\n"
                            "uniform vec4 e[%u];\n"
                            "void main() { gl_Position = vec4(pos, 0.0, 1.0); c = e[int(index)]; }\n", n);
   const GLuint p = uarr_program(what, vs, "#version 120\nvarying vec4 c;\n"
                                           "void main() { gl_FragColor = c; }\n");

   if (!p)
      return 0;
   for (unsigned c = 0; c < UARR_CELLS; c++)
      index[c] = c < n_wild - 3 ? wild[c] : c == n_wild - 3 ? n : c == n_wild - 2 ? n + 1.0f
                 : c == n_wild - 1 ? NAN : (float)(c % n);
   uarr_grid(v, index);
   uarr_values(e, n, 0);
   p_glUniform4fv(p_glGetUniformLocation(p, "e"), n, e);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glDrawArrays(GL_TRIANGLES, 0, UARR_CELLS * UARR_VERTS);
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned c = 0; c < UARR_CELLS; c++) {
      const unsigned i = c % n;
      const unsigned want[3] = {UARR_LEVEL(i % UARR_GRID), UARR_LEVEL(i / UARR_GRID), UARR_UPLOAD_LEVEL(0)};

      if (c < n_wild) {
         const unsigned char *g = px + c * UARR_CELL_PX * G21_CHANNELS;

         printf("%s: index %g reads %u %u %u\n", what, index[c], g[0], g[1], g[2]);
      } else {
         uarr_cell(what, px, c, want, &wrong);
      }
   }
   printf("%s: %u of the %u cells with an index in the array wrong\n", what, wrong, UARR_CELLS - n_wild);
   bad_cells += wrong != 0;
   return 1;
}

/* uarrdraws: UARR_DRAWS draws a frame, each of a cell and with values of its own (SGX_UMEM_CHUNKS=2: more than
 * the driver's memory for them, which is then taken again while the frame goes on) */
static int
case_uarrdraws(void)
{
   static struct uarr_vertex v[UARR_CELLS * UARR_VERTS];
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   static float e[UARR_DRAWS_SIZE * 4], index[UARR_CELLS];
   const GLuint p = uarr_program("uarrdraws",
                                 "#version 120\nattribute vec2 pos;\nattribute float index;\nvarying vec4 c;\n"
                                 "uniform vec4 e[65];\n"
                                 "void main() { gl_Position = vec4(pos, 0.0, 1.0); c = e[int(index)]; }\n",
                                 "#version 120\nvarying vec4 c;\nvoid main() { gl_FragColor = c; }\n");
   unsigned wrong = 0;

   if (!p)
      return 0;
   for (unsigned c = 0; c < UARR_CELLS; c++)
      index[c] = c % UARR_DRAWS_SIZE;
   uarr_grid(v, index);
   for (unsigned frame = 0; frame < 3; frame++) {
      p_glClear(GL_COLOR_BUFFER_BIT);
      for (unsigned d = 0; d < UARR_DRAWS; d++) {
         for (unsigned i = 0; i < UARR_DRAWS_SIZE; i++) {
            e[4 * i] = ((d + 7 * i) & 0xff) / 255.0f;
            e[4 * i + 1] = (d >> 2) / 255.0f;
            e[4 * i + 2] = (100 + frame) / 255.0f;
         }
         p_glUniform4fv(p_glGetUniformLocation(p, "e"), UARR_DRAWS_SIZE, e);
         p_glDrawArrays(GL_TRIANGLES, d % UARR_CELLS * UARR_VERTS, UARR_VERTS);
      }
   }
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned c = 0; c < UARR_CELLS; c++) {
      /* (the last draw of the cell) */
      const unsigned d = (UARR_DRAWS - 1 - c) / UARR_CELLS * UARR_CELLS + c;
      const unsigned want[3] = {(d + 7 * (c % UARR_DRAWS_SIZE)) & 0xff, d >> 2, 102};

      uarr_cell("uarrdraws", px, c, want, &wrong);
   }
   printf("uarrdraws: %u of %u cells wrong\n", wrong, UARR_CELLS);
   bad_cells += wrong != 0;
   return 1;
}

/* skinN, rigidN: the time of a frame of SKIN_VERTS vertices moved by N bones of three rows each, four
 * weighted bones a vertex or one, the bones new in each frame. Every bone moves its vertices to where they
 * were, by a row of its own size, so the picture is one color when all of it is right */
#define SKIN_GRID       32u /* quads a side */
#define SKIN_VERTS      (SKIN_GRID * SKIN_GRID * UARR_VERTS)
#define SKIN_BONES_MAX  85u
#define SKIN_WARMUP     8u
#define SKIN_US         4e6
#define SKIN_ROWS       3u

static int
case_skin(const char *what, unsigned bones, int weights)
{
   static const unsigned char corner[UARR_VERTS][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}};
   static float pos[SKIN_VERTS][3], bone[SKIN_VERTS][4], weight[SKIN_VERTS][4];
   static float rows[SKIN_BONES_MAX * SKIN_ROWS][4];
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   char vs[UARR_SOURCE];
   struct timespec a, b;
   double us = 0.0;
   unsigned f, wrong = 0;

   if (!bones || bones > SKIN_BONES_MAX)
      return 0;
   snprintf(vs, sizeof(vs),
            "#version 120\n"
            "attribute vec3 pos;\nattribute vec4 bone;\nattribute vec4 weight;\nuniform vec4 rows[%u];\n"
            "vec3 moved(float n) { int i = int(n) * 3; vec4 p = vec4(pos, 1.0);\n"
            "   return vec3(dot(rows[i], p), dot(rows[i + 1], p), dot(rows[i + 2], p)); }\n"
            "void main() { gl_Position = vec4(%s, 1.0); }\n",
            bones * SKIN_ROWS,
            weights ? "moved(bone.x) * weight.x + moved(bone.y) * weight.y + "
                      "moved(bone.z) * weight.z + moved(bone.w) * weight.w"
                    : "moved(bone.x)");
   const GLuint p =
      uarr_program(what, vs, "#version 120\nvoid main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n");

   if (!p)
      return 0;
   for (unsigned i = 0; i < SKIN_VERTS; i++) {
      const unsigned q = i / UARR_VERTS;

      pos[i][0] = 2.0f * (q % SKIN_GRID + corner[i % UARR_VERTS][0]) / SKIN_GRID - 1.0f;
      pos[i][1] = 2.0f * (q / SKIN_GRID + corner[i % UARR_VERTS][1]) / SKIN_GRID - 1.0f;
      for (unsigned k = 0; k < 4; k++) {
         bone[i][k] = (q * 7 + k * 5) % bones;
         weight[i][k] = 0.1f + 0.1f * k;
      }
   }
   p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, pos);
   p_glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 0, bone);
   p_glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, 0, weight);
   p_glEnableVertexAttribArray(0);
   p_glEnableVertexAttribArray(2);
   if (weights)
      p_glEnableVertexAttribArray(3);
   p_glClearColor(1, 0, 0, 1);
   for (f = 0; us < SKIN_US; f++) {
      if (f == SKIN_WARMUP) {
         p_glFinish();
         clock_gettime(CLOCK_MONOTONIC, &a);
      }
      /* (z is 0 in every vertex: its column may change from frame to frame) */
      for (unsigned i = 0; i < bones * SKIN_ROWS; i++)
         for (unsigned k = 0; k < 4; k++)
            rows[i][k] = k == 2 ? (float)(f * 13 + i) : k == i % SKIN_ROWS;
      p_glUniform4fv(p_glGetUniformLocation(p, "rows"), bones * SKIN_ROWS, rows[0]);
      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glDrawArrays(GL_TRIANGLES, 0, SKIN_VERTS);
      p_glFinish();
      if (f < SKIN_WARMUP)
         continue;
      clock_gettime(CLOCK_MONOTONIC, &b);
      us = (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3;
   }
   printf("%s: %.3f ms a frame of %u vertices over %u frames\n", what, us / 1e3 / (f - SKIN_WARMUP),
          SKIN_VERTS, f - SKIN_WARMUP);
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < G21_SIZE_PX * G21_SIZE_PX; i++)
      wrong += px[i * G21_CHANNELS] != 0 || px[i * G21_CHANNELS + 1] != G21_FULL;
   printf("%s: %u of %u pixels wrong\n", what, wrong, G21_SIZE_PX * G21_SIZE_PX);
   bad_cells += wrong != 0;
   return 1;
}

/* pickN, pickfsN: the time of four reads of an array of N vec4s at indices known only at run time, weighted
 * and summed: in each of SKIN_VERTS vertices (pickN), or in each pixel of PICK_LAYERS blended layers over the
 * whole picture (pickfsN). Every component of every element is new in each frame, as a bone's would be, so
 * that no value is the same twice. For the size from which an array is better in memory than as selects
 * (SGX_UNIFORM_MEM); rigidN and skinN read three vec4s a bone */
#define PICK_SIZE_MAX   16u
#define PICK_READS      4u
#define PICK_LAYERS     64u
#define PICK_TOLERANCE  2
#define PICK_NUDGE      1e-6f /* of a vertex's x, y and w: far less than a pixel */
#define PICK_NUDGES     5u

static const float pick_weight[PICK_READS] = {0.1f, 0.2f, 0.3f, 0.4f};

/* the index of read k in cell or quad q */
static unsigned
pick_index(unsigned q, unsigned k, unsigned n)
{
   return (q * 7 + k * 5) % n;
}

/* element i in frame f: for a vertex, x, y and w nudged and z its own (pos.z is 0); for a pixel, a color */
static void
pick_values(float e[PICK_SIZE_MAX][4], unsigned n, unsigned f, int fragment)
{
   for (unsigned i = 0; i < n; i++) {
      if (fragment) {
         e[i][0] = ((f * 7 + i * 37) & G21_FULL) / 255.0f;
         e[i][1] = ((i * 53 + 11) & G21_FULL) / 255.0f;
         e[i][2] = ((f + i * 19) & G21_FULL) / 255.0f;
         e[i][3] = 1.0f;
      } else {
         e[i][0] = (f * 3 + i) % PICK_NUDGES * PICK_NUDGE;
         e[i][1] = (f * 2 + i) % PICK_NUDGES * PICK_NUDGE;
         e[i][2] = (float)(f * 13 + i);
         e[i][3] = 1.0f + (f + i) % PICK_NUDGES * PICK_NUDGE;
      }
   }
}

static int
case_pick(const char *what, unsigned n, int fragment)
{
   static const unsigned char corner[UARR_VERTS][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 1}, {1, 0}, {1, 1}};
   static float pos[SKIN_VERTS][3], bone[SKIN_VERTS][4], weight[SKIN_VERTS][4];
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   static float e[PICK_SIZE_MAX][4];
   const char *ix = fragment ? "c" : "bone", *wt = fragment ? "w" : "weight";
   char sum[UARR_SOURCE / 2], vs[UARR_SOURCE], fs[UARR_SOURCE];
   struct timespec a, b;
   double us = 0.0;
   unsigned f, wrong = 0;
   /* a vertex is in quad i / UARR_VERTS of a grid of SKIN_GRID (pickN) or UARR_GRID (pickfsN) a side */
   const unsigned grid = fragment ? UARR_GRID : SKIN_GRID, verts = grid * grid * UARR_VERTS;

   if (!n || n > PICK_SIZE_MAX)
      return 0;
   snprintf(sum, sizeof(sum),
            "e[int(%s.x)] * %s.x + e[int(%s.y)] * %s.y + e[int(%s.z)] * %s.z + e[int(%s.w)] * %s.w", ix, wt,
            ix, wt, ix, wt, ix, wt);
   if (fragment) {
      snprintf(vs, sizeof(vs), "#version 120\nattribute vec3 pos;\nattribute vec4 bone;\nvarying vec4 c;\n"
                               "void main() { gl_Position = vec4(pos, 1.0); c = bone + vec4(0.5); }\n");
      snprintf(fs, sizeof(fs), "#version 120\nvarying vec4 c;\nuniform vec4 e[%u];\n"
                               "const vec4 w = vec4(%.1f, %.1f, %.1f, %.1f);\n"
                               "void main() { gl_FragColor = %s; }\n",
               n, pick_weight[0], pick_weight[1], pick_weight[2], pick_weight[3], sum);
   } else {
      snprintf(vs, sizeof(vs), "#version 120\nattribute vec3 pos;\nattribute vec4 bone;\nattribute vec4 weight;\n"
                               "uniform vec4 e[%u];\n"
                               "void main() { vec4 s = %s;\n"
                               "   gl_Position = vec4(pos.xy + s.xy, s.z * pos.z, s.w); }\n",
               n, sum);
      snprintf(fs, sizeof(fs), "#version 120\nvoid main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n");
   }
   const GLuint p = uarr_program(what, vs, fs);

   if (!p)
      return 0;
   for (unsigned i = 0; i < verts; i++) {
      const unsigned q = i / UARR_VERTS;

      pos[i][0] = 2.0f * (q % grid + corner[i % UARR_VERTS][0]) / grid - 1.0f;
      pos[i][1] = 2.0f * (q / grid + corner[i % UARR_VERTS][1]) / grid - 1.0f;
      pos[i][2] = 0.0f;
      for (unsigned k = 0; k < PICK_READS; k++) {
         bone[i][k] = pick_index(q, k, n);
         weight[i][k] = pick_weight[k];
      }
   }
   p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, pos);
   p_glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 0, bone);
   p_glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, 0, weight);
   p_glEnableVertexAttribArray(0);
   p_glEnableVertexAttribArray(2);
   if (!fragment)
      p_glEnableVertexAttribArray(3);
   if (fragment) {
      /* (blended: no layer hides the one below, so every pixel of every layer runs the program) */
      p_glEnable(GL_BLEND);
      p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   }
   p_glClearColor(1, 0, 0, 1);
   const GLint at_e = p_glGetUniformLocation(p, "e");

   for (f = 0; us < SKIN_US; f++) {
      if (f == SKIN_WARMUP) {
         p_glFinish();
         clock_gettime(CLOCK_MONOTONIC, &a);
      }
      pick_values(e, n, f, fragment);
      p_glUniform4fv(at_e, n, e[0]);
      p_glClear(GL_COLOR_BUFFER_BIT);
      for (unsigned l = 0; l < (fragment ? PICK_LAYERS : 1u); l++)
         p_glDrawArrays(GL_TRIANGLES, 0, verts);
      p_glFinish();
      if (f < SKIN_WARMUP)
         continue;
      clock_gettime(CLOCK_MONOTONIC, &b);
      us = (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3;
   }
   if (fragment)
      printf("%s: %.3f ms a frame of %u pixels over %u frames\n", what, us / 1e3 / (f - SKIN_WARMUP),
             G21_SIZE_PX * G21_SIZE_PX * PICK_LAYERS, f - SKIN_WARMUP);
   else
      printf("%s: %.3f ms a frame of %u vertices over %u frames\n", what, us / 1e3 / (f - SKIN_WARMUP),
             verts, f - SKIN_WARMUP);
   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   /* (the last frame's values) */
   pick_values(e, n, f - 1, fragment);
   for (unsigned i = 0; i < G21_SIZE_PX * G21_SIZE_PX; i++) {
      const unsigned char *g = px + i * G21_CHANNELS;
      int want[3] = {0, G21_FULL, 0};

      if (fragment) {
         const unsigned q = i / G21_SIZE_PX / UARR_CELL_PX * UARR_GRID + i % G21_SIZE_PX / UARR_CELL_PX;

         for (unsigned ch = 0; ch < 3; ch++) {
            float v = 0.0f;

            for (unsigned k = 0; k < PICK_READS; k++)
               v += e[pick_index(q, k, n)][ch] * pick_weight[k];
            want[ch] = (int)(v * G21_FULL + 0.5f);
         }
      }
      if (abs(g[0] - want[0]) <= PICK_TOLERANCE && abs(g[1] - want[1]) <= PICK_TOLERANCE &&
          abs(g[2] - want[2]) <= PICK_TOLERANCE)
         continue;
      if (wrong++ < 4)
         printf("%s: pixel %u: %u %u %u, not %d %d %d\n", what, i, g[0], g[1], g[2], want[0], want[1], want[2]);
   }
   printf("%s: %u of %u pixels wrong\n", what, wrong, G21_SIZE_PX * G21_SIZE_PX);
   if (fragment)
      p_glDisable(GL_BLEND);
   bad_cells += wrong != 0;
   return 1;
}

/* Framebuffers and textures whose rows, which a render writes, are made when something needs them:
 * depth or stencil alone, and targets first written by an upload, a copy or a blit. Each step leaves
 * one color in the left half and another in the right, or says which it is not. */
#define G21_ROWS_LARGE 128
#define G21_ROWS_REF   1
#define G21_ROWS_MASK  0xff

enum { ROWS_RED, ROWS_GREEN, ROWS_BLUE, ROWS_YELLOW };
static const unsigned char rows_color[][G21_CHANNELS] = {
   {G21_FULL, 0, 0, G21_FULL}, {0, G21_FULL, 0, G21_FULL}, {0, 0, G21_FULL, G21_FULL},
   {G21_FULL, G21_FULL, 0, G21_FULL}};

static void
rows_expect(const char *step, unsigned size, unsigned left, unsigned right)
{
   static unsigned char px[G21_ROWS_LARGE * G21_ROWS_LARGE][G21_CHANNELS];
   unsigned wrong[2] = {0, 0};

   p_glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < size * size; i++) {
      const unsigned half = i % size >= size / 2;

      wrong[half] += memcmp(px[i], rows_color[half ? right : left], 3) != 0;
   }
   if (wrong[0] || wrong[1]) {
      printf("fborows %s: %u pixels wrong at the left, %u at the right (of %u)\n", step, wrong[0],
             wrong[1], size * size / 2);
      bad_cells++;
   }
}

static void
rows_quad(unsigned color, float z, float right)
{
   const unsigned char *c = rows_color[color];

   p_glColor3f(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f);
   p_glBegin(GL_QUADS);
   p_glVertex3f(-1, -1, z), p_glVertex3f(right, -1, z), p_glVertex3f(right, 1, z), p_glVertex3f(-1, 1, z);
   p_glEnd();
}

static void
rows_clear_right(unsigned size, unsigned color)
{
   const unsigned char *c = rows_color[color];

   p_glEnable(GL_SCISSOR_TEST);
   p_glScissor(size / 2, 0, size / 2, size);
   p_glClearColor(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, 1);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glDisable(GL_SCISSOR_TEST);
}

/* a texture of one color, or of nothing yet (color negative) */
static GLuint
rows_texture(unsigned size, int color)
{
   static unsigned char t[G21_ROWS_LARGE * G21_ROWS_LARGE][G21_CHANNELS];
   GLuint tex;

   for (unsigned i = 0; color >= 0 && i < size * size; i++)
      memcpy(t[i], rows_color[color], G21_CHANNELS);
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                  color >= 0 ? t : NULL);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   return tex;
}

/* a framebuffer of a color texture (0: none) and a depth and stencil buffer (0: none) */
static int
rows_fbo(unsigned size, GLuint tex, GLuint zs)
{
   GLuint fbo;

   p_glGenFramebuffers(1, &fbo);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   if (tex)
      p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   if (zs) {
      p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, zs);
      p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, zs);
   }
   p_glDrawBuffer(tex ? GL_COLOR_ATTACHMENT0 : GL_NONE);
   p_glReadBuffer(tex ? GL_COLOR_ATTACHMENT0 : GL_NONE);
   p_glViewport(0, 0, size, size);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("fborows: no framebuffer of %s%s\n", tex ? "color " : "", zs ? "depth and stencil" : "");
      return 0;
   }
   return 1;
}

static int
case_fborows(void)
{
   GLuint tex;

   /* what is drawn into depth and stencil alone counts in a later framebuffer with a color; the
    * second size makes the private color buffer again */
   for (unsigned size = G21_SIZE_PX; size <= G21_ROWS_LARGE; size *= 2) {
      GLuint zs, q[2], passed[2] = {0, 0};

      p_glGenRenderbuffers(1, &zs);
      p_glBindRenderbuffer(GL_RENDERBUFFER, zs);
      p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, size, size);
      if (!rows_fbo(size, 0, zs))
         return 0;
      p_glClearDepth(1);
      p_glClearStencil(0);
      p_glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
      p_glEnable(GL_STENCIL_TEST);
      p_glStencilFunc(GL_ALWAYS, G21_ROWS_REF, G21_ROWS_MASK);
      p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
      rows_quad(ROWS_RED, 0.5f, 0);
      p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
      if (!rows_fbo(size, rows_texture(size, ROWS_BLUE), zs))
         return 0;
      p_glStencilFunc(GL_EQUAL, G21_ROWS_REF, G21_ROWS_MASK);
      rows_quad(ROWS_GREEN, 0, 1);
      p_glDisable(GL_STENCIL_TEST);
      rows_expect("stencil alone", size, ROWS_GREEN, ROWS_BLUE);

      if (!rows_fbo(size, 0, zs))
         return 0;
      p_glClear(GL_DEPTH_BUFFER_BIT);
      p_glEnable(GL_DEPTH_TEST);
      p_glDepthFunc(GL_LESS);
      p_glGenQueries(2, q);
      p_glBeginQuery(GL_SAMPLES_PASSED, q[0]);
      rows_quad(ROWS_RED, -0.5f, 0);
      p_glEndQuery(GL_SAMPLES_PASSED);
      p_glBeginQuery(GL_SAMPLES_PASSED, q[1]);
      rows_quad(ROWS_RED, 0, 0);
      p_glEndQuery(GL_SAMPLES_PASSED);
      if (!rows_fbo(size, rows_texture(size, ROWS_BLUE), zs))
         return 0;
      rows_quad(ROWS_YELLOW, 0, 1);
      p_glDisable(GL_DEPTH_TEST);
      rows_expect("depth alone", size, ROWS_BLUE, ROWS_YELLOW);
      for (unsigned i = 0; i < 2; i++)
         p_glGetQueryObjectuiv(q[i], GL_QUERY_RESULT, &passed[i]);
      if (!passed[0] || passed[1]) {
         printf("fborows depth alone: queries of a visible and a hidden quad gave %u and %u\n",
                passed[0], passed[1]);
         bad_cells++;
      }
   }

   /* attached and read, never drawn into; then drawn into in part */
   if (!rows_fbo(G21_SIZE_PX, rows_texture(G21_SIZE_PX, ROWS_RED), 0))
      return 0;
   rows_expect("uploaded, never drawn", G21_SIZE_PX, ROWS_RED, ROWS_RED);
   rows_clear_right(G21_SIZE_PX, ROWS_GREEN);
   rows_expect("uploaded, then drawn", G21_SIZE_PX, ROWS_RED, ROWS_GREEN);

   /* that one copied, by a texture copy and by a blit, into textures nothing was drawn into: their
    * own rows are not there yet. Then a part drawn into each */
   for (unsigned blit = 0; blit < 2; blit++) {
      GLint from = 0;

      if (!rows_fbo(G21_SIZE_PX, rows_texture(G21_SIZE_PX, ROWS_RED), 0))
         return 0;
      rows_clear_right(G21_SIZE_PX, ROWS_GREEN);
      p_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &from);
      tex = rows_texture(G21_SIZE_PX, -1);
      if (!blit)
         p_glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, G21_SIZE_PX, G21_SIZE_PX);
      if (!rows_fbo(G21_SIZE_PX, tex, 0))
         return 0;
      if (blit) {
         p_glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
         p_glBlitFramebuffer(0, 0, G21_SIZE_PX, G21_SIZE_PX, 0, 0, G21_SIZE_PX, G21_SIZE_PX,
                             GL_COLOR_BUFFER_BIT, GL_NEAREST);
         p_glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &from);
         p_glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
      }
      rows_expect(blit ? "blitted to" : "copied to", G21_SIZE_PX, ROWS_RED, ROWS_GREEN);
      rows_clear_right(G21_SIZE_PX, ROWS_YELLOW);
      rows_expect(blit ? "blitted to, then drawn" : "copied to, then drawn", G21_SIZE_PX, ROWS_RED,
                  ROWS_YELLOW);
   }

   /* mipmaps generated from an upload, sampled at level 1 */
   tex = rows_texture(G21_SIZE_PX, ROWS_YELLOW);
   p_glGenerateMipmap(GL_TEXTURE_2D);
   if (!rows_fbo(G21_SIZE_PX, rows_texture(G21_SIZE_PX, ROWS_BLUE), 0))
      return 0;
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   p_glEnable(GL_TEXTURE_2D);
   p_glColor3f(1, 1, 1);
   p_glBegin(GL_QUADS);
   p_glTexCoord2f(0, 0), p_glVertex2f(-1, -1), p_glTexCoord2f(1, 0), p_glVertex2f(0, -1);
   p_glTexCoord2f(1, 2), p_glVertex2f(0, 1), p_glTexCoord2f(0, 2), p_glVertex2f(-1, 1);
   p_glEnd();
   p_glDisable(GL_TEXTURE_2D);
   rows_expect("mipmaps of an upload", G21_SIZE_PX, ROWS_YELLOW, ROWS_BLUE);
   p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   return 1;
}


/* A texel that is the color, at a coordinate that keeps one component of its varying and works the other
 * out: the compiler once gave the kept one's register to that arithmetic, and s was wrong (sgx2_compile.c
 * s2_pa_reuse_scan). Red is the texel's column and green its row. */
#define KEPT_SCALE 4u /* of 255 a texel: 64 columns and rows */

static int
case_keptcoord(void)
{
   static const struct {
      const char *name, *coord;
   } t[] = {
      {"s kept, a sine of it added to t", "uv + vec2(0.0, sin(uv.x * 3.0) * 0.25)"},
      {"s kept, its root", "vec2(uv.x, sqrt(uv.x * 0.5 + 0.25))"},
      {"s kept, a product's root", "vec2(uv.x, sqrt(uv.x * uv.y * 0.5 + 0.25))"},
      {"t kept, its root", "vec2(sqrt(uv.y * 0.5 + 0.25), uv.y)"}, /* (right before the fix too) */
   };
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   GLuint tex;

   for (unsigned i = 0; i < G21_SIZE_PX * G21_SIZE_PX; i++) {
      px[i * G21_CHANNELS] = (unsigned char)(i % G21_SIZE_PX * KEPT_SCALE);
      px[i * G21_CHANNELS + 1] = (unsigned char)(i / G21_SIZE_PX * KEPT_SCALE);
      px[i * G21_CHANNELS + 2] = 0;
      px[i * G21_CHANNELS + 3] = G21_FULL;
   }
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, G21_SIZE_PX, G21_SIZE_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   for (unsigned n = 0; n < sizeof(t) / sizeof(t[0]); n++) {
      char fs[512];
      unsigned wrong[2] = {0, 0};

      snprintf(fs, sizeof(fs), "#version 120\nuniform sampler2D s;\nvarying vec2 uv;\n"
                               "void main() { gl_FragColor = texture2D(s, %s); }\n", t[n].coord);
      const GLuint p = program(fs);

      if (!p)
         return 0;
      p_glUseProgram(p);
      p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
      p_glClear(GL_COLOR_BUFFER_BIT);
      draw_full();
      p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned i = 0; i < G21_SIZE_PX * G21_SIZE_PX; i++) {
         const float u = (i % G21_SIZE_PX + 0.5f) / G21_SIZE_PX, v = (i / G21_SIZE_PX + 0.5f) / G21_SIZE_PX;
         const float at[2] = {n == 3 ? sqrtf(v * 0.5f + 0.25f) : u,
                              n == 0   ? v + sinf(u * 3.0f) * 0.25f
                              : n == 1 ? sqrtf(u * 0.5f + 0.25f)
                              : n == 2 ? sqrtf(u * v * 0.5f + 0.25f) : v};

         /* (a texel's step beside: the worked out one may fall on a texel's edge) */
         for (unsigned c = 0; c < 2; c++) {
            const int off = abs((int)px[i * G21_CHANNELS + c] / (int)KEPT_SCALE -
                                (int)(at[c] * G21_SIZE_PX) % G21_SIZE_PX);

            wrong[c] += off > 1 && off < G21_SIZE_PX - 1;
         }
      }
      if (wrong[0] || wrong[1]) {
         printf("keptcoord %s: of %u pixels, s wrong in %u, t in %u\n", t[n].name, G21_SIZE_PX * G21_SIZE_PX,
                wrong[0], wrong[1]);
         bad_cells++;
      }
   }
   return 1;
}

/* zlsreadWxH and zlstimeWxH: a rendered depth texture read where the render stored it. With SGX_DEPTH_RAW=1024
 * or 2048 (the image's width) the driver binds the stored depth as a linear 8888 image, a block of 32 x 32
 * pixels in 1024 texels of a row; SGX_DEPTH_RAW_DUMP names the file the driver writes its own view of the
 * same words to when the depth is read back. Without the switch zlsread runs on a texture of its own, made of words
 * that use every bit: the control, of this program and of an uploaded texture. */
#define G21_ZR_BLOCK          32u
#define G21_ZR_BLOCK_TEXELS   (G21_ZR_BLOCK * G21_ZR_BLOCK)
#define G21_ZR_ROUNDS         6u
#define G21_ZR_FRAMES         60u
#define G21_ZR_WARMUP         5u
#define G21_ZR_TIME_W         800u
#define G21_ZR_TIME_H         600u
#define G21_ZR_BASE           0.1f
#define G21_ZR_RISE_S         0.517f
#define G21_ZR_RISE_T         0.283f
#define G21_ZR_ROUND_STEP     0.013f
#define G21_ZR_HASH           2654435761u /* 2^32 over the golden ratio, to spread the control's words */
#define G21_ZR_HASH_FOLD_SHIFT 15
#define G21_ZR_Z24_MAX        16777215.0
#define G21_ZR_Z24_UNUSED_SHIFT 8         /* GL_UNSIGNED_INT's bits below a 24-bit depth's */
#define G21_ZR_Z24_TOL        1
#define G21_ZR_BYTES          4u

struct zr_size {
   unsigned w, h;          /* the depth texture */
   unsigned across;        /* its blocks in a row */
   unsigned iw, ih, per;   /* the image, and the blocks in a row of it */
};

static struct zr_size
zr_size(unsigned w, unsigned h, unsigned iw)
{
   struct zr_size z = {.w = w, .h = h, .iw = iw};
   const unsigned down = (h + G21_ZR_BLOCK - 1) / G21_ZR_BLOCK;

   z.across = (w + G21_ZR_BLOCK - 1) / G21_ZR_BLOCK;
   z.per = iw / G21_ZR_BLOCK_TEXELS;
   z.ih = (z.across * down + z.per - 1) / z.per;
   return z;
}

/* the word of the image that has pixel (x, y)'s depth */
static unsigned
zr_word(const struct zr_size *z, unsigned x, unsigned y)
{
   return (y / G21_ZR_BLOCK * z->across + x / G21_ZR_BLOCK) * G21_ZR_BLOCK_TEXELS +
          y % G21_ZR_BLOCK * G21_ZR_BLOCK + x % G21_ZR_BLOCK;
}

/* the same worked out in a program, the texel as the color */
static GLuint
zr_address_program(const struct zr_size *z)
{
   char fs[1024];

   snprintf(fs, sizeof(fs),
            "#version 120\n"
            "uniform sampler2D s;\n"
            "varying vec2 uv;\n"
            "void main() {\n"
            "   vec2 p = floor(uv * vec2(%u.0, %u.0));\n"
            "   vec2 b = floor(p * (1.0 / %u.0));\n"
            "   vec2 q = p - b * %u.0;\n"
            "   float k = b.y * %u.0 + b.x;\n"
            "   float row = floor(k * (1.0 / %u.0));\n"
            "   gl_FragColor = texture2D(s, vec2(((k - row * %u.0) * %u.0 + q.y * %u.0 + q.x + 0.5) * (1.0 / %u.0),\n"
            "                                    (row + 0.5) * (1.0 / %u.0)));\n"
            "}\n",
            z->w, z->h, G21_ZR_BLOCK, G21_ZR_BLOCK, z->across, z->per, z->per, G21_ZR_BLOCK_TEXELS,
            G21_ZR_BLOCK, z->iw, z->ih);
   return program(fs);
}

static GLuint
zr_texture(GLint internal, unsigned w, unsigned h, GLenum format, GLenum type, const void *data)
{
   GLuint t;

   p_glGenTextures(1, &t);
   p_glBindTexture(GL_TEXTURE_2D, t);
   p_glTexImage2D(GL_TEXTURE_2D, 0, internal, w, h, 0, format, type, data);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   return t;
}

/* a framebuffer of one texture, of color or of depth alone */
static GLuint
zr_framebuffer(GLuint t, int depth)
{
   GLuint f;

   p_glGenFramebuffers(1, &f);
   p_glBindFramebuffer(GL_FRAMEBUFFER, f);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, t, 0);
   if (depth) {
      p_glDrawBuffer(GL_NONE);
      p_glReadBuffer(GL_NONE);
   }
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("zls: no framebuffer of a %s texture\n", depth ? "depth" : "color");
      return 0;
   }
   return f;
}

/* a plane sloped both ways over the whole depth texture, a little further each round, submitted by
 * what comes after it and not waited for */
static void
zr_plane(GLuint fbo, const struct zr_size *z, unsigned round)
{
   static const float corner[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};

   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glViewport(0, 0, z->w, z->h);
   p_glUseProgram(0);
   p_glClear(GL_DEPTH_BUFFER_BIT);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_LESS);
   p_glBegin(GL_QUADS);
   for (unsigned i = 0; i < 4; i++)
      p_glVertex3f(2.0f * corner[i][0] - 1.0f, 2.0f * corner[i][1] - 1.0f,
                   2.0f * (G21_ZR_BASE + G21_ZR_RISE_S * corner[i][0] + G21_ZR_RISE_T * corner[i][1] +
                           G21_ZR_ROUND_STEP * round) - 1.0f);
   p_glEnd();
   p_glDisable(GL_DEPTH_TEST);
}

/* a full quad into the framebuffer, not waited for */
static void
zr_draw(GLuint fbo, unsigned w, unsigned h, GLuint p)
{
   static const float q[8] = {-1, -1, 1, -1, -1, 1, 1, 1};

   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glViewport(0, 0, w, h);
   p_glUseProgram(p);
   p_glUniform1i(p_glGetUniformLocation(p, "s"), 0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
   p_glEnableVertexAttribArray(0);
   p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   p_glDisableVertexAttribArray(0);
}

/* the driver's own view of the words, written when the depth is read back */
static int
zr_dump(GLuint fbo, const char *name, unsigned *words, unsigned n)
{
   unsigned one;
   size_t got = 0;
   FILE *f;

   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glReadPixels(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, &one);
   if ((f = fopen(name, "rb"))) {
      got = fread(words, sizeof(*words), n, f);
      fclose(f);
   }
   remove(name); /* (a dump that is not written again is noticed) */
   if (got != n)
      printf("zlsread: %u of the %u words are in %s\n", (unsigned)got, n, name);
   return got == n;
}

/* which of the word's bytes each channel has, from the pixels alone: "b0 b1 b2 b3" for the driver's blue first */
static void
zr_order(const unsigned *got, const unsigned *want, unsigned n)
{
   printf("zlsread: bytes 0 to 3 of a word come back in");
   for (unsigned b = 0; b < G21_ZR_BYTES; b++) {
      static const char *name[G21_ZR_BYTES] = {"blue", "green", "red", "alpha"};
      const char *is = "none";

      for (unsigned c = 0; c < G21_ZR_BYTES; c++) {
         unsigned same = 0;

         for (unsigned i = 0; i < n; i++)
            same += ((const unsigned char *)&got[i])[c] == ((const unsigned char *)&want[i])[b];
         if (same == n)
            is = name[c];
      }
      printf(" %s", is);
   }
   printf("\n");
}

static int
case_zlsread(unsigned w, unsigned h)
{
   const char *raw = getenv("SGX_DEPTH_RAW"), *dump = getenv("SGX_DEPTH_RAW_DUMP");
   const unsigned width = raw ? atoi(raw) : 0;
   const struct zr_size z = zr_size(w, h, width ? width : G21_ZR_BLOCK_TEXELS);
   const unsigned n = z.iw * z.ih, m = w * h;
   unsigned *got = malloc(n * sizeof(*got)), *want = malloc(n * sizeof(*want));
   unsigned *before = malloc(n * sizeof(*before)), *px = malloc(m * sizeof(*px));
   GLuint copy = program("#version 120\n"
                         "uniform sampler2D s;\n"
                         "varying vec2 uv;\n"
                         "void main() { gl_FragColor = texture2D(s, uv); }\n");
   GLuint addr = zr_address_program(&z), depth = 0, dfbo = 0, ofbo, afbo;
   unsigned bits = 0, wrong = 0, off = 0;

   if (!got || !want || !before || !px || !copy || !addr || (width && !dump)) {
      printf("zlsread: no memory, program or SGX_DEPTH_RAW_DUMP\n");
      return 0;
   }
   printf("zlsread: %u x %u depth, %u blocks a row, as %u x %u%s\n", w, h, z.across, z.iw, z.ih,
          width ? "" : " (the control: an uploaded texture)");
   ofbo = zr_framebuffer(zr_texture(GL_RGBA, z.iw, z.ih, GL_BGRA, GL_UNSIGNED_BYTE, NULL), 0);
   afbo = zr_framebuffer(zr_texture(GL_RGBA, w, h, GL_BGRA, GL_UNSIGNED_BYTE, NULL), 0);
   if (width) {
      depth = zr_texture(GL_DEPTH_COMPONENT24, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
      dfbo = zr_framebuffer(depth, 1);
   }
   if (!ofbo || !afbo || (width && !dfbo))
      return 0;
   /* every word of the image, the round's plane read by the render after it with nothing in between */
   for (unsigned r = 0; r < G21_ZR_ROUNDS; r++) {
      unsigned bad = 0, stale = 0, moved = 0, first = 0;

      if (width) {
         p_glBindTexture(GL_TEXTURE_2D, depth);
         zr_plane(dfbo, &z, r);
      } else {
         for (unsigned i = 0; i < n; i++) {
            want[i] = (i + r * n) * G21_ZR_HASH;
            want[i] ^= want[i] >> G21_ZR_HASH_FOLD_SHIFT;
         }
         depth = zr_texture(GL_RGBA, z.iw, z.ih, GL_BGRA, GL_UNSIGNED_BYTE, want);
      }
      zr_draw(ofbo, z.iw, z.ih, copy);
      p_glReadPixels(0, 0, z.iw, z.ih, GL_BGRA, GL_UNSIGNED_BYTE, got);
      if (width && !zr_dump(dfbo, dump, want, n))
         return 0;
      for (unsigned i = 0; i < n; i++) {
         bits |= want[i];
         moved += !r || want[i] != before[i];
         if (got[i] == want[i])
            continue;
         if (!bad++)
            first = i;
         stale += r && got[i] == before[i];
      }
      if (!r)
         zr_order(got, want, n);
      printf("zlsread: round %u: %u of %u words wrong, %u of them the round's before\n", r, bad, n, stale);
      if (bad)
         printf("zlsread: first at texel %u, %u: %08x, want %08x\n", first % z.iw, first / z.iw, got[first],
                want[first]);
      /* (the words of a plane that did not reach the buffer would agree too) */
      if (moved < m || !bits) {
         printf("zlsread: only %u words changed: nothing was stored\n", moved);
         wrong++;
      }
      wrong += bad;
      memcpy(before, want, n * sizeof(*want));
      if (!width && r + 1 < G21_ZR_ROUNDS)
         p_glDeleteTextures(1, &depth);
   }
   printf("zlsread: bits seen set: %08x\n", bits);
   /* the pixels in their own order: the address worked out in the program */
   p_glBindTexture(GL_TEXTURE_2D, depth);
   if (width)
      zr_plane(dfbo, &z, G21_ZR_ROUNDS);
   zr_draw(afbo, w, h, addr);
   p_glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, px);
   if (width && !zr_dump(dfbo, dump, want, n))
      return 0;
   {
      unsigned bad = 0, first = 0;

      for (unsigned i = 0; i < m; i++)
         if (px[i] != want[zr_word(&z, i % w, i / w)] && !bad++)
            first = i;
      printf("zlsread: by address: %u of %u pixels wrong\n", bad, m);
      if (bad)
         printf("zlsread: first at pixel %u, %u: %08x, want %08x\n", first % w, first / w, px[first],
                want[zr_word(&z, first % w, first / w)]);
      wrong += bad;
   }
   /* and those words are the depths GL reads back, 24 bits of them */
   if (width) {
      p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
      p_glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, got);
      for (unsigned i = 0; i < m; i++) {
         float d;

         memcpy(&d, &px[i], sizeof(d));
         off += !(fabs(d * G21_ZR_Z24_MAX - (got[i] >> G21_ZR_Z24_UNUSED_SHIFT)) <= G21_ZR_Z24_TOL);
      }
      printf("zlsread: against glReadPixels: %u of %u depths wrong\n", off, m);
   }
   bad_cells += wrong || off;
   free(got), free(want), free(before), free(px);
   return 1;
}

/* the time of a full 800 x 600 draw, waited for, of four programs over a depth texture rendered once:
 * no read, a read at a varying, one at a computed coordinate, and one at the image's address. What
 * they draw means nothing; run with SGX_DEPTH_RAW and without. Never fails */
static int
case_zlstime(unsigned w, unsigned h)
{
   const char *raw = getenv("SGX_DEPTH_RAW"), *in = getenv("SGX_DEPTH_INPLACE");
   const struct zr_size z = zr_size(w, h, raw ? (unsigned)atoi(raw) : G21_ZR_BLOCK_TEXELS);
   const struct {
      const char *name;
      GLuint p;
   } t[] = {
      {"no read", program("#version 120\n"
                          "varying vec2 uv;\n"
                          "void main() { gl_FragColor = vec4(uv, uv); }\n")},
      {"varying", program("#version 120\n"
                          "uniform sampler2D s;\n"
                          "varying vec2 uv;\n"
                          "void main() { gl_FragColor = texture2D(s, uv); }\n")},
      {"computed", program("#version 120\n"
                           "uniform sampler2D s;\n"
                           "varying vec2 uv;\n"
                           "void main() { gl_FragColor = texture2D(s, uv * uv.yx); }\n")},
      {"address", zr_address_program(&z)},
   };
   GLuint depth = zr_texture(GL_DEPTH_COMPONENT24, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   GLuint dfbo = zr_framebuffer(depth, 1);
   GLuint ofbo = zr_framebuffer(zr_texture(GL_RGBA, G21_ZR_TIME_W, G21_ZR_TIME_H, GL_BGRA, GL_UNSIGNED_BYTE, NULL), 0);

   if (!dfbo || !ofbo)
      return 0;
   p_glBindTexture(GL_TEXTURE_2D, depth);
   zr_plane(dfbo, &z, 0);
   for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
      struct timespec a, b;

      if (!t[i].p)
         return 0;
      for (unsigned f = 0; f < G21_ZR_WARMUP + G21_ZR_FRAMES; f++) {
         if (f == G21_ZR_WARMUP)
            clock_gettime(CLOCK_MONOTONIC, &a);
         zr_draw(ofbo, G21_ZR_TIME_W, G21_ZR_TIME_H, t[i].p);
         p_glFinish();
      }
      clock_gettime(CLOCK_MONOTONIC, &b);
      printf("zlstime %s %ux%u: %s: %.2f ms a frame\n", raw ? raw : in && !atoi(in) ? "copy" : "in place", w, h, t[i].name,
             ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) * 1e-6) / G21_ZR_FRAMES);
   }
   return 1;
}

/* depthin and depthinWxH: a rendered depth texture sampled with every wrap, filter and compare, against the
 * depth read back and wrapped here. SGX_DEPTH_INPLACE picks how the driver reads it (in place, or a sampled
 * copy at 0); with SGX_DEPTH_PCF=1 a LINEAR one is expected filtered, else its nearest texel. G21_DEPTHIN="S T
 * F C P" (numbers of the tables below, C -1 for none) draws that one alone, for the simulator.
 * depthinsteady: frames that render the depth and read it, some without anything in it: the programs are made
 * in the first of them (SGX_DEBUG=stats counts them). */
#define G21_DI_OUT_PX     128u
#define G21_DI_SPAN       4.0f   /* the coordinate runs from -1.5 to 2.5 */
#define G21_DI_START      -1.5f
#define G21_DI_EDGE       (1.0f / 128.0f) /* texels: nearer to a texel's edge either one is right */
#define G21_DI_REF        0.5f
#define G21_DI_REF_NEAR   1e-5f
#define G21_DI_FINE       256.0f /* the second channel's scale */
#define G21_DI_TOL        3.0f   /* of 255 */
#define G21_DI_PCF_TOL    6.0f
#define G21_DEPTH_PCF_UNSET_FILTERS 1 /* SGX_DEPTH_PCF unset: the driver filters a LINEAR depth read (SGX_DEPTH_PCF_VAL_DEFAULT) */
#define G21_DI_FRAMES     60u

static const struct {
   const char *name;
   GLenum e;
} di_wrap[] = {{"clamp", GL_CLAMP_TO_EDGE}, {"repeat", GL_REPEAT}, {"mirror", GL_MIRRORED_REPEAT}},
  di_filter[] = {{"nearest", GL_NEAREST}, {"linear", GL_LINEAR}},
  di_func[] = {{"never", GL_NEVER}, {"less", GL_LESS}, {"equal", GL_EQUAL}, {"lequal", GL_LEQUAL},
               {"greater", GL_GREATER}, {"notequal", GL_NOTEQUAL}, {"gequal", GL_GEQUAL}, {"always", GL_ALWAYS}};

#define G21_DI_WRAPS (sizeof(di_wrap) / sizeof(di_wrap[0]))
#define G21_DI_FUNCS (int)(sizeof(di_func) / sizeof(di_func[0]))

static unsigned
di_texel(int i, unsigned n, unsigned wrap)
{
   const int p = 2 * (int)n;

   if (wrap == 0)
      return i < 0 ? 0 : i >= (int)n ? n - 1 : (unsigned)i;
   if (wrap == 1)
      return ((i % (int)n) + n) % n;
   i = ((i % p) + p) % p;
   return i < (int)n ? i : p - 1 - i;
}

static float
di_compare(int f, float ref, float d)
{
   switch (di_func[f].e) {
   case GL_NEVER: return 0.0f;
   case GL_LESS: return ref < d;
   case GL_EQUAL: return ref == d;
   case GL_LEQUAL: return ref <= d;
   case GL_GREATER: return ref > d;
   case GL_NOTEQUAL: return ref != d;
   case GL_GEQUAL: return ref >= d;
   default: return 1.0f;
   }
}

/* one draw's pixels against the reference: the wrong ones */
static unsigned
di_check(const unsigned char *px, const float *depth, unsigned w, unsigned h, const int s[5], int pcf)
{
   const unsigned size[2] = {w, h};
   unsigned bad = 0;

   for (unsigned i = 0; i < G21_DI_OUT_PX * G21_DI_OUT_PX; i++) {
      const unsigned at[2] = {i % G21_DI_OUT_PX, i / G21_DI_OUT_PX};
      const float red = px[i * G21_CHANNELS], green = px[i * G21_CHANNELS + 1];
      float c[2];
      int ok = 0;

      for (unsigned a = 0; a < 2; a++)
         c[a] = ((at[a] + 0.5f) / G21_DI_OUT_PX * G21_DI_SPAN + G21_DI_START) * size[a];
      if (pcf && s[2]) {
         const float bx = floorf(c[0] - 0.5f), by = floorf(c[1] - 0.5f);
         const float f[2] = {c[0] - 0.5f - bx, c[1] - 0.5f - by};
         float sum = 0.0f;
         int near = 0;

         for (unsigned k = 0; k < 4; k++) {
            const float d = depth[di_texel((int)by + (k >> 1), h, s[1]) * w + di_texel((int)bx + (k & 1), w, s[0])];

            near |= fabsf(d - G21_DI_REF) < G21_DI_REF_NEAR;
            sum += (s[3] < 0 ? d : di_compare(s[3], G21_DI_REF, d)) * (k & 1 ? f[0] : 1 - f[0]) *
                   (k >> 1 ? f[1] : 1 - f[1]);
         }
         ok = (near && s[3] >= 0) || fabsf(red - sum * 255.0f) <= G21_DI_PCF_TOL;
      } else {
         for (unsigned k = 0; k < 4 && !ok; k++) {
            const int x = (int)floorf(c[0] + (k & 1 ? G21_DI_EDGE : -G21_DI_EDGE));
            const int y = (int)floorf(c[1] + (k >> 1 ? G21_DI_EDGE : -G21_DI_EDGE));
            const float d = depth[di_texel(y, h, s[1]) * w + di_texel(x, w, s[0])];
            const float fine = (d * G21_DI_FINE - floorf(d * G21_DI_FINE)) * 255.0f;

            if (s[3] >= 0)
               ok = fabsf(d - G21_DI_REF) < G21_DI_REF_NEAR ||
                    fabsf(red - 255.0f * di_compare(s[3], G21_DI_REF, d)) <= 1.0f;
            else
               ok = fabsf(red - d * 255.0f) <= G21_DI_TOL &&
                    (fabsf(green - fine) <= G21_DI_TOL || fabsf(green - fine) >= 255.0f - G21_DI_TOL);
         }
      }
      if (!ok && !bad++)
         printf("depthin: first wrong pixel %u, %u (texels %.3f, %.3f): %g %g\n", at[0], at[1], c[0], c[1], red, green);
   }
   return bad;
}

static void
di_state(GLuint depth, const int s[5])
{
   p_glBindTexture(GL_TEXTURE_2D, depth);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, di_wrap[s[0]].e);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, di_wrap[s[1]].e);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, di_filter[s[2]].e);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, di_filter[s[2]].e);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, s[3] < 0 ? GL_NONE : GL_COMPARE_R_TO_TEXTURE);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, s[3] < 0 ? GL_LEQUAL : di_func[s[3]].e);
}

/* the programs: plain and projected, without a compare and with one */
static int
di_programs(GLuint p[2][2])
{
   static const char *const read[2][2] = {
      {"float d = texture2D(s, st).r;", "float d = shadow2D(s, vec3(st, 0.5)).r;"},
      {"float d = texture2DProj(s, vec3(st, 1.0) * 2.0).r;",
       "float d = shadow2DProj(s, vec4(st, 0.5, 1.0) * 2.0).r;"},
   };

   for (unsigned i = 0; i < 4; i++) {
      char fs[512];

      snprintf(fs, sizeof(fs),
               "#version 120\nuniform sampler2D%s s;\nvarying vec2 uv;\n"
               "void main() {\n   vec2 st = uv * 4.0 - 1.5;\n   %s\n"
               "   gl_FragColor = vec4(d, fract(d * 256.0), 0.0, 1.0);\n}\n", i & 1 ? "Shadow" : "", read[i >> 1][i & 1]);
      if (!(p[i >> 1][i & 1] = program(fs)))
         return 0;
   }
   return 1;
}

static int
case_depthin(unsigned w, unsigned h)
{
   const char *one = getenv("G21_DEPTHIN"), *e = getenv("SGX_DEPTH_PCF");
   const int pcf = e ? atoi(e) != 0 : G21_DEPTH_PCF_UNSET_FILTERS; /* unset: the driver's default, the filter */
   const struct zr_size z = zr_size(w, h, G21_ZR_BLOCK_TEXELS);
   GLuint p[2][2], depth = zr_texture(GL_DEPTH_COMPONENT24, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   GLuint dfbo = zr_framebuffer(depth, 1);
   GLuint ofbo = zr_framebuffer(zr_texture(GL_RGBA, G21_DI_OUT_PX, G21_DI_OUT_PX, GL_RGBA, GL_UNSIGNED_BYTE, NULL), 0);
   unsigned char *px = malloc(G21_DI_OUT_PX * G21_DI_OUT_PX * G21_CHANNELS);
   unsigned *u = malloc(w * h * sizeof(*u)), draws = 0, wrong = 0;
   float *d = malloc(w * h * sizeof(*d));
   int s[5];

   if (!dfbo || !ofbo || !px || !u || !d || !di_programs(p))
      return 0;
   /* what the texture holds, from a render of its own (a read-back changes where the driver has it) */
   p_glBindTexture(GL_TEXTURE_2D, depth);
   zr_plane(dfbo, &z, 0);
   p_glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, u);
   for (unsigned i = 0; i < w * h; i++)
      d[i] = (u[i] >> G21_ZR_Z24_UNUSED_SHIFT) / G21_ZR_Z24_MAX;
   zr_plane(dfbo, &z, 0);
   for (unsigned i = 0; i < G21_DI_WRAPS * G21_DI_WRAPS * 2 * (G21_DI_FUNCS + 1) * 2; i++) {
      s[0] = i % G21_DI_WRAPS;
      s[1] = i / G21_DI_WRAPS % G21_DI_WRAPS;
      s[2] = i / (G21_DI_WRAPS * G21_DI_WRAPS) % 2;
      s[4] = i / (G21_DI_WRAPS * G21_DI_WRAPS * 2) % 2;
      s[3] = (int)(i / (G21_DI_WRAPS * G21_DI_WRAPS * 4)) - 1;
      /* (every pair of wraps without a compare and with <=, the other compares and the projected reads
       * with one wrap both ways) */
      if (s[0] != s[1] && (s[4] || (s[3] >= 0 && di_func[s[3]].e != GL_LEQUAL)))
         continue;
      if (one && (sscanf(one, "%d %d %d %d %d", &s[0], &s[1], &s[2], &s[3], &s[4]) != 5 || i))
         break;
      di_state(depth, s);
      zr_draw(ofbo, G21_DI_OUT_PX, G21_DI_OUT_PX, p[s[4]][s[3] >= 0]);
      p_glReadPixels(0, 0, G21_DI_OUT_PX, G21_DI_OUT_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      draws++;
      const unsigned bad = di_check(px, d, w, h, s, pcf);

      if (bad) {
         printf("depthin %ux%u %s/%s %s %s%s: %u pixels wrong\n", w, h, di_wrap[s[0]].name, di_wrap[s[1]].name,
                di_filter[s[2]].name, s[3] < 0 ? "no compare" : di_func[s[3]].name, s[4] ? " projected" : "", bad);
         wrong++;
      }
   }
   printf("depthin %ux%u: %u of %u draws wrong\n", w, h, wrong, draws);
   bad_cells += wrong;
   free(px), free(u), free(d);
   return 1;
}

/* the mean of the first channel over the output, 0 to 1 */
static float
di_mean(void)
{
   static unsigned char px[G21_DI_OUT_PX * G21_DI_OUT_PX * G21_CHANNELS];
   unsigned sum = 0;

   p_glReadPixels(0, 0, G21_DI_OUT_PX, G21_DI_OUT_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < G21_DI_OUT_PX * G21_DI_OUT_PX; i++)
      sum += px[i * G21_CHANNELS];
   return sum / 255.0f / (G21_DI_OUT_PX * G21_DI_OUT_PX);
}

static int
case_depthinsteady(void)
{
   static const int state[5] = {0, 0, 1, 3, 0}; /* a shadow map's: clamped, LINEAR, <= */
   static const int plain[5] = {0, 0, 0, -1, 0};
   static const float flat[] = {1.0f, 0.0f, 0.25f};
   const struct zr_size z = zr_size(256, 256, G21_ZR_BLOCK_TEXELS);
   GLuint p[2][2], depth = zr_texture(GL_DEPTH_COMPONENT24, z.w, z.h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   GLuint dfbo = zr_framebuffer(depth, 1);
   GLuint out = zr_texture(GL_RGBA, G21_DI_OUT_PX, G21_DI_OUT_PX, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   GLuint ofbo = zr_framebuffer(out, 0), both;
   float first = 0.0f, got;

   if (!dfbo || !ofbo || !di_programs(p))
      return 0;
   for (unsigned f = 0; f < G21_DI_FRAMES; f++) {
      const int empty = f % 5 == 4;

      di_state(depth, state);
      if (empty) {
         p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
         p_glClear(GL_DEPTH_BUFFER_BIT);
      } else {
         zr_plane(dfbo, &z, 0);
      }
      /* (three draws that read it in one frame) */
      for (unsigned k = 0; k < 3; k++)
         zr_draw(ofbo, G21_DI_OUT_PX, G21_DI_OUT_PX, p[0][1]);
      got = di_mean();
      if (!f)
         first = got;
      if (empty ? got != 1.0f : got != first) {
         printf("depthinsteady: frame %u: lit %.4f, want %.4f\n", f, got, empty ? 1.0f : first);
         bad_cells++;
      }
   }
   /* the clamped plane's part that is past 0.5 is lit, and it is neither none nor all of it */
   if (first < 0.1f || first > 0.9f) {
      printf("depthinsteady: %.4f of the picture is lit\n", first);
      bad_cells++;
   }
   di_state(depth, plain);
   for (unsigned i = 0; i < sizeof(flat) / sizeof(flat[0]); i++) {
      p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
      p_glClearDepth(flat[i]);
      p_glClear(GL_DEPTH_BUFFER_BIT);
      zr_draw(ofbo, G21_DI_OUT_PX, G21_DI_OUT_PX, p[0][0]);
      got = di_mean();
      if (fabsf(got - flat[i]) > 1.0f / 255.0f) {
         printf("depthinsteady: cleared to %.2f reads %.4f\n", flat[i], got);
         bad_cells++;
      }
   }
   p_glClearDepth(1.0);
   /* sampled while it is the depth buffer of the same framebuffer, its test off: what was there before */
   zr_plane(dfbo, &z, 0);
   p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
   p_glReadPixels(z.w / 2, z.h / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &first);
   zr_plane(dfbo, &z, 0);
   out = zr_texture(GL_RGBA, z.w, z.h, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   both = zr_framebuffer(out, 0);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
   p_glDisable(GL_DEPTH_TEST);
   p_glBindTexture(GL_TEXTURE_2D, depth);
   p_glDepthMask(GL_FALSE);
   zr_draw(both, z.w, z.h, p[0][0]);
   {
      /* (uv * 4 - 1.5 is 0.5 in the middle) */
      unsigned char c[G21_CHANNELS];

      p_glReadPixels(z.w / 2, z.h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
      if (fabsf(c[0] / 255.0f - first) > 3.0f / 255.0f) {
         printf("depthinsteady: read beside its own depth buffer: %.4f, want %.4f\n", c[0] / 255.0f, first);
         bad_cells++;
      }
   }
   p_glDepthMask(GL_TRUE);
   return 1;
}


/* pcf, pcfWxH, pcfes, pcfesWxH: a depth texture of known depths read with a compare (shadow2D; pcfes:
 * OpenGL ES 2.0's shadow2DEXT), NEAREST and LINEAR, against the same worked out here. Each texel is one of
 * 32 depths (n + 0.5) / 32 in no order, the references multiples of 1/32, so no reference is near a depth.
 * Read from a render (in place) and from an upload (the sampled copy), clamped and repeated, four functions
 * and four references. NEAREST must give the nearest texel's compare. LINEAR is GL's 2 x 2 filter of the
 * four compares, weighted as the bilinear filter; GL leaves its details to the implementation but for the
 * result lying between the four compares, so a LINEAR read is also told apart as the nearest texel's: with
 * SGX_DEPTH_PCF set, the one it says (0: the nearest, else the filter), without it either. G21_PCF="SRC WRAP
 * FILTER FUNC REF" draws one alone (numbers of the tables below), for the simulator. */
#define G21_PCF_W            24u
#define G21_PCF_H            20u
#define G21_PCF_OUT_PX       128u
#define G21_PCF_SPAN         1.5f /* the coordinate runs from -0.25 to 1.25 */
#define G21_PCF_START        -0.25f
#define G21_PCF_STEPS        32u  /* the depths are (n + 0.5) / 32 */
#define G21_PCF_HALF_STEP    0.5f
#define G21_PCF_ROW_MUL      4099u
#define G21_PCF_HASH         2654435761u
#define G21_PCF_HASH_SHIFT   8
#define G21_PCF_TOL          3.0f /* of 255 */
#define G21_PCF_FRAC_LO      8.0f /* a result between these is a fraction */
#define G21_PCF_FRAC_HI      247.0f
#define G21_PCF_EDGE         (1.0f / 64.0f) /* texels: nearer to a texel's edge either one is the nearest */
#define G21_PCF_DEPTH_TOL    1e-4f
#define G21_PCF_U32_ONE      4294967295.0
#define G21_PCF_TRI_VERTS    6u /* a texel's two triangles */
#define G21_PCF_POS          3u
#define G21_PCF_TAPS         4u
#define G21_PCF_SRCS         2u
#define G21_PCF_WRAPS        2u /* di_wrap's clamp and repeat */
#define G21_PCF_FILTERS      2u
#define G21_GL_UNSET         (-1)

static const float pcf_ref[] = {0.25f, 0.5f, 0.625f, 0.8125f};
static const unsigned pcf_func[] = {3, 4, 1, 6}; /* di_func's lequal, greater, less, gequal */
static const char *const pcf_src[G21_PCF_SRCS] = {"rendered", "uploaded"};

#define G21_PCF_REFS  (sizeof(pcf_ref) / sizeof(pcf_ref[0]))
#define G21_PCF_FUNCS (sizeof(pcf_func) / sizeof(pcf_func[0]))

/* texel (x, y)'s depth */
static float
pcf_depth(unsigned x, unsigned y)
{
   unsigned k = (y * G21_PCF_ROW_MUL + x) * G21_PCF_HASH;

   return ((k >> G21_PCF_HASH_SHIFT) % G21_PCF_STEPS + G21_PCF_HALF_STEP) / G21_PCF_STEPS;
}

static GLuint
pcf_link(const char *vs, const char *fs)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[512];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glBindAttribLocation(p, 1, "nrm");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link: %s\n", log);
      return 0;
   }
   return p;
}

/* a framebuffer of a depth texture alone; OpenGL ES has no draw buffer to turn off */
static GLuint
pcf_depth_fbo(GLuint t, int es)
{
   GLuint f;

   if (!es)
      return zr_framebuffer(t, 1);
   p_glGenFramebuffers(1, &f);
   p_glBindFramebuffer(GL_FRAMEBUFFER, f);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, t, 0);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("pcf: no framebuffer of a depth texture\n");
      return 0;
   }
   return f;
}

/* every texel's depth drawn as two triangles of its own, the depth test passing everything */
static void
pcf_render(GLuint fbo, GLuint p, unsigned w, unsigned h)
{
   float *v = malloc(sizeof(float) * w * h * G21_PCF_TRI_VERTS * G21_PCF_POS), *o = v;
   static const unsigned corner[G21_PCF_TRI_VERTS][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};

   if (!v)
      return;
   for (unsigned y = 0; y < h; y++) {
      for (unsigned x = 0; x < w; x++) {
         for (unsigned k = 0; k < G21_PCF_TRI_VERTS; k++) {
            *o++ = 2.0f * (x + corner[k][0]) / w - 1.0f;
            *o++ = 2.0f * (y + corner[k][1]) / h - 1.0f;
            *o++ = 2.0f * pcf_depth(x, y) - 1.0f;
         }
      }
   }
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glViewport(0, 0, w, h);
   p_glUseProgram(p);
   p_glClear(GL_DEPTH_BUFFER_BIT);
   p_glEnable(GL_DEPTH_TEST);
   p_glDepthFunc(GL_ALWAYS);
   p_glVertexAttribPointer(0, G21_PCF_POS, GL_FLOAT, GL_FALSE, 0, v);
   p_glEnableVertexAttribArray(0);
   p_glDrawArrays(GL_TRIANGLES, 0, w * h * G21_PCF_TRI_VERTS);
   p_glDisableVertexAttribArray(0);
   p_glDepthFunc(GL_LESS);
   p_glDisable(GL_DEPTH_TEST);
   p_glFinish();
   free(v);
}

/* what one draw's pixels are: the counts of those right as the filter, as the nearest, within the four
 * compares, those whose four compares differ, and those that are a fraction */
struct pcf_tally {
   unsigned filtered, nearest, within, mixed, frac;
};

static struct pcf_tally
pcf_check(const unsigned char *px, const float *depth, unsigned w, unsigned h, unsigned wrap, unsigned func,
          float ref, const char *what)
{
   const unsigned size[2] = {w, h};
   struct pcf_tally t = {0};
   int first = 1;

   for (unsigned i = 0; i < G21_PCF_OUT_PX * G21_PCF_OUT_PX; i++) {
      const unsigned at[2] = {i % G21_PCF_OUT_PX, i / G21_PCF_OUT_PX};
      const float red = px[i * G21_CHANNELS];
      float c[2], lo = 1.0f, hi = 0.0f, sum = 0.0f;
      int near = 0;

      for (unsigned a = 0; a < 2; a++)
         c[a] = ((at[a] + 0.5f) / G21_PCF_OUT_PX * G21_PCF_SPAN + G21_PCF_START) * size[a];
      const float bx = floorf(c[0] - 0.5f), by = floorf(c[1] - 0.5f);
      const float f[2] = {c[0] - 0.5f - bx, c[1] - 0.5f - by};

      for (unsigned k = 0; k < G21_PCF_TAPS; k++) {
         const float d = depth[di_texel((int)by + (k >> 1), h, wrap) * w + di_texel((int)bx + (k & 1), w, wrap)];
         const float r = di_compare(func, ref, d);

         sum += r * (k & 1 ? f[0] : 1 - f[0]) * (k >> 1 ? f[1] : 1 - f[1]);
         lo = fminf(lo, r);
         hi = fmaxf(hi, r);
      }
      for (unsigned k = 0; k < G21_PCF_TAPS && !near; k++) {
         const int x = (int)floorf(c[0] + (k & 1 ? G21_PCF_EDGE : -G21_PCF_EDGE));
         const int y = (int)floorf(c[1] + (k >> 1 ? G21_PCF_EDGE : -G21_PCF_EDGE));

         near = fabsf(red - 255.0f * di_compare(func, ref, depth[di_texel(y, h, wrap) * w + di_texel(x, w, wrap)])) <=
                G21_PCF_TOL;
      }
      const int filtered = fabsf(red - 255.0f * sum) <= G21_PCF_TOL;

      t.filtered += filtered;
      t.nearest += near;
      t.within += red >= 255.0f * lo - G21_PCF_TOL && red <= 255.0f * hi + G21_PCF_TOL;
      t.mixed += lo != hi;
      t.frac += red > G21_PCF_FRAC_LO && red < G21_PCF_FRAC_HI;
      if (first && !filtered && !near && what) {
         printf("pcf %s: pixel %u, %u (texels %.3f, %.3f): %g, the filter's %.1f, compares %g to %g\n", what,
                at[0], at[1], c[0], c[1], red, 255.0f * sum, 255.0f * lo, 255.0f * hi);
         first = 0;
      }
   }
   return t;
}

static int
case_pcf(unsigned w, unsigned h, int es)
{
   const char *e = getenv("SGX_DEPTH_PCF"), *one = getenv("G21_PCF");
   const int want = e ? atoi(e) != 0 : G21_GL_UNSET; /* LINEAR: 1 the filter, 0 the nearest, unset either */
   const unsigned all = G21_PCF_OUT_PX * G21_PCF_OUT_PX;
   char fs[1024];
   const char *vs = es ? "attribute vec2 pos;\nvarying vec2 uv;\n"
                         "void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n"
                       : "#version 120\nattribute vec2 pos;\nvarying vec2 uv;\n"
                         "void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n";
   const char *zvs = es ? "attribute vec3 pos;\nvoid main() { gl_Position = vec4(pos, 1.0); }\n"
                        : "#version 120\nattribute vec3 pos;\nvoid main() { gl_Position = vec4(pos, 1.0); }\n";
   const char *zfs = es ? "precision mediump float;\nvoid main() { gl_FragColor = vec4(1.0); }\n"
                        : "#version 120\nvoid main() { gl_FragColor = vec4(1.0); }\n";
   GLuint p, zp, tex[G21_PCF_SRCS], dfbo, ofbo;
   unsigned char *px = malloc(all * G21_CHANNELS);
   float *d = malloc(w * h * sizeof(*d));
   unsigned *u = malloc(w * h * sizeof(*u)), draws = 0, wrong = 0;
   int s[5] = {0};

   snprintf(fs, sizeof(fs),
            "%s"
            "uniform sampler2DShadow s;\nuniform float ref;\nvarying vec2 uv;\n"
            "void main() {\n   vec2 st = uv * %.4f + %.4f;\n   float d = %s;\n"
            "   gl_FragColor = vec4(d, 0.0, 0.0, 1.0);\n}\n",
            es ? "#extension GL_EXT_shadow_samplers : require\nprecision highp float;\nprecision mediump sampler2DShadow;\n" : "#version 120\n",
            G21_PCF_SPAN, G21_PCF_START, es ? "shadow2DEXT(s, vec3(st, ref))" : "shadow2D(s, vec3(st, ref)).r");
   if (es && (!p_glGetString(GL_EXTENSIONS) || !strstr((const char *)p_glGetString(GL_EXTENSIONS), "GL_EXT_shadow_samplers"))) {
      printf("pcf: no GL_EXT_shadow_samplers\n");
      return 0;
   }
   p = pcf_link(vs, fs);
   zp = pcf_link(zvs, zfs);
   if (!p || !zp || !px || !d || !u)
      return 0;
   for (unsigned y = 0; y < h; y++)
      for (unsigned x = 0; x < w; x++) {
         d[y * w + x] = pcf_depth(x, y);
         u[y * w + x] = (unsigned)(d[y * w + x] * G21_PCF_U32_ONE);
      }
   tex[0] = zr_texture(es ? GL_DEPTH_COMPONENT : GL_DEPTH_COMPONENT24, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   tex[1] = zr_texture(es ? GL_DEPTH_COMPONENT : GL_DEPTH_COMPONENT24, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, u);
   ofbo = zr_framebuffer(zr_texture(GL_RGBA, G21_PCF_OUT_PX, G21_PCF_OUT_PX, GL_RGBA, GL_UNSIGNED_BYTE, NULL), 0);
   dfbo = pcf_depth_fbo(tex[0], es);
   if (!dfbo || !ofbo)
      return 0;
   p_glBindTexture(GL_TEXTURE_2D, tex[0]);
   pcf_render(dfbo, zp, w, h);
   if (!es) {
      /* (what the render stored; a read-back changes where the driver has it, so it is drawn again) */
      float *got = malloc(w * h * sizeof(*got));
      unsigned off = 0;

      if (!got)
         return 0;
      p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
      p_glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, got);
      for (unsigned i = 0; i < w * h; i++)
         off += !(fabsf(got[i] - d[i]) <= G21_PCF_DEPTH_TOL);
      printf("pcf %ux%u: the render stored %u of %u depths wrong\n", w, h, off, w * h);
      bad_cells += off != 0;
      free(got);
      pcf_render(dfbo, zp, w, h);
   }
   for (unsigned src = 0; src < G21_PCF_SRCS; src++) {
      unsigned lin[3] = {0}; /* LINEAR draws read as the filter, as the nearest, as neither */
      unsigned mixed = 0, frac = 0;

      for (unsigned i = 0; i < G21_PCF_WRAPS * G21_PCF_FILTERS * G21_PCF_FUNCS * G21_PCF_REFS; i++) {
         unsigned wrap = i % G21_PCF_WRAPS, filter = i / G21_PCF_WRAPS % G21_PCF_FILTERS;
         unsigned fn = i / (G21_PCF_WRAPS * G21_PCF_FILTERS) % G21_PCF_FUNCS;
         unsigned r = i / (G21_PCF_WRAPS * G21_PCF_FILTERS * G21_PCF_FUNCS);
         char what[160];

         if (one) {
            if (sscanf(one, "%d %d %d %d %d", &s[0], &s[1], &s[2], &s[3], &s[4]) != 5 || i ||
                (unsigned)s[0] != src)
               break;
            wrap = s[1], filter = s[2], fn = s[3], r = s[4];
         }
         p_glBindTexture(GL_TEXTURE_2D, tex[src]);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, di_wrap[wrap].e);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, di_wrap[wrap].e);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, di_filter[filter].e);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, di_filter[filter].e);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_R_TO_TEXTURE);
         p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, di_func[pcf_func[fn]].e);
         p_glUseProgram(p);
         p_glUniform1f(p_glGetUniformLocation(p, "ref"), pcf_ref[r]);
         zr_draw(ofbo, G21_PCF_OUT_PX, G21_PCF_OUT_PX, p);
         p_glReadPixels(0, 0, G21_PCF_OUT_PX, G21_PCF_OUT_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
         draws++;
         snprintf(what, sizeof(what), "%s%s %ux%u %s %s %s %.4f", es ? "es " : "", pcf_src[src], w, h,
                  di_wrap[wrap].name, di_filter[filter].name, di_func[pcf_func[fn]].name, pcf_ref[r]);
         const struct pcf_tally t = pcf_check(px, d, w, h, wrap, pcf_func[fn], pcf_ref[r], what);
         int bad;

         mixed += t.mixed;
         frac += t.frac;
         if (filter) {
            const int is_f = t.filtered == all, is_n = t.nearest == all;

            lin[is_f ? 0 : is_n ? 1 : 2]++;
            bad = t.within != all || (want == 1 && !is_f) || (want == 0 && !is_n) || (!is_f && !is_n);
         } else {
            bad = t.nearest != all;
         }
         if (bad) {
            printf("pcf %s: wrong: %u of %u pixels the filter's, %u the nearest's, %u within the compares\n", what,
                   t.filtered, all, t.nearest, t.within);
            wrong++;
         }
      }
      printf("pcf %s%s %ux%u: LINEAR read as the 2 x 2 filter in %u draws, as the nearest texel in %u, neither in %u; "
             "%u pixels of four different compares, %u fractions\n",
             es ? "es " : "", pcf_src[src], w, h, lin[0], lin[1], lin[2], mixed, frac);
   }
   printf("pcf %s%ux%u: %u of %u draws wrong\n", es ? "es " : "", w, h, wrong, draws);
   bad_cells += wrong;
   free(px), free(d), free(u);
   return 1;
}

/* pcftimeWxH: the time of a full W x H draw, waited for, over a rendered W x H depth texture (a sloped plane):
 * no read, a plain depth read NEAREST and LINEAR, a compare NEAREST and LINEAR, and a projected compare
 * LINEAR. What they draw means nothing; never fails */
#define G21_PT_FRAMES 60u
#define G21_PT_WARMUP 5u
#define G21_PT_PROGRAMS 4u

static int
case_pcftime(unsigned w, unsigned h)
{
   static const char *const body[G21_PT_PROGRAMS] = {
      "uniform sampler2D s;\nvarying vec2 uv;\nvoid main() { gl_FragColor = vec4(uv, uv); }\n",
      "uniform sampler2D s;\nvarying vec2 uv;\nvoid main() { gl_FragColor = texture2D(s, uv); }\n",
      "uniform sampler2DShadow s;\nvarying vec2 uv;\n"
      "void main() { gl_FragColor = shadow2D(s, vec3(uv, 0.5)); }\n",
      "uniform sampler2DShadow s;\nvarying vec2 uv;\n"
      "void main() { gl_FragColor = shadow2DProj(s, vec4(uv, 0.5, 1.0) * 2.0); }\n",
   };
   static const struct {
      const char *name;
      unsigned prog;
      int filter, compare;
   } t[] = {
      {"no read", 0, 0, 0},
      {"depth read nearest", 1, 0, 0},
      {"depth read linear", 1, 1, 0},
      {"compare nearest", 2, 0, 1},
      {"compare linear", 2, 1, 1},
      {"projected compare nearest", 3, 0, 1},
      {"projected compare linear", 3, 1, 1},
   };
   const char *in = getenv("SGX_DEPTH_INPLACE"), *e = getenv("SGX_DEPTH_PCF");
   const struct zr_size z = zr_size(w, h, G21_ZR_BLOCK_TEXELS);
   GLuint p[G21_PT_PROGRAMS];
   GLuint depth = zr_texture(GL_DEPTH_COMPONENT24, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   GLuint dfbo = zr_framebuffer(depth, 1);
   GLuint ofbo = zr_framebuffer(zr_texture(GL_RGBA, w, h, GL_RGBA, GL_UNSIGNED_BYTE, NULL), 0);

   if (!dfbo || !ofbo)
      return 0;
   for (unsigned i = 0; i < G21_PT_PROGRAMS; i++) {
      char fs[512];

      snprintf(fs, sizeof(fs), "#version 120\n%s", body[i]);
      if (!(p[i] = program(fs)))
         return 0;
   }
   p_glBindTexture(GL_TEXTURE_2D, depth);
   zr_plane(dfbo, &z, 0);
   for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
      struct timespec a, b;

      p_glBindTexture(GL_TEXTURE_2D, depth);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, di_filter[t[i].filter].e);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, di_filter[t[i].filter].e);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, t[i].compare ? GL_COMPARE_R_TO_TEXTURE : GL_NONE);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
      for (unsigned f = 0; f < G21_PT_WARMUP + G21_PT_FRAMES; f++) {
         if (f == G21_PT_WARMUP)
            clock_gettime(CLOCK_MONOTONIC, &a);
         zr_draw(ofbo, w, h, p[t[i].prog]);
         p_glFinish();
      }
      clock_gettime(CLOCK_MONOTONIC, &b);
      printf("pcftime %s pcf=%s %ux%u: %s: %.2f ms a frame\n", in && !atoi(in) ? "copy" : "in place", e ? e : "-", w, h,
             t[i].name, ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) * 1e-6) / G21_PT_FRAMES);
   }
   return 1;
}

/* pcfscene, pcfsceneN: a shadow-mapped scene, frames of a depth pass into an N x N depth texture (1024) from
 * a light and a lit pass of 800 x 600 that samples it with shadow2DProj, compare NEAREST then LINEAR, a frame
 * waited for. Prints the time of a whole frame and how much of the picture is lit. Fails if a frame's picture
 * differs from the first one's, or NEAREST's and LINEAR's lit parts differ by more than a little */
#define G21_PS_MAP         1024u
#define G21_PS_W           800u
#define G21_PS_H           600u
#define G21_PS_FRAMES      60u
#define G21_PS_WARMUP      5u
#define G21_PS_GRID        3      /* boxes a side */
#define G21_PS_BOX_STEP    2.0f   /* apart */
#define G21_PS_BOX_HALF    0.4f
#define G21_PS_BOX_TALL    0.6f   /* the first box's height, and how much each next one adds */
#define G21_PS_BOX_RISE    0.1f
#define G21_PS_GROUND      4.0f   /* the ground's half side */
#define G21_PS_FACES       6u
#define G21_PS_FACE_VERTS  6u
#define G21_PS_VERT_FLOATS 6u     /* position, normal */
#define G21_PS_LIGHT_FAR   8.0f   /* the light's distance from the middle */
#define G21_PS_LIGHT_HALF  6.0f   /* its box's half side */
#define G21_PS_LIGHT_NEAR  1.0f
#define G21_PS_LIGHT_DEPTH 16.0f
#define G21_PS_FOVY_DEG    45.0f
#define G21_PS_CAM_NEAR    1.0f
#define G21_PS_CAM_FAR     30.0f
#define G21_PS_CAM_UP      6.0f
#define G21_PS_CAM_BACK    9.0f
#define G21_PS_LIT_TOL     0.02f  /* of the picture: NEAREST against LINEAR */
#define G21_PS_LIT_MIN     0.1f
#define G21_PS_LIT_MAX     0.95f
#define G21_PS_DEG_TO_RAD  0.017453292519943295
#define G21_MAT            16

static const float ps_light_dir[3] = {0.5f, 1.0f, 0.3f};

/* column-major: r = a b */
static void
ps_mul(float *r, const float *a, const float *b)
{
   float t[G21_MAT];

   for (unsigned c = 0; c < 4; c++)
      for (unsigned i = 0; i < 4; i++) {
         t[c * 4 + i] = 0.0f;
         for (unsigned k = 0; k < 4; k++)
            t[c * 4 + i] += a[k * 4 + i] * b[c * 4 + k];
      }
   memcpy(r, t, sizeof(t));
}

static void
ps_norm(float *v)
{
   const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

   v[0] /= l, v[1] /= l, v[2] /= l;
}

static void
ps_look(float *m, const float eye[3], const float up_in[3])
{
   float f[3] = {-eye[0], -eye[1], -eye[2]}, up[3] = {up_in[0], up_in[1], up_in[2]}, s[3], u[3];

   ps_norm(f);
   s[0] = f[1] * up[2] - f[2] * up[1], s[1] = f[2] * up[0] - f[0] * up[2], s[2] = f[0] * up[1] - f[1] * up[0];
   ps_norm(s);
   u[0] = s[1] * f[2] - s[2] * f[1], u[1] = s[2] * f[0] - s[0] * f[2], u[2] = s[0] * f[1] - s[1] * f[0];
   memset(m, 0, sizeof(float) * G21_MAT);
   for (unsigned i = 0; i < 3; i++) {
      m[i * 4 + 0] = s[i];
      m[i * 4 + 1] = u[i];
      m[i * 4 + 2] = -f[i];
   }
   m[12] = -(s[0] * eye[0] + s[1] * eye[1] + s[2] * eye[2]);
   m[13] = -(u[0] * eye[0] + u[1] * eye[1] + u[2] * eye[2]);
   m[14] = f[0] * eye[0] + f[1] * eye[1] + f[2] * eye[2];
   m[15] = 1.0f;
}

/* a box of half sides hx, hy, hz at (x, y, z) into v: its six faces, each two triangles */
static float *
ps_box(float *v, float x, float y, float z, float hx, float hy, float hz)
{
   static const float n[G21_PS_FACES][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
   static const float q[G21_PS_FACE_VERTS][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};

   for (unsigned f = 0; f < G21_PS_FACES; f++) {
      const unsigned a = f / 2, b = (a + 1) % 3, c = (a + 2) % 3;

      for (unsigned k = 0; k < G21_PS_FACE_VERTS; k++) {
         float p[3];

         p[a] = n[f][a];
         p[b] = q[k][0];
         p[c] = q[k][1];
         *v++ = x + p[0] * hx, *v++ = y + p[1] * hy, *v++ = z + p[2] * hz;
         *v++ = n[f][0], *v++ = n[f][1], *v++ = n[f][2];
      }
   }
   return v;
}

/* the picture's mean red, 0 to 1, and whether it is the same as before (before NULL: kept) */
static float
ps_lit(unsigned char *px, unsigned char *before, unsigned *changed)
{
   unsigned long sum = 0;

   p_glReadPixels(0, 0, G21_PS_W, G21_PS_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < G21_PS_W * G21_PS_H; i++) {
      sum += px[i * G21_CHANNELS];
      if (before)
         *changed += px[i * G21_CHANNELS] != before[i * G21_CHANNELS];
   }
   return sum / 255.0f / (G21_PS_W * G21_PS_H);
}

static int
case_pcfscene(unsigned n)
{
   const unsigned boxes = G21_PS_GRID * G21_PS_GRID;
   const unsigned verts = (boxes + 1) * G21_PS_FACES * G21_PS_FACE_VERTS;
   float *v = malloc(sizeof(float) * verts * G21_PS_VERT_FLOATS), *o = v;
   unsigned char *px = malloc(G21_PS_W * G21_PS_H * G21_CHANNELS), *first = malloc(G21_PS_W * G21_PS_H * G21_CHANNELS);
   float light[G21_MAT], lproj[G21_MAT] = {0}, cam[G21_MAT], cproj[G21_MAT] = {0}, lvp[G21_MAT], cvp[G21_MAT];
   float bias[G21_MAT] = {0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0.5f, 0, 0.5f, 0.5f, 0.5f, 1.0f}, tex[G21_MAT];
   float ldir[3] = {ps_light_dir[0], ps_light_dir[1], ps_light_dir[2]}, leye[3];
   static const float up[3] = {0, 1, 0};
   const float ceye[3] = {0, G21_PS_CAM_UP, G21_PS_CAM_BACK};
   float lit[2] = {0};
   char fs[1024];
   GLuint zp, lp, depth, dfbo, ofbo, rb;
   int ok = 1;

   if (!v || !px || !first)
      return 0;
   /* the ground, a flat box, and the boxes on it */
   o = ps_box(o, 0, -G21_PS_BOX_HALF / 4, 0, G21_PS_GROUND, G21_PS_BOX_HALF / 4, G21_PS_GROUND);
   for (unsigned b = 0; b < boxes; b++) {
      const float tall = G21_PS_BOX_TALL + G21_PS_BOX_RISE * b;

      o = ps_box(o, ((int)(b % G21_PS_GRID) - 1) * G21_PS_BOX_STEP, tall / 2,
                 ((int)(b / G21_PS_GRID) - 1) * G21_PS_BOX_STEP, G21_PS_BOX_HALF, tall / 2, G21_PS_BOX_HALF);
   }
   ps_norm(ldir);
   for (unsigned i = 0; i < 3; i++)
      leye[i] = ldir[i] * G21_PS_LIGHT_FAR;
   ps_look(light, leye, up);
   lproj[0] = lproj[5] = 1.0f / G21_PS_LIGHT_HALF;
   lproj[10] = -2.0f / (G21_PS_LIGHT_DEPTH - G21_PS_LIGHT_NEAR);
   lproj[14] = -(G21_PS_LIGHT_DEPTH + G21_PS_LIGHT_NEAR) / (G21_PS_LIGHT_DEPTH - G21_PS_LIGHT_NEAR);
   lproj[15] = 1.0f;
   ps_mul(lvp, lproj, light);
   ps_mul(tex, bias, lvp);
   ps_look(cam, ceye, up);
   {
      const float f = 1.0f / tanf(G21_PS_FOVY_DEG * G21_PS_DEG_TO_RAD / 2);

      cproj[0] = f * G21_PS_H / G21_PS_W;
      cproj[5] = f;
      cproj[10] = (G21_PS_CAM_FAR + G21_PS_CAM_NEAR) / (G21_PS_CAM_NEAR - G21_PS_CAM_FAR);
      cproj[11] = -1.0f;
      cproj[14] = 2.0f * G21_PS_CAM_FAR * G21_PS_CAM_NEAR / (G21_PS_CAM_NEAR - G21_PS_CAM_FAR);
   }
   ps_mul(cvp, cproj, cam);
   zp = pcf_link("#version 120\nuniform mat4 mvp;\nattribute vec3 pos;\n"
                 "void main() { gl_Position = mvp * vec4(pos, 1.0); }\n",
                 "#version 120\nvoid main() { gl_FragColor = vec4(1.0); }\n");
   snprintf(fs, sizeof(fs),
            "#version 120\nuniform sampler2DShadow s;\nvarying vec4 lp;\nvarying float lit;\n"
            "void main() {\n"
            "   float sh = shadow2DProj(s, lp - vec4(0.0, 0.0, 0.004 * lp.w, 0.0)).r;\n"
            "   gl_FragColor = vec4(vec3(0.2 + 0.8 * lit * sh), 1.0);\n}\n");
   lp = pcf_link("#version 120\nuniform mat4 mvp, light;\nuniform vec4 dir;\nattribute vec3 pos;\nattribute vec3 nrm;\n"
                 "varying vec4 lp;\nvarying float lit;\n"
                 "void main() {\n   lp = light * vec4(pos, 1.0);\n   lit = max(dot(nrm, dir.xyz), 0.0);\n"
                 "   gl_Position = mvp * vec4(pos, 1.0);\n}\n",
                 fs);
   depth = zr_texture(GL_DEPTH_COMPONENT24, n, n, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   dfbo = zr_framebuffer(depth, 1);
   ofbo = zr_framebuffer(zr_texture(GL_RGBA, G21_PS_W, G21_PS_H, GL_RGBA, GL_UNSIGNED_BYTE, NULL), 0);
   if (!zp || !lp || !dfbo || !ofbo)
      return 0;
   p_glGenRenderbuffers(1, &rb);
   p_glBindRenderbuffer(GL_RENDERBUFFER, rb);
   p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, G21_PS_W, G21_PS_H);
   p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("pcfscene: no framebuffer of color and depth\n");
      return 0;
   }
   p_glUseProgram(zp);
   p_glUniformMatrix4fv(p_glGetUniformLocation(zp, "mvp"), 1, GL_FALSE, lvp);
   p_glUseProgram(lp);
   p_glUniformMatrix4fv(p_glGetUniformLocation(lp, "mvp"), 1, GL_FALSE, cvp);
   p_glUniformMatrix4fv(p_glGetUniformLocation(lp, "light"), 1, GL_FALSE, tex);
   p_glUniform4f(p_glGetUniformLocation(lp, "dir"), ldir[0], ldir[1], ldir[2], 0.0f);
   p_glUniform1i(p_glGetUniformLocation(lp, "s"), 0);
   p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(float) * G21_PS_VERT_FLOATS, v);
   p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(float) * G21_PS_VERT_FLOATS, v + 3);
   p_glEnableVertexAttribArray(0);
   p_glEnableVertexAttribArray(1);
   for (unsigned filter = 0; filter < G21_PCF_FILTERS; filter++) {
      struct timespec a, b;
      unsigned changed = 0;

      p_glBindTexture(GL_TEXTURE_2D, depth);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, di_filter[filter].e);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, di_filter[filter].e);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_R_TO_TEXTURE);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
      for (unsigned f = 0; f < G21_PS_WARMUP + G21_PS_FRAMES; f++) {
         if (f == G21_PS_WARMUP)
            clock_gettime(CLOCK_MONOTONIC, &a);
         p_glEnable(GL_DEPTH_TEST);
         p_glDepthFunc(GL_LESS);
         p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
         p_glViewport(0, 0, n, n);
         p_glClear(GL_DEPTH_BUFFER_BIT);
         p_glUseProgram(zp);
         p_glDrawArrays(GL_TRIANGLES, 0, verts);
         p_glBindFramebuffer(GL_FRAMEBUFFER, ofbo);
         p_glViewport(0, 0, G21_PS_W, G21_PS_H);
         p_glClearColor(0, 0, 0, 1);
         p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
         p_glUseProgram(lp);
         p_glDrawArrays(GL_TRIANGLES, 0, verts);
         p_glFinish();
      }
      clock_gettime(CLOCK_MONOTONIC, &b);
      p_glDisable(GL_DEPTH_TEST);
      lit[filter] = ps_lit(px, NULL, NULL);
      printf("pcfscene %u: compare %s: %.2f ms a frame, %.4f of the picture lit\n", n, di_filter[filter].name,
             ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) * 1e-6) / G21_PS_FRAMES, lit[filter]);
      /* (one more frame, the same picture) */
      memcpy(first, px, G21_PS_W * G21_PS_H * G21_CHANNELS);
      p_glEnable(GL_DEPTH_TEST);
      p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
      p_glViewport(0, 0, n, n);
      p_glClear(GL_DEPTH_BUFFER_BIT);
      p_glUseProgram(zp);
      p_glDrawArrays(GL_TRIANGLES, 0, verts);
      p_glBindFramebuffer(GL_FRAMEBUFFER, ofbo);
      p_glViewport(0, 0, G21_PS_W, G21_PS_H);
      p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      p_glUseProgram(lp);
      p_glDrawArrays(GL_TRIANGLES, 0, verts);
      p_glDisable(GL_DEPTH_TEST);
      ps_lit(px, first, &changed);
      if (changed) {
         printf("pcfscene %u: compare %s: %u pixels differ from the frame before\n", n, di_filter[filter].name, changed);
         ok = 0;
      }
   }
   p_glDisableVertexAttribArray(0);
   p_glDisableVertexAttribArray(1);
   if (fabsf(lit[0] - lit[1]) > G21_PS_LIT_TOL || lit[0] < G21_PS_LIT_MIN || lit[0] > G21_PS_LIT_MAX) {
      printf("pcfscene %u: lit %.4f nearest, %.4f linear\n", n, lit[0], lit[1]);
      ok = 0;
   }
   bad_cells += !ok;
   free(v), free(px), free(first);
   return 1;
}

/* an ES 3 program of vs and fs, its attributes pos at 0 and id at 1; 0 if it doesn't link */
static GLuint
es3_program(const char *vs, const char *fs)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glBindAttribLocation(p, 1, "id");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok)
      printf("link failed\n");
   return ok ? p : 0;
}

/* Transform feedback (an ES 3 context with SGX_ES3=1): what the vertex program worked out comes back
 * from the buffers as the same worked out here. Interleaved and in a buffer each, drawn and with
 * GL_RASTERIZER_DISCARD, as points, lines and triangles, instanced, appended after a pause, past the
 * hardware's index limit, with the written primitives' query; and the captured buffer used at once
 * as vertices and as indices, whose device copy and kept range are old then */
#define XFB_FUNCS(X)                                                                           \
   X(void, glTransformFeedbackVaryings, (GLuint, GLsizei, const GLchar *const *, GLenum))      \
   X(void, glBeginTransformFeedback, (GLenum))                                                 \
   X(void, glEndTransformFeedback, (void))                                                     \
   X(void, glPauseTransformFeedback, (void))                                                   \
   X(void, glResumeTransformFeedback, (void))                                                  \
   X(void, glGenBuffers, (GLsizei, GLuint *))                                                  \
   X(void, glBindBuffer, (GLenum, GLuint))                                                     \
   X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                           \
   X(void, glBindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr))                  \
   X(void *, glMapBufferRange, (GLenum, GLintptr, GLsizeiptr, GLbitfield))                     \
   X(GLboolean, glUnmapBuffer, (GLenum))                                                       \
   X(void, glDrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei))                           \
   X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))                            \
   X(void, glDisableVertexAttribArray, (GLuint))
XFB_FUNCS(G21_DECL)

#define XFB_BUFFERS    4u
#define XFB_WORDS      14u   /* a vertex's: value 3, whole 2, half 1, pair[2] 4, gl_Position 4 */
#define XFB_GUARD      0xa5a5a5a5u
#define XFB_GUARD_WORDS 16u  /* before and after what a buffer's range holds */
#define XFB_VERTS      1536u
#define XFB_BIG_VERTS  70001u /* past 16-bit indices */
#define XFB_WORD_BYTES 4u
#define XFB_INSTANCE_STEP 1000

/* each output's words, and the buffer it has when they are separate */
static const unsigned xfb_words[XFB_BUFFERS + 1] = {3, 2, 1, 4, 4};
static const char *const xfb_names[XFB_BUFFERS + 1] = {"value", "whole", "half_id", "pair", "gl_Position"};

static uint32_t
xfb_f(float f)
{
   uint32_t u;

   memcpy(&u, &f, sizeof(u));
   return u;
}

/* the words of vertex v of instance inst, whose attribute holds id */
static void
xfb_expect(unsigned v, unsigned inst, float id, uint32_t w[XFB_WORDS])
{
   const uint32_t want[XFB_WORDS] = {
      xfb_f(id), xfb_f(id * 2.0f + 1.0f), xfb_f(-id),
      v, inst * XFB_INSTANCE_STEP + 7,
      xfb_f(id * 0.5f),
      xfb_f(id + 0.25f), xfb_f(3.0f), xfb_f(id * 4.0f), xfb_f(id + 8.0f),
      xfb_f(id * 0.0009765625f), xfb_f(0.5f), xfb_f(0.0f), xfb_f(1.0f),
   };

   memcpy(w, want, sizeof(want));
}

static GLuint
xfb_program(const char *vs, const char *fs, const char *const *names, unsigned n, GLenum mode)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[512];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "id");
   p_glTransformFeedbackVaryings(p, n, names, mode);
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("xfb: link failed: %s\n", log);
   }
   return ok ? p : 0;
}

/* one capture: verts vertices from first on of mode, instances times, pieces draws with a pause
 * between them, into n_buf buffers; every word of them checked, with the guards around */
static void
xfb_check(const char *what, GLuint prog, GLenum mode, unsigned first, unsigned verts, unsigned instances,
          unsigned pieces, unsigned n_buf, int discard)
{
   const unsigned total = verts * instances * pieces;
   const unsigned per = mode == GL_TRIANGLES ? 3 : mode == GL_LINES ? 2 : 1;
   GLuint buf[XFB_BUFFERS], q, written = 0;
   unsigned wrong = 0, guards = 0, shown = 0;

   p_glGenBuffers(n_buf, buf);
   p_glGenQueries(1, &q);
   for (unsigned b = 0; b < n_buf; b++) {
      const unsigned words = (n_buf == 1 ? XFB_WORDS : xfb_words[b]) * total;
      uint32_t *init = malloc((words + 2 * XFB_GUARD_WORDS) * XFB_WORD_BYTES);

      for (unsigned k = 0; k < words + 2 * XFB_GUARD_WORDS; k++)
         init[k] = XFB_GUARD;
      p_glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buf[b]);
      p_glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, (words + 2 * XFB_GUARD_WORDS) * XFB_WORD_BYTES, init,
                     GL_DYNAMIC_READ);
      p_glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, b, buf[b], XFB_GUARD_WORDS * XFB_WORD_BYTES,
                          words * XFB_WORD_BYTES);
      free(init);
   }
   p_glUseProgram(prog);
   if (discard)
      p_glEnable(GL_RASTERIZER_DISCARD);
   p_glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q);
   p_glBeginTransformFeedback(mode);
   for (unsigned d = 0; d < pieces; d++) {
      if (d) {
         /* a draw while paused is not captured */
         p_glPauseTransformFeedback();
         p_glDrawArrays(mode, 0, per);
         p_glResumeTransformFeedback();
      }
      if (instances > 1)
         p_glDrawArraysInstanced(mode, first, verts, instances);
      else
         p_glDrawArrays(mode, first, verts);
   }
   p_glEndTransformFeedback();
   p_glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
   p_glDisable(GL_RASTERIZER_DISCARD);
   p_glGetQueryObjectuiv(q, GL_QUERY_RESULT, &written);

   for (unsigned b = 0, at = 0; b < n_buf; at += xfb_words[b], b++) {
      const unsigned stride = n_buf == 1 ? XFB_WORDS : xfb_words[b];
      const unsigned words = stride * total;

      p_glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buf[b]);
      const uint32_t *got = p_glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0,
                                               (words + 2 * XFB_GUARD_WORDS) * XFB_WORD_BYTES,
                                               GL_MAP_READ_BIT);

      if (!got) {
         printf("xfb %s: no map\n", what);
         bad_cells++;
         return;
      }
      for (unsigned k = 0; k < XFB_GUARD_WORDS; k++)
         guards += (got[k] != XFB_GUARD) + (got[XFB_GUARD_WORDS + words + k] != XFB_GUARD);
      for (unsigned n = 0; n < total; n++) {
         const unsigned v = first + n % verts, inst = n / verts % instances;
         uint32_t want[XFB_WORDS];

         xfb_expect(v, inst, (float)v, want);
         for (unsigned k = 0; k < stride; k++) {
            const uint32_t g = got[XFB_GUARD_WORDS + n * stride + k];

            if (g == want[at + k])
               continue;
            if (!wrong++ || shown < 4) {
               printf("xfb %s: vertex %u buffer %u word %u: 0x%08x, want 0x%08x\n", what, n, b, k, g,
                      want[at + k]);
               shown++;
            }
         }
      }
      p_glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER);
   }
   printf("xfb %s: %u vertices, %u words wrong, %u guard words changed, %u primitives written (want %u)\n",
          what, total, wrong, guards, written, total / per);
   bad_cells += wrong || guards || written != total / per;
   for (unsigned b = 0; b < n_buf; b++)
      p_glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, b, 0, 0, 0);
   p_glDeleteQueries(1, &q);
}

#define XFB_LONG_VERTS_ENV "XFB_LONG_VERTS"
#define XFB_LONG_TIMES_ENV "XFB_LONG_TIMES"

static unsigned
xfb_env(const char *name, unsigned def)
{
   const char *v = getenv(name);

   return v ? strtoul(v, NULL, 0) : def;
}

/* every pixel is color (R, G, B) */
static void
xfb_pixels(const char *what, unsigned r, unsigned g, unsigned b)
{
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   unsigned wrong = 0;

   p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (unsigned i = 0; i < G21_SIZE_PX * G21_SIZE_PX; i++) {
      const unsigned char *c = px + i * G21_CHANNELS;

      wrong += c[0] != r || c[1] != g || c[2] != b;
   }
   printf("xfb %s: %u pixels wrong, the middle one %02x%02x%02x\n", what, wrong,
          px[(G21_SIZE_PX / 2 * G21_SIZE_PX + G21_SIZE_PX / 2) * G21_CHANNELS],
          px[(G21_SIZE_PX / 2 * G21_SIZE_PX + G21_SIZE_PX / 2) * G21_CHANNELS + 1],
          px[(G21_SIZE_PX / 2 * G21_SIZE_PX + G21_SIZE_PX / 2) * G21_CHANNELS + 2]);
   bad_cells += wrong != 0;
}

#define XFB_HEAD "#version 300 es\n"
#define XFB_COLOR_FS                                                                              \
   XFB_HEAD "precision highp float;\nuniform float red;\nout vec4 color;\n"                       \
            "void main() { color = vec4(red, 1.0 - red, 0.0, 1.0); }\n"

static int
case_xfb(void)
{
   static const char *vs =
      XFB_HEAD "in float id;\n"
               "out highp vec3 value;\n"
               "flat out highp ivec2 whole;\n"
               "out highp float half_id;\n"
               "out highp vec2 pair[2];\n"
               "void main() {\n"
               "   value = vec3(id, id * 2.0 + 1.0, -id);\n"
               "   whole = ivec2(gl_VertexID, gl_InstanceID * 1000 + 7);\n"
               "   half_id = id * 0.5;\n"
               "   pair[0] = vec2(id + 0.25, 3.0);\n"
               "   pair[1] = vec2(id * 4.0, id + 8.0);\n"
               "   gl_PointSize = 1.0;\n"
               "   gl_Position = vec4(id * 0.0009765625, 0.5, 0.0, 1.0);\n"
               "}\n";
   static const char *fs =
      XFB_HEAD "precision highp float;\n"
               "in highp vec3 value;\n"
               "flat in highp ivec2 whole;\n"
               "out vec4 color;\n"
               "void main() { color = vec4(value.x, float(whole.x), 0.0, 1.0); }\n";
   /* the corner of a quad, or its index; two quads, the second one the whole view */
   static const char *corner_vs =
      XFB_HEAD "in float id;\n"
               "uniform float size;\n"
               "out highp vec2 corner;\n"
               "void main() {\n"
               "   corner = (vec2(mod(id, 2.0), floor(id * 0.5)) * 2.0 - 1.0) * size;\n"
               "   gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
               "}\n";
   static const char *index_vs =
      XFB_HEAD "in float id;\n"
               "flat out highp int index;\n"
               "void main() { index = gl_VertexID + 4; gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }\n";
   static const char *draw_vs =
      XFB_HEAD "in vec2 id;\nvoid main() { gl_Position = vec4(id, 0.0, 1.0); }\n";
   static const float quads[16] = {5, 5, 6, 5, 5, 6, 6, 6, -1, -1, 1, -1, -1, 1, 1, 1};
   static const uint32_t first_indices[4] = {0, 1, 2, 3};
   static const char *const corner_name[] = {"corner"}, *const index_name[] = {"index"};
   float *ids = malloc(XFB_BIG_VERTS * sizeof(*ids));
   GLuint prog, buf[2];

   XFB_FUNCS(G21_LOAD)
   for (unsigned v = 0; v < XFB_BIG_VERTS; v++)
      ids[v] = (float)v;
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, 0, ids);
   p_glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
   p_glClear(GL_COLOR_BUFFER_BIT);
   prog = xfb_program(vs, fs, xfb_names, XFB_BUFFERS + 1, GL_INTERLEAVED_ATTRIBS);
   if (!prog)
      return 0;
   xfb_check("interleaved points", prog, GL_POINTS, 0, XFB_VERTS, 1, 1, 1, 1);
   xfb_check("interleaved triangles, drawn", prog, GL_TRIANGLES, 3, XFB_VERTS, 1, 1, 1, 0);
   xfb_check("interleaved lines, instanced", prog, GL_LINES, 0, 64, 5, 1, 1, 1);
   xfb_check("interleaved, a pause", prog, GL_TRIANGLES, 0, 300, 1, 3, 1, 0);
   xfb_check("interleaved, long", prog, GL_POINTS, 0, XFB_BIG_VERTS, 1, 1, 1, 1);
   prog = xfb_program(vs, fs, xfb_names, XFB_BUFFERS, GL_SEPARATE_ATTRIBS);
   if (!prog)
      return 0;
   xfb_check("separate points, drawn", prog, GL_POINTS, 5, XFB_VERTS, 1, 1, XFB_BUFFERS, 0);
   xfb_check("separate triangles", prog, GL_TRIANGLES, 0, XFB_VERTS, 1, 2, XFB_BUFFERS, 1);

   /* a vertex buffer drawn from, captured into and drawn from again: green corners first (outside
    * the view, so the clear stays), then the capture's */
   const GLuint corner = xfb_program(corner_vs, XFB_COLOR_FS, corner_name, 1, GL_INTERLEAVED_ATTRIBS);
   const GLuint index = xfb_program(index_vs, XFB_COLOR_FS, index_name, 1, GL_INTERLEAVED_ATTRIBS);
   const GLuint draw = es3_program(draw_vs, XFB_COLOR_FS);

   if (!corner || !index || !draw)
      return 0;
   p_glBindAttribLocation(draw, 0, "id");
   p_glLinkProgram(draw);
   p_glGenBuffers(2, buf);
   p_glBindBuffer(GL_ARRAY_BUFFER, buf[0]);
   p_glBufferData(GL_ARRAY_BUFFER, sizeof(quads), quads, GL_DYNAMIC_DRAW);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
   p_glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
   p_glClear(GL_COLOR_BUFFER_BIT);
   p_glUseProgram(draw);
   p_glUniform1f(p_glGetUniformLocation(draw, "red"), 1.0f);
   p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   xfb_pixels("a quad outside the view", 0, 0, G21_FULL);
   p_glBindBuffer(GL_ARRAY_BUFFER, 0);
   p_glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, 0, ids);
   p_glUseProgram(corner);
   p_glUniform1f(p_glGetUniformLocation(corner, "size"), 1.0f);
   p_glEnable(GL_RASTERIZER_DISCARD);
   p_glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buf[0], 0, sizeof(quads) / 2);
   p_glBeginTransformFeedback(GL_POINTS);
   p_glDrawArrays(GL_POINTS, 0, 4);
   p_glEndTransformFeedback();
   p_glDisable(GL_RASTERIZER_DISCARD);
   p_glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0, 0, 0);
   p_glBindBuffer(GL_ARRAY_BUFFER, buf[0]);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
   p_glUseProgram(draw);
   p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   xfb_pixels("the captured corners", G21_FULL, 0, 0);

   /* the same of an index buffer: its range was 0 to 3, and 4 to 7 after the capture */
   p_glBufferData(GL_ARRAY_BUFFER, sizeof(quads), quads, GL_DYNAMIC_DRAW);
   p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf[1]);
   p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(first_indices), first_indices, GL_DYNAMIC_DRAW);
   p_glUniform1f(p_glGetUniformLocation(draw, "red"), 0.0f);
   p_glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_INT, NULL);
   p_glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_INT, NULL);
   xfb_pixels("indices outside the view", G21_FULL, 0, 0);
   p_glUseProgram(index);
   p_glEnable(GL_RASTERIZER_DISCARD);
   p_glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buf[1], 0, sizeof(first_indices));
   p_glBeginTransformFeedback(GL_POINTS);
   p_glDrawArrays(GL_POINTS, 0, 4);
   p_glEndTransformFeedback();
   p_glDisable(GL_RASTERIZER_DISCARD);
   p_glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0, 0, 0);
   p_glUseProgram(draw);
   p_glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_INT, NULL);
   xfb_pixels("the captured indices", 0, G21_FULL, 0);
   free(ids);
   return 1;
}

/* many vertices: captured, or the same points drawn outside the view */
static int
case_xfb_long(int capture)
{
   static const char *vs =
      XFB_HEAD "in float id;\n"
               "out highp vec3 value;\n"
               "flat out highp ivec2 whole;\n"
               "out highp float half_id;\n"
               "out highp vec2 pair[2];\n"
               "uniform float away;\n"
               "void main() {\n"
               "   value = vec3(id, id * 2.0 + 1.0, -id);\n"
               "   whole = ivec2(gl_VertexID, gl_InstanceID * 1000 + 7);\n"
               "   half_id = id * 0.5;\n"
               "   pair[0] = vec2(id + 0.25, 3.0);\n"
               "   pair[1] = vec2(id * 4.0, id + 8.0);\n"
               "   gl_PointSize = 1.0;\n"
               "   gl_Position = vec4(id * 0.0009765625 + away, 0.5, 0.0, 1.0);\n"
               "}\n";
   static const char *fs =
      XFB_HEAD "precision highp float;\n"
               "in highp vec3 value;\n"
               "flat in highp ivec2 whole;\n"
               "out vec4 color;\n"
               "void main() { color = vec4(value.x, float(whole.x), 0.0, 1.0); }\n";
   const unsigned verts = xfb_env(XFB_LONG_VERTS_ENV, XFB_BIG_VERTS);
   const unsigned times = xfb_env(XFB_LONG_TIMES_ENV, 1);
   float *ids = malloc(verts * sizeof(*ids));
   GLuint prog;

   XFB_FUNCS(G21_LOAD)
   for (unsigned v = 0; v < verts; v++)
      ids[v] = (float)v;
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, 0, ids);
   p_glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
   prog = xfb_program(vs, fs, xfb_names, XFB_BUFFERS + 1, GL_INTERLEAVED_ATTRIBS);
   if (!prog)
      return 0;
   p_glUseProgram(prog);
   for (unsigned t = 0; t < times && !bad_cells; t++) {
      printf("xfb time %u, %u vertices\n", t, verts);
      fflush(stdout);
      if (capture) {
         xfb_check("long", prog, GL_POINTS, 0, verts, 1, 1, 1, 1);
         continue;
      }
      p_glUniform1f(p_glGetUniformLocation(prog, "away"), 4.0f);
      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glDrawArrays(GL_POINTS, 0, verts);
      xfb_pixels("points outside the view", 0, 0, G21_FULL);
   }
   free(ids);
   return 1;
}

/* npotmip: the NPOT chain above (NPOTMIP_W x NPOTMIP_H), each texel (x, y, level * NPOTMIP_LEVEL_STEP) */
#define NPOTMIP_LEVELS_SHOWN 4u
#define NPOTMIP_HALF(n)    ((n) / 2 ? (n) / 2 : 1u)
#define NPOTMIP_S_FROM     0.75f /* the columns' s, across the wrap at 1 */
#define NPOTMIP_S_TO       1.25f
static int
case_npotmip(void)
{
   static const char *vs = "#version 300 es\n"
                           "in vec2 pos;\n"
                           "uniform float s0, s1;\n"
                           "uniform float t;\n"
                           "out highp vec2 uv;\n"
                           "void main() { uv = vec2(mix(s0, s1, pos.x * 0.5 + 0.5), t); "
                           "gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static const char *fs = "#version 300 es\n"
                           "precision highp float;\n"
                           "uniform highp sampler2D s;\n"
                           "uniform float lod;\n"
                           "in highp vec2 uv;\n"
                           "out vec4 color;\n"
                           "void main() { color = textureLod(s, uv, lod); }\n";
   static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   static const GLenum wraps[] = {GL_REPEAT, GL_MIRRORED_REPEAT};
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   unsigned char *texels = malloc(NPOTMIP_W * NPOTMIP_H * G21_CHANNELS);
   GLuint p = p_glCreateProgram(), tex;
   GLint ok = 0;

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok || !texels) {
      printf("npotmip: link failed\n");
      return 0;
   }
   p_glUseProgram(p);
   p_glEnableVertexAttribArray(0);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   p_glViewport(0, 0, G21_SIZE_PX, G21_SIZE_PX);
   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   for (unsigned l = 0, w = NPOTMIP_W, h = NPOTMIP_H;; l++, w = NPOTMIP_HALF(w), h = NPOTMIP_HALF(h)) {
      for (unsigned y = 0; y < h; y++)
         for (unsigned x = 0; x < w; x++) {
            unsigned char *c = texels + (y * w + x) * G21_CHANNELS;

            c[0] = x;
            c[1] = y;
            c[2] = l * NPOTMIP_LEVEL_STEP;
            c[3] = G21_FULL;
         }
      p_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
      if (w == 1 && h == 1)
         break;
   }
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   p_glUniform1f(p_glGetUniformLocation(p, "s0"), NPOTMIP_S_FROM);
   p_glUniform1f(p_glGetUniformLocation(p, "s1"), NPOTMIP_S_TO);
   for (unsigned wi = 0; wi < sizeof(wraps) / sizeof(wraps[0]); wi++) {
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wraps[wi]);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wraps[wi]);
      for (unsigned l = 0; l < NPOTMIP_LEVELS_SHOWN; l++) {
         const unsigned h = NPOTMIP_H >> l ? NPOTMIP_H >> l : 1u;

         /* the middle of the level's row 1 */
         p_glUniform1f(p_glGetUniformLocation(p, "t"), 1.5f / h);
         p_glUniform1f(p_glGetUniformLocation(p, "lod"), (float)l);
         p_glClear(GL_COLOR_BUFFER_BIT);
         p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
         p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
         printf("npotmip %s level %u (%u x %u):", wi ? "mirror" : "repeat", l, NPOTMIP_W >> l, h);
         for (unsigned x = 0; x < G21_SIZE_PX; x++) {
            const unsigned char *c = px + (G21_SIZE_PX / 2 * G21_SIZE_PX + x) * G21_CHANNELS;

            printf(" %u%s", c[0], c[2] == l * NPOTMIP_LEVEL_STEP && c[1] == 1 ? "" : "?");
         }
         printf("\n");
      }
   }
   free(texels);
   return 1;
}

/* The instruction probes of SGX_FS_WORDS=PREFIX (sgx_program.c fs_words_probe): a quad with each of
 * the programs PREFIX.0, PREFIX.1 and on, and the word it left in o0, as the pixels hold it (blue the
 * low byte). Nothing is judged but that every pixel holds the same */
#define FSWORDS_ENV       "SGX_FS_WORDS"
#define FSWORDS_DISTINCT_MAX 12u /* the words of an image listed when it is not uniform */
#define FSWORDS_MAX       64
#define FSWORDS_TEXT_MAX  256
#define FSWORDS_VERTS     4
#define FSWORDS_GREEN_SHIFT 8
#define FSWORDS_RED_SHIFT   16
#define FSWORDS_ALPHA_SHIFT 24
static int
case_fswords(void)
{
   static const float pos[FSWORDS_VERTS][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
   static unsigned char px[G21_SIZE_PX * G21_SIZE_PX * G21_CHANNELS];
   const char *prefix = getenv(FSWORDS_ENV);

   if (!prefix) {
      printf("fswords: " FSWORDS_ENV " is not set\n");
      return 0;
   }
   for (unsigned k = 0; k < FSWORDS_MAX; k++) {
      char path[FSWORDS_TEXT_MAX], fs[FSWORDS_TEXT_MAX];
      unsigned same = 0, word;
      GLuint p;
      FILE *f;

      snprintf(path, sizeof(path), "%s.%u", prefix, k);
      f = fopen(path, "r");
      if (!f)
         break;
      fclose(f);
      snprintf(fs, sizeof(fs), "#version 300 es\nprecision highp float;\nuniform float fsw_%u;\n"
                               "out vec4 color;\nvoid main() { color = vec4(fsw_%u); }\n", k, k);
      p = es3_program("#version 300 es\nin vec2 pos;\nvoid main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
                        fs);
      if (!p)
         return 0;
      p_glUseProgram(p);
      p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
      p_glEnableVertexAttribArray(0);
      p_glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
      p_glClear(GL_COLOR_BUFFER_BIT);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, FSWORDS_VERTS);
      p_glReadPixels(0, 0, G21_SIZE_PX, G21_SIZE_PX, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (unsigned i = 0; i < G21_SIZE_PX * G21_SIZE_PX; i++)
         same += !memcmp(px, px + i * G21_CHANNELS, G21_CHANNELS);
      word = px[2] | px[1] << FSWORDS_GREEN_SHIFT | px[0] << FSWORDS_RED_SHIFT |
             (unsigned)px[3] << FSWORDS_ALPHA_SHIFT;
      printf("fswords %u: 0x%08x (%u of %u pixels)\n", k, word, same, G21_SIZE_PX * G21_SIZE_PX);
      if (same != G21_SIZE_PX * G21_SIZE_PX) {
         /* the other words in the image: each with its count and the first pixel holding it */
         unsigned seen[FSWORDS_DISTINCT_MAX], count[FSWORDS_DISTINCT_MAX], first[FSWORDS_DISTINCT_MAX], n = 0;

         for (unsigned i = 0; i < G21_SIZE_PX * G21_SIZE_PX; i++) {
            const unsigned char *c = px + i * G21_CHANNELS;
            const unsigned w = c[2] | c[1] << FSWORDS_GREEN_SHIFT | c[0] << FSWORDS_RED_SHIFT |
                               (unsigned)c[3] << FSWORDS_ALPHA_SHIFT;
            unsigned j = 0;

            while (j < n && seen[j] != w)
               j++;
            if (j == n && n < FSWORDS_DISTINCT_MAX) {
               seen[n] = w;
               count[n] = 0;
               first[n++] = i;
            }
            if (j < n)
               count[j]++;
         }
         for (unsigned j = 0; j < n; j++)
            printf("fswords %u:   0x%08x x %u, first at (%u, %u)\n", k, seen[j], count[j],
                   first[j] % G21_SIZE_PX, first[j] / G21_SIZE_PX);
      }
      bad_cells += same != G21_SIZE_PX * G21_SIZE_PX;
   }
   return 1;
}

int
main(int argc, char **argv)
{
   const char *c = argc > 1 ? argv[1] : "version";
   int ran;
   unsigned w, h;
   GLenum err;

   if (!context(!strcmp(c, "hfloat") || !strcmp(c, "hfloatlin") || !strcmp(c, "intvary") ||
                !strcmp(c, "flatbits") || !strcmp(c, "texbits") || !strncmp(c, "npot", 4) ||
                !strncmp(c, "pcfes", 5) || !strcmp(c, "fswords") ||
                !strncmp(c, "xfb", 3)))
      return 2;
   if (!strcmp(c, "version"))
      ran = case_version();
   else if (!strcmp(c, "quads"))
      ran = case_quads();
   else if (!strcmp(c, "depthtex"))
      ran = case_depthtex();
   else if (!strcmp(c, "depthrt"))
      ran = case_depthrt();
   else if (!strcmp(c, "visindex"))
      ran = case_visindex();
   else if (!strcmp(c, "mscost"))
      ran = case_mscost();
   else if (!strcmp(c, "viscost"))
      ran = case_viscost();
   else if (!strcmp(c, "miplevel"))
      ran = case_miplevel();
   else if (!strcmp(c, "shadow"))
      ran = case_shadow(GL_LEQUAL, "shadow_lequal") && case_shadow(GL_GREATER, "shadow_greater");
   else if (!strcmp(c, "flat"))
      ran = case_flat();
   else if (!strcmp(c, "zls"))
      ran = case_zls();
   else if (!strcmp(c, "zlsflat"))
      ran = case_zlsflat();
   else if (!strcmp(c, "query"))
      ran = case_query();
   else if (!strncmp(c, "msaa", strlen("msaa")) && atoi(c + strlen("msaa")) >= G21_SIZE_PX)
      ran = case_msaa(atoi(c + strlen("msaa")));
   else if (!strcmp(c, "pounits"))
      ran = case_pounits();
   else if (!strcmp(c, "depthonly"))
      ran = case_depthonly();
   else if (sscanf(c, "zlsread%ux%u", &w, &h) == 2 && w && h)
      ran = case_zlsread(w, h);
   else if (sscanf(c, "zlstime%ux%u", &w, &h) == 2 && w && h)
      ran = case_zlstime(w, h);
   else if (sscanf(c, "depthin%ux%u", &w, &h) == 2 && w && h)
      ran = case_depthin(w, h);
   else if (!strcmp(c, "depthin"))
      ran = case_depthin(100, 60) && case_depthin(64, 64) && case_depthin(33, 97);
   else if (!strcmp(c, "depthinsteady"))
      ran = case_depthinsteady();
   else if (!strcmp(c, "pcf"))
      ran = case_pcf(G21_PCF_W, G21_PCF_H, 0);
   else if (!strcmp(c, "pcfes"))
      ran = case_pcf(G21_PCF_W, G21_PCF_H, 1);
   else if (sscanf(c, "pcfes%ux%u", &w, &h) == 2 && w && h)
      ran = case_pcf(w, h, 1);
   else if (sscanf(c, "pcf%ux%u", &w, &h) == 2 && w && h)
      ran = case_pcf(w, h, 0);
   else if (!strcmp(c, "pcftime"))
      ran = case_pcftime(G21_PS_MAP, G21_PS_MAP);
   else if (sscanf(c, "pcftime%ux%u", &w, &h) == 2 && w && h)
      ran = case_pcftime(w, h);
   else if (!strcmp(c, "pcfscene"))
      ran = case_pcfscene(G21_PS_MAP);
   else if (sscanf(c, "pcfscene%u", &w) == 1 && w)
      ran = case_pcfscene(w);
   else if (!strcmp(c, "keptcoord"))
      ran = case_keptcoord();
   else if (!strcmp(c, "fborows"))
      ran = case_fborows();
   else if (!strcmp(c, "polyoffset"))
      ran = case_polyoffset();
   else if (!strcmp(c, "vtf"))
      ran = case_vtf();
   else if (!strcmp(c, "facing"))
      ran = case_facing(0);
   else if (!strcmp(c, "twoside"))
      ran = case_facing(1);
   else if (!strcmp(c, "hfloat"))
      ran = case_hfloat(0);
   else if (!strcmp(c, "hfloatlin"))
      ran = case_hfloat(1);
   else if (!strcmp(c, "intvary"))
      ran = case_intvary();
   else if (!strcmp(c, "flatbits"))
      ran = case_flatbits();
   else if (!strcmp(c, "texbits"))
      ran = case_texbits();
   else if (!strcmp(c, "xfb"))
      ran = case_xfb();
   else if (!strcmp(c, "xfblong") || !strcmp(c, "xfbplain"))
      ran = case_xfb_long(!strcmp(c, "xfblong"));
   else if (!strcmp(c, "fswords"))
      ran = case_fswords();
   else if (!strcmp(c, "npotmip"))
      ran = case_npotmip();
   else if (!strcmp(c, "npotseam"))
      ran = case_npotseam();
   else if (!strcmp(c, "costtab"))
      ran = case_costtab();
   else if (!strcmp(c, "wrapcost"))
      ran = case_wrapcost();
   else if (!strncmp(c, "npot", 4))
      ran = case_npotcost(c);
   else if (!strcmp(c, "border"))
      ran = case_border();
   else if (!strcmp(c, "logicop"))
      ran = case_logicop();
   else if (!strcmp(c, "rect") || !strcmp(c, "tex1d"))
      ran = case_rect(c[0] == 't');
   else if (!strcmp(c, "grad"))
      ran = case_grad();
   else if (!strcmp(c, "packed3d"))
      ran = case_packed3d();
   else if (!strcmp(c, "rtmip"))
      ran = case_rtmip();
   else if (!strcmp(c, "rtcube"))
      ran = case_rtcube();
   else if (!strcmp(c, "rtkeep"))
      ran = case_rtkeep();
   else if (!strcmp(c, "varyings"))
      ran = case_varyings();
   else if (!strcmp(c, "varyfit"))
      ran = case_varyfit(-1);
   else if (!strcmp(c, "varyfitback"))
      ran = case_varyfit_twoside(0);
   else if (!strcmp(c, "varyfitback1"))
      ran = case_varyfit_twoside(1);
   else if (!strcmp(c, "varyfitinterp"))
      ran = case_varyfit_interp();
   else if (!strcmp(c, "varyfitsprite"))
      ran = case_varyfit_sprite();
   else if (!strncmp(c, "varyfit", 7))
      ran = case_varyfit(atoi(c + 7));
   else if (!strcmp(c, "arbtemps"))
      ran = case_arbtemps();
   else if (!strcmp(c, "uarrmany"))
      ran = case_uarrmany();
   else if (!strcmp(c, "uarrdraws"))
      ran = case_uarrdraws();
   else if (!strncmp(c, "uarrwild", 8))
      ran = case_uarrwild(c, atoi(c + 8));
   else if (!strncmp(c, "uarrfs", 6))
      ran = case_uarr(c, atoi(c + 6), 1);
   else if (!strncmp(c, "uarr", 4))
      ran = case_uarr(c, atoi(c + 4), 0);
   else if (!strncmp(c, "pickfs", 6))
      ran = case_pick(c, atoi(c + 6), 1);
   else if (!strncmp(c, "pick", 4))
      ran = case_pick(c, atoi(c + 4), 0);
   else if (!strncmp(c, "skin", 4))
      ran = case_skin(c, atoi(c + 4), 1);
   else if (!strncmp(c, "rigid", 5))
      ran = case_skin(c, atoi(c + 5), 0);
   else if (!strcmp(c, "attribs"))
      ran = case_attribs();
   else if (!strcmp(c, "manydraws"))
      ran = case_manydraws();
   else if (!strcmp(c, "edgeflag"))
      ran = case_edgeflag();
   else if (!strcmp(c, "stipple"))
      ran = case_stipple();
   else if (!strcmp(c, "tex3d"))
      ran = case_tex3d();
   else if (!strcmp(c, "tex3dmip"))
      ran = case_tex3dmip();
   else if (!strcmp(c, "linestipple"))
      ran = case_linestipple();
   else if (!strcmp(c, "discardlines"))
      ran = case_discardlines();
   else if (!strcmp(c, "derivs"))
      ran = case_derivs();
   else if (!strcmp(c, "polymode"))
      ran = case_polymode();
   else if (!strcmp(c, "alphatest"))
      ran = case_alphatest();
   else if (!strcmp(c, "clipplane"))
      ran = case_clipplane();
   else if (!strcmp(c, "pointcoord"))
      ran = case_pointcoord();
   else {
      fprintf(stderr, "cases: version quads depthtex depthrt miplevel visindex viscost mscost shadow flat zls zlsflat polyoffset pounits query msaa64 msaa256 msaa1024 vtf facing twoside "
                      "hfloat intvary flatbits npotseam npotfill costtab wrapcost border logicop rect tex1d grad packed3d rtmip rtcube rtkeep varyings arbtemps attribs uarr21 uarrfs21 uarrmany uarrwild65 uarrdraws skin21 rigid21 pick2 pickfs2 depthonly fborows manydraws edgeflag tex3d polymode alphatest clipplane stipple pointcoord keptcoord zlsread800x600 zlstime800x600 "
                      "depthin depthin100x60 depthinsteady pcf pcf24x20 pcfes pcfes24x20 pcftime pcftime1024x1024 pcfscene pcfscene1024\n");
      return 2;
   }
   err = p_glGetError();
   if (err != GL_NO_ERROR)
      printf("GL error 0x%x\n", err);
   printf("RESULT %s %s\n", c, ran && !bad_cells && err == GL_NO_ERROR ? "pass" : "FAIL");
   return ran && !bad_cells && err == GL_NO_ERROR ? 0 : 1;
}
