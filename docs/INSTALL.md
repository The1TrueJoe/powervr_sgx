# Installing the open PowerVR SGX545 driver on Debian

This guide installs the open graphics driver for the PowerVR SGX545 GPU on Debian 13
("trixie"). It covers:

- **Intel Cedarview** computers: Atom N2600, N2800, D2500, D2550 and D2700, with "Intel GMA
  3600" or "GMA 3650" graphics. Many 2012-era netbooks and small desktop boards.
- **Intel Atom CE5300 / CE5310** boards.

Intel Clover Trail tablets (Atom Z2760) work too, but they need a 32-bit kernel and setup this
guide doesn't cover: see `docs/porting/cores/clovertrail.md`.

Everything here is open source. No Intel or Imagination software is installed.

> **Status: early.** 3D works in our tests, but long desktop sessions haven't been fully
> tested yet. Keep the rollback steps at the end of this page handy.

## What you install

There are three pieces, and each one is easy to remove again:

1. **A Linux kernel** with the GPU driver (`powervr_sgx`), as a Debian package. It installs
   next to Debian's own kernel, which stays on your computer and in the boot menu.
2. **The GPU firmware**, as the package `sgx545-firmware`.
3. **Mesa with the `sgx` driver** (OpenGL, OpenGL ES, EGL, GBM), as the package `mesa-sgx`,
   in `/opt/sgx`. Debian's own Mesa stays installed beside it: programs use ours where the
   GPU driver is loaded, and Debian's everywhere else.

You need Debian 13 already installed, an internet connection, and a user that can run
`sudo`. The packages come from our apt repository, or as `.deb` files from a release on the
project's [Releases page](https://github.com/The1TrueJoe/powervr_sgx/releases).

## 1. Check what you have

Open a terminal and run:

```bash
lspci -nn | grep -i -E 'vga|display'
```

- `[8086:0be1]` or another `[8086:0be?]` on a "GMA 3600" line: **Cedarview**. Follow the
  Cedarview steps below.
- `[8086:089b]`: a **CE5300** GPU. Follow the CE5300 steps below.

On Cedarview, also check that the BIOS leaves 64-bit mode on:

```bash
grep -cw lm /proc/cpuinfo
```

If it prints `0`, the machine only runs 32-bit Linux: see "Cedarview without 64-bit mode"
below.

## The apt repository

On Cedarview you can install all three pieces from our apt repository, and `apt upgrade`
then keeps them up to date. Add the repository's signing key (if `curl` is missing, install
it first with `sudo apt install curl`):

```bash
sudo curl -fsSLo /usr/share/keyrings/powervr-sgx.gpg https://telaak.dev/powervr_sgx/powervr-sgx.gpg
```

Check the key before you trust it:

```bash
gpg --show-keys /usr/share/keyrings/powervr-sgx.gpg
```

The long line under `pub` must read `5C26DC64CAEC63910424E220E0DD2B7AD794C167`. If it doesn't,
delete the file and stop. Then add the repository's entry:

```bash
printf 'Types: deb\nURIs: https://telaak.dev/powervr_sgx\nSuites: trixie\nComponents: main\nSigned-By: /usr/share/keyrings/powervr-sgx.gpg\n' | sudo tee /etc/apt/sources.list.d/powervr-sgx.sources
```

Then install the three packages:

```bash
sudo apt update
```

```bash
sudo apt install linux-image-7.3.3-sgx sgx545-firmware mesa-sgx
```

Restart, and go on with the checks in "3. The firmware" and "4. Mesa" below. To remove
the repository again, delete `/etc/apt/sources.list.d/powervr-sgx.sources` and
`/usr/share/keyrings/powervr-sgx.gpg`.

On a CE5300 board, add the repository the same way but install only
`sudo apt install sgx545-firmware mesa-sgx`, and build the kernel driver as in "2. The
kernel" below.

