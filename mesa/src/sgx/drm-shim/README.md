# The powervr_sgx drm-shim

`libpowervr_sgx_noop_drm_shim.so` answers the powervr_sgx uAPI from plain
memory, after Mesa's `src/imagination/drm-shim`. With it preloaded, the
gallium driver opens a fake render node and runs as if a GPU were there:
every job is done as soon as it is submitted, and nothing draws. CI uses it
to compare the driver's output before and after a change
([mesa/tests/driver-diff](../../../tests/driver-diff/README.md)).

Built with `-Dtools=drm-shim`. Run a program with it:

```sh
LD_PRELOAD=build/src/sgx/drm-shim/libpowervr_sgx_noop_drm_shim.so \
  EGL_PLATFORM=surfaceless SGX_CORE=sgx530 ./sgx_tricheck
```

| Variable | |
|---|---|
| `SGX_CORE` | `sgx545` (default) or `sgx530`: the core the kernel says it is |
| `SGX_DUMP_JOBS=file` | every job written there: its command, extensions, TA kicks, sync ops and cache ranges, then each mapping of its VM with a digest of its bytes |

The answers to `DEV_QUERY` are the kernel's for each core
(`drm/powervr_sgx/pvrsgx_core.c`, `pvrsgx_drv.c`), with the SGX530's
transfers offered as `allow_unisolated=1` offers them. A new core adds its
answers to `cores[]` in `sgx_noop.c`. Readbacks return zeros, so a program
that checks its pixels fails; what matters to CI is that it fails the same way
on both sides.
