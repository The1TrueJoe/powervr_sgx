# A Vulkan 1.0 driver for the SGX cores, starting on the SGX544

**Status: vkcube runs on the SGX544 (the F9X tablet's SGX544MP2, on its panel and under
Weston).** `sgxv` is a non-conformant Vulkan 1.0 driver in `mesa/src/sgx/vulkan`. It is built
only with `-Dvulkan-drivers=sgx` (Mesa patch 0029). It is written for the SGX family, and so
far it draws only on the SGX544: on the SGX545 and the SGX530 it enumerates no device. What
the hardware can't do for Vulkan, and what the driver does instead, is in the next section.
This page also holds the plan and the record of what is done. The GTK 4 section below lists
what GTK's Vulkan renderer needs and what is still missing.

## What the hardware can't do, and what the driver does instead

Vulkan 1.0 asks for more than this GLES2-class core has, so a conformant driver is out of
reach. The driver reports only what it runs: API 1.0, every optional feature false
(`robustBufferAccess` included) and the limits the core has, which are below Vulkan's
minimums in places.

| What Vulkan asks | The SGX544 | In this driver |
|---|---|---|
| A compute queue and compute shaders | no compute unit; the one pixel-only path is the transfer | no compute queue or pipelines |
| Geometry and tessellation shaders | no path in hardware | not reported |
| `maxColorAttachments` at least 4, formats wider than 32 bits | one 32-bit output a pixel a pass | one color attachment, 8-bit formats only |
| Precise occlusion queries, storage images and buffers | no atomics or counters | not reported; query pools are entry points for the WSI only |
| `robustBufferAccess` | the MMU faults on an unmapped page instead of discarding | false |
| 16 vertex attributes, 4096-texel images | 8 vertex DMAs a draw, 2048-pixel render targets | the core's numbers: 4 attributes (more fit when they merge into one DMA), 2048 |
| An instance index | none known in the SGX544's vertex PDS, and no shift | instanced draws as batches of 16-bit indices, each DMA ANDing out its field (below) |
| Flat varyings | no flat iteration form known | a flat float iterated as a plain one (exact when the vertices agree, as GSK's per-instance values do); a flat integer as two exact 16-bit rows |
| More than 8 varying sets | a pixel task iterates 8 | varyings packed into shared sets; a program that still needs more is refused |
| Clears of part of an attachment | a clear is the render's background | a draw of the clear color over the rectangle (`sgxv_meta.c`) |
| Copies, fills, blits | no 2D unit driven | copies and fills on the CPU in submit order; no blit formats reported |
| Blending | no fixed-function blend | the pixel program's blend epilogue, as the GL driver's |
| Sampled sRGB images | no sRGB decode in the sampler | kept decoded as half floats, unless `MUTABLE_FORMAT` (then decoded in the program) |

The rest that isn't run yet is refused where it is recorded, with the reason in the log (the
"Not yet run" section at the end).

## The milestones

| | Milestone | State | PC check (the emulator, every pixel checked) |
|---|---|---|---|
| a | Instance and physical device enumerate; a device and its queue | **done**, on the PC and the tablet | `sgxv_props` (meson, suite `sgx`); `sgx_vk544 enum`, `vulkaninfo` |
| b | Memory, buffers, images; a clear through a render pass; a copy to a buffer | **done**, right on the tablet | `sgx_vk544 clear` |
| c | One triangle: SPIR-V to NIR to USSE2, a vertex buffer, a graphics pipeline | **done**, right on the tablet | `tri`, `vary`, `cull` |
| 1 | Uniform buffers, descriptor sets, push constants | **done** (PC) | `ubo` |
| 2 | Depth: attachment, test and write, clears | **done** (PC) | `depth` |
| 3 | Sampled images: upload by copy or in place, samplers, combined image samplers | **done** (PC) | `tex` (optimal tiling, copied in), `texlinear` (linear, written in place) |
| 4 | Index buffers, several draws a render pass, dynamic viewport and scissor | **done** (PC) | `tex` (indexed), `depth` (two draws) |
| 5 | WSI: VK_KHR_display and Wayland through Mesa's common WSI; Khronos vkcube | **done**: vkcube draws its textured, depth-tested cube under Weston (headless) on the emulator, and on the tablet's panel and under Weston | `swapchain`; vkcube (tools/vk/build-vkcube.sh) |
| 6 | What GTK 4's Vulkan renderer needs (below) | **partly**: blending, instancing, integers, partial clears; 12 of GSK's 17 programs | `blend`, `instance`, `instint`, `clears`, `pipelines` |

