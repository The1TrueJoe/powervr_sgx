/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_spec544: which GL call of a texture specification sequence raises an error. Each
 * step is one call (or a few) followed by glGetError; a failing step prints its name and
 * the error. No pixel is compared: this is the dEQP functional.texture.specification
 * sequences (glTexImage2D, glTexSubImage2D with the unpack alignments, glCopyTexImage2D,
 * glCopyTexSubImage2D, cube faces) with the error code visible.
 *
 *   sgx_spec544              every step; the exit status is the number of errors
 *   sgx_spec544 -v           also the steps that pass
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TARGET_PX      64
#define DATA_BYTES_MAX (128 * 128 * 4 + 64)
#define SUB_INSET      3
#define SUB_SIZE_DIV   2
#define COPY_SIZE_DIV  2
#define COPY_OFFSET    4
#define ALIGN_COUNT    4
#define ALIGN_WIDTH    13
#define ALIGN_HEIGHT   9
#define NPOT_W         61
#define NPOT_H         37
#define POT_W          64
#define POT_H          64
#define CUBE_SIZE      32
#define CUBE_FACES     6

struct fmt {
   const char *name;
   GLenum internal, format, type;
   unsigned bpp;
};

static const struct fmt formats[] = {
   {"alpha", GL_ALPHA, GL_ALPHA, GL_UNSIGNED_BYTE, 1},
   {"luminance", GL_LUMINANCE, GL_LUMINANCE, GL_UNSIGNED_BYTE, 1},
   {"luminance_alpha", GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, 2},
   {"rgb565", GL_RGB, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2},
   {"rgb888", GL_RGB, GL_RGB, GL_UNSIGNED_BYTE, 3},
   {"rgba4444", GL_RGBA, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 2},
   {"rgba5551", GL_RGBA, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2},
   {"rgba8888", GL_RGBA, GL_RGBA, GL_UNSIGNED_BYTE, 4},
};
#define N_FORMATS (sizeof(formats) / sizeof(formats[0]))

static const GLenum faces[CUBE_FACES] = {
   GL_TEXTURE_CUBE_MAP_POSITIVE_X, GL_TEXTURE_CUBE_MAP_NEGATIVE_X,
   GL_TEXTURE_CUBE_MAP_POSITIVE_Y, GL_TEXTURE_CUBE_MAP_NEGATIVE_Y,
   GL_TEXTURE_CUBE_MAP_POSITIVE_Z, GL_TEXTURE_CUBE_MAP_NEGATIVE_Z,
};

static int verbose, errors;
static uint8_t data[DATA_BYTES_MAX];

static void
step(const char *what, const char *fmt_name, unsigned a, unsigned b)
{
   GLenum e = glGetError();

   if (e != GL_NO_ERROR) {
      printf("ERROR 0x%04x  %s  %s  %u %u\n", e, what, fmt_name, a, b);
      errors++;
   } else if (verbose) {
      printf("ok            %s  %s  %u %u\n", what, fmt_name, a, b);
   }
}

static void
texture_steps(const struct fmt *f, unsigned w, unsigned h)
{
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, f->internal, w, h, 0, f->format, f->type, data);
   step("TexImage2D data", f->name, w, h);
   glTexImage2D(GL_TEXTURE_2D, 0, f->internal, w, h, 0, f->format, f->type, NULL);
   step("TexImage2D empty", f->name, w, h);
   glTexSubImage2D(GL_TEXTURE_2D, 0, SUB_INSET, SUB_INSET, w / SUB_SIZE_DIV, h / SUB_SIZE_DIV,
                   f->format, f->type, data);
   step("TexSubImage2D", f->name, w, h);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   step("TexParameter", f->name, w, h);
   glTexImage2D(GL_TEXTURE_2D, 1, f->internal, w / 2, h / 2, 0, f->format, f->type, data);
   step("TexImage2D level 1", f->name, w, h);
   glGenerateMipmap(GL_TEXTURE_2D);
   step("GenerateMipmap", f->name, w, h);
   glDeleteTextures(1, &t);
   step("DeleteTextures", f->name, w, h);
}

