# Vulkan 1.0 on the SGX544MP2: an assessment

**Status: an assessment (2026-12-13), its "Today" column brought up to date on 2026-12-23.**
Since it was written the GL driver has come to draw through the TA with real geometry,
textures and a NIR to USSE2 compiler (17,113 of 17,165 dEQP-GLES2 cases), and a Vulkan driver
has been started in `mesa/src/sgx/vulkan` ([porting/vulkan-sgx544.md](porting/vulkan-sgx544.md)).
The rows below are still the 2026-12-13 assessment.

The target is the SGX544MP2 of the Allwinner A31
([sgx544-a31.md](porting/cores/sgx544-a31.md)), core revision 115, USSE2.

The short version: **the SGX544 is a tile-based GLES2-class part, and a conformant Vulkan
1.0 driver is out of reach.** Of the 34 requirements below, 3 are native, 16 need
emulation, 2 have no known path at all, and 13 are unknown because the docs say nothing
about USSE2 or about this core's limits. One row is both native and unknown: 1 sample is
native, 4 is not measured. The blockers are structural, not unfinished work: there is no
compute unit, no geometry-shader path, no atomics, and the pixel path carries one 32-bit
output.

A Vulkan driver here would be **non-conformant**, as on other GLES2-class GPUs
([sgx544-a31-plan.md](porting/cores/sgx544-a31-plan.md):535-538). The question this page
answers is what such a driver could run, and what it would have to give up.

## How each status is decided

| Status | Meaning |
|---|---|
| **native** | the hardware does it, and the open stack already shows how |
| **emulate** | a driver path exists that needs no new hardware fact, at a cost |
| **impossible** | no known path on this core or its family |
| **unknown** | the docs do not settle it; the last column says what would |

Evidence is a `doc:line` in this folder. The SGX545's facts (the SGX544's near relative
in everything but the instruction set) are reused where they apply, and each row says
where the SGX544 differs. `GL3.md` is the main source: it lists the hardware questions
for GLES3/GL3 on the SGX545, and most of them are the same questions a Vulkan driver
would ask.

**Spec numbers** in the "spec minimum" column are the Vulkan 1.0 limits table and the
required format-feature table, written from memory of the specification. They should be
checked against the spec text before any of them is relied on in code; the *statuses* do
not depend on the exact numbers, only on the order of magnitude.

## The mandatory requirements

Vulkan 1.0 makes every field of `VkPhysicalDeviceFeatures` queryable, and conformance is
passing the conformance suite for what a driver claims. The tables that *are* mandatory
are the limits table and the format-features table. The rows below are those two tables
plus the features a working Vulkan application needs in practice.

