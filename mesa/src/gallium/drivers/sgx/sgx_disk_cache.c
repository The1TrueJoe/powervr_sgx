/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* compiled programs on disk (sgx_disk_cache.h) */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_serialize.h"
#include "util/blob.h"
#include "util/build_id.h"
#include "util/hex.h"
#include "util/list.h"
#include "util/mesa-blake3.h"
#include "util/os_time.h"
#include "util/simple_mtx.h"
#include "util/u_atomic.h"
#include "util/u_debug.h"
#include "util/u_queue.h"

#include "sgx_compiler.h"
#include "sgx_core.h"
#include "sgx_disk_cache.h"
#include "sgx_screen.h"

extern char **environ;

/* how long no compile must have come before the programs made go to the disk; 0: at once */
#define CACHE_QUIET_ENV        "SGX_CACHE_QUIET_MS"
#define CACHE_QUIET_DEFAULT_MS 2000
#define CACHE_NS_PER_MS        1000000ll
/* the most they may take until then */
#define CACHE_HELD_MAX_BYTES (4u << 20)
/* How long a draw waits for a program's read from the disk before it compiles
 * the program itself. A read from the page cache or an idle card takes well
 * under a millisecond to a few; the A31's SD card, while it writes, took 2 to
 * 15 s a read (runs-2026-12-31/a31stall), and the draw waited it all: glmark2
 * and OpenArena stood still. A compile takes a few to tens of ms. */
#define CACHE_READ_WAIT_ENV        "SGX_CACHE_READ_WAIT_MS"
#define CACHE_READ_WAIT_DEFAULT_MS 20
/* the reader: one thread, its queue grown rather than a draw blocked on a full
 * one */
#define CACHE_READ_THREADS 1
#define CACHE_READ_JOBS    8
#define CACHE_READ_NAME    "sgxcrd"
/* a read's owners: the draw that asked and the reader's job */
#define CACHE_READ_OWNERS 2

/* the environment that can change a program */
#define CACHE_ENV_SGX "SGX_"
#define CACHE_ENV_NIR "NIR_"
/* the part of it that makes the compiler print */
#define CACHE_ENV_COMPILER      "SGX_COMPILER_"
#define CACHE_ENV_COMPILE_TIMES "SGX_COMPILE_TIMES="

/* an entry: this, then n_code and n_code1 words, then n_blocks and n_blocks1 blocks. The key
 * holds the build, so the structures are the reader's own */
struct cache_entry {
   uint32_t size; /* of the whole entry, in bytes */
   struct sgx_shader shader; /* its pointers NULL */
};

static bool
has_prefix(const char *s, const char *prefix)
{
   return !strncmp(s, prefix, strlen(prefix));
}

static void
hash_env(blake3_hasher *h)
{
   for (char **e = environ; e && *e; e++)
      if (has_prefix(*e, CACHE_ENV_SGX) || has_prefix(*e, CACHE_ENV_NIR))
         _mesa_blake3_update(h, *e, strlen(*e) + 1);
}

static bool
env_prints(void)
{
   for (char **e = environ; e && *e; e++)
      if (has_prefix(*e, CACHE_ENV_COMPILER) || has_prefix(*e, CACHE_ENV_COMPILE_TIMES))
         return true;
   return false;
}

/* whether nir names only variables it has: the driver's texture lowering can leave a dead deref of
 * one it removed, which nir_serialize cannot write. Such a program is compiled each time */
static bool
serializable(const struct nir_shader *nir)
{
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_deref)
               continue;

            const nir_deref_instr *deref = nir_instr_as_deref(instr);
            bool found = deref->deref_type != nir_deref_type_var;

            if (found)
               continue;
            nir_foreach_variable_in_shader (var, nir)
               found |= var == deref->var;
            nir_foreach_function_temp_variable (var, impl)
               found |= var == deref->var;
            if (!found)
               return false;
         }
      }
   }
   return true;
}

/* the screens with a cache, for the process's end */
static struct list_head cache_screens = {&cache_screens, &cache_screens};
static simple_mtx_t cache_screens_lock = SIMPLE_MTX_INITIALIZER;
static bool at_exit_set;
/* SGX_CACHE_EXIT=0: a process that exits loses what its screens hold, as before */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_cache_exit, "SGX_CACHE_EXIT", true)

