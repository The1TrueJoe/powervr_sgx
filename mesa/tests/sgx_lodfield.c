/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_lodfield: what T0 b17-26 do to the SGX544 sampler's level of detail. Level l of a mipmapped texture (a cube's
 * faces alike) holds the value l * P_STEP all over; a quad is drawn at a level of detail of -1 to 8 in quarters,
 * LINEAR_MIPMAP_LINEAR (or NEAREST), and the level read is printed for each. SGX_DEP_T0 gives the draws' T0 word,
 * read once a context: each run of the table has a context of its own. SGX_DEBUG=draw prints the word a draw has
 * without it.
 *
 *   sgx_lodfield [cube|2d] [linear|nearest] T0...     (hexadecimal, the whole word)
 *
 * Built and run as sgx_e3probe544.c says.
 */

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P_SIDE     128u /* the texture's */
#define P_LEVELS   8u
#define P_PX       32u /* the quad's side */
#define P_STEP     32u
#define P_CHANNELS 4u
#define P_LOD_FROM (-4) /* in quarters */
#define P_LOD_TO   36
#define P_FACES    6u

static GLuint
shader(GLenum kind, const char *src)
{
   GLuint s = glCreateShader(kind);
   GLint ok = 0;
   char log[1024];

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "shader: %s\n", log);
      exit(2);
   }
   return s;
}

int
main(int argc, char **argv)
{
   const int cube = argc > 1 && !strcmp(argv[1], "cube"), linear = argc > 2 && !strcmp(argv[2], "linear");
   const GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   const EGLint want[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                          EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   static uint8_t texels[P_SIDE * P_SIDE * P_CHANNELS], got[P_PX * P_PX * P_CHANNELS];
   EGLConfig cfg;
   EGLint n = 0;

   if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, want, &cfg, 1, &n) || !n)
      return 2;
   printf("lod     ");
   for (int q = P_LOD_FROM; q <= P_LOD_TO; q += 2)
      printf(" %5.2f", q / 4.0);
   printf("\n");
   for (int a = 3; a < argc; a++) {
      GLuint tex;

      setenv("SGX_DEP_T0", argv[a], 1);
      EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, version);
      if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
         return 2;

      GLuint prog = glCreateProgram(), fbo, rb;

      glAttachShader(prog, shader(GL_VERTEX_SHADER,
                                  "#version 300 es\nuniform float k; out highp vec2 v;\n"
                                  "void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1) * 2.0 - 1.0;\n"
                                  "  v = p * k; gl_Position = vec4(p, 0.0, 1.0); }\n"));
      glAttachShader(prog, shader(GL_FRAGMENT_SHADER,
                                  cube ? "#version 300 es\nprecision highp float;\nuniform highp samplerCube s;\n"
                                         "in highp vec2 v; out vec4 o; void main() { o = texture(s, vec3(v, 1.0)); }\n"
                                       : "#version 300 es\nprecision highp float;\nuniform highp sampler2D s;\n"
                                         "in highp vec2 v; out vec4 o; void main() { o = texture(s, v * 0.5 + 0.5); }\n"));
      glLinkProgram(prog);
      glUseProgram(prog);
      glGenRenderbuffers(1, &rb);
      glBindRenderbuffer(GL_RENDERBUFFER, rb);
      glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, P_PX, P_PX);
      glGenFramebuffers(1, &fbo);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
      glViewport(0, 0, P_PX, P_PX);
      glGenTextures(1, &tex);
      glBindTexture(target, tex);
      glTexParameteri(target, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
      glTexParameteri(target, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
      glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexStorage2D(target, P_LEVELS, GL_RGBA8, P_SIDE, P_SIDE);
      for (unsigned l = 0; l < P_LEVELS; l++) {
         memset(texels, l * P_STEP, sizeof(texels));
         for (unsigned f = 0; f < (cube ? P_FACES : 1); f++)
            glTexSubImage2D(cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : target, l, 0, 0, P_SIDE >> l, P_SIDE >> l,
                            GL_RGBA, GL_UNSIGNED_BYTE, texels);
      }
      printf("%-8s", argv[a]);
      for (int q = P_LOD_FROM; q <= P_LOD_TO; q += 2) {
         /* v spans 2k over P_PX pixels, a texel every 1 / P_SIDE of 2 */
         glUniform1f(glGetUniformLocation(prog, "k"), exp2f(q / 4.0f) * P_PX / P_SIDE);
         glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
         glReadPixels(0, 0, P_PX, P_PX, GL_RGBA, GL_UNSIGNED_BYTE, got);
         printf(" %5.2f", got[(P_PX / 2 * P_PX + P_PX / 2) * P_CHANNELS] / (float)P_STEP);
      }
      printf("  error %#x\n", glGetError());
      eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      eglDestroyContext(d, c);
   }
   return 0;
}
