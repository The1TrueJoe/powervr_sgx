/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The program cache's key (sgx_disk_cache.h) on the CPU alone: two compiles that could differ have
 * two keys.  Every byte of the compile's options, what they point to, each environment variable the
 * GL 2.1 work reads, and the passes that write a draw's state into the program (polygon stipple, a
 * 3D texture's slices).  Then a cache on disk is filled with one program, and a lookup with one
 * option changed must not find it.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "c11/threads.h"
#include "compiler/glsl_types.h"
#include "gallium/drivers/sgx/sgx_disk_cache.h"
#include "gallium/drivers/sgx/sgx_screen.h"
#include "util/ralloc.h"
#include "util/u_atomic.h"
#include "nir.h"
#include "nir_builder.h"
#include "sgx_compiler.h"
#include "sgx_core.h"

#define N_UNIFORM_DWORDS 4u
#define TEST_TEX_UNIT    6u /* past the fourth, whose state goes in temporaries */
#define FLIP_BYTE        0xffu
#define CACHE_DRIVER     "sgx_disk_cache_test"
#define CACHE_BUILD      "0"

static unsigned failures, checks;

#define CHECK(cond, ...)                                                                           \
   do {                                                                                            \
      checks++;                                                                                    \
      if (!(cond)) {                                                                               \
         failures++;                                                                               \
         printf("FAIL: " __VA_ARGS__);                                                             \
         printf("\n");                                                                             \
      }                                                                                            \
   } while (0)

enum lowering { LOWER_NONE, LOWER_STIPPLE, LOWER_SLICES };

static uint32_t rows[SGX_STIPPLE_SIZE];
static struct sgx_slices slices;

/* a fragment program: one 3D sample at a varying */
static nir_shader *
make_fs(enum lowering lower)
{
   static const nir_shader_compiler_options nir_opts;
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &nir_opts, "cache_key");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "v");
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "c");

   in->data.location = VARYING_SLOT_VAR0;
   out->data.location = FRAG_RESULT_DATA0;

   nir_def *at = nir_trim_vector(&b, nir_load_var(&b, in), 3);
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);

   tex->op = nir_texop_tex;
   tex->sampler_dim = GLSL_SAMPLER_DIM_3D;
   tex->coord_components = 3;
   tex->dest_type = nir_type_float32;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, at);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   nir_store_var(&b, out, &tex->def, 0xf);
   if (lower == LOWER_STIPPLE)
      CHECK(sgx_lower_stipple_fs(b.shader, rows), "no stipple lowered");
   if (lower == LOWER_SLICES)
      CHECK(sgx_lower_slices_fs(b.shader, &slices, 1), "no slices lowered");
   return b.shader;
}

static struct disk_cache *cache;
static struct sgx_compile_options opts;

/* a core of the test's own (test_pointers) */
#define TEST_CORE_NAME "SGX544"
#define TEST_CORE_TEMPS 64
static struct sgx_varyings vary;

static void
key_of(const nir_shader *nir, cache_key key)
{
   memset(key, 0, sizeof(cache_key));
   CHECK(sgx_disk_cache_key(cache, nir, &opts, &vary, key), "no key");
}

static bool
same(const cache_key a, const cache_key b)
{
   return !memcmp(a, b, sizeof(cache_key));
}

/* whether byte at of the options is in the member that starts at m and is n long */
#define IN_MEMBER(at, m)                                                                           \
   ((at) >= offsetof(struct sgx_compile_options, m) &&                                             \
    (at) < offsetof(struct sgx_compile_options, m) + sizeof(opts.m))

