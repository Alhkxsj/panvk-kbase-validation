/* PanVK kbase real-world stability, stutter/frame-pacing, and leak probe.
 *
 * Modes:
 *   stability_probe pacing <fifo|mailbox|immediate> [frames=300] [w=640] [h=360]
 *   stability_probe swapchain-leak [cycles=50]
 *   stability_probe device-leak [cycles=20]
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_xcb.h>

#define CK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS && _r != VK_SUBOPTIMAL_KHR) { \
   fprintf(stderr, "FAIL %s = %d at line %d\n", #x, (int)_r, __LINE__); return 1; } } while (0)

static uint64_t now_ns(void) {
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int count_open_fds(void) {
   DIR *d = opendir("/proc/self/fd");
   if (!d) return -1;
   int n = 0;
   struct dirent *e;
   while ((e = readdir(d))) {
      if (e->d_name[0] != '.') n++;
   }
   closedir(d);
   return n - 1; /* exclude opendir fd */
}

static long read_vmrss_kb(void) {
   FILE *f = fopen("/proc/self/status", "r");
   if (!f) return -1;
   char line[256];
   long kb = -1;
   while (fgets(line, sizeof(line), f)) {
      if (strncmp(line, "VmRSS:", 6) == 0) {
         sscanf(line + 6, "%ld", &kb);
         break;
      }
   }
   fclose(f);
   return kb;
}

static int cmp_u64(const void *a, const void *b) {
   uint64_t va = *(const uint64_t *)a, vb = *(const uint64_t *)b;
   return (va > vb) - (va < vb);
}

static uint64_t pct(uint64_t *sorted, int n, double p) {
   if (n <= 0) return 0;
   int idx = (int)((n - 1) * p);
   if (idx < 0) idx = 0;
   if (idx >= n) idx = n - 1;
   return sorted[idx];
}

static VkPhysicalDevice pick_physical_device(VkInstance inst) {
   uint32_t pcnt = 0;
   VkResult r = vkEnumeratePhysicalDevices(inst, &pcnt, NULL);
   if (r != VK_SUCCESS || pcnt == 0) {
      fprintf(stderr, "No Vulkan physical devices found (rc=%d)\n", r);
      exit(1);
   }
   VkPhysicalDevice list[16];
   if (pcnt > 16) pcnt = 16;
   r = vkEnumeratePhysicalDevices(inst, &pcnt, list);
   if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
      fprintf(stderr, "vkEnumeratePhysicalDevices failed: %d\n", r);
      exit(1);
   }
   for (uint32_t i = 0; i < pcnt; i++) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(list[i], &p);
      if (p.vendorID == 0x13b5 || strstr(p.deviceName, "Mali") || strstr(p.deviceName, "PanVK"))
         return list[i];
   }
   return list[0];
}

static int run_device_leak(int cycles) {
   VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_4 };
   VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai };
   VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));

   VkPhysicalDevice phys = pick_physical_device(inst);

   /* Warmup 2 cycles so one-time driver caches settle */
   int fd_base = -1;
   long rss_base = -1;
   for (int c = 0; c < cycles + 2; c++) {
      float prio = 1.0f;
      VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                      .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
      VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                 .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
      VkDevice dev; CK(vkCreateDevice(phys, &dci, NULL, &dev));
      VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
      VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
      VkCommandPool pool; CK(vkCreateCommandPool(dev, &pci, NULL, &pool));
      VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                           .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
      VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &cbai, &cb));
      VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
      CK(vkBeginCommandBuffer(cb, &bi));
      CK(vkEndCommandBuffer(cb));
      VkFence fence; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
      CK(vkCreateFence(dev, &fci, NULL, &fence));
      VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
      CK(vkQueueSubmit(q, 1, &si, fence));
      CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull));
      vkDestroyFence(dev, fence, NULL);
      vkDestroyCommandPool(dev, pool, NULL);
      vkDestroyDevice(dev, NULL);
      if (c == 1) {
         fd_base = count_open_fds();
         rss_base = read_vmrss_kb();
      }
   }
   int fd_end = count_open_fds();
   long rss_end = read_vmrss_kb();
   vkDestroyInstance(inst, NULL);
   int fd_delta = fd_end - fd_base;
   long rss_delta = rss_end - rss_base;
   printf("DEVICE_LEAK cycles=%d fd_base=%d fd_end=%d fd_delta=%d rss_base_kb=%ld rss_end_kb=%ld rss_delta_kb=%ld -> %s\n",
          cycles, fd_base, fd_end, fd_delta, rss_base, rss_end, rss_delta,
          (fd_delta <= 2 && rss_delta < 32768) ? "OK" : "LEAK_SUSPECT");
   return (fd_delta <= 2 && rss_delta < 32768) ? 0 : 2;
}

