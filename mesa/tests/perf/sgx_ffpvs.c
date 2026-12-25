/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_ffpvs: the vertex cost of a fixed-function emulation's vertex program
 * (issue #703: Direct3D 8 games under Wine). wined3d's generated vertex
 * shader declares every fixed-function uniform whether the draw uses it or
 * not: 4 modelview and 4 normal matrices (vertex blending), 8 texture
 * matrices and 8 lights, so the few it reads sit past the first 128
 * constant dwords. The same lighting is drawn three ways:
 *
 *   small    only the uniforms the program reads, declared
 *   ffp      wined3d's layout: the arrays declared whole, element 0 of the
 *            matrices, lights 0 and 1 and texture matrix 0 read
 *   ffpdyn   the same with the light loop indexed by a uniform count
 *
 * Each is drawn as one mesh of 32768 small triangles a frame (verts) and as
 * the same mesh in 512 draws, a uniform changed before each (draws), on a
 * 256x256 pbuffer; every frame is rendered (a 1-pixel readback). It prints
 * fps and million vertices a second; "small" against "ffp" is the price of
 * the layout.
 *
 *   sgx_ffpvs [-s SECONDS]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define GRID 128
#define DRAWS 512

static double
now(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec / 1e9;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = {vs, fs};
   GLenum type[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);
      GLint ok;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char log[1024];

         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         fprintf(stderr, "shader: %s\n%s\n", log, src[i]);
         exit(2);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "pos");
   glBindAttribLocation(p, 1, "nrm");
   glBindAttribLocation(p, 2, "col");
   glBindAttribLocation(p, 3, "tc");
   glLinkProgram(p);
   return p;
}

/* the lighting all three share: 2 directional lights, material, fog, one
 * transformed texture coordinate */
#define BODY(MV, NM, PROJ, TM, L0, L1)                                         \
   "void main() {\n"                                                           \
   "   vec4 ec = " MV " * vec4(pos, 1.0);\n"                                   \
   "   gl_Position = " PROJ " * ec;\n"                                         \
   "   vec3 n = normalize(" NM " * nrm);\n"                                    \
   "   vec4 c = mat_ambient * global_ambient + mat_emissive;\n"                \
   "   c += col * " L0 ".diffuse * max(dot(n, -" L0 ".direction.xyz), 0.0);\n" \
   "   c += " L0 ".ambient * mat_ambient;\n"                                   \
   "   c += col * " L1 ".diffuse * max(dot(n, -" L1 ".direction.xyz), 0.0);\n" \
   "   c += " L1 ".ambient * mat_ambient;\n"                                   \
   "   color = clamp(c, 0.0, 1.0);\n"                                          \
   "   uv = (" TM " * vec4(tc, 0.0, 1.0)).xy;\n"                               \
   "   fog = clamp((fog_end - length(ec.xyz)) * fog_scale, 0.0, 1.0);\n"       \
   "}\n"

#define COMMON                                                                 \
   "attribute vec3 pos;\n"                                                     \
   "attribute vec3 nrm;\n"                                                     \
   "attribute vec4 col;\n"                                                     \
   "attribute vec2 tc;\n"                                                      \
   "varying vec4 color;\n"                                                     \
   "varying vec2 uv;\n"                                                        \
   "varying float fog;\n"                                                      \
   "struct light { vec4 diffuse, specular, ambient, position, direction;\n"   \
   "   float range, falloff, c_att, l_att, q_att, cos_htheta, cos_hphi; };\n" \
   "uniform vec4 mat_ambient, mat_emissive, mat_diffuse, mat_specular;\n"     \
   "uniform vec4 global_ambient;\n"                                            \
   "uniform float fog_end, fog_scale;\n"

static const char *vs_small =
   COMMON "uniform mat4 mv, proj, tm;\n"
          "uniform mat3 nm;\n"
          "uniform light l0, l1;\n" BODY("mv", "nm", "proj", "tm", "l0", "l1");

static const char *vs_ffp =
   COMMON "uniform mat4 ffp_modelview_matrix[4];\n"
          "uniform mat3 ffp_normal_matrix[4];\n"
          "uniform mat4 ffp_projection_matrix;\n"
          "uniform mat4 ffp_texture_matrix[8];\n"
          "uniform light ffp_light[8];\n" BODY(
             "ffp_modelview_matrix[0]", "ffp_normal_matrix[0]",
             "ffp_projection_matrix", "ffp_texture_matrix[0]", "ffp_light[0]",
             "ffp_light[1]");

