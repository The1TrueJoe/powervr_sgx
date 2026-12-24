# Linux GPU driver for the Allwinner A31 and A83T (PowerVR SGX544)

The Allwinner A31 and A83T, in tablets and boards, have a PowerVR SGX544, a USSE2 core.
Its port is **experimental** and still out of tree: its kernel and microkernel parts
aren't on `dev` yet, and its shared driver and compiler fixes are in review (#529).
Nothing in the packages drives it yet.

## Check

```bash
find /sys/firmware/devicetree/base -name compatible -path '*gpu*' -exec cat {} + | tr '\0' '\n'
```

`allwinner,sun6i-a31-gpu` is the A31, `allwinner,sun8i-a83t-gpu` the A83T. TI's OMAP5 and
AM57xx have the same core and are untried.

## What comes

Once the core lands, it ships in the same packages as the others, off by default behind a
module option, as the SGX530 does: `powervr-sgx-dkms` builds the driver for the board's
kernel, and `powervr-sgx-firmware` carries `powervr_sgx/sgx544.usse`. Follow #529 and
[CORES.md](../CORES.md).
