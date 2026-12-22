/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_perfmicro: GPU-bound microbenchmarks on an EGL pbuffer, the same
 * GLES2 program for any driver (ours through EGL surfaceless, the DDK through
 * its own default display), so the GPU's limits can be told from the CPU's.
 *
 *   sgx_perfmicro [-s SECONDS] [-w W] [-h H] [-d] [-c]
 *
 *   -c clears colour (and depth) at the start of every frame; without it every
 *   frame starts from the last one's pixels
 *
 *   fill        N full-target quads per frame, opaque (depth test off)
 *   fill-blend  the same with SRC_ALPHA, ONE_MINUS_SRC_ALPHA blending
 *   tex         the same, each sampling a 256x256 RGBA8 texture
 *   verts       one indexed mesh of small triangles in a VBO, drawn per frame
 *   rows        the same mesh as one draw a row (127), a colour each: a frame
 *               of many draws, recorded while the GPU could already tile
 *   fill-depth  (-d: a depth buffer) the quads back to front with depth test
 *               LESS, each nearer than the last: every layer passes the test,
 *               so only hidden surface removal keeps the covered ones unshaded
 *   upload      a 1024x1024 RGBA8 level replaced (glTexSubImage2D) and drawn
 *   upload-new  the same into a new texture each frame, deleted after the draw
 *   upload-sub  64 updates of 64x64 at 8-texel offsets (partial tiles), drawn
 *   busy-video  upload's frame, read back every 4th frame only (glFlush the
 *               rest): each level replaced while the frames before still
 *               sample the last one (a video, a streamed texture)
 *   busy-atlas  8 updates of 64x64 a frame to a 512x512 texture, each drawn
 *               into its own eighth of the target before the next (a game's
 *               lightmap or sprite atlas), read back every 4th frame
 *
 * Then the upload texture, one known level and 64 updates on it, drawn NEAREST
 * and read back whole: a checksum to compare between drivers (at -w 1024
 * -h 1024 every texel is a pixel).  And the busy scenes' checksum: 8 levels
 * and 8 frames of atlas updates without a readback, each draw into its own
 * eighth of the target, NEAREST, so each must have sampled the texture as
 * it was when drawn.
 *
 * Each test runs SECONDS (default 5), each frame rendered and read back (a
 * pixel: end_frame), and prints the
 * frame rate and what it amounts to (megapixels or megatriangles a second).
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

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
   const char *src[2] = { vs, fs };
   GLenum type[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };

   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);
      GLint ok;

      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char log[512];

         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         fprintf(stderr, "shader: %s\n", log);
         exit(1);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "pos");
   glLinkProgram(p);
   return p;
}

static int clear_frames, vw, vh;

/* Each frame ends with a 1-pixel glReadPixels, which renders it: a glFinish
 * alone is a TA kick on the DDK, whose pbuffer scene stays open and renders
 * once every 44 to 566 frames (ta3d-state, the verts captures), so its frame
 * rates weren't of rendered frames */
