/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_vkrobust [off]: accesses past a buffer with robustBufferAccess on ("off": not enabled, to see the checks
 * fail). The CTS's robustness cases can't tell: an access past a descriptor's range but inside its
 * buffer is right for them wherever it lands. Here it has to stay in the range:
 *
 *   compute  a storage buffer's range of 8 words and a uniform buffer's of one vec4, each with guard words
 *            around it, read and written at an index inside, one a little past, and one in no memory
 *   vertex   a buffer of three vertices, and in the memory right after it three of a triangle over the whole
 *            target, which a draw of six, and an indexed one, must not show
 *
 * SGXV_ICD is the driver, opened as sgx_vk544 opens it.
 *
 * The SPIR-V is glslc -O0 -mfmt=num of:
 *   comp: layout(local_size_x = 1) in; buffer A { uint a[]; } (0); buffer O { uint o[]; } (1);
 *         uniform U { uvec4 u[64]; } (2); push_constant P { uint i; };
 *         o[0] = a[i]; o[1] = u[i & 63u].x; a[i] = 0x5a5a5a5au;
 *   vert: gl_Position = pos;   frag: c = vec4(1.0);
 */

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

static const uint32_t spv_comp[] = {
   0x07230203, 0x00010000, 0x000d000b, 0x00000031, 0x00000000, 0x00020011, 0x00000001,
   0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
   0x00000000, 0x00000001, 0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000,
   0x00060010, 0x00000004, 0x00000011, 0x00000001, 0x00000001, 0x00000001, 0x00030003,
   0x00000002, 0x000001c2, 0x000a0004, 0x475f4c47, 0x4c474f4f, 0x70635f45, 0x74735f70,
   0x5f656c79, 0x656e696c, 0x7269645f, 0x69746365, 0x00006576, 0x00080004, 0x475f4c47,
   0x4c474f4f, 0x6e695f45, 0x64756c63, 0x69645f65, 0x74636572, 0x00657669, 0x00040005,
   0x00000004, 0x6e69616d, 0x00000000, 0x00030005, 0x00000008, 0x0000004f, 0x00040006,
   0x00000008, 0x00000000, 0x0000006f, 0x00030005, 0x0000000a, 0x00000000, 0x00030005,
   0x0000000e, 0x00000041, 0x00040006, 0x0000000e, 0x00000000, 0x00000061, 0x00030005,
   0x00000010, 0x00000000, 0x00030005, 0x00000011, 0x00000050, 0x00040006, 0x00000011,
   0x00000000, 0x00000069, 0x00030005, 0x00000013, 0x00000000, 0x00030005, 0x0000001f,
   0x00000055, 0x00040006, 0x0000001f, 0x00000000, 0x00000075, 0x00030005, 0x00000021,
   0x00000000, 0x00040047, 0x00000007, 0x00000006, 0x00000004, 0x00030047, 0x00000008,
   0x00000003, 0x00050048, 0x00000008, 0x00000000, 0x00000023, 0x00000000, 0x00040047,
   0x0000000a, 0x00000021, 0x00000001, 0x00040047, 0x0000000a, 0x00000022, 0x00000000,
   0x00040047, 0x0000000d, 0x00000006, 0x00000004, 0x00030047, 0x0000000e, 0x00000003,
   0x00050048, 0x0000000e, 0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x00000010,
   0x00000021, 0x00000000, 0x00040047, 0x00000010, 0x00000022, 0x00000000, 0x00030047,
   0x00000011, 0x00000002, 0x00050048, 0x00000011, 0x00000000, 0x00000023, 0x00000000,
   0x00040047, 0x0000001e, 0x00000006, 0x00000010, 0x00030047, 0x0000001f, 0x00000002,
   0x00050048, 0x0000001f, 0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x00000021,
   0x00000021, 0x00000002, 0x00040047, 0x00000021, 0x00000022, 0x00000000, 0x00040047,
   0x00000030, 0x0000000b, 0x00000019, 0x00020013, 0x00000002, 0x00030021, 0x00000003,
   0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000, 0x0003001d, 0x00000007,
   0x00000006, 0x0003001e, 0x00000008, 0x00000007, 0x00040020, 0x00000009, 0x00000002,
   0x00000008, 0x0004003b, 0x00000009, 0x0000000a, 0x00000002, 0x00040015, 0x0000000b,
   0x00000020, 0x00000001, 0x0004002b, 0x0000000b, 0x0000000c, 0x00000000, 0x0003001d,
   0x0000000d, 0x00000006, 0x0003001e, 0x0000000e, 0x0000000d, 0x00040020, 0x0000000f,
   0x00000002, 0x0000000e, 0x0004003b, 0x0000000f, 0x00000010, 0x00000002, 0x0003001e,
   0x00000011, 0x00000006, 0x00040020, 0x00000012, 0x00000009, 0x00000011, 0x0004003b,
   0x00000012, 0x00000013, 0x00000009, 0x00040020, 0x00000014, 0x00000009, 0x00000006,
   0x00040020, 0x00000017, 0x00000002, 0x00000006, 0x0004002b, 0x0000000b, 0x0000001b,
   0x00000001, 0x00040017, 0x0000001c, 0x00000006, 0x00000004, 0x0004002b, 0x00000006,
   0x0000001d, 0x00000040, 0x0004001c, 0x0000001e, 0x0000001c, 0x0000001d, 0x0003001e,
   0x0000001f, 0x0000001e, 0x00040020, 0x00000020, 0x00000002, 0x0000001f, 0x0004003b,
   0x00000020, 0x00000021, 0x00000002, 0x0004002b, 0x00000006, 0x00000024, 0x0000003f,
   0x0004002b, 0x00000006, 0x00000026, 0x00000000, 0x0004002b, 0x00000006, 0x0000002c,
   0x5a5a5a5a, 0x00040017, 0x0000002e, 0x00000006, 0x00000003, 0x0004002b, 0x00000006,
   0x0000002f, 0x00000001, 0x0006002c, 0x0000002e, 0x00000030, 0x0000002f, 0x0000002f,
   0x0000002f, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8,
   0x00000005, 0x00050041, 0x00000014, 0x00000015, 0x00000013, 0x0000000c, 0x0004003d,
   0x00000006, 0x00000016, 0x00000015, 0x00060041, 0x00000017, 0x00000018, 0x00000010,
   0x0000000c, 0x00000016, 0x0004003d, 0x00000006, 0x00000019, 0x00000018, 0x00060041,
   0x00000017, 0x0000001a, 0x0000000a, 0x0000000c, 0x0000000c, 0x0003003e, 0x0000001a,
   0x00000019, 0x00050041, 0x00000014, 0x00000022, 0x00000013, 0x0000000c, 0x0004003d,
   0x00000006, 0x00000023, 0x00000022, 0x000500c7, 0x00000006, 0x00000025, 0x00000023,
   0x00000024, 0x00070041, 0x00000017, 0x00000027, 0x00000021, 0x0000000c, 0x00000025,
   0x00000026, 0x0004003d, 0x00000006, 0x00000028, 0x00000027, 0x00060041, 0x00000017,
   0x00000029, 0x0000000a, 0x0000000c, 0x0000001b, 0x0003003e, 0x00000029, 0x00000028,
   0x00050041, 0x00000014, 0x0000002a, 0x00000013, 0x0000000c, 0x0004003d, 0x00000006,
   0x0000002b, 0x0000002a, 0x00060041, 0x00000017, 0x0000002d, 0x00000010, 0x0000000c,
   0x0000002b, 0x0003003e, 0x0000002d, 0x0000002c, 0x000100fd, 0x00010038
};
static const uint32_t spv_vert[] = {
   0x07230203, 0x00010000, 0x000d000b, 0x00000015, 0x00000000, 0x00020011, 0x00000001,
   0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
   0x00000000, 0x00000001, 0x0007000f, 0x00000000, 0x00000004, 0x6e69616d, 0x00000000,
   0x0000000d, 0x00000011, 0x00030003, 0x00000002, 0x000001c2, 0x000a0004, 0x475f4c47,
   0x4c474f4f, 0x70635f45, 0x74735f70, 0x5f656c79, 0x656e696c, 0x7269645f, 0x69746365,
   0x00006576, 0x00080004, 0x475f4c47, 0x4c474f4f, 0x6e695f45, 0x64756c63, 0x69645f65,
   0x74636572, 0x00657669, 0x00040005, 0x00000004, 0x6e69616d, 0x00000000, 0x00060005,
   0x0000000b, 0x505f6c67, 0x65567265, 0x78657472, 0x00000000, 0x00060006, 0x0000000b,
   0x00000000, 0x505f6c67, 0x7469736f, 0x006e6f69, 0x00070006, 0x0000000b, 0x00000001,
   0x505f6c67, 0x746e696f, 0x657a6953, 0x00000000, 0x00070006, 0x0000000b, 0x00000002,
   0x435f6c67, 0x4470696c, 0x61747369, 0x0065636e, 0x00070006, 0x0000000b, 0x00000003,
   0x435f6c67, 0x446c6c75, 0x61747369, 0x0065636e, 0x00030005, 0x0000000d, 0x00000000,
   0x00030005, 0x00000011, 0x00736f70, 0x00030047, 0x0000000b, 0x00000002, 0x00050048,
   0x0000000b, 0x00000000, 0x0000000b, 0x00000000, 0x00050048, 0x0000000b, 0x00000001,
   0x0000000b, 0x00000001, 0x00050048, 0x0000000b, 0x00000002, 0x0000000b, 0x00000003,
   0x00050048, 0x0000000b, 0x00000003, 0x0000000b, 0x00000004, 0x00040047, 0x00000011,
   0x0000001e, 0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
   0x00030016, 0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004,
   0x00040015, 0x00000008, 0x00000020, 0x00000000, 0x0004002b, 0x00000008, 0x00000009,
   0x00000001, 0x0004001c, 0x0000000a, 0x00000006, 0x00000009, 0x0006001e, 0x0000000b,
   0x00000007, 0x00000006, 0x0000000a, 0x0000000a, 0x00040020, 0x0000000c, 0x00000003,
   0x0000000b, 0x0004003b, 0x0000000c, 0x0000000d, 0x00000003, 0x00040015, 0x0000000e,
   0x00000020, 0x00000001, 0x0004002b, 0x0000000e, 0x0000000f, 0x00000000, 0x00040020,
   0x00000010, 0x00000001, 0x00000007, 0x0004003b, 0x00000010, 0x00000011, 0x00000001,
   0x00040020, 0x00000013, 0x00000003, 0x00000007, 0x00050036, 0x00000002, 0x00000004,
   0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003d, 0x00000007, 0x00000012,
   0x00000011, 0x00050041, 0x00000013, 0x00000014, 0x0000000d, 0x0000000f, 0x0003003e,
   0x00000014, 0x00000012, 0x000100fd, 0x00010038
};
static const uint32_t spv_frag[] = {
   0x07230203, 0x00010000, 0x000d000b, 0x0000000c, 0x00000000, 0x00020011, 0x00000001,
   0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
   0x00000000, 0x00000001, 0x0006000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000,
   0x00000009, 0x00030010, 0x00000004, 0x00000007, 0x00030003, 0x00000002, 0x000001c2,
   0x000a0004, 0x475f4c47, 0x4c474f4f, 0x70635f45, 0x74735f70, 0x5f656c79, 0x656e696c,
   0x7269645f, 0x69746365, 0x00006576, 0x00080004, 0x475f4c47, 0x4c474f4f, 0x6e695f45,
   0x64756c63, 0x69645f65, 0x74636572, 0x00657669, 0x00040005, 0x00000004, 0x6e69616d,
   0x00000000, 0x00030005, 0x00000009, 0x00000063, 0x00040047, 0x00000009, 0x0000001e,
   0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016,
   0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00040020,
   0x00000008, 0x00000003, 0x00000007, 0x0004003b, 0x00000008, 0x00000009, 0x00000003,
   0x0004002b, 0x00000006, 0x0000000a, 0x3f800000, 0x0007002c, 0x00000007, 0x0000000b,
   0x0000000a, 0x0000000a, 0x0000000a, 0x0000000a, 0x00050036, 0x00000002, 0x00000004,
   0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0003003e, 0x00000009, 0x0000000b,
   0x000100fd, 0x00010038
};
#define FNS(X)                                                                                         \
   X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceFeatures) X(vkCreateDevice) X(vkGetDeviceQueue)  \
   X(vkAllocateMemory) X(vkMapMemory) X(vkCreateBuffer) X(vkBindBufferMemory) X(vkCreateImage)         \
   X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView)                           \
   X(vkGetImageSubresourceLayout) X(vkCreateRenderPass) X(vkCreateFramebuffer)                         \
   X(vkCreateShaderModule) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout)                    \
   X(vkCreateComputePipelines) X(vkCreateGraphicsPipelines) X(vkCreateDescriptorPool)                  \
   X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateCommandPool)                        \
   X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkCmdBindPipeline)                            \
   X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdBeginRenderPass)           \
   X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed)                  \
   X(vkCmdEndRenderPass) X(vkCmdPipelineBarrier) X(vkEndCommandBuffer) X(vkQueueSubmit)                \
   X(vkQueueWaitIdle)