static void
test_options(const nir_shader *nir)
{
   cache_key base, key;
   uint8_t *bytes = (uint8_t *)&opts;

   key_of(nir, base);
   key_of(nir, key);
   CHECK(same(base, key), "the same compile has two keys");
   for (size_t at = 0; at < sizeof(opts); at++) {
      /* (a pointer is followed, uniform_dwords is how far; these two are no key's; the core
       * is by what it holds: test_pointers) */
      if (IN_MEMBER(at, layout) || IN_MEMBER(at, core) || IN_MEMBER(at, uniform_values) ||
          IN_MEMBER(at, uniform_distinct) || IN_MEMBER(at, dep_tex_words) ||
          IN_MEMBER(at, dep_tex_mask) || IN_MEMBER(at, uniform_dwords) ||
          IN_MEMBER(at, verbose) || IN_MEMBER(at, usse2))
         continue;
      bytes[at] ^= FLIP_BYTE;
      key_of(nir, key);
      bytes[at] ^= FLIP_BYTE;
      CHECK(!same(base, key), "byte %zu of the options is not in the key", at);
   }
   /* the GL 2.1 work's own, by name */
#define CHECK_OPTION(member, value)                                                                \
   do {                                                                                            \
      const struct sgx_compile_options was = opts;                                                 \
      opts.member = (value);                                                                       \
      key_of(nir, key);                                                                            \
      opts = was;                                                                                  \
      CHECK(!same(base, key), #member " is not in the key");                                       \
   } while (0)
   CHECK_OPTION(front_face_invert, true);
   CHECK_OPTION(tex_float, 1u);
   CHECK_OPTION(no_discard, true);
   CHECK_OPTION(blend.logicop, SGX2_LOGICOP_BIAS);
   CHECK_OPTION(debug2, 1ull);
   key_of(nir, key);
   CHECK(same(base, key), "the options were not put back");
}

static void
test_pointers(const nir_shader *nir)
{
   uint32_t words[TEST_TEX_UNIT + 1][SGX_DEP_TEX_WORDS] = {0};
   uint32_t values[N_UNIFORM_DWORDS] = {0};
   uint8_t distinct[N_UNIFORM_DWORDS] = {0};
   cache_key base, key;

   opts.dep_tex_words = words;
   opts.dep_tex_mask = 1u << TEST_TEX_UNIT;
   opts.uniform_values = values;
   opts.uniform_distinct = distinct;
   opts.uniform_dwords = N_UNIFORM_DWORDS;
   key_of(nir, base);
   for (unsigned i = 0; i < SGX_DEP_TEX_WORDS; i++) {
      words[TEST_TEX_UNIT][i] = 1;
      key_of(nir, key);
      words[TEST_TEX_UNIT][i] = 0;
      CHECK(!same(base, key), "unit %u's state word %u is not in the key", TEST_TEX_UNIT, i);
   }
   values[N_UNIFORM_DWORDS - 1] = 1;
   key_of(nir, key);
   CHECK(!same(base, key), "a uniform's value is not in the key");
   values[N_UNIFORM_DWORDS - 1] = 0;
   distinct[N_UNIFORM_DWORDS - 1] = 1;
   key_of(nir, key);
   CHECK(!same(base, key), "uniform_distinct is not in the key");
   opts.dep_tex_words = NULL;
   opts.uniform_values = NULL;
   opts.uniform_distinct = NULL;
   opts.dep_tex_mask = opts.uniform_dwords = 0;

   /* the core by what it holds, not where it lies (its address moves with each process's
    * load address of the library): two copies give one key, a field changed another */
   static const struct sgx_core core = {.name = TEST_CORE_NAME, .temps = TEST_CORE_TEMPS};
   struct sgx_core *copy = malloc(sizeof(*copy));
   char *name = strdup(TEST_CORE_NAME);

   if (!copy || !name) {
      CHECK(false, "no memory for a copy of the core");
      free(copy);
      free(name);
      return;
   }
   memcpy(copy, &core, sizeof(*copy));
   copy->name = name;
   opts.core = &core;
   key_of(nir, base);
   opts.core = copy;
   key_of(nir, key);
   CHECK(same(base, key), "the core's address is in the key");
   copy->temps++;
   key_of(nir, key);
   CHECK(!same(base, key), "the core's temps are not in the key");
   copy->temps--;
   name[0]++;
   key_of(nir, key);
   CHECK(!same(base, key), "the core's name is not in the key");
   opts.core = NULL;
   key_of(nir, key);
   CHECK(!same(base, key), "whether a core is given is not in the key");
   free(copy);
   free(name);
}

static void
test_environment(const nir_shader *nir)
{
   static const char *const names[] = {
      "SGX_DISCARD", "SGX_DEPTH_RT_TEXTURE", "SGX_TEX_ENCODE_REF", "SGX_DEP_CLAMP",
      "SGX_PDS_MERGE", "SGX_VARY_TRIM", "SGX_A_LATER_ONE",
   };
   /* a compile that prints must run */
   static const char *const printing[] = {"SGX_COMPILER_DEBUG", "SGX_COMPILER_DEBUG2",
                                          "SGX_COMPILE_TIMES"};
   cache_key base, key, other;

   key_of(nir, base);
   for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
      setenv(names[i], "0", 1);
      key_of(nir, key);
      setenv(names[i], "1", 1);
      key_of(nir, other);
      unsetenv(names[i]);
      CHECK(!same(base, key) && !same(base, other) && !same(key, other), "%s is not in the key",
            names[i]);
   }
   for (unsigned i = 0; i < ARRAY_SIZE(printing); i++) {
      setenv(printing[i], "1", 1);
      CHECK(!sgx_disk_cache_key(cache, nir, &opts, &vary, key), "%s leaves the cache on",
            printing[i]);
      unsetenv(printing[i]);
   }
   key_of(nir, key);
   CHECK(same(base, key), "the environment was not put back");
}

