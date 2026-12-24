/*
 * sgx_hwt530: one flat quad over a 16x16 pbuffer; prints the pixel at (8, 8)
 * as the o0 word (A R G B from the BGRA8888 target).  With the winsys's
 * SGX_HT_HWT hook the quad runs a test program, whose o0 this is.
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>

int
main(void)
{
   static const EGLint cattr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                  EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
   static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
   static const EGLint sattr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
   static const char *vs = "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }";
   static const char *fs = "precision mediump float; void main() { gl_FragColor = vec4(0.0, 0.5, 1.0, 1.0); }";
   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   EGLConfig cfg;
   EGLint n = 0;
   unsigned char px[16 * 16 * 4];

   if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, cattr, &cfg, 1, &n) || !n)
      return 2;
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, sattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   if (!surf || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx))
      return 2;
   GLuint p = glCreateProgram(), s;
   s = glCreateShader(GL_VERTEX_SHADER), glShaderSource(s, 1, &vs, NULL), glCompileShader(s), glAttachShader(p, s);
   s = glCreateShader(GL_FRAGMENT_SHADER), glShaderSource(s, 1, &fs, NULL), glCompileShader(s), glAttachShader(p, s);
   glBindAttribLocation(p, 0, "p");
   glLinkProgram(p);
   glUseProgram(p);
   glViewport(0, 0, 16, 16);
   glClearColor(0, 0, 0, 0);
   glClear(GL_COLOR_BUFFER_BIT);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
   glEnableVertexAttribArray(0);
   glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
   glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, px);
   const unsigned char *q = px + (8 * 16 + 8) * 4;
   printf("O0 %02x%02x%02x%02x\n", q[3], q[0], q[1], q[2]);
   return 0;
}
