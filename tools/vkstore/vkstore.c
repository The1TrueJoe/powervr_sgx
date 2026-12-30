/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 */

/*
 * vkstore W H FRAMES [load] [depth] [contig]: empty renders, to time the GPU's store of a render target.
 * Each frame is one render pass over a W x H B8G8R8A8_UNORM color attachment (the driver keeps
 * color attachments in linear rows, as a swapchain image) that is cleared and stored, nothing
 * drawn ("load": loaded, not cleared, so each tile is read in by the background as well as
 * stored; the driver's rows are padded to whole tiles, so W sets the pitch). With "depth" a D16
 * attachment cleared and not stored rides along, as vkcube's does. With "contig" the color image
 * is one shared as a dma-buf, which the driver puts in contiguous memory as it does a swapchain
 * image. FRAMES_IN_FLIGHT frames are
 * kept queued (a fence each), so the GPU runs them back to back. Prints the wall time a frame and
 * the store rate that would be if the frame were all store; the kernel's job times (job_timing=1)
 * have the GPU's own 3D time. The Vulkan loader is opened at run time (libvulkan.so.1), so the
 * program links against nothing but libc.
 */

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define FRAMES_IN_FLIGHT 3u
#define COLOR_BYTES     4u
#define NS_PER_S         1000000000.0
#define NS_PER_MS        1000000.0
#define MS_PER_S         1000.0
#define BYTES_PER_MB     1e6
#define BYTES_PER_GB     1e9
#define FENCE_WAIT_NS    10000000000ull
#define LOADER_NAME      "libvulkan.so.1"
#define ARG_W            1
#define ARG_H            2
#define ARG_FRAMES       3
#define ARG_OPTS         4
#define ARGS_MIN         4
#define COLOR_ATT       0u
#define DEPTH_ATT        1u
#define ATTS_MAX         2u
#define CLEAR_R          0.2f
#define CLEAR_G          0.4f
#define CLEAR_B          0.6f
#define CLEAR_A          1.0f
#define CLEAR_DEPTH      1.0f

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkDevice dev;

#define FN(name) static PFN_##name name
FN(vkCreateInstance);
FN(vkEnumeratePhysicalDevices);
FN(vkGetPhysicalDeviceMemoryProperties);
FN(vkCreateDevice);
FN(vkGetDeviceQueue);
FN(vkCreateImage);
FN(vkGetImageMemoryRequirements);
FN(vkAllocateMemory);
FN(vkBindImageMemory);
FN(vkCreateImageView);
FN(vkCreateRenderPass);
FN(vkCreateFramebuffer);
FN(vkCreateCommandPool);
FN(vkAllocateCommandBuffers);
FN(vkBeginCommandBuffer);
FN(vkCmdBeginRenderPass);
FN(vkCmdEndRenderPass);
FN(vkEndCommandBuffer);
FN(vkCreateFence);
FN(vkWaitForFences);
FN(vkResetFences);
FN(vkQueueSubmit);
FN(vkDeviceWaitIdle);

static bool
load(void)
{
   void *lib = dlopen(LOADER_NAME, RTLD_NOW);

   if (!lib) {
      fprintf(stderr, "vkstore: %s\n", dlerror());
      return false;
   }
   gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
   if (!gipa)
      return false;
   vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   return vkCreateInstance != NULL;
}

#define LOAD(name) (name = (PFN_##name)gipa(inst, #name))

static bool
load_instance(void)
{
   return LOAD(vkEnumeratePhysicalDevices) && LOAD(vkGetPhysicalDeviceMemoryProperties) &&
          LOAD(vkCreateDevice) && LOAD(vkGetDeviceQueue) && LOAD(vkCreateImage) &&
          LOAD(vkGetImageMemoryRequirements) && LOAD(vkAllocateMemory) &&
          LOAD(vkBindImageMemory) && LOAD(vkCreateImageView) && LOAD(vkCreateRenderPass) &&
          LOAD(vkCreateFramebuffer) && LOAD(vkCreateCommandPool) &&
          LOAD(vkAllocateCommandBuffers) && LOAD(vkBeginCommandBuffer) &&
          LOAD(vkCmdBeginRenderPass) && LOAD(vkCmdEndRenderPass) && LOAD(vkEndCommandBuffer) &&
          LOAD(vkCreateFence) && LOAD(vkWaitForFences) && LOAD(vkResetFences) &&
          LOAD(vkQueueSubmit) && LOAD(vkDeviceWaitIdle);
}

