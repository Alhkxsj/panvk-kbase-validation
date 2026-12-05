#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CHECK_VK(call)                                                         \
   do {                                                                        \
      VkResult _r = (call);                                                    \
      if (_r != VK_SUCCESS) {                                                  \
         fprintf(stderr, "VK_FAIL %d at %s:%d (%s)\n", (int)_r, __FILE__,      \
                 __LINE__, #call);                                             \
         exit(1);                                                              \
      }                                                                        \
   } while (0)

struct Buffer {
   VkBuffer buf;
   VkDeviceMemory mem;
   VkDeviceAddress addr;
   VkDeviceSize size;
   void *mapped;
};

struct AccelStruct {
   VkAccelerationStructureKHR as;
   struct Buffer buf;
   VkDeviceAddress addr;
   VkDeviceSize size;
};

struct PushConsts {
   uint32_t width;
   uint32_t height;
   uint32_t frameIdx;
   float timeSec;
   float aabbCenterRadius[4];
};

struct GpuStats {
   uint32_t totalRays;
   uint32_t primaryTriHits;
   uint32_t primaryAabbHits;
   uint32_t shadowOccluded;
   uint32_t reflectionHits;
};

static double
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static uint32_t
find_mem_type(VkPhysicalDevice phys, uint32_t type_bits,
              VkMemoryPropertyFlags props)
{
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(phys, &mp);
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
      if ((type_bits & (1u << i)) &&
          (mp.memoryTypes[i].propertyFlags & props) == props)
         return i;
   }
   fprintf(stderr, "No matching memory type (bits=0x%x props=0x%x)\n",
           type_bits, props);
   exit(1);
}

static struct Buffer
create_buffer(VkPhysicalDevice phys, VkDevice dev, VkDeviceSize size,
              VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
              bool need_bda)
{
   struct Buffer b = { .size = size };
   VkBufferCreateInfo bci = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = usage | (need_bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0),
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   CHECK_VK(vkCreateBuffer(dev, &bci, NULL, &b.buf));

   VkMemoryRequirements mr;
   vkGetBufferMemoryRequirements(dev, b.buf, &mr);

   VkMemoryAllocateFlagsInfo afi = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
      .flags = need_bda ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0,
   };
   VkMemoryAllocateInfo mai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = need_bda ? &afi : NULL,
      .allocationSize = mr.size,
      .memoryTypeIndex = find_mem_type(phys, mr.memoryTypeBits, props),
   };
   CHECK_VK(vkAllocateMemory(dev, &mai, NULL, &b.mem));
   CHECK_VK(vkBindBufferMemory(dev, b.buf, b.mem, 0));

   if (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
      CHECK_VK(vkMapMemory(dev, b.mem, 0, size, 0, &b.mapped));

   if (need_bda) {
      VkBufferDeviceAddressInfo ai = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
         .buffer = b.buf,
      };
      b.addr = vkGetBufferDeviceAddress(dev, &ai);
   }
   return b;
}

static void
destroy_buffer(VkDevice dev, struct Buffer *b)
{
   if (b->mapped)
      vkUnmapMemory(dev, b->mem);
   if (b->buf)
      vkDestroyBuffer(dev, b->buf, NULL);
   if (b->mem)
      vkFreeMemory(dev, b->mem, NULL);
   memset(b, 0, sizeof(*b));
}

static VkDeviceSize
align_up(VkDeviceSize v, VkDeviceSize a)
{
   return (v + a - 1) & ~(a - 1);
}

static uint32_t *
load_spv(const char *path, size_t *size_out)
{
   FILE *f = fopen(path, "rb");
   if (!f) {
      fprintf(stderr, "Cannot open SPIR-V file: %s\n", path);
      exit(1);
   }
   fseek(f, 0, SEEK_END);
   long sz = ftell(f);
   fseek(f, 0, SEEK_SET);
   if (sz <= 0 || (sz & 3)) {
      fprintf(stderr, "Invalid SPIR-V size: %ld\n", sz);
      exit(1);
   }
   uint32_t *data = malloc((size_t)sz);
   if (!data || fread(data, 1, (size_t)sz, f) != (size_t)sz) {
      fprintf(stderr, "Failed to read SPIR-V\n");
      exit(1);
   }
   fclose(f);
   *size_out = (size_t)sz;
   return data;
}