static void release_held(struct sgx_screen *screen);

/* The process ends by exit() or a return from main, and its screens are still there: what they hold
 * goes to the disk first. (Not the screens a fork's child has of its parent: their writer is the
 * parent's thread) */
void
sgx_disk_cache_at_exit(void)
{
   simple_mtx_lock(&cache_screens_lock);
   list_for_each_entry(struct sgx_screen, screen, &cache_screens, cache_link) {
      if (screen->cache_pid != getpid())
         continue;
      simple_mtx_lock(&screen->cache_lock);
      UNUSED const bool held = screen->cache_held != NULL;

      release_held(screen);
      simple_mtx_unlock(&screen->cache_lock);
#ifdef ENABLE_SHADER_CACHE
      if (held)
         disk_cache_wait_for_idle(screen->disk_cache);
#endif
   }
   simple_mtx_unlock(&cache_screens_lock);
}

static void cache_reader_init(struct sgx_screen *screen);

/* (after disk_cache_create, whose queue registers a handler that ends its thread with the writes it has
 * not begun: the last registered runs first) */
void
sgx_disk_cache_attach(struct sgx_screen *screen, struct disk_cache *cache)
{
   screen->disk_cache = cache;
   screen->cache_reader_ok = false;
   if (!cache)
      return;
   cache_reader_init(screen);
   screen->cache_pid = getpid();
   simple_mtx_lock(&cache_screens_lock);
   list_addtail(&screen->cache_link, &cache_screens);
   if (!at_exit_set && debug_get_option_sgx_cache_exit())
      at_exit_set = !atexit(sgx_disk_cache_at_exit);
   simple_mtx_unlock(&cache_screens_lock);
}

/* One read of the disk cache, asked by a draw and done by the reader. Whoever
 * lets go of it last (the draw after its wait, the job after the fence) frees
 * it. */
struct sgx_cache_read {
   struct util_queue_fence done;
   struct disk_cache *cache;
   cache_key key;
   void *data; /* disk_cache_get's, or NULL */
   size_t size;
   int owners;
   int abandoned; /* the draw stopped waiting: the job reads nothing if it has
                     not begun */
   int ready;     /* data and size written (a release store after them, read
                     with an acquire, see cache_read) */
};

static void
cache_read_release(struct sgx_cache_read *r)
{
   if (!p_atomic_dec_zero(&r->owners))
      return;
   free(r->data);
   util_queue_fence_destroy(&r->done);
   free(r);
}

static void
cache_read_execute(void *job, void *gdata, int thread_index)
{
   struct sgx_cache_read *r = job;

   if (!p_atomic_read(&r->abandoned))
      r->data = disk_cache_get(r->cache, r->key, &r->size);
   p_atomic_set(&r->ready, 1);
}

static void
cache_read_cleanup(void *job, void *gdata, int thread_index)
{
   cache_read_release(job);
}

/* the reader, for a screen with a cache; without one each read is the draw's
 * own, as before */
static void
cache_reader_init(struct sgx_screen *screen)
{
   screen->cache_read_wait_ns =
      debug_get_num_option(CACHE_READ_WAIT_ENV, CACHE_READ_WAIT_DEFAULT_MS) *
      CACHE_NS_PER_MS;
   screen->cache_reader_ok =
      screen->disk_cache && screen->cache_read_wait_ns > 0 &&
      util_queue_init(&screen->cache_reader, CACHE_READ_NAME, CACHE_READ_JOBS,
                      CACHE_READ_THREADS, UTIL_QUEUE_INIT_RESIZE_IF_FULL, NULL);
}

/* the entry of key from the disk, in memory the caller frees, or NULL: not
 * there, or not read within the wait (the draw then compiles) */