static void
end_frame(void)
{
   GLubyte px[4];

   glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

/* frames a second of draw() over secs, each rendered (end_frame) */
static double
run(double secs, void (*draw)(void))
{
   unsigned frames = 0;
   double t0, t;

   draw();
   end_frame();
   t0 = now();
   do {
      if (clear_frames)
         glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      draw();
      end_frame();
      frames++;
      t = now();
   } while (t - t0 < secs);
   return frames / (t - t0);
}

/* run, but a frame read back every 4th only, glFlush ending the others:
 * the CPU updates textures while the GPU still renders the frames before */
static double
run_busy(double secs, void (*draw)(void))
{
   unsigned frames = 0;
   double t0, t;

   draw();
   end_frame();
   t0 = now();
   do {
      draw();
      if (++frames % 4)
         glFlush();
      else
         end_frame();
      t = now();
   } while (t - t0 < secs || frames % 4);
   return frames / (t - t0);
}

#define QUADS 8

static GLuint p_flat, p_tex, quad_vbo, mesh_vbo, mesh_ibo, tex, up_tex;
static GLint u_color, u_z;
static unsigned mesh_indices;

static void
draw_quads(void)
{
   glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   for (int i = 0; i < QUADS; i++) {
      glUniform4f(u_color, i / (float)QUADS, 0.5f, 0.25f, 0.5f);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }
}

static void
draw_fill(void)
{
   glUseProgram(p_flat);
   glDisable(GL_BLEND);
   draw_quads();
}

static void
draw_fill_depth(void)
{
   glUseProgram(p_flat);
   glDisable(GL_BLEND);
   glEnable(GL_DEPTH_TEST);
   glDepthFunc(GL_LESS);
   glClear(GL_DEPTH_BUFFER_BIT);
   glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   for (int i = 0; i < QUADS; i++) {
      glUniform4f(u_color, i / (float)QUADS, 0.5f, 0.25f, 0.5f);
      glUniform1f(u_z, 0.9f - 1.8f * i / QUADS);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   }
   glUniform1f(u_z, 0.0f);
   glDisable(GL_DEPTH_TEST);
}

static void
draw_blend(void)
{
   glUseProgram(p_flat);
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   draw_quads();
}

static void
draw_tex(void)
{
   glUseProgram(p_tex);
   glDisable(GL_BLEND);
   glBindTexture(GL_TEXTURE_2D, tex);
   glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   for (int i = 0; i < QUADS; i++)
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void
draw_verts(void)
{
   glUseProgram(p_flat);
   glDisable(GL_BLEND);
   glUniform4f(u_color, 0.2f, 0.8f, 0.4f, 1.0f);
   glBindBuffer(GL_ARRAY_BUFFER, mesh_vbo);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh_ibo);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glDrawElements(GL_TRIANGLES, mesh_indices, GL_UNSIGNED_SHORT, 0);
}

static void
draw_rows(void)
{
   unsigned row = mesh_indices / 127;

   glUseProgram(p_flat);
   glDisable(GL_BLEND);
   glBindBuffer(GL_ARRAY_BUFFER, mesh_vbo);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh_ibo);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   for (unsigned r = 0; r < 127; r++) {
      glUniform4f(u_color, r / 127.0f, 0.8f, 0.4f, 1.0f);
      glDrawElements(GL_TRIANGLES, row, GL_UNSIGNED_SHORT,
                     (void *)(uintptr_t)(r * row * sizeof(GLushort)));
   }
}

#define UP 1024
static uint32_t *up_texels;
static unsigned up_frame;

static void
draw_up_quad(GLuint t)
{
   glUseProgram(p_tex);
   glDisable(GL_BLEND);
   glBindTexture(GL_TEXTURE_2D, t);
   glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void
draw_upload(void)
{
   glBindTexture(GL_TEXTURE_2D, up_tex);
   glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, UP, UP, GL_RGBA, GL_UNSIGNED_BYTE,
                   up_texels + (up_frame++ & 7));
   draw_up_quad(up_tex);
}

static void
draw_upload_new(void)
{
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, UP, UP, 0, GL_RGBA,
                GL_UNSIGNED_BYTE, up_texels + (up_frame++ & 7));
   draw_up_quad(t);
   glDeleteTextures(1, &t);
}

/* the target's eighth i (columns) */
static void
eighth(unsigned i)
{
   glViewport(vw * i / 8, 0, vw * (i + 1) / 8 - vw * i / 8, vh);
}

static void
draw_busy_video(void)
{
   eighth(up_frame & 7);
   draw_upload();
   glViewport(0, 0, vw, vh);
}

#define ATLAS 512
static GLuint atlas_tex;

static void
draw_busy_atlas(void)
{
   glBindTexture(GL_TEXTURE_2D, atlas_tex);
   for (unsigned i = 0; i < 8; i++) {
      unsigned k = up_frame * 8 + i;
      /* whole tiles and 8-texel offsets alike */
      unsigned x = (k * 37 % 56) * 8, y = (k * 53 % 56) * 8;

      glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, 64, 64, GL_RGBA,
                      GL_UNSIGNED_BYTE, up_texels + (k & 63) * 64 * 64);
      eighth(i);
      draw_up_quad(atlas_tex);
   }
   glViewport(0, 0, vw, vh);
   up_frame++;
}