static VkPhysicalDeviceMemoryProperties memprops;

/* the image shared as a dma-buf: the driver gives it contiguous memory, as a swapchain image's */
static bool
image(VkFormat format, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImageAspectFlags aspect,
      bool shared, VkImageView *view)
{
   const VkExternalMemoryImageCreateInfo ext = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };
   const VkImageCreateInfo ii = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = shared ? &ext : NULL,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = format,
      .extent = {w, h, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = usage,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   VkImage img;
   VkMemoryRequirements req;
   VkDeviceMemory mem;
   uint32_t type = 0;

   if (vkCreateImage(dev, &ii, NULL, &img))
      return false;
   vkGetImageMemoryRequirements(dev, img, &req);
   while (type < memprops.memoryTypeCount && !(req.memoryTypeBits & (1u << type)))
      type++;
   const VkMemoryDedicatedAllocateInfo dedicated = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = img,
   };
   const VkMemoryAllocateInfo ai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = shared ? &dedicated : NULL,
      .allocationSize = req.size,
      .memoryTypeIndex = type,
   };
   if (type == memprops.memoryTypeCount || vkAllocateMemory(dev, &ai, NULL, &mem) ||
       vkBindImageMemory(dev, img, mem, 0))
      return false;
   const VkImageViewCreateInfo vi = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = img,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {aspect, 0, 1, 0, 1},
   };
   return !vkCreateImageView(dev, &vi, NULL, view);
}

static double
now_ns(void)
{
   struct timespec t;

   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * NS_PER_S + t.tv_nsec;
}

