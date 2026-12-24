# Hardware H.264 decoding on Cedarview (experimental)

Cedarview's video decoder, the MSVDX, can decode H.264 for VA-API programs such as mpv and
ffmpeg, so a netbook plays 1080p video without decoding it on its Atom. It is experimental and
off until you turn it on. It also needs Intel's decoder firmware, which we may not ship: you
get that file yourself, as [Firmware](#firmware) describes.

Nothing here is needed for the GPU driver. [devices/cedarview.md](devices/cedarview.md)
installs that first.

## What to expect

- **H.264 only**: progressive, 8-bit 4:2:0, Main and High profile, up to 1920x1088, with up to
  four reference frames (B frames included), 64 slices and about 1 MiB per picture.
  Interlaced video, long-term references, custom scaling matrices, 10-bit and every other
  codec fail with an error. They never silently decode wrong.
- **CPU-copy playback.** Frames are decoded by the MSVDX, then copied through the CPU to the
  GPU (mpv's `vaapi-copy`). Zero-copy playback exists, but it needs a patched mpv
  that isn't packaged ([video/README.md](../video/README.md)).
- **One decoder at a time.** The decoder is shared through a root service, the broker, which
  serves one desktop user and one program at a time. A second player gets an error.
- **Only where it was qualified.** The kernel side turns on for the PCI device `8086:0be2`
  with decoder revision `0x020103`, as on the Atom N2800 it was tested on. On other
  Cedarviews `dmesg` says `MSVDX is not qualified on this device` and the display keeps
  working.
- Players need `SGX_DEBUG=serial` against tearing. The `cedar-*` launchers below set it.
- The kernel interface is a private, root-only prototype, not a stable Linux API.

## Install

You need our kernel and the video package. Add [our apt repository](INSTALL.md#the-apt-repository).
Until a release carries the package, use its nightly suite,
[Nightly builds](INSTALL.md#nightly-builds). Then:

```bash
sudo apt install powervr-sgx powervr-sgx-video vainfo mpv
```

Restart into the `-sgx` kernel. It must have the decoder host built in:

```bash
grep MSVDX /boot/config-$(uname -r)
```

This must print `CONFIG_DRM_GMA500_MSVDX=y`. If it prints nothing, the kernel is older than
the host; `sudo apt upgrade` and restart.

`powervr-sgx-video` installs the VA-API driver and the broker in `/opt/cedar-msvdx`, the
`cedar-*` launchers in `/usr/bin` and the broker's systemd units. It enables nothing and
contains no firmware.

## Firmware

The decoder runs a firmware image from Intel. It is not free software and isn't in our
packages or this repository. The host loads it at the first picture, not at boot, from:

```
/lib/firmware/cedarview/msvdx_fw_mfld_DE2.0.bin
version 0x496, 32788 bytes
sha256 6d073592a1f10bc7da269f11fd8f15b6ca3e69c07d9efde4cdaa10f4af6be27b
```

This is the image we test against. The project that wrote the decoder support,
[n2800_msvdx](https://github.com/thesame/n2800_msvdx), carries it unchanged in its
[`firmware/`](https://github.com/thesame/n2800_msvdx/tree/main/firmware) folder,
with the vendor's license (`vendor-license.txt`). Read the license: it allows only unchanged
copies and restricts use. Download `msvdx_fw_mfld_DE2.0.bin` from that folder, then check it
and install it under the name above:

```bash
sha256sum msvdx_fw_mfld_DE2.0.bin
```

```bash
sudo install -D -m 644 msvdx_fw_mfld_DE2.0.bin /lib/firmware/cedarview/msvdx_fw_mfld_DE2.0.bin
```

The sum must be the one above: no other image has been tested. That project's own installer uses `/lib/firmware/cedarview-test/`. Our
kernel looks in `cedarview/`, or wherever the module parameter
`gma500_gfx.msvdx_firmware=` points, relative to `/lib/firmware`.

Without the file, the first picture fails, and `dmesg`, the player and the broker's log
all name the path above and link here.

When the initramfs is rebuilt, it may warn `Possible missing firmware
/lib/firmware/cedarview/msvdx_fw_mfld_DE2.0.bin for module gma500_gfx`. That's harmless:
the firmware is loaded later, from the root file system.

## Turn it on

1. **The kernel host**: add `gma500_gfx.msvdx=1` to the kernel command line. In
   `/etc/default/grub`, add it inside the quotes of `GRUB_CMDLINE_LINUX_DEFAULT`, for example
   `GRUB_CMDLINE_LINUX_DEFAULT="quiet gma500_gfx.msvdx=1"`, then:

   ```bash
   sudo update-grub
   ```

   Restart. The option can't be changed while the system runs.
2. **The broker**, for your user (by number, which `id -u` prints):

   ```bash
   sudo systemctl enable --now cedar-decoder@$(id -u).path
   ```

   It starts the broker once `/dev/cedar-msvdx` exists, at every boot. With the host off it
   just waits, and boot doesn't.

To turn it off, take `gma500_gfx.msvdx=1` out again, run `sudo update-grub` and restart.
`sudo systemctl disable --now cedar-decoder@$(id -u).path` stops the broker as well.

## Check it

```bash
ls -l /dev/cedar-msvdx
```

A `crw-------` device owned by root: the host is on. Then the broker:

```bash
systemctl status cedar-decoder@$(id -u).service
```

It should be `active (running)`, with a line `cedar-broker: ready uid=…`. Then VA-API:

```bash
cedar-vaapi vainfo --display drm --device /dev/dri/card0
```

The driver line reads `Experimental Cedarview MSVDX: restricted H.264 decode, DMA-BUF
export`, and the list has H.264 profiles with `VAEntrypointVLD`. `vainfo` doesn't load the firmware: a missing file shows up at the first
picture. `powervr-sgx-detect` also reports the decoding as `Installed and on.`

If `vainfo` prints `cedar-va: capability query failed`, the host is off or the broker isn't
running: check the two steps above, and `sudo dmesg | grep -i msvdx`.

## Play a video

In an X11 session:

```bash
cedar-mpv video.mp4
```

In a Wayland session, `cedar-mpv-wayland-gpu video.mp4`. Both run mpv with
`--hwdec=vaapi-copy --hwdec-software-fallback=no`, so a video the decoder can't take fails
rather than quietly decoding on the CPU. They start muted; add `--mute=no` for sound.

With your own mpv options, wrap mpv in `cedar-vaapi`, which points libva at the driver and
the broker:

```bash
cedar-vaapi mpv --hwdec=vaapi-copy --hwdec-software-fallback=no --vaapi-device=/dev/dri/card0 video.mp4
```

To decode with ffmpeg alone and measure it:

```bash
cedar-vaapi ffmpeg -hwaccel vaapi -vaapi_device /dev/dri/card0 -hwaccel_output_format vaapi -i video.mp4 -an -vf hwdownload,format=nv12 -f null -
```

## When something goes wrong

- **The player stops with `picture submission failed`**: see the next line it prints. `no
  decoder firmware` is [Firmware](#firmware). Another error, for a video the limits above
  allow, is worth a [bug report](https://github.com/The1TrueJoe/powervr_sgx/issues/new?template=bug.yml)
  with `sudo dmesg | grep cedar-msvdx` and `journalctl -u cedar-decoder@$(id -u)`.
- **Everything fails until a restart**, and `/sys/module/gma500_gfx/parameters/msvdx_quarantined`
  reads `Y`: the host couldn't prove the decoder stopped safely, so it keeps its memory and
  refuses work until the next boot. Restart.
- **No `/dev/cedar-msvdx`**: check `cat /proc/cmdline` for `gma500_gfx.msvdx=1`, and `dmesg`
  for `not qualified`.

How it works, and its limits in detail: [MSVDX.md](MSVDX.md) and
[MSVDX-USERSPACE.md](MSVDX-USERSPACE.md). Clover Trail's decoder has its own page,
[MSVDX-CLOVERTRAIL.md](MSVDX-CLOVERTRAIL.md).