Milestones 1 to 6 were checked on the PC first. On the PC, every case runs over the fake GPU
with the emulator behind it (`libfakegpu-emu.so`, `make -C tools/sgxemu fakegpu`), and the
case checks every pixel:

```sh
SGXEMU_QUIET=1 LD_PRELOAD=libfakegpu-emu.so SGXV_ICD=BUILD/src/sgx/vulkan/libvulkan_sgx.so \
  sgx_vk544 CASE
# swapchain: the fake GPU exports no dma-bufs, so the WSI's CPU copy
MESA_VK_WSI_DEBUG=sw SGXEMU_QUIET=1 LD_PRELOAD=libfakegpu-emu.so \
  SGXV_ICD=BUILD/src/sgx/vulkan/libvulkan_sgx.so sgx_vk544 swapchain
# vkcube under Weston (headless, pixman: no dma-bufs, so the WSI's CPU copy)
MESA_VK_WSI_DEBUG=sw SGXV_FRAME_DUMP=/tmp/cube LD_PRELOAD=libfakegpu-emu.so \
  VK_DRIVER_FILES=BUILD/src/sgx/vulkan/sgx_devenv_icd.x86_64.json vkcube --wsi wayland --c 30
```

`SGXV_FRAME_DUMP=prefix` writes presented frames as `prefix-NNNN.ppm`: every
`SGXV_FRAME_DUMP_EVERY`th one (60 by default), at most `SGXV_FRAME_DUMP_MAX` of them (8).

## Presenting on the panel: even pacing by default

A FIFO swapchain on a display (VK_KHR_display) is paced by default (`sgxv_wsi.c`). Each frame
is held for the same number of vblanks, N, so a frame that takes a little more than one vblank
shows for two vblanks every time, not for one and then three. The present waits only for the
vblank its frame is due at, which is the last hand-over plus N. It does not wait for its own
render. The WSI's page flip waits for the render, so the render has until the vblank the frame
is shown at, and the application records the next frame while this one's 3D runs. N starts
at 1. It steps up when a present comes after the vblank it was due at, or when most of the last
few frames came a vblank late. It steps down after a run of frames whose CPU time and GPU time
together fit one vblank less with a margin to spare. A frame's GPU time is read from its render
fence's signal time, through a sync file exported at the present and read at the next one, so
nothing blocks on it. A swapchain's end logs a line `sgxv: pacing ...`: how often each N was
held, the presents that were late, and the average GPU time a frame.

