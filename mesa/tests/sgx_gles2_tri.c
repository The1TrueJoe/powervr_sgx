/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_gles2_tri: the smallest whole GLES2 frame. A 64x64 pbuffer is cleared
 * blue and a green triangle drawn over its lower-left half (below the
 * diagonal x + y < 64, in window coordinates); every pixel is read back and
 * checked, a pixel on the diagonal accepted either way. Prints the counts and
 * RESULT PASS or FAIL; with a path, writes the frame there as a binary PPM.
 * An ES 2.0 context on a pbuffer: no window system.
 *
 *   EGL_PLATFORM=surfaceless ./sgx_gles2_tri [frame.ppm] [frames]
 */

#include <stdio.h>
#include <stdlib.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define W 64
#define H 64

static const char *vs =
   "attribute vec2 pos;\n"
   "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char *fs =
   "precision mediump float;\n"
   "void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n";

static GLuint
shader(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   GLint ok = 0;

   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[1024] = "";

      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      printf("compile: %s\n", log);
      exit(2);
   }
   return s;
}

int
main(int argc, char **argv)
{
   static const GLfloat tri[] = { -1, -1, 1, -1, -1, 1 };
   static const EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                                EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                EGL_NONE };
   static const EGLint pa[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
   static const EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
   static unsigned char px[W * H * 4];
   int frames = argc > 2 ? atoi(argv[2]) : 1, bad = 0, green = 0, blue = 0;
   EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLint major, minor, n = 0;
   EGLConfig cfg;
   EGLSurface s;
   EGLContext x;
   GLuint p;

   setvbuf(stdout, NULL, _IONBF, 0);
   if (!eglInitialize(d, &major, &minor)) {
      printf("eglInitialize failed: 0x%x\n", eglGetError());
      return 2;
   }
   if (!eglChooseConfig(d, ca, &cfg, 1, &n) || n < 1) {
      printf("no ES2 pbuffer config\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_ES_API);
   s = eglCreatePbufferSurface(d, cfg, pa);
   x = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
   if (s == EGL_NO_SURFACE || x == EGL_NO_CONTEXT || !eglMakeCurrent(d, s, s, x)) {
      printf("context: 0x%x\n", eglGetError());
      return 2;
   }
   printf("GL_RENDERER: %s\n", glGetString(GL_RENDERER));

   p = glCreateProgram();
   glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
   glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
   glBindAttribLocation(p, 0, "pos");
   glLinkProgram(p);
   glUseProgram(p);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri);
   glEnableVertexAttribArray(0);
   glViewport(0, 0, W, H);

   for (int f = 0; f < frames; f++) {
      glClearColor(0, 0, 1, 1);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
      bad = green = blue = 0;
      for (int y = 0; y < H; y++)
         for (int x0 = 0; x0 < W; x0++) {
            const unsigned char *c = px + (y * W + x0) * 4;
            int is_g = c[0] == 0 && c[1] == 255 && c[2] == 0 && c[3] == 255;
            int is_b = c[0] == 0 && c[1] == 0 && c[2] == 255 && c[3] == 255;
            int edge = x0 + y == W - 1;

            green += is_g;
            blue += is_b;
            if (edge ? !(is_g || is_b) : (x0 + y < W - 1 ? !is_g : !is_b)) {
               if (bad < 4)
                  printf("  (%d,%d) %02x%02x%02x%02x\n", x0, y, c[0], c[1], c[2], c[3]);
               bad++;
            }
         }
      printf("frame %d: %d green, %d blue, %d wrong, glGetError 0x%x\n", f, green, blue, bad,
             glGetError());
      if (bad)
         break;
   }

   if (argc > 1 && argv[1][0]) {
      FILE *o = fopen(argv[1], "wb");

      if (o) {
         fprintf(o, "P6\n%d %d\n255\n", W, H);
         for (int y = H - 1; y >= 0; y--)
            for (int x0 = 0; x0 < W; x0++)
               fwrite(px + (y * W + x0) * 4, 1, 3, o);
         fclose(o);
      }
   }
   printf("RESULT %s\n", bad ? "FAIL" : "PASS");
   eglTerminate(d);
   return bad ? 1 : 0;
}