static const char *vs_ffpdyn =
   COMMON "uniform mat4 ffp_modelview_matrix[4];\n"
          "uniform mat3 ffp_normal_matrix[4];\n"
          "uniform mat4 ffp_projection_matrix;\n"
          "uniform mat4 ffp_texture_matrix[8];\n"
          "uniform light ffp_light[8];\n"
          "uniform int n_lights;\n"
          "void main() {\n"
          "   vec4 ec = ffp_modelview_matrix[0] * vec4(pos, 1.0);\n"
          "   gl_Position = ffp_projection_matrix * ec;\n"
          "   vec3 n = normalize(ffp_normal_matrix[0] * nrm);\n"
          "   vec4 c = mat_ambient * global_ambient + mat_emissive;\n"
          "   for (int i = 0; i < 8; i++) {\n"
          "      if (i >= n_lights) break;\n"
          "      c += col * ffp_light[i].diffuse *\n"
          "           max(dot(n, -ffp_light[i].direction.xyz), 0.0);\n"
          "      c += ffp_light[i].ambient * mat_ambient;\n"
          "   }\n"
          "   color = clamp(c, 0.0, 1.0);\n"
          "   uv = (ffp_texture_matrix[0] * vec4(tc, 0.0, 1.0)).xy;\n"
          "   fog = clamp((fog_end - length(ec.xyz)) * fog_scale, 0.0, 1.0);\n"
          "}\n";

static const char *fs =
   "precision mediump float;\n"
   "varying vec4 color;\n"
   "varying vec2 uv;\n"
   "varying float fog;\n"
   "void main() {\n"
   "   gl_FragColor = vec4(mix(vec3(0.5), color.rgb, fog) + vec3(uv, 0.0) * 0.01, 1.0);\n"
   "}\n";

static GLuint prog;
static GLsizei n_idx;