#define DECLARE(f) static PFN_##f f;
FNS(DECLARE)

#define VK_OK(x)                                                                                       \
   do {                                                                                                \
      const VkResult r_ = (x);                                                                         \
      if (r_ != VK_SUCCESS) {                                                                          \
         printf("RESULT FAIL %s: %d\n", #x, r_);                                                       \
         exit(1);                                                                                      \
      }                                                                                                \
   } while (0)

#define MEM_BYTES    65536u
#define GUARD        0xdeadbeefu
#define WRITTEN      0x5a5a5a5au
/* the places in the memory, each a buffer's or a descriptor's */
#define STORAGE_AT   4096u
#define STORAGE_WORDS 8u
#define UNIFORM_AT   8192u
#define UNIFORM_BYTES 16u
#define UNIFORM_IS   9u
#define OUT_AT       12288u
#define OUT_WORDS    2u
#define VERTEX_AT    16384u
#define VERTEX_BYTES 16u
#define INDEX_AT     32768u
#define DRAW_VERTICES 6u
#define TARGET_PX    32u
#define WHITE        0xffffffffu
#define WAIT_BARRIER_STAGES VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
#define WORD(at)     ((at) / (uint32_t)sizeof(uint32_t))

static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static VkDeviceMemory mem;
static volatile uint32_t *words;

static VkBuffer
buffer(VkDeviceSize at, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
   const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = usage};
   VkBuffer b;

   VK_OK(vkCreateBuffer(dev, &bi, NULL, &b));
   VK_OK(vkBindBufferMemory(dev, b, mem, at));
   return b;
}

