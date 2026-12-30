/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_vkmrt544: several color attachments in the sgx Vulkan driver (sgxv_cmd.c "Several color
 * attachments"), one case a run:
 *   check N   N (1-4) B8G8R8A8 attachments of SIZE_PX x SIZE_PX and a D16 depth attachment, cleared
 *             to 0 and depth 1; quad A over the whole target at z 0.5, quad B over the left half
 *             nearer (z 0.25), quad C over the right half farther (z 0.75). Attachment k's color is
 *             (0.125 + 0.25 k, id, 1 - id, 1), id the quad's (A 0, B 1, C 0.5): the left half
 *             shows B, the right half A (C is behind A). Every pixel of every attachment is checked
 *   clear N   the N attachments cleared, no draw: to one color ("clear N same": one render with a
 *             PBE emit each) or to a color each, every pixel checked
 *   time N W FRAMES DRAWS  the render of check's state at W x W with DRAWS quads over the whole
 *             target (no depth test), FRAMES times, each submitted and waited for: the mean frame
 *             time in ms ("TIME n w draws ms")
 * Output: one RESULT line; exit 0 when the case passed.
 *
 * The loader isn't used: the program loads the ICD itself (SGXV_ICD, by default libvulkan_sgx.so on
 * the library path), as sgx_vk544 does.
 *
 * Build (armhf, musl):
 *   zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 -I<mesa>/include \
 *     mesa/tests/sgx_vkmrt544.c -Wl,--no-as-needed -ldl -o sgx_vkmrt544
 * The SPIR-V is glslc -O0 -mfmt=num of the GLSL in the comments.
 */

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DEFAULT_ICD    "libvulkan_sgx.so"
#define ATTACHMENTS_MAX 4u
#define SIZE_PX        64u
#define BYTES_PER_PX   4u
#define QUAD_VERTICES  6u
#define PUSH_DWORDS    4u
#define FENCE_WAIT_NS  10000000000ull
#define NS_PER_MS      1000000.0
/* the quads: x0, x1, z, id (push constants) */
#define QUAD_A_Z   0.5f
#define QUAD_B_Z   0.25f
#define QUAD_C_Z   0.75f
#define QUAD_B_ID  1.0f
#define QUAD_C_ID  0.5f
/* attachment k's red: RED_BASE + RED_STEP k */
#define RED_BASE   0.125f
#define RED_STEP   0.25f
/* a channel's byte off what was asked by at most this */
#define BYTE_SLACK 2
#define UNORM8_MAX 255.0f
/* the clear colors of the "clear" case (one each: a different green) */
#define CLEAR_GREEN_STEP 0.2f

/*
 * #version 450
 * layout(push_constant) uniform P { vec4 r; } pc;
 * void main()
 * {
 *    int i = gl_VertexIndex;
 *    float x = (i == 1 || i == 2 || i == 4) ? pc.r.y : pc.r.x;
 *    float y = (i == 2 || i == 4 || i == 5) ? 1.0 : -1.0;
 *    gl_Position = vec4(x, y, pc.r.z, 1.0);
 * }
 */