static void
set_uniforms(GLuint p, int ffp)
{
   static const float id4[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
   static const float id3[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
   const char *mv = ffp ? "ffp_modelview_matrix[0]" : "mv";
   const char *nm = ffp ? "ffp_normal_matrix[0]" : "nm";
   const char *pj = ffp ? "ffp_projection_matrix" : "proj";
   const char *tm = ffp ? "ffp_texture_matrix[0]" : "tm";
   char n[64];

   glUseProgram(p);
   glUniformMatrix4fv(glGetUniformLocation(p, mv), 1, GL_FALSE, id4);
   glUniformMatrix3fv(glGetUniformLocation(p, nm), 1, GL_FALSE, id3);
   glUniformMatrix4fv(glGetUniformLocation(p, pj), 1, GL_FALSE, id4);
   glUniformMatrix4fv(glGetUniformLocation(p, tm), 1, GL_FALSE, id4);
   for (int l = 0; l < 2; l++) {
      snprintf(n, sizeof(n), ffp ? "ffp_light[%d].diffuse" : "l%d.diffuse", l);
      glUniform4f(glGetUniformLocation(p, n), 0.6f, 0.6f, 0.5f, 1);
      snprintf(n, sizeof(n), ffp ? "ffp_light[%d].ambient" : "l%d.ambient", l);
      glUniform4f(glGetUniformLocation(p, n), 0.1f, 0.1f, 0.1f, 1);
      snprintf(n, sizeof(n), ffp ? "ffp_light[%d].direction" : "l%d.direction",
               l);
      glUniform4f(glGetUniformLocation(p, n), l ? 0.3f : -0.3f, 0, -1, 0);
   }
   glUniform4f(glGetUniformLocation(p, "mat_ambient"), 0.5f, 0.5f, 0.5f, 1);
   glUniform4f(glGetUniformLocation(p, "mat_emissive"), 0, 0, 0, 0);
   glUniform4f(glGetUniformLocation(p, "global_ambient"), 0.2f, 0.2f, 0.2f, 1);
   glUniform1f(glGetUniformLocation(p, "fog_end"), 10.0f);
   glUniform1f(glGetUniformLocation(p, "fog_scale"), 0.1f);
   glUniform1i(glGetUniformLocation(p, "n_lights"), 2);
}

static void
end_frame(void)
{
   GLubyte px[4];

   glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static void
draw_verts(void)
{
   glDrawElements(GL_TRIANGLES, n_idx, GL_UNSIGNED_SHORT, 0);
}

static void
draw_many(void)
{
   GLsizei per = n_idx / DRAWS / 3 * 3;
   GLint loc = glGetUniformLocation(prog, "mat_emissive");

   for (int i = 0; i < DRAWS; i++) {
      glUniform4f(loc, i / (float)DRAWS * 0.01f, 0, 0, 0);
      glDrawElements(GL_TRIANGLES, per, GL_UNSIGNED_SHORT,
                     (void *)(size_t)(i * per * 2));
   }
}

static double
run(double secs, void (*draw)(void))
{
   unsigned frames = 0;
   double t0, t;

   draw();
   end_frame();
   t0 = now();
   do {
      glClear(GL_COLOR_BUFFER_BIT);
      draw();
      end_frame();
      frames++;
      t = now();
   } while (t - t0 < secs);
   return frames / (t - t0);
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                  EGL_RED_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint pb_attr[] = {EGL_WIDTH, 256, EGL_HEIGHT, 256, EGL_NONE};
   const char *names[] = {"small", "ffp", "ffpdyn"};
   const char *srcs[] = {vs_small, vs_ffp, vs_ffpdyn};
   double secs = 5;
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n = 0;
   struct vtx {
      float pos[3], nrm[3];
      unsigned char col[4];
      float tc[2];
   } *v;
   unsigned short *idx;
   GLuint vbo, ibo;

   if (argc > 2 && !strcmp(argv[1], "-s"))
      secs = atof(argv[2]);
   setvbuf(stdout, NULL, _IONBF, 0);
   if (!eglInitialize(dpy, NULL, NULL) ||
       !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || n < 1) {
      printf("no GLES2 pbuffer config\n");
      return 2;
   }
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      printf("context failed: %#x\n", eglGetError());
      return 2;
   }

   /* a GRID x GRID vertex mesh over the target, two triangles a cell */
   v = calloc(GRID * GRID, sizeof(*v));
   idx = calloc((GRID - 1) * (GRID - 1) * 6, sizeof(*idx));
   for (int y = 0; y < GRID; y++) {
      for (int x = 0; x < GRID; x++) {
         struct vtx *p = &v[y * GRID + x];

         p->pos[0] = x * 2.0f / (GRID - 1) - 1;
         p->pos[1] = y * 2.0f / (GRID - 1) - 1;
         p->nrm[2] = 1;
         memset(p->col, 200, 4);
         p->tc[0] = x / (float)GRID;
         p->tc[1] = y / (float)GRID;
      }
   }
   n_idx = 0;
   for (int y = 0; y < GRID - 1; y++) {
      for (int x = 0; x < GRID - 1; x++) {
         unsigned short a = y * GRID + x, b = a + 1, c = a + GRID, d = c + 1;

         idx[n_idx++] = a, idx[n_idx++] = b, idx[n_idx++] = c;
         idx[n_idx++] = b, idx[n_idx++] = d, idx[n_idx++] = c;
      }
   }
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, GRID * GRID * sizeof(*v), v, GL_STATIC_DRAW);
   glGenBuffers(1, &ibo);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
   glBufferData(GL_ELEMENT_ARRAY_BUFFER, n_idx * 2, idx, GL_STATIC_DRAW);
   glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(*v), (void *)0);
   glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(*v), (void *)12);
   glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(*v),
                         (void *)24);
   glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(*v), (void *)28);
   for (int a = 0; a < 4; a++)
      glEnableVertexAttribArray(a);
   glViewport(0, 0, 256, 256);

   for (int i = 0; i < 3; i++) {
      double f;

      prog = program(srcs[i], fs);
      set_uniforms(prog, i != 0);
      f = run(secs, draw_verts);
      printf("%s verts: %.1f fps, %.2f Mvert/s\n", names[i], f,
             f * n_idx / 1e6);
      f = run(secs, draw_many);
      printf("%s draws: %.1f fps, %.2f Mvert/s, %.1f us a draw\n", names[i],
             f, f * n_idx / 1e6, 1e6 / (f * DRAWS));
      glDeleteProgram(prog);
   }
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return 0;
}