static void
draw_upload_sub(void)
{
   glBindTexture(GL_TEXTURE_2D, up_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
   for (unsigned i = 0; i < 64; i++) {
      unsigned k = up_frame * 64 + i;
      unsigned x = (k * 37 % 120) * 8, y = (k * 53 % 120) * 8;

      glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, 64, 64, GL_RGBA,
                      GL_UNSIGNED_BYTE, up_texels + i * 64 * 64);
   }
   up_frame++;
   draw_up_quad(up_tex);
}

int
main(int argc, char **argv)
{
   double secs = 5;
   int w = 720, h = 480, opt, depth = 0;
   EGLDisplay dpy;
   EGLConfig cfg;
   EGLint n;
   EGLSurface surf;
   EGLContext ctx;

   while ((opt = getopt(argc, argv, "s:w:h:dc")) != -1) {
      switch (opt) {
      case 'c': clear_frames = 1; break;
      case 'd': depth = 1; break;
      case 's': secs = atof(optarg); break;
      case 'w': w = atoi(optarg); break;
      case 'h': h = atoi(optarg); break;
      default: return 2;
      }
   }
   setvbuf(stdout, NULL, _IONBF, 0);
   dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL)) {
      fprintf(stderr, "eglInitialize: %#x\n", eglGetError());
      return 1;
   }
   {
      EGLint attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                        EGL_DEPTH_SIZE, depth ? 16 : 0, EGL_NONE };
      static const EGLint cattr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
      EGLint pattr[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE };

      if (!eglChooseConfig(dpy, attr, &cfg, 1, &n) || !n) {
         fprintf(stderr, "no RGBA8 pbuffer config\n");
         return 1;
      }
      surf = eglCreatePbufferSurface(dpy, cfg, pattr);
      ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, cattr);
   }
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "EGL: %#x\n", eglGetError());
      return 1;
   }
   printf("renderer: %s (%s)\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
   glViewport(0, 0, w, h);
   vw = w, vh = h;

   p_flat = program("attribute vec2 pos;\nuniform float z;\nvoid main() { gl_Position = vec4(pos, z, 1.0); }\n",
                    "precision mediump float;\nuniform vec4 color;\nvoid main() { gl_FragColor = color; }\n");
   u_color = glGetUniformLocation(p_flat, "color");
   u_z = glGetUniformLocation(p_flat, "z");
   p_tex = program("attribute vec2 pos;\nvarying vec2 uv;\n"
                   "void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n",
                   "precision mediump float;\nuniform sampler2D t;\nvarying vec2 uv;\n"
                   "void main() { gl_FragColor = texture2D(t, uv); }\n");
   glEnableVertexAttribArray(0);
   {
      static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };

      glGenBuffers(1, &quad_vbo);
      glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
      glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
   }
   {
      uint32_t *texels = malloc(256 * 256 * 4);

      for (int i = 0; i < 256 * 256; i++)
         texels[i] = ((i >> 4) ^ (i >> 12)) & 1 ? 0xff40c0ffu : 0xff202020u;
      glGenTextures(1, &tex);
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      free(texels);
   }
   {
      /* (8 texels more: each frame starts its texels a texel further on) */
      up_texels = malloc(((size_t)UP * UP + 8) * 4);
      for (size_t i = 0; i < (size_t)UP * UP + 8; i++)
         up_texels[i] = (uint32_t)(i * 2654435761u);
      glGenTextures(1, &up_tex);
      glBindTexture(GL_TEXTURE_2D, up_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, UP, UP, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, up_texels);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glGenTextures(1, &atlas_tex);
      glBindTexture(GL_TEXTURE_2D, atlas_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ATLAS, ATLAS, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, up_texels);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   }
   {
      /* a 128x128 grid over the target: 32,258 triangles of a few pixels each */
      enum { G = 128 };
      GLfloat *v = malloc(G * G * 2 * sizeof(*v));
      GLushort *ix = malloc((G - 1) * (G - 1) * 6 * sizeof(*ix));
      unsigned k = 0;

      for (int y = 0; y < G; y++)
         for (int x = 0; x < G; x++) {
            v[2 * (y * G + x)] = -0.9f + 1.8f * x / (G - 1);
            v[2 * (y * G + x) + 1] = -0.9f + 1.8f * y / (G - 1);
         }
      for (int y = 0; y < G - 1; y++)
         for (int x = 0; x < G - 1; x++) {
            GLushort a = y * G + x, b = a + 1, c = a + G, d = c + 1;

            ix[k++] = a, ix[k++] = b, ix[k++] = c, ix[k++] = b, ix[k++] = d, ix[k++] = c;
         }
      mesh_indices = k;
      glGenBuffers(1, &mesh_vbo);
      glBindBuffer(GL_ARRAY_BUFFER, mesh_vbo);
      glBufferData(GL_ARRAY_BUFFER, G * G * 2 * sizeof(*v), v, GL_STATIC_DRAW);
      glGenBuffers(1, &mesh_ibo);
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh_ibo);
      glBufferData(GL_ELEMENT_ARRAY_BUFFER, k * sizeof(*ix), ix, GL_STATIC_DRAW);
      free(v);
      free(ix);
   }

   {
      double px = (double)w * h * QUADS / 1e6, fps;

      fps = run(secs, draw_fill);
      printf("fill: %.1f fps, %.0f Mpix/s\n", fps, fps * px);
      if (depth) {
         fps = run(secs, draw_fill_depth);
         printf("fill-depth: %.1f fps, %.0f Mpix/s\n", fps, fps * px);
      }
      fps = run(secs, draw_blend);
      printf("fill-blend: %.1f fps, %.0f Mpix/s\n", fps, fps * px);
      fps = run(secs, draw_tex);
      printf("tex: %.1f fps, %.0f Mtexel-pix/s\n", fps, fps * px);
      fps = run(secs, draw_verts);
      printf("verts: %.1f fps, %.2f Mtri/s\n", fps, fps * mesh_indices / 3 / 1e6);
      fps = run(secs, draw_rows);
      printf("rows: %.1f fps, %.2f Mtri/s\n", fps, fps * mesh_indices / 3 / 1e6);
      fps = run(secs, draw_upload);
      printf("upload: %.1f fps, %.0f MB/s\n", fps, fps * UP * UP * 4 / 1e6);
      fps = run(secs, draw_upload_new);
      printf("upload-new: %.1f fps, %.0f MB/s\n", fps, fps * UP * UP * 4 / 1e6);
      fps = run(secs, draw_upload_sub);
      printf("upload-sub: %.1f fps, %.0f MB/s\n", fps, fps * 64 * 64 * 64 * 4 / 1e6);
      fps = run_busy(secs, draw_busy_video);
      printf("busy-video: %.1f fps, %.0f MB/s\n", fps, fps * UP * UP * 4 / 1e6);
      fps = run_busy(secs, draw_busy_atlas);
      printf("busy-atlas: %.1f fps, %.0f updates/s\n", fps, fps * 8);
   }
   {
      uint32_t *px = malloc((size_t)w * h * 4), sum = 0;

      up_frame = 0;
      glBindTexture(GL_TEXTURE_2D, up_tex);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, UP, UP, GL_RGBA,
                      GL_UNSIGNED_BYTE, up_texels);
      draw_upload_sub();
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      draw_up_quad(up_tex);
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      for (size_t i = 0; i < (size_t)w * h; i++)
         sum = (sum ^ px[i]) * 16777619u;
      printf("upload readback: %08x\n", sum);

      /* each draw in its eighth, none read back before the end */
      up_frame = 0;
      for (unsigned f = 0; f < 8; f++) {
         draw_busy_video();
         glFlush();
      }
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      sum = 0;
      for (size_t i = 0; i < (size_t)w * h; i++)
         sum = (sum ^ px[i]) * 16777619u;
      printf("busy-video readback: %08x\n", sum);
      glBindTexture(GL_TEXTURE_2D, atlas_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ATLAS, ATLAS, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, up_texels);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      up_frame = 0;
      for (unsigned f = 0; f < 8; f++) {
         draw_busy_atlas();
         glFlush();
      }
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      sum = 0;
      for (size_t i = 0; i < (size_t)w * h; i++)
         sum = (sum ^ px[i]) * 16777619u;
      printf("busy-atlas readback: %08x\n", sum);
      free(px);
   }
   if (glGetError() != GL_NO_ERROR)
      printf("GL error at the end\n");
   return 0;
}
