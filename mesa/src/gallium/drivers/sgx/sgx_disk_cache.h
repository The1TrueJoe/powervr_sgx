/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The SGX544's compiled programs in Mesa's on-disk shader cache (util/disk_cache.h).
 *
 * A stale hit is a wrong picture, so a program's key is everything its compile takes in:
 *  - the driver's and compiler's build: the library's build ID. A library without one has no
 *    cache (a file's time is no identity: a package may set it);
 *  - the core's name;
 *  - every environment variable that begins SGX_ or NIR_, name and value: the debug switches and
 *    knobs, whichever the compiler or the driver reads, also one added later;
 *  - the program's NIR as the compiler gets it, names included (the layout goes by name);
 *  - the compile's options, with what they point to, and the varying layout.
 * The variables that make a compile print (SGX_COMPILER_*, SGX_COMPILE_TIMES, SGX_DEBUG=nir)
 * turn the cache off: a hit would print nothing.
 *
 * The state tracker's own cache, of linked GLSL programs, stays off (the screen has no
 * get_disk_shader_cache): a program from it has its inputs and outputs named by their slots
 * (VERT_ATTRIB_GENERIC0), and the varying layout goes by the GLSL names (packed: varyings,
 * gl_PointSize).
 *
 * MESA_SHADER_CACHE_DISABLE=1 or SGX_DEBUG=nodiskcache turns it off.
 *
 * A program made goes to the disk only once no compile has come for a while (SGX_CACHE_QUIET_MS), at
 * 4 MB of them, with the screen, or when the process exits (not with SGX_CACHE_EXIT=0); until then a
 * lookup finds it in memory. A process that a signal or _exit ends sooner leaves none behind.
 *
 * A lookup that has to read the disk does it on a thread of its own, and the draw waits for it at
 * most SGX_CACHE_READ_WAIT_MS (default 20; 0: the draw reads itself, as before), then compiles the
 * program instead: on an SD card that is writing, a read takes seconds, and the draw would stand
 * still that long.
 */

#ifndef SGX_DISK_CACHE_H
#define SGX_DISK_CACHE_H

#include <stdbool.h>

#include "util/disk_cache.h"

struct nir_shader;
struct sgx_compile_options;
struct sgx_screen;
struct sgx_shader;
struct sgx_varyings;

void sgx_disk_cache_init(struct sgx_screen *screen);
/* cache as the screen's (init's last step): what it holds is written at the process's end too, and
 * its reads go through the screen's reader thread */
void sgx_disk_cache_attach(struct sgx_screen *screen, struct disk_cache *cache);
/* (exit's handler, for the test) */
void sgx_disk_cache_at_exit(void);

/* whether the compile's program may come from the cache or go there, and its key */
bool sgx_disk_cache_key(struct disk_cache *cache, const struct nir_shader *nir,
                        const struct sgx_compile_options *opts,
                        const struct sgx_varyings *vary, cache_key key);

/* the program of key in *out, as sgx_compile leaves it (but its listing); false: not there */
bool sgx_disk_cache_load(struct sgx_screen *screen, const cache_key key, struct sgx_shader *out);

void sgx_disk_cache_store(struct sgx_screen *screen, const cache_key key,
                          const struct sgx_shader *out);

/* at a frame: the programs stored go to the disk once no compile has come for SGX_CACHE_QUIET_MS
 * (default 2000; 0: each at once), so that no lookup waits behind a write of ours */
void sgx_disk_cache_frame(struct sgx_screen *screen);

void sgx_disk_cache_fini(struct sgx_screen *screen);

#endif