`SGXV_PACE` overrides it: unset or `auto` (the default), `0` for none (the WSI's FIFO as it is),
or `1` to `4` to hold every frame for that many vblanks. Presents of several swapchains at once
are not paced. On the tablet's panel (59.70 Hz), vkcube held 2 vblanks for 293 of 298
frames, an even 29.9 FPS with 25.6 ms of GPU time a frame.

## Switches

- `SGXV_DEBUG`, comma-separated: `nir` (the NIR given to the compiler), `fprint` (the winsys's
  one line a job), `nosubmit` (build every frame, never kick it), `cmd` (each command a submit
  replays), `sync` (every submit waits for its renders), `frametime` and `hosttime` (where a
  frame's host time went), `stamp` (a clear's red is the frame's number, for a scanout grab),
  `nodraw` (renders clear and store only), `nosrgbhalf` (sampled sRGB images kept as bytes and
  decoded in the program).
- `SGXV_DUMP_CODE=prefix`: each compiled program's words.
- `SGXV_FRAME_DUMP=prefix`, with `SGXV_FRAME_DUMP_EVERY`, `_MAX`, `_FIRST`, `_STEP`, `_AT` and
  `_RECT`: presented frames saved as PPM files (above).
- `SGXV_PACE`: a display swapchain's pacing (above).
- `SGXV_DISPLAY`: the connector VK_KHR_display lists first (for example `eDP-1`).

## The layout

The driver is Mesa's usual Vulkan shape, on the common runtime:

| File | What it holds |
|---|---|
| `sgxv_device.c` | instance (`vk_instance`), physical devices found through `try_create_for_drm`, device, queue, memory, buffers, images and views |
| `sgxv_props.c` | `VkPhysicalDeviceProperties`, limits and features, all from the core table |
| `sgxv_formats.c` | the formats it renders to and fetches vertices from |
| `sgxv_path.c` | the per-core hooks (below) |
| `sgxv_pipeline.c` | graphics pipelines: SPIR-V to NIR, the compiler, the core's program finish |
| `sgxv_cmd.c` | command buffers recorded as a list, replayed into the winsys at submit; draws, instanced batches, clears of part of an attachment |
| `sgxv_descriptor.c` | descriptor set layouts, pools and sets, samplers |
| `sgxv_image.c` | image layouts (rows for attachments, the texture layouts for sampled images, ZLS for depth), views and their texture words |
| `sgxv_meta.c` | the driver's own pipelines (the clear) |
| `sgxv_wsi.c` | the common WSI: VK_KHR_display on the KMS node, Wayland, presented-frame saving |
| `tests/sgxv_props_test.c` | the properties of each core in the table, and the refusals |

It uses `vk_instance`, `vk_physical_device`, `vk_device`, `vk_queue`, `vk_command_buffer`,
the common render-pass emulation (`vkCmdBeginRenderPass` becomes `vkCmdBeginRendering`),
the common dynamic state, `vk_sync` over DRM syncobjs, and the common entry points for the
"2" forms of the 1.0 calls. Fences are binary syncobjs; a submit waits for its renders on
the CPU and signals them there.

It shares with the gallium driver:

- **The winsys** (`src/gallium/winsys/sgx/drm`, `sgxws.h`): the device, BOs, VM, the render
  context, render targets, frames (`sgxws_begin`, `sgxws_clear`, `sgxws_draw`,
  `sgxws_flush`), code upload (`sgxws_upload_usse2`). The winsys builds the TA and 3D
  jobs, the PDS programs, the region arrays and the control streams, so the Vulkan driver
  writes no hardware words of its own yet.
- **The compiler** (`src/sgx/compiler`): `sgx_compile` through its existing API, with the
  same backend switch gallium uses (`usse2` for a USSE2 core, `sgx530` for a host-tiled
  one), and `sgx_assign_varyings` for the fragment program's layout.
- **The core table** (`src/sgx/common/sgx_core.c`): every limit and difference.
- **The SGX544 texture words** (`sgx_tex544.c`, compiled into the driver as a source
  file): a render that loads its attachment samples it with them.

The winsys gained two things for it, both unused by the gallium driver: a vertex stream
may AND its index with a mask first (`sgx544_vertex_stream.index_mask`, for instancing), and
one fetch may carry several attributes, up to the DMA's 16 dwords. Both are in the SGX544's
own frame code (`sgx_frame544*.c`), and the gallium driver's SGX544 draws never ask for either,
so its programs and draws are unchanged.

## How the GL pieces map onto Vulkan

| Vulkan | What runs it | New in the Vulkan driver |
|---|---|---|
| `vkCreateGraphicsPipelines` | `vk_pipeline_shader_stage_to_nir`, then `sgx_compile` | naming every input and output by location (the compiler's layout matches by name), Vulkan's depth range turned into GL's (`z = 2z - w`), the finish into an `sgxws_prog` (gallium's `usse2_finish`, sgx_program.c, is static, so its rules are restated in `sgxv_path.c` for the cases the driver takes) |
| a render pass | `sgxws_begin` on the attachment, `sgxws_clear` for a clear load op, the background load otherwise | the render-target cache per size |
| `vkCmdDraw`, `vkCmdDrawIndexed` | `sgxws_draw`, a DMA for each run of attributes | the draw's state from the pipeline and the dynamic state; an instanced draw as index batches (below) |
| `vkCmdClearAttachments` | `sgxws_draw` of the clear pipeline (`sgxv_meta.c`) | the rectangle as the draw's clip |
| the end of a render pass | `sgxws_flush`, waited | |
| copies, fills | the CPU, at their place in the list | |
| `vkQueueSubmit` | the replay of each command buffer under the device lock | the CPU waits and signals |

Orientation: Vulkan's framebuffer row 0 is the first row in memory, as a GL framebuffer
object's is, so the viewport is gallium's for an FBO. The winsys's `front_ccw` is in the same
window, so Vulkan's front face maps straight onto it: measured by the `cull` case on the
tablet, after a first guess the other way round drew the culled face.

## The cores

Every core difference comes from `struct sgx_core` and from the kernel's device query,
never from SGX544 constants. `sgxv_path.c` picks one `struct sgxv_path` a core:

- `usse2`: the compiler's USSE2 backend, the SGX544's TA/3D frames, `SGXWS_544_FETCHES_MAX`
  vertex DMAs, and the SGX544 texture words. Taken for a USSE2 core.
- `usse1`: the USSE backend. Taken for the SGX545 (and the SGX535). Refused for now.
- `host_tiled`: the SGX530's host-tiled frames. Refused for now.

A refused path makes `try_create_for_drm` return `VK_ERROR_INCOMPATIBLE_DRIVER` with a
warning that says what is missing, so no device is enumerated that can't draw. The test
`sgxv_props` checks that each core in the table gets its path and its properties.

### SGX544 (USSE2), MP1 to MP3

The core this driver runs on. The SGX544 comes with one, two or three cores: the OMAP4470
(MP1), the Allwinner A31 (MP2, the F9X tablet) and the Exynos 5410 (MP3). The Vulkan driver
never splits tiles between cores or sizes a per-core structure itself; the winsys does,
for the TA's region arrays (`sgx_frame544.c` `sgx544_region_cores`, and the frame's
region-array size in `sgx_frame544_rec.c`). The count is the kernel's: `identify()`
(`drm/powervr_sgx/pvrsgx_device.c`) reads the master's core-ID register into
`sdev->num_cores`, `drm_powervr_sgx_dev_query_gpu_info.num_cores` reports it (0 from an older
kernel, which predates the field), `sgxws_device_info.num_cores` carries it, and
`sgx544_dev_cores()` (`sgx_frame544.c`) gives the region arrays that count, or
`SGX544_TA_CORES_DEFAULT`, 2, for an older kernel. `SGX544_CORES` still overrides it
downward, per frame. The Vulkan driver would
then read it from `sgxws_dev_info` if it ever needs it (it does not today).

### SGX543, SGX554 (USSE2)

The same path as the SGX544 once each has a core-table entry: its limits come from there.
Whether their TA region arrays and the SGX544 transfer extension are the same is a
hardware question for each.

### SGX545 and SGX535 (USSE)

The `usse1` path. What it needs to come up, which is the most of any core:

1. A finish of a USSE program into an `sgxws_prog`: gallium's is `sgx_program.c`, which
   does far more than the SGX544's (constants in SA registers, the secondary PDS programs,
   the USSE1 iteration words). The way forward is to move the program finish out of the
   gallium driver into a function both drivers call, then point `path_usse1.finish_shader`
   at it.
