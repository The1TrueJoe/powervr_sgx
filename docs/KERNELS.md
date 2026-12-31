# Kernel compatibility: powervr_sgx on longterm kernels

The kernel driver (`drm/powervr_sgx/`) is written against drm-misc-next and packaged
in our own 7.3.3 kernel. This page is about running it on a distribution's kernel
instead, through DKMS or any other out-of-tree build. It covers which kernels the
driver builds and runs on, what changed in the kernel APIs it uses, and how the
out-of-tree build bridges those changes without touching the driver's own code.

## 1. The kernels

kernel.org's longterm kernels on 2026-12-25 (from
[kernel.org/category/releases.html](https://www.kernel.org/category/releases.html)):

| Longterm | Projected EOL | Where users meet it |
|---|---|---|
| 7.3 | Oct 2028 | our `linux-image-7.3.3-sgx`; Debian trixie-backports |
| 6.18 | Dec 2028 | |
| 6.12 | Dec 2028 | Debian 13's own kernel |
| 6.6 | Dec 2027 | |
| 6.1 | Dec 2027 | Debian 12's own kernel |

Distribution kernels between those count too. Version checks cover every release from
the minimum on, not only the longterm ones: Ubuntu 24.04's 6.8 and its later hardware
enablement kernels, for example.

## 2. The matrix

The driver supports **Linux 6.8 or newer**. Section 4 says why 6.8.

| Kernel | CE5300, Clover Trail (PCI) | OMAP3630 SGX530, A31 SGX544 (device tree) | Cedarview (behind gma500) | Emulator (`tools/sgxemu`) |
|---|---|---|---|---|
| 7.3 (ours, `-sgx`) | built in | built in (armhf packages) | built in, with `drm/gma500` | yes |
| 7.3, stock | DKMS | DKMS | no: needs our kernel | yes |
| 6.18 | DKMS | DKMS | no: needs our kernel | yes |
| 6.12 | DKMS | DKMS | no: needs our kernel | yes |
| 6.8 to 6.11 (not longterm) | DKMS (6.8 built in CI) | DKMS (6.8 built in CI) | no: needs our kernel | not tested |
| 6.6 | no: needs 6.8 | no: needs 6.8 | no | no |
| 6.1 | no: needs 6.8 | no: needs 6.8 | no | no |

"DKMS" means `powervr-sgx-dkms` builds and loads the driver on that kernel, provided the
kernel has the four DRM helpers the driver selects in tree (`DRM_GPUVM`, `DRM_EXEC`,
`DRM_SCHED`, `DRM_GEM_SHMEM_HELPER`). Distribution kernels for desktops have them, since
amdgpu, nouveau or panthor select them. The device tree column also depends on what the
kernel's ARM configuration enables. The SGX530 and SGX544 stay experimental there, as
they are on our kernel (`docs/CORES.md`).

CI checks each longterm row on every pull request that touches `drm/` (section 6).

## 3. What the out-of-tree build has to bridge

The driver uses each API in its newest form. These changed between 6.8 and the driver's
target. "Since" is the first mainline release with the form the driver uses; stable
releases of older lines may have it too (section 4).

| API | Since | On older kernels | How |
|---|---|---|---|
| `dma_fence_init()` with a `flags` argument | drm-misc-next (2026-11-19), in no release yet | five arguments | patch, applied when `dma-fence.h` lacks it |
| `DRIVER_GEM_GPUVA` gone, every GEM object has its VA list | 7.3 | the driver must set the flag | patch, applied when `drm_drv.h` still has it |
| `field_get()`, `field_prep()` (masks known at run time) | 7.0 | none | header |
| `kzalloc_obj()` | 7.0 (also in current 6.12.y and 6.18.y) | `kzalloc(sizeof(*p), gfp)` | header |
| `drm_gpuvm_bo_obtain_locked()` | 7.0 | `drm_gpuvm_bo_obtain()`, same locking rule | header |
| `struct drm_gpuvm_map_req` for `drm_gpuvm_sm_map()` | 6.18 | address, range, object and offset as arguments | header |
| `system_dfl_wq`, the unbound system workqueue's new name | 6.18 (also in current 6.12.y) | `system_unbound_wq` | header |
| `drm_sched_job_init()` with a client ID | 6.17 | no client ID argument | header |
| `DRM_GPU_SCHED_STAT_RESET`, `DRM_GPU_SCHED_STAT_NO_HANG` | 6.17 | `NOMINAL`; the driver puts a job that isn't hung back on the pending list itself | header and compat file (below) |
| `drm_dev_wedged_event()` with task info | 6.17 | two arguments (6.15, 6.16); none at all before 6.15 | header |
| `drm_gem_shmem_vmap_locked()`, `drm_gem_shmem_vunmap_locked()` | 6.16 | `drm_gem_shmem_vmap()`, same locking rule (6.5 or newer) | header |
| `drm_gem_vmap()`, `drm_gem_vunmap()` (taking the reservation) | 6.16 | `drm_gem_vmap_unlocked()` | header |
| `pages_use_count`, `vmap_use_count` as `refcount_t` | 6.16 | `unsigned int` | header |
| `drm_dev_set_dma_dev()` | 6.16 | none; only the Cedarview binding calls it | header (nothing to do) |
| `struct drm_sched_init_args` | 6.15 | `drm_sched_init()` with ten arguments | header |
| `drm_gem_is_imported()` | 6.15 | test `import_attach` | header |
| `DRM_WEDGE_RECOVERY_REBIND` | 6.15 | no wedged event to send | header |
| `drm_driver.date` gone | 6.14 | `DRM_IOCTL_VERSION` warns once if it is NULL | patch, applied before 6.14 |
| `pcim_iomap_region()` | 6.12 | `pcim_iomap_regions()` and `pcim_iomap_table()` | header |
| `device_is_bound()` exported to modules | 6.12 | test `driver` under the device lock; probed in `Module.symvers`, as the header is the same | header |
| `drm_sched_start(sched, errno)` | 6.13 | `drm_sched_start(sched, full_recovery)` | header |
| `MODULE_IMPORT_NS("DMA_BUF")`, a string | 6.13 | a bare token | header |
| `platform_driver.remove` returning void | 6.11 | `.remove_new` | patch, applied before 6.11 |
| `pm_runtime_get_if_active(dev)` | 6.9 | `pm_runtime_get_if_active(dev, true)` | header |
| `drm_dbg_ratelimited()` | 6.9 | none | header |
| `strscpy()` with two arguments, into an array | 6.9 | the size as a third argument | header |

Everything else the driver calls has the same form on 6.8 and on drm-misc-next:
`drm_exec` with its count argument, the workqueue `drm_sched` with `submit_wq`, credits
and `drm_sched_wqueue_stop()`/`start()`, `drm_gpuvm` with its reservation object,
external objects and `vm_bo` helpers, `shrinker_alloc()`, `drm_debugfs_add_files()`,
`dma_buf_vmap_unlocked()`, `drm_file.client_id`, `devm_pm_runtime_enable()`,
`of_property_present()`, the auxiliary bus and the syncobj and PRIME helpers.

### Before 6.8

These are what kept 6.6 and 6.1 out (section 4):

| Missing | First in | Missing from |
|---|---|---|
| `drm_gpuvm` with reservation, external object and `vm_bo` helpers | 6.8 (bare `drm_gpuvm` 6.7) | 6.6, 6.1 |
| `drm_gem_object.gpuva`, the per-object VA list `drm_gpuvm` keeps | 6.6 (as `DRIVER_GEM_GPUVA`) | 6.1 |
| `drm_sched` on a workqueue (`submit_wq`, `drm_sched_wqueue_stop()`), credits | 6.8 | 6.6, 6.1 (a kthread) |
| `drm_exec_init()` with a count | 6.8 | 6.6 (no count), 6.1 (no `drm_exec`) |
| `shrinker_alloc()` | 6.7 | 6.6, 6.1 |
| shmem helpers locked by the reservation | 6.5 | 6.1 (its own `pages_lock`) |
| `drm_debugfs_add_files()` | 6.3 | 6.1 |
| `dma_buf_vmap_unlocked()`, `container_of_const()` | 6.2 | 6.1 |

## 4. Decisions

### The minimum is 6.8

6.8 is the first kernel with `drm_gpuvm` as the driver uses it (6.7 had the VA tree but
none of the reservation, external object or `vm_bo` helpers), the workqueue
scheduler the driver's recovery stops and restarts, and `drm_exec_init()` in its current
form. Everything from 6.8 on is renames and argument changes that one header can bridge.

Getting under it means carrying part of the DRM core, not a shim:

- **6.6:** a private copy of `drm_gpuvm.c` (about 2,900 lines). It can't be a straight
  copy, because 6.6's `drm_gem_object` keeps its VA list only for `DRIVER_GEM_GPUVA`
  drivers and its `drm_gpuvm` lacks the helpers above, so the copy would be a fork of
  what is upstream now. On top of that, recovery written for the kthread scheduler, and
  `register_shrinker()`.
- **6.1:** all of that, plus a private `drm_exec`, the shmem helpers' older locking
  (the driver's GEM code holds the reservation where 6.1 takes `pages_lock`), and
  debugfs without `drm_debugfs_add_files()`.

That is a second copy of the GPU VM core to keep in step and test, in a driver held to
upstream standards, for two kernels that reach end of life in December 2027. The users
those kernels would reach are on Debian 12, which can take Debian 13 and its 6.12, or
trixie-backports' 7.x kernel.

### Cedarview needs our kernel

On Cedarview the GPU sits behind gma500's PCI function, and only a gma500 with
`drm/gma500/0001` (and `0002` for PRIME) hands it over as an auxiliary device. No
longterm kernel's gma500 does. The alternative, an out-of-tree gma500 built by DKMS next
to the driver, was considered and not taken:

- It means shipping a second driver, and a display driver at that. gma500's fbdev
  emulation moved onto `drm_client_setup()` in 6.13, among other KMS helper changes, so
  one copy built against 6.8 to 7.3 needs a compat layer of its own, and every
  Cedarview fix would have to be tested on each kernel line.
- Kernel header packages don't carry gma500's source, so the package would have to bring
  its own copy and keep it in step with every kernel it builds for.
- A DKMS gma500 that fails to build or load leaves the machine without a display, which
  is worse than a working display without GPU acceleration.

So Cedarview runs on `linux-image-7.3.3-sgx` (amd64 and i386), or on any later
kernel whose gma500 carries the two patches. The DKMS package leaves the Cedarview
binding out unless asked (`mkdkms.sh --cedarview`), for kernels built with those patches.

`drm/shmem/0001` (the shmem helpers map pages for the DMA device) only matters behind
gma500, where the DRM device is the auxiliary device and DMA goes through the PCI
function. Without it the driver gives the auxiliary device a 32-bit DMA mask of its own
(issue #5), so it isn't needed on any kernel, Cedarview's included.

`drm/sysfb/0001` only changes how simpledrm copies damage for X on the CE5300 test kernels.
The driver doesn't depend on it.

### How the bridge is built

- **The driver stays on the newest API.** No `LINUX_VERSION_CODE` test appears in
  `drm/powervr_sgx/`. The in-tree build, our kernel and an upstream submission never see
  the compat code.
- **One header, `drm/compat/pvrsgx_compat.h`,** holds every shim. The out-of-tree build
  force-includes it (`-include`), so it comes before every header the driver includes.
  It includes the real kernel header first, then, for kernels older than a change, adds
  a missing type or redirects a call to a wrapper (`#define drm_sched_init
  pvrsgx_compat_sched_init`). On a current kernel it adds nothing. Each shim is a
  probe of the kernel's own headers, which `drm/ci/compat.sh` runs and writes into a
  second header, not a `LINUX_VERSION_CODE` test: stable kernels backport these changes.
  6.12.123, for one, has 6.15's `drm_sched_init_args` and 6.17's client ID for
  `drm_sched_job_init()`, while 6.12.0 has neither. Probes give every kernel from 6.8 the
  right treatment, whether or not it is a longterm one, and distribution kernels with
  their own backports too.
- **One file, `drm/compat/pvrsgx_compat.c`,** holds the one shim with behavior:
  `DRM_GPU_SCHED_STAT_NO_HANG` before 6.17. There the scheduler takes a timed-out job off
  its pending list before calling the driver and doesn't put it back. The wrapper calls
  the driver's `timedout_job()` and, when the job isn't hung, puts it back at the head of
  the pending list under the list lock, which is what 6.17's scheduler does itself.
- **Struct initializers can't be redirected by a header.** The three changes inside the
  driver's `static const` tables (`.date`, `.remove`, `DRIVER_GEM_GPUVA`) are small patches
  that `drm/ci/compat.sh` applies to the out-of-tree copy, as it already does.
- **A kernel that needs none of the calls gets no header.** From 7.0 on only the two
  patches `compat.sh` already carried can apply (`DRIVER_GEM_GPUVA` and
  `dma_fence_init()`'s flags), so our own kernels' in-tree copies build as they always
  have.

## 5. Packaging

`powervr-sgx-dkms` builds the driver for every installed kernel from 6.8 on that has the
four helpers, and skips the rest without failing the install. It builds the device tree
binding on ARM. `docs/INSTALL.md` lists the supported kernels, generated from the same
data file as the CI matrix.

## 6. Testing

- **Build:** on every pull request that touches `drm/`, the driver is built out of tree,
  with `W=1` and warnings as errors, against each longterm kernel in
  `docs/data/kernels.json`, and against the last release of the minimum (6.8.12): x86_64
  and i386 for the PCI parts, and ARM for the device tree binding. Adding the next
  longterm kernel is one line in that file.
- **Boot:** on each longterm kernel, a QEMU guest loads the module on the emulated SGX
  (`tools/sgxemu`) and runs `powervr_sgx_test`.
- **DKMS:** the package installs with apt and builds through DKMS on stock Debian 13 (6.12)
  and trixie-backports, and on Ubuntu 24.04 (6.8).
- **Hardware:** not yet. A CE5300 board needs its own kernel patches, which are kept for
  7.3 only, so the boards run our 7.3 kernel; the longterm kernels are covered by the
  emulator and the DKMS builds.