static VkPipelineShaderStageCreateInfo
stage(VkShaderStageFlagBits s, const uint32_t *code, size_t bytes)
{
   const VkShaderModuleCreateInfo mi = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code};
   VkPipelineShaderStageCreateInfo si = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = s, .pName = "main"};

   VK_OK(vkCreateShaderModule(dev, &mi, NULL, &si.module));
   return si;
}

static VkCommandBuffer
begin(void)
{
   const VkCommandBufferAllocateInfo ai = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
   const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   VkCommandBuffer cb;

   VK_OK(vkAllocateCommandBuffers(dev, &ai, &cb));
   VK_OK(vkBeginCommandBuffer(cb, &bi));
   return cb;
}

static void
run(VkCommandBuffer cb)
{
   const VkSubmitInfo si = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   const VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};

   vkCmdPipelineBarrier(cb, WAIT_BARRIER_STAGES, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
   VK_OK(vkEndCommandBuffer(cb));
   VK_OK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   VK_OK(vkQueueWaitIdle(queue));
}

static unsigned
compute(void)
{
   enum { STORAGE, OUT, UNIFORM, BINDINGS };
   const VkDescriptorType type[BINDINGS] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
   const VkBuffer whole = buffer(0, MEM_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   const VkDescriptorBufferInfo info[BINDINGS] = {
      [STORAGE] = {whole, STORAGE_AT, STORAGE_WORDS * sizeof(uint32_t)},
      [OUT] = {whole, OUT_AT, OUT_WORDS * sizeof(uint32_t)},
      [UNIFORM] = {whole, UNIFORM_AT, UNIFORM_BYTES},
   };
   VkDescriptorSetLayoutBinding lb[BINDINGS];
   VkWriteDescriptorSet wr[BINDINGS];
   const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}};
   const VkDescriptorPoolCreateInfo pi = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes};
   const VkDescriptorSetLayoutCreateInfo li = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = BINDINGS, .pBindings = lb};
   const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
   VkDescriptorSetLayout layout;
   VkDescriptorPool dp;
   VkDescriptorSet set;
   VkPipelineLayout pl;
   VkPipeline pipe;

   for (unsigned k = 0; k < BINDINGS; k++)
      lb[k] = (VkDescriptorSetLayoutBinding){k, type[k], 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
   VK_OK(vkCreateDescriptorSetLayout(dev, &li, NULL, &layout));
   VK_OK(vkCreateDescriptorPool(dev, &pi, NULL, &dp));
   const VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                           .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &layout};

   VK_OK(vkAllocateDescriptorSets(dev, &ai, &set));
   for (unsigned k = 0; k < BINDINGS; k++)
      wr[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = k,
                                     .descriptorCount = 1, .descriptorType = type[k], .pBufferInfo = &info[k]};
   vkUpdateDescriptorSets(dev, BINDINGS, wr, 0, NULL);
   const VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                           .setLayoutCount = 1, .pSetLayouts = &layout,
                                           .pushConstantRangeCount = 1, .pPushConstantRanges = &range};

   VK_OK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
   const VkComputePipelineCreateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = stage(VK_SHADER_STAGE_COMPUTE_BIT, spv_comp, sizeof(spv_comp)), .layout = pl};

   VK_OK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipe));

   /* inside; past the range, in the buffer; far past any memory; and one whose byte offset wraps */
   static const uint32_t at[] = {2, STORAGE_WORDS, 100, 0x04000000u, 0x3ffffffeu};
   unsigned wrong = 0;

   for (unsigned t = 0; t < sizeof(at) / sizeof(at[0]); t++) {
      const uint32_t i = at[t];
      unsigned bad = 0;

      for (uint32_t w = 0; w < WORD(MEM_BYTES); w++)
         words[w] = GUARD;
      for (uint32_t w = 0; w < STORAGE_WORDS; w++)
         words[WORD(STORAGE_AT) + w] = w + 1;
      for (uint32_t w = 0; w < WORD(UNIFORM_BYTES); w++)
         words[WORD(UNIFORM_AT) + w] = UNIFORM_IS;
      VkCommandBuffer cb = begin();

      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(i), &i);
      vkCmdDispatch(cb, 1, 1, 1);
      run(cb);

      const uint32_t a = words[WORD(OUT_AT)], u = words[WORD(OUT_AT) + 1];

      bad += i < STORAGE_WORDS ? a != i + 1 : a > STORAGE_WORDS;
      bad += u != UNIFORM_IS && u;
      if (i < STORAGE_WORDS)
         bad += words[WORD(STORAGE_AT) + i] != WRITTEN;
      for (uint32_t w = 0; w < WORD(MEM_BYTES); w++) {
         const bool inside = (w >= WORD(STORAGE_AT) && w < WORD(STORAGE_AT) + STORAGE_WORDS) ||
                             (w >= WORD(UNIFORM_AT) && w < WORD(UNIFORM_AT + UNIFORM_BYTES)) ||
                             (w >= WORD(OUT_AT) && w < WORD(OUT_AT) + OUT_WORDS);

         bad += !inside && words[w] != GUARD;
      }
      printf("  storage[%#x]: read %#x, uniform %#x: %s\n", i, a, u, bad ? "WRONG" : "ok");
      wrong += bad;
   }
   return wrong;
}

