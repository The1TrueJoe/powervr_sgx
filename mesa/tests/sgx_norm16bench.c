/* sgx_norm16bench: what a 16-bit norm texture costs to sample: a fullscreen
 * quad reading one texture of the format asked for, LINEAR (or NEAREST, or
 * mipmapped), drawn several times a frame.  Prints the format's stored bits
 * and milliseconds a draw; compare -f rgba16 with and without
 * SGX_DEBUG=nonorm16 (with it the driver stores GL_RGBA16 as RGBA8) and
 * SGX_NO_N16=1 (the F32 planes, not the copy the TPU filters), and with
 * -f rgba8.  -r draws into a texture of that format instead of the pbuffer
 * (an RGBA8 texture sampled with -f rgba8).
 *
 *   sgx_norm16bench [-f rgba16|rg16|r16|rgba16s|rg16s|r16s|rgba8]
 *                   [-r the same formats] [-t texture side] [-N (NEAREST)]
 *                   [-c (CLAMP_TO_EDGE)] [-m (mipmapped)] [-l draws a frame]
 *                   [-n frames] [-w width -h height]
 *
 * Surfaceless EGL, desktop GL (compatibility) on a pbuffer.
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_norm16bench sgx_norm16bench.c -ldl
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define GL_TEXTURE0_ARB              0x84C0
#define GL_FRAGMENT_PROGRAM_ARB      0x8804
#define GL_PROGRAM_FORMAT_ASCII_ARB  0x8875
#define GL_PROGRAM_ERROR_POSITION_ARB 0x864B
#define GL_PROGRAM_ERROR_STRING_ARB  0x8874
#define GL_R16_                      0x822A
#define GL_RG16_                     0x822C
#define GL_RG_                       0x8227
#define GL_RED_                      0x1903
#define GL_R16_SNORM_                0x8F98
#define GL_RG16_SNORM_               0x8F99
#define GL_RGBA16_SNORM_             0x8F9B
#define GL_FRAMEBUFFER_              0x8D40
#define GL_COLOR_ATTACHMENT0_        0x8CE0
#define GL_FRAMEBUFFER_COMPLETE_     0x8CD5
#define GL_CLAMP_TO_EDGE_            0x812F

#define EGLF(X)                                                                                    \
   X(EGLDisplay, eglGetPlatformDisplay, (EGLenum, void *, const EGLAttrib *))                     \
   X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                                 \
   X(EGLBoolean, eglBindAPI, (EGLenum))                                                            \
   X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))    \
   X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))           \
   X(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))                \
   X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))                \
   X(void *, eglGetProcAddress, (const char *))
#define GLF(X)                                                                                     \
   X(const GLubyte *, glGetString, (GLenum))                                                        \
   X(GLenum, glGetError, (void))                                                                   \
   X(void, glGetIntegerv, (GLenum, GLint *))                                                       \
   X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                           \
   X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                     \
   X(void, glClear, (GLbitfield))                                                                  \
   X(void, glEnable, (GLenum))                                                                     \
   X(void, glDisable, (GLenum))                                                                    \
   X(void, glBlendFunc, (GLenum, GLenum))                                                          \
   X(void, glGenTextures, (GLsizei, GLuint *))                                                     \
   X(void, glBindTexture, (GLenum, GLuint))                                                        \
   X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
   X(void, glTexParameteri, (GLenum, GLenum, GLint))                                               \
   X(void, glGetTexLevelParameteriv, (GLenum, GLint, GLenum, GLint *))                             \
   X(void, glBegin, (GLenum))                                                                      \
   X(void, glEnd, (void))                                                                          \
   X(void, glVertex2f, (GLfloat, GLfloat))                                                         \
   X(void, glFinish, (void))                                                                       \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glActiveTextureARB, (GLenum))                                                           \
   X(void, glMultiTexCoord4fARB, (GLenum, GLfloat, GLfloat, GLfloat, GLfloat))                     \
   X(void, glGenProgramsARB, (GLsizei, GLuint *))                                                  \
   X(void, glBindProgramARB, (GLenum, GLuint))                                                     \
   X(void, glProgramStringARB, (GLenum, GLenum, GLsizei, const void *))                            \
   X(void, glGenFramebuffers, (GLsizei, GLuint *))                                                 \
   X(void, glBindFramebuffer, (GLenum, GLuint))                                                    \
   X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                        \
   X(GLenum, glCheckFramebufferStatus, (GLenum))

#define DECL(r, n, a) static r(*p_##n) a;
EGLF(DECL)
GLF(DECL)

static double now(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static unsigned rnd_state = 12345;
static unsigned rnd(void)
{
   rnd_state = rnd_state * 1103515245u + 12345u;
   return rnd_state >> 8;
}

/* the DRM client's memory lines (fdinfo drm-total-*, drm-resident-*), one
 * line, so that a texture's device memory shows as their difference */