/* Generate a UV sphere mesh: returns triangle count */
static uint32_t
gen_uv_sphere(float radius, int slices, int stacks, float **verts_out,
              uint32_t **idx_out, uint32_t *vcount_out)
{
   uint32_t vc = (uint32_t)((stacks + 1) * (slices + 1));
   uint32_t tc = (uint32_t)(stacks * slices * 2);
   float *v = malloc(vc * 3 * sizeof(float));
   uint32_t *idx = malloc(tc * 3 * sizeof(uint32_t));
   const float pi = 3.14159265358979323846f;

   uint32_t vi = 0;
   for (int j = 0; j <= stacks; j++) {
      float phi = pi * (float)j / (float)stacks;
      float sp = sinf(phi), cp = cosf(phi);
      for (int i = 0; i <= slices; i++) {
         float theta = 2.0f * pi * (float)i / (float)slices;
         v[vi * 3 + 0] = radius * sp * cosf(theta);
         v[vi * 3 + 1] = radius * cp;
         v[vi * 3 + 2] = radius * sp * sinf(theta);
         vi++;
      }
   }

   uint32_t ii = 0;
   for (int j = 0; j < stacks; j++) {
      for (int i = 0; i < slices; i++) {
         uint32_t a = (uint32_t)(j * (slices + 1) + i);
         uint32_t b = a + (uint32_t)(slices + 1);
         idx[ii++] = a;
         idx[ii++] = b;
         idx[ii++] = a + 1;
         idx[ii++] = a + 1;
         idx[ii++] = b;
         idx[ii++] = b + 1;
      }
   }
   *verts_out = v;
   *idx_out = idx;
   *vcount_out = vc;
   return tc;
}

/* Generate subdivided checkerboard ground plane (y = 0) */
static uint32_t
gen_ground_plane(float half_size, int grid, float **verts_out,
                 uint32_t **idx_out, uint32_t *vcount_out)
{
   uint32_t vc = (uint32_t)((grid + 1) * (grid + 1));
   uint32_t tc = (uint32_t)(grid * grid * 2);
   float *v = malloc(vc * 3 * sizeof(float));
   uint32_t *idx = malloc(tc * 3 * sizeof(uint32_t));

   uint32_t vi = 0;
   for (int z = 0; z <= grid; z++) {
      float fz = -half_size + (2.0f * half_size) * (float)z / (float)grid;
      for (int x = 0; x <= grid; x++) {
         float fx = -half_size + (2.0f * half_size) * (float)x / (float)grid;
         v[vi * 3 + 0] = fx;
         v[vi * 3 + 1] = 0.0f;
         v[vi * 3 + 2] = fz;
         vi++;
      }
   }

   uint32_t ii = 0;
   for (int z = 0; z < grid; z++) {
      for (int x = 0; x < grid; x++) {
         uint32_t a = (uint32_t)(z * (grid + 1) + x);
         uint32_t b = a + (uint32_t)(grid + 1);
         idx[ii++] = a;
         idx[ii++] = b;
         idx[ii++] = a + 1;
         idx[ii++] = a + 1;
         idx[ii++] = b;
         idx[ii++] = b + 1;
      }
   }
   *verts_out = v;
   *idx_out = idx;
   *vcount_out = vc;
   return tc;
}

/* Generate a 64-triangle crystal double-pyramid / faceted gem */
static uint32_t
gen_crystal_prism(float r, float h, int segs, float **verts_out,
                  uint32_t **idx_out, uint32_t *vcount_out)
{
   uint32_t vc = (uint32_t)(segs * 2 + 2);
   uint32_t tc = (uint32_t)(segs * 4);
   float *v = malloc(vc * 3 * sizeof(float));
   uint32_t *idx = malloc(tc * 3 * sizeof(uint32_t));
   const float pi = 3.14159265358979323846f;

   /* top apex = 0, bottom apex = 1 */
   v[0] = 0.0f; v[1] = h; v[2] = 0.0f;
   v[3] = 0.0f; v[4] = -h; v[5] = 0.0f;
   for (int i = 0; i < segs; i++) {
      float a = 2.0f * pi * (float)i / (float)segs;
      uint32_t u = (uint32_t)(2 + i);
      uint32_t l = (uint32_t)(2 + segs + i);
      v[u * 3 + 0] = r * cosf(a);
      v[u * 3 + 1] = h * 0.35f;
      v[u * 3 + 2] = r * sinf(a);
      v[l * 3 + 0] = r * 0.85f * cosf(a + pi / (float)segs);
      v[l * 3 + 1] = -h * 0.35f;
      v[l * 3 + 2] = r * 0.85f * sinf(a + pi / (float)segs);
   }

   uint32_t ii = 0;
   for (int i = 0; i < segs; i++) {
      uint32_t ni = (uint32_t)((i + 1) % segs);
      uint32_t u0 = (uint32_t)(2 + i), u1 = (uint32_t)(2 + ni);
      uint32_t l0 = (uint32_t)(2 + segs + i), l1 = (uint32_t)(2 + segs + ni);
      /* top cap */
      idx[ii++] = 0; idx[ii++] = u1; idx[ii++] = u0;
      /* mid band */
      idx[ii++] = u0; idx[ii++] = u1; idx[ii++] = l0;
      idx[ii++] = u1; idx[ii++] = l1; idx[ii++] = l0;
      /* bottom cap */
      idx[ii++] = 1; idx[ii++] = l0; idx[ii++] = l1;
   }
   *verts_out = v;
   *idx_out = idx;
   *vcount_out = vc;
   return tc;
}