int
main(int argc, char **argv)
{
   if (argc < ARGS_MIN) {
      fprintf(stderr, "usage: vkstore W H FRAMES [load] [depth] [contig]\n");
      return 2;
   }
   const uint32_t w = (uint32_t)atoi(argv[ARG_W]), h = (uint32_t)atoi(argv[ARG_H]);
   const uint32_t frames = (uint32_t)atoi(argv[ARG_FRAMES]);
   bool loaded = false, depth = false, contig = false;

   for (int i = ARG_OPTS; i < argc; i++) {
      loaded |= !strcmp(argv[i], "load");
      depth |= !strcmp(argv[i], "depth");
      contig |= !strcmp(argv[i], "contig");
   }
   const uint32_t atts = depth ? ATTS_MAX : 1;

   const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                  .apiVersion = VK_API_VERSION_1_0};
   const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                     .pApplicationInfo = &app};
   uint32_t n = 1;
   VkPhysicalDevice pd;

   if (!w || !h || !frames || !load() || vkCreateInstance(&ici, NULL, &inst) ||
       !load_instance() || vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
      fprintf(stderr, "vkstore: no Vulkan device\n");
      return 1;
   }
   vkGetPhysicalDeviceMemoryProperties(pd, &memprops);
   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                        .queueCount = 1, .pQueuePriorities = &prio};
   const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                   .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   VkQueue q;

   if (vkCreateDevice(pd, &dci, NULL, &dev))
      return 1;
   vkGetDeviceQueue(dev, 0, 0, &q);

   VkImageView views[ATTS_MAX];
   if (!image(VK_FORMAT_B8G8R8A8_UNORM, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
              VK_IMAGE_ASPECT_COLOR_BIT, contig, &views[COLOR_ATT]) ||
       (depth && !image(VK_FORMAT_D16_UNORM, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, false,
                        &views[DEPTH_ATT]))) {
      fprintf(stderr, "vkstore: no %ux%u image\n", w, h);
      return 1;
   }
   const VkAttachmentDescription att[ATTS_MAX] = {
      [COLOR_ATT] = {.format = VK_FORMAT_B8G8R8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
                      .loadOp = loaded ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
                      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                      .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
      [DEPTH_ATT] = {.format = VK_FORMAT_D16_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
                     .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                     .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                     .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                     .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                     .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                     .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL},
   };
   const VkAttachmentReference cref = {COLOR_ATT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkAttachmentReference dref = {DEPTH_ATT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     .colorAttachmentCount = 1, .pColorAttachments = &cref,
                                     .pDepthStencilAttachment = depth ? &dref : NULL};
   const VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                       .attachmentCount = atts, .pAttachments = att,
                                       .subpassCount = 1, .pSubpasses = &sub};
   VkRenderPass rp;
   VkFramebuffer fb;

   if (vkCreateRenderPass(dev, &rpi, NULL, &rp))
      return 1;
   const VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                        .renderPass = rp, .attachmentCount = atts,
                                        .pAttachments = views, .width = w, .height = h,
                                        .layers = 1};
   if (vkCreateFramebuffer(dev, &fbi, NULL, &fb))
      return 1;
   const VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   VkCommandPool pool;
   VkCommandBuffer cb;

   if (vkCreateCommandPool(dev, &cpi, NULL, &pool))
      return 1;
   const VkCommandBufferAllocateInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = pool,
                                            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                            .commandBufferCount = 1};
   const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   const VkClearValue clear[ATTS_MAX] = {
      [COLOR_ATT] = {.color = {{CLEAR_R, CLEAR_G, CLEAR_B, CLEAR_A}}},
      [DEPTH_ATT] = {.depthStencil = {CLEAR_DEPTH, 0}},
   };
   const VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = rp, .framebuffer = fb,
                                      .renderArea = {{0, 0}, {w, h}},
                                      .clearValueCount = atts, .pClearValues = clear};

   if (vkAllocateCommandBuffers(dev, &cbi, &cb) || vkBeginCommandBuffer(cb, &bi))
      return 1;
   vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdEndRenderPass(cb);
   if (vkEndCommandBuffer(cb))
      return 1;

   VkFence fence[FRAMES_IN_FLIGHT];
   const VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                                 .flags = VK_FENCE_CREATE_SIGNALED_BIT};
   for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; i++)
      if (vkCreateFence(dev, &fi, NULL, &fence[i]))
         return 1;
   const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                            .pCommandBuffers = &cb};
   double t0 = 0;

   /* frame 0 warms up (the first render makes the driver's objects); the clock starts after it */
   for (uint32_t f = 0; f <= frames; f++) {
      VkFence *fe = &fence[f % FRAMES_IN_FLIGHT];

      if (vkWaitForFences(dev, 1, fe, VK_TRUE, FENCE_WAIT_NS) || vkResetFences(dev, 1, fe) ||
          vkQueueSubmit(q, 1, &si, *fe)) {
         fprintf(stderr, "vkstore: frame %u failed\n", f);
         return 1;
      }
      if (!f) {
         if (vkWaitForFences(dev, 1, fe, VK_TRUE, FENCE_WAIT_NS))
            return 1;
         t0 = now_ns();
      }
   }
   vkDeviceWaitIdle(dev);
   const double ms = (now_ns() - t0) / NS_PER_MS / frames;
   const double bytes = (double)w * h * COLOR_BYTES;

   printf("vkstore %ux%u %s%s%s: %u frames, %.3f ms a frame, %.2f MB stored a frame, "
          "%.2f GB/s if all store (twice that moved when loaded)\n",
          w, h, loaded ? "loaded" : "cleared", depth ? " +depth" : "",
          contig ? " contiguous" : "", frames, ms, bytes / BYTES_PER_MB,
          bytes / (ms / MS_PER_S) / BYTES_PER_GB);
   return 0;
}