static void
key_lowered(enum lowering lower, cache_key key)
{
   nir_shader *nir = make_fs(lower);

   key_of(nir, key);
   ralloc_free(nir);
}

static void
test_lowerings(const nir_shader *plain)
{
   cache_key none, base, key;

   key_of(plain, none);
   memset(rows, 0xaa, sizeof(rows));
   key_lowered(LOWER_STIPPLE, base);
   CHECK(!same(none, base), "a stipple is not in the key");
   for (unsigned i = 0; i < SGX_STIPPLE_SIZE; i++) {
      rows[i] ^= 1;
      key_lowered(LOWER_STIPPLE, key);
      rows[i] ^= 1;
      CHECK(!same(base, key), "the stipple's row %u is not in the key", i);
   }

   const struct sgx_slices s = {.size = {4, 8, 6}, .cols = 2, .rows = 3};
   struct sgx_slices other[] = {s, s, s, s, s, s, s, s, s, s, s, s};

   slices = s;
   key_lowered(LOWER_SLICES, base);
   CHECK(!same(none, base), "a 3D texture's slices are not in the key");
   other[0].size[0]++;
   other[1].size[1]++;
   other[2].size[2]--;
   other[3].linear = true;
   for (unsigned axis = 0; axis < SGX_SLICE_AXES; axis++)
      other[4 + axis].wrap[axis] = SGX_SLICE_WRAP_REPEAT;
   for (unsigned i = 7; i < ARRAY_SIZE(other); i++) {
      other[i].levels = other[i].sampled = i == 7 ? 2 : 3;
      other[i].mip = i == 8 ? SGX_SLICE_MIP_LINEAR : SGX_SLICE_MIP_NEAREST;
      other[i].max_lod = SGX_SLICE_LEVELS_MAX;
   }
   other[9].bias = 1.0f;
   other[10].snap = SGX_SLICE_SNAP_MIN;
   other[11].max_lod = 1.0f;
   for (unsigned i = 0; i < ARRAY_SIZE(other); i++) {
      slices = other[i];
      key_lowered(LOWER_SLICES, key);
      CHECK(!same(base, key), "change %u of the slices is not in the key", i);
      for (unsigned j = 0; j < i; j++) {
         cache_key earlier;

         slices = other[j];
         key_lowered(LOWER_SLICES, earlier);
         CHECK(!same(earlier, key), "changes %u and %u of the slices have one key", j, i);
      }
   }
}

#ifdef ENABLE_SHADER_CACHE
static void
open_screen(struct sgx_screen *screen)
{
   memset(screen, 0, sizeof(*screen));
   simple_mtx_init(&screen->cache_lock, mtx_plain);
   screen->cache_quiet_ns = INT64_MAX; /* (what is stored stays held) */
   screen->cache_held_max_bytes = SIZE_MAX;
   sgx_disk_cache_attach(screen, disk_cache_create(CACHE_DRIVER, CACHE_BUILD, 0));
}

/* a cache filled in one process is read in the next: the program comes back for
 * the same options, and not with any one of them changed. @read_wait:
 * SGX_CACHE_READ_WAIT_MS ("0": the draw reads the disk itself; NULL: the
 * default, the reader thread) */
