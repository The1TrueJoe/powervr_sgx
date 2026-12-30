/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The physical device's properties and features from each core's description
 * (sgxv_props.c, sgxv_path.c), on the CPU alone: the limits follow the core
 * table and the kernel's render-target size, nothing the driver doesn't run is
 * reported, and only the cores this driver draws on get a path without a
 * refusal.
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "sgxv_private.h"

#include "vk_physical_device_features.h"
#include "vk_physical_device_properties.h"

/* the cores of sgx_core.c, by the kernel's CORE_ID and CORE_REVISION */
#define CORE_ID_SHIFT   16
#define SGX544_CORE_ID  (0x0119u << CORE_ID_SHIFT)
#define SGX544_CORE_REV 0x00010105u
#define SGX545_CORE_ID  (0x0115u << CORE_ID_SHIFT)
#define SGX545_CORE_REV 0x0001000eu
#define SGX530_CORE_ID  (0x0112u << CORE_ID_SHIFT)
#define SGX530_CORE_REV 0x00010205u
/* a kernel that reports a smaller render target than the core's */
#define KERNEL_RT_PX    1024u
#define VEC4_COMPONENTS 4u
/* the DMAs an attribute takes at most (sgxv_props.c) */
#define ATTR_DMAS_MAX 2u

static int fails;

#define CHECK(c)                                                               \
   do {                                                                        \
      if (!(c)) {                                                              \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
         fails++;                                                              \
      }                                                                        \
   } while (0)

/* every feature byte is zero but the swapchain's (VK_EXT_swapchain_maintenance1, which the
 * common WSI runs): nothing optional of the GPU's is claimed, robustBufferAccess included */
static bool
no_features(const struct vk_features *f)
{
   struct vk_features g = *f;
   const uint8_t *b = (const uint8_t *)&g;

   g.swapchainMaintenance1 = false;
   for (size_t i = 0; i < sizeof(g); i++)
      if (b[i])
         return false;
   return true;
}

static void
check_core(uint32_t id, uint32_t rev, bool drawn)
{
   const struct sgx_core *core = sgx_core_lookup(id, rev);
   const struct sgxv_path *path;
   struct sgxws_device_info info = {.core_id = id, .core_revision = rev};
   struct vk_properties p;
   struct vk_features f;

   CHECK(core);
   if (!core)
      return;
   path = sgxv_path_for(core);
   CHECK(path && path->finish_shader);
   CHECK((path->not_yet == NULL) == drawn);
   /* the compiler backend is the gallium driver's switch */
   CHECK(path->usse2 == (core->usse == SGX_USSE2 && !core->host_tiled));

   sgxv_props_fill(core, &info, path, &p);
   CHECK(p.apiVersion >> 22 == 1 && ((p.apiVersion >> 12) & 0x3ff) == 0);
   CHECK(strstr(p.deviceName, core->name) != NULL);
   CHECK(p.deviceID == core->id);
   CHECK(p.maxImageDimension2D ==
         MIN2(core->max_texture_size, core->rt_max_width));
   /* no kernel size: the core's */
   CHECK(p.maxFramebufferWidth == core->rt_max_width);
   CHECK(p.maxFramebufferHeight == core->rt_max_height);
   CHECK(p.maxFragmentInputComponents == core->fs_inputs * VEC4_COMPONENTS);
   CHECK(p.maxColorAttachments == 1);
   CHECK(p.maxFragmentOutputAttachments == 1);
   CHECK(p.lineWidthRange[1] == (float)core->line_width_max);
   CHECK(p.pointSizeRange[1] == (float)core->point_size_max);
   CHECK(p.framebufferColorSampleCounts == VK_SAMPLE_COUNT_1_BIT);
   /* nothing reported that isn't run: no compute, storage buffers, clip
    * distances; the descriptors the driver runs */
   CHECK(p.maxComputeWorkGroupInvocations == 0 &&
         p.maxComputeSharedMemorySize == 0);
   CHECK(p.maxBoundDescriptorSets == SGXV_SETS_MAX &&
         p.maxPushConstantsSize == SGXV_PUSH_BYTES_MAX);
   CHECK(p.maxStorageBufferRange == 0 &&
         p.maxPerStageDescriptorStorageBuffers == 0);
   CHECK(p.maxPerStageDescriptorSamplers == SGXV_TEX_UNITS_MAX);
   CHECK(p.maxClipDistances == 0 && p.maxTexelBufferElements == 0);
   CHECK(p.timestampPeriod == 0.0f);
   /* the vertex attributes: two DMAs each at worst, within the core's slots */
   CHECK(p.maxVertexInputAttributes ==
         MIN2(core->vs_inputs, path->vertex_fetches / ATTR_DMAS_MAX));

   info.rt_max_width = info.rt_max_height = KERNEL_RT_PX;
   sgxv_props_fill(core, &info, path, &p);
   /* the kernel's render-target size bounds the core's, never raises it */
   CHECK(p.maxFramebufferWidth == KERNEL_RT_PX &&
         p.maxViewportDimensions[1] == KERNEL_RT_PX);
   info.rt_max_width = info.rt_max_height = 2 * core->rt_max_width;
   sgxv_props_fill(core, &info, path, &p);
   CHECK(p.maxFramebufferWidth == core->rt_max_width);

   sgxv_features_fill(core, &f);
   CHECK(no_features(&f));
   printf("  %s: %s, %s%s\n", core->name, path->name,
          path->not_yet ? "not yet: " : "drawn",
          path->not_yet ? path->not_yet : "");
}

int
main(void)
{
   check_core(SGX544_CORE_ID, SGX544_CORE_REV, true);
   check_core(SGX545_CORE_ID, SGX545_CORE_REV, false);
   check_core(SGX530_CORE_ID, SGX530_CORE_REV, false);
   if (fails)
      fprintf(stderr, "%d check(s) failed\n", fails);
   else
      printf("sgxv_props: all checks passed\n");
   return fails != 0;
}
