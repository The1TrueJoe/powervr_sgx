# Installing the open PowerVR SGX driver on Debian

This guide installs the open graphics driver for PowerVR SGX GPUs on Debian 13 ("trixie").
The supported chips are the SGX545 of:

- **Intel Cedarview** computers: Atom N2600, N2800, D2500, D2550 and D2700, with "Intel GMA
  3600" or "GMA 3650" graphics. Many 2012-era netbooks and small desktop boards.
- **Intel Atom CE5300 / CE5310** boards.
- **Intel Clover Trail** tablets (Atom Z2760), which need a kernel of their own.

The SGX530 in TI's OMAP3630 and DM3730 is experimental ([its page](devices/omap3.md)), and
other SGX cores are in bring-up. [Which chip do I have?](CHIPS.md) lists every chip, with a
page for each family.

Everything here is open source. No Intel or Imagination software is installed.

## Quick start

1. **Find out what you have.** The detection tool names the chip, says whether this driver
   supports it, and prints what to install. It only reads, and needs no root:

   ```bash
   curl -fsSL https://raw.githubusercontent.com/The1TrueJoe/powervr_sgx/main/tools/detect/powervr-sgx-detect | python3
   ```

   (Install `curl` first with `sudo apt install curl` if it is missing.)
2. **Add the apt repository**, as [The apt repository](#the-apt-repository) below shows.
3. **Install the driver:**

   ```bash
   sudo apt install powervr-sgx
   ```

   On a CE5300 board or a Clover Trail tablet, name the DKMS package on the same line,
   so apt builds the driver for your own kernel instead of installing ours:
   `sudo apt install powervr-sgx-dkms powervr-sgx`. See your device's page first:
   [CE5300](devices/ce5300.md), [Clover Trail](devices/clovertrail.md).
4. **Restart**, then run the detection tool again (`powervr-sgx-detect` is installed now).
   It says "All set" when the driver drives the GPU.

## What you install

`powervr-sgx` is a metapackage: it installs the pieces your machine needs, and each can be
removed again.

| Piece | Package | What it is |
|---|---|---|
| Kernel | `linux-image-7.3.3-sgx` (Cedarview) or `powervr-sgx-dkms` (others) | The GPU driver, `powervr_sgx`. Our kernel installs next to Debian's, which stays in the boot menu. The DKMS package builds the driver for kernels that don't need ours. |
| Firmware | `powervr-sgx-firmware` | The open microkernel every SGX core runs, and `powervr-sgx-detect`. |
| Mesa | `mesa-sgx` | Mesa with the `sgx` driver (OpenGL, OpenGL ES, EGL, GBM) in `/opt/sgx`. Debian's Mesa stays: programs use ours where the GPU driver is loaded, and Debian's everywhere else. |

On Cedarview, `powervr-sgx-video` adds experimental hardware H.264 decoding. The metapackage
only suggests it, as it needs firmware you get yourself: [VIDEO.md](VIDEO.md).

You need Debian 13 already installed, an internet connection, and a user that can run
`sudo`.

## The apt repository

The packages come from our apt repository, and `apt upgrade` then keeps them up to date.
Add the repository's signing key (if `curl` is missing, install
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

Then update apt's package lists and install:

```bash
sudo apt update
```

```bash
sudo apt install powervr-sgx
```

Restart, and go on with "Check it" below. To remove the repository again, delete
`/etc/apt/sources.list.d/powervr-sgx.sources` and `/usr/share/keyrings/powervr-sgx.gpg`.

### Nightly builds

The same repository has a second suite, `trixie-nightly`: every package built from the
`dev` branch, at most once a day and only when `dev` has changed. They are builds of work in progress, not checked the way a release is, for trying fixes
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

## Check it

After the restart, `powervr-sgx-detect` checks everything below at once. By hand:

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
instead. On Cedarview, `ls /sys/bus/auxiliary/devices/` should also list `gma500_gfx.sgx.`
followed by a number: the kernel has the change that hands the GPU over.

If it says `no microkernel`, the firmware isn't installed. If it says `is not one this
driver knows`, please report the two numbers on that line to us.

Then Mesa:

```bash
sudo apt install mesa-utils
glxinfo -B | grep -E 'renderer|version'
```

The renderer line should name the **SGX**. If it says `llvmpipe`, Debian's software Mesa is
in use: run `powervr-sgx-detect`, and check that `/dev/dri` has a `renderD` node from
`powervr_sgx` (`ls -l /sys/class/drm/renderD*/device/driver`).

## 32-bit games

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
**SGX**. Steam's runtime picks up the system's Mesa. This hasn't been tested with every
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
3. Add our apt repository as in "The apt repository" above and install the driver the
   same way. On a 32-bit system apt picks the i386 packages:

   ```bash
   sudo apt install powervr-sgx
   ```

4. Restart, and do the checks in "Check it". Mesa is in `/opt/sgx/lib/i386-linux-gnu`.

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

Then restart right away, so the new kernel runs with the new Mesa. apt moves all the
packages together, and the 32-bit `mesa-sgx:i386` with them.

From 0.3.x to 0.4.0, the firmware package is renamed: `sgx545-firmware` becomes
`powervr-sgx-firmware`, which carries every core's firmware. `apt upgrade` makes the
move by itself. Afterwards `sgx545-firmware` is an empty transitional package, which
`sudo apt autoremove` can take away. To have apt track the right pieces from then on,
install the metapackage once: `sudo apt install powervr-sgx`.

**From packages you downloaded from GitHub Actions** (test builds, not a release): their
version numbers, such as `26.2.5+sgx20261112.694a777` or `7.3.3-sgx1`, sort above the
releases, so `apt upgrade` keeps them. Check what you have:

```bash
dpkg -l 'linux-image-7.3.3-sgx' '*sgx*-firmware' 'mesa-sgx*' | grep '^ii'
```

Replace them with the release, naming its version (0.4.0 here). Add `mesa-sgx:i386=…` if
you have the 32-bit package; leave it out otherwise:

```bash
sudo apt update && sudo apt install --allow-downgrades linux-image-7.3.3-sgx=7.3.3-sgx0.4.0 powervr-sgx-firmware=0.4.0 mesa-sgx:amd64=26.2.5+sgx0.4.0 mesa-sgx:i386=26.2.5+sgx0.4.0
```

Then restart. Test builds from 0.2.0 on number themselves below the next release, so this
is needed only once.

## Removing it again

`sudo apt remove powervr-sgx` removes only the metapackage. Remove the pieces themselves:

- **Mesa:** `sudo apt remove mesa-sgx`. Programs use Debian's Mesa only. The 32-bit one is
  `sudo apt remove mesa-sgx:i386`.
- **The firmware:** `sudo apt remove powervr-sgx-firmware`. On its own, it does nothing.
- **Our kernel (Cedarview):** pick Debian's kernel under "Advanced options" in the boot menu
  (on a 32-bit system, Debian 12's). To uninstall ours, run
  `sudo apt remove linux-image-7.3.3-sgx`.
- **DKMS:** `sudo apt remove powervr-sgx-dkms` removes the driver from every kernel. If you
  blocked `pvrsrvkm` and want it back, delete `/etc/modprobe.d/sgx-no-pvrsrvkm.conf`.

## Advanced: the pieces one by one

`powervr-sgx` is only a convenience. Each piece installs on its own, from the repository by
name or from a release's files.

### Without the repository

Download the newest release's `.deb` files and `SHA256SUMS` from the
[Releases page](https://github.com/The1TrueJoe/powervr_sgx/releases), put them in one
folder and check them there:

```bash
sha256sum -c SHA256SUMS
```

Every line must end in `OK`. Then install each file with `sudo apt install ./FILE.deb`,
as below.

### The kernel, Cedarview

On Cedarview the driver needs a `gma500` that hands the GPU over, which no distribution
kernel has. Two ways to get it ([KERNELS.md](KERNELS.md) has the details):

- **Debian's own kernel, with DKMS** (Linux 6.8 or newer, with its headers package):
  `sudo apt install powervr-sgx-cedarview-dkms` builds our `gma500_gfx` and `powervr_sgx`
  together for every installed kernel. If the build fails for a kernel, Debian's gma500 stays
  in place: the display works, without the GPU. On kernels before 7.0 our gma500 has no
  text console (graphical sessions are unaffected).
- **Our kernel** (Linux 7.3.3), Debian's own kernel configuration with that change built in:

```bash
sudo apt install linux-image-7.3.3-sgx
```

From a release, take `linux-image-7.3.3-sgx_7.3.3-sgx….deb` (the headers package next to
it is only needed to build other kernel modules). Restart: the new kernel is the default
in the boot menu, and Debian's stays under "Advanced options".

### If the screen is black after the install

Boot to recovery mode, a text console or ssh, remove the package, and restart. Debian's own
`gma500` loads again:

```bash
sudo apt remove powervr-sgx-cedarview-dkms   # or: sudo dkms remove powervr_sgx --all
sudo reboot
```

Without a console, press `e` on the GRUB entry and add `modprobe.blacklist=gma500_gfx` to the
`linux` line, for that one boot.

Cedarview with the DKMS package has had no hardware test yet: if you try it, run the test
kit's check (issue #5) and report what it prints.

### The kernel, other machines: DKMS

`powervr-sgx-dkms` holds the driver's source. DKMS builds it for every installed kernel
that is Linux 6.8 or newer and has the four helpers the driver uses, now and for kernels
installed later with their headers. It leaves alone kernels that already carry the driver,
such as ours. The kernels it is tested on:

<!-- kernels.json:table -->
| Kernel | Longterm until | `powervr-sgx-dkms` | Note |
|---|---|---|---|
| 7.3 | Oct 2028 | Yes | Debian trixie-backports; our `linux-image-7.3.3-sgx` has the driver built in and needs no DKMS |
| 6.18 | Dec 2028 | Yes |  |
| 6.12 | Dec 2028 | Yes | Debian 13's own kernel |
| 6.6 | Dec 2027 | No | Too old: no `drm_gpuvm` helpers, a kthread scheduler |
| 6.1 | Dec 2027 | No | Too old: no `drm_gpuvm` or `drm_exec`; Debian 12's own kernel |

Any kernel from 6.8 on works, longterm or not (Ubuntu 24.04's 6.8 too), if it has the four helpers below.
<!-- /kernels.json:table -->

Check the running kernel:

```bash
uname -r
grep -E 'DRM_(GPUVM|EXEC|SCHED|GEM_SHMEM_HELPER)=' /boot/config-$(uname -r)
```

All four must show `=y` or `=m`, as they do in Debian's and Ubuntu's kernels. Debian 13's
own kernel works, and so does trixie-backports' newer one. Debian 13 has no i386 kernel at
all; on i386, build Linux 6.8 or newer yourself
([devices/clovertrail.md](devices/clovertrail.md)) and install its headers. With the
kernel's headers installed:

```bash
sudo apt install powervr-sgx-dkms
```

`dkms status` shows what it built. From a copy of this repository instead, without the
package:

```bash
sudo apt install dkms build-essential linux-headers-$(uname -r)
sudo drm/dkms/mkdkms.sh 0.4
sudo dkms add powervr_sgx/0.4 && sudo dkms install powervr_sgx/0.4
```

If the old vendor driver `pvrsrvkm` is installed, block it so it doesn't take the GPU:

```bash
echo 'blacklist pvrsrvkm' | sudo tee /etc/modprobe.d/sgx-no-pvrsrvkm.conf
```

### The firmware

```bash
sudo apt install powervr-sgx-firmware
```

It puts every core's microkernel in `/lib/firmware/powervr_sgx/`, such as `sgx545.usse`,
with the old names (`sgx545_ukernel.bin`) as links for older kernels, and installs
`powervr-sgx-detect`. Restart, or load the driver now with `sudo modprobe powervr_sgx`.

### Mesa

```bash
sudo apt install mesa-sgx
```

It installs into `/opt/sgx` beside Debian's Mesa, which it leaves alone. A settings file
tells EGL programs to try ours first, another tells the X server to name ours first to GLX
programs, and a few links in `/usr/lib` lead into `/opt/sgx`. Without the GPU driver
(`powervr_sgx`) ours steps aside and programs use Debian's Mesa (`llvmpipe`). Where the
GPU is, your login also points EGL at ours alone (`__EGL_VENDOR_LIBRARY_FILENAMES`), so
programs start without loading Debian's Mesa too; a value you set yourself is kept. Log
out and back in, or restart.

## Embedded images: Buildroot

For a [Buildroot](https://buildroot.org) image instead of Debian, `buildroot/` in this
repository is an external tree (`BR2_EXTERNAL`) with the whole stack: the kernel driver
as a Linux kernel extension, the microkernel built for the cores you choose, and the
`sgx` driver applied to Buildroot's own Mesa. An image for one board builds only its own
GPU core. Add powervr_sgx to your tree (a git submodule pinned to a release works well),
point `BR2_EXTERNAL` at its `buildroot/`, and add a fragment such as
`buildroot/fragments/ce5300.config` to your defconfig.
[buildroot/README.md](../buildroot/README.md) has the options, the fragments and how to
pin a release.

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