static VkTransformMatrixKHR
make_transform(float tx, float ty, float tz, float rot_y)
{
   float c = cosf(rot_y), s = sinf(rot_y);
   VkTransformMatrixKHR m = {
      .matrix = {
         {  c, 0.0f,  s, tx },
         { 0.0f, 1.0f, 0.0f, ty },
         { -s, 0.0f,  c, tz },
      },
   };
   return m;
}

static void
resolve_spv_path(char *out, size_t out_sz)
{
   const char *env = getenv("RT_SCENE_SPV");
   if (env && env[0] && access(env, R_OK) == 0) {
      snprintf(out, out_sz, "%s", env);
      return;
   }

   char exe[PATH_MAX];
   ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
   if (n > 0) {
      exe[n] = '\0';
      char *slash = strrchr(exe, '/');
      if (slash) {
         *slash = '\0';
         const char *candidates[] = {
            "%s/shaders/rt_scene.comp.spv",
            "%s/rt_scene.comp.spv",
            "%s/../probes/shaders/rt_scene.comp.spv",
         };
         for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
            snprintf(out, out_sz, candidates[i], exe);
            if (access(out, R_OK) == 0)
               return;
         }
      }
   }
   snprintf(out, out_sz, "build/rt_scene.comp.spv");
}

int
main(int argc, char **argv)
{
   uint32_t width = (argc > 1) ? (uint32_t)atoi(argv[1]) : 1280;
   uint32_t height = (argc > 2) ? (uint32_t)atoi(argv[2]) : 720;
   uint32_t frames = (argc > 3) ? (uint32_t)atoi(argv[3]) : 30;
   const char *ppm_path = (argc > 4 && argv[4][0]) ? argv[4] : NULL;
   char spv_path[PATH_MAX];
   resolve_spv_path(spv_path, sizeof(spv_path));

   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "panvk-rt-scene-probe",
      .apiVersion = VK_API_VERSION_1_3,
   };
   VkInstanceCreateInfo ici = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
   };
   VkInstance inst;
   CHECK_VK(vkCreateInstance(&ici, NULL, &inst));

   uint32_t phys_cnt = 0;
   CHECK_VK(vkEnumeratePhysicalDevices(inst, &phys_cnt, NULL));
   if (phys_cnt == 0) {
      fprintf(stderr, "No Vulkan physical devices found\n");
      return 1;
   }
   VkPhysicalDevice phys_list[16];
   if (phys_cnt > 16) phys_cnt = 16;
   VkResult er = vkEnumeratePhysicalDevices(inst, &phys_cnt, phys_list);
   if (er != VK_SUCCESS && er != VK_INCOMPLETE) {
      fprintf(stderr, "vkEnumeratePhysicalDevices failed: %d\n", er);
      return 1;
   }
   VkPhysicalDevice phys = phys_list[0];
   for (uint32_t i = 0; i < phys_cnt; i++) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(phys_list[i], &p);
      if (p.vendorID == 0x13b5 || strstr(p.deviceName, "Mali") || strstr(p.deviceName, "PanVK")) {
         phys = phys_list[i];
         break;
      }
   }

   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(phys, &props);

   VkPhysicalDeviceAccelerationStructurePropertiesKHR as_props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR,
   };
   VkPhysicalDeviceProperties2 props2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = &as_props,
   };
   vkGetPhysicalDeviceProperties2(phys, &props2);

   uint32_t qf_cnt = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_cnt, NULL);
   VkQueueFamilyProperties *qfs = calloc(qf_cnt, sizeof(*qfs));
   vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_cnt, qfs);
   uint32_t qf_idx = 0;
   for (uint32_t i = 0; i < qf_cnt; i++) {
      if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
         qf_idx = i;
         break;
      }
   }
   free(qfs);

   const char *exts[] = {
      VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
      VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
      VK_KHR_RAY_QUERY_EXTENSION_NAME,
      VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME,
   };

   VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR pf_feat = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR,
      .rayTracingPositionFetch = VK_TRUE,
   };
   VkPhysicalDeviceRayQueryFeaturesKHR rq_feat = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
      .pNext = &pf_feat,
      .rayQuery = VK_TRUE,
   };
   VkPhysicalDeviceAccelerationStructureFeaturesKHR as_feat = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
      .pNext = &rq_feat,
      .accelerationStructure = VK_TRUE,
   };
   VkPhysicalDeviceVulkan12Features v12_feat = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
      .pNext = &as_feat,
      .bufferDeviceAddress = VK_TRUE,
   };
   VkPhysicalDeviceVulkan13Features v13_feat = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
      .pNext = &v12_feat,
      .synchronization2 = VK_TRUE,
   };

   float q_prio = 1.0f;
   VkDeviceQueueCreateInfo dqci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = qf_idx,
      .queueCount = 1,
      .pQueuePriorities = &q_prio,
   };
   VkDeviceCreateInfo dci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &v13_feat,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &dqci,
      .enabledExtensionCount = (uint32_t)(sizeof(exts) / sizeof(exts[0])),
      .ppEnabledExtensionNames = exts,
   };
   VkDevice dev;
   CHECK_VK(vkCreateDevice(phys, &dci, NULL, &dev));
   VkQueue queue;
   vkGetDeviceQueue(dev, qf_idx, 0, &queue);

   PFN_vkGetAccelerationStructureBuildSizesKHR pfnGetBuildSizes =
      (PFN_vkGetAccelerationStructureBuildSizesKHR)vkGetDeviceProcAddr(
         dev, "vkGetAccelerationStructureBuildSizesKHR");
   PFN_vkCreateAccelerationStructureKHR pfnCreateAS =
      (PFN_vkCreateAccelerationStructureKHR)vkGetDeviceProcAddr(
         dev, "vkCreateAccelerationStructureKHR");
   PFN_vkDestroyAccelerationStructureKHR pfnDestroyAS =
      (PFN_vkDestroyAccelerationStructureKHR)vkGetDeviceProcAddr(
         dev, "vkDestroyAccelerationStructureKHR");
   PFN_vkGetAccelerationStructureDeviceAddressKHR pfnGetASAddr =
      (PFN_vkGetAccelerationStructureDeviceAddressKHR)vkGetDeviceProcAddr(
         dev, "vkGetAccelerationStructureDeviceAddressKHR");
   PFN_vkCmdBuildAccelerationStructuresKHR pfnCmdBuildAS =
      (PFN_vkCmdBuildAccelerationStructuresKHR)vkGetDeviceProcAddr(
         dev, "vkCmdBuildAccelerationStructuresKHR");
   PFN_vkCmdWriteAccelerationStructuresPropertiesKHR pfnCmdWriteASProps =
      (PFN_vkCmdWriteAccelerationStructuresPropertiesKHR)vkGetDeviceProcAddr(
         dev, "vkCmdWriteAccelerationStructuresPropertiesKHR");
   PFN_vkCmdCopyAccelerationStructureKHR pfnCmdCopyAS =
      (PFN_vkCmdCopyAccelerationStructureKHR)vkGetDeviceProcAddr(
         dev, "vkCmdCopyAccelerationStructureKHR");

   VkCommandPoolCreateInfo cpci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = qf_idx,
   };
   VkCommandPool cmd_pool;
   CHECK_VK(vkCreateCommandPool(dev, &cpci, NULL, &cmd_pool));

   VkCommandBufferAllocateInfo cbai = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = cmd_pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   VkCommandBuffer cmd;
   CHECK_VK(vkAllocateCommandBuffers(dev, &cbai, &cmd));

   VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VkFence fence;
   CHECK_VK(vkCreateFence(dev, &fci, NULL, &fence));

   VkMemoryPropertyFlags host_vis =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   VkDeviceSize scratch_align =
      as_props.minAccelerationStructureScratchOffsetAlignment
         ? as_props.minAccelerationStructureScratchOffsetAlignment
         : 256;

   /* 1. Build 3 triangle meshes + 1 procedural AABB on GPU */
   float *mesh_v[3];
   uint32_t *mesh_i[3];
   uint32_t mesh_vc[3], mesh_tc[3];
   mesh_tc[0] = gen_uv_sphere(0.85f, 20, 12, &mesh_v[0], &mesh_i[0], &mesh_vc[0]);
   mesh_tc[1] = gen_ground_plane(14.0f, 8, &mesh_v[1], &mesh_i[1], &mesh_vc[1]);
   mesh_tc[2] = gen_crystal_prism(0.65f, 0.95f, 16, &mesh_v[2], &mesh_i[2], &mesh_vc[2]);

   struct Buffer vbuf[3], ibuf[3];
   for (int m = 0; m < 3; m++) {
      vbuf[m] = create_buffer(
         phys, dev, (VkDeviceSize)mesh_vc[m] * 3 * sizeof(float),
         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
         host_vis, true);
      memcpy(vbuf[m].mapped, mesh_v[m], (size_t)vbuf[m].size);

      ibuf[m] = create_buffer(
         phys, dev, (VkDeviceSize)mesh_tc[m] * 3 * sizeof(uint32_t),
         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
         host_vis, true);
      memcpy(ibuf[m].mapped, mesh_i[m], (size_t)ibuf[m].size);

      free(mesh_v[m]);
      free(mesh_i[m]);
   }

   const float aabb_radius = 0.72f;
   VkAabbPositionsKHR aabb_box = {
      -aabb_radius, -aabb_radius, -aabb_radius,
       aabb_radius,  aabb_radius,  aabb_radius,
   };
   struct Buffer aabb_buf = create_buffer(
      phys, dev, sizeof(aabb_box),
      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
      host_vis, true);
   memcpy(aabb_buf.mapped, &aabb_box, sizeof(aabb_box));

   VkAccelerationStructureGeometryKHR blas_geom[4];
   VkAccelerationStructureBuildGeometryInfoKHR blas_bgi[4];
   VkAccelerationStructureBuildSizesInfoKHR blas_sz[4];
   uint32_t blas_prim[4] = { mesh_tc[0], mesh_tc[1], mesh_tc[2], 1 };
   VkDeviceSize max_scratch = 0;

   for (int m = 0; m < 4; m++) {
      memset(&blas_geom[m], 0, sizeof(blas_geom[m]));
      blas_geom[m].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
      blas_geom[m].flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
      if (m < 3) {
         blas_geom[m].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
         blas_geom[m].geometry.triangles = (VkAccelerationStructureGeometryTrianglesDataKHR){
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
            .vertexData = { .deviceAddress = vbuf[m].addr },
            .vertexStride = 3 * sizeof(float),
            .maxVertex = mesh_vc[m] - 1,
            .indexType = VK_INDEX_TYPE_UINT32,
            .indexData = { .deviceAddress = ibuf[m].addr },
         };
      } else {
         blas_geom[m].geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
         blas_geom[m].flags = 0; /* non-opaque procedural AABB */
         blas_geom[m].geometry.aabbs = (VkAccelerationStructureGeometryAabbsDataKHR){
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR,
            .data = { .deviceAddress = aabb_buf.addr },
            .stride = sizeof(VkAabbPositionsKHR),
         };
      }

      blas_bgi[m] = (VkAccelerationStructureBuildGeometryInfoKHR){
         .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
         .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
         .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                  (m < 3 ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_DATA_ACCESS_KHR : 0) |
                  (m == 0 ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR : 0),
         .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
         .geometryCount = 1,
         .pGeometries = &blas_geom[m],
      };

      blas_sz[m] = (VkAccelerationStructureBuildSizesInfoKHR){
         .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
      };
      pfnGetBuildSizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                       &blas_bgi[m], &blas_prim[m], &blas_sz[m]);
      if (blas_sz[m].buildScratchSize > max_scratch)
         max_scratch = blas_sz[m].buildScratchSize;
   }

   /* Instance buffer + TLAS sizing */
   struct Buffer inst_buf = create_buffer(
      phys, dev, 4 * sizeof(VkAccelerationStructureInstanceKHR),
      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
      host_vis, true);

   VkAccelerationStructureGeometryKHR tlas_geom = {
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
      .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
      .geometry.instances = {
         .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
         .data = { .deviceAddress = inst_buf.addr },
      },
   };
   VkAccelerationStructureBuildGeometryInfoKHR tlas_bgi = {
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
      .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
      .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      .geometryCount = 1,
      .pGeometries = &tlas_geom,
   };
   uint32_t tlas_prim = 4;
   VkAccelerationStructureBuildSizesInfoKHR tlas_sz = {
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
   };
   pfnGetBuildSizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                    &tlas_bgi, &tlas_prim, &tlas_sz);
   if (tlas_sz.buildScratchSize > max_scratch)
      max_scratch = tlas_sz.buildScratchSize;

   struct Buffer scratch_buf = create_buffer(
      phys, dev, align_up(max_scratch, scratch_align) + scratch_align,
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      true);
   VkDeviceAddress scratch_addr = align_up(scratch_buf.addr, scratch_align);

   struct AccelStruct blas[4];
   for (int m = 0; m < 4; m++) {
      blas[m].size = blas_sz[m].accelerationStructureSize;
      blas[m].buf = create_buffer(
         phys, dev, blas[m].size,
         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
      VkAccelerationStructureCreateInfoKHR asci = {
         .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
         .buffer = blas[m].buf.buf,
         .size = blas[m].size,
         .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      };
      CHECK_VK(pfnCreateAS(dev, &asci, NULL, &blas[m].as));
      VkAccelerationStructureDeviceAddressInfoKHR adai = {
         .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
         .accelerationStructure = blas[m].as,
      };
      blas[m].addr = pfnGetASAddr(dev, &adai);
      blas_bgi[m].dstAccelerationStructure = blas[m].as;
      blas_bgi[m].scratchData.deviceAddress = scratch_addr;
   }

   /* Query pool for BLAS 0 compacted size */
   VkQueryPoolCreateInfo qpci = {
      .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
      .queryCount = 1,
   };
   VkQueryPool compact_qp;
   CHECK_VK(vkCreateQueryPool(dev, &qpci, NULL, &compact_qp));

   double t_blas0 = now_ms();
   VkCommandBufferBeginInfo cbbi = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
   };
   CHECK_VK(vkBeginCommandBuffer(cmd, &cbbi));
   vkCmdResetQueryPool(cmd, compact_qp, 0, 1);

   for (int m = 0; m < 4; m++) {
      VkAccelerationStructureBuildRangeInfoKHR range = {
         .primitiveCount = blas_prim[m],
      };
      const VkAccelerationStructureBuildRangeInfoKHR *prange = &range;
      pfnCmdBuildAS(cmd, 1, &blas_bgi[m], &prange);

      VkMemoryBarrier2 mb = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
         .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
         .dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
         .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                          VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
      };
      VkDependencyInfo dep = {
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .memoryBarrierCount = 1,
         .pMemoryBarriers = &mb,
      };
      vkCmdPipelineBarrier2(cmd, &dep);
   }

   pfnCmdWriteASProps(cmd, 1, &blas[0].as,
                      VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
                      compact_qp, 0);
   CHECK_VK(vkEndCommandBuffer(cmd));

   VkSubmitInfo si = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
   };
   CHECK_VK(vkQueueSubmit(queue, 1, &si, fence));
   CHECK_VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
   CHECK_VK(vkResetFences(dev, 1, &fence));

   VkDeviceSize compacted_sz = 0;
   CHECK_VK(vkGetQueryPoolResults(dev, compact_qp, 0, 1, sizeof(compacted_sz),
                                  &compacted_sz, sizeof(compacted_sz),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
   if (compacted_sz == 0 || compacted_sz > blas[0].size) {
      fprintf(stderr, "FAIL: invalid compacted BLAS size %" PRIu64 " vs orig %" PRIu64 "\n",
              (uint64_t)compacted_sz, (uint64_t)blas[0].size);
      exit(1);
   }

   /* Compact BLAS 0 on GPU */
   struct AccelStruct blas0_compact = { .size = compacted_sz };
   blas0_compact.buf = create_buffer(
      phys, dev, compacted_sz,
      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
   VkAccelerationStructureCreateInfoKHR casci = {
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      .buffer = blas0_compact.buf.buf,
      .size = compacted_sz,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
   };
   CHECK_VK(pfnCreateAS(dev, &casci, NULL, &blas0_compact.as));
   VkAccelerationStructureDeviceAddressInfoKHR cadai = {
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
      .accelerationStructure = blas0_compact.as,
   };
   blas0_compact.addr = pfnGetASAddr(dev, &cadai);

   CHECK_VK(vkResetCommandBuffer(cmd, 0));
   CHECK_VK(vkBeginCommandBuffer(cmd, &cbbi));
   VkCopyAccelerationStructureInfoKHR cpy = {
      .sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR,
      .src = blas[0].as,
      .dst = blas0_compact.as,
      .mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR,
   };
   pfnCmdCopyAS(cmd, &cpy);
   CHECK_VK(vkEndCommandBuffer(cmd));
   CHECK_VK(vkQueueSubmit(queue, 1, &si, fence));
   CHECK_VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
   CHECK_VK(vkResetFences(dev, 1, &fence));
   double blas_build_ms = now_ms() - t_blas0;

   /* Create TLAS */
   struct AccelStruct tlas = { .size = tlas_sz.accelerationStructureSize };
   tlas.buf = create_buffer(
      phys, dev, tlas.size,
      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
   VkAccelerationStructureCreateInfoKHR tasci = {
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      .buffer = tlas.buf.buf,
      .size = tlas.size,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
   };
   CHECK_VK(pfnCreateAS(dev, &tasci, NULL, &tlas.as));
   tlas_bgi.dstAccelerationStructure = tlas.as;
   tlas_bgi.scratchData.deviceAddress = scratch_addr;

   /* Output framebuffer + GPU ray stats buffer */
   struct Buffer img_buf = create_buffer(
      phys, dev, (VkDeviceSize)width * height * sizeof(uint32_t),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host_vis, false);
   struct Buffer stats_buf = create_buffer(
      phys, dev, sizeof(struct GpuStats),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host_vis, false);

   /* Compute pipeline */
   VkDescriptorSetLayoutBinding bindings[3] = {
      {
         .binding = 0,
         .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      },
      {
         .binding = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      },
      {
         .binding = 2,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      },
   };
   VkDescriptorSetLayoutCreateInfo dslci = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 3,
      .pBindings = bindings,
   };
   VkDescriptorSetLayout dsl;
   CHECK_VK(vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl));

   VkPushConstantRange pcr = {
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      .offset = 0,
      .size = sizeof(struct PushConsts),
   };
   VkPipelineLayoutCreateInfo plci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &dsl,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &pcr,
   };
   VkPipelineLayout pipe_layout;
   CHECK_VK(vkCreatePipelineLayout(dev, &plci, NULL, &pipe_layout));

   size_t spv_sz = 0;
   uint32_t *spv_code = load_spv(spv_path, &spv_sz);
   VkShaderModuleCreateInfo smci = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = spv_sz,
      .pCode = spv_code,
   };
   VkShaderModule sm;
   CHECK_VK(vkCreateShaderModule(dev, &smci, NULL, &sm));
   free(spv_code);

   VkComputePipelineCreateInfo cp_ci = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
         .module = sm,
         .pName = "main",
      },
      .layout = pipe_layout,
   };
   VkPipeline pipeline;
   CHECK_VK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp_ci, NULL, &pipeline));

   VkDescriptorPoolSize dps[2] = {
      { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1 },
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 },
   };
   VkDescriptorPoolCreateInfo dpci = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1,
      .poolSizeCount = 2,
      .pPoolSizes = dps,
   };
   VkDescriptorPool dpool;
   CHECK_VK(vkCreateDescriptorPool(dev, &dpci, NULL, &dpool));

   VkDescriptorSetAllocateInfo dsai = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = dpool,
      .descriptorSetCount = 1,
      .pSetLayouts = &dsl,
   };
   VkDescriptorSet dset;
   CHECK_VK(vkAllocateDescriptorSets(dev, &dsai, &dset));

   VkWriteDescriptorSetAccelerationStructureKHR wds_as = {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
      .accelerationStructureCount = 1,
      .pAccelerationStructures = &tlas.as,
   };
   VkDescriptorBufferInfo img_bi = { img_buf.buf, 0, img_buf.size };
   VkDescriptorBufferInfo stats_bi = { stats_buf.buf, 0, stats_buf.size };
   VkWriteDescriptorSet writes[3] = {
      {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .pNext = &wds_as,
         .dstSet = dset,
         .dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
      },
      {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = dset,
         .dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .pBufferInfo = &img_bi,
      },
      {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = dset,
         .dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .pBufferInfo = &stats_bi,
      },
   };
   vkUpdateDescriptorSets(dev, 3, writes, 0, NULL);

   /* Render N frames with per-frame TLAS dynamic rebuild + multi-bounce RT */
   double total_render_ms = 0.0;
   struct GpuStats frame0_stats = { 0 };
   uint32_t *frame0_pixels = malloc((size_t)width * height * sizeof(uint32_t));

   for (uint32_t f = 0; f < frames; f++) {
      float t = (float)f * 0.05f;
      /* Frame 0 is the canonical pose for semantic pixel verification */
      float gold_x = (f == 0) ? 0.0f : 0.25f * sinf(t);
      float gold_y = (f == 0) ? 1.05f : 1.05f + 0.12f * cosf(t * 2.0f);
      float prism_rot = (f == 0) ? 0.3f : 0.3f + t;
      float aabb_x = (f == 0) ? 1.85f : 1.85f + 0.15f * cosf(t);
      float aabb_y = 0.78f;
      float aabb_z = 0.35f;

      VkAccelerationStructureInstanceKHR instances[4] = {
         {
            .transform = make_transform(gold_x, gold_y, 0.0f, t),
            .instanceCustomIndex = 0,
            .mask = 0xFF,
            .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
            .accelerationStructureReference = blas0_compact.addr,
         },
         {
            .transform = make_transform(0.0f, 0.0f, 0.0f, 0.0f),
            .instanceCustomIndex = 1,
            .mask = 0xFF,
            .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
            .accelerationStructureReference = blas[1].addr,
         },
         {
            .transform = make_transform(-1.85f, 0.95f, 0.20f, prism_rot),
            .instanceCustomIndex = 2,
            .mask = 0xFF,
            .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
            .accelerationStructureReference = blas[2].addr,
         },
         {
            .transform = make_transform(aabb_x, aabb_y, aabb_z, 0.0f),
            .instanceCustomIndex = 3,
            .mask = 0xFF,
            .flags = VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR,
            .accelerationStructureReference = blas[3].addr,
         },
      };
      memcpy(inst_buf.mapped, instances, sizeof(instances));
      memset(stats_buf.mapped, 0, sizeof(struct GpuStats));

      struct PushConsts pc = {
         .width = width,
         .height = height,
         .frameIdx = f,
         .timeSec = t,
         .aabbCenterRadius = { aabb_x, aabb_y, aabb_z, aabb_radius },
      };

      CHECK_VK(vkResetCommandBuffer(cmd, 0));
      CHECK_VK(vkBeginCommandBuffer(cmd, &cbbi));

      VkAccelerationStructureBuildRangeInfoKHR trange = { .primitiveCount = 4 };
      const VkAccelerationStructureBuildRangeInfoKHR *ptrange = &trange;
      pfnCmdBuildAS(cmd, 1, &tlas_bgi, &ptrange);

      VkMemoryBarrier2 mb = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
         .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
         .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
         .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR,
      };
      VkDependencyInfo dep = {
         .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
         .memoryBarrierCount = 1,
         .pMemoryBarriers = &mb,
      };
      vkCmdPipelineBarrier2(cmd, &dep);

      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout,
                              0, 1, &dset, 0, NULL);
      vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                         sizeof(pc), &pc);
      vkCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);

      CHECK_VK(vkEndCommandBuffer(cmd));

      double t0 = now_ms();
      CHECK_VK(vkQueueSubmit(queue, 1, &si, fence));
      CHECK_VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
      double dt = now_ms() - t0;
      CHECK_VK(vkResetFences(dev, 1, &fence));

      if (f == 0) {
         memcpy(&frame0_stats, stats_buf.mapped, sizeof(frame0_stats));
         memcpy(frame0_pixels, img_buf.mapped,
                (size_t)width * height * sizeof(uint32_t));
      } else {
         total_render_ms += dt;
      }
   }

   /* Semantic image verification on canonical frame 0 */
   uint32_t sky_ok = 0, gold_ok = 0, cyan_ok = 0, crimson_ok = 0;
   uint32_t bright_floor = 0, dark_floor = 0;
   for (uint32_t y = 0; y < height; y++) {
      for (uint32_t x = 0; x < width; x++) {
         uint32_t p = frame0_pixels[y * width + x];
         uint32_t r = p & 0xFFu;
         uint32_t g = (p >> 8) & 0xFFu;
         uint32_t b = (p >> 16) & 0xFFu;
         if (y < height / 5 && b > r + 40 && b > 140)
            sky_ok++;
         if (r > 175 && g > 110 && r > b + 35)
            gold_ok++;
         if (g > 150 && b > 160 && b > r + 35)
            cyan_ok++;
         if (r > 140 && r > g + 45 && r > b + 40)
            crimson_ok++;
         if (y > (height * 3) / 4) {
            uint32_t lum = (r * 30 + g * 59 + b * 11) / 100;
            if (lum > 175) bright_floor++;
            else if (lum < 125) dark_floor++;
         }
      }
   }

   if (ppm_path) {
      FILE *fp = fopen(ppm_path, "wb");
      if (fp) {
         fprintf(fp, "P6\n%u %u\n255\n", width, height);
         for (uint32_t i = 0; i < width * height; i++) {
            uint32_t p = frame0_pixels[i];
            unsigned char rgb[3] = {
               (unsigned char)(p & 0xFFu),
               (unsigned char)((p >> 8) & 0xFFu),
               (unsigned char)((p >> 16) & 0xFFu),
            };
            fwrite(rgb, 1, 3, fp);
         }
         fclose(fp);
      }
   }
   free(frame0_pixels);

   double timed_frames = (frames > 1) ? (double)(frames - 1) : 1.0;
   double avg_ms = total_render_ms / timed_frames;
   double fps = (avg_ms > 0.0) ? (1000.0 / avg_ms) : 0.0;
   double mrays_s = (avg_ms > 0.0) ? ((double)frame0_stats.totalRays / (avg_ms * 1000.0)) : 0.0;
   uint32_t total_tris = mesh_tc[0] + mesh_tc[1] + mesh_tc[2];

   bool pass =
      frame0_stats.totalRays > width * height &&
      frame0_stats.primaryTriHits > (width * height) / 4 &&
      frame0_stats.primaryAabbHits > 5000 &&
      frame0_stats.shadowOccluded > 5000 &&
      frame0_stats.reflectionHits > 5000 &&
      sky_ok > (width * height) / 20 &&
      gold_ok > 3000 &&
      cyan_ok > 2000 &&
      crimson_ok > 1000 &&
      bright_floor > 5000 &&
      dark_floor > 5000;

   printf("RT_SCENE device=\"%s\" res=%ux%u tris=%u+1AABB blas_build_ms=%.2f "
          "blas0_compact=%" PRIu64 "/%" PRIu64 " frames=%u avg_ms=%.2f fps=%.2f "
          "rays=%u mrays_s=%.2f tri_hits=%u aabb_hits=%u shadow_hits=%u refl_hits=%u "
          "img_checks(sky=%u gold=%u cyan=%u crimson=%u floor_hi=%u floor_lo=%u) -> %s\n",
          props.deviceName, width, height, total_tris, blas_build_ms,
          (uint64_t)compacted_sz, (uint64_t)blas[0].size, frames, avg_ms, fps,
          frame0_stats.totalRays, mrays_s,
          frame0_stats.primaryTriHits, frame0_stats.primaryAabbHits,
          frame0_stats.shadowOccluded, frame0_stats.reflectionHits,
          sky_ok, gold_ok, cyan_ok, crimson_ok, bright_floor, dark_floor,
          pass ? "PASS" : "FAIL");

   /* Clean teardown (0 leaked objects under VVL) */
   vkDeviceWaitIdle(dev);
   vkDestroyDescriptorPool(dev, dpool, NULL);
   vkDestroyPipeline(dev, pipeline, NULL);
   vkDestroyShaderModule(dev, sm, NULL);
   vkDestroyPipelineLayout(dev, pipe_layout, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   destroy_buffer(dev, &img_buf);
   destroy_buffer(dev, &stats_buf);
   pfnDestroyAS(dev, tlas.as, NULL);
   destroy_buffer(dev, &tlas.buf);
   pfnDestroyAS(dev, blas0_compact.as, NULL);
   destroy_buffer(dev, &blas0_compact.buf);
   for (int m = 0; m < 4; m++) {
      pfnDestroyAS(dev, blas[m].as, NULL);
      destroy_buffer(dev, &blas[m].buf);
   }
   vkDestroyQueryPool(dev, compact_qp, NULL);
   destroy_buffer(dev, &scratch_buf);
   destroy_buffer(dev, &inst_buf);
   destroy_buffer(dev, &aabb_buf);
   for (int m = 0; m < 3; m++) {
      destroy_buffer(dev, &vbuf[m]);
      destroy_buffer(dev, &ibuf[m]);
   }
   vkDestroyFence(dev, fence, NULL);
   vkDestroyCommandPool(dev, cmd_pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);

   return pass ? 0 : 1;
}