static void *
cache_read(struct sgx_screen *screen, const cache_key key, size_t *size)
{
   const int64_t t = os_time_get_nano();
   struct sgx_cache_read *r;
   void *data = NULL;

   p_atomic_inc(&screen->cache_reads);
   /* (the reader is the creating process's: a fork's child reads for itself) */
   if (!screen->cache_reader_ok || screen->cache_pid != getpid() ||
       !(r = calloc(1, sizeof(*r)))) {
      data = disk_cache_get(screen->disk_cache, key, size);
   } else {
      util_queue_fence_init(&r->done);
      r->cache = screen->disk_cache;
      memcpy(r->key, key, sizeof(r->key));
      r->owners = CACHE_READ_OWNERS;
      util_queue_add_job(&screen->cache_reader, r, &r->done, cache_read_execute,
                         cache_read_cleanup, 0);
      /* (the fence's wait gives no ordering when it finds the job done at
       * once: its first look is a relaxed load. On the ARM cores the draw
       * could then see the job's data, size, or the entry's bytes behind
       * them, as they were before. So the job's last store, ready, is a
       * release and this load of it an acquire) */
      if (util_queue_fence_wait_timeout(&r->done,
                                        t + screen->cache_read_wait_ns) &&
          p_atomic_read(&r->ready)) {
         data = r->data;
         *size = r->size;
         r->data = NULL;
      } else {
         p_atomic_set(&r->abandoned, 1);
         p_atomic_inc(&screen->cache_reads_late);
      }
      cache_read_release(r);
   }

   const uint64_t ns = os_time_get_nano() - t;

   if (data)
      p_atomic_inc(&screen->cache_read_hits);
   for (uint64_t m = p_atomic_read(&screen->cache_read_max_ns); ns > m;
        m = p_atomic_read(&screen->cache_read_max_ns))
      if (p_atomic_cmpxchg(&screen->cache_read_max_ns, m, ns) == m)
         break;
   return data;
}

void
sgx_disk_cache_init(struct sgx_screen *screen)
{
   screen->disk_cache = NULL;
   screen->cache_reader_ok = false;
   simple_mtx_init(&screen->cache_lock, mtx_plain);
   screen->cache_quiet_ns =
      debug_get_num_option(CACHE_QUIET_ENV, CACHE_QUIET_DEFAULT_MS) * CACHE_NS_PER_MS;
   screen->cache_held_max_bytes = CACHE_HELD_MAX_BYTES;
#if defined(ENABLE_SHADER_CACHE) && HAVE_BUILD_ID
   const struct build_id_note *note = build_id_find_nhdr_for_addr(sgx_disk_cache_init);
   blake3_hasher h;
   blake3_hash hash;
   char id[BLAKE3_HEX_LEN];

   if ((sgx_drv_debug2 & SGX_DEBUG2_NO_DISK_CACHE) || screen->core->usse != SGX_USSE2 || !note)
      return;
   _mesa_blake3_init(&h);
   _mesa_blake3_update(&h, build_id_data(note), build_id_length(note));
   _mesa_blake3_final(&h, hash);
   _mesa_blake3_format(id, hash);
   sgx_disk_cache_attach(screen, disk_cache_create(screen->name, id, sgx_drv_debug));
#endif
}