static unsigned
vertex(void)
{
   /* a triangle under the diagonal, then one over all of the target */
   static const float pos[DRAW_VERTICES][4] = {{-1, -1, 0, 1}, {-1, 1, 0, 1}, {1, 1, 0, 1},
                                               {-1, -1, 0, 1}, {-1, 3, 0, 1}, {3, -1, 0, 1}};
   const VkBuffer vb = buffer(VERTEX_AT, 3 * VERTEX_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const VkBuffer ib = buffer(INDEX_AT, DRAW_VERTICES * sizeof(uint16_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   const VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                 .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {TARGET_PX, TARGET_PX, 1},
                                 .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                 .tiling = VK_IMAGE_TILING_LINEAR, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
   const VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
   VkMemoryRequirements req;
   VkDeviceMemory imem;
   VkSubresourceLayout sl;
   VkImage img;
   VkImageView view;
   void *map;

   memcpy((void *)&words[WORD(VERTEX_AT)], pos, sizeof(pos));
   for (uint32_t i = 0; i < DRAW_VERTICES; i++)
      ((volatile uint16_t *)&words[WORD(INDEX_AT)])[i] = (uint16_t)i;
   VK_OK(vkCreateImage(dev, &ii, NULL, &img));
   vkGetImageMemoryRequirements(dev, img, &req);
   const VkMemoryAllocateInfo mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size};

   VK_OK(vkAllocateMemory(dev, &mi, NULL, &imem));
   VK_OK(vkBindImageMemory(dev, img, imem, 0));
   VK_OK(vkMapMemory(dev, imem, 0, VK_WHOLE_SIZE, 0, &map));
   vkGetImageSubresourceLayout(dev, img, &sub, &sl);
   const VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
                                     .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ii.format,
                                     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};

   VK_OK(vkCreateImageView(dev, &vi, NULL, &view));
   const VkAttachmentDescription att = {
      .format = ii.format, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
   const VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription sp = {.colorAttachmentCount = 1, .pColorAttachments = &ref};
   const VkRenderPassCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                      .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sp};
   VkRenderPass rp;
   VkFramebuffer fb;
   VkPipelineLayout pl;
   VkPipeline pipe;

   VK_OK(vkCreateRenderPass(dev, &ri, NULL, &rp));
   const VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp,
                                       .attachmentCount = 1, .pAttachments = &view, .width = TARGET_PX,
                                       .height = TARGET_PX, .layers = 1};
   const VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};

   VK_OK(vkCreateFramebuffer(dev, &fi, NULL, &fb));
   VK_OK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
   const VkPipelineShaderStageCreateInfo stages[] = {
      stage(VK_SHADER_STAGE_VERTEX_BIT, spv_vert, sizeof(spv_vert)),
      stage(VK_SHADER_STAGE_FRAGMENT_BIT, spv_frag, sizeof(spv_frag))};
   const VkVertexInputBindingDescription vbd = {0, VERTEX_BYTES, VK_VERTEX_INPUT_RATE_VERTEX};
   const VkVertexInputAttributeDescription vad = {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
   const VkPipelineVertexInputStateCreateInfo vis = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = 1,
      .pVertexBindingDescriptions = &vbd, .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &vad};
   const VkPipelineInputAssemblyStateCreateInfo ias = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   const VkViewport vp = {0, 0, TARGET_PX, TARGET_PX, 0, 1};
   const VkRect2D area = {{0, 0}, {TARGET_PX, TARGET_PX}};
   const VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                  .viewportCount = 1, .pViewports = &vp, .scissorCount = 1,
                                                  .pScissors = &area};
   const VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f};
   const VkPipelineMultisampleStateCreateInfo ms = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   const VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
   const VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                    .attachmentCount = 1, .pAttachments = &cba};
   const VkGraphicsPipelineCreateInfo gi = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
      .pVertexInputState = &vis, .pInputAssemblyState = &ias, .pViewportState = &vps, .pRasterizationState = &rs,
      .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = pl, .renderPass = rp};

   VK_OK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gi, NULL, &pipe));
   unsigned wrong = 0;

   for (unsigned indexed = 0; indexed < 2; indexed++) {
      const VkClearValue clear = {0};
      const VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp,
                                         .framebuffer = fb, .renderArea = area, .clearValueCount = 1,
                                         .pClearValues = &clear};
      const VkDeviceSize zero = 0;
      VkCommandBuffer cb = begin();

      vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      vkCmdBindVertexBuffers(cb, 0, 1, &vb, &zero);
      vkCmdBindIndexBuffer(cb, ib, 0, VK_INDEX_TYPE_UINT16);
      if (indexed)
         vkCmdDrawIndexed(cb, DRAW_VERTICES, 1, 0, 0, 0);
      else
         vkCmdDraw(cb, DRAW_VERTICES, 1, 0, 0);
      vkCmdEndRenderPass(cb);
      run(cb);

      const uint8_t *px = (const uint8_t *)map + sl.offset;
      unsigned bad = 0;

      for (uint32_t y = 0; y < TARGET_PX; y++) {
         for (uint32_t x = 0; x < TARGET_PX; x++) {
            uint32_t v;

            memcpy(&v, px + y * sl.rowPitch + x * sizeof(v), sizeof(v));
            /* (the diagonal's own pixels are either's) */
            bad += x < y ? v != WHITE : x > y ? v != 0 : 0;
         }
      }
      printf("  %s draw past its vertices: %u pixels wrong\n", indexed ? "an indexed" : "a", bad);
      wrong += bad;
   }
   return wrong;
}

