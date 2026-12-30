/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_es_newext: the three extensions the OpenGL 3.1 merge put on ES contexts, which dEQP's GLES2 and
 * GLES3 mustpass lists do not test: GL_EXT_sRGB_write_control (an sRGB target written encoded with
 * FRAMEBUFFER_SRGB_EXT on, raw with it off), GL_NV_generate_mipmap_sRGB (glGenerateMipmap of an sRGB
 * texture averages the decoded values) and GL_NV_shader_noperspective_interpolation (a noperspective
 * varying is interpolated in screen space). A surfaceless EGL context, OpenGL ES 3.0. Prints a line a
 * case and one RESULT line; exit 0 when all pass. Build: cc -O1 sgx_es_newext.c -lEGL.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NX_EGL_PLATFORM_SURFACELESS 0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */
#define NX_FRAMEBUFFER_SRGB_EXT     0x8DB9 /* EXT_sRGB_write_control */
#define NX_PBUFFER_PX               16
#define NX_TARGET_PX                32
#define NX_CHANNELS                 4
#define NX_SLACK                    3     /* bytes */
#define NX_HALF_BYTE                128   /* 0.5 stored raw (unorm 8, rounded) */
#define NX_HALF_SRGB_BYTE           188   /* 0.5 linear stored sRGB-encoded */
#define NX_WHITE_BYTE               255
#define NX_BLACK_BYTE               0
#define NX_MIP_PX                   2     /* the sRGB mipmap's base: 2 x 2 */
#define NX_FAR_W                    4.0f  /* the noperspective quad's right-hand w */

#define NX_FUNCS(X)                                                                            \
   X(const GLubyte *, glGetString, (GLenum))                                                   \
   X(GLenum, glGetError, (void))                                                               \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                       \
   X(void, glEnable, (GLenum))                                                                 \
   X(void, glDisable, (GLenum))                                                                \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))             \
   X(void, glPixelStorei, (GLenum, GLint))                                                     \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                 \
   X(void, glBindTexture, (GLenum, GLuint))                                                    \
   X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum,       \
                          const void *))                                                       \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                           \
   X(void, glGenerateMipmap, (GLenum))                                                         \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                             \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                    \
   X(GLenum, glCheckFramebufferStatus, (GLenum))                                               \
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
   X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))   \
   X(void, glEnableVertexAttribArray, (GLuint))                                                \
   X(void, glDrawArrays, (GLenum, GLint, GLsizei))

#define NX_DECL(ret, name, args) static ret(*p_##name) args;
NX_FUNCS(NX_DECL)

static int bad;

static int
context(void)
{
   PFNEGLGETPLATFORMDISPLAYEXTPROC gpd =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
   EGLDisplay dpy = gpd ? gpd(NX_EGL_PLATFORM_SURFACELESS, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
   const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                              EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                              EGL_NONE};
   const EGLint pb_attr[] = {EGL_WIDTH, NX_PBUFFER_PX, EGL_HEIGHT, NX_PBUFFER_PX, EGL_NONE};
   const EGLint es3_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;

   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
       !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n)
      return 0;
   EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pb_attr);
   EGLContext c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, es3_attr);

   if (s == EGL_NO_SURFACE || c == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, s, s, c))
      return 0;
#define NX_LOAD(ret, name, args)                                                               \
   if (!(p_##name = (ret(*) args)eglGetProcAddress(#name)))                                    \
      return 0;
   NX_FUNCS(NX_LOAD)
   return 1;
}

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = p_glCreateShader(type);
   GLint ok = 0;
   char log[1024];

   p_glShaderSource(s, 1, &src, NULL);
   p_glCompileShader(s);
   p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile failed: %s\n", log);
      bad++;
   }
   return s;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = p_glCreateProgram();
   GLint ok = 0;
   char log[1024];

   p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   p_glBindAttribLocation(p, 0, "pos");
   p_glLinkProgram(p);
   p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok) {
      p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
      printf("link failed: %s\n", log);
      bad++;
   }
   return p;
}

