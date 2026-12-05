/* Real XCB window resize + oldSwapchain recreation probe with GPU readback,
 * window pixel verification, and xcb_translate_coordinates root check. */
#define _GNU_SOURCE
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_xcb.h>

#define CK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS && _r != VK_SUBOPTIMAL_KHR) { \
   fprintf(stderr, "FAIL %s = %d at line %d\n", #x, (int)_r, __LINE__); return 1; } } while (0)

static bool read_pixel(xcb_connection_t *c, xcb_drawable_t d, int16_t x, int16_t y, uint32_t *out) {
   xcb_get_image_cookie_t ck = xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, d, x, y, 1, 1, UINT32_MAX);
   xcb_get_image_reply_t *rep = xcb_get_image_reply(c, ck, NULL);
   bool ok = rep && xcb_get_image_data_length(rep) >= 4;
   if (ok) {
      uint32_t v = 0;
      memcpy(&v, xcb_get_image_data(rep), 4);
      *out = v & 0xffffffu;
   }
   free(rep);
   return ok;
}

static uint32_t find_mem(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags want) {
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(phys, &mp);
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
         return i;
   return UINT32_MAX;
}

int main(void) {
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
                     40, 40, 320, 320, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                     scr->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);
   xcb_map_window(conn, win);
   xcb_flush(conn);
   usleep(100000);

   const char *iexts[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME };
   VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
   VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = iexts };
   VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));

   uint32_t pcnt = 0;
   CK(vkEnumeratePhysicalDevices(inst, &pcnt, NULL));
   if (pcnt == 0) {
      fprintf(stderr, "No Vulkan physical devices found\n");
      return 1;
   }
   VkPhysicalDevice list[16];
   if (pcnt > 16) pcnt = 16;
   VkResult er = vkEnumeratePhysicalDevices(inst, &pcnt, list);
   if (er != VK_SUCCESS && er != VK_INCOMPLETE) {
      fprintf(stderr, "vkEnumeratePhysicalDevices failed: %d\n", er);
      return 1;
   }
   VkPhysicalDevice phys = list[0];
   for (uint32_t i = 0; i < pcnt; i++) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(list[i], &p);
      if (p.vendorID == 0x13b5 || strstr(p.deviceName, "Mali") || strstr(p.deviceName, "PanVK")) {
         phys = list[i];
         break;
      }
   }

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
   VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
   VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &cbai, &cb));

   VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
   VkBuffer rbuf; CK(vkCreateBuffer(dev, &bci, NULL, &rbuf));
   VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, rbuf, &mr);
   VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = find_mem(phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
   VkDeviceMemory rmem; CK(vkAllocateMemory(dev, &mai, NULL, &rmem));
   CK(vkBindBufferMemory(dev, rbuf, rmem, 0));
   uint8_t *rmap = NULL; CK(vkMapMemory(dev, rmem, 0, 4, 0, (void **)&rmap));

   VkFence fence; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   CK(vkCreateFence(dev, &fci, NULL, &fence));
   VkSemaphore acq, done;
   VkSemaphoreCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
   CK(vkCreateSemaphore(dev, &smci, NULL, &acq));
   CK(vkCreateSemaphore(dev, &smci, NULL, &done));

   const uint32_t sizes[][2] = { {320, 320}, {480, 360}, {640, 480}, {256, 256}, {400, 300} };
   const uint32_t colors[]   = { 0xe03030, 0x30d040, 0x3060e0, 0xe0c020, 0xc030d0 };
   VkSwapchainKHR sc = VK_NULL_HANDLE;
   int total_frames = 0, failures = 0;

   for (int s = 0; s < 5; s++) {
      uint32_t w = sizes[s][0], h = sizes[s][1];
      uint32_t cfg[2] = { w, h };
      xcb_configure_window(conn, win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, cfg);
      xcb_flush(conn);
      usleep(60000);

      VkSurfaceCapabilitiesKHR caps;
      CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surf, &caps));
      VkExtent2D ext = caps.currentExtent;
      VkSwapchainCreateInfoKHR swci = {
         .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
         .surface = surf,
         .minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount,
         .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
         .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
         .imageExtent = ext,
         .imageArrayLayers = 1,
         .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
         .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
         .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
         .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
         .presentMode = VK_PRESENT_MODE_FIFO_KHR,
         .clipped = VK_TRUE,
         .oldSwapchain = sc,
      };
      VkSwapchainKHR new_sc;
      CK(vkCreateSwapchainKHR(dev, &swci, NULL, &new_sc));
      if (sc != VK_NULL_HANDLE) {
         CK(vkDeviceWaitIdle(dev));
         vkDestroySwapchainKHR(dev, sc, NULL);
      }
      sc = new_sc;

      uint32_t icnt = 0; CK(vkGetSwapchainImagesKHR(dev, sc, &icnt, NULL));
      VkImage imgs[8]; CK(vkGetSwapchainImagesKHR(dev, sc, &icnt, imgs));

      uint32_t col = colors[s];
      uint8_t er = (col >> 16) & 0xff, eg = (col >> 8) & 0xff, eb = col & 0xff;

      for (int f = 0; f < 4; f++) {
         uint32_t idx = 0;
         CK(vkAcquireNextImageKHR(dev, sc, 5000000000ull, acq, VK_NULL_HANDLE, &idx));
         CK(vkResetCommandBuffer(cb, 0));
         VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
         CK(vkBeginCommandBuffer(cb, &cbbi));

         VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
         VkImageMemoryBarrier b1 = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = imgs[idx], .subresourceRange = rng };
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);

         VkClearColorValue cv = { .float32 = { er / 255.0f, eg / 255.0f, eb / 255.0f, 1.0f } };
         vkCmdClearColorImage(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rng);

         VkImageMemoryBarrier b2 = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = imgs[idx], .subresourceRange = rng };
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b2);

         VkBufferImageCopy reg = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                   .imageOffset = { (int32_t)ext.width / 2, (int32_t)ext.height / 2, 0 },
                                   .imageExtent = { 1, 1, 1 } };
         vkCmdCopyImageToBuffer(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &reg);

         VkImageMemoryBarrier b3 = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = imgs[idx], .subresourceRange = rng };
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b3);
         CK(vkEndCommandBuffer(cb));

         CK(vkResetFences(dev, 1, &fence));
         VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
         VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acq,
                             .pWaitDstStageMask = &ws, .commandBufferCount = 1, .pCommandBuffers = &cb,
                             .signalSemaphoreCount = 1, .pSignalSemaphores = &done };
         CK(vkQueueSubmit(q, 1, &si, fence));
         VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done,
                                 .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx };
         CK(vkQueuePresentKHR(q, &pi));
         CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull));

         uint32_t gpu_px = ((uint32_t)rmap[2] << 16) | ((uint32_t)rmap[1] << 8) | rmap[0];
         uint32_t win_px = 0, root_px = 0;
         bool win_ok = false, root_ok = false;
         xcb_translate_coordinates_reply_t *tr = xcb_translate_coordinates_reply(
            conn, xcb_translate_coordinates(conn, win, scr->root, (int16_t)(ext.width / 2), (int16_t)(ext.height / 2)), NULL);
         int16_t rx = tr ? tr->dst_x : (int16_t)(ext.width / 2);
         int16_t ry = tr ? tr->dst_y : (int16_t)(ext.height / 2);
         free(tr);

         for (int tries = 0; tries < 50; tries++) {
            win_ok = read_pixel(conn, win, (int16_t)(ext.width / 2), (int16_t)(ext.height / 2), &win_px);
            root_ok = read_pixel(conn, scr->root, rx, ry, &root_px);
            if (win_ok && win_px == gpu_px && root_ok && root_px == gpu_px) break;
            usleep(10000);
         }
         bool pass = (gpu_px == col) && win_ok && (win_px == col) && root_ok && (root_px == col);
         if (!pass) failures++;
         total_frames++;
         if (f == 0 || !pass)
            printf("RESIZE step=%d size=%ux%u frame=%d expect=%06x gpu=%06x win=%06x root(%d,%d)=%06x -> %s\n",
                   s, ext.width, ext.height, f, col, gpu_px, win_px, rx, ry, root_px, pass ? "OK" : "FAIL");
      }
   }

   CK(vkDeviceWaitIdle(dev));
   vkDestroySwapchainKHR(dev, sc, NULL);
   vkDestroySemaphore(dev, acq, NULL);
   vkDestroySemaphore(dev, done, NULL);
   vkDestroyFence(dev, fence, NULL);
   vkUnmapMemory(dev, rmem);
   vkDestroyBuffer(dev, rbuf, NULL);
   vkFreeMemory(dev, rmem, NULL);
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroySurfaceKHR(inst, surf, NULL);
   vkDestroyInstance(inst, NULL);
   xcb_destroy_window(conn, win);
   xcb_disconnect(conn);
   printf("RESIZE_OLDSWAPCHAIN_RESULT frames=%d failures=%d\n", total_frames, failures);
   return failures ? 2 : 0;
}