static const uint32_t spv_quad_vert[] = {
   0x07230203,0x00010000,0x000d000b,0x00000046,
   0x00000000,0x00020011,0x00000001,0x0006000b,
   0x00000001,0x4c534c47,0x6474732e,0x3035342e,
   0x00000000,0x0003000e,0x00000000,0x00000001,
   0x0007000f,0x00000000,0x00000004,0x6e69616d,
   0x00000000,0x0000000a,0x0000003d,0x00030003,
   0x00000002,0x000001c2,0x000a0004,0x475f4c47,
   0x4c474f4f,0x70635f45,0x74735f70,0x5f656c79,
   0x656e696c,0x7269645f,0x69746365,0x00006576,
   0x00080004,0x475f4c47,0x4c474f4f,0x6e695f45,
   0x64756c63,0x69645f65,0x74636572,0x00657669,
   0x00040005,0x00000004,0x6e69616d,0x00000000,
   0x00030005,0x00000008,0x00000069,0x00060005,
   0x0000000a,0x565f6c67,0x65747265,0x646e4978,
   0x00007865,0x00030005,0x0000000e,0x00000078,
   0x00030005,0x0000001f,0x00000050,0x00040006,
   0x0000001f,0x00000000,0x00000072,0x00030005,
   0x00000021,0x00006370,0x00030005,0x0000002d,
   0x00000079,0x00060005,0x0000003b,0x505f6c67,
   0x65567265,0x78657472,0x00000000,0x00060006,
   0x0000003b,0x00000000,0x505f6c67,0x7469736f,
   0x006e6f69,0x00070006,0x0000003b,0x00000001,
   0x505f6c67,0x746e696f,0x657a6953,0x00000000,
   0x00070006,0x0000003b,0x00000002,0x435f6c67,
   0x4470696c,0x61747369,0x0065636e,0x00070006,
   0x0000003b,0x00000003,0x435f6c67,0x446c6c75,
   0x61747369,0x0065636e,0x00030005,0x0000003d,
   0x00000000,0x00040047,0x0000000a,0x0000000b,
   0x0000002a,0x00030047,0x0000001f,0x00000002,
   0x00050048,0x0000001f,0x00000000,0x00000023,
   0x00000000,0x00030047,0x0000003b,0x00000002,
   0x00050048,0x0000003b,0x00000000,0x0000000b,
   0x00000000,0x00050048,0x0000003b,0x00000001,
   0x0000000b,0x00000001,0x00050048,0x0000003b,
   0x00000002,0x0000000b,0x00000003,0x00050048,
   0x0000003b,0x00000003,0x0000000b,0x00000004,
   0x00020013,0x00000002,0x00030021,0x00000003,
   0x00000002,0x00040015,0x00000006,0x00000020,
   0x00000001,0x00040020,0x00000007,0x00000007,
   0x00000006,0x00040020,0x00000009,0x00000001,
   0x00000006,0x0004003b,0x00000009,0x0000000a,
   0x00000001,0x00030016,0x0000000c,0x00000020,
   0x00040020,0x0000000d,0x00000007,0x0000000c,
   0x0004002b,0x00000006,0x00000010,0x00000001,
   0x00020014,0x00000011,0x0004002b,0x00000006,
   0x00000014,0x00000002,0x0004002b,0x00000006,
   0x00000018,0x00000004,0x00040017,0x0000001e,
   0x0000000c,0x00000004,0x0003001e,0x0000001f,
   0x0000001e,0x00040020,0x00000020,0x00000009,
   0x0000001f,0x0004003b,0x00000020,0x00000021,
   0x00000009,0x0004002b,0x00000006,0x00000022,
   0x00000000,0x00040015,0x00000023,0x00000020,
   0x00000000,0x0004002b,0x00000023,0x00000024,
   0x00000001,0x00040020,0x00000025,0x00000009,
   0x0000000c,0x0004002b,0x00000023,0x00000029,
   0x00000000,0x0004002b,0x00000006,0x00000034,
   0x00000005,0x0004002b,0x0000000c,0x00000037,
   0x3f800000,0x0004002b,0x0000000c,0x00000038,
   0xbf800000,0x0004001c,0x0000003a,0x0000000c,
   0x00000024,0x0006001e,0x0000003b,0x0000001e,
   0x0000000c,0x0000003a,0x0000003a,0x00040020,
   0x0000003c,0x00000003,0x0000003b,0x0004003b,
   0x0000003c,0x0000003d,0x00000003,0x0004002b,
   0x00000023,0x00000040,0x00000002,0x00040020,
   0x00000044,0x00000003,0x0000001e,0x00050036,
   0x00000002,0x00000004,0x00000000,0x00000003,
   0x000200f8,0x00000005,0x0004003b,0x00000007,
   0x00000008,0x00000007,0x0004003b,0x0000000d,
   0x0000000e,0x00000007,0x0004003b,0x0000000d,
   0x0000001b,0x00000007,0x0004003b,0x0000000d,
   0x0000002d,0x00000007,0x0004003d,0x00000006,
   0x0000000b,0x0000000a,0x0003003e,0x00000008,
   0x0000000b,0x0004003d,0x00000006,0x0000000f,
   0x00000008,0x000500aa,0x00000011,0x00000012,
   0x0000000f,0x00000010,0x0004003d,0x00000006,
   0x00000013,0x00000008,0x000500aa,0x00000011,
   0x00000015,0x00000013,0x00000014,0x000500a6,
   0x00000011,0x00000016,0x00000012,0x00000015,
   0x0004003d,0x00000006,0x00000017,0x00000008,
   0x000500aa,0x00000011,0x00000019,0x00000017,
   0x00000018,0x000500a6,0x00000011,0x0000001a,
   0x00000016,0x00000019,0x000300f7,0x0000001d,
   0x00000000,0x000400fa,0x0000001a,0x0000001c,
   0x00000028,0x000200f8,0x0000001c,0x00060041,
   0x00000025,0x00000026,0x00000021,0x00000022,
   0x00000024,0x0004003d,0x0000000c,0x00000027,
   0x00000026,0x0003003e,0x0000001b,0x00000027,
   0x000200f9,0x0000001d,0x000200f8,0x00000028,
   0x00060041,0x00000025,0x0000002a,0x00000021,
   0x00000022,0x00000029,0x0004003d,0x0000000c,
   0x0000002b,0x0000002a,0x0003003e,0x0000001b,
   0x0000002b,0x000200f9,0x0000001d,0x000200f8,
   0x0000001d,0x0004003d,0x0000000c,0x0000002c,
   0x0000001b,0x0003003e,0x0000000e,0x0000002c,
   0x0004003d,0x00000006,0x0000002e,0x00000008,
   0x000500aa,0x00000011,0x0000002f,0x0000002e,
   0x00000014,0x0004003d,0x00000006,0x00000030,
   0x00000008,0x000500aa,0x00000011,0x00000031,
   0x00000030,0x00000018,0x000500a6,0x00000011,
   0x00000032,0x0000002f,0x00000031,0x0004003d,
   0x00000006,0x00000033,0x00000008,0x000500aa,
   0x00000011,0x00000035,0x00000033,0x00000034,
   0x000500a6,0x00000011,0x00000036,0x00000032,
   0x00000035,0x000600a9,0x0000000c,0x00000039,
   0x00000036,0x00000037,0x00000038,0x0003003e,
   0x0000002d,0x00000039,0x0004003d,0x0000000c,
   0x0000003e,0x0000000e,0x0004003d,0x0000000c,
   0x0000003f,0x0000002d,0x00060041,0x00000025,
   0x00000041,0x00000021,0x00000022,0x00000040,
   0x0004003d,0x0000000c,0x00000042,0x00000041,
   0x00070050,0x0000001e,0x00000043,0x0000003e,
   0x0000003f,0x00000042,0x00000037,0x00050041,
   0x00000044,0x00000045,0x0000003d,0x00000022,
   0x0003003e,0x00000045,0x00000043,0x000100fd,
   0x00010038
};