| requirement | spec minimum | SGX544 | how | evidence |
|---|---|---|---|---|
| A queue family with graphics | ≥ 1 family with `VK_QUEUE_GRAPHICS_BIT` | **native** | `RENDER` and `TRANSFER` jobs on one `drm_sched` scheduler, syncobjs in and out, one out-fence per job | `UAPI.md:290-330`; `DRM-DRIVER.md:24` |
| A compute queue family | optional in 1.0; needed for every compute row below | **emulate** | a 3D-only render with one background object runs a pixel program over a surface: that is the transfer command, and it is the only compute-shaped unit this core has | `UKERNEL.md:363-400`; `TEX.md` §3 |
| Compute shaders | SPIR-V compute entry points | **emulate** | no compute unit is documented. The EDM task path (an event task emits a worker) is compute-shaped, but a task is limited to ten memory operations unless the emit's control word bit 24 is set | `usse2-isa.md:349`; `sgx544-a31.md:482-516` |
| `maxComputeWorkGroupCount` | ≥ 65535 in each of 3 | **unknown** | no workgroup concept exists in any documented unit; the PDS iterates pixels, not threads | `sgx530.md:236-252`; settle: a workgroup-mapped task on the board |
| `maxComputeWorkGroupInvocations`, `maxComputeWorkGroupSize` | ≥ 128 each | **unknown** | as above; the USSE's temporaries are per-task private, not shared | `sgx_core.h:49`; settle: the same test |
| `maxComputeSharedMemorySize` | ≥ 16384 bytes | **unknown** | no shared memory is documented on any SGX unit; the temporary register file is private to one task | `sgx_core.h:49`; settle: a two-task test that shares a buffer and reads it back |
| `robustBufferAccess` | required feature | **emulate** | the MMU raises a fault on an unmapped page instead of discarding the access, so the driver must over-allocate every buffer and clamp every address in the shader | `DRM-DRIVER.md:294` (E1) |
| Sampled-image formats | `R8G8B8A8_UNORM`/`_SRGB`, `B8G8R8A8_UNORM`, `R16G16B16A16_SFLOAT`, `B10G11R11_UFLOAT_PACK32` | **emulate** | native: RGBA8888 (T1 0x0d), RGB565, ARGB4444/1555, L8/A8/LA8. A raw dword through T1 0x12 gives R32F/R32UI/R32I; RGB10_A2 comes back through 0x0e. Float and integer sampling formats beyond those are open (H2) | `TEX.md:57-66`; `GL3.md:345-370`; `GL3.md:271-276` |
| Color-attachment formats | `R8G8B8A8_UNORM`/`_SRGB`, `B8G8R8A8_UNORM`, blended | **emulate** | BGRA8888 native (T1 0x0c). Any format of 32 bits or less is packed in the fragment shader; wider formats need more than one output per pixel (H1) | `TEX.md:72-74`; `GL3.md:144-159` |
| Depth/stencil formats | `D16_UNORM`, `X8_D24_UNORM_PACK32`, `D32_SFLOAT`, `S8_UINT`, `D24_UNORM_S8_UINT`, `D32_SFLOAT_S8_UINT` | **unknown** | one combined Z24_UNORM_S8_UINT resource; the ZLS buffer's layout is unknown, and 16-bit depth, stencil and mixed attachment sizes are not covered (H9) | `sgx_screen.c:274-277`; `GL3.md:328-338` |
| Vertex-buffer formats | every format supports `VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT` | **emulate** | the CPU gather swizzles and converts every vertex format before the draw | `GL3.md:258` |
| Compressed textures | one of BC, ETC2 or ASTC LDR | **emulate** | this core's compressed formats are PVRTC and ETC, not ETC2, ASTC or BC. Decode on the CPU to RGBA8 before upload, as st already does for RGTC | `TEX.md:1285`; `GL3.md:391` |
| `maxColorAttachments` | ≥ 4 | **unknown** | one output per pixel is all that is known. MRT is a 3D pass per target at best, and on the SGX545 a second PBE emit hangs the GPU | `GL3.md:372-381`; `sgx544-a31.md:2297` |
| `maxImageDimension2D` | ≥ 4096 | **unknown** | the SGX545's is 2048 and the kernel's render-target query caps it further; this core's is not measured | `sgx_core.c:20`; `sgx544-a31-plan.md:535` |
| `maxPerStageDescriptorSamplers` | ≥ 16 | **unknown** | 16 texture units on the SGX545, 8 on the SGX530; this core's SA space is not measured | `sgx_core.c:24`; `sgx530.md:246` |
| `maxPerStageDescriptorSampledImages` | ≥ 16 | **unknown** | the same register space serves both; one measurement settles both | `sgx_core.c:24` |
| `maxPerStageDescriptorUniformBuffers` | ≥ 12 | **emulate** | a UBO is copied into the frame and read by `ld.a.d` from any offset, 64 KiB each, so the count costs nothing a program does not bind | `sgx_screen.c:303-308` |
| `maxPerStageDescriptorStorageBuffers` | ≥ 5 | **emulate** | `ld`/`st` to a driver buffer at a computed offset; a vertex program's store to a register address is confirmed on hardware | `GL3.md:283-288` |
| `maxVertexInputAttributes` | ≥ 16 | **unknown** | 16 vertex attribute slots on the SGX545; this core's is not measured | `sgx_core.c:25` |
| `maxBoundDescriptorSets` | ≥ 4 | **emulate** | descriptor sets have no hardware counterpart. The driver rebinds SA registers and constant memory per set, which costs a program variant per binding pattern | `sgx_core.h:42-52` |
| `maxPushConstantsSize` | ≥ 128 bytes | **emulate** | 32-bit immediates load whole (`limm`), or the driver keeps a constant buffer and reads it with `ld.a.d` | `usse2-isa.md:343`; `sgx_screen.c:303-308` |
| Occlusion queries | `occlusionQueryPrecise` required | **emulate** | a store of 1 from every shaded pixel gives a boolean. A precise count needs atomics or a hardware counter, and neither is known (H5) | `GL3.md:180`; `GL3.md:302-309` |
| Independent per-attachment blend | optional feature | **native** | blending is shader code, so each target's pass carries its own blend state and color mask | `sgx_screen.c:337-340`; `STATE.md` §3 |
| Full 32-bit floats in shaders | required for any float shader | **unknown** | USSE2 re-encodes the float and vector classes (0x00-0x08); most SGX545 words do not decode, and those that do make no sense for their shader | `usse2-isa.md:59` |
| 32-bit integer operations | SPIR-V needs 32-bit int | **emulate** | `ima16`, `imae` and `ima32` keep the SGX545's encoding on USSE2, and `imae`'s add is confirmed on the board. `ima32` itself has not been run on this core | `usse2-isa.md:66`, `:307`, `:345-346` |
| Derivatives | `dFdx`/`dFdy`/`fwidth` | **unknown** | `fdsx`/`fdsy` are USSE1 class 04, inside the classes USSE2 re-encodes | `ISA.md:347`; `usse2-isa.md:59` |
| Texel buffers | `maxTexelBufferElements` ≥ 65536 | **emulate** | `ld`/`st` to a buffer; the buffer-texture path already reaches 2^27 texels with every format unpacked in the shader | `GL3.md:283-288`; `sgx_screen.c:313-317` |
| Storage images | `fragmentStoresAndAtomics`, read and write without format | **unknown** | stores land, but no atomic or read-modify-write of a texel is documented, and a twiddled texture is not a buffer layout | `GL3.md:283-288`; `TEX.md:76-101` |
| Image layouts and render passes on a tiler | subpasses, transient attachments, self-dependencies | **emulate** | tile memory is the PBE's output path and nothing more. There is no documented transient attachment or subpass dependency, so every subpass resolves to memory and the next reloads | `GL3.md:130-136`; `STATE.md` §4 |
| Sample counts | `VK_SAMPLE_COUNT_1_BIT` required; 4 is the common floor | **native** for 1, **unknown** for 4 | 1 sample is native. 4× is real on the SGX545, resolved by the PBE at the end of each tile, but the core table reports `rt_max_samples` 1 and this core's is not measured | `STATE.md:1309-1348`; `sgx_core.c:37` |
| Timestamps | optional | **unknown** | the core has an event timer that reloads, but no GPU timestamp a job can read is documented | `sgx544-a31.md:303-309` |
| Memory model: host-coherent types | at least one host-coherent type, with flush and invalidate | **emulate** | the GPU does not snoop the CPU caches. One host-coherent type, kept coherent by explicit flush and invalidate around each job: `cache_ranges` per job, and the SLC, PDS, DCU and TCU invalidated before every kick | `DRM-DRIVER.md:30`; `UAPI.md:304`; `sgx544-a31.md:3810-3824` |
| Geometry and tessellation shaders | same feature struct | **impossible** | no hardware geometry-shader path is known on this family, and running them on the CPU was ruled out | `GL3.md:398` |
| Sparse binding and residency | same feature struct | **impossible** | no sparse memory or page-table residency control is documented on any SGX unit | `UAPI.md` §7.2; settle: none known |