static void drm_mem(const char *when)
{
   DIR *dir = opendir("/proc/self/fdinfo");
   struct dirent *de;
   char path[64], line[256];

   printf("drm memory %s:", when);
   while (dir && (de = readdir(dir))) {
      snprintf(path, sizeof(path), "/proc/self/fdinfo/%s", de->d_name);
      FILE *f = fopen(path, "r");
      int drm = 0;

      while (f && fgets(line, sizeof(line), f)) {
         if (!strncmp(line, "drm-driver:", 11))
            drm = 1;
         if (drm && (!strncmp(line, "drm-total-", 10) || !strncmp(line, "drm-resident-", 13))) {
            line[strcspn(line, "\n")] = 0;
            printf(" [%s]", line);
         }
      }
      if (f)
         fclose(f);
   }
   if (dir)
      closedir(dir);
   printf("\n");
}

/* a format name's internal format, base format, channels and whether 16-bit
 * (snorm: -1) */
static int format_of(const char *fmt, GLenum *ifmt, GLenum *base, int *ch)
{
   static const struct {
      const char *name;
      GLenum ifmt, base;
      int ch, sixteen;
   } f[] = {
      {"rgba16", GL_RGBA16, GL_RGBA, 4, 1},
      {"rg16", GL_RG16_, GL_RG_, 2, 1},
      {"r16", GL_R16_, GL_RED_, 1, 1},
      {"rgba16s", GL_RGBA16_SNORM_, GL_RGBA, 4, -1},
      {"rg16s", GL_RG16_SNORM_, GL_RG_, 2, -1},
      {"r16s", GL_R16_SNORM_, GL_RED_, 1, -1},
      {"rgba8", GL_RGBA8, GL_RGBA, 4, 0},
   };

   for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++)
      if (!strcmp(fmt, f[i].name)) {
         *ifmt = f[i].ifmt, *base = f[i].base, *ch = f[i].ch;
         return f[i].sixteen;
      }
   return 2;
}