/*
 * #version 450
 * layout(push_constant) uniform P { vec4 r; } pc;
 * layout(location = 0) out vec4 o0;
 * layout(location = 1) out vec4 o1;
 * layout(location = 2) out vec4 o2;
 * layout(location = 3) out vec4 o3;
 * void main()
 * {
 *    float id = pc.r.w;
 *    o0 = vec4(0.125, id, 1.0 - id, 1.0);
 *    o1 = vec4(0.375, id, 1.0 - id, 1.0);
 *    o2 = vec4(0.625, id, 1.0 - id, 1.0);
 *    o3 = vec4(0.875, id, 1.0 - id, 1.0);
 * }
 */
static const uint32_t spv_mrt_frag[] = {
   0x07230203,0x00010000,0x000d000b,0x0000002e,
   0x00000000,0x00020011,0x00000001,0x0006000b,
   0x00000001,0x4c534c47,0x6474732e,0x3035342e,
   0x00000000,0x0003000e,0x00000000,0x00000001,
   0x0009000f,0x00000004,0x00000004,0x6e69616d,
   0x00000000,0x00000015,0x0000001c,0x00000022,
   0x00000028,0x00030010,0x00000004,0x00000007,
   0x00030003,0x00000002,0x000001c2,0x000a0004,
   0x475f4c47,0x4c474f4f,0x70635f45,0x74735f70,
   0x5f656c79,0x656e696c,0x7269645f,0x69746365,
   0x00006576,0x00080004,0x475f4c47,0x4c474f4f,
   0x6e695f45,0x64756c63,0x69645f65,0x74636572,
   0x00657669,0x00040005,0x00000004,0x6e69616d,
   0x00000000,0x00030005,0x00000008,0x00006469,
   0x00030005,0x0000000a,0x00000050,0x00040006,
   0x0000000a,0x00000000,0x00000072,0x00030005,
   0x0000000c,0x00006370,0x00030005,0x00000015,
   0x0000306f,0x00030005,0x0000001c,0x0000316f,
   0x00030005,0x00000022,0x0000326f,0x00030005,
   0x00000028,0x0000336f,0x00030047,0x0000000a,
   0x00000002,0x00050048,0x0000000a,0x00000000,
   0x00000023,0x00000000,0x00040047,0x00000015,
   0x0000001e,0x00000000,0x00040047,0x0000001c,
   0x0000001e,0x00000001,0x00040047,0x00000022,
   0x0000001e,0x00000002,0x00040047,0x00000028,
   0x0000001e,0x00000003,0x00020013,0x00000002,
   0x00030021,0x00000003,0x00000002,0x00030016,
   0x00000006,0x00000020,0x00040020,0x00000007,
   0x00000007,0x00000006,0x00040017,0x00000009,
   0x00000006,0x00000004,0x0003001e,0x0000000a,
   0x00000009,0x00040020,0x0000000b,0x00000009,
   0x0000000a,0x0004003b,0x0000000b,0x0000000c,
   0x00000009,0x00040015,0x0000000d,0x00000020,
   0x00000001,0x0004002b,0x0000000d,0x0000000e,
   0x00000000,0x00040015,0x0000000f,0x00000020,
   0x00000000,0x0004002b,0x0000000f,0x00000010,
   0x00000003,0x00040020,0x00000011,0x00000009,
   0x00000006,0x00040020,0x00000014,0x00000003,
   0x00000009,0x0004003b,0x00000014,0x00000015,
   0x00000003,0x0004002b,0x00000006,0x00000016,
   0x3e000000,0x0004002b,0x00000006,0x00000018,
   0x3f800000,0x0004003b,0x00000014,0x0000001c,
   0x00000003,0x0004002b,0x00000006,0x0000001d,
   0x3ec00000,0x0004003b,0x00000014,0x00000022,
   0x00000003,0x0004002b,0x00000006,0x00000023,
   0x3f200000,0x0004003b,0x00000014,0x00000028,
   0x00000003,0x0004002b,0x00000006,0x00000029,
   0x3f600000,0x00050036,0x00000002,0x00000004,
   0x00000000,0x00000003,0x000200f8,0x00000005,
   0x0004003b,0x00000007,0x00000008,0x00000007,
   0x00060041,0x00000011,0x00000012,0x0000000c,
   0x0000000e,0x00000010,0x0004003d,0x00000006,
   0x00000013,0x00000012,0x0003003e,0x00000008,
   0x00000013,0x0004003d,0x00000006,0x00000017,
   0x00000008,0x0004003d,0x00000006,0x00000019,
   0x00000008,0x00050083,0x00000006,0x0000001a,
   0x00000018,0x00000019,0x00070050,0x00000009,
   0x0000001b,0x00000016,0x00000017,0x0000001a,
   0x00000018,0x0003003e,0x00000015,0x0000001b,
   0x0004003d,0x00000006,0x0000001e,0x00000008,
   0x0004003d,0x00000006,0x0000001f,0x00000008,
   0x00050083,0x00000006,0x00000020,0x00000018,
   0x0000001f,0x00070050,0x00000009,0x00000021,
   0x0000001d,0x0000001e,0x00000020,0x00000018,
   0x0003003e,0x0000001c,0x00000021,0x0004003d,
   0x00000006,0x00000024,0x00000008,0x0004003d,
   0x00000006,0x00000025,0x00000008,0x00050083,
   0x00000006,0x00000026,0x00000018,0x00000025,
   0x00070050,0x00000009,0x00000027,0x00000023,
   0x00000024,0x00000026,0x00000018,0x0003003e,
   0x00000022,0x00000027,0x0004003d,0x00000006,
   0x0000002a,0x00000008,0x0004003d,0x00000006,
   0x0000002b,0x00000008,0x00050083,0x00000006,
   0x0000002c,0x00000018,0x0000002b,0x00070050,
   0x00000009,0x0000002d,0x00000029,0x0000002a,
   0x0000002c,0x00000018,0x0003003e,0x00000028,
   0x0000002d,0x000100fd,0x00010038
};