## The blockers to conformance

Ranked by how much each one decides.

1. **No compute unit.** Vulkan 1.0's compute queue and workgroup model have no hardware
   counterpart. The transfer command (a 3D-only render over a background object) is the
   only compute-shaped path, and it is pixel-oriented: it has no workgroup, no shared
   memory and no barrier. *Not fixable by reporting a lower limit*, the portability
   subset does not remove compute. A driver would have to refuse `VK_QUEUE_COMPUTE_BIT`
   and every compute pipeline, which is a non-conformant driver, full stop.
2. **No geometry or tessellation shaders.** No hardware path is known on this family and
   the CPU fallback was ruled out (`GL3.md:398`). Same story: the portability subset does
   not remove them, so this is a hard non-conformance, not a limit to lower.
3. **One 32-bit output per pixel.** `maxColorAttachments` and every format wider than
   32 bits depend on more than one output reaching the PBE. On the SGX545 a second emit
   hangs the GPU (`GL3.md:372-381`), and this core's working end-of-tile task has one
   emit (`sgx544-a31.md:2297`). The fallback is a 3D pass per target, which works but
   costs a full pass per extra 32-bit word. *Lowerable:* report `maxColorAttachments` 1
   and refuse MRT formats. That is a limit, not a feature, so it is the one blocker the
   portability subset genuinely covers.