int
main(int argc, char **argv)
{
   const bool off = argc > 1 && !strcmp(argv[1], "off");
   const char *icd = getenv("SGXV_ICD");
   void *lib = dlopen(icd ? icd : "libvulkan_sgx.so", RTLD_NOW | RTLD_LOCAL);
   PFN_vkGetInstanceProcAddr gipa = lib ? (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr") : NULL;
   const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
   VkPhysicalDeviceFeatures has;
   VkInstance inst;
   VkPhysicalDevice pd;
   uint32_t n = 1;

   if (!gipa) {
      printf("RESULT FAIL %s\n", dlerror());
      return 1;
   }
   VK_OK(((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst));
#define LOAD(f)                                                                                        \
   if (!(f = (PFN_##f)gipa(inst, #f))) {                                                               \
      printf("RESULT FAIL no %s\n", #f);                                                               \
      return 1;                                                                                        \
   }
   FNS(LOAD)
   VK_OK(vkEnumeratePhysicalDevices(inst, &n, &pd));
   vkGetPhysicalDeviceFeatures(pd, &has);
   if (!has.robustBufferAccess) {
      printf("RESULT FAIL robustBufferAccess is not reported\n");
      return 1;
   }
   const float prio = 1.0f;
   const VkPhysicalDeviceFeatures on = {.robustBufferAccess = !off};
   const VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                       .pQueuePriorities = &prio};
   const VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                                  .pQueueCreateInfos = &qi, .pEnabledFeatures = &on};
   const VkCommandPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   const VkMemoryAllocateInfo mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = MEM_BYTES};

   VK_OK(vkCreateDevice(pd, &di, NULL, &dev));
   vkGetDeviceQueue(dev, 0, 0, &queue);
   VK_OK(vkCreateCommandPool(dev, &ci, NULL, &pool));
   VK_OK(vkAllocateMemory(dev, &mi, NULL, &mem));
   VK_OK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&words));

   const unsigned wrong = compute() + vertex();

   printf("RESULT robust%s %s\n", off ? " (off)" : "", wrong ? "FAIL" : "pass");
   return wrong != 0;
}