static PFN_vkGetInstanceProcAddr gipa;

#define INSTANCE_FNS(X)                                                                  \
   X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties)        \
   X(GetPhysicalDeviceMemoryProperties) X(CreateDevice) X(GetDeviceProcAddr)
#define DEVICE_FNS(X)                                                                    \
   X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(CreateCommandPool)            \
   X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer)                \
   X(EndCommandBuffer) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements)     \
   X(AllocateMemory) X(FreeMemory) X(BindImageMemory) X(CreateImageView)                \
   X(DestroyImageView) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements)  \
   X(BindBufferMemory) X(MapMemory) X(CreateRenderPass) X(DestroyRenderPass)            \
   X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateShaderModule)                     \
   X(DestroyShaderModule) X(CreatePipelineLayout) X(DestroyPipelineLayout)              \
   X(CreateGraphicsPipelines) X(DestroyPipeline) X(CmdBeginRenderPass)                  \
   X(CmdEndRenderPass) X(CmdPipelineBarrier) X(CmdCopyImageToBuffer) X(CmdBindPipeline) \
   X(CmdDraw) X(QueueSubmit) X(CreateFence) X(DestroyFence) X(WaitForFences)            \
   X(ResetFences) X(CmdPushConstants) X(ResetCommandBuffer)

