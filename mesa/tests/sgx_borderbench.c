/* sgx_borderbench: what CLAMP_TO_BORDER costs in a light pass shaped like
 * Doom 3's ARB2 interaction: a fullscreen ARB fragment program that reads a
 * light projection image (projected, TXP) and a falloff image (TEX), both
 * LINEAR, times a REPEAT diffuse map, drawn additively several times a
 * frame. Prints milliseconds a frame; compare -c 2 (CLAMP_TO_BORDER) with
 * -c 3 (CLAMP_TO_EDGE), or -c 2 with SGX_DEBUG=noborder.  (Doom 3 itself
 * clamps its light images to the edge; -c 3 -m is its case.)
 *
 *   sgx_borderbench [-c wrap (the light images': 2 CLAMP_TO_BORDER,
 *                   3 CLAMP_TO_EDGE)] [-m (light images mipmapped)]
 *                   [-p (projection read with TEX, not TXP)]
 *                   [-z (border (1, 1, 1, 0), not 0)] [-l passes a frame]
 *                   [-n frames] [-w width -h height]
 *
 * Surfaceless EGL, desktop GL (compatibility) on a pbuffer.
 * zig cc -target x86_64-linux-gnu.2.36 -O2 -I<mesa include> -o sgx_borderbench sgx_borderbench.c -ldl
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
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
#define GL_CLAMP_TO_BORDER_          0x812D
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
   X(void, glTexParameterfv, (GLenum, GLenum, const GLfloat *))                                    \
   X(void, glBegin, (GLenum))                                                                      \
   X(void, glEnd, (void))                                                                          \
   X(void, glVertex2f, (GLfloat, GLfloat))                                                         \
   X(void, glFinish, (void))                                                                       \
   X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
   X(void, glActiveTextureARB, (GLenum))                                                           \
   X(void, glMultiTexCoord4fARB, (GLenum, GLfloat, GLfloat, GLfloat, GLfloat))                     \
   X(void, glGenProgramsARB, (GLsizei, GLuint *))                                                  \
   X(void, glBindProgramARB, (GLenum, GLuint))                                                     \
   X(void, glProgramStringARB, (GLenum, GLenum, GLsizei, const void *))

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

/* a w x h RGBA texture of noise, with its mip chain if mip */
static void tex(GLuint t, int w, int h, int mip, GLenum wrap, const float *border)
{
   static unsigned char pix[256 * 256 * 4];

   p_glBindTexture(GL_TEXTURE_2D, t);
   for (int l = 0;; l++) {
      for (int j = 0; j < w * h * 4; j++)
         pix[j] = (unsigned char)(rnd() | 0x40);
      p_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pix);
      if (!mip || (w == 1 && h == 1))
         break;
      w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1;
   }
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                     mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
   p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
   p_glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
}

int main(int argc, char **argv)
{
   int wrap = 2, mip = 0, txp = 1, one_border = 0, passes = 8, frames = 100, w = 640, h = 480, c;

   while ((c = getopt(argc, argv, "c:mpzl:n:w:h:")) != -1) {
      switch (c) {
      case 'c': wrap = atoi(optarg); break;
      case 'm': mip = 1; break;
      case 'p': txp = 0; break;
      case 'z': one_border = 1; break;
      case 'l': passes = atoi(optarg); break;
      case 'n': frames = atoi(optarg); break;
      case 'w': w = atoi(optarg); break;
      case 'h': h = atoi(optarg); break;
      default: return 2;
      }
   }
   if ((wrap != 2 && wrap != 3) || passes < 1 || frames < 1)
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
   printf("%dx%d, %d passes, light images %s%s, border %s, projection %s\n", w, h, passes,
          wrap == 2 ? "CLAMP_TO_BORDER" : "CLAMP_TO_EDGE", mip ? " mipmapped" : "",
          one_border ? "(1, 1, 1, 0)" : "0", txp ? "TXP" : "TEX");

   /* Doom 3's: projection 128x128, falloff 64x8, diffuse 256x256 REPEAT */
   static const float zero[4] = {0, 0, 0, 0}, one[4] = {1, 1, 1, 0};
   GLenum lw = wrap == 2 ? GL_CLAMP_TO_BORDER_ : GL_CLAMP_TO_EDGE_;
   GLuint tx[3];
   p_glGenTextures(3, tx);
   p_glActiveTextureARB(GL_TEXTURE0_ARB);
   tex(tx[0], 128, 128, mip, lw, one_border ? one : zero);
   p_glActiveTextureARB(GL_TEXTURE0_ARB + 1);
   tex(tx[1], 64, 8, mip, lw, one_border ? one : zero);
   p_glActiveTextureARB(GL_TEXTURE0_ARB + 2);
   tex(tx[2], 256, 256, 1, GL_REPEAT, zero);

   char fp[512];
   snprintf(fp, sizeof(fp),
            "!!ARBfp1.0\n"
            "TEMP p, f, d, c;\n"
            "%s p, fragment.texcoord[0], texture[0], 2D;\n"
            "TEX f, fragment.texcoord[1], texture[1], 2D;\n"
            "TEX d, fragment.texcoord[2], texture[2], 2D;\n"
            "MUL c, p, f;\n"
            "MUL c, c, d;\n"
            "MUL result.color, c, 0.25;\n"
            "END\n",
            txp ? "TXP" : "TEX");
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

   /* corners: the projection over [-0.25, 1.25] with q from 1 to 1.5, the
    * falloff over [-0.1, 1.1], so part of the screen is past the edge */
   static const float corner[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
   double t0 = 0;
   int warm = frames > 10 ? 5 : 0;
   for (int fr = 0; fr < frames + warm; fr++) {
      if (fr == warm)
         t0 = now();
      p_glClear(GL_COLOR_BUFFER_BIT);
      for (int l = 0; l < passes; l++) {
         float o = l * 0.02f;
         p_glBegin(GL_QUADS);
         for (int k = 0; k < 4; k++) {
            float u = (corner[k][0] + 1) / 2, v = (corner[k][1] + 1) / 2;
            float q = 1.0f + 0.5f * u;
            float ps = -0.25f + 1.5f * u + o, pt = -0.25f + 1.5f * v;
            p_glMultiTexCoord4fARB(GL_TEXTURE0_ARB, ps * q, pt * q, 0, q);
            p_glMultiTexCoord4fARB(GL_TEXTURE0_ARB + 1, -0.1f + 1.2f * v, 0.5f - o, 0, 1);
            p_glMultiTexCoord4fARB(GL_TEXTURE0_ARB + 2, 4 * u, 3 * v, 0, 1);
            p_glVertex2f(corner[k][0], corner[k][1]);
         }
         p_glEnd();
      }
      p_glFinish();
   }
   double t = now() - t0;
   unsigned char px[4] = {0};
   p_glReadPixels(1, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("%.2f ms a frame (%.1f fps), pixel (1, %d) %u %u %u, err 0x%x\n", 1000 * t / frames,
          frames / t, h / 2, px[0], px[1], px[2], p_glGetError());
   return 0;
}