2. Uniforms: the SGX545 loads constants from memory into SA through the secondary, which
   the SGX544 path doesn't use (its programs are made for the values).
3. The SGX545's own frames (`sgx_frame.c`) through the same `sgxws_draw`, which the winsys
   already does for gallium.
4. Its limits are already in the core table.

The hook is `path_usse1` in `sgxv_path.c`.

### SGX530 (host-tiled)

The `host_tiled` path. The SGX530 has no TA in this stack: the CPU bins the geometry
(`sgxws_ht_tri_prog`). It needs the binning of a Vulkan draw on the CPU, as the gallium
driver's host-tiled draw does, and the compiler's `sgx530` form (already selected by the
path). The hook is `path_host_tiled` in `sgxv_path.c`.

## What is reported

Everything comes from the core table and the kernel's render-target size. Nothing is
reported that the driver doesn't run:

- API 1.0, `VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU`, device name "PowerVR SGX544".
- Framebuffer, viewport and `maxImageDimension2D`: the smaller of the kernel's and the core's
  render-target size (2048 on the SGX544). One color attachment, one sample.
- Vertex attributes: `min(vs_inputs, vertex DMAs / 2)`, which is 4 on the SGX544. This is
  below Vulkan's 16. The real limit is checked when a pipeline is made. An attribute the
  program doesn't read is not fetched. Attributes next to each other in a binding and in the
  registers become one DMA of up to 8 dwords, and the defaults (0, 0, 0, 1) take a DMA only
  when the program reads past the format's components. So GSK's pipelines of 2 to 12
  attributes fit the core's 8 streams. A pipeline that needs more streams is refused when it
  is made.
