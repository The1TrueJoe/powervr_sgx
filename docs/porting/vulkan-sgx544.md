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

`sgx_vk544`'s cases run right on the SGX544 (13 of 13, 2026-12-27), and so do CTS cases
(below). On the PC, every case runs over the fake GPU with the emulator behind it
(`libfakegpu-emu.so`, `make -C tools/sgxemu fakegpu`), and the case checks every pixel:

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

## Several color attachments

The SGX544's pixel task has one output a pixel, o0, and every PBE emit of the end-of-tile task
stores it; o1 is no second output (settled on the A31, sgx544-a31.md "Several color targets on
the A31"). So `maxColorAttachments` is 4 (Vulkan's floor) and a render of several attachments
is replayed as a render for each (`sgxv_cmd.c` "Several color attachments"):

- Each draw is recorded with a fragment program for each attachment (`sgxv_key.att`): the
  program's output k moved to o0, packed for attachment k's format, with k's blend and write
  mask (`independentBlend` is on). An attachment the program writes no output for, or whose
  write mask is empty, draws attachment 0's program with no color, for the depth it tests and
  writes.
- The draws' TA work is done again for each attachment: no way is known to run the 3D phase
  twice over one TA output. The cost is a whole render a target (perf-ledger, vkmrt).
- Depth and stencil: each render tests and writes them from the same start, so all see the same
  visibility. The last render (the first attachment's) loads and stores the attachment as its
  ops say. The ones before it keep theirs in copies (`sgxv_queue.mrt_zls`, copied by the CPU
  once the renders before are done) when the depth is loaded or multisampled, and nowhere
  otherwise: nothing is stored twice.
- Side effects: the renders before the last count no occlusion query and run no CPU command. A
  draw of several attachments whose program writes memory is refused (no such program is made
  while `fragmentStoresAndAtomics` is off).
- A render with no draws whose attachments are all cleared to one color is one render: the
  end-of-tile task stores the clear to each with a PBE emit of its own (`sgx544_eot_task_targets`,
  an even count padded with an empty emit). Five emits a tile is what has run, so four targets.
  `SGXV_DEBUG=nomrtclear` makes it a render each.
- Attachments of a render must have one size and sample count.

## How the GL pieces map onto Vulkan

| Vulkan | What runs it | New in the Vulkan driver |
|---|---|---|
| `vkCreateGraphicsPipelines` | `vk_pipeline_shader_stage_to_nir`, then `sgx_compile` | naming every input and output by location (the compiler's layout matches by name), Vulkan's depth range turned into GL's (`z = 2z - w`), the finish into an `sgxws_prog` (gallium's `usse2_finish`, sgx_program.c, is static, so its rules are restated in `sgxv_path.c` for the cases the driver takes) |
| a render pass | `sgxws_begin` on the attachment, `sgxws_clear` for a clear load op, the background load otherwise | the render-target cache per size |
| `vkCmdDraw`, `vkCmdDrawIndexed` | `sgxws_draw`, a DMA for each run of attributes | the draw's state from the pipeline and the dynamic state; an instanced draw as index batches (below) |
| `vkCmdClearAttachments` | `sgxws_draw` of the clear pipeline (`sgxv_meta.c`) | the rectangle as the draw's clip |
| the end of a render pass | `sgxws_flush`, waited | |
| several color attachments | a render for each, its commands replayed again | the fragment program's variant for each attachment (its output to o0), the ZLS copies of the renders before the last; a clear of all to one color one render with a PBE emit each (`sgxws_target.also_va`) |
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
  render-target size (2048 on the SGX544, below Vulkan's 4096). 3D images to 128, 256 array
  layers. Four color attachments (below). 1 and 4 samples where the kernel's module takes 4x renders.
- Vertex attributes: `min(vs_inputs, vertex DMAs / 2)`, which is 4 on the SGX544. This is
  below Vulkan's 16. The real limit is checked when a pipeline is made. An attribute the
  program doesn't read is not fetched. Attributes next to each other in a binding and in the
  registers become one DMA of up to 8 dwords, and the defaults (0, 0, 0, 1) take a DMA only
  when the program reads past the format's components. So GSK's pipelines of 2 to 12
  attributes fit the core's 8 streams. A pipeline that needs more streams is refused when it
  is made.
- Fragment inputs: `fs_inputs` x 4 components.
- Descriptors: 4 sets; a stage's 12 uniform buffers, 4 storage buffers and 4 storage images or
  storage texel buffers (Vulkan's least); 128 bytes of push constants. Compute, with 16 KiB of
  shared memory and 128 invocations a workgroup. No clip distances or timestamps.
- `robustBufferAccess`, which Vulkan requires. With it on, each buffer access of a program is clamped
  into its descriptor's range, and a draw whose indices reach past a vertex buffer has its vertices
  gathered by the CPU, 0 for those outside. With it off, nothing is checked, and an access past a buffer can fault.
  `mesa/tests/sgx_vkrobust.c` tests it. The CTS's `robustness.buffer_access` can't: its compute
  cases pass with the clamps taken out too.
- Not `fragmentStoresAndAtomics` or `vertexPipelineStoresAndAtomics` (there is no known atomic
  instruction). The driver is not conformant.
- One heap with one memory type: device-local, host-visible and coherent.
- Depth bias (`sgxv_cmd.c` depth_bias): the slope factor as the ISP's whole factor; the constant
  for a D16/D24 attachment added to the viewport's depth offset (exactly c x 2^-n, after
  clipping); for D32_SFLOAT the ISP's whole units of a render-level unit the kernel takes with
  `DRM_POWERVR_SGX_EXT_SGX544_DEPTH_BIAS` (2^(unit_log2 + 23) float32 steps, so -23 is Vulkan's
  r and large constants take a larger unit; a draw with another unit ends the render). An
  older kernel: whole units of its own 8-step unit, as before.
- `storageBuffer8BitAccess`, `uniformAndStorageBuffer8BitAccess`, `storagePushConstant8` and the
  16-bit four with `storageInputOutput16` (below, "8- and 16-bit values").
- Device extensions: `VK_KHR_8bit_storage`, `VK_KHR_16bit_storage` and
  `VK_KHR_storage_buffer_storage_class`, `VK_KHR_swapchain`, `VK_KHR_incremental_present`,
  `VK_EXT_swapchain_maintenance1`, the external memory, fence and semaphore fd extensions,
  `VK_EXT_external_memory_dma_buf`, `VK_KHR_dedicated_allocation`, `VK_KHR_bind_memory2` and
  `VK_KHR_get_memory_requirements2`. Since round 2 of the gaps also `VK_KHR_copy_commands2`,
  `VK_KHR_map_memory2` and `VK_KHR_format_feature_flags2` (the driver's own "2" entry points),
  `VK_KHR_push_descriptor` and `VK_KHR_descriptor_update_template` (a pushed set is a set the
  command buffer keeps, made at each push: draws read sets when they are recorded),
  `VK_KHR_shader_terminate_invocation` (the compiler's discard) and `VK_EXT_extended_dynamic_state`
  (draws already take their state from the runtime's dynamic state). Not
  `VK_KHR_separate_depth_stencil_layouts`: the driver uses no layouts, but it needs
  `VK_KHR_create_renderpass2`, which needs `VK_KHR_multiview`. The instance has `VK_KHR_display` and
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

## Compute, and memory writes from pixels

The compute interface of the core (the EDM's or the VDM's tasks) is not used: a dispatch is a render
(`sgxv_compute.c`). Its program is a pixel program, and a pixel is

- an invocation, for a program with no barrier and no shared variable. A workgroup size of
  (lx, ly, lz) is a rectangle of lx by ly * lz pixels;
- a workgroup, for one that has either: the pixel runs the invocations in turn, a loop for the code up to
  each barrier. Shared variables, and what an invocation keeps over a barrier, are in the pixel's part
  of a scratch buffer of 4 MiB. A barrier inside a branch or a loop is refused;
- for one with atomics on buffers or images, the same pixels as without them: there is no known atomic
  instruction, so each atomic takes the GPU's lock (`lock` and `release`, usse2-isa.md), which a task's
  four instances hold together, and reads, changes and writes the word for each of the four in turn
  (`sgxv_locked_atomic`). An image's atomic is the one of its texel's word. With
  `SGX_COMPILER_DEBUG2=serialatomics` the program runs as the only pixel of the render instead, the
  workgroups one after another, 4096 invocations a render (the CTS image atomic sample took 33 s that
  way on the A31, 18 s locked).

An invocation's numbers come from iterated varyings, not from the program, so a dispatch's size makes no new
variant. They carry a margin of a quarter. The tablet lost a column of a 2 x 1 x 1 dispatch when an
iterated 1 came out a little lower and became 0. Whether the iterator or the add cuts it is not known.

Storage buffers and images are `ld` and `st` at the address the descriptor has. A storage image of a
8- or 16-bit format keeps 32-bit texels.
Stores reach memory after the next job's kick, so a render that stores is followed by an empty one before
the CPU or a sampler reads.

A fragment program that writes memory draws with the translucent pass type, or a later opaque triangle
would take its pixels, and with a color mask even with no color attachment, or its pixels don't run.

### 8- and 16-bit values (VK_KHR_8bit_storage, VK_KHR_16bit_storage)

The registers and the compiler's values are 32 bits, so `sgxv_narrow.c` keeps every narrow value in 32
bits after `nir_lower_explicit_io`. A load from a buffer, a uniform block or the push constants is a dword
load at the value's address rounded down to four bytes, shifted down by the bytes it is into the dword.
A store is one store per value of its 8 or 16 bits only, the byte and halfword `st` (ISA.md
the `ld`/`st` h4-5 size, `[moe] #0` at the value's address), so two invocations that store the two
halves of one dword don't race. Arithmetic on narrow values is done on 32 bits (`nir_lower_bit_size`),
and the conversions read the low bits: an unsigned one masks them, a signed one extends the sign, and a
half float becomes a float through `sgxv_half_to_f32` and back through `sgxv_f32_to_half` (or its
round-toward-zero twin for `FPRoundingMode RTZ`). The store keeps its value as the `u2u8` or `u2u16` of
the 32 bits, which the compiler reads as the 32-bit register (`s2_emit_store_global`).

16-bit inputs and outputs (`storageInputOutput16`) are 32-bit ones while they are still variables
(`sgxv_widen_io`): a half float is a float in the varying, which interpolates the same, and an integer
keeps its sign for a signed attachment's pack. A half float -0 interpolated across a triangle comes out
+0, so `input_output_float_32_to_16`'s cases that convert a tiny negative number in the vertex program
fail.

Not done: `shaderInt16`, `shaderFloat16`, `shaderInt8` (arithmetic of those types in the program, which
the same lowering could take), and narrow shared memory (`workgroupMemoryExplicitLayout`). The graphics
cases of the CTS groups need `fragmentStoresAndAtomics` and `vertexPipelineStoresAndAtomics`, which stay
off.

### Branches of a group

The core decides a predicated branch once for a 2 x 2 of pixels, and once for the four vertices of a task
([../ISA.md](../ISA.md), "A divergent branch"). `sgxv_flow.c` makes every `if` whose condition can differ in a
group into selects. A load or a store on the side an instance doesn't take uses the address of a sink buffer.
If a compute program still has a loop that its invocations leave at different trips, each invocation
gets a 2 x 2 of pixels of its own (`sgxv_compute.quad`), and only the first of the four stores. That is four times the
pixels, for those programs only. A graphics program with such a loop is left to the compiler
(`quad_loops`), which runs a bounded loop with one plain exit. A loop with a `return` or a `switch` that
depends on a vertex is still wrong (`dEQP-VK.glsl.return.return_in_static_loop_dynamic_vertex`,
`glsl.switch.switch_in_for_loop_dynamic_vertex`).

## 4x multisampling

A tile holds four samples a pixel and the PBE averages them as it stores. So a 4x color image's memory is one
texel a pixel, already resolved, and a resolve attachment is where that store goes. When the multisampled
image is stored too, the resolve is a copy. A 4x depth image keeps its four samples. This is what it leaves out:

- a sample of a stored image can't be read alone: `texelFetch` gives the average for every sample
  (`multisample.sampled_image` fails);
- part of a pixel's coverage (`gl_SampleMask`, the pipeline's mask, alpha to coverage) can't be written, as no such word is known.
  It is a lattice over 2 x 2 pixels, as the GL driver has it: right on average over an area, not in
  each pixel (`sample_mask.write` and `alpha_to_coverage.alpha_translucent` fail);
- a program run for each sample is refused.

The emulator doesn't model the 4x resolve, so only a device run checks any of this.

## Refused, with a message in the log

More than one color attachment; a program that writes its depth; more than 8 sets of varyings that packing doesn't fit;
pipelines whose vertex attributes need more than 8 DMAs; 6 or more cube samplers in a program;
attachments of different sample counts, or a depth attachment larger than the color one; a draw that discards and blends into a packed format; a barrier inside
control flow. A command buffer with one of these ends with `VK_ERROR_FEATURE_NOT_PRESENT`, and a pipeline
fails to be made.

## The CTS on the emulator

Each draw with new values (a uniform buffer's address, push constants) makes a program of its own, and the vertex heap has
room for about 1,600 of 1 KiB. A command buffer that needs more is refused
(`memory.pipeline_barrier.transfer_dst_uniform_buffer.1048576`). `SGXEMU_QUIET=1` with
`libfakegpu-emu.so` runs `deqp-vk`. An emulator without the group's branches or the task's own code base
gives wrong results both ways.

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
9. A fragment program's own depth: the word that hands it to the ISP (`gl_FragDepth`).
10. A part of a pixel's samples from the program, and a program run for each sample.
11. The atomic operations, if there are any (the lock stands in). ~~The size values of `ld` and `st` for bytes
    and halves.~~ Known: ISA.md, the `ld`/`st` h4-5 size and its Address notes.
12. ~~How a second color output reaches the tile.~~ It doesn't: every PBE emit stores o0
    (sgx544-a31.md "Several color targets on the A31"). A render of several attachments is a
    render for each (below); what would save the TA's work again is a way to run the 3D phase
    twice over one TA output, which is not known.
13. Does the float add round to the nearest, or cut? It matters for every float that stands for an integer.