bool
sgx_disk_cache_key(struct disk_cache *cache, const struct nir_shader *nir,
                   const struct sgx_compile_options *opts, const struct sgx_varyings *vary,
                   cache_key key)
{
   if (!cache || opts->verbose || !opts->usse2 || env_prints() || !serializable(nir))
      return false;

   struct sgx_compile_options o;
   struct blob blob;
   blake3_hasher h;
   blake3_hash hash;

   blob_init(&blob);
   nir_serialize(&blob, nir, false);
   if (blob.out_of_memory) {
      blob_finish(&blob);
      return false;
   }
   _mesa_blake3_init(&h);
   /* (the environment as it is now: the knobs are read at each compile) */
   hash_env(&h);
   /* the options: their bytes, the pointers in them as whether they are set, then what they
    * point to. The layout's answers come from the NIR (sgx_program.c layout_place) */
   memcpy(&o, opts, sizeof(o));
   /* (the core by what it holds: its address moves with the library's load
    * address, which the kernel picks at random for each process, so a key with
    * it would hold in no other process and each run would write its programs to
    * the disk again) */
   o.core = NULL;
   o.layout = NULL;
   o.uniform_values = NULL;
   o.uniform_distinct = NULL;
   o.dep_tex_words = NULL;
   o.level_reads = NULL;
   _mesa_blake3_update(&h, &o, sizeof(o));

   const uint8_t set[] = {opts->layout != NULL, opts->uniform_values != NULL,
                          opts->uniform_distinct != NULL, opts->dep_tex_words != NULL,
                          opts->level_reads != NULL,
                          vary != NULL,
                          opts->core != NULL};

   _mesa_blake3_update(&h, set, sizeof(set));
   if (opts->core) {
      struct sgx_core c;

      memcpy(&c, opts->core, sizeof(c));
      c.name = c.verified_on = NULL;
      _mesa_blake3_update(&h, &c, sizeof(c));
      _mesa_blake3_update(&h, opts->core->name, strlen(opts->core->name) + 1);
   }
   if (opts->uniform_values)
      _mesa_blake3_update(&h, opts->uniform_values,
                          opts->uniform_dwords * sizeof(*opts->uniform_values));
   if (opts->uniform_distinct)
      _mesa_blake3_update(&h, opts->uniform_distinct,
                          opts->uniform_dwords * sizeof(*opts->uniform_distinct));
   u_foreach_bit (u, opts->dep_tex_words ? opts->dep_tex_mask : 0)
      _mesa_blake3_update(&h, opts->dep_tex_words[u], sizeof(opts->dep_tex_words[u]));
   u_foreach_bit (u, opts->level_reads ? opts->dep_tex_mask : 0)
      _mesa_blake3_update(&h, &opts->level_reads[u], sizeof(opts->level_reads[u]));
   if (vary)
      _mesa_blake3_update(&h, vary, sizeof(*vary));
   _mesa_blake3_update(&h, blob.data, blob.size);
   _mesa_blake3_final(&h, hash);
   blob_finish(&blob);
   /* (with the cache's own key: the build, the core, the driver's flags) */
   disk_cache_compute_key(cache, hash, sizeof(hash), key);
   return true;
}

/* n elements of size bytes from *at on, in memory of their own (NULL for none) */
static void *
take(const uint8_t **at, unsigned n, size_t size, bool *ok)
{
   void *p = n ? malloc(n * size) : NULL;

   if (n && !p)
      *ok = false;
   if (p)
      memcpy(p, *at, n * size);
   *at += n * size;
   return p;
}

static size_t
entry_size(const struct sgx_shader *s)
{
   return sizeof(struct cache_entry) + ((size_t)s->n_code + s->n_code1) * sizeof(*s->code) +
          ((size_t)s->n_blocks + s->n_blocks1) * sizeof(*s->blocks);
}

/* A program made and not yet given to the cache's writer, which may wait for the disk in a mkdir
 * or a rename: a lookup in that directory then waits behind it, and the lookup is a draw's
 * (0.8 s on an SD card still writing). So the writer gets nothing while compiles keep coming. */
struct sgx_cache_held {
   struct sgx_cache_held *next;
   cache_key key;
   size_t size;
   uint8_t *data;
};

/* the writer gets the held programs. Called with cache_lock held */
static void
release_held(struct sgx_screen *screen)
{
   struct sgx_cache_held *h = screen->cache_held, *next;

   for (; h; h = next) {
      next = h->next;
      disk_cache_put(screen->disk_cache, h->key, h->data, h->size, NULL);
      free(h->data);
      free(h);
   }
   screen->cache_held = NULL;
   screen->cache_held_bytes = 0;
}

/* data, which it takes, for key */
static void
hold(struct sgx_screen *screen, const cache_key key, uint8_t *data, size_t size)
{
   struct sgx_cache_held *h = screen->cache_quiet_ns ? malloc(sizeof(*h)) : NULL;

   if (!h) {
      disk_cache_put(screen->disk_cache, key, data, size, NULL);
      free(data);
      return;
   }
   memcpy(h->key, key, sizeof(h->key));
   h->size = size;
   h->data = data;
   simple_mtx_lock(&screen->cache_lock);
   h->next = screen->cache_held;
   screen->cache_held = h;
   screen->cache_held_bytes += size;
   screen->cache_used_ns = os_time_get_nano();
   if (screen->cache_held_bytes > screen->cache_held_max_bytes)
      release_held(screen);
   simple_mtx_unlock(&screen->cache_lock);
}