static void
align_steps(const struct fmt *f)
{
   static const GLint aligns[ALIGN_COUNT] = {1, 2, 4, 8};
   GLuint t;

   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   for (unsigned k = 0; k < ALIGN_COUNT; k++) {
      glPixelStorei(GL_UNPACK_ALIGNMENT, aligns[k]);
      glTexImage2D(GL_TEXTURE_2D, 0, f->internal, ALIGN_WIDTH, ALIGN_HEIGHT, 0, f->format, f->type,
                   data);
      step("TexImage2D align", f->name, aligns[k], ALIGN_WIDTH);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 1, ALIGN_WIDTH - 2, ALIGN_HEIGHT - 2, f->format, f->type,
                      data);
      step("TexSubImage2D align", f->name, aligns[k], ALIGN_WIDTH);
   }
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glDeleteTextures(1, &t);
}

/* the copies read the framebuffer: an RGBA8 window, so only formats it can supply */
static void
copy_steps(const struct fmt *f)
{
   GLuint t;
   unsigned n = TARGET_PX / COPY_SIZE_DIV;

   glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   glCopyTexImage2D(GL_TEXTURE_2D, 0, f->internal, 0, 0, n, n, 0);
   step("CopyTexImage2D", f->name, n, n);
   glCopyTexSubImage2D(GL_TEXTURE_2D, 0, COPY_OFFSET, COPY_OFFSET, 0, 0, n / 2, n / 2);
   step("CopyTexSubImage2D", f->name, n, n);
   glTexImage2D(GL_TEXTURE_2D, 0, f->internal, n, n, 0, f->format, f->type, data);
   step("TexImage2D before CopyTexSubImage2D", f->name, n, n);
   glCopyTexSubImage2D(GL_TEXTURE_2D, 0, COPY_OFFSET, COPY_OFFSET, 0, 0, n / 2, n / 2);
   step("CopyTexSubImage2D into uploaded", f->name, n, n);
   glDeleteTextures(1, &t);
}

static void
cube_steps(const struct fmt *f)
{
   GLuint t;
   GLint max = 0;

   glGetIntegerv(GL_MAX_CUBE_MAP_TEXTURE_SIZE, &max);
   if (verbose || max < CUBE_SIZE)
      printf("GL_MAX_CUBE_MAP_TEXTURE_SIZE = %d\n", max);
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_CUBE_MAP, t);
   for (unsigned k = 0; k < CUBE_FACES; k++) {
      glTexImage2D(faces[k], 0, f->internal, CUBE_SIZE, CUBE_SIZE, 0, f->format, f->type, data);
      step("TexImage2D cube face", f->name, k, CUBE_SIZE);
   }
   glTexSubImage2D(faces[0], 0, 1, 1, CUBE_SIZE / 2, CUBE_SIZE / 2, f->format, f->type, data);
   step("TexSubImage2D cube face", f->name, 0, CUBE_SIZE);
   glDeleteTextures(1, &t);
}

int
main(int argc, char **argv)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, TARGET_PX, EGL_HEIGHT, TARGET_PX, EGL_NONE};
   static const EGLint xattr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint nc = 0;

   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], "-v"))
         verbose = 1;
   for (unsigned i = 0; i < sizeof(data); i++)
      data[i] = (uint8_t)(i * 7 + 1);
   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &nc) || !nc) {
      fprintf(stderr, "sgx_spec544: no EGL config\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xattr);

   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "sgx_spec544: no context\n");
      return 2;
   }
   glViewport(0, 0, TARGET_PX, TARGET_PX);
   for (unsigned k = 0; k < N_FORMATS; k++) {
      texture_steps(&formats[k], POT_W, POT_H);
      texture_steps(&formats[k], NPOT_W, NPOT_H);
      align_steps(&formats[k]);
      copy_steps(&formats[k]);
      cube_steps(&formats[k]);
   }
   printf("sgx_spec544: %d errors\n", errors);
   return errors ? 1 : 0;
}