static VkPresentModeKHR parse_mode(const char *s) {
   if (!strcmp(s, "mailbox")) return VK_PRESENT_MODE_MAILBOX_KHR;
   if (!strcmp(s, "immediate")) return VK_PRESENT_MODE_IMMEDIATE_KHR;
   return VK_PRESENT_MODE_FIFO_KHR;
}

static int run_x11_mode(const char *mode_name, int frames, int w, int h, int recreate_cycles) {
   int screen_num = 0;
   xcb_connection_t *conn = xcb_connect(NULL, &screen_num);
   if (!conn || xcb_connection_has_error(conn)) {
      fprintf(stderr, "xcb_connect failed\n");
      return 1;
   }
   xcb_screen_iterator_t sit = xcb_setup_roots_iterator(xcb_get_setup(conn));
   for (int i = 0; i < screen_num; i++) xcb_screen_next(&sit);
   xcb_screen_t *scr = sit.data;

   xcb_window_t win = xcb_generate_id(conn);
   uint32_t vals[2] = { scr->black_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_EXPOSURE };
   xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, scr->root,
                     20, 20, w, h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                     scr->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);
   xcb_map_window(conn, win);
   xcb_flush(conn);
   usleep(80000);

   const char *iexts[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME };
   VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_4 };
   VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = iexts };
   VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));

   VkPhysicalDevice phys = pick_physical_device(inst);

   VkXcbSurfaceCreateInfoKHR sci = { .sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
                                     .connection = conn, .window = win };
   VkSurfaceKHR surf; CK(vkCreateXcbSurfaceKHR(inst, &sci, NULL, &surf));

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                   .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
   const char *dexts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
   VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = 1, .ppEnabledExtensionNames = dexts };
   VkDevice dev; CK(vkCreateDevice(phys, &dci, NULL, &dev));
   VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

   VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = 0 };
   VkCommandPool pool; CK(vkCreateCommandPool(dev, &pci, NULL, &pool));

   enum { IN_FLIGHT = 3 };
   VkCommandBuffer cbs[IN_FLIGHT];
   VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = IN_FLIGHT };
   CK(vkAllocateCommandBuffers(dev, &cbai, cbs));

   VkFence fences[IN_FLIGHT];
   VkSemaphore acq[IN_FLIGHT], done[IN_FLIGHT];
   VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
   VkSemaphoreCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
   for (int i = 0; i < IN_FLIGHT; i++) {
      CK(vkCreateFence(dev, &fci, NULL, &fences[i]));
      CK(vkCreateSemaphore(dev, &smci, NULL, &acq[i]));
      CK(vkCreateSemaphore(dev, &smci, NULL, &done[i]));
   }

   VkPresentModeKHR pm = parse_mode(mode_name);
   VkSwapchainKHR sc = VK_NULL_HANDLE;
   VkImage imgs[16];
   uint32_t img_cnt = 0;

   if (recreate_cycles > 0) {
      int fd_base = -1;
      long rss_base = -1;
      const uint32_t sz[][2] = { {320, 240}, {480, 320}, {400, 300}, {256, 256} };
      for (int c = 0; c < recreate_cycles + 2; c++) {
         uint32_t cfg[2] = { sz[c % 4][0], sz[c % 4][1] };
         xcb_configure_window(conn, win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, cfg);
         xcb_flush(conn);
         usleep(10000);
         VkSurfaceCapabilitiesKHR caps;
         CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surf, &caps));
         VkSwapchainCreateInfoKHR swci = {
            .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
            .surface = surf,
            .minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount,
            .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
            .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
            .imageExtent = caps.currentExtent,
            .imageArrayLayers = 1,
            .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .preTransform = caps.currentTransform,
            .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            .presentMode = VK_PRESENT_MODE_FIFO_KHR,
            .clipped = VK_TRUE,
            .oldSwapchain = sc,
         };
         VkSwapchainKHR next_sc;
         CK(vkCreateSwapchainKHR(dev, &swci, NULL, &next_sc));
         if (sc) {
            CK(vkDeviceWaitIdle(dev));
            vkDestroySwapchainKHR(dev, sc, NULL);
         }
         sc = next_sc;
         img_cnt = 16;
         CK(vkGetSwapchainImagesKHR(dev, sc, &img_cnt, imgs));
         /* Present 1 frame on each recreated swapchain */
         int s = c % IN_FLIGHT;
         CK(vkWaitForFences(dev, 1, &fences[s], VK_TRUE, 5000000000ull));
         CK(vkResetFences(dev, 1, &fences[s]));
         uint32_t idx = 0;
         CK(vkAcquireNextImageKHR(dev, sc, 5000000000ull, acq[s], VK_NULL_HANDLE, &idx));
         VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
         CK(vkBeginCommandBuffer(cbs[s], &bi));
         VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
         VkImageMemoryBarrier b1 = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .image = imgs[idx], .subresourceRange = rng };
         vkCmdPipelineBarrier(cbs[s], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
         VkClearColorValue cc = { .float32 = { (c % 3 == 0) ? 0.8f : 0.2f, 0.5f, 0.3f, 1.0f } };
         vkCmdClearColorImage(cbs[s], imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
         VkImageMemoryBarrier b2 = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .image = imgs[idx], .subresourceRange = rng };
         vkCmdPipelineBarrier(cbs[s], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b2);
         CK(vkEndCommandBuffer(cbs[s]));
         VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
         VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acq[s],
                             .pWaitDstStageMask = &wait_stage, .commandBufferCount = 1, .pCommandBuffers = &cbs[s],
                             .signalSemaphoreCount = 1, .pSignalSemaphores = &done[s] };
         CK(vkQueueSubmit(q, 1, &si, fences[s]));
         VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done[s],
                                 .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx };
         CK(vkQueuePresentKHR(q, &pi));
         if (c == 1) {
            CK(vkDeviceWaitIdle(dev));
            fd_base = count_open_fds();
            rss_base = read_vmrss_kb();
         }
      }
      CK(vkDeviceWaitIdle(dev));
      int fd_end = count_open_fds();
      long rss_end = read_vmrss_kb();
      int fd_delta = fd_end - fd_base;
      long rss_delta = rss_end - rss_base;
      printf("SWAPCHAIN_LEAK cycles=%d fd_base=%d fd_end=%d fd_delta=%d rss_base_kb=%ld rss_end_kb=%ld rss_delta_kb=%ld -> %s\n",
             recreate_cycles, fd_base, fd_end, fd_delta, rss_base, rss_end, rss_delta,
             (fd_delta <= 2 && rss_delta < 32768) ? "OK" : "LEAK_SUSPECT");
      vkDestroySwapchainKHR(dev, sc, NULL);
      for (int i = 0; i < IN_FLIGHT; i++) {
         vkDestroyFence(dev, fences[i], NULL);
         vkDestroySemaphore(dev, acq[i], NULL);
         vkDestroySemaphore(dev, done[i], NULL);
      }
      vkDestroyCommandPool(dev, pool, NULL);
      vkDestroyDevice(dev, NULL);
      vkDestroySurfaceKHR(inst, surf, NULL);
      vkDestroyInstance(inst, NULL);
      xcb_destroy_window(conn, win);
      xcb_disconnect(conn);
      return (fd_delta <= 2 && rss_delta < 32768) ? 0 : 2;
   }

   /* Pacing / stutter test */
   VkSurfaceCapabilitiesKHR caps;
   CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surf, &caps));
   VkSwapchainCreateInfoKHR swci = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .surface = surf,
      .minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount,
      .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = caps.currentExtent,
      .imageArrayLayers = 1,
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .preTransform = caps.currentTransform,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = pm,
      .clipped = VK_TRUE,
   };
   CK(vkCreateSwapchainKHR(dev, &swci, NULL, &sc));
   img_cnt = 16;
   CK(vkGetSwapchainImagesKHR(dev, sc, &img_cnt, imgs));

   uint64_t *tot = calloc(frames, sizeof(uint64_t));
   uint64_t *t_wait = calloc(frames, sizeof(uint64_t));
   uint64_t *t_acq = calloc(frames, sizeof(uint64_t));
   uint64_t *t_sub = calloc(frames, sizeof(uint64_t));
   uint64_t *t_pres = calloc(frames, sizeof(uint64_t));

   const int warmup = 20;
   uint64_t wall0 = 0;
   int hitch16 = 0, hitch33 = 0;
   for (int f = -warmup; f < frames; f++) {
      if (f == 0) wall0 = now_ns();
      int s = ((f + warmup) % IN_FLIGHT);
      uint64_t t0 = now_ns();
      CK(vkWaitForFences(dev, 1, &fences[s], VK_TRUE, 5000000000ull));
      CK(vkResetFences(dev, 1, &fences[s]));
      uint64_t t1 = now_ns();
      uint32_t idx = 0;
      CK(vkAcquireNextImageKHR(dev, sc, 5000000000ull, acq[s], VK_NULL_HANDLE, &idx));
      uint64_t t2 = now_ns();

      VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
      CK(vkBeginCommandBuffer(cbs[s], &bi));
      VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
      VkImageMemoryBarrier b1 = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .image = imgs[idx], .subresourceRange = rng };
      vkCmdPipelineBarrier(cbs[s], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
      float v = (float)((f + warmup) & 255) / 255.0f;
      VkClearColorValue cc = { .float32 = { v, 1.0f - v, 0.4f, 1.0f } };
      vkCmdClearColorImage(cbs[s], imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
      VkImageMemoryBarrier b2 = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .image = imgs[idx], .subresourceRange = rng };
      vkCmdPipelineBarrier(cbs[s], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b2);
      CK(vkEndCommandBuffer(cbs[s]));
      VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
      VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acq[s],
                          .pWaitDstStageMask = &wait_stage, .commandBufferCount = 1, .pCommandBuffers = &cbs[s],
                          .signalSemaphoreCount = 1, .pSignalSemaphores = &done[s] };
      CK(vkQueueSubmit(q, 1, &si, fences[s]));
      uint64_t t3 = now_ns();
      VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done[s],
                              .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx };
      CK(vkQueuePresentKHR(q, &pi));
      uint64_t t4 = now_ns();

      if (f >= 0) {
         t_wait[f] = (t1 - t0) / 1000;
         t_acq[f]  = (t2 - t1) / 1000;
         t_sub[f]  = (t3 - t2) / 1000;
         t_pres[f] = (t4 - t3) / 1000;
         tot[f]    = (t4 - t0) / 1000;
         if (tot[f] > 16700) hitch16++;
         if (tot[f] > 33300) hitch33++;
      }
   }
   uint64_t wall_us = (now_ns() - wall0) / 1000;
   qsort(tot, frames, sizeof(uint64_t), cmp_u64);
   qsort(t_wait, frames, sizeof(uint64_t), cmp_u64);
   qsort(t_acq, frames, sizeof(uint64_t), cmp_u64);
   qsort(t_sub, frames, sizeof(uint64_t), cmp_u64);
   qsort(t_pres, frames, sizeof(uint64_t), cmp_u64);

   double fps = wall_us ? (double)frames * 1e6 / (double)wall_us : 0.0;
   printf("PACING mode=%s frames=%d fps=%.1f total_us(p50=%" PRIu64 " p95=%" PRIu64 " p99=%" PRIu64 " max=%" PRIu64 ") "
          "breakdown_p50_us(wait=%" PRIu64 " acq=%" PRIu64 " sub=%" PRIu64 " pres=%" PRIu64 ") hitch>16.7ms=%d hitch>33.3ms=%d\n",
          mode_name, frames, fps,
          pct(tot, frames, 0.50), pct(tot, frames, 0.95), pct(tot, frames, 0.99), pct(tot, frames, 1.0),
          pct(t_wait, frames, 0.50), pct(t_acq, frames, 0.50), pct(t_sub, frames, 0.50), pct(t_pres, frames, 0.50),
          hitch16, hitch33);

   free(tot); free(t_wait); free(t_acq); free(t_sub); free(t_pres);
   CK(vkDeviceWaitIdle(dev));
   vkDestroySwapchainKHR(dev, sc, NULL);
   for (int i = 0; i < IN_FLIGHT; i++) {
      vkDestroyFence(dev, fences[i], NULL);
      vkDestroySemaphore(dev, acq[i], NULL);
      vkDestroySemaphore(dev, done[i], NULL);
   }
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroySurfaceKHR(inst, surf, NULL);
   vkDestroyInstance(inst, NULL);
   xcb_destroy_window(conn, win);
   xcb_disconnect(conn);
   return 0;
}

int main(int argc, char **argv) {
   if (argc < 2) {
      fprintf(stderr, "Usage: %s pacing <fifo|mailbox|immediate> [frames] [w] [h] | swapchain-leak [cycles] | device-leak [cycles]\n", argv[0]);
      return 2;
   }
   if (!strcmp(argv[1], "device-leak"))
      return run_device_leak(argc >= 3 ? atoi(argv[2]) : 20);
   if (!strcmp(argv[1], "swapchain-leak"))
      return run_x11_mode("fifo", 0, 320, 240, argc >= 3 ? atoi(argv[2]) : 50);
   if (!strcmp(argv[1], "pacing")) {
      const char *mode = argc >= 3 ? argv[2] : "mailbox";
      int frames = argc >= 4 ? atoi(argv[3]) : 300;
      int w = argc >= 5 ? atoi(argv[4]) : 640;
      int h = argc >= 6 ? atoi(argv[5]) : 360;
      return run_x11_mode(mode, frames, w, h, 0);
   }
   fprintf(stderr, "Unknown mode: %s\n", argv[1]);
   return 2;
}