- Fragment inputs: `fs_inputs` x 4 components.
- Descriptors: 4 sets, 12 uniform buffers, 8 combined image samplers, 128 bytes of push
  constants. No storage buffers or images, compute, clip distances, 3D or cube images,
  texel buffers or timestamps.
- Every feature is false, `robustBufferAccess` included: the driver is not conformant.
- One heap with one memory type: device-local, host-visible and coherent.
- Formats: `B8G8R8A8` and `R8G8B8A8` UNORM as color attachments with blending, and both with
  SRGB as sampled images (the SRGB ones only sampled, decoded in the shader), and transfer
  sources and destinations. `D16_UNORM`, `X8_D24_UNORM_PACK32`
  and `D32_SFLOAT` as depth attachments. `R32` to `R32G32B32A32` in `SFLOAT`, `UINT` and
  `SINT` as vertex buffers. No `BLIT_SRC`/`BLIT_DST`, so GTK never calls `vkCmdBlitImage`
  and makes no mipmaps.
- Device extensions: `VK_KHR_swapchain`, `VK_KHR_incremental_present`,
  `VK_EXT_swapchain_maintenance1`, the external memory, fence and semaphore fd extensions,
  `VK_EXT_external_memory_dma_buf`, `VK_KHR_dedicated_allocation`, `VK_KHR_bind_memory2` and
  `VK_KHR_get_memory_requirements2`. The instance has `VK_KHR_display` and
  `VK_KHR_wayland_surface`.

Compile options are the gallium driver's USSE2 defaults (`usse2_compile_options`), with
`native_integers` and `int_uniform_words` on and without spilling. SPIR-V's integers run in
the integer units.

## How a draw becomes the SGX544's

- **Uniforms.** The SGX544's programs read uniforms as immediates. A pipeline keeps a
  variant for each set of values (`struct sgxv_key`: push constants, the uniform buffers'
  addresses, texture words, the blend). It is made at the first draw that needs it.
- **Blending.** The pixel program's blend epilogue (`sgx2_blend`, as gallium's), with the
  pass type translucent. Dual-source factors, advanced ops, and blending with a partial
  write mask are refused.