#define DECLARE(n) static PFN_vk##n vk##n;
INSTANCE_FNS(DECLARE)
DEVICE_FNS(DECLARE)
static PFN_vkCreateInstance vkCreateInstance;

#define VK_OK(call)                                                                      \
   do {                                                                                  \
      VkResult r_ = (call);                                                              \
      if (r_ != VK_SUCCESS) {                                                            \
         printf("RESULT FAIL (%s: VkResult %d)\n", #call, r_);                            \
         exit(1);                                                                        \
      }                                                                                  \
   } while (0)

static VkInstance inst;
static VkPhysicalDevice pdev;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties memprops;
static VkCommandPool pool;
static VkCommandBuffer cb;
static VkFence fence;

static void
setup(void)
{
   const char *path = getenv("SGXV_ICD") ? getenv("SGXV_ICD") : DEFAULT_ICD;
   void *icd = dlopen(path, RTLD_NOW | RTLD_LOCAL);
   uint32_t n = 1;

   if (!icd || !(gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr"))) {
      printf("RESULT FAIL (no ICD %s)\n", path);
      exit(1);
   }
   vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                  .pApplicationName = "sgx_vkmrt544",
                                  .apiVersion = VK_API_VERSION_1_0};
   const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                     .pApplicationInfo = &app};
   VK_OK(vkCreateInstance(&ici, NULL, &inst));
#define LOAD_I(f) vk##f = (PFN_vk##f)gipa(inst, "vk" #f);
   INSTANCE_FNS(LOAD_I)
   VK_OK(vkEnumeratePhysicalDevices(inst, &n, &pdev));
   vkGetPhysicalDeviceMemoryProperties(pdev, &memprops);
   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                        .queueCount = 1, .pQueuePriorities = &prio};
   const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                   .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   VK_OK(vkCreateDevice(pdev, &dci, NULL, &dev));
#define LOAD_D(f) vk##f = (PFN_vk##f)vkGetDeviceProcAddr(dev, "vk" #f);
   DEVICE_FNS(LOAD_D)
   vkGetDeviceQueue(dev, 0, 0, &queue);
   const VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VK_OK(vkCreateCommandPool(dev, &pci, NULL, &pool));
   const VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                           .commandPool = pool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                           .commandBufferCount = 1};
   VK_OK(vkAllocateCommandBuffers(dev, &ai, &cb));
   const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VK_OK(vkCreateFence(dev, &fci, NULL, &fence));
}