4. **USSE2's float classes are undecoded.** Every float shader, vertex, fragment and
   the pixel programs a compute emulation would use, depends on classes 0x00-0x08, which
   USSE2 re-encodes and which most SGX545 words do not explain
   (`usse2-isa.md:59`). Until that is settled there is no shader compiler for this core,
   and no Vulkan driver of any kind. This is the first blocker by order, not by size.
5. **No atomics, so no precise occlusion queries and no storage-image updates.** A
   boolean occlusion query is a store from every shaded pixel; a count is not
   (`GL3.md:180`, `:302-309`). Storage images need a read-modify-write that nothing
   documents. *Lowerable:* report `occlusionQueryPrecise` false and
   `fragmentStoresAndAtomics` false. Both are features, so both are non-conformances the
   portability subset does not cover either, but they are the two a real application
   can live without.
6. **The limits are below the table, probably.** `maxImageDimension2D` 2048 against a
   required 4096, and sampler and vertex-attribute counts that are 8 on the smallest
   sibling. *Lowerable:* every one of these is a `VkPhysicalDeviceLimits` field, so a
   driver reports what it has. This is exactly what the portability subset is for, and it
   costs conformance but nothing else.
7. **Robust buffer access has to be done in the shader.** The MMU faults rather than
   discarding (`DRM-DRIVER.md:294`), so every load and store needs a clamp the compiler
   inserts. That is a compiler cost on every program, not a hardware gap. `sgxv` does it
   where the application enables `robustBufferAccess` ([porting/vulkan-sgx544.md](porting/vulkan-sgx544.md)).

Of these, only the limits (6) are cleanly handled by the portability subset. Compute (1),
geometry and tessellation (2), precise queries and atomics (5) and robust buffer access
(7) are features the subset does not remove, so a driver without them is non-conformant
whatever extension it loads. MRT (3) is the one that a lower limit genuinely fixes.

## A recommended path

### The first milestone: `vkcube`

Not a conformant driver. A driver that draws one textured cube through Vulkan 1.0's
entry points and nothing else, with `maxColorAttachments` 1, no compute, no geometry or
tessellation, no storage images, no sparse memory, and every limit reported as measured.

What it needs, and whether the kernel uAPI has it today:

| Need | Today |
|---|---|
| A render node, a VM per client, BOs and mappings | yes: `CREATE_VM_CONTEXT`, `VM_BIND`, `CREATE_BO` (`sgx544-a31.md:3644-3648`) |
| Shader and task code into the GPU | yes: `UPLOAD_CODE` (`sgx544-a31.md:3644-3648`) |
| Submit a job and get a fence | yes: `SUBMIT_JOBS` with syncobjs, binary and timeline, one out-fence per job (`UAPI.md:290-330`) |
| A transfer (upload, blit, resolve) | yes: `JOB_TYPE_TRANSFER`, and on this core the SGX544 transfer extension with its region array (`sgx544-a31.md:3665-3676`) |
| A TA pass with real geometry | yes: the GL driver's draws go through the TA from real vertex buffers, the TA writing its own streams into the kernel-owned PB, on both cores (`sgx_frame544.c`, `sgx_draw544.c`) |
| A shader compiler | yes: `sgx2`, NIR to USSE2 (`src/sgx/compiler/sgx2_compile.c`), with the vertex and pixel tasks' PDS programs; SPIR-V reaches it through Mesa's front end |
| Textures | yes for GLES2's formats: twiddled and strided layouts, mipmaps, cube maps, and dependent reads (`sgx_tex544.c`) |
| Coherence around a job | yes: `cache_ranges`, and the SLC/PDS/DCU/TCU invalidate before every kick (`UAPI.md:304`; `sgx544-a31.md:3810-3824`) |
| A compute queue | no, and not addable without a hardware fact |

When this page was written `vkcube` still needed the TA to write its own streams from real
geometry, and a shader compiler. Both exist now (the rows above), so `vkcube` is reachable:
what is left is the Vulkan driver's own state (descriptor sets, uniforms in memory, depth) and
WSI. The milestones are in [porting/vulkan-sgx544.md](porting/vulkan-sgx544.md).

### What the Vulkan driver shares with the Mesa GL driver

The plan already says a USSE2 backend shared with GL would serve a Vulkan driver too
([sgx544-a31-plan.md](porting/cores/sgx544-a31-plan.md):533-534). Concretely:

