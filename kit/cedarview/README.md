# Cedarview test stick

A USB image that a Cedarview owner (Atom D2500/D2550/D2700/N2600/N2800, GMA 3600/3650)
boots to test powervr_sgx on their machine, with no kernel knowledge needed. The tester's
side is [docs/TESTING-CEDARVIEW.md](../../docs/TESTING-CEDARVIEW.md).

| file | what |
|---|---|
| `build.sh KERNDIR OUTDIR VERSION [FIRMWARE]` | the image, as root on a Linux runner: Debian bookworm minbase (mmdebstrap) as a squashfs root, dev's `powervr-sgx-cedarview` kernel and modules, GRUB for BIOS, x86_64 EFI and i386 EFI |
| `kit-init` | PID 1: tmpfs for everything writable, other disks read-only, then `kit-run`, then a shell or power off |
| `kit-protect` | `blockdev --setro` on every block device but the stick; run at boot and before each step |
| `kit-stick` | the stick's disk, found by the image's fixed MBR disk id |
| `kit-run` | the test run and the results file |
| `grub.cfg`, `README-STICK.txt` | the boot menu, and the note on the stick's FAT partition |
| `SERIES` | the kit's version for testers (`v2.1`): on the screen and in the results file name. Raise it for every kit a tester gets |

CI: `.github/workflows/cedarview-kit.yml` builds it on every push to `kit/cedarview/`
and keeps the image as the run's `sgx545-cedarview-kit` artifact for 90 days. Testers get
a link to that artifact; there are no GitHub releases. By default it takes the newest
`powervr-sgx-cedarview` artifact, which is kept for 14 days, so the image carries its
own copy of the kernel.

## The image

- MBR with disk id `5c45c545`, so old BIOS-only netbooks boot it.
- Partition 1: FAT32 `SGXKIT`, type 0x0c (Windows gives it a drive letter). It holds GRUB,
  the kernel and the results.
- Partition 2: the squashfs root, `root=PARTUUID=5c45c545-02`. There is no initramfs: the
  kernel has USB storage and squashfs built in.

## What the run does

1. System facts: DMI names (no serial numbers), CPU, `lspci -nnvvv -s 00:02.0`.
2. `modprobe gma500_gfx`, and whether it published `gma500_gfx.sgx.*` on the auxiliary
   bus.
3. `modprobe powervr_sgx`. The driver reads the core id and revision and refuses a core it
   doesn't know before writing any register. A known core gets the open microkernel
   (`sgx545.usse`, built in CI from `ukernel/`, secure mode), never Intel's.
4. Only when the microkernel started: `powervr_sgx_test` (the uAPI tests),
   `powervr_sgx_frame -n 10` and `powervr_sgx_blit -n 4`. The first job timeout ends this
   step. Last, on a GPU that was fine, `powervr_sgx_hang`: a deliberate fault and the
   recovery from it, with exactly one reset.
5. `results-<model>-<date>.tar.gz` on `SGXKIT`, with dmesg, lspci, /proc/iomem,
   /proc/interrupts and the driver's status and devcoredumps. MAC addresses and serial
   numbers are removed.

- **v1** stopped at step 3: Cedarview's core (SGX545 1.0.13) wasn't known yet.
- **v2** knows it and runs steps 3 and 4 on the open microkernel.
- **Later:** our Mesa, kmscube, glmark2, Xorg and a dEQP subset.

## Testing the DKMS package (issue #5)

The stick boots its own kernel, so it can't test `powervr-sgx-cedarview-dkms`, which
builds our `gma500_gfx` and `powervr_sgx` for a distribution's kernel (Linux 6.8 or newer).
No CI machine has Cedarview hardware, so this needs a tester with Debian 13 or
Ubuntu 24.04 on a Cedarview computer:

1. Install the package from the apt repository (docs/INSTALL.md, "The kernel, Cedarview"),
   then restart.
2. Run `powervr-sgx-detect` and note whether it passes.
3. Run `modinfo -n gma500_gfx`. The path must contain `updates/dkms`: that is our copy.
4. `ls /sys/bus/auxiliary/devices/` must list `gma500_gfx.sgx.`, and `dmesg | grep powervr_sgx`
   must name the core.
5. Report the three outputs, and the display: text console, a graphical session, and the
   panel after a suspend and resume.

If the build failed, the machine keeps Debian's gma500 (`modinfo -n gma500_gfx` has no
`updates/dkms`) and its display is unchanged; report `/var/lib/dkms/powervr_sgx/*/build/make.log`.

## If the screen is black after the install

Boot to recovery mode, a text console or ssh, remove the package, and restart. Debian's own
`gma500` loads again:

```bash
sudo apt remove powervr-sgx-cedarview-dkms   # or: sudo dkms remove powervr_sgx --all
sudo reboot
```

Without a console, press `e` on the GRUB entry and add `modprobe.blacklist=gma500_gfx` to the
`linux` line, for that one boot.

