# Linux GPU driver for the Atom Z2760 (Clover Trail) tablets

The Intel Atom Z2760 (Clover Trail) in Windows 8 tablets such as the HP ElitePad 900 has a
PowerVR SGX545, which this driver supports. Setting one up takes more than the other
families: there is no Debian 13 kernel for these tablets.

## Check

```bash
lspci -nn | grep 8086:08cf
```

## The kernel

These tablets run a 32-bit kernel without PAE, and `gma500` must stay off, or it claims
the display's PCI function. No Debian 13 package fits: Debian 13 has no 32-bit kernel, and
our i386 kernel needs PAE. Build one (Linux 7.1 or newer) as
[porting/cores/clovertrail.md](../porting/cores/clovertrail.md) describes, with
`drm/ci/clovertrail.fragment`, and install its headers.

## Install

On an i386 Debian 13 with that kernel, add [our apt repository](../INSTALL.md#the-apt-repository),
then:

```bash
sudo apt install powervr-sgx-dkms powervr-sgx
```

DKMS builds the driver for the running kernel. Restart, and run `powervr-sgx-detect`: it
says "All set" when the driver drives the GPU. The screen stays on the firmware's
framebuffer through `simpledrm`, and Xorg's `modesetting` runs glamor on the GPU.

## Good to know

- The driver keeps the graphics island powered while it is bound and refuses system sleep:
  remove the module before suspending.
- Memory on a 32-bit kernel without PAE is tight: see
  [porting/cores/clovertrail.md](../porting/cores/clovertrail.md#on-a-32-bit-kernel).