If you'd rather install the files by hand, download them from the newest release on the
[Releases page](https://github.com/The1TrueJoe/powervr_sgx/releases): the `.deb` files
and `SHA256SUMS`. Put them in one folder and check them there:

```bash
sha256sum -c SHA256SUMS
```

Every line must end in `OK`. Sections 2 to 4 then install them one by one.

### Nightly builds

The same repository has a second suite, `trixie-nightly`: the kernel, the firmware and
Mesa built from the `dev` branch, at most once a day and only when `dev` has changed.
They are builds of work in progress, not checked the way a release is, for trying fixes
early. Their versions, such as `26.2.5+sgx0.2.4+git20261213.181502.b2e7c68c`, sort above
the release they follow and below the next one.

To follow it, add the key as above, then use this entry instead of the `trixie` one:

```bash
printf 'Types: deb\nURIs: https://telaak.dev/powervr_sgx\nSuites: trixie-nightly\nComponents: main\nSigned-By: /usr/share/keyrings/powervr-sgx.gpg\n' | sudo tee /etc/apt/sources.list.d/powervr-sgx.sources
```

Then `sudo apt update && sudo apt upgrade` (or the install line above) and restart, so
the new kernel runs with the new Mesa. To go back to releases, put `trixie` back in that
file; apt moves on at the next release, or right away with the `--allow-downgrades` line
in "Upgrading" below.

## 2. The kernel

The driver needs Linux 7.1 or newer. Debian 13 ships 6.12, so install our kernel package
(Linux 7.3.3).

### Cedarview

On Cedarview, the GPU shares its PCI device with the display driver (`gma500`). Our kernel
has a small change to `gma500` that hands the GPU to `powervr_sgx`. It is Debian's own
kernel configuration with that change added.

1. From the release, take `linux-image-7.3.3-sgx_7.3.3-sgx….deb` (the headers package
   next to it is only needed to build other kernel modules).
2. Install it:

   ```bash
   sudo apt install ./linux-image-7.3.3-sgx_*.deb
   ```

3. Restart. The new kernel is the default in the boot menu. Debian's kernel stays under
   "Advanced options".

### CE5300

There is no kernel package for CE5300 boards, because their kernels need board-specific
changes. Use a Linux 7.1 or newer kernel for your board, and build only the driver with
DKMS. The kernel must have four helper parts the driver uses. Check with:

```bash
grep -E 'DRM_(GPUVM|EXEC|SCHED|GEM_SHMEM_HELPER)=' /boot/config-$(uname -r)
```

All four must show `=y` or `=m`. Then, from a copy of this repository:

```bash
sudo apt install dkms build-essential linux-headers-$(uname -r)
sudo drm/dkms/mkdkms.sh 0.2
sudo dkms add powervr_sgx/0.2 && sudo dkms install powervr_sgx/0.2
```

If the old vendor driver `pvrsrvkm` is installed, block it so it doesn't take the GPU:

```bash
echo 'blacklist pvrsrvkm' | sudo tee /etc/modprobe.d/sgx-no-pvrsrvkm.conf
```

## 3. The firmware

From the release, take `sgx545-firmware_….deb` and install it:

```bash
sudo apt install ./sgx545-firmware_*.deb
```

It puts the file `/lib/firmware/powervr_sgx/sgx545.usse` in place (and the
deprecated name `sgx545_ukernel.bin`, a link to it, for older kernels). Restart, or load
the driver now with `sudo modprobe powervr_sgx`.

### Check it

```bash
sudo dmesg | grep powervr_sgx
ls /dev/dri/
```

You should see lines like these, and a `renderD128` device:

```
powervr_sgx ...: SGX core id 0x01150000 revision 0x0001000d: Intel Cedarview ...
powervr_sgx ...: powervr_sgx/sgx545.usse: open microkernel ..., features 0x2
powervr_sgx ...: microkernel started
```

On a CE5300 board, the first line reads `revision 0x0001000e: Intel CE5300 (SGX545 1.0.14, 400 MHz)`
instead.

On Cedarview, `ls /sys/bus/auxiliary/devices/` should also list `gma500_gfx.sgx.` followed by a number. That
shows the kernel has the change that hands the GPU over.

If it says `no microkernel`, the firmware file isn't in the right place. If it says
`is not one this driver knows`, please report the two numbers on that line to us.

## 4. Mesa

From the release, take `mesa-sgx_…_amd64.deb` and install it:

```bash
sudo apt install ./mesa-sgx_*_amd64.deb
```

It installs into `/opt/sgx` beside Debian's Mesa, which it leaves alone. A settings file
tells EGL programs to try ours first, another tells the X server to name ours first to GLX
programs, and a few links in `/usr/lib` lead into `/opt/sgx`. Without the GPU driver
(`powervr_sgx`) ours steps aside and programs use Debian's Mesa (`llvmpipe`). Where the
GPU is, your login also points EGL at ours alone (`__EGL_VENDOR_LIBRARY_FILENAMES`), so
programs start without loading Debian's Mesa too; a value you set yourself is kept. Log
out and back in, or restart.

### Check it

```bash
sudo apt install mesa-utils
glxinfo -B | grep -E 'renderer|version'
```

The renderer line should name the **SGX545**. If it says `llvmpipe`, Debian's software
Mesa is in use: check that steps 2 to 4 worked and that `/dev/dri` has a `renderD` node
from `powervr_sgx` (`ls -l /sys/class/drm/renderD*/device/driver`).

### 32-bit games

32-bit programs, such as older Steam games, load a 32-bit Mesa. Without one they fall back
to Debian's software renderer (`llvmpipe`). Install the 32-bit `mesa-sgx` beside the
64-bit one. First let the system install 32-bit packages:

```bash
sudo dpkg --add-architecture i386
```

```bash
sudo apt update
```

Then, from the apt repository:

```bash
sudo apt install mesa-sgx:i386
```

Or from the release, take `mesa-sgx_…_i386.deb` and install it the same way:

```bash
sudo apt install ./mesa-sgx_*_i386.deb
```

It goes into `/opt/sgx/lib/i386-linux-gnu`, beside the 64-bit files, and both stay
installed together. It steps aside without the GPU driver too, so 32-bit programs then use
Debian's 32-bit Mesa if it's installed (`libgl1-mesa-dri:i386`). Where the GPU is, a
32-bit EGL program needs `mesa-sgx:i386`: the login points EGL at the installed `mesa-sgx`
packages alone. A 32-bit game's renderer (in its log or console) should then name the
**SGX545**. Steam's runtime picks up the system's Mesa. This hasn't been tested with every
runtime yet, so if a game still reports `llvmpipe`, please report it.

Each program using the GPU keeps up to six renders in flight (`SGX_SLOTS`, 2 to 8; six by
default). Each one reserves about 20 MB of GPU memory per program, so six cost about 38 MB
more per program than the old default of four. If memory is tight, or the desktop reacts slowly
while a game runs, add the line `SGX_SLOTS=4` (or `3`) to `/etc/environment` and log in
again. Games then run a little slower, and a game recording its screen slows down the most.
Delete the line to go back to the default.

## Cedarview without 64-bit mode

Some Cedarview netbooks, such as the HP Mini 110-4300, have a BIOS that turns the CPU's
64-bit mode off, so `grep -cw lm /proc/cpuinfo` prints `0`. They need the 32-bit (i386)
packages. Our 32-bit kernel also needs PAE, which every Cedarview Atom has. This must print
a number above `0`:

```bash
grep -cw pae /proc/cpuinfo
```

Debian 13 has no 32-bit kernel and no 32-bit installer, so install Debian 12 first:

1. Install Debian 12 ("bookworm") from its i386 installer image
   (`debian-12.…-i386-netinst.iso`). A light desktop such as Xfce or LXQt suits these
   machines.
2. Upgrade it to Debian 13 as Debian's release notes describe ("Upgrades from Debian 12").
   In short: change `bookworm` to `trixie` in `/etc/apt/sources.list`, then run
   `sudo apt update && sudo apt full-upgrade` and restart. Debian 12's kernel stays installed
   and is the one you boot until ours is in; keep it as the fallback in the boot menu.
3. Add our apt repository as in "The apt repository" above and install the same three
   packages. On a 32-bit system apt picks the i386 ones:

   ```bash
   sudo apt install linux-image-7.3.3-sgx sgx545-firmware mesa-sgx
   ```

   From a release, take the `_i386.deb` files of the kernel and `mesa-sgx`, and the
   firmware, and install them with `sudo apt install ./…`.
4. Restart, and do the checks in "3. The firmware" and "4. Mesa". Mesa is in
   `/opt/sgx/lib/i386-linux-gnu`.

Debian supports Debian 13 on i386 only for 32-bit programs on 64-bit machines, and its
release notes advise against this upgrade. It works on these machines because they meet
its requirements (SSE2), but Debian builds fewer programs for i386, so the upgrade may
remove a few.

On a 32-bit kernel, all the GPU's memory comes from the first 896 MiB of RAM ("low memory"),
which the kernel needs too. If programs get closed for lack of memory, lower `SGX_SLOTS` as
described in "32-bit games".

## Stutter in games: the CPU's C2 idle state

On some Cedarview netbooks the CPU's C2 idle state makes the computer wake up late: timers
fire 15 to 85 ms late, and games stutter even when the average frame rate is fine. It isn't
the GPU driver, but it looks like it. danilolc measured it on an N2600 with the Super
Mario 64 PC port (4000 frames, 30 FPS target, three runs each):

| | Frames over 50 ms | Over 100 ms | Worst frame |
|---|---|---|---|
| C2 off | 1 to 3 | 0 | 66 ms |
| C2 on | 544 to 572 | 9 to 17 | 175 to 487 ms |

Check which idle states your CPU has, and whether they're on:

```bash
grep . /sys/devices/system/cpu/cpu0/cpuidle/state*/name /sys/devices/system/cpu/cpu0/cpuidle/state*/disable
```

If `state2` is the one named `C2` and its `disable` is `0`, turn it off until the next
restart:

```bash
for f in /sys/devices/system/cpu/cpu*/cpuidle/state2/disable; do echo 1 | sudo tee $f; done
```

If that helps, keep it off: add `intel_idle.states_off=4` to `GRUB_CMDLINE_LINUX_DEFAULT`
in `/etc/default/grub`, run `sudo update-grub` and restart. The `4` is a bit mask: bit 2,
state 2.

## Upgrading

The kernel, the firmware and Mesa change together: Mesa only works with a kernel from the
same release. A Mesa that finds an older kernel interface leaves the GPU alone, so programs
fall back to Debian's software renderer (`llvmpipe`) until the kernel matches.

**From an earlier release, with the apt repository:**

```bash
sudo apt update && sudo apt upgrade
```

Then restart right away, so the new kernel runs with the new Mesa. Since 0.2.0, apt moves
all three packages together, and the 32-bit `mesa-sgx:i386` with them.

**From packages you downloaded from GitHub Actions** (test builds, not a release): their
version numbers, such as `26.2.5+sgx20261112.694a777` or `7.3.3-sgx1`, sort above the
releases, so `apt upgrade` keeps them. Check what you have:

```bash
dpkg -l 'linux-image-7.3.3-sgx' sgx545-firmware 'mesa-sgx*' | grep '^ii'
```

Replace them with the release, naming its version (0.2.0 here). Add `mesa-sgx:i386=…` if
you have the 32-bit package; leave it out otherwise:

```bash
sudo apt update && sudo apt install --allow-downgrades linux-image-7.3.3-sgx=7.3.3-sgx0.2.0 sgx545-firmware=0.2.0 mesa-sgx:amd64=26.2.5+sgx0.2.0 mesa-sgx:i386=26.2.5+sgx0.2.0
```

Then restart. Test builds from 0.2.0 on number themselves below the next release, so this
is needed only once.

## Removing it again

You can undo each piece on its own.

- **Mesa:** `sudo apt remove mesa-sgx`. Programs use Debian's Mesa only. The 32-bit one is
  `sudo apt remove mesa-sgx:i386`.
- **The firmware:** `sudo apt remove sgx545-firmware`. On its own, it does nothing anyway.
- **The kernel (Cedarview):** pick Debian's kernel under "Advanced options" in the boot menu
  (on a 32-bit system, Debian 12's).
  To uninstall ours, run `sudo apt remove linux-image-7.3.3-sgx`.
- **DKMS (CE5300):** run `sudo dkms remove powervr_sgx/0.2 --all`. If you blocked
  `pvrsrvkm` and want it back, delete `/etc/modprobe.d/sgx-no-pvrsrvkm.conf`.

## Reporting problems

Open a [bug report](https://github.com/The1TrueJoe/powervr_sgx/issues/new?template=bug.yml).
It asks for:

- your computer model;
- the output of `sudo dmesg | grep -i -E 'powervr|gma500|drm'`;
- the output of `glxinfo -B`;
- what you were doing when it went wrong.

If the screen froze, the kernel log from that session helps us most. After the restart,
run:

```bash
sudo journalctl -k -b -1 | grep -i -E 'powervr|gma500|drm'
```

That shows the previous boot's kernel messages. It only works if the journal is kept on
disk, so turn that on once with `sudo mkdir -p /var/log/journal` and a restart. If you can
reach the computer over the network while it is frozen, run `sudo dmesg` there instead.
