/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_glversion: the desktop GL version Mesa offers and each GL 2.1, 3.0,
 * 3.1 and 3.2 gate of compute_version (src/mesa/main/version.c), read back
 * from a compatibility context and a 3.1 core one (docs/GL3.md "What Mesa
 * checks"). A gate's line starts with "no" when it isn't met. Run it
 * without MESA_GL_VERSION_OVERRIDE.
 *
 *   SGX_DEBUG=glsl130,ubo,vtf,tex3d,xfb,bigvary,tbo,cbf sgx_glversion
 *
 * zig cc -target x86_64-linux-gnu.2.36 -I<mesa include> -o sgx_glversion
 * sgx_glversion.c -ldl
 */
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EGL_EGL_PROTOTYPES 0
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>

static PFNEGLGETPROCADDRESSPROC gpa;
static const GLubyte *(*getstring)(GLenum);
static const GLubyte *(*getstringi)(GLenum, GLuint);
static void (*getintegerv)(GLenum, GLint *);
static GLenum (*geterror)(void);
static int unmet;

static bool in_core;

static bool
has(const char *ext)
{
   if (in_core) {
      GLint n = 0;
      getintegerv(GL_NUM_EXTENSIONS, &n);
      for (GLint i = 0; i < n; i++)
         if (!strcmp((const char *)getstringi(GL_EXTENSIONS, i), ext))
            return true;
      return false;
   }
   /* GL_NUM_EXTENSIONS is GL 3.0: the string in a compatibility context */
   const char *all = (const char *)getstring(GL_EXTENSIONS);
   size_t l = strlen(ext);
   for (const char *p = all; p && (p = strstr(p, ext)); p += l)
      if ((p == all || p[-1] == ' ') && (p[l] == ' ' || !p[l]))
         return true;
   return false;
}

static GLint
get(GLenum e)
{
   GLint v = -1;
   getintegerv(e, &v);
   geterror();
   return v;
}

static void
gate(bool ok, const char *what)
{
   printf("  %s %s\n", ok ? "  " : "no", what);
   unmet += !ok;
}

static void
ext(const char *name)
{
   gate(has(name), name);
}

static void
atleast(const char *name, GLenum e, GLint min)
{
   char s[96];
   GLint v = get(e);
   snprintf(s, sizeof(s), "%s %d (>= %d)", name, v, min);
   gate(v >= min, s);
}

static void
glsl(int min)
{
   const char *v = (const char *)getstring(GL_SHADING_LANGUAGE_VERSION);
   int maj = 0, mnr = 0;
   char s[64];
   if (v)
      sscanf(v, "%d.%d", &maj, &mnr);
   snprintf(s, sizeof(s), "GLSL %d.%02d (>= %d.%02d)", maj, mnr, min / 100,
            min % 100);
   gate(maj * 100 + mnr >= min, s);
}

static void
report(bool core)
{
   printf("GL_VERSION %s\nGL_SHADING_LANGUAGE_VERSION %s\nGL_RENDERER %s\n",
          getstring(GL_VERSION), getstring(GL_SHADING_LANGUAGE_VERSION),
          getstring(GL_RENDERER));

   unmet = 0;
   printf("2.1:\n");
   glsl(120);
   ext("GL_ARB_shadow");
   ext("GL_ARB_vertex_shader");
   ext("GL_ARB_fragment_shader");
   ext("GL_ARB_texture_non_power_of_two");
   ext("GL_EXT_blend_equation_separate");
   ext("GL_EXT_stencil_two_side");
   ext("GL_EXT_texture_sRGB");
   ext("GL_EXT_texture_sRGB_decode");
   ext("GL_ARB_pixel_buffer_object");
   ext("GL_ARB_point_sprite");
   printf("2.1: %d unmet\n3.0:\n", unmet);

   unmet = 0;
   glsl(130);
   atleast("MAX_COLOR_ATTACHMENTS", GL_MAX_COLOR_ATTACHMENTS, 4);
   /* or Mesa's fake MSAA, which this can't see */
   atleast("MAX_SAMPLES", GL_MAX_SAMPLES, 4);
   if (!core)
      ext("GL_ARB_color_buffer_float");
   ext("GL_ARB_depth_buffer_float");
   ext("GL_ARB_half_float_vertex");
   ext("GL_ARB_map_buffer_range");
   ext("GL_ARB_shader_texture_lod");
   ext("GL_ARB_texture_float");
   ext("GL_ARB_texture_rg");
   ext("GL_ARB_texture_compression_rgtc");
   ext("GL_EXT_draw_buffers2");
   ext("GL_ARB_framebuffer_object");
   ext("GL_EXT_framebuffer_sRGB");
   ext("GL_EXT_packed_float");
   ext("GL_EXT_texture_array");
   ext("GL_EXT_texture_integer");
   ext("GL_EXT_texture_shared_exponent");
   ext("GL_EXT_transform_feedback");
   ext("GL_NV_conditional_render");
   printf("3.0: %d unmet\n3.1:\n", unmet);

   unmet = 0;
   glsl(140);
   ext("GL_ARB_draw_instanced");
   ext("GL_ARB_uniform_buffer_object");
   ext("GL_EXT_texture_snorm");
   ext("GL_NV_primitive_restart");
   ext("GL_NV_texture_rectangle");
   atleast("MAX_VERTEX_TEXTURE_IMAGE_UNITS", GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, 16);
   printf("3.1: %d unmet\n3.2:\n", unmet);

   unmet = 0;
   glsl(150);
   ext("GL_ARB_depth_clamp");
   ext("GL_ARB_draw_elements_base_vertex");
   ext("GL_ARB_fragment_coord_conventions");
   ext("GL_EXT_provoking_vertex");
   ext("GL_ARB_seamless_cube_map");
   ext("GL_ARB_sync");
   ext("GL_ARB_texture_multisample");
   ext("GL_EXT_vertex_array_bgra");
   printf("3.2: %d unmet\n", unmet);

   /* limits GL 3.x asks for that Mesa doesn't check */
   printf("limits:\n");
   atleast("MAX_FRAGMENT_UNIFORM_COMPONENTS", GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, 1024);
   atleast("MAX_VARYING_COMPONENTS", GL_MAX_VARYING_COMPONENTS, 64);
   atleast("MAX_ARRAY_TEXTURE_LAYERS", GL_MAX_ARRAY_TEXTURE_LAYERS, 256);
   atleast("MAX_DRAW_BUFFERS", GL_MAX_DRAW_BUFFERS, 8);
   atleast("MAX_TEXTURE_IMAGE_UNITS", GL_MAX_TEXTURE_IMAGE_UNITS, 16);
   atleast("MAX_COMBINED_TEXTURE_IMAGE_UNITS", GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, 32);
   atleast("MAX_VERTEX_UNIFORM_BLOCKS", GL_MAX_VERTEX_UNIFORM_BLOCKS, 12);
   atleast("MAX_FRAGMENT_UNIFORM_BLOCKS", GL_MAX_FRAGMENT_UNIFORM_BLOCKS, 12);
   atleast("MAX_TEXTURE_BUFFER_SIZE", GL_MAX_TEXTURE_BUFFER_SIZE, 65536);
   atleast("MAX_RECTANGLE_TEXTURE_SIZE", GL_MAX_RECTANGLE_TEXTURE_SIZE, 1024);
   atleast("MAX_CLIP_DISTANCES", GL_MAX_CLIP_DISTANCES, 8);
}

int
main(void)
{
   void *egl = dlopen("libEGL.so.1", RTLD_NOW);
   if (!egl)
      return 2;
   gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(egl, "eglGetProcAddress");
   PFNEGLGETDISPLAYPROC getdisplay = (void *)dlsym(egl, "eglGetDisplay");
   PFNEGLINITIALIZEPROC initialize = (void *)dlsym(egl, "eglInitialize");
   PFNEGLBINDAPIPROC bindapi = (void *)dlsym(egl, "eglBindAPI");
   PFNEGLCHOOSECONFIGPROC chooseconfig = (void *)dlsym(egl, "eglChooseConfig");
   PFNEGLCREATECONTEXTPROC createcontext = (void *)dlsym(egl, "eglCreateContext");
   PFNEGLDESTROYCONTEXTPROC destroycontext = (void *)dlsym(egl, "eglDestroyContext");
   PFNEGLCREATEPBUFFERSURFACEPROC createpbuffer =
      (void *)dlsym(egl, "eglCreatePbufferSurface");
   PFNEGLMAKECURRENTPROC makecurrent = (void *)dlsym(egl, "eglMakeCurrent");
   PFNEGLGETERRORPROC eglerror = (void *)dlsym(egl, "eglGetError");

   setvbuf(stdout, NULL, _IONBF, 0);
   if (getenv("MESA_GL_VERSION_OVERRIDE") || getenv("MESA_GLSL_VERSION_OVERRIDE"))
      printf("note: a version override is set\n");
   EGLDisplay d = getdisplay(EGL_DEFAULT_DISPLAY);
   if (!initialize(d, NULL, NULL))
      return 2;
   bindapi(EGL_OPENGL_API);
   EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                  EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
   EGLConfig cfg;
   EGLint n = 0;
   if (!chooseconfig(d, ca, &cfg, 1, &n) || !n)
      return 2;
   EGLint sa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
   EGLSurface s = createpbuffer(d, cfg, sa);
   if (!s)
      return 2;

   EGLint core[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1,
                    EGL_CONTEXT_OPENGL_PROFILE_MASK,
                    EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
   for (int k = 0; k < 2; k++) {
      EGLContext c = createcontext(d, cfg, EGL_NO_CONTEXT, k ? core : NULL);
      printf("%s== %s context\n", k ? "\n" : "", k ? "3.1 core" : "compatibility");
      if (!c || !makecurrent(d, s, s, c)) {
         printf("not created (%#x)\n", eglerror());
         continue;
      }
      getstring = (void *)gpa("glGetString");
      getstringi = (void *)gpa("glGetStringi");
      getintegerv = (void *)gpa("glGetIntegerv");
      geterror = (void *)gpa("glGetError");
      in_core = k;
      report(k);
      makecurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      destroycontext(d, c);
   }
   return 0;
}
