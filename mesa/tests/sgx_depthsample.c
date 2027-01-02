/*
 * SPDX-License-Identifier: MIT
 */

/* Render into a depth texture, sample it, then repeat with another
 * depth. Switch between color and depth on the same sampler and program.
 * With a byte unpack of the F32 depth, 0.5 comes back black.
 *
 * EGL_PLATFORM=surfaceless sgx_depthsample
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
attach(GLuint program, GLenum stage, const char *source)
{
   GLuint shader = glCreateShader(stage);
   glShaderSource(shader, 1, &source, NULL);
   glCompileShader(shader);
   glAttachShader(program, shader);
   glDeleteShader(shader);
}

static GLuint
texture(GLenum format, GLenum type, const void *data)
{
   GLuint name;
   glGenTextures(1, &name);
   glBindTexture(GL_TEXTURE_2D, name);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexImage2D(GL_TEXTURE_2D, 0, format, 32, 32, 0, format, type, data);
   return name;
}

static int
sample(GLuint name, int y, int expected)
{
   unsigned char rgba[4];

   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glBindTexture(GL_TEXTURE_2D, name);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(16, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
   GLenum error = glGetError();
   printf("red %u expected %d, GL error %#x\n", rgba[0], expected, error);
   return error != GL_NO_ERROR || abs((int)rgba[0] - expected) > 1;
}

int
main(void)
{
   static const EGLint attr[] = {
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE
   };
   static const EGLint pb[] = {EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE};
   static const EGLint es[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const GLfloat corners[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n;
   if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, attr, &cfg, 1, &n) || !n)
      return 1;
   EGLSurface surface = eglCreatePbufferSurface(d, cfg, pb);
   EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, es);
   if (!surface || !ctx || !eglMakeCurrent(d, surface, surface, ctx))
      return 1;

   const char *ext = (const char *)glGetString(GL_EXTENSIONS);
   const char *name = "GL_OES_depth_texture";
   const char *match = ext ? strstr(ext, name) : NULL;
   while (match && match[strlen(name)] && match[strlen(name)] != ' ')
      match = strstr(match + strlen(name), name);
   if (!match) {
      printf("GL_OES_depth_texture unavailable\n");
      return 77;
   }

   GLuint p = glCreateProgram();
   attach(p, GL_VERTEX_SHADER,
          "attribute vec2 pos; varying highp vec2 uv;"
          "void main(){ gl_Position=vec4(pos,0.,1.); uv=pos*.5+.5; }");
   attach(p, GL_FRAGMENT_SHADER,
          "precision highp float; varying highp vec2 uv; uniform sampler2D tex;"
          "void main(){ gl_FragColor=vec4(texture2D(tex,uv).r); }");
   glBindAttribLocation(p, 0, "pos");
   glLinkProgram(p);
   GLint linked;
   glGetProgramiv(p, GL_LINK_STATUS, &linked);
   if (!linked)
      return 1;
   glUseProgram(p);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);

   unsigned char pixels[32 * 32 * 4];
   memset(pixels, 96, sizeof(pixels));
   GLuint color = texture(GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   GLuint depth = texture(GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
   GLuint fbo;
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      return 1;

   int failed = 0;
   unsigned int words[32 * 32];
   for (unsigned i = 0; i < 32 * 32; i++)
      words[i] = i / 32 < 16 ? 0x40000000u : 0x80000000u;
   glBindFramebuffer(GL_FRAMEBUFFER, 0);
   glBindTexture(GL_TEXTURE_2D, depth);
   glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 32, 32, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, words);
   failed |= sample(depth, 8, 64);
   failed |= sample(depth, 24, 128);
   for (unsigned i = 1; i <= 3; i++) {
      failed |= sample(color, 16, 96);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      glClearDepthf(i * 0.25f);
      glClear(GL_DEPTH_BUFFER_BIT);
      failed |= sample(depth, 16, i * 64);
   }
   failed |= sample(color, 16, 96);
   eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
   eglDestroyContext(d, ctx);
   eglDestroySurface(d, surface);
   eglTerminate(d);
   return failed;
}
