# Linux GPU driver for the Atom N2600, N2800, D2500, D2550 and D2700 (GMA 3600/3650)

Intel's Atom N2600, N2800, D2500, D2550 and D2700 (Cedarview) have "Intel GMA 3600" or
"GMA 3650" graphics: a PowerVR SGX545, which this driver supports. They are in many
2012-era netbooks (HP Mini 110-4300, Asus Eee PC 1025C) and small desktop boards.

## Check

```bash
lspci -nn | grep -i -E 'vga|display'
```

A line with `[8086:0be0]` to `[8086:0bef]` (usually `8086:0be1`) is a Cedarview. Or let
[the detection tool](../CHIPS.md#the-detection-tool) tell you, and what to install.

## Install

On Debian 13, add [our apt repository](../INSTALL.md#the-apt-repository), then:

```bash
sudo apt install powervr-sgx
```

Restart. This installs three things:

- `linux-image-7.3.3-sgx`, a kernel with the GPU driver. Here the GPU shares its PCI device
  with the display driver, `gma500`, and our kernel carries the small `gma500` change that
  hands the GPU over, which Debian's kernel lacks. It installs next to Debian's kernel,
  which stays in the boot menu under "Advanced options".
- `powervr-sgx-firmware`, the open microkernel the GPU runs.
- `mesa-sgx`, Mesa with the `sgx` driver, in `/opt/sgx` beside Debian's Mesa.

After the restart, run `powervr-sgx-detect`: it says "All set" when the driver drives the
GPU. If not, it says what is missing. [Check it](../INSTALL.md#check-it) has the same
checks by hand.

For 32-bit games, add the 32-bit Mesa too, as
[INSTALL.md](../INSTALL.md#32-bit-games) describes.

## 64-bit mode off

Some netbooks, such as the HP Mini 110-4300, have a BIOS that turns 64-bit mode off:
`grep -cw lm /proc/cpuinfo` prints `0`. They run our i386 packages, on a Debian 13 that
started as Debian 12: see
[Cedarview without 64-bit mode](../INSTALL.md#cedarview-without-64-bit-mode). The same
`sudo apt install powervr-sgx` then picks the i386 packages.

## Good to know

- Games that stutter on an otherwise fast frame rate: see
  [the C2 idle state](../INSTALL.md#stutter-in-games-the-cpus-c2-idle-state).
- [TESTING-CEDARVIEW.md](../TESTING-CEDARVIEW.md) has a USB stick that tests a machine
  without installing anything.
- What each core can do: [CORES.md](../CORES.md).
- Hardware H.264 decoding, experimental and with firmware you get yourself:
  [VIDEO.md](../VIDEO.md).
