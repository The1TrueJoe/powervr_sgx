<!-- SPDX-License-Identifier: MIT -->
# NV12 DMA-BUF channel metadata in mpv

Two patches, both presentation only, both for mpv 0.40 on GL 2.1/GLES 2.
Either fixes the same symptom — GR88 chroma read as luminance-alpha, so V comes
from constant alpha and the picture goes orange/magenta — and they do not
conflict: with `0001` applied, `0002`'s condition is false and it does nothing.

- `0001-vo_gpu-use-RG-channel-semantics-for-GR-dma-buf-imports.patch` is the
  general fix (Cedarview stack, upstream candidate): imported textures get
  their own format metadata and GR88/GR1616 imports stop being luminance-alpha.
- `0002-vo_gpu-la8-swizzle-for-GR88-imports.patch` is the Clover Trail stack's
  fix, validated bit-exact on the ElitePad 900: keep the metadata, and put
  green into alpha with `GL_TEXTURE_SWIZZLE_A` when the plane is still imported
  as `la8`. It needs a swizzle extension (core in GLES 3). Kept for builds that
  do not carry `0001`.

mpv 0.40 chooses luminance/alpha upload formats on GL2/GLES2. Its EGL
DMA-BUF importer reused that metadata for GR88 imports, causing the renderer
to read chroma from `.ra` instead of `.rg`. V then came from constant alpha,
producing a strong red cast. This patch gives imported textures their own
format metadata and corrects GR88/GR1616 channel semantics. CPU uploads keep
their luminance/alpha handling. No driver-specific test is involved.

The intended upstream is mpv. This compatibility patch is independent of the
kernel/VA decoder and SGX read-only import changes. It fixes presentation;
it cannot make an unsupported buffer import succeed.

Build on a matching Debian 13 host/container with Meson, Ninja, pkg-config,
FFmpeg development libraries, libass-dev, libplacebo-dev, libva-dev,
libegl-dev, libgles-dev, libdrm-dev, libdisplay-info-dev, libwayland-dev,
wayland-protocols, libxkbcommon-dev and the desired audio backend development
package (for example libasound2-dev):

```sh
tools/build-mpv-nv12.sh
sudo tools/build-mpv-nv12.sh --install
```

The archive is pinned by SHA256; source and output stay under ignored build/.
Installation adds only `/opt/cedar-mpv/bin/mpv`. The system mpv is preserved.
For cross compilation, `CEDAR_MPV_MESON_ARGS` accepts a Meson cross file and
feature settings. Keep target headers/libraries and native build tools distinct.

Hardware validation on Cedarview SGX545: native Wayland GLES2 compositor
captures of a fixed H.264 frame differ substantially with unpatched mpv.
With this patch, direct VA import and VA copy match every RGB component, and
the direct path reports zero decoder CPU downloads. Reproduce with
`tools/test-player-colors.py`; its screen capture avoids mpv's software
screenshot fallback. Run long playback checks separately.