/* an RGBA8 or SRGB8_ALPHA8 texture of side px as the color target */
static GLuint
target(GLenum internal, int px, GLuint *tex)
{
   GLuint fb;

   p_glGenTextures(1, tex);
   p_glBindTexture(GL_TEXTURE_2D, *tex);
   p_glTexImage2D(GL_TEXTURE_2D, 0, internal, px, px, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   p_glGenFramebuffers(1, &fb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
   p_glViewport(0, 0, px, px);
   return fb;
}

static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};

static int
near(int got, int want)
{
   return got >= want - NX_SLACK && got <= want + NX_SLACK;
}

static void
report(const char *name, int ok, int got, int want)
{
   printf("%s %s (got %d, want %d)\n", name, ok ? "PASS" : "FAIL", got, want);
   bad += !ok;
}

/* EXT_sRGB_write_control: 0.5 drawn into an sRGB target, encoded (188) with FRAMEBUFFER_SRGB_EXT on
 * (the ES default), raw (128) with it off */
static void
case_write_control(void)
{
   static const char *vs = "#version 300 es\nin vec2 pos;\nvoid main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
   static const char *fs = "#version 300 es\nprecision mediump float;\nout vec4 c;\n"
                           "void main() { c = vec4(0.5, 0.5, 0.5, 1.0); }\n";
   unsigned char px[NX_CHANNELS];
   GLuint tex, p = program(vs, fs);

   target(GL_SRGB8_ALPHA8, NX_TARGET_PX, &tex);
   p_glUseProgram(p);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   p_glEnableVertexAttribArray(0);
   for (int on = 1; on >= 0; on--) {
      if (on)
         p_glEnable(NX_FRAMEBUFFER_SRGB_EXT);
      else
         p_glDisable(NX_FRAMEBUFFER_SRGB_EXT);
      p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      p_glReadPixels(NX_TARGET_PX / 2, NX_TARGET_PX / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
      const int want = on ? NX_HALF_SRGB_BYTE : NX_HALF_BYTE;
      report(on ? "srgb_write_control.on" : "srgb_write_control.off", near(px[0], want), px[0], want);
   }
   p_glEnable(NX_FRAMEBUFFER_SRGB_EXT);
   if (p_glGetError() != GL_NO_ERROR) {
      printf("srgb_write_control GL error\n");
      bad++;
   }
}

/* NV_generate_mipmap_sRGB: a 2 x 2 sRGB texture, two texels black and two white, mipmapped: level 1
 * is the decoded average, 0.5, stored encoded (188), not the bytes' average (128) */
static void
case_mipmap_srgb(void)
{
   const unsigned char texels[NX_MIP_PX * NX_MIP_PX * NX_CHANNELS] = {
      NX_BLACK_BYTE, NX_BLACK_BYTE, NX_BLACK_BYTE, NX_WHITE_BYTE, NX_WHITE_BYTE, NX_WHITE_BYTE, NX_WHITE_BYTE, NX_WHITE_BYTE,
      NX_WHITE_BYTE, NX_WHITE_BYTE, NX_WHITE_BYTE, NX_WHITE_BYTE, NX_BLACK_BYTE, NX_BLACK_BYTE, NX_BLACK_BYTE, NX_WHITE_BYTE};
   unsigned char px[NX_CHANNELS];
   GLuint tex, fb;

   p_glGenTextures(1, &tex);
   p_glBindTexture(GL_TEXTURE_2D, tex);
   p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   p_glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, NX_MIP_PX, NX_MIP_PX, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
   p_glGenerateMipmap(GL_TEXTURE_2D);
   p_glGenFramebuffers(1, &fb);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fb);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 1);
   if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      printf("generate_mipmap_srgb FAIL (level 1 not a complete target)\n");
      bad++;
      return;
   }
   p_glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   report("generate_mipmap_srgb", near(px[0], NX_HALF_SRGB_BYTE), px[0], NX_HALF_SRGB_BYTE);
}

/* NV_shader_noperspective_interpolation: a quad whose right edge has w = NX_FAR_W, v 0 at the left and
 * 1 at the right: noperspective, the middle column reads 0.5; smooth would read 1/(1 + w) = 0.2 */
static void
case_noperspective(void)
{
   static const char *vs = "#version 300 es\n#extension GL_NV_shader_noperspective_interpolation : require\n"
                           "in vec2 pos;\nnoperspective out float v;\nuniform float w;\n"
                           "void main() { float k = pos.x > 0.0 ? 4.0 : 1.0;\n"
                           "  v = pos.x > 0.0 ? 1.0 : 0.0; gl_Position = vec4(pos * k, 0.0, k); }\n";
   static const char *fs = "#version 300 es\n#extension GL_NV_shader_noperspective_interpolation : require\n"
                           "precision mediump float;\nnoperspective in float v;\nout vec4 c;\n"
                           "void main() { c = vec4(v, 0.0, 0.0, 1.0); }\n";
   unsigned char px[NX_CHANNELS];
   GLuint tex, p;

   if (!strstr((const char *)p_glGetString(GL_EXTENSIONS), "GL_NV_shader_noperspective_interpolation")) {
      printf("noperspective FAIL (not exposed)\n");
      bad++;
      return;
   }
   p = program(vs, fs);
   target(GL_RGBA8, NX_TARGET_PX, &tex);
   p_glUseProgram(p);
   p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   p_glEnableVertexAttribArray(0);
   p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   /* (the pixel left of the middle: its center is 1/2 a pixel short of 0.5) */
   p_glReadPixels(NX_TARGET_PX / 2 - 1, NX_TARGET_PX / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   const int want = NX_HALF_BYTE - NX_WHITE_BYTE / (2 * NX_TARGET_PX);
   report("noperspective", near(px[0], want), px[0], want);
}

int
main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   if (!context()) {
      printf("RESULT no context\n");
      return 2;
   }
   const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);

   if (strstr(ext, "GL_EXT_sRGB_write_control"))
      case_write_control();
   else
      printf("srgb_write_control not exposed\n");
   if (strstr(ext, "GL_NV_generate_mipmap_sRGB"))
      case_mipmap_srgb();
   else
      printf("generate_mipmap_srgb not exposed\n");
   case_noperspective();
   printf("RESULT %s (%d failed)\n", bad ? "FAIL" : "PASS", bad);
   return bad ? 1 : 0;
}