int main(int argc, char **argv)
{
   const char *fmt = "rgba16", *rt = NULL;
   int side = 256, nearest = 0, mip = 0, clamp = 0, passes = 8, frames = 100, w = 512, h = 512, c;

   while ((c = getopt(argc, argv, "f:r:t:Ncml:n:w:h:")) != -1) {
      switch (c) {
      case 'f': fmt = optarg; break;
      case 'r': rt = optarg; break;
      case 'c': clamp = 1; break;
      case 't': side = atoi(optarg); break;
      case 'N': nearest = 1; break;
      case 'm': mip = 1; break;
      case 'l': passes = atoi(optarg); break;
      case 'n': frames = atoi(optarg); break;
      case 'w': w = atoi(optarg); break;
      case 'h': h = atoi(optarg); break;
      default: return 2;
      }
   }
   GLenum ifmt, base, rt_ifmt = 0, rt_base;
   int ch, rt_ch, sixteen = format_of(fmt, &ifmt, &base, &ch);
   if (sixteen == 2 || (rt && format_of(rt, &rt_ifmt, &rt_base, &rt_ch) == 2))
      return 2;
   if (side < 1 || side > 1024 || passes < 1 || frames < 1)
      return 2;

   void *e = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
   void *g = dlopen("libOpenGL.so.0", RTLD_NOW | RTLD_GLOBAL);
   if (!g)
      g = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
   if (!e || !g)
      return printf("no libEGL/libOpenGL\n"), 1;
#define LE(r, n, a) p_##n = dlsym(e, #n);
   EGLF(LE)
#define LG(r, n, a)                                                                                \
   p_##n = dlsym(g, #n);                                                                           \
   if (!p_##n)                                                                                     \
      p_##n = p_eglGetProcAddress(#n);
   GLF(LG)

   EGLDisplay d = p_eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   if (!p_eglInitialize(d, NULL, NULL))
      return printf("no EGL\n"), 1;
   p_eglBindAPI(EGL_OPENGL_API);
   EGLint attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   p_eglChooseConfig(d, attr, &cfg, 1, &n);
   if (!n)
      return printf("no config\n"), 1;
   EGLint pa[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
   EGLSurface s = p_eglCreatePbufferSurface(d, cfg, pa);
   EGLContext ctx = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
   if (!ctx || !p_eglMakeCurrent(d, s, s, ctx))
      return printf("no context\n"), 1;
   if (!p_glGenProgramsARB || !p_glMultiTexCoord4fARB)
      return printf("no ARB_fragment_program\n"), 1;
   printf("%s / %s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));

   p_glFinish();
   drm_mem("before the texture");
   /* noise, a level at a time */
   size_t bpc = sixteen ? 2 : 1;
   unsigned char *pix = malloc((size_t)side * side * ch * bpc);
   if (!pix)
      return 1;
   GLuint t;
   p_glGenTextures(1, &t);
   p_glActiveTextureARB(GL_TEXTURE0_ARB);
   p_glBindTexture(GL_TEXTURE_2D, t);
   for (int l = 0, s2 = side;; l++) {
      for (size_t j = 0; j < (size_t)s2 * s2 * ch * bpc; j++)
         pix[j] = (unsigned char)(rnd() | 0x40);
      p_glTexImage2D(GL_TEXTURE_2D, l, ifmt, s2, s2, 0, base,
                     sixteen < 0 ? GL_SHORT : sixteen ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE,
                     pix);
      if (!mip || s2 == 1)
         break;
      s2 = s2 > 1 ? s2 / 2 : 1;
   }
   free(pix);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                     nearest ? GL_NEAREST : mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, nearest ? GL_NEAREST : GL_LINEAR);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, clamp ? GL_CLAMP_TO_EDGE_ : GL_REPEAT);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, clamp ? GL_CLAMP_TO_EDGE_ : GL_REPEAT);
   GLint bits = 0;
   p_glFinish();
   drm_mem("after it");
   p_glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_RED_SIZE, &bits);
   printf("%s %dx%d%s, %s%s, stored with %d red bits; %dx%d, %d draws a frame\n", fmt, side,
          side, mip ? " mipmapped" : "", nearest ? "NEAREST" : "LINEAR", clamp ? " clamped" : "",
          bits, w, h, passes);
   if (rt) {
      /* the target: a texture of rt's format, w x h */
      GLuint rtt, fb;
      GLint rbits = 0;

      p_glGenTextures(1, &rtt);
      p_glBindTexture(GL_TEXTURE_2D, rtt);
      p_glTexImage2D(GL_TEXTURE_2D, 0, rt_ifmt, w, h, 0, rt_base, GL_UNSIGNED_BYTE, NULL);
      p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      p_glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_RED_SIZE, &rbits);
      p_glBindTexture(GL_TEXTURE_2D, t);
      p_glGenFramebuffers(1, &fb);
      p_glBindFramebuffer(GL_FRAMEBUFFER_, fb);
      p_glFramebufferTexture2D(GL_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_, GL_TEXTURE_2D, rtt, 0);
      if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER_) != GL_FRAMEBUFFER_COMPLETE_)
         return printf("target %s incomplete\n", rt), 1;
      printf("into a %s target, stored with %d red bits\n", rt, rbits);
   }

   static const char fp[] = "!!ARBfp1.0\n"
                            "TEMP c;\n"
                            "TEX c, fragment.texcoord[0], texture[0], 2D;\n"
                            "MUL result.color, c, 0.125;\n"
                            "END\n";
   GLuint prog;
   p_glGenProgramsARB(1, &prog);
   p_glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, prog);
   p_glProgramStringARB(GL_FRAGMENT_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, strlen(fp), fp);
   GLint epos = -1;
   p_glGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &epos);
   if (epos != -1)
      return printf("program error at %d: %s\n", epos,
                    p_glGetString(GL_PROGRAM_ERROR_STRING_ARB)),
             1;
   p_glEnable(GL_FRAGMENT_PROGRAM_ARB);
   p_glViewport(0, 0, w, h);
   p_glClearColor(0, 0, 0, 1);
   p_glEnable(GL_BLEND);
   p_glBlendFunc(GL_ONE, GL_ONE);

   /* the texture over the quad once, a little off the texel grid */
   static const float corner[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
   double t0 = 0;
   int warm = frames > 10 ? 5 : 0;
   for (int fr = 0; fr < frames + warm; fr++) {
      if (fr == warm)
         t0 = now();
      p_glClear(GL_COLOR_BUFFER_BIT);
      for (int l = 0; l < passes; l++) {
         float o = 0.37f / side + l * 0.01f;
         p_glBegin(GL_QUADS);
         for (int q = 0; q < 4; q++) {
            float u = (corner[q][0] + 1) / 2, v = (corner[q][1] + 1) / 2;
            p_glMultiTexCoord4fARB(GL_TEXTURE0_ARB, u + o, v + o, 0, 1);
            p_glVertex2f(corner[q][0], corner[q][1]);
         }
         p_glEnd();
      }
      p_glFinish();
   }
   double tt = now() - t0;
   unsigned char px[4] = {0};
   p_glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("%.3f ms a draw, %.2f ms a frame, pixel (%d, %d) %u %u %u %u, err 0x%x\n",
          1000 * tt / frames / passes, 1000 * tt / frames, w / 2, h / 2, px[0], px[1], px[2],
          px[3], p_glGetError());
   return 0;
}
