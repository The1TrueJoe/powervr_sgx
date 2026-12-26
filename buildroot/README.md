# buildroot/: powervr_sgx for Buildroot images

This directory is a [Buildroot](https://buildroot.org) external tree
(`BR2_EXTERNAL`). With it, a Buildroot image adds the whole open SGX stack with
a few configuration lines:

- **the kernel driver**, `powervr_sgx`, as a Linux kernel extension: copied into
  the kernel tree and built with it, as a module or built in;
- **the microkernel firmware** the driver loads, built from `ukernel/` for each
  chosen core;
- **Mesa's `sgx` Gallium driver**, applied to Buildroot's own `mesa3d` package
  from `mesa/` (its patch series and source overlay), with no Mesa fork.

Images build only the GPU cores they choose.

## Using it

Point `BR2_EXTERNAL` at this directory, next to any other external tree:

```sh
make BR2_EXTERNAL=/path/to/powervr_sgx/buildroot menuconfig
```

The options are under "External options" (`powervr_sgx`, the cores, the firmware,
Mesa's sgx driver) and under "Kernel" → "Linux Kernel Extensions" (the driver).
The quickest start is a fragment from `fragments/`, added to the image's defconfig:

| fragment | for |
|---|---|
| `fragments/ce5300.config` | an Intel CE5300 board (SGX545) |
| `fragments/ce5300-linux.config` | its kernel options, for `BR2_LINUX_KERNEL_CONFIG_FRAGMENT_FILES` |
| `fragments/omap3630.config` | a TI OMAP3630 or DM3730 board (SGX530, experimental) |

`ci/ce5300.config` and `ci/omap3630.config` are the minimal bases the CI adds
those fragments to; `ci/build.sh` shows the whole build.

## Options

| option | what |
|---|---|
| `BR2_PACKAGE_POWERVR_SGX` | the stack's source, and the firmware |
| `BR2_PACKAGE_POWERVR_SGX_VERSION` | the release tag or commit to download (default source) |
| `BR2_PACKAGE_POWERVR_SGX_VERSION_DEV` | a development commit with no hash yet: skip the hash check |
| `BR2_PACKAGE_POWERVR_SGX_SOURCE_TREE` | build from the checkout this directory is in, for driver work |
| `BR2_PACKAGE_POWERVR_SGX_SGX545`, `_SGX535`, `_SGX530`, `_SGX544` | the cores to build |
| `BR2_PACKAGE_POWERVR_SGX_FIRMWARE` | the microkernel for each core, in `/lib/firmware/powervr_sgx` |
| `BR2_LINUX_KERNEL_EXT_POWERVR_SGX` | the kernel driver |
| `BR2_PACKAGE_MESA3D_GALLIUM_DRIVER_SGX` | Mesa's sgx driver |

### Versions and hashes

The package downloads its sources like any Buildroot package: set
`BR2_PACKAGE_POWERVR_SGX_VERSION` to a release tag (`v0.4.0`) or a full commit SHA,
and Buildroot fetches `powervr-sgx-<version>.tar.gz` from GitHub. Use this external
tree from the same release (the tarball has it in `buildroot/`): its packages and
the sources move together.

The download is checked against a hash the image supplies, as for a custom version
of any Buildroot package: a `powervr-sgx/powervr-sgx.hash` in one of the image's
`BR2_GLOBAL_PATCH_DIR` directories, with one line:

```text
sha256  <sum>  powervr-sgx-v0.4.0.tar.gz
```

To try a development commit before it has a release, set the commit as the version
and turn on `BR2_PACKAGE_POWERVR_SGX_VERSION_DEV`, which skips the hash check. Leave
it off in released images.

`BR2_PACKAGE_POWERVR_SGX_SOURCE_TREE` builds the checkout this directory is in
instead, with no download: for working on the driver, and what this repository's
CI uses.

### Cores

Each chosen core gets its firmware and turns on the kernel options it needs
(`CONFIG_DRM_POWERVR_SGX_OF` for the SGX530 and SGX544). Mesa builds only the
chosen cores' code where its sources support per-core builds (the `sgx-cores`
meson option); until then Mesa builds every core.

| core | chips | state |
|---|---|---|
| SGX545 | Intel CE5300, Cedarview, Clover Trail | supported |
| SGX530 | TI OMAP3630, DM3730 | experimental: `powervr_sgx.allow_unisolated=1` |
| SGX544 | Allwinner A31 | experimental: `powervr_sgx.sgx544=1` |
| SGX535 | Intel CE4100 | bring-up: no firmware or kernel support yet |

Cedarview needs `CONFIG_DRM_POWERVR_SGX_GMA500` and the patched `gma500` in
`drm/gma500/`, which the extension does not apply.

### The kernel

The extension copies `drm/powervr_sgx` to `drivers/gpu/drm/powervr_sgx`, registers
it, and adapts it to the kernel with `drm/ci/compat.sh` (7.1 is the oldest kernel
tested). Unless the kernel configuration already sets `CONFIG_DRM_POWERVR_SGX`, the
driver is turned on as a module, or built in on a kernel without modules.

### Mesa

`mesa3d` must be a release in `mesa/VERSION`'s series (26.2.x today): the build
stops with a message otherwise. Turn on at least `BR2_PACKAGE_MESA3D_OPENGL_EGL` and
`BR2_PACKAGE_MESA3D_OPENGL_ES`; the driver is render-only, and Mesa's kmsro pairs it
with the display's KMS driver (simpledrm on a CE5300 board, omapdrm on OMAP3).

The firmware's assembler is generated from Mesa's isaspec, so building the firmware
downloads the Mesa release `mesa3d` uses even when Mesa itself is off.

## After changing the sources

With `BR2_PACKAGE_POWERVR_SGX_SOURCE_TREE`, Buildroot copies the checkout once.
After a change to it, rebuild the parts that use it:

```sh
make powervr-sgx-dirclean mesa3d-dirclean linux-dirclean all
```

The package version is the checkout's commit, so after a new commit
`powervr-sgx` builds afresh by itself; Mesa and the kernel still need their
`dirclean`.

## CI

`.github/workflows/buildroot.yml` builds both minimal images on a Buildroot release
for every change to this directory, the driver, the microkernel or Mesa, and checks
that the image has the module, the firmware and the sgx driver.

## Upstream Buildroot

These packages are written to Buildroot's conventions and are candidates for
Buildroot itself (a `powervr-sgx` package, a kernel extension, and the `sgx`
Gallium driver in `mesa3d`) once the driver is upstream. Nothing has been sent.
