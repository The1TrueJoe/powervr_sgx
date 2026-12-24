# Linux GPU driver for the TI OMAP3630 and DM3730 (PowerVR SGX530)

TI's OMAP3630 and DM3730, on the BeagleBoard-xM and similar boards, have a PowerVR SGX530.
Its support is **experimental**: the code is in the same driver, and stays off until you
ask for it. The OMAP3430, AM335x and AM3517 have the same core and are untried.

## Check

```bash
find /sys/firmware/devicetree/base -name compatible -path '*gpu*' -exec cat {} + | tr '\0' '\n'
```

`ti,omap3630-gpu` with `img,powervr-sgx530` is the chip this has been tested on. Or run
[the detection tool](../CHIPS.md#the-detection-tool).

## What it takes

- **A kernel:** Linux 7.1 or newer for the board, with device tree support and the
  driver's helpers. `powervr-sgx-dkms` builds the driver with its device tree binding
  (`DRM_POWERVR_SGX_OF`) on ARM; trixie-backports' `linux-image-armmp` is one such kernel.
  There is no armhf apt repository yet: install the package from a release's files.
- **The firmware:** `powervr_sgx/sgx530.usse`, in `powervr-sgx-firmware`.
- **Mesa:** no Debian package for armhf yet. The board's test kit, a musl build of Mesa
  with GLES2 checks, comes from the `armhf` job of `mesa-debian.yml`.
- **The module option:** the SGX530 has one GPU memory context, so programs using the GPU
  aren't isolated from the firmware or from each other. The driver leaves the core alone
  unless you load it with `allow_unisolated=1`:

  ```bash
  echo 'options powervr_sgx allow_unisolated=1' | sudo tee /etc/modprobe.d/powervr-sgx.conf
  ```

  Use it for testing, on a board where you trust every program that draws.

## What works

OpenGL ES 2.0 in part, through a host-tiled path. [CORES.md](../CORES.md) has where the
core stands, and [porting/cores/sgx530.md](../porting/cores/sgx530.md) its fact sheet.
