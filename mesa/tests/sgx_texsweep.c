/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_texsweep: each .shader_test's program drawn once over an FBO, its pixels written to a file,
 * so that two runs (the driver's merged PDS sample on, and off with SGX_PDS_MERGE=0) can be
 * compared byte for byte. The program's vertex shader takes "pos" (a quad over the target) and
 * "uv" (0-1 over it); its samplers s0, s1, ... read units 0, 1, ..., each a texture of its own
 * deterministic contents, NEAREST, REPEAT.
 *
 *   sgx_texsweep OUTDIR FILE.shader_test...
 *
 * Writes OUTDIR/<name>.rgba (TARGET_PX x TARGET_PX RGBA) and prints a line a file: its name and
 * "ok", or what failed (a compile, a link, a GL error). Exit 0 when every file was drawn.
 *
 * Build: zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 -I<mesa>/include sgx_texsweep.c
 *   -L<lib> -lEGL -lGLESv2 -o sgx_texsweep. Run with EGL_PLATFORM=surfaceless.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define TARGET_PX       64
#define TEX_PX          16
#define UNITS_MAX       16
#define SOURCE_MAX      65536
#define NAME_MAX_CHARS  256
#define TEXEL_SEED      0x9e3779b9u
#define TEXEL_MUL       1664525u
#define TEXEL_ADD       1013904223u
#define QUAD_VERTS      4
#define POS_COMPS       2
#define UV_COMPS        2

static char vs_src[SOURCE_MAX], fs_src[SOURCE_MAX];

/* the [vertex shader] and [fragment shader] sections of a .shader_test */
static int
read_shader_test(const char *path)
{
   FILE *f = fopen(path, "r");
   char line[1024];
   char *dst = NULL;
   size_t *len = NULL, vs_len = 0, fs_len = 0;

   if (!f)
      return -1;
   vs_src[0] = fs_src[0] = 0;
   while (fgets(line, sizeof(line), f)) {
      if (line[0] == '[') {
         if (!strncmp(line, "[vertex shader]", 15)) {
            dst = vs_src;
            len = &vs_len;
         } else if (!strncmp(line, "[fragment shader]", 17)) {
            dst = fs_src;
            len = &fs_len;
         } else {
            dst = NULL;
         }
         continue;
      }
      if (dst && *len + strlen(line) + 1 < SOURCE_MAX) {
         strcpy(dst + *len, line);
         *len += strlen(line);
      }
   }
   fclose(f);
   return vs_len && fs_len ? 0 : -1;
}

static GLuint
shader(GLenum kind, const char *src, char *why, size_t why_len)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, (GLsizei)why_len, NULL, why);
      glDeleteShader(s);
      return 0;
   }
   return s;
}

int
main(int argc, char **argv)
{
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint cfg_attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                                     EGL_PBUFFER_BIT, EGL_NONE};
   static const GLfloat pos[QUAD_VERTS * POS_COMPS] = {-1, -1, 1, -1, -1, 1, 1, 1};
   static const GLfloat uv[QUAD_VERTS * UV_COMPS] = {0, 0, 1, 0, 0, 1, 1, 1};
   static uint8_t texels[TEX_PX * TEX_PX * 4], pixels[TARGET_PX * TARGET_PX * 4];
   GLuint tex[UNITS_MAX], fbo;
   EGLConfig cfg;
   EGLint n = 0;
   int failed = 0;

   if (argc < 3) {
      fprintf(stderr, "usage: sgx_texsweep OUTDIR FILE.shader_test...\n");
      return 2;
   }
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n)
      return 3;
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
      return 3;

   glGenTextures(UNITS_MAX, tex);
   uint32_t r = TEXEL_SEED;
   for (unsigned u = 0; u < UNITS_MAX; u++) {
      for (unsigned i = 0; i < sizeof(texels); i++) {
         r = r * TEXEL_MUL + TEXEL_ADD;
         texels[i] = (uint8_t)(r >> 24);
      }
      glActiveTexture(GL_TEXTURE0 + u);
      glBindTexture(GL_TEXTURE_2D, tex[u]);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX_PX, TEX_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
   }
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   GLuint ct;
   glGenTextures(1, &ct);
   glActiveTexture(GL_TEXTURE0 + UNITS_MAX - 1);
   glBindTexture(GL_TEXTURE_2D, ct);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TARGET_PX, TARGET_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);
   /* (the target's own unit given back its sampled texture) */
   glBindTexture(GL_TEXTURE_2D, tex[UNITS_MAX - 1]);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      return 4;
   glViewport(0, 0, TARGET_PX, TARGET_PX);

   for (int a = 2; a < argc; a++) {
      char why[512] = "", name[NAME_MAX_CHARS], out[2 * NAME_MAX_CHARS];
      const char *base = strrchr(argv[a], '/') ? strrchr(argv[a], '/') + 1 : argv[a];

      snprintf(name, sizeof(name), "%s", base);
      if (strstr(name, ".shader_test"))
         *strstr(name, ".shader_test") = 0;
      if (read_shader_test(argv[a])) {
         printf("%s unreadable\n", name);
         failed++;
         continue;
      }
      GLuint vs = shader(GL_VERTEX_SHADER, vs_src, why, sizeof(why));
      GLuint fs = vs ? shader(GL_FRAGMENT_SHADER, fs_src, why, sizeof(why)) : 0;
      if (!vs || !fs) {
         printf("%s compile: %s\n", name, why);
         failed++;
         continue;
      }
      GLuint p = glCreateProgram();
      GLint ok = 0;
      glAttachShader(p, vs);
      glAttachShader(p, fs);
      glBindAttribLocation(p, 0, "pos");
      glBindAttribLocation(p, 1, "uv");
      glLinkProgram(p);
      glGetProgramiv(p, GL_LINK_STATUS, &ok);
      if (!ok) {
         glGetProgramInfoLog(p, sizeof(why), NULL, why);
         printf("%s link: %s\n", name, why);
         failed++;
         continue;
      }
      glUseProgram(p);
      for (unsigned u = 0; u < UNITS_MAX; u++) {
         char s[8];
         snprintf(s, sizeof(s), "s%u", u);
         GLint loc = glGetUniformLocation(p, s);
         if (loc >= 0)
            glUniform1i(loc, (GLint)u);
      }
      glVertexAttribPointer(0, POS_COMPS, GL_FLOAT, GL_FALSE, 0, pos);
      glVertexAttribPointer(1, UV_COMPS, GL_FLOAT, GL_FALSE, 0, uv);
      glEnableVertexAttribArray(0);
      glEnableVertexAttribArray(1);
      glClearColor(0, 0, 0, 0);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, QUAD_VERTS);
      glReadPixels(0, 0, TARGET_PX, TARGET_PX, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
      GLenum err = glGetError();
      glDeleteProgram(p);
      glDeleteShader(vs);
      glDeleteShader(fs);
      if (err != GL_NO_ERROR) {
         printf("%s gl error 0x%x\n", name, err);
         failed++;
         continue;
      }
      snprintf(out, sizeof(out), "%s/%s.rgba", argv[1], name);
      FILE *f = fopen(out, "wb");
      if (!f || fwrite(pixels, 1, sizeof(pixels), f) != sizeof(pixels)) {
         printf("%s write failed\n", name);
         failed++;
      } else {
         printf("%s ok\n", name);
      }
      if (f)
         fclose(f);
   }
   eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglTerminate(dpy);
   return failed ? 1 : 0;
}