static void
test_filled(const nir_shader *nir, const char *read_wait)
{
   static struct sgx_screen screen;
   uint64_t code[] = {0x0123456789abcdefull, 0xfedcba9876543210ull};
   struct sgx_shader in = {.n_code = ARRAY_SIZE(code), .code = code}, out;
   struct sgx_compile_options changed[4];
   cache_key key;

   open_screen(&screen);
   if (!screen.disk_cache) {
      CHECK(false, "no cache on disk");
      return;
   }
   cache = screen.disk_cache;
   key_of(nir, key);
   sgx_disk_cache_store(&screen, key, &in);
   sgx_disk_cache_fini(&screen);

   if (read_wait)
      setenv("SGX_CACHE_READ_WAIT_MS", read_wait, 1);
   open_screen(&screen);
   unsetenv("SGX_CACHE_READ_WAIT_MS");
   CHECK(screen.cache_reader_ok == !read_wait,
         "the reader thread is %s with SGX_CACHE_READ_WAIT_MS=%s",
         screen.cache_reader_ok ? "on" : "off",
         read_wait ? read_wait : "(unset)");
   cache = screen.disk_cache;
   key_of(nir, key);
   memset(&out, 0, sizeof(out));
   CHECK(sgx_disk_cache_load(&screen, key, &out) && out.n_code == in.n_code &&
            !memcmp(out.code, code, sizeof(code)),
         "the program stored did not come back");
   sgx_shader_free(&out);
   for (unsigned i = 0; i < ARRAY_SIZE(changed); i++)
      changed[i] = opts;
   changed[0].front_face_invert = true;
   changed[1].tex_float = 1u;
   changed[2].blend.logicop = SGX2_LOGICOP_BIAS;
   changed[3].no_discard = true;
   for (unsigned i = 0; i < ARRAY_SIZE(changed); i++) {
      const struct sgx_compile_options was = opts;

      opts = changed[i];
      key_of(nir, key);
      opts = was;
      CHECK(!sgx_disk_cache_load(&screen, key, &out), "a stale program for changed option %u", i);
   }
   setenv("SGX_DISCARD", "1", 1);
   key_of(nir, key);
   unsetenv("SGX_DISCARD");
   CHECK(!sgx_disk_cache_load(&screen, key, &out), "a stale program with SGX_DISCARD=1");
   sgx_disk_cache_fini(&screen);
   cache = NULL;
}

/* The reader thread under load: draws on several threads look up a program on
 * the disk, and with a wait of 1 ms some reads are given up on while the reader
 * is in them (a read given up on is left to finish, and its two owners free
 * it). Each lookup that finds it must give the program whole; a key not there
 * finds nothing. (For a race detector: SGX_CACHE_READ_WAIT_MS=1) */
#define STRESS_THREADS   16
#define STRESS_LOOKUPS   500
#define STRESS_READ_WAIT "1"
#define STRESS_KEY_FLIP  0x5au

struct stress {
   struct sgx_screen *screen;
   const uint8_t *key;
   const uint64_t *code;
   unsigned n_code;
   unsigned found, wrong;
};

static int
stress_thread(void *data)
{
   struct stress *st = data;
   cache_key absent;

   memcpy(absent, st->key, sizeof(absent));
   absent[0] ^= STRESS_KEY_FLIP;
   for (unsigned i = 0; i < STRESS_LOOKUPS; i++) {
      struct sgx_shader out;

      memset(&out, 0, sizeof(out));
      if (sgx_disk_cache_load(st->screen, st->key, &out)) {
         st->found++;
         if (out.n_code != st->n_code ||
             memcmp(out.code, st->code, st->n_code * sizeof(*st->code)))
            st->wrong++;
         sgx_shader_free(&out);
      }
      if (sgx_disk_cache_load(st->screen, absent, &out)) {
         st->wrong++;
         sgx_shader_free(&out);
      }
   }
   return 0;
}

static void
test_reader_stress(const nir_shader *nir)
{
   static struct sgx_screen screen;
   uint64_t code[] = {0x0123456789abcdefull, 0xfedcba9876543210ull,
                      0x0f1e2d3c4b5a6978ull};
   struct sgx_shader in = {.n_code = ARRAY_SIZE(code), .code = code};
   struct stress st[STRESS_THREADS];
   thrd_t t[STRESS_THREADS];
   unsigned found = 0, wrong = 0;
   cache_key key;

   open_screen(&screen);
   if (!screen.disk_cache) {
      CHECK(false, "no cache on disk");
      return;
   }
   code[0] ^= (uint64_t)getpid(); /* (an entry of this run's own) */
   cache = screen.disk_cache;
   key_of(nir, key);
   key[1] ^= STRESS_KEY_FLIP;
   sgx_disk_cache_store(&screen, key, &in);
   sgx_disk_cache_fini(&screen);

   setenv("SGX_CACHE_READ_WAIT_MS", STRESS_READ_WAIT, 1);
   open_screen(&screen);
   unsetenv("SGX_CACHE_READ_WAIT_MS");
   CHECK(screen.cache_reader_ok, "no reader thread");
   for (unsigned i = 0; i < STRESS_THREADS; i++) {
      st[i] = (struct stress){.screen = &screen,
                              .key = key,
                              .code = code,
                              .n_code = ARRAY_SIZE(code)};
      CHECK(thrd_create(&t[i], stress_thread, &st[i]) == thrd_success,
            "no thread %u", i);
   }
   for (unsigned i = 0; i < STRESS_THREADS; i++) {
      thrd_join(t[i], NULL);
      found += st[i].found;
      wrong += st[i].wrong;
   }
   CHECK(!wrong, "%u lookups under load gave a wrong program", wrong);
   CHECK(found, "no lookup under load found the program");
   printf(
      "reader under load: %u of %u lookups found it, %u given up after %s ms\n",
      found, STRESS_THREADS * STRESS_LOOKUPS,
      p_atomic_read(&screen.cache_reads_late), STRESS_READ_WAIT);
   sgx_disk_cache_fini(&screen);
   cache = NULL;
}