- **Instancing** (GSK draws everything this way). There is no instance index known on the
  SGX544's PDS (the SGX545's documents have one), and no shift. A draw of n instances is
  therefore batches of 16-bit indices made by the driver: the vertex number and the
  instance number, each in its own field. Each vertex DMA ANDs the index with its field (the
  PDS's LOGIC AND, the form the pixel-event program uses on the hardware), and its stride
  is the attribute's stride over the field's shift. `gl_VertexIndex` comes from a table of
  `j >> shift`. A single instance needs no batch: a per-instance attribute is fetched with
  stride 0 from `firstInstance`. Instanced indexed draws are refused.
- **Flat varyings.** No flat iteration form is known on the SGX544, so a flat float varying
  is iterated as a plain one. That is exact when every vertex of the primitive has the
  value, as GSK's per-instance values do. A flat integer varying is split into two 16-bit
  rows (two sets).
- **Clears of part of an attachment** (`vkCmdClearAttachments`, or a render whose area is
  less than the target) are a draw of the clear color over the rectangle. The draw uses the
  driver's own pipeline (`sgxv_meta.c`, NIR programs), as gallium's scissored clears do. A
  depth clear of part of the attachment is refused.
- **Varyings past 8 sets** are packed again with smaller varyings sharing sets (gallium's
  USSE2 packing). A layout that already fits is left as it is.

## GTK 4 (4.18.6) and what it needs

From GTK's source (`gdk/gdkvulkancontext.c`, `gsk/gpu/gskvulkan*.c`, `gsk/gpu/shaders`):

- **Version and device.** The instance asks for API 1.3 and the device works at 1.0. GTK
  needs a graphics queue that can present and `VK_KHR_swapchain`. YCbCr conversion is
  optional (`VkPhysicalDeviceVulkan11Features.samplerYcbcrConversion` only when it is
  there). GTK sets `VK_EXT_swapchain_maintenance1` and `VK_KHR_incremental_present` when
  they are present. dma-buf import needs `VK_EXT_image_drm_format_modifier`, which we don't
  have, so GTK imports no dma-bufs (it only loses the zero-copy path for video and other
  processes' buffers). Instance extensions: `VK_KHR_surface`, the Wayland surface, and
  `VK_KHR_get_physical_device_properties2`.
- **Descriptors.** Combined image samplers only: two set layouts of one fragment sampler each.
  128 bytes of push constants for vertex and fragment (`GskGpuGlobalsInstance`: a mat4, a
  rounded rectangle and a scale). Three specialization constants. A pipeline cache. GTK 4.14,
  which is the PC's, also needs storage buffers, so it is no guide to 4.18.
- **Vertex input.** All attributes are per-instance in one binding, in `R32_SFLOAT` to
  `R32G32B32A32_SFLOAT`, `R32_SINT`, `R32_UINT` and `R32G32_UINT` (mat3x4 and mat4 use
  consecutive locations). The corner comes from `offsets[gl_VertexIndex]`, 6 vertices an
  instance, through `vkCmdDraw(6, n, 0, first)`.
- **State.** Triangle lists, no depth, no culling, dynamic viewport and scissor. Blends:
  none; OVER (ONE / ONE_MINUS_SRC_ALPHA); ADD (ONE / ONE); CLEAR (ZERO / ONE_MINUS_SRC_ALPHA).
- **Commands.** `vkCmdBeginRenderPass` whose area is the damage, `vkCmdClearAttachments`,
  `vkCmdCopyBufferToImage`, `vkCmdCopyImageToBuffer`, barriers, `vkCmdPushConstants`,
  `vkCmdDraw`. `vkCmdBlitImage` is only used for formats with blit features (none here).
- **Formats.** Uploads fall back to `R8G8B8A8_UNORM` when a format is missing. Sampling
  needs `SAMPLED_IMAGE` and `SAMPLED_IMAGE_FILTER_LINEAR`, and rendering needs
  `COLOR_ATTACHMENT_BLEND`.

Where sgxv stands on it (the `pipelines` case makes each of GSK's 17 programs with GSK's
state, and draws the color program with GSK's globals, checking every pixel):

| GSK program | State | What is missing |
|---|---|---|
| color, texture, roundedcolor, blendmode, blur, colorize, colormatrix, convert, convertbuiltin, convertcicp, crossfade, mask | made; color draws right | |
| border | not made | the vertex program needs 76 temporaries; a vertex task's window holds 64 registers, its attributes included (driver: vertex spilling or a smaller program) |
| boxshadow | not made | the same, 74 temporaries (its varyings now fit, packed into 8 sets) |
| lineargradient, radialgradient, conicgradient | not made | 11 or 12 sets of varyings; a pixel task iterates 8 (hardware question 4) |

Driver work still open for GTK: vertex programs past the register window (spilling to
memory as gallium's USSE1 path does, or the compiler keeping fewer values live), varyings
in memory for the gradients if the hardware has no more sets, a depth clear of part of an
attachment, and instanced indexed draws (GTK doesn't use them). GTK aborts when a pipeline
can't be made, so until border and boxshadow are made, GTK under our Vulkan driver draws
only windows without those nodes. Its GL renderer needs GLES 3.0 (or GL 3.3), which the
gallium driver's GLES 3 work (`MESA_GLES_VERSION_OVERRIDE=3.0`) is heading for. That
renderer is the fallback.

### The plan for the five GSK programs not made (proposed, not started)

**border and boxshadow: the vertex window.** A vertex task's window holds the attribute
dwords and the temporaries, 64 registers in all (`SGX544_VDM_DRAW_WINDOW_REGS_MAX`,
sgx2-spilling.md). The compiler reports 76 and 74 temporaries before the attributes are
counted, so freeing the attribute registers after their last read would not be enough on its
own. In order:

1. Measure first: get each program's temporaries, attribute dwords and peak-pressure point
   from the compiler (`SGXV_DEBUG=nir` prints the NIR it is given). Find what is live there: GSK's
   rounded-rectangle math on the mat3x4 and mat4 inputs, which are per-instance and mostly
   passed through.
2. Lower the pressure in the compiler, with no hardware facts needed:
   - write each vertex output (its own o registers) as soon as it is computed, so its
     temporaries are freed;
   - rematerialize constants instead of keeping them live;
   - reuse attribute pairs as temporaries after their last read;
   - emit vector work channel by channel to completion, as phase 4 of sgx2-spilling.md does
     for conversions.

   The check is that border and boxshadow fit with no spill, the 63 GLES2 fingerprints
   stay the same, and the Vulkan cases still pass.
3. If they still don't fit, spill vertex programs. Fragment programs already spill in the
   `l` form, with their base in an sa that the draw's pixel secondary writes. A vertex task
   has no scratch-base wiring yet. This step needs two hardware facts, which a spec-side
   probe could settle:
   - whether `st.l`/`ld.l` in a vertex task give each instance its own slot, as they do for
     pixel tasks;
   - how the vertex PDS (or the VDM state) hands the task an sa base.

**The three gradients: 11 or 12 sets, where a pixel task iterates 8.** F16 iteration
(`sgx_iter_info.f16`) halves the pixel registers but not the sets, so it doesn't help. Even
10 sets, the SGX545's count, would not be enough. The proposal is therefore to stop
iterating what doesn't vary across a primitive:

1. GSK's colors, offsets and rectangle are flat and per instance: up to 9 of the gradients'
   sets. In sgxv, when a layout passes 8 sets, the expression behind each flat output moves
   into the fragment program. Its leaves are per-instance attribute reads, push constants
   and specialization constants. The attribute reads become memory loads from the bound
   instance buffer at `base + instance x stride + offset`.
2. The instance number reaches the fragment program as one flat component, exact as a float
   below 2^24. It comes from one more vertex stream that fetches the `gl_VertexIndex` table
   through the batch's instance field (stride 0 for a single instance).
3. The base must not be a key value. Every new instance buffer would then compile a new
   variant, every frame. It goes in an sa that the draw's pixel secondary writes, the
   mechanism the spill base and the dependent reads' state already use
   (`sgxws_prog.xsa544_reg`).

   The loads use the memory read form the gallium driver's uniform memory uses
   (`sgx_umem`). Hardware questions: is that form right for an address computed in the
   program, and does an extra secondary value per draw cost anything at the end of a tile?
4. The checks:
   - an sgx_vk544 case whose varyings need 12 sets, drawn exactly on the emulator;
   - GSK's three gradients made, and lineargradient drawn with GSK's globals in the
     `pipelines` case;
   - the stream count staying within 8 (the gradients have 11 and 12 attributes, merged
     into 4 to 6 DMAs, plus the instance stream).

Asking about more pixel sets on the SGX544 (hardware question 4) is still worth doing, but
the memory path is needed either way.

## Not yet run (refused with a "not yet" message)

Stencil, more than one color attachment, a depth clear of part of an attachment, instanced
indexed draws, 32-bit indices, strips and fans, dynamic vertex strides, secondary command
buffers, compute, storage buffers and images, blits, resolves, queries. Each is refused
where it is recorded, and the log gives the reason.

## Hardware questions that block the next steps

1. Answered on the tablet: the triangle draws in place; the culling was inverted (fixed).
2. Is the load of an attachment that isn't cleared (the background object sampling the
   target, `sgx544_tex_target_words`) right for an image this driver lays out (stride the
   width rounded up to 32)? Partial clears depend on it: the target is loaded and the area
   is drawn over.
3. How many cores do the SGX544MP1 and MP3 have in the master's register, and are the region
   arrays the same per core there? The Kindle (OMAP4470) and the Galaxy S4 (Exynos 5410)
   settle it.
4. Can an SGX544 pixel task iterate more than 8 sets (the SGX545 has 10), or read varyings
   from memory? GSK's gradients need 11 or 12.
5. Is there a flat (provoking-vertex) iteration form on the SGX544? Today flat floats are
   iterated as plain ones, which is exact only when the vertices agree.
6. Does the SGX544's vertex PDS have a shift, or an instance index input as the SGX545's
   documents describe? Either would replace the driver's index batches.
7. Does the VDM take 32-bit indices on the SGX544?
8. Answered on the tablet: the display takes a swapchain image at our stride, on the panel
   through VK_KHR_display. The common WSI lists no display unless its fd is the DRM master,
   so nothing else may hold the display node; `SGXV_DISPLAY` (for example `eDP-1`) picks the
   connector.