static VkDeviceMemory
memory(VkMemoryRequirements req, VkMemoryPropertyFlags flags)
{
   VkDeviceMemory m;

   for (uint32_t i = 0; i < memprops.memoryTypeCount; i++) {
      if ((req.memoryTypeBits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & flags) == flags) {
         const VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                           .allocationSize = req.size, .memoryTypeIndex = i};
         VK_OK(vkAllocateMemory(dev, &mai, NULL, &m));
         return m;
      }
   }
   printf("RESULT FAIL (no memory type)\n");
   exit(1);
}

struct target {
   VkImage img;
   VkImageView view;
};

static struct target
image(VkFormat fmt, uint32_t w, VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
   struct target t;
   const VkImageCreateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
      .extent = {w, w, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
   VkMemoryRequirements req;

   VK_OK(vkCreateImage(dev, &ci, NULL, &t.img));
   vkGetImageMemoryRequirements(dev, t.img, &req);
   VK_OK(vkBindImageMemory(dev, t.img, memory(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0));
   const VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                      .image = t.img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                      .subresourceRange = {aspect, 0, 1, 0, 1}};
   VK_OK(vkCreateImageView(dev, &vci, NULL, &t.view));
   return t;
}

static VkShaderModule
module(const uint32_t *code, size_t bytes)
{
   VkShaderModule m;
   const VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                        .codeSize = bytes, .pCode = code};

   VK_OK(vkCreateShaderModule(dev, &ci, NULL, &m));
   return m;
}

static unsigned n_att;
static uint32_t size_px;
static struct target colors[ATTACHMENTS_MAX], depth;
static VkRenderPass rp;
static VkFramebuffer fb;
static VkPipelineLayout layout;
static VkPipeline pipe;

/* the render pass and framebuffer; with_depth: and the pipeline's depth test */
static void
render_objects(bool with_depth, bool depth_test)
{
   VkAttachmentDescription ad[ATTACHMENTS_MAX + 1];
   VkAttachmentReference cr[ATTACHMENTS_MAX];
   const VkAttachmentReference dr = {n_att, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   VkImageView views[ATTACHMENTS_MAX + 1];

   for (unsigned k = 0; k < n_att; k++) {
      colors[k] = image(VK_FORMAT_B8G8R8A8_UNORM, size_px,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT);
      ad[k] = (VkAttachmentDescription){
         .format = VK_FORMAT_B8G8R8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
      cr[k] = (VkAttachmentReference){k, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      views[k] = colors[k].view;
   }
   if (with_depth) {
      depth = image(VK_FORMAT_D16_UNORM, size_px, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT);
      ad[n_att] = (VkAttachmentDescription){
         .format = VK_FORMAT_D16_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
      views[n_att] = depth.view;
   }
   const VkSubpassDescription sp = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    .colorAttachmentCount = n_att, .pColorAttachments = cr,
                                    .pDepthStencilAttachment = with_depth ? &dr : NULL};
   const VkRenderPassCreateInfo rci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                       .attachmentCount = n_att + with_depth, .pAttachments = ad,
                                       .subpassCount = 1, .pSubpasses = &sp};
   VK_OK(vkCreateRenderPass(dev, &rci, NULL, &rp));
   const VkFramebufferCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                        .renderPass = rp, .attachmentCount = n_att + with_depth,
                                        .pAttachments = views, .width = size_px, .height = size_px,
                                        .layers = 1};
   VK_OK(vkCreateFramebuffer(dev, &fci, NULL, &fb));

   const VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                    PUSH_DWORDS * sizeof(float)};
   const VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                           .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
   VK_OK(vkCreatePipelineLayout(dev, &lci, NULL, &layout));
   const VkPipelineShaderStageCreateInfo st[2] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
       .module = module(spv_quad_vert, sizeof(spv_quad_vert)), .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
       .module = module(spv_mrt_frag, sizeof(spv_mrt_frag)), .pName = "main"},
   };
   const VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   const VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   const VkViewport vp = {0, 0, (float)size_px, (float)size_px, 0, 1};
   const VkRect2D sc = {{0, 0}, {size_px, size_px}};
   const VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                 .viewportCount = 1, .pViewports = &vp,
                                                 .scissorCount = 1, .pScissors = &sc};
   const VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
   const VkPipelineMultisampleStateCreateInfo ms = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   const VkPipelineDepthStencilStateCreateInfo ds = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = depth_test, .depthWriteEnable = depth_test,
      .depthCompareOp = VK_COMPARE_OP_LESS};
   VkPipelineColorBlendAttachmentState cba[ATTACHMENTS_MAX];

   for (unsigned k = 0; k < n_att; k++)
      cba[k] = (VkPipelineColorBlendAttachmentState){.colorWriteMask = 0xf};
   const VkPipelineColorBlendStateCreateInfo cbs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = n_att,
      .pAttachments = cba};
   const VkGraphicsPipelineCreateInfo gci = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
      .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
      .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = with_depth ? &ds : NULL,
      .pColorBlendState = &cbs, .layout = layout, .renderPass = rp};
   VK_OK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &pipe));
}