/* how a process that stored a program ends */
enum ending {
   END_EXIT,         /* exit(), its screen still there */
   END_FINI,         /* its screen destroyed, then exit() */
   END_FORKED_CHILD, /* exit(), after a child it forked did so too */
   END_NOW,          /* _exit(): nothing can be written */
   ENDINGS,
};

static const char *const ending_names[ENDINGS] = {
   "exit", "screen destroyed", "exit after a forked child's", "_exit",
};

#define CHILD_LIMIT_S 20u

static void
store_and_end(enum ending ending, const nir_shader *nir)
{
   static struct sgx_screen screen;
   uint64_t code[] = {ending + 1};
   const struct sgx_shader in = {.n_code = ARRAY_SIZE(code), .code = code};
   cache_key key;

   alarm(CHILD_LIMIT_S);
   open_screen(&screen);
   cache = screen.disk_cache;
   opts.debug2 = ending + 1; /* (a key of its own) */
   key_of(nir, key);
   sgx_disk_cache_store(&screen, key, &in);
   if (ending == END_FINI)
      sgx_disk_cache_fini(&screen);
   if (ending == END_FORKED_CHILD) {
      const pid_t pid = fork();

      if (!pid) {
         alarm(CHILD_LIMIT_S);
         sgx_disk_cache_at_exit();
         _exit(0);
      }
      int status;

      if (waitpid(pid, &status, 0) != pid || status)
         _exit(1);
   }
   if (ending == END_NOW)
      _exit(0);
   exit(0);
}

/* a program is found in the next process however the first ended, but by _exit */
static void
test_endings(const nir_shader *nir)
{
   for (unsigned e = 0; e < ENDINGS; e++) {
      static struct sgx_screen screen;
      struct sgx_shader out;
      cache_key key;
      int status = 0;

      fflush(NULL);
      const pid_t pid = fork();

      if (!pid)
         store_and_end((enum ending)e, nir);
      CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && !status, "%s: the process failed (%#x)",
            ending_names[e], status);
      open_screen(&screen);
      cache = screen.disk_cache;
      opts.debug2 = e + 1;
      key_of(nir, key);
      opts.debug2 = 0;
      memset(&out, 0, sizeof(out));

      const bool found = sgx_disk_cache_load(&screen, key, &out);

      CHECK(found == (e != END_NOW) && (!found || out.code[0] == e + 1), "%s: the program was %s",
            ending_names[e], found ? "found" : "lost");
      if (found)
         sgx_shader_free(&out);
      sgx_disk_cache_fini(&screen);
      cache = NULL;
   }
}
#endif

int
main(void)
{
#ifndef ENABLE_SHADER_CACHE
   printf("sgx_disk_cache: no shader cache in this build\n");
   return 0;
#else
   char dir[] = "/tmp/sgx_disk_cache_XXXXXX";

   if (!mkdtemp(dir)) {
      perror(dir);
      return 1;
   }
   setenv("MESA_SHADER_CACHE_DIR", dir, 1);
   unsetenv("MESA_SHADER_CACHE_DISABLE");
   glsl_type_singleton_init_or_ref();
   opts.usse2 = true;
   cache = disk_cache_create(CACHE_DRIVER, CACHE_BUILD, 0);
   if (!cache) {
      printf("no cache in %s\n", dir);
      return 1;
   }

   nir_shader *nir = make_fs(LOWER_NONE);

   test_options(nir);
   test_pointers(nir);
   test_environment(nir);
   test_lowerings(nir);
   disk_cache_destroy(cache);
   /* (first: a fork's child has none of the threads made later) */
   test_endings(nir);
   test_filled(nir, NULL);
   test_filled(nir, "0");
   test_reader_stress(nir);
   ralloc_free(nir);
   glsl_type_singleton_decref();

   /* (the directory is this run's own, of mkdtemp) */
   char rm[sizeof(dir) + 16];

   snprintf(rm, sizeof(rm), "rm -rf %s", dir);
   if (system(rm))
      printf("%s is left behind\n", dir);
   printf("sgx_disk_cache: %u checks, %u failures\n", checks, failures);
   return failures ? 1 : 0;
#endif
}
