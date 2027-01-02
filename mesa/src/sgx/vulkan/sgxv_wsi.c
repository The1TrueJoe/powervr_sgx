/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Presentation through Mesa's common WSI. The GPU renders and shares through
 * dma-bufs; it has no display of its own. A swapchain image is one of the
 * driver's ROWS images (linear rows of whole tiles, sgxv_image.c) in
 * contiguous memory, exported as a dma-buf: a Wayland compositor imports it
 * (linux-dmabuf, the implicit modifier, as the GL driver's EGL buffers), and
 * VK_KHR_display hands it to the display device's KMS node, which scans it
 * out where it lies. A submit kicks its renders and returns (sgxv_device.c
 * queue_submit); its semaphores and fences follow the GPU, and the winsys adds
 * the render's fence to a shared image's dma-buf, so the compositor or the
 * display's commit waits for it.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <linux/sync_file.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "util/log.h"
#include "util/bitscan.h"
#include "util/simple_mtx.h"
#include "util/u_debug.h"
#include "vk_instance.h"

#include "util/os_time.h"
#include "wsi_common.h"
#include "wsi_common_private.h"
#include "wsi_common_entrypoints.h"
#include "vk_device.h"
#include "vk_queue.h"

#include "sgxv_private.h"

/* the DRM devices looked through for a display */
#define SGXV_DRM_DEVICES_MAX 8

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
wsi_proc_addr(VkPhysicalDevice physicalDevice, const char *pName)
{
   VK_FROM_HANDLE(sgxv_physical_device, pdev, physicalDevice);

   return vk_instance_get_proc_addr_unchecked(pdev->vk.instance, pName);
}

/* Every display device takes this GPU's buffers: the GPU has none of its own
 * to compare with, and its buffers are linear dma-bufs a display imports */
static bool
can_present_on_device(VkPhysicalDevice pdevice, int fd)
{
   return true;
}

VkResult
sgxv_wsi_init(struct sgxv_physical_device *pdev)
{
   VkResult r = wsi_device_init(
      &pdev->wsi, sgxv_physical_device_to_handle(pdev), wsi_proc_addr,
      &pdev->vk.instance->alloc, pdev->display_fd, NULL,
      &(struct wsi_device_options){.sw_device = false});

   if (r != VK_SUCCESS)
      return r;
   pdev->wsi.can_present_on_device = can_present_on_device;
   pdev->vk.wsi_device = &pdev->wsi;
   return VK_SUCCESS;
}

void
sgxv_wsi_finish(struct sgxv_physical_device *pdev)
{
   pdev->vk.wsi_device = NULL;
   wsi_device_finish(&pdev->wsi, &pdev->vk.instance->alloc);
}

static bool
has_connected_connector(int fd)
{
   drmModeResPtr res = drmModeGetResources(fd);
   bool yes = false;

   if (!res)
      return false;
   for (int c = 0; c < res->count_connectors && !yes; c++) {
      drmModeConnectorPtr conn = drmModeGetConnector(fd, res->connectors[c]);

      if (conn) {
         yes = conn->connection == DRM_MODE_CONNECTED;
         drmModeFreeConnector(conn);
      }
   }
   drmModeFreeResources(res);
   return yes;
}

/* the processes holding the node open, named in the log: one of them is the DRM master that keeps
 * VK_KHR_display from listing any display */
#define SGXV_PROC_PATH_MAX 288u
#define SGXV_PROC_COMM_MAX 64u

static void
log_node_holders(const char *node)
{
   DIR *proc = opendir("/proc");
   struct dirent *p;
   char self[SGXV_PROC_COMM_MAX];

   if (!proc)
      return;
   snprintf(self, sizeof(self), "%d", (int)getpid());
   while ((p = readdir(proc))) {
      char path[SGXV_PROC_PATH_MAX], link[SGXV_PROC_PATH_MAX], comm[SGXV_PROC_COMM_MAX] = "";
      DIR *fds;
      struct dirent *f;

      if (p->d_name[0] < '0' || p->d_name[0] > '9' || !strcmp(p->d_name, self))
         continue;
      snprintf(path, sizeof(path), "/proc/%s/fd", p->d_name);
      fds = opendir(path);
      if (!fds)
         continue;
      while ((f = readdir(fds))) {
         ssize_t len;

         snprintf(path, sizeof(path), "/proc/%s/fd/%s", p->d_name, f->d_name);
         len = readlink(path, link, sizeof(link) - 1);
         if (len <= 0)
            continue;
         link[len] = 0;
         if (strcmp(link, node))
            continue;
         snprintf(path, sizeof(path), "/proc/%s/comm", p->d_name);
         FILE *c = fopen(path, "r");

         if (c) {
            if (fgets(comm, sizeof(comm), c))
               comm[strcspn(comm, "\n")] = 0;
            fclose(c);
         }
         mesa_logw("sgxv: %s is open in pid %s (%s)", node, p->d_name, comm);
         break;
      }
      closedir(fds);
   }
   closedir(proc);
}

int
sgxv_wsi_open_display(const struct vk_instance *instance)
{
   drmDevicePtr devs[SGXV_DRM_DEVICES_MAX];
   int n, fd = -1;

   /* only VK_KHR_display uses it: KMS master is the compositor's otherwise */
   if (!instance->enabled_extensions.KHR_display)
      return -1;
   n = drmGetDevices2(0, devs, SGXV_DRM_DEVICES_MAX);
   for (int i = 0; i < n && fd < 0; i++) {
      if (!(devs[i]->available_nodes & (1 << DRM_NODE_PRIMARY)))
         continue;
      fd = open(devs[i]->nodes[DRM_NODE_PRIMARY], O_RDWR | O_CLOEXEC);
      if (fd < 0)
         continue;
      if (!drmIsKMS(fd) || !has_connected_connector(fd)) {
         close(fd);
         fd = -1;
         continue;
      }
      mesa_logi("sgxv: VK_KHR_display on %s", devs[i]->nodes[DRM_NODE_PRIMARY]);
      /* the common WSI lists no display without DRM master: the first opener of a node gets it,
       * so another process holds it; it may have dropped it, so ask once */
      if (!drmIsMaster(fd) && drmSetMaster(fd)) {
         mesa_logw("sgxv: %s: another process is the DRM master (a compositor, a KMS program, a "
                   "stopped one): VK_KHR_display lists no display",
                   devs[i]->nodes[DRM_NODE_PRIMARY]);
         log_node_holders(devs[i]->nodes[DRM_NODE_PRIMARY]);
      }
   }
   if (n > 0)
      drmFreeDevices(devs, n);
   return fd;
}

/*
 * Frames saved as they are presented, for a check of what reached the display:
 * SGXV_FRAME_DUMP=prefix writes every SGXV_FRAME_DUMP_EVERY'th presented image (default
 * SGXV_FRAME_DUMP_EVERY_DEFAULT) as prefix-NNNN.ppm, at most SGXV_FRAME_DUMP_MAX of them
 * (default SGXV_FRAME_DUMP_MAX_DEFAULT). The renders in flight are waited for first, so the
 * image is whole when it is read (a dump costs that wait and the read).
 *
 * SGXV_FRAME_DUMP_AT=acquire saves an image when the application next acquires it instead, as
 * prefix-NNNN.ppm with NNNN the number of its present: the display has let it go by then, so
 * it is the frame that was shown, and nothing waits for the GPU (the frames in flight stay in
 * flight; the read still costs its time). The last images presented are never saved.
 */
#define SGXV_FRAME_DUMP_EVERY_DEFAULT 60u
#define SGXV_FRAME_DUMP_MAX_DEFAULT   8u
#define SGXV_FRAME_DUMP_PATH_MAX      512u
#define SGXV_PPM_CHANNELS             3u
#define SGXV_PPM_MAXVAL               255u
/* a B8G8R8A8 pixel's bytes: blue first; an R8G8B8A8 one's: red first */
#define SGXV_BGRA_R_BYTE 2u
#define SGXV_BGRA_B_BYTE 0u
#define SGXV_PIXEL_G_BYTE 1u

/* SGXV_FRAME_DUMP_FIRST: presents skipped before the first save; SGXV_FRAME_DUMP_RECT="x,y,w,h":
 * only that part of the image; SGXV_FRAME_DUMP_STEP=n: every n-th pixel of it both ways (a smaller
 * file of a whole frame). For many saves in a row (EVERY=1) without filling tmpfs. */
#define SGXV_FRAME_DUMP_RECT_FIELDS 4
#define SGXV_FRAME_DUMP_IMAGES_MAX  8u

struct frame_dump {
   const char *prefix;
   uint32_t every, max, first, step;
   uint32_t rect[SGXV_FRAME_DUMP_RECT_FIELDS]; /* x, y, w, h; w 0: the whole image */
   uint32_t presented, saved;
   bool at_acquire;
   /* (at acquire) each image's present still to save */
   struct {
      VkSwapchainKHR chain;
      uint32_t n;
      bool set;
   } pending[SGXV_FRAME_DUMP_IMAGES_MAX];
   simple_mtx_t lock;
};

static struct frame_dump frame_dump = {.lock = SIMPLE_MTX_INITIALIZER};

static void
frame_dump_init(void)
{
   static bool done;

   simple_mtx_lock(&frame_dump.lock);
   if (done) {
      simple_mtx_unlock(&frame_dump.lock);
      return;
   }
   done = true;
   frame_dump.prefix = getenv("SGXV_FRAME_DUMP");
   frame_dump.every = (uint32_t)debug_get_num_option("SGXV_FRAME_DUMP_EVERY",
                                                     SGXV_FRAME_DUMP_EVERY_DEFAULT);
   frame_dump.max = (uint32_t)debug_get_num_option("SGXV_FRAME_DUMP_MAX",
                                                   SGXV_FRAME_DUMP_MAX_DEFAULT);
   if (!frame_dump.every)
      frame_dump.every = 1;
   frame_dump.first = (uint32_t)debug_get_num_option("SGXV_FRAME_DUMP_FIRST", 0);
   frame_dump.step = (uint32_t)debug_get_num_option("SGXV_FRAME_DUMP_STEP", 1);
   if (!frame_dump.step)
      frame_dump.step = 1;
   const char *rect = getenv("SGXV_FRAME_DUMP_RECT");
   const char *at = getenv("SGXV_FRAME_DUMP_AT");

   frame_dump.at_acquire = at && !strcmp(at, "acquire");

   if (rect && sscanf(rect, "%u,%u,%u,%u", &frame_dump.rect[0], &frame_dump.rect[1],
                      &frame_dump.rect[2], &frame_dump.rect[3]) != SGXV_FRAME_DUMP_RECT_FIELDS)
      memset(frame_dump.rect, 0, sizeof(frame_dump.rect));
   simple_mtx_unlock(&frame_dump.lock);
}

static void
frame_save(const struct sgxv_image *img, uint32_t n)
{
   char path[SGXV_FRAME_DUMP_PATH_MAX];
   const uint32_t w = img->vk.extent.width, h = img->vk.extent.height;
   const bool bgra = img->vk.format == VK_FORMAT_B8G8R8A8_UNORM ||
                     img->vk.format == VK_FORMAT_B8G8R8A8_SRGB;
   const uint8_t *base;
   FILE *f;

   if (img->layout != SGXV_IMAGE_LAYOUT_ROWS || !img->mem || !img->mem->bo.map)
      return;
   base = (const uint8_t *)img->mem->bo.map + img->offset;
   snprintf(path, sizeof(path), "%s-%04u.ppm", frame_dump.prefix, n);
   f = fopen(path, "wb");
   if (!f) {
      mesa_logw("sgxv: frame %u not saved to %s: %s", n, path, strerror(errno));
      return;
   }
   uint32_t x0 = 0, y0 = 0, x1 = w, y1 = h;

   if (frame_dump.rect[2] && frame_dump.rect[3]) {
      x0 = MIN2(frame_dump.rect[0], w);
      y0 = MIN2(frame_dump.rect[1], h);
      x1 = MIN2(x0 + frame_dump.rect[2], w);
      y1 = MIN2(y0 + frame_dump.rect[3], h);
   }
   const uint32_t st = frame_dump.step;

   fprintf(f, "P6\n%u %u\n%u\n", (x1 - x0 + st - 1) / st, (y1 - y0 + st - 1) / st,
           SGXV_PPM_MAXVAL);
   for (uint32_t y = y0; y < y1; y += st) {
      const uint8_t *row = base + (size_t)y * img->stride_px * sizeof(uint32_t);

      for (uint32_t x = x0; x < x1; x += st) {
         const uint8_t *p = row + x * sizeof(uint32_t);
         const uint8_t rgb[SGXV_PPM_CHANNELS] = {
            p[bgra ? SGXV_BGRA_R_BYTE : SGXV_BGRA_B_BYTE], p[SGXV_PIXEL_G_BYTE],
            p[bgra ? SGXV_BGRA_B_BYTE : SGXV_BGRA_R_BYTE],
         };

         fwrite(rgb, 1, sizeof(rgb), f);
      }
   }
   fclose(f);
}

/* a swapchain's image index as the driver's image, or NULL */
const struct sgxv_image *
sgxv_chain_image(struct vk_device *dev, VkSwapchainKHR chain, uint32_t index)
{
   VkDevice h = vk_device_to_handle(dev);
   const struct sgxv_image *img = NULL;
   uint32_t count = 0;

   if (dev->dispatch_table.GetSwapchainImagesKHR(h, chain, &count, NULL) != VK_SUCCESS ||
       index >= count)
      return NULL;
   VkImage *images = malloc(count * sizeof(*images));

   if (images && dev->dispatch_table.GetSwapchainImagesKHR(h, chain, &count, images) == VK_SUCCESS)
      img = sgxv_image_from_handle(images[index]);
   free(images);
   return img;
}

/*
 * SGXV_DEBUG=frametime: one line a presented frame, on stderr: the time since the last present,
 * the acquire's wait for an image, the submits (their CPU waits, the replay, of it CPU commands
 * waiting for renders), the present call, and the winsys's counters for the frame (its flushes,
 * of them the kicks, the waits for a slot, a synchronous render, a fence, and the renders'
 * kick-to-done latency where a wait saw one end). Milliseconds.
 */
#define SGXV_NS_PER_MS 1e6

static void
frame_time_line(struct sgxv_queue *q, uint64_t present_ns, uint32_t image, bool pending)
{
   struct sgxv_device *dev = container_of(q->vk.base.device, struct sgxv_device, vk);
   const uint64_t now = os_time_get_nano();
   struct sgxws_stats s;

   if (!(sgxv_debug & SGXV_DEBUG_FRAMETIME))
      return;
   simple_mtx_lock(&dev->pdev->ws_lock);
   sgxws_get_stats(q->ctx, &s, true);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   fprintf(stderr,
           "sgxv frametime: frame %u: %.2f since the last; acquire %.2f; submits %u %.2f (CPU "
           "waits %.2f, replay %.2f, CPU commands waiting %.2f); present %.2f; winsys flush "
           "%.2f (kick %.2f), slot wait %.2f, sync wait %.2f, fence wait %.2f, latency "
           "%.2f (%u renders, %u to scanout %.2f); image %u stamp %u render %s at present\n",
           q->ft.frames, q->ft.last_present_ns ? (now - q->ft.last_present_ns) / SGXV_NS_PER_MS : 0.0,
           q->ft.acquire_ns / SGXV_NS_PER_MS, q->ft.submits, q->ft.submit_ns / SGXV_NS_PER_MS,
           q->ft.wait_ns / SGXV_NS_PER_MS, q->ft.replay_ns / SGXV_NS_PER_MS,
           q->ft.cpu_wait_ns / SGXV_NS_PER_MS, present_ns / SGXV_NS_PER_MS,
           s.ns_flush / SGXV_NS_PER_MS, s.ns_kick / SGXV_NS_PER_MS, s.ns_slot_wait / SGXV_NS_PER_MS,
           s.ns_sync_wait / SGXV_NS_PER_MS, s.ns_fence_wait / SGXV_NS_PER_MS,
           s.n_latency ? s.ns_latency / SGXV_NS_PER_MS / s.n_latency : 0.0, s.n_latency,
           s.n_latency_scanout,
           s.n_latency_scanout ? s.ns_latency_scanout / SGXV_NS_PER_MS / s.n_latency_scanout : 0.0,
           image, q->ft.stamp, pending ? "pending" : "done");
   q->ft.frames++;
   q->ft.last_present_ns = now;
   q->ft.submit_ns = q->ft.wait_ns = q->ft.replay_ns = q->ft.cpu_wait_ns = 0;
   q->ft.acquire_ns = 0;
   q->ft.submits = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_AcquireNextImage2KHR(VkDevice _device, const VkAcquireNextImageInfoKHR *info,
                          uint32_t *index)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   const uint64_t t0 = os_time_get_nano();
   VkResult r = wsi_AcquireNextImage2KHR(_device, info, index);

   dev->queue.ft.acquire_ns += os_time_get_nano() - t0;
   frame_dump_init();
   if (frame_dump.prefix && frame_dump.at_acquire &&
       (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) && *index < SGXV_FRAME_DUMP_IMAGES_MAX) {
      simple_mtx_lock(&frame_dump.lock);
      if (frame_dump.pending[*index].set && frame_dump.pending[*index].chain == info->swapchain) {
         const struct sgxv_image *img = sgxv_chain_image(&dev->vk, info->swapchain, *index);

         if (img)
            frame_save(img, frame_dump.pending[*index].n);
         frame_dump.pending[*index].set = false;
      }
      simple_mtx_unlock(&frame_dump.lock);
   }
   return r;
}

/* the swapchain's images: scanned out (or composited) where the GPU drew them, or copied first
 * (a blit), said once a swapchain */
static const char *const blit_names[] = {
   [WSI_SWAPCHAIN_NO_BLIT] = "none: the GPU's images are presented as they are",
   [WSI_SWAPCHAIN_BUFFER_BLIT] = "a copy to a buffer each present",
   [WSI_SWAPCHAIN_IMAGE_BLIT] = "a copy to another image each present",
};

/*
 * ---- even pacing of a display swapchain's FIFO presents ----
 *
 * FIFO shows a queued image at the first vblank after the one before it is shown, so a frame that
 * takes longer than one vblank and less than two (vkcube's 25 ms on a 16.75 ms panel) is shown for
 * one vblank or for two, as the renders fall: an uneven 40 FPS that judders. Paced, every frame of a
 * VK_KHR_display FIFO swapchain is handed to the display WSI N vblanks after the last one was, so it
 * is shown for exactly N: an even 29.85 FPS at N = 2. The present waits only for that vblank, on
 * the display's own vblank counter (drmWaitVBlank: no event, so the WSI's page-flip events are left
 * alone), not for its render: the WSI's flip waits for the render, which so has until the vblank
 * the frame is shown at, and the application records the next frame (and its TA runs) while this
 * frame's 3D does.
 *
 * SGXV_PACE: unset (or "auto"), N follows the frames: 1 to start, 2 once SGXV_PACE_UP_MISSES of the
 * last SGXV_PACE_WINDOW frames came a vblank late, one more when a present comes after the vblank it
 * is due at, and one less after SGXV_PACE_DOWN_FRAMES frames in a row whose CPU and GPU time
 * together fit a vblank less with SGXV_PACE_MARGIN_NS to spare (a frame's GPU time: from its present
 * to its render's end, the signal time of its fence, read at the next present from a sync file
 * taken while it was pending). 0: no pacing (the WSI's FIFO as it is). 1 to SGXV_PACE_VBLANKS_MAX:
 * N fixed. A swapchain's end logs how its frames were held.
 */
#define SGXV_PACE_CHAINS_MAX     8u
#define SGXV_PACE_VBLANKS_MAX    4u
/* the fewest vblanks a paced frame is held (N 1 is the WSI's FIFO as it is), and how far apart two
 * hand-overs are when a frame came a vblank late under FIFO */
#define SGXV_PACE_HELD_MIN       2u
#define SGXV_PACE_AUTO           0xffu
#define SGXV_PACE_OFF            0u
#define SGXV_PACE_WINDOW         8u
#define SGXV_PACE_WINDOW_MASK    BITFIELD_MASK(SGXV_PACE_WINDOW)
#define SGXV_PACE_UP_MISSES      3u
#define SGXV_PACE_DOWN_FRAMES    60u
#define SGXV_PACE_MARGIN_NS      2000000ull
#define SGXV_PACE_LOOKUPS_MAX    16u /* presents that look for the swapchain's CRTC before giving up */
#define SGXV_NS_PER_US           1000ull
#define SGXV_US_PER_S            1000000ull
#define SGXV_KHZ_NS              1000000ull /* ns a frame = pixels a frame x this / pixel clock in kHz */

struct sgxv_pace {
   VkSwapchainKHR chain;
   uint32_t connector, crtc, pipe;
   bool found;            /* crtc, pipe and period known */
   uint32_t lookups;
   uint64_t period_ns;    /* a vblank */
   uint32_t n;            /* vblanks a frame is held (1: as FIFO is) */
   bool have_last;
   uint32_t last_seq;     /* the vblank the last frame was handed over at */
   uint64_t last_out_ns;  /* when the last present returned */
   uint32_t miss_hist, fit_run;
   /* the last frame's render: a sync file of its fence (-1: none), when its present came in, and
    * the CPU time before that; the GPU's fd and a syncobj to take the files with */
   int prev_sf;
   uint64_t prev_in_ns, prev_cpu_ns;
   int gpu_fd;
   uint32_t tmp_syncobj;
   /* for the log at the swapchain's end */
   uint32_t frames, held[SGXV_PACE_VBLANKS_MAX + 1], ups, downs, late, gpu_frames;
   uint64_t wait_ns, gpu_ns;
};

static struct {
   simple_mtx_t lock;
   bool env_read;
   uint32_t mode; /* SGXV_PACE_AUTO, SGXV_PACE_OFF or a fixed N */
   struct sgxv_pace chain[SGXV_PACE_CHAINS_MAX];
} pacing = {.lock = SIMPLE_MTX_INITIALIZER};

static uint32_t
pace_mode(void)
{
   if (!pacing.env_read) {
      const char *e = getenv("SGXV_PACE");

      pacing.mode = SGXV_PACE_AUTO;
      if (e && *e && strcmp(e, "auto")) {
         const unsigned long v = strtoul(e, NULL, 10);

         pacing.mode = MIN2(v, SGXV_PACE_VBLANKS_MAX);
      }
      pacing.env_read = true;
   }
   return pacing.mode;
}

/* the pacing of chain (NULL: none) */
static struct sgxv_pace *
pace_find(VkSwapchainKHR chain)
{
   for (uint32_t k = 0; k < SGXV_PACE_CHAINS_MAX; k++)
      if (pacing.chain[k].chain == chain)
         return &pacing.chain[k];
   return NULL;
}

/* drmWaitVBlank's CRTC bits for the CRTC at index pipe */
static uint32_t
vbl_pipe_type(uint32_t pipe)
{
   if (pipe == 0)
      return 0;
   if (pipe == 1)
      return DRM_VBLANK_SECONDARY;
   return (pipe << DRM_VBLANK_HIGH_CRTC_SHIFT) & DRM_VBLANK_HIGH_CRTC_MASK;
}

/* the vblank count (and its time) now, or after waiting for vblank seq (wait true) */
static bool
vbl(int fd, uint32_t pipe, bool wait, uint32_t seq, uint32_t *out_seq, uint64_t *out_ns)
{
   drmVBlank v = {
      .request.type = (wait ? DRM_VBLANK_ABSOLUTE : DRM_VBLANK_RELATIVE) | vbl_pipe_type(pipe),
      .request.sequence = wait ? seq : 0,
   };

   if (drmWaitVBlank(fd, &v))
      return false;
   *out_seq = v.reply.sequence;
   *out_ns = (uint64_t)v.reply.tval_sec * SGXV_US_PER_S * SGXV_NS_PER_US +
             (uint64_t)v.reply.tval_usec * SGXV_NS_PER_US;
   return true;
}

/* the connector a display mode of the WSI belongs to (0: not found) */
static uint32_t
mode_connector(struct sgxv_physical_device *pdev, VkDisplayModeKHR mode)
{
   VkPhysicalDevice pd = vk_physical_device_to_handle(&pdev->vk);
   drmModeResPtr res = drmModeGetResources(pdev->display_fd);
   uint32_t id = 0;

   if (!res)
      return 0;
   for (int c = 0; c < res->count_connectors && !id; c++) {
      VkDisplayKHR d;
      uint32_t nm = 0;

      if (wsi_GetDrmDisplayEXT(pd, pdev->display_fd, res->connectors[c], &d) != VK_SUCCESS ||
          wsi_GetDisplayModePropertiesKHR(pd, d, &nm, NULL) != VK_SUCCESS || !nm)
         continue;
      VkDisplayModePropertiesKHR *mp = calloc(nm, sizeof(*mp));

      if (mp && wsi_GetDisplayModePropertiesKHR(pd, d, &nm, mp) == VK_SUCCESS)
         for (uint32_t m = 0; m < nm; m++)
            if (mp[m].displayMode == mode)
               id = res->connectors[c];
      free(mp);
   }
   drmModeFreeResources(res);
   return id;
}

/* the CRTC driving p's connector, its index and its vblank (false until the WSI sets the mode) */
static bool
pace_lookup(struct sgxv_pace *p, int fd)
{
   drmModeConnectorPtr conn = drmModeGetConnector(fd, p->connector);
   drmModeEncoderPtr enc = conn && conn->encoder_id ? drmModeGetEncoder(fd, conn->encoder_id) : NULL;
   drmModeResPtr res = enc && enc->crtc_id ? drmModeGetResources(fd) : NULL;
   drmModeCrtcPtr crtc = res ? drmModeGetCrtc(fd, enc->crtc_id) : NULL;

   if (crtc && crtc->mode_valid && crtc->mode.clock) {
      for (int i = 0; i < res->count_crtcs; i++)
         if (res->crtcs[i] == enc->crtc_id) {
            p->crtc = enc->crtc_id;
            p->pipe = i;
            p->period_ns = (uint64_t)crtc->mode.htotal * crtc->mode.vtotal * SGXV_KHZ_NS /
                           crtc->mode.clock;
            p->found = p->period_ns != 0;
         }
   }
   if (crtc)
      drmModeFreeCrtc(crtc);
   if (res)
      drmModeFreeResources(res);
   if (enc)
      drmModeFreeEncoder(enc);
   if (conn)
      drmModeFreeConnector(conn);
   return p->found;
}

static void
pace_log(const struct sgxv_pace *p)
{
   if (!p->frames)
      return;
   mesa_logi("sgxv: pacing (SGXV_PACE %s): %u frames handed over 1/2/3/4+ vblanks apart %u/%u/%u/%u, "
             "now %u, %u steps up, %u down, %u presents late, %.2f ms a frame waited, "
             "GPU %.2f ms a frame (present to render end, %u frames)",
             pacing.mode == SGXV_PACE_AUTO ? "auto" : "fixed", p->frames, p->held[1], p->held[2],
             p->held[3], p->held[4], p->n, p->ups, p->downs, p->late,
             (double)p->wait_ns / p->frames / SGXV_NS_PER_MS,
             p->gpu_frames ? (double)p->gpu_ns / p->gpu_frames / SGXV_NS_PER_MS : 0.0, p->gpu_frames);
}

#define SGXV_PACE_FENCES_MAX 4u    /* the fences a render's sync file may hold */
#define SGXV_SYNC_SIGNALED   1     /* sync_file_info.status of a signaled file */

/* the signal time (CLOCK_MONOTONIC) of sync file sf's fence, 0 while it is pending */
static uint64_t
sync_file_done_ns(int sf)
{
   struct sync_fence_info fi[SGXV_PACE_FENCES_MAX] = {0};
   struct sync_file_info info = {
      .num_fences = SGXV_PACE_FENCES_MAX,
      .sync_fence_info = (uintptr_t)fi,
   };
   uint64_t t = 0;

   if (ioctl(sf, SYNC_IOC_FILE_INFO, &info) || info.status != SGXV_SYNC_SIGNALED)
      return 0;
   for (uint32_t i = 0; i < info.num_fences && i < SGXV_PACE_FENCES_MAX; i++)
      t = MAX2(t, fi[i].timestamp_ns);
   return t;
}

/* a sync file of the queue's last render, taken while it is pending (-1: none) */
static int
pace_render_file(struct sgxv_queue *q, struct sgxv_physical_device *pdev, struct sgxv_pace *p)
{
   uint32_t timeline;
   uint64_t point;
   int e, sf = -1;

   simple_mtx_lock(&pdev->ws_lock);
   e = sgxws_seq_syncobj(q->ctx, sgxws_next_seq(q->ctx) - 1, &timeline, &point);
   simple_mtx_unlock(&pdev->ws_lock);
   if (e)
      return -1;
   if (!p->tmp_syncobj) {
      if (drmSyncobjCreate(pdev->fd, 0, &p->tmp_syncobj))
         return -1;
      p->gpu_fd = pdev->fd;
   }
   if (drmSyncobjTransfer(pdev->fd, p->tmp_syncobj, 0, timeline, point, 0) ||
       drmSyncobjExportSyncFile(pdev->fd, p->tmp_syncobj, &sf))
      return -1;
   return sf;
}

/* the last frame's GPU time, once its render has ended: whether it and its CPU time fit a vblank
 * less than N */
static void
pace_last_render(struct sgxv_pace *p)
{
   if (p->prev_sf < 0)
      return;
   const uint64_t done = sync_file_done_ns(p->prev_sf);

   close(p->prev_sf);
   p->prev_sf = -1;
   if (!done || done < p->prev_in_ns || p->n < SGXV_PACE_HELD_MIN) {
      p->fit_run = 0;
      return;
   }
   const uint64_t gpu = done - p->prev_in_ns;
   const uint64_t cost = p->prev_cpu_ns + gpu + SGXV_PACE_MARGIN_NS;

   p->gpu_ns += gpu;
   p->gpu_frames++;
   p->fit_run = cost <= (uint64_t)(p->n - 1) * p->period_ns ? p->fit_run + 1 : 0;
}

/* before chain's present is handed to the WSI: wait as its pacing says */
static void
pace_before(struct sgxv_queue *q, struct sgxv_physical_device *pdev, struct sgxv_pace *p)
{
   const int fd = pdev->display_fd;
   const uint64_t t_in = os_time_get_nano();
   uint32_t s;
   uint64_t t_s;

   if (!p->found && (p->lookups >= SGXV_PACE_LOOKUPS_MAX || (p->lookups++, !pace_lookup(p, fd))))
      return;
   if (!vbl(fd, p->pipe, false, 0, &s, &t_s))
      return;
   p->frames++;
   /* the last frame's render (its end is known by now, or it is late), then this one's */
   pace_last_render(p);
   if (p->n >= SGXV_PACE_HELD_MIN) {
      p->prev_sf = pace_render_file(q, pdev, p);
      p->prev_in_ns = t_in;
      p->prev_cpu_ns = p->last_out_ns ? t_in - p->last_out_ns : 0;
   }
   if (!p->have_last) {
      p->have_last = true;
      p->last_seq = s;
      return;
   }
   const uint32_t d = s - p->last_seq;

   if (p->n <= 1) {
      /* as FIFO is: the frame goes now; a vblank late (d >= SGXV_PACE_HELD_MIN) counts towards
       * pacing it */
      p->held[MIN2(d, SGXV_PACE_VBLANKS_MAX)]++;
      p->miss_hist = ((p->miss_hist << 1) | (d >= SGXV_PACE_HELD_MIN)) & SGXV_PACE_WINDOW_MASK;
      if (pacing.mode == SGXV_PACE_AUTO &&
          util_bitcount(p->miss_hist) >= SGXV_PACE_UP_MISSES) {
         p->n = SGXV_PACE_HELD_MIN;
         p->ups++;
         p->miss_hist = p->fit_run = 0;
      }
      p->last_seq = s;
      return;
   }
   /* handed over after vblank target, the frame is shown at the one after: N after the last */
   const uint32_t target = p->last_seq + p->n;
   const bool late = (int32_t)(s - target) > 0;

   if ((int32_t)(target - s) > 0)
      vbl(fd, p->pipe, true, target, &s, &t_s);
   p->held[MIN2(s - p->last_seq, SGXV_PACE_VBLANKS_MAX)]++;
   if (late)
      p->late++;
   if (pacing.mode == SGXV_PACE_AUTO) {
      if (late && p->n < SGXV_PACE_VBLANKS_MAX) {
         p->n++;
         p->ups++;
         p->fit_run = 0;
      } else if (p->fit_run >= SGXV_PACE_DOWN_FRAMES) {
         p->n--;
         p->downs++;
         p->fit_run = 0;
         p->miss_hist = 0;
      }
   }
   p->wait_ns += os_time_get_nano() - t_in;
   p->last_seq = s;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroySwapchainKHR(VkDevice _device, VkSwapchainKHR swapchain,
                         const VkAllocationCallbacks *alloc)
{
   if (swapchain != VK_NULL_HANDLE) {
      simple_mtx_lock(&pacing.lock);
      struct sgxv_pace *p = pace_find(swapchain);

      if (p) {
         pace_log(p);
         if (p->prev_sf >= 0)
            close(p->prev_sf);
         if (p->tmp_syncobj)
            drmSyncobjDestroy(p->gpu_fd, p->tmp_syncobj);
         memset(p, 0, sizeof(*p));
      }
      simple_mtx_unlock(&pacing.lock);
   }
   wsi_DestroySwapchainKHR(_device, swapchain, alloc);
}

/* a new display FIFO swapchain's pacing (none when SGXV_PACE=0 or no room) */
static void
pace_add(struct sgxv_physical_device *pdev, const VkSwapchainCreateInfoKHR *info,
         VkSwapchainKHR chain)
{
   const VkIcdSurfaceBase *surface = (const VkIcdSurfaceBase *)(uintptr_t)info->surface;

   simple_mtx_lock(&pacing.lock);
   if (pace_mode() != SGXV_PACE_OFF && surface->platform == VK_ICD_WSI_PLATFORM_DISPLAY &&
       info->presentMode == VK_PRESENT_MODE_FIFO_KHR && pdev->display_fd >= 0) {
      struct sgxv_pace *p = pace_find(VK_NULL_HANDLE);
      const uint32_t connector =
         p ? mode_connector(pdev, ((const VkIcdSurfaceDisplay *)surface)->displayMode) : 0;

      if (connector) {
         *p = (struct sgxv_pace){
            .chain = chain,
            .connector = connector,
            .n = pacing.mode == SGXV_PACE_AUTO ? 1 : pacing.mode,
            .prev_sf = -1,
         };
      }
      mesa_logi("sgxv: pacing %s (connector %u)", connector ? "on" : "off: no connector", connector);
   }
   simple_mtx_unlock(&pacing.lock);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateSwapchainKHR(VkDevice _device, const VkSwapchainCreateInfoKHR *info,
                        const VkAllocationCallbacks *alloc, VkSwapchainKHR *swapchain)
{
   VkResult r = wsi_CreateSwapchainKHR(_device, info, alloc, swapchain);

   if (r == VK_SUCCESS) {
      VK_FROM_HANDLE(wsi_swapchain, chain, *swapchain);

      mesa_logi("sgxv: swapchain %ux%u, %u images, present mode %d, blit: %s",
                info->imageExtent.width, info->imageExtent.height, chain->image_count,
                chain->present_mode,
                chain->blit.type < ARRAY_SIZE(blit_names) ? blit_names[chain->blit.type] : "?");
      pace_add(container_of(vk_device_from_handle(_device), struct sgxv_device, vk)->pdev, info,
               *swapchain);
   }
   return r;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_QueuePresentKHR(VkQueue _queue, const VkPresentInfoKHR *info)
{
   VK_FROM_HANDLE(vk_queue, queue, _queue);

   frame_dump_init();
   if (frame_dump.prefix) {
      struct vk_device *dev = queue->base.device;

      simple_mtx_lock(&frame_dump.lock);
      for (uint32_t i = 0; i < info->swapchainCount; i++) {
         const uint32_t n = frame_dump.presented++;
         const uint32_t index = info->pImageIndices[i];

         if (n < frame_dump.first || (n - frame_dump.first) % frame_dump.every ||
             frame_dump.saved >= frame_dump.max)
            continue;
         if (frame_dump.at_acquire) {
            if (index < SGXV_FRAME_DUMP_IMAGES_MAX) {
               frame_dump.pending[index].chain = info->pSwapchains[i];
               frame_dump.pending[index].n = n;
               frame_dump.pending[index].set = true;
               frame_dump.saved++;
            }
            continue;
         }
         {
            struct sgxv_device *sd = container_of(dev, struct sgxv_device, vk);

            simple_mtx_lock(&sd->pdev->ws_lock);
            sgxws_wait_idle(sd->queue.ctx, SGXV_RENDER_WAIT_MS);
            simple_mtx_unlock(&sd->pdev->ws_lock);
         }
         const struct sgxv_image *img = sgxv_chain_image(dev, info->pSwapchains[i], index);

         if (img)
            frame_save(img, frame_dump.saved++);
      }
      simple_mtx_unlock(&frame_dump.lock);
   }
   struct sgxv_queue *q = container_of(queue, struct sgxv_queue, vk);
   bool pending = false;

   if (sgxv_debug & SGXV_DEBUG_FRAMETIME) {
      struct sgxv_device *sd = container_of(queue->base.device, struct sgxv_device, vk);

      simple_mtx_lock(&sd->pdev->ws_lock);
      pending = !sgxws_seq_done(q->ctx, sgxws_next_seq(q->ctx) - 1);
      simple_mtx_unlock(&sd->pdev->ws_lock);
   }
   /* a paced display swapchain waits for its render and its vblank first */
   struct sgxv_pace *pace = NULL;

   if (info->swapchainCount == 1) {
      simple_mtx_lock(&pacing.lock);
      pace = pace_find(info->pSwapchains[0]);
      simple_mtx_unlock(&pacing.lock);
   }
   if (pace)
      pace_before(q, container_of(queue->base.device, struct sgxv_device, vk)->pdev, pace);
   const uint64_t t0 = os_time_get_nano();
   VkResult r = wsi_QueuePresentKHR(_queue, info);
   if (pace)
      pace->last_out_ns = os_time_get_nano();

   frame_time_line(q, os_time_get_nano() - t0, info->swapchainCount ? info->pImageIndices[0] : 0,
                   pending);
   return r;
}

/* ---- which display VK_KHR_display lists first ---- */

/* SGXV_DISPLAY=NAME: the connector listed first, by its DRM name (eDP-1, HDMI-A-1); otherwise the
 * first connected built-in panel (eDP, LVDS, DSI, DPI), so that a program taking the first display
 * (vkcube) draws on the device's own screen and leaves an external one alone */
#define SGXV_CONNECTOR_NAME_MAX 32u

static bool
connector_is_panel(uint32_t type)
{
   return type == DRM_MODE_CONNECTOR_eDP || type == DRM_MODE_CONNECTOR_LVDS ||
          type == DRM_MODE_CONNECTOR_DSI || type == DRM_MODE_CONNECTOR_DPI;
}

/* the connector to list first, 0 for none */
static uint32_t
first_connector(int fd)
{
   const char *want = getenv("SGXV_DISPLAY");
   drmModeResPtr res = drmModeGetResources(fd);
   uint32_t id = 0;

   if (!res)
      return 0;
   for (int c = 0; c < res->count_connectors && !id; c++) {
      drmModeConnectorPtr conn = drmModeGetConnector(fd, res->connectors[c]);
      char name[SGXV_CONNECTOR_NAME_MAX];
      const char *type_name;

      if (!conn)
         continue;
      type_name = drmModeGetConnectorTypeName(conn->connector_type);
      snprintf(name, sizeof(name), "%s-%u", type_name ? type_name : "Unknown",
               conn->connector_type_id);
      if (conn->connection == DRM_MODE_CONNECTED &&
          (want ? !strcmp(name, want) : connector_is_panel(conn->connector_type))) {
         id = conn->connector_id;
         mesa_logi("sgxv: VK_KHR_display lists %s first%s", name, want ? " (SGXV_DISPLAY)" : "");
      }
      drmModeFreeConnector(conn);
   }
   drmModeFreeResources(res);
   if (want && !id)
      mesa_logw("sgxv: SGXV_DISPLAY=%s: no connected connector of that name", want);
   return id;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_GetPhysicalDeviceDisplayProperties2KHR(VkPhysicalDevice physicalDevice,
                                            uint32_t *pPropertyCount,
                                            VkDisplayProperties2KHR *pProperties)
{
   VK_FROM_HANDLE(sgxv_physical_device, pdev, physicalDevice);
   uint32_t n = 0, first;
   VkDisplayKHR want = VK_NULL_HANDLE;
   VkResult r = wsi_GetPhysicalDeviceDisplayProperties2KHR(physicalDevice, &n, NULL);

   if (r != VK_SUCCESS || !pProperties || !n || pdev->display_fd < 0) {
      if (r == VK_SUCCESS && !pProperties)
         *pPropertyCount = n;
      else if (r == VK_SUCCESS)
         return wsi_GetPhysicalDeviceDisplayProperties2KHR(physicalDevice, pPropertyCount,
                                                           pProperties);
      return r;
   }
   VkDisplayProperties2KHR *all = calloc(n, sizeof(*all));

   if (!all)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   for (uint32_t i = 0; i < n; i++)
      all[i].sType = VK_STRUCTURE_TYPE_DISPLAY_PROPERTIES_2_KHR;
   r = wsi_GetPhysicalDeviceDisplayProperties2KHR(physicalDevice, &n, all);
   if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
      free(all);
      return r;
   }
   first = first_connector(pdev->display_fd);
   if (first && wsi_GetDrmDisplayEXT(physicalDevice, pdev->display_fd, first, &want) != VK_SUCCESS)
      want = VK_NULL_HANDLE;
   /* the wanted display moved to the front, the others in their order */
   for (uint32_t i = 1; want && i < n; i++) {
      if (all[i].displayProperties.display != want)
         continue;
      VkDisplayProperties2KHR w = all[i];

      memmove(&all[1], &all[0], i * sizeof(*all));
      all[0] = w;
      break;
   }
   const uint32_t out = MIN2(*pPropertyCount, n);

   for (uint32_t i = 0; i < out; i++) {
      void *next = pProperties[i].pNext;

      pProperties[i] = all[i];
      pProperties[i].pNext = next;
   }
   *pPropertyCount = out;
   free(all);
   return out < n ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_GetPhysicalDeviceDisplayPropertiesKHR(VkPhysicalDevice physicalDevice,
                                           uint32_t *pPropertyCount,
                                           VkDisplayPropertiesKHR *pProperties)
{
   if (!pProperties)
      return sgxv_GetPhysicalDeviceDisplayProperties2KHR(physicalDevice, pPropertyCount, NULL);
   VkDisplayProperties2KHR *p2 = calloc(MAX2(*pPropertyCount, 1u), sizeof(*p2));

   if (!p2)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   for (uint32_t i = 0; i < *pPropertyCount; i++)
      p2[i].sType = VK_STRUCTURE_TYPE_DISPLAY_PROPERTIES_2_KHR;
   VkResult r = sgxv_GetPhysicalDeviceDisplayProperties2KHR(physicalDevice, pPropertyCount, p2);

   if (r == VK_SUCCESS || r == VK_INCOMPLETE)
      for (uint32_t i = 0; i < *pPropertyCount; i++)
         pProperties[i] = p2[i].displayProperties;
   free(p2);
   return r;
}