static void
quad(float x0, float x1, float z, float id)
{
   const float pc[PUSH_DWORDS] = {x0, x1, z, id};

   vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
   vkCmdDraw(cb, QUAD_VERTICES, 1, 0, 0);
}

static void
submit_wait(void)
{
   const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                            .pCommandBuffers = &cb};

   VK_OK(vkResetFences(dev, 1, &fence));
   VK_OK(vkQueueSubmit(queue, 1, &si, fence));
   VK_OK(vkWaitForFences(dev, 1, &fence, VK_TRUE, FENCE_WAIT_NS));
}

/* the attachments read back into one host buffer, attachment k at k * size_px^2 pixels */
static const uint32_t *
read_back(void)
{
   const VkDeviceSize one = (VkDeviceSize)size_px * size_px * BYTES_PER_PX;
   const VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = one * n_att,
                                   .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   VkBuffer buf;
   VkMemoryRequirements req;
   void *map;

   VK_OK(vkCreateBuffer(dev, &bci, NULL, &buf));
   vkGetBufferMemoryRequirements(dev, buf, &req);
   VkDeviceMemory mem = memory(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

   VK_OK(vkBindBufferMemory(dev, buf, mem, 0));
   const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

   VK_OK(vkResetCommandBuffer(cb, 0));
   VK_OK(vkBeginCommandBuffer(cb, &bi));
   for (unsigned k = 0; k < n_att; k++) {
      const VkBufferImageCopy r = {.bufferOffset = one * k,
                                   .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .imageExtent = {size_px, size_px, 1}};

      vkCmdCopyImageToBuffer(cb, colors[k].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &r);
   }
   VK_OK(vkEndCommandBuffer(cb));
   submit_wait();
   VK_OK(vkMapMemory(dev, mem, 0, one * n_att, 0, &map));
   return map;
}

static uint32_t
bgra(float r, float g, float b, float a)
{
   return (uint32_t)(a * UNORM8_MAX + 0.5f) << 24 | (uint32_t)(r * UNORM8_MAX + 0.5f) << 16 |
          (uint32_t)(g * UNORM8_MAX + 0.5f) << 8 | (uint32_t)(b * UNORM8_MAX + 0.5f);
}

static bool
near(uint32_t a, uint32_t b)
{
   for (unsigned s = 0; s < 32; s += 8) {
      const int d = (int)((a >> s) & 0xff) - (int)((b >> s) & 0xff);

      if (d > BYTE_SLACK || d < -BYTE_SLACK)
         return false;
   }
   return true;
}

/* pixels of attachment k not what want(k, x) says: counted, the first said */
static unsigned
judge(const uint32_t *px, uint32_t (*want)(unsigned k, uint32_t x))
{
   unsigned bad = 0;

   for (unsigned k = 0; k < n_att; k++) {
      for (uint32_t y = 0; y < size_px; y++) {
         for (uint32_t x = 0; x < size_px; x++) {
            const uint32_t got = px[((size_t)k * size_px + y) * size_px + x], w = want(k, x);

            if (!near(got, w) && !bad++)
               printf("attachment %u (%u, %u): %08x, not %08x\n", k, x, y, got, w);
         }
      }
   }
   return bad;
}

static uint32_t
want_check(unsigned k, uint32_t x)
{
   const float id = x < size_px / 2 ? QUAD_B_ID : 0.0f;

   return bgra(RED_BASE + RED_STEP * k, id, 1.0f - id, 1.0f);
}

static bool clear_same;

static uint32_t
want_clear(unsigned k, uint32_t x)
{
   (void)x;
   return bgra(RED_BASE + RED_STEP * k * !clear_same, clear_same ? 0.0f : CLEAR_GREEN_STEP * k, 1.0f, 1.0f);
}

static void
begin(void)
{
   VkClearValue cv[ATTACHMENTS_MAX + 1];
   const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

   for (unsigned k = 0; k < n_att; k++) {
      const uint32_t w = want_clear(k, 0);

      cv[k].color = (VkClearColorValue){{((w >> 16) & 0xff) / UNORM8_MAX, ((w >> 8) & 0xff) / UNORM8_MAX,
                                         (w & 0xff) / UNORM8_MAX, 1.0f}};
   }
   cv[n_att].depthStencil = (VkClearDepthStencilValue){1.0f, 0};
   const VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = rp, .framebuffer = fb,
                                      .renderArea = {{0, 0}, {size_px, size_px}},
                                      .clearValueCount = n_att + 1, .pClearValues = cv};

   VK_OK(vkResetCommandBuffer(cb, 0));
   VK_OK(vkBeginCommandBuffer(cb, &bi));
   vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
}