/* a copy of the held entry of key, or NULL */
static uint8_t *
held_load(struct sgx_screen *screen, const cache_key key, size_t *size)
{
   uint8_t *data = NULL;

   simple_mtx_lock(&screen->cache_lock);
   screen->cache_used_ns = os_time_get_nano();
   for (const struct sgx_cache_held *h = screen->cache_held; h && !data; h = h->next) {
      if (memcmp(h->key, key, sizeof(h->key)))
         continue;
      data = malloc(h->size);
      if (!data)
         break;
      memcpy(data, h->data, h->size);
      *size = h->size;
   }
   simple_mtx_unlock(&screen->cache_lock);
   return data;
}

void
sgx_disk_cache_frame(struct sgx_screen *screen)
{
   /* (read without the lock: a program held just now is seen at a later frame) */
   if (!p_atomic_read(&screen->cache_held))
      return;
   simple_mtx_lock(&screen->cache_lock);
   if (os_time_get_nano() - screen->cache_used_ns >= screen->cache_quiet_ns)
      release_held(screen);
   simple_mtx_unlock(&screen->cache_lock);
}

void
sgx_disk_cache_fini(struct sgx_screen *screen)
{
   if (screen->disk_cache) {
      simple_mtx_lock(&cache_screens_lock);
      list_del(&screen->cache_link);
      simple_mtx_unlock(&cache_screens_lock);
   }
   simple_mtx_lock(&screen->cache_lock);
   release_held(screen);
   simple_mtx_unlock(&screen->cache_lock);
   simple_mtx_destroy(&screen->cache_lock);
   /* (a read given up on and still going ends first: the cache it reads goes
    * next) */
   if (screen->cache_reader_ok)
      util_queue_destroy(&screen->cache_reader);
   screen->cache_reader_ok = false;
   disk_cache_destroy(screen->disk_cache); /* (waits for the writer) */
   screen->disk_cache = NULL;
}

bool
sgx_disk_cache_load(struct sgx_screen *screen, const cache_key key, struct sgx_shader *out)
{
   struct cache_entry e;
   size_t size = 0;
   uint8_t *data = held_load(screen, key, &size);
   bool ok = true;

   if (!data)
      data = cache_read(screen, key, &size);
   if (!data)
      return false;
   if (size >= sizeof(e))
      memcpy(&e, data, sizeof(e));
   if (size < sizeof(e) || e.size != size || entry_size(&e.shader) != size) {
      free(data);
      return false;
   }

   const uint8_t *at = data + sizeof(e);

   *out = e.shader;
   out->code = take(&at, out->n_code, sizeof(*out->code), &ok);
   out->code1 = take(&at, out->n_code1, sizeof(*out->code1), &ok);
   out->blocks = take(&at, out->n_blocks, sizeof(*out->blocks), &ok);
   out->blocks1 = take(&at, out->n_blocks1, sizeof(*out->blocks1), &ok);
   out->log = NULL;
   free(data);
   if (!ok)
      sgx_shader_free(out);
   return ok;
}

void
sgx_disk_cache_store(struct sgx_screen *screen, const cache_key key, const struct sgx_shader *out)
{
   const size_t size = entry_size(out);
   uint8_t *data = calloc(1, size), *at = data;
   struct cache_entry e;

   if (!data)
      return;
   memset(&e, 0, sizeof(e));
   e.size = size;
   memcpy(&e.shader, out, sizeof(e.shader));
   e.shader.code = e.shader.code1 = NULL;
   e.shader.blocks = e.shader.blocks1 = NULL;
   e.shader.log = NULL;
   memcpy(at, &e, sizeof(e));
   at += sizeof(e);

   const struct {
      const void *p;
      size_t bytes;
   } parts[] = {
      {out->code, out->n_code * sizeof(*out->code)},
      {out->code1, out->n_code1 * sizeof(*out->code1)},
      {out->blocks, out->n_blocks * sizeof(*out->blocks)},
      {out->blocks1, out->n_blocks1 * sizeof(*out->blocks1)},
   };

   for (unsigned i = 0; i < ARRAY_SIZE(parts); i++) {
      if (parts[i].bytes)
         memcpy(at, parts[i].p, parts[i].bytes);
      at += parts[i].bytes;
   }
   hold(screen, key, data, size);
}