- **The NIR→USSE compiler.** SPIR-V lowers to NIR in Mesa's own front end, so a Vulkan
  driver gets NIR for free and the whole USSE2 backend, instruction selection, register
  allocation, the USP/USSE container, the phase machinery, is shared. The integer,
  conversion and comparison forms are already worked out and hardware-checked on the
  SGX545 (`COMPILER-GL3.md:176-196`); they carry over to USSE2 because those classes keep
  their encoding (`usse2-isa.md:307`). What does *not* carry over is the float and vector
  classes, which is the same work the GL driver needs anyway.
- **The lowering passes.** `sgx_lower_tex` (texel fetch, texture size, the plane
  decomposition for wide formats), the sRGB encode/decode, the integer varying split, the
  provoking-vertex replication, the TBO unpack, and the shader blending epilogue are all
  NIR-level and core-independent.
- **The winsys and the kernel side.** One frame recorder over the same ioctls
  (`WINSYS.md`), the same `drm_gpuvm`/`drm_sched`/syncobj plumbing, the same cache
  invalidation. A Vulkan driver's queue is a `drm_sched` entity like a GL context's.
- **The core table.** `sgx_core` already carries per-core limits and features
  (`sgx_core.h`); a Vulkan driver reads the same entry and reports it as
  `VkPhysicalDeviceLimits`.

What is *not* shared: the state words. The TA/VDM/ISP/TSP/PBE state builders are gallium
and GL-specific, and a Vulkan driver writes its own render-pass and descriptor state
through the same command structures. That is the bulk of the new code.

## The open hardware questions, ranked

By how much each one decides feasibility.

1. **What USSE2's float and vector classes (0x00-0x08) encode.** *(Settled for what
   GLES2 needs: the compiler emits them and dEQP-GLES2 passes; `usse2-isa.md`.)* Nothing can be compiled
   for this core until it is known, GL or Vulkan. It decides whether the whole project
   has a shader path. Settled by: decoding the corpus words against a new `sgx2.xml`,
   then hardware tests of `fmad`, `pck` and the conversions on the board
   (`usse2-isa.md:59`, `:298-307`).
2. **Whether this core has any compute-shaped unit beyond the transfer.** The feature
   block lists TA, 3D, PTLA, 2D and the USE pipes, and how the master splits work between
   the two cores is unknown (`sgx544-a31.md:3190`; `sgx544-a31-plan.md:105`). If the PTLA
   or the 2D unit can run a program over a surface with no geometry, compute stops being
   impossible. Settled by: what the A31's own feature headers say about those units, and
   a task that runs outside a 3D render.
3. **How many outputs reach the PBE, and what sizes an output buffer.** The same question
   as H1 on the SGX545, where a second emit hangs the GPU. It decides MRT, every format
   wider than 32 bits, and `maxColorAttachments`. Settled by: the end-of-tile task's emit
   fields on this core, which are not decoded yet (`sgx544-a31.md:2297`,
   `usse2-isa.md:315`).
4. **This core's limits**: *(Partly settled: the core table now carries the
   measured texture size 4096, 16 samplers, 16 vertex inputs, render target 2048; the Vulkan
   driver reports those.)* texture size, render-target size, sampler count, vertex
   attribute slots, temporaries. Each is one measurement, and together they decide how
   far below the Vulkan table a driver has to report. Settled by: the kernel's render
   target query and a sampler-count test on the board.
5. **The ZLS buffer's layout**, at 1 and 4 samples, with stencil. Depth readback,
   resolve and mixed attachment sizes all need it. Same question as H9
   (`GL3.md:328-338`).
6. **Whether 4× multisampling works on this core.** It does on the SGX545
   (`STATE.md:1309-1348`), the core table reports `rt_max_samples` 1, and this core's is
   not measured. Vulkan only requires 1 sample, so this decides quality, not
   feasibility.
7. **Whether an atomic or a counter exists anywhere.** It decides precise occlusion
   queries, storage images and any workgroup reduction. Nothing in the docs suggests one
   does.

## What this page does not settle

- Whether the A31's own feature headers describe a compute or 2D path we could drive.
  The feature block is quoted, not the units' behavior.
- Any USSE2 float-class encoding. Every float row above is unknown for that reason.
- The exact Vulkan 1.0 limit numbers. They are written from memory and should be checked
  against the specification before code depends on one.