static void
end(void)
{
   vkCmdEndRenderPass(cb);
   VK_OK(vkEndCommandBuffer(cb));
   submit_wait();
}

int
main(int argc, char **argv)
{
   const char *c = argc > 1 ? argv[1] : "check";
   unsigned bad = 0;

   n_att = argc > 2 ? (unsigned)atoi(argv[2]) : 2;
   if (!n_att || n_att > ATTACHMENTS_MAX) {
      printf("RESULT FAIL (1 to %u attachments)\n", ATTACHMENTS_MAX);
      return 1;
   }
   setup();
   if (!strcmp(c, "check")) {
      size_px = SIZE_PX;
      render_objects(true, true);
      begin();
      quad(-1.0f, 1.0f, QUAD_A_Z, 0.0f);
      quad(-1.0f, 0.0f, QUAD_B_Z, QUAD_B_ID);
      quad(0.0f, 1.0f, QUAD_C_Z, QUAD_C_ID);
      end();
      bad = judge(read_back(), want_check);
   } else if (!strcmp(c, "clear")) {
      size_px = SIZE_PX;
      clear_same = argc > 3 && !strcmp(argv[3], "same");
      render_objects(false, false);
      begin();
      end();
      bad = judge(read_back(), want_clear);
   } else if (!strcmp(c, "time") && argc > 5) {
      size_px = (uint32_t)atoi(argv[3]);
      const unsigned frames = (unsigned)atoi(argv[4]), draws = (unsigned)atoi(argv[5]);
      struct timespec t0, t1;

      render_objects(true, false);
      for (unsigned f = 0; f <= frames; f++) {
         /* (the first frame makes the programs: not timed) */
         if (f == 1)
            clock_gettime(CLOCK_MONOTONIC, &t0);
         begin();
         for (unsigned d = 0; d < draws; d++)
            quad(-1.0f, 1.0f, QUAD_A_Z, (float)d / draws);
         end();
      }
      clock_gettime(CLOCK_MONOTONIC, &t1);
      printf("TIME %u %u %u %.3f\n", n_att, size_px, draws,
             ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / NS_PER_MS / (frames ? frames : 1));
   } else {
      printf("RESULT FAIL (cases: check N, clear N [same], time N W FRAMES DRAWS)\n");
      return 1;
   }
   vkDeviceWaitIdle(dev);
   printf("RESULT %s %s %u (%u pixels wrong)\n", bad ? "FAIL" : "PASS", c, n_att, bad);
   return bad != 0;
}
