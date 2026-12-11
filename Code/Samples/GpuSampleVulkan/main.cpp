// A plain Vulkan app timed with Plasma Profiler: the two SDK files plus plasma_profiler_vulkan.h, nothing else.
//
// The same scene as GpuSampleD3D12: a grid of spinning cubes, drawn in two render passes on the graphics queue (a shadow
// map, then the lit scene) while an async compute pass on a compute queue animates the cubes for the next frame and a
// transfer queue uploads the frame's constants. Queues are synchronised with timeline semaphores. It renders offscreen,
// so it needs no window system; --image writes the last frame to a BMP to check what it drew.
//
//   GpuSampleVulkan [seconds] [--compute-work n] [--shade-work n] [--device n] [--no-calibrated] [--validate]
//                   [--image file.bmp]
//
// --no-calibrated leaves VK_KHR/EXT_calibrated_timestamps off, so the helper calibrates with its host sync instead.
// It streams to a viewer on port 8086 (or one of the next nine) and writes GpuSampleVulkan.plprof to the working
// directory.

#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#  define _CRT_SECURE_NO_WARNINGS // fopen for the BMP
#endif

#include <plasma_profiler.h>
#include <plasma_profiler_vulkan.h>

#include "shaders.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace
{
  constexpr std::uint32_t kWidth = 1280;
  constexpr std::uint32_t kHeight = 720;
  constexpr std::uint32_t kFramesInFlight = 2;
  constexpr std::uint32_t kShadowSize = 2048;
  constexpr std::uint32_t kGridX = 48, kGridY = 16, kGridZ = 48;
  constexpr std::uint32_t kInstances = kGridX * kGridY * kGridZ;
  constexpr std::uint32_t kStreamBytes = 4u << 20; // uploaded every frame on the transfer queue, as a streaming system would
  constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
  constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
  constexpr std::uint64_t kFrameUs = 16600;

  // row-major matrices for row vectors (v * M), left-handed with depth 0..1: the conventions of the D3D12 sample
  struct Mat4
  {
    float m[4][4];
  };

  Mat4 Mul(const Mat4& a, const Mat4& b)
  {
    Mat4 r = {};
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j)
        for (int k = 0; k < 4; ++k)
          r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
  }

  struct Vec3
  {
    float x, y, z;
  };
  Vec3 Sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
  float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
  Vec3 Cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
  Vec3 Normalize(Vec3 a)
  {
    const float l = std::sqrt(Dot(a, a));
    return {a.x / l, a.y / l, a.z / l};
  }

  Mat4 LookAtLH(Vec3 eye, Vec3 at, Vec3 up)
  {
    const Vec3 z = Normalize(Sub(at, eye));
    const Vec3 x = Normalize(Cross(up, z));
    const Vec3 y = Cross(z, x);
    return {{{x.x, y.x, z.x, 0}, {x.y, y.y, z.y, 0}, {x.z, y.z, z.z, 0}, {-Dot(x, eye), -Dot(y, eye), -Dot(z, eye), 1}}};
  }

  Mat4 PerspectiveFovLH(float fovY, float aspect, float zn, float zf)
  {
    const float h = 1.0f / std::tan(fovY * 0.5f);
    const float w = h / aspect;
    const float q = zf / (zf - zn);
    return {{{w, 0, 0, 0}, {0, h, 0, 0}, {0, 0, q, 1}, {0, 0, -q * zn, 0}}};
  }

  Mat4 OrthographicLH(float w, float h, float zn, float zf)
  {
    const float q = 1.0f / (zf - zn);
    return {{{2.0f / w, 0, 0, 0}, {0, 2.0f / h, 0, 0}, {0, 0, q, 0}, {0, 0, -q * zn, 1}}};
  }

  // the std140 layout of Frame in shaders/common.glsl
  struct FrameConstants
  {
    Mat4 viewProj;
    Mat4 lightViewProj;
    float lightDir[4];
    float time;
    std::uint32_t gridX, gridY, gridZ;
    std::uint32_t computeWork, shadeWork;
    float spacing;
    std::uint32_t instanceCount;
  };
  constexpr std::uint32_t kConstantsSize = 256;
  static_assert(sizeof(FrameConstants) <= kConstantsSize, "constants must fit their 256 byte slot");

  constexpr std::uint32_t kInstanceSize = 80; // mat4 + vec4, std430

  // a Vulkan structure with its type set and everything else zero
  template <typename T>
  T Init(VkStructureType type)
  {
    T value = {};
    value.sType = type;
    return value;
  }

  [[noreturn]] void Fail(const char* what, VkResult result)
  {
    std::fprintf(stderr, "GpuSampleVulkan: %s failed (VkResult %d)\n", what, static_cast<int>(result));
    std::exit(1);
  }

#define CHECK_VK(call)               \
  do                                 \
  {                                  \
    const VkResult r_ = (call);      \
    if (r_ != VK_SUCCESS)            \
      Fail(#call, r_);               \
  } while (0)

  // ---- CPU memory: the sample's own allocations, reported through the allocator hooks ----

  std::uint32_t g_memShaders = 0;
  std::uint32_t g_memScene = 0;

  void* TrackedAlloc(std::uint32_t category, std::size_t bytes)
  {
    plp_memory_alloc(category, bytes);
    return std::malloc(bytes);
  }

  void TrackedFree(std::uint32_t category, void* block, std::size_t bytes)
  {
    plp_memory_free(category, bytes);
    std::free(block);
  }

  // ---- frame pacing: 60 frames per second on the CPU clock ----

#if defined(_WIN32)
  void SleepUntil(std::uint64_t deadlineUs)
  {
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const std::uint64_t now = plp_time_us();
    if (timer && deadlineUs > now + 1000)
    {
      LARGE_INTEGER due;
      due.QuadPart = -static_cast<LONGLONG>((deadlineUs - 1000 - now) * 10);
      if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(timer, INFINITE);
    }
    while (plp_time_us() < deadlineUs)
    {
    }
  }
#else
  void SleepUntil(std::uint64_t deadlineUs)
  {
    const std::uint64_t now = plp_time_us();
    if (deadlineUs > now + 1000)
      std::this_thread::sleep_for(std::chrono::microseconds(deadlineUs - 1000 - now));
    while (plp_time_us() < deadlineUs)
    {
    }
  }
#endif

  struct Options
  {
    double seconds = 10.0;
    std::uint32_t computeWork = 40000; // the defaults of GpuSampleD3D12
    std::uint32_t shadeWork = 1200;
    int device = -1;
    bool calibrated = true;
    bool validate = false;
    const char* image = nullptr;
  };

  Options ParseOptions(int argc, char** argv)
  {
    Options o;
    for (int i = 1; i < argc; ++i)
    {
      if (std::strcmp(argv[i], "--compute-work") == 0 && i + 1 < argc)
        o.computeWork = static_cast<std::uint32_t>(std::atoi(argv[++i]));
      else if (std::strcmp(argv[i], "--shade-work") == 0 && i + 1 < argc)
        o.shadeWork = static_cast<std::uint32_t>(std::atoi(argv[++i]));
      else if (std::strcmp(argv[i], "--device") == 0 && i + 1 < argc)
        o.device = std::atoi(argv[++i]);
      else if (std::strcmp(argv[i], "--image") == 0 && i + 1 < argc)
        o.image = argv[++i];
      else if (std::strcmp(argv[i], "--no-calibrated") == 0)
        o.calibrated = false;
      else if (std::strcmp(argv[i], "--validate") == 0)
        o.validate = true;
      else
        o.seconds = std::atof(argv[i]);
    }
    return o;
  }

  // ---- Vulkan helpers ----

  VkDevice g_device = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties g_memoryProperties;

  std::uint32_t FindMemoryType(std::uint32_t typeBits, VkMemoryPropertyFlags flags)
  {
    for (std::uint32_t i = 0; i < g_memoryProperties.memoryTypeCount; ++i)
      if ((typeBits & (1u << i)) && (g_memoryProperties.memoryTypes[i].propertyFlags & flags) == flags)
        return i;
    Fail("FindMemoryType", VK_ERROR_OUT_OF_DEVICE_MEMORY);
  }

  struct Buffer
  {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
  };

  Buffer CreateBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags, const std::vector<std::uint32_t>& families, std::uint64_t& gpuBytes)
  {
    Buffer b;
    VkBufferCreateInfo bi = Init<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bi.size = bytes;
    bi.usage = usage;
    // shared by the queues without ownership transfers
    bi.sharingMode = families.size() > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    bi.queueFamilyIndexCount = families.size() > 1 ? static_cast<std::uint32_t>(families.size()) : 0;
    bi.pQueueFamilyIndices = families.data();
    CHECK_VK(vkCreateBuffer(g_device, &bi, nullptr, &b.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_device, b.buffer, &req);
    VkMemoryAllocateInfo ai = Init<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, flags);
    CHECK_VK(vkAllocateMemory(g_device, &ai, nullptr, &b.memory));
    CHECK_VK(vkBindBufferMemory(g_device, b.buffer, b.memory, 0));
    if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
      CHECK_VK(vkMapMemory(g_device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped));
    gpuBytes += req.size;
    return b;
  }

  void DestroyBuffer(Buffer& b)
  {
    vkDestroyBuffer(g_device, b.buffer, nullptr);
    vkFreeMemory(g_device, b.memory, nullptr);
    b = Buffer();
  }

  struct Image
  {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };

  Image CreateImage(std::uint32_t width, std::uint32_t height, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, std::uint64_t& gpuBytes)
  {
    Image img;
    VkImageCreateInfo ii = Init<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {width, height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    CHECK_VK(vkCreateImage(g_device, &ii, nullptr, &img.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g_device, img.image, &req);
    VkMemoryAllocateInfo ai = Init<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CHECK_VK(vkAllocateMemory(g_device, &ai, nullptr, &img.memory));
    CHECK_VK(vkBindImageMemory(g_device, img.image, img.memory, 0));
    VkImageViewCreateInfo vi = Init<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {aspect, 0, 1, 0, 1};
    CHECK_VK(vkCreateImageView(g_device, &vi, nullptr, &img.view));
    gpuBytes += req.size;
    return img;
  }

  void DestroyImage(Image& img)
  {
    vkDestroyImageView(g_device, img.view, nullptr);
    vkDestroyImage(g_device, img.image, nullptr);
    vkFreeMemory(g_device, img.memory, nullptr);
    img = Image();
  }

  VkShaderModule CreateShader(const std::uint32_t* code, std::size_t bytes)
  {
    VkShaderModuleCreateInfo si = Init<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    si.codeSize = bytes;
    si.pCode = code;
    VkShaderModule module = VK_NULL_HANDLE;
    CHECK_VK(vkCreateShaderModule(g_device, &si, nullptr, &module));
    plp_memory_alloc(g_memShaders, bytes); // the driver's copy, kept until the module is destroyed
    return module;
  }

  bool HasExtension(const std::vector<VkExtensionProperties>& list, const char* name)
  {
    for (const VkExtensionProperties& e : list)
      if (std::strcmp(e.extensionName, name) == 0)
        return true;
    return false;
  }

  VKAPI_ATTR VkBool32 VKAPI_CALL OnValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
  {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
      std::fprintf(stderr, "validation: %s\n", data->pMessage);
    return VK_FALSE;
  }

  void WriteBmp(const char* path, const std::uint8_t* rgba, std::uint32_t width, std::uint32_t height)
  {
    FILE* f = std::fopen(path, "wb");
    if (!f)
    {
      std::fprintf(stderr, "cannot write %s\n", path);
      return;
    }
    const std::uint32_t row = width * 3;
    const std::uint32_t pad = (4 - row % 4) % 4;
    const std::uint32_t dataSize = (row + pad) * height;
    std::uint8_t header[54] = {'B', 'M'};
    auto put32 = [&](int at, std::uint32_t v) { for (int i = 0; i < 4; ++i) header[at + i] = static_cast<std::uint8_t>(v >> (8 * i)); };
    put32(2, 54 + dataSize);
    put32(10, 54);
    put32(14, 40);
    put32(18, width);
    put32(22, height);
    header[26] = 1;
    header[28] = 24;
    put32(34, dataSize);
    std::fwrite(header, 1, sizeof(header), f);
    std::vector<std::uint8_t> line(row + pad, 0);
    for (std::uint32_t y = 0; y < height; ++y)
    {
      const std::uint8_t* src = rgba + static_cast<std::size_t>(height - 1 - y) * width * 4; // BMP rows go bottom up
      for (std::uint32_t x = 0; x < width; ++x)
      {
        line[x * 3 + 0] = src[x * 4 + 2];
        line[x * 3 + 1] = src[x * 4 + 1];
        line[x * 3 + 2] = src[x * 4 + 0];
      }
      std::fwrite(line.data(), 1, line.size(), f);
    }
    std::fclose(f);
  }

  struct QueueInfo
  {
    std::uint32_t family = 0;
    std::uint32_t index = 0;
    VkQueue queue = VK_NULL_HANDLE;
    bool dedicated = false; // a family of its own, not the graphics one
  };
} // namespace

int main(int argc, char** argv)
{
  const Options options = ParseOptions(argc, argv);

  plp_config config;
  plp_config_defaults(&config);
  config.app_name = "GpuSampleVulkan";
  config.capture_path = "GpuSampleVulkan.plprof";
  if (plp_init(&config) != 0)
  {
    std::fprintf(stderr, "plp_init failed (are ports %d to %d all in use?)\n", PLP_DEFAULT_PORT, PLP_DEFAULT_PORT + 9);
    return 1;
  }
  plp_stats stats;
  plp_get_stats(&stats);
  std::printf("Rendering for %.1f s; connect a viewer to port %u\n", options.seconds, static_cast<unsigned>(stats.listen_port));
  std::fflush(stdout);

  g_memShaders = plp_memory_category("Shader modules", "Renderer");
  g_memScene = plp_memory_category("Instance setup", "Scene");

  PLP_SCOPE_BEGIN("Start-up");

  // ---- instance and device ----

  VkApplicationInfo app = Init<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
  app.pApplicationName = "GpuSampleVulkan";
  app.apiVersion = VK_API_VERSION_1_2;
  std::vector<const char*> layers;
  std::vector<const char*> instanceExtensions;
  if (options.validate)
  {
    layers.push_back("VK_LAYER_KHRONOS_validation");
    instanceExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
  }
  VkInstanceCreateInfo ici = Init<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
  ici.pApplicationInfo = &app;
  ici.enabledLayerCount = static_cast<std::uint32_t>(layers.size());
  ici.ppEnabledLayerNames = layers.data();
  ici.enabledExtensionCount = static_cast<std::uint32_t>(instanceExtensions.size());
  ici.ppEnabledExtensionNames = instanceExtensions.data();
  VkInstance instance = VK_NULL_HANDLE;
  CHECK_VK(vkCreateInstance(&ici, nullptr, &instance));

  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
  if (options.validate)
  {
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
    VkDebugUtilsMessengerCreateInfoEXT mi = Init<VkDebugUtilsMessengerCreateInfoEXT>(VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT);
    mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    mi.pfnUserCallback = OnValidation;
    if (create)
      create(instance, &mi, nullptr, &messenger);
  }

  std::uint32_t deviceCount = 0;
  vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);
  std::vector<VkPhysicalDevice> devices(deviceCount);
  vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data());
  if (deviceCount == 0)
  {
    std::fprintf(stderr, "GpuSampleVulkan: no Vulkan device\n");
    return 1;
  }
  VkPhysicalDevice physical = devices[0];
  if (options.device >= 0 && static_cast<std::uint32_t>(options.device) < deviceCount)
    physical = devices[options.device];
  else
  {
    for (VkPhysicalDevice d : devices)
    {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(d, &p);
      if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
      {
        physical = d;
        break;
      }
    }
  }
  VkPhysicalDeviceProperties properties;
  vkGetPhysicalDeviceProperties(physical, &properties);
  vkGetPhysicalDeviceMemoryProperties(physical, &g_memoryProperties);
  std::printf("GPU: %s\n", properties.deviceName);

  // queues: graphics, then a compute and a transfer family of their own when the device has them
  std::uint32_t familyCount = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, nullptr);
  std::vector<VkQueueFamilyProperties> families(familyCount);
  vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, families.data());
  QueueInfo graphics, compute, transfer;
  bool haveGraphics = false;
  for (std::uint32_t f = 0; f < familyCount; ++f)
    if (!haveGraphics && (families[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (families[f].queueFlags & VK_QUEUE_COMPUTE_BIT))
    {
      graphics.family = f;
      haveGraphics = true;
    }
  if (!haveGraphics)
  {
    std::fprintf(stderr, "GpuSampleVulkan: no graphics queue\n");
    return 1;
  }
  compute = graphics;
  transfer = graphics;
  for (std::uint32_t f = 0; f < familyCount; ++f)
  {
    const VkQueueFlags flags = families[f].queueFlags;
    if (!compute.dedicated && (flags & VK_QUEUE_COMPUTE_BIT) && !(flags & VK_QUEUE_GRAPHICS_BIT))
    {
      compute.family = f;
      compute.dedicated = true;
    }
    if (!transfer.dedicated && (flags & VK_QUEUE_TRANSFER_BIT) && !(flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
    {
      transfer.family = f;
      transfer.dedicated = true;
    }
  }
  // without a family of its own, a role takes another queue of the graphics family when there is one
  std::uint32_t graphicsQueues = 1;
  for (QueueInfo* q : {&compute, &transfer})
    if (!q->dedicated && graphicsQueues < families[graphics.family].queueCount)
      q->index = graphicsQueues++;

  std::vector<VkDeviceQueueCreateInfo> queueInfos;
  const float priorities[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  {
    VkDeviceQueueCreateInfo qi = Init<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    qi.queueFamilyIndex = graphics.family;
    qi.queueCount = graphicsQueues;
    qi.pQueuePriorities = priorities;
    queueInfos.push_back(qi);
    for (const QueueInfo* q : {&compute, &transfer})
      if (q->dedicated)
      {
        qi.queueFamilyIndex = q->family;
        qi.queueCount = 1;
        queueInfos.push_back(qi);
      }
  }

  std::uint32_t extensionCount = 0;
  vkEnumerateDeviceExtensionProperties(physical, nullptr, &extensionCount, nullptr);
  std::vector<VkExtensionProperties> available(extensionCount);
  vkEnumerateDeviceExtensionProperties(physical, nullptr, &extensionCount, available.data());
  std::vector<const char*> deviceExtensions;
  bool calibrated = false;
  if (options.calibrated)
  {
    // the KHR name where the driver has it, the older EXT one otherwise; the helper finds either
    if (HasExtension(available, "VK_KHR_calibrated_timestamps"))
      deviceExtensions.push_back("VK_KHR_calibrated_timestamps");
    else if (HasExtension(available, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
      deviceExtensions.push_back(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    calibrated = !deviceExtensions.empty();
  }

  VkPhysicalDeviceVulkan12Features features12 = Init<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
  features12.timelineSemaphore = VK_TRUE;
  features12.hostQueryReset = VK_TRUE; // the transfer queue cannot reset queries in a command buffer
  VkDeviceCreateInfo dci = Init<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
  dci.pNext = &features12;
  dci.queueCreateInfoCount = static_cast<std::uint32_t>(queueInfos.size());
  dci.pQueueCreateInfos = queueInfos.data();
  dci.enabledExtensionCount = static_cast<std::uint32_t>(deviceExtensions.size());
  dci.ppEnabledExtensionNames = deviceExtensions.data();
  CHECK_VK(vkCreateDevice(physical, &dci, nullptr, &g_device));
  const VkDevice device = g_device;
  for (QueueInfo* q : {&graphics, &compute, &transfer})
    vkGetDeviceQueue(device, q->family, q->index, &q->queue);

  std::vector<std::uint32_t> sharedFamilies = {graphics.family};
  for (const QueueInfo* q : {&compute, &transfer})
    if (q->dedicated)
      sharedFamilies.push_back(q->family);

  // one timing context per queue: this is all the profiler needs from the app
  QueueInfo* const queues[3] = {&graphics, &compute, &transfer};
  plp_vulkan* timers[3] = {};
  for (int q = 0; q < 3; ++q)
  {
    plp_vulkan_desc desc;
    plp_vulkan_desc_defaults(&desc);
    desc.instance = instance;
    desc.physical_device = physical;
    desc.device = device;
    desc.queue = queues[q]->queue;
    desc.queue_family = queues[q]->family;
    desc.kind = static_cast<plp_gpu_queue>(q);
    desc.calibrated_timestamps = calibrated;
    desc.host_query_reset = 1;
    timers[q] = plp_vulkan_create(&desc);
    if (!timers[q])
      std::printf("The %s queue cannot write timestamps; its passes are not timed\n", q == 0 ? "graphics" : q == 1 ? "compute" : "transfer");
  }
  {
    plp_vulkan_stats s;
    plp_vulkan_get_stats(timers[0], &s);
    std::printf("Queues: compute %s, transfer %s; clock calibrated with %s\n", compute.dedicated ? "dedicated" : "shares the graphics family",
      transfer.dedicated ? "dedicated" : "shares the graphics family", s.calibrated_timestamps ? "calibrated timestamps" : "a host sync");
  }

  // ---- resources ----

  std::uint64_t gpuRenderTargets = 0, gpuShadow = 0, gpuInstances = 0, gpuUpload = 0, gpuStream = 0, gpuConstants = 0, gpuReadback = 0;

  Image color = CreateImage(kWidth, kHeight, kColorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, gpuRenderTargets);
  Image depth = CreateImage(kWidth, kHeight, kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, gpuRenderTargets);
  Image shadowMap = CreateImage(kShadowSize, kShadowSize, kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, gpuShadow);

  // instances are double buffered: compute writes one while graphics draws the other
  Buffer instances[2];
  for (Buffer& b : instances)
    b = CreateBuffer(static_cast<VkDeviceSize>(kInstanceSize) * kInstances, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, sharedFamilies, gpuInstances);

  // per frame in flight: an upload buffer the CPU writes, and the constants the transfer queue moves to video memory
  Buffer upload[kFramesInFlight];
  Buffer constants[kFramesInFlight];
  for (std::uint32_t i = 0; i < kFramesInFlight; ++i)
  {
    upload[i] = CreateBuffer(kConstantsSize + kStreamBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, sharedFamilies, gpuUpload);
    constants[i] = CreateBuffer(kConstantsSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, sharedFamilies, gpuConstants);
  }
  Buffer stream = CreateBuffer(kStreamBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, sharedFamilies, gpuStream);
  Buffer readback;
  if (options.image)
    readback = CreateBuffer(static_cast<VkDeviceSize>(kWidth) * kHeight * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, {graphics.family}, gpuReadback);

  PLP_GPU_MEMORY("Render targets", gpuRenderTargets);
  PLP_GPU_MEMORY("Shadow map", gpuShadow);
  PLP_GPU_MEMORY("Instance buffers", gpuInstances);
  PLP_GPU_MEMORY("Upload heaps", gpuUpload);
  PLP_GPU_MEMORY("Streamed data", gpuStream);
  PLP_GPU_MEMORY("Constants", gpuConstants);
  if (gpuReadback)
    PLP_GPU_MEMORY("Readback", gpuReadback);

  // the stream's source data: what a streaming system would read from disk, here a pattern built once
  for (std::uint32_t i = 0; i < kFramesInFlight; ++i)
  {
    std::uint32_t* words = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(upload[i].mapped) + kConstantsSize);
    for (std::uint32_t w = 0; w < kStreamBytes / 4; ++w)
      words[w] = w * 2654435761u;
  }

  // ---- render passes ----

  VkRenderPass shadowPass = VK_NULL_HANDLE;
  VkRenderPass mainPass = VK_NULL_HANDLE;
  {
    VkAttachmentDescription a = {};
    a.format = kDepthFormat;
    a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkAttachmentReference depthRef = {0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.pDepthStencilAttachment = &depthRef;
    VkSubpassDependency deps[2] = {};
    // the previous frame's main pass read the shadow map
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    // this frame's main pass reads it
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo rp = Init<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    rp.attachmentCount = 1;
    rp.pAttachments = &a;
    rp.subpassCount = 1;
    rp.pSubpasses = &sp;
    rp.dependencyCount = 2;
    rp.pDependencies = deps;
    CHECK_VK(vkCreateRenderPass(device, &rp, nullptr, &shadowPass));

    VkAttachmentDescription as[2] = {};
    as[0].format = kColorFormat;
    as[0].samples = VK_SAMPLE_COUNT_1_BIT;
    as[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    as[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    as[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    as[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    as[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    as[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    as[1] = a;
    as[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    as[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference colorRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference mainDepthRef = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &colorRef;
    sp.pDepthStencilAttachment = &mainDepthRef;
    VkSubpassDependency mdeps[2] = {};
    // the previous frame's pass and copy are done with the color and depth images
    mdeps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    mdeps[0].dstSubpass = 0;
    mdeps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    mdeps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    mdeps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    mdeps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    // a copy of the image to the readback buffer may follow
    mdeps[1].srcSubpass = 0;
    mdeps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    mdeps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    mdeps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    mdeps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    mdeps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    rp.attachmentCount = 2;
    rp.pAttachments = as;
    rp.pDependencies = mdeps;
    CHECK_VK(vkCreateRenderPass(device, &rp, nullptr, &mainPass));
  }

  VkFramebuffer shadowFramebuffer = VK_NULL_HANDLE;
  VkFramebuffer mainFramebuffer = VK_NULL_HANDLE;
  {
    VkFramebufferCreateInfo fi = Init<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
    fi.renderPass = shadowPass;
    fi.attachmentCount = 1;
    fi.pAttachments = &shadowMap.view;
    fi.width = kShadowSize;
    fi.height = kShadowSize;
    fi.layers = 1;
    CHECK_VK(vkCreateFramebuffer(device, &fi, nullptr, &shadowFramebuffer));
    const VkImageView views[2] = {color.view, depth.view};
    fi.renderPass = mainPass;
    fi.attachmentCount = 2;
    fi.pAttachments = views;
    fi.width = kWidth;
    fi.height = kHeight;
    CHECK_VK(vkCreateFramebuffer(device, &fi, nullptr, &mainFramebuffer));
  }

  // ---- descriptors and pipelines ----

  VkSampler shadowSampler = VK_NULL_HANDLE;
  {
    VkSamplerCreateInfo si = Init<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    si.magFilter = VK_FILTER_LINEAR;
    si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    si.compareEnable = VK_TRUE;
    si.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    si.maxLod = 0.0f;
    CHECK_VK(vkCreateSampler(device, &si, nullptr, &shadowSampler));
  }

  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  {
    VkDescriptorSetLayoutBinding b[3] = {};
    b[0] = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr};
    b[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    b[2] = {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &shadowSampler};
    VkDescriptorSetLayoutCreateInfo li = Init<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    li.bindingCount = 3;
    li.pBindings = b;
    CHECK_VK(vkCreateDescriptorSetLayout(device, &li, nullptr, &setLayout));
  }
  VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
  {
    VkPipelineLayoutCreateInfo pi = Init<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &setLayout;
    CHECK_VK(vkCreatePipelineLayout(device, &pi, nullptr, &pipelineLayout));
  }

  // per slot: graphics draws constants[slot] with the instances computed last frame; compute writes instances[slot]
  VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
  VkDescriptorSet graphicsSets[kFramesInFlight] = {};
  VkDescriptorSet computeSets[kFramesInFlight] = {};
  {
    const VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4}};
    VkDescriptorPoolCreateInfo pi = Init<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    pi.maxSets = 4;
    pi.poolSizeCount = 3;
    pi.pPoolSizes = sizes;
    CHECK_VK(vkCreateDescriptorPool(device, &pi, nullptr, &descriptorPool));
    const VkDescriptorSetLayout layouts[4] = {setLayout, setLayout, setLayout, setLayout};
    VkDescriptorSet sets[4];
    VkDescriptorSetAllocateInfo ai = Init<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    ai.descriptorPool = descriptorPool;
    ai.descriptorSetCount = 4;
    ai.pSetLayouts = layouts;
    CHECK_VK(vkAllocateDescriptorSets(device, &ai, sets));
    for (std::uint32_t s = 0; s < kFramesInFlight; ++s)
    {
      graphicsSets[s] = sets[s];
      computeSets[s] = sets[2 + s];
      const VkDescriptorBufferInfo cb = {constants[s].buffer, 0, kConstantsSize};
      const VkDescriptorBufferInfo drawn = {instances[(s + 1) % 2].buffer, 0, VK_WHOLE_SIZE};
      const VkDescriptorBufferInfo written = {instances[s].buffer, 0, VK_WHOLE_SIZE};
      const VkDescriptorImageInfo shadow = {shadowSampler, shadowMap.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet w[5] = {};
      for (VkWriteDescriptorSet& x : w)
      {
        x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        x.descriptorCount = 1;
      }
      w[0].dstSet = graphicsSets[s];
      w[0].dstBinding = 0;
      w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      w[0].pBufferInfo = &cb;
      w[1].dstSet = graphicsSets[s];
      w[1].dstBinding = 1;
      w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      w[1].pBufferInfo = &drawn;
      w[2].dstSet = graphicsSets[s];
      w[2].dstBinding = 2;
      w[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      w[2].pImageInfo = &shadow;
      w[3].dstSet = computeSets[s];
      w[3].dstBinding = 0;
      w[3].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      w[3].pBufferInfo = &cb;
      w[4].dstSet = computeSets[s];
      w[4].dstBinding = 1;
      w[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      w[4].pBufferInfo = &written;
      vkUpdateDescriptorSets(device, 5, w, 0, nullptr);
    }
  }

  const VkShaderModule csModule = CreateShader(kSpirv_animate_comp, sizeof(kSpirv_animate_comp));
  const VkShaderModule vsShadowModule = CreateShader(kSpirv_shadow_vert, sizeof(kSpirv_shadow_vert));
  const VkShaderModule vsModule = CreateShader(kSpirv_main_vert, sizeof(kSpirv_main_vert));
  const VkShaderModule fsModule = CreateShader(kSpirv_main_frag, sizeof(kSpirv_main_frag));
  const std::size_t shaderBytes = sizeof(kSpirv_animate_comp) + sizeof(kSpirv_shadow_vert) + sizeof(kSpirv_main_vert) + sizeof(kSpirv_main_frag);

  VkPipeline shadowPipeline = VK_NULL_HANDLE;
  VkPipeline mainPipeline = VK_NULL_HANDLE;
  VkPipeline computePipeline = VK_NULL_HANDLE;
  {
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vsShadowModule;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fsModule;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = Init<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    VkPipelineInputAssemblyStateCreateInfo ia = Init<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = Init<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = Init<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    rs.depthBiasEnable = VK_TRUE;
    rs.depthBiasConstantFactor = 1000.0f; // the D3D12 sample's DepthBias
    rs.depthBiasSlopeFactor = 1.5f;
    VkPipelineMultisampleStateCreateInfo ms = Init<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = Init<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    ds.depthTestEnable = VK_TRUE;
    ds.depthWriteEnable = VK_TRUE;
    ds.depthCompareOp = VK_COMPARE_OP_LESS;
    VkPipelineColorBlendAttachmentState blend = {};
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = Init<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    const VkDynamicState dynamic[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = Init<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dynamic;

    VkGraphicsPipelineCreateInfo pi = Init<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    pi.stageCount = 1; // depth only
    pi.pStages = stages;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pDepthStencilState = &ds;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dy;
    pi.layout = pipelineLayout;
    pi.renderPass = shadowPass;
    CHECK_VK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pi, nullptr, &shadowPipeline));

    stages[0].module = vsModule;
    pi.stageCount = 2;
    rs.depthBiasEnable = VK_FALSE;
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    pi.renderPass = mainPass;
    CHECK_VK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pi, nullptr, &mainPipeline));

    VkComputePipelineCreateInfo ci = Init<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = csModule;
    ci.stage.pName = "main";
    ci.layout = pipelineLayout;
    CHECK_VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &computePipeline));
  }

  // ---- command buffers and timeline semaphores ----

  VkCommandPool pools[3] = {};
  VkCommandBuffer commands[3][kFramesInFlight] = {};
  for (int q = 0; q < 3; ++q)
  {
    VkCommandPoolCreateInfo pi = Init<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = queues[q]->family;
    CHECK_VK(vkCreateCommandPool(device, &pi, nullptr, &pools[q]));
    VkCommandBufferAllocateInfo ai = Init<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    ai.commandPool = pools[q];
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = kFramesInFlight;
    CHECK_VK(vkAllocateCommandBuffers(device, &ai, commands[q]));
  }

  // each queue signals frame + 1 when it has finished that frame
  VkSemaphore graphicsDone = VK_NULL_HANDLE, computeDone = VK_NULL_HANDLE, transferDone = VK_NULL_HANDLE;
  for (VkSemaphore* s : {&graphicsDone, &computeDone, &transferDone})
  {
    VkSemaphoreTypeCreateInfo ti = Init<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si = Init<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    si.pNext = &ti;
    CHECK_VK(vkCreateSemaphore(device, &si, nullptr, s));
  }

  const auto submit = [&](VkQueue queue, VkCommandBuffer cmd, std::uint32_t waitCount, const VkSemaphore* waits, const std::uint64_t* waitValues,
                          const VkPipelineStageFlags* waitStages, VkSemaphore signal, std::uint64_t signalValue)
  {
    VkTimelineSemaphoreSubmitInfo ti = Init<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
    ti.waitSemaphoreValueCount = waitCount;
    ti.pWaitSemaphoreValues = waitValues;
    ti.signalSemaphoreValueCount = signal ? 1 : 0;
    ti.pSignalSemaphoreValues = &signalValue;
    VkSubmitInfo si = Init<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.pNext = &ti;
    si.waitSemaphoreCount = waitCount;
    si.pWaitSemaphores = waits;
    si.pWaitDstStageMask = waitStages;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = signal ? 1 : 0;
    si.pSignalSemaphores = &signal;
    CHECK_VK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
  };

  const auto begin = [](VkCommandBuffer cmd)
  {
    CHECK_VK(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo bi = Init<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CHECK_VK(vkBeginCommandBuffer(cmd, &bi));
  };

  // CPU-side setup data, through the allocator hooks
  void* setup = TrackedAlloc(g_memScene, static_cast<std::size_t>(kInstanceSize) * kInstances);
  std::memset(setup, 0, static_cast<std::size_t>(kInstanceSize) * kInstances);

  FrameConstants fc = {};
  const Vec3 lightDir = Normalize({-0.45f, -1.0f, 0.35f});
  fc.lightDir[0] = lightDir.x;
  fc.lightDir[1] = lightDir.y;
  fc.lightDir[2] = lightDir.z;
  {
    const Mat4 view = LookAtLH({0.0f, 58.0f, -118.0f}, {0.0f, -8.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
    const Mat4 proj = PerspectiveFovLH(50.0f * 3.14159265f / 180.0f, static_cast<float>(kWidth) / kHeight, 1.0f, 400.0f);
    fc.viewProj = Mul(view, proj);
    const Mat4 lightView = LookAtLH({lightDir.x * -150.0f, lightDir.y * -150.0f, lightDir.z * -150.0f}, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f});
    const Mat4 lightProj = OrthographicLH(165.0f, 165.0f, 1.0f, 320.0f);
    fc.lightViewProj = Mul(lightView, lightProj);
  }
  fc.gridX = kGridX;
  fc.gridY = kGridY;
  fc.gridZ = kGridZ;
  fc.computeWork = options.computeWork;
  fc.shadeWork = options.shadeWork;
  fc.spacing = 2.2f;
  fc.instanceCount = kInstances;

  // pre-roll: the first frame draws the instances of "frame -1", so compute them once up front on the graphics queue
  {
    std::memcpy(upload[1].mapped, &fc, sizeof(fc));
    VkCommandBuffer cmd = commands[0][1];
    begin(cmd);
    const VkBufferCopy region = {0, 0, kConstantsSize};
    vkCmdCopyBuffer(cmd, upload[1].buffer, constants[1].buffer, 1, &region);
    VkMemoryBarrier mb = Init<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &computeSets[1], 0, nullptr);
    vkCmdDispatch(cmd, (kInstances + 63) / 64, 1, 1);
    CHECK_VK(vkEndCommandBuffer(cmd));
    submit(graphics.queue, cmd, 0, nullptr, nullptr, nullptr, VK_NULL_HANDLE, 0);
    CHECK_VK(vkQueueWaitIdle(graphics.queue));
  }

  PLP_SCOPE_END(); // Start-up
  PLP_MARKER(PLP_MARKER_SCENE, "Scene ready");

  // ---- frames ----

  const std::uint64_t start = plp_time_us();
  const std::uint64_t end = start + static_cast<std::uint64_t>(options.seconds * 1e6);
  std::uint64_t nextFrame = start;
  std::uint64_t frame = 0;
  while (plp_time_us() < end)
  {
    PLP_FRAME();
    const std::uint32_t slot = static_cast<std::uint32_t>(frame % kFramesInFlight);

    {
      // every queue has finished the frame that last used this slot
      PLP_SCOPE_BEGIN("Wait for GPU");
      if (frame >= kFramesInFlight)
      {
        const VkSemaphore sems[3] = {graphicsDone, computeDone, transferDone};
        const std::uint64_t values[3] = {frame - 1, frame - 1, frame - 1};
        VkSemaphoreWaitInfo wi = Init<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
        wi.semaphoreCount = 3;
        wi.pSemaphores = sems;
        wi.pValues = values;
        CHECK_VK(vkWaitSemaphores(device, &wi, UINT64_MAX));
      }
      PLP_SCOPE_END();
    }

    PLP_SCOPE_BEGIN("Update");
    fc.time = static_cast<float>(static_cast<double>(plp_time_us() - start) * 1e-6);
    std::memcpy(upload[slot].mapped, &fc, sizeof(fc));
    PLP_SCOPE_END();

    // transfer queue: this frame's constants and streamed data
    {
      PLP_SCOPE_BEGIN("Record upload");
      VkCommandBuffer cmd = commands[2][slot];
      begin(cmd);
      plp_vulkan_new_frame(timers[2], cmd);
      const std::uint32_t pass = plp_vulkan_begin(timers[2], cmd, "Upload");
      const VkBufferCopy constantsRegion = {0, 0, kConstantsSize};
      const VkBufferCopy streamRegion = {kConstantsSize, 0, kStreamBytes};
      vkCmdCopyBuffer(cmd, upload[slot].buffer, constants[slot].buffer, 1, &constantsRegion);
      vkCmdCopyBuffer(cmd, upload[slot].buffer, stream.buffer, 1, &streamRegion);
      plp_vulkan_end(timers[2], cmd, pass);
      CHECK_VK(vkEndCommandBuffer(cmd));
      submit(transfer.queue, cmd, 0, nullptr, nullptr, nullptr, transferDone, frame + 1);
      PLP_SCOPE_END();
    }

    // compute queue: the instances of the next frame, once the previous frame has stopped drawing that buffer
    {
      PLP_SCOPE_BEGIN("Record compute");
      VkCommandBuffer cmd = commands[1][slot];
      begin(cmd);
      plp_vulkan_new_frame(timers[1], cmd);
      const std::uint32_t pass = plp_vulkan_begin(timers[1], cmd, "Animate instances");
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &computeSets[slot], 0, nullptr);
      vkCmdDispatch(cmd, (kInstances + 63) / 64, 1, 1);
      plp_vulkan_end(timers[1], cmd, pass);
      plp_vulkan_counts(timers[1], pass, 0, 1, 0);
      CHECK_VK(vkEndCommandBuffer(cmd));
      const VkSemaphore waits[2] = {transferDone, graphicsDone};
      const std::uint64_t values[2] = {frame + 1, frame};
      const VkPipelineStageFlags stages[2] = {VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT};
      submit(compute.queue, cmd, 2, waits, values, stages, computeDone, frame + 1);
      PLP_SCOPE_END();
    }

    // graphics queue: shadow map, then the lit scene
    {
      PLP_SCOPE_BEGIN("Record graphics");
      VkCommandBuffer cmd = commands[0][slot];
      begin(cmd);
      plp_vulkan_new_frame(timers[0], cmd);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0, 1, &graphicsSets[slot], 0, nullptr);

      std::uint32_t pass = plp_vulkan_begin(timers[0], cmd, "Shadow map");
      {
        VkClearValue clear = {};
        clear.depthStencil.depth = 1.0f;
        VkRenderPassBeginInfo rb = Init<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        rb.renderPass = shadowPass;
        rb.framebuffer = shadowFramebuffer;
        rb.renderArea.extent = {kShadowSize, kShadowSize};
        rb.clearValueCount = 1;
        rb.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        // a flipped viewport: y points up in clip space, as in Direct3D
        const VkViewport vp = {0.0f, static_cast<float>(kShadowSize), static_cast<float>(kShadowSize), -static_cast<float>(kShadowSize), 0.0f, 1.0f};
        const VkRect2D sc = {{0, 0}, {kShadowSize, kShadowSize}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline);
        vkCmdDraw(cmd, 36, kInstances, 0, 0);
        vkCmdEndRenderPass(cmd);
      }
      plp_vulkan_end(timers[0], cmd, pass);
      plp_vulkan_counts(timers[0], pass, 1, 0, 1);

      pass = plp_vulkan_begin(timers[0], cmd, "Main pass");
      {
        VkClearValue clears[2] = {};
        clears[0].color = {{0.06f, 0.07f, 0.09f, 1.0f}};
        clears[1].depthStencil.depth = 1.0f;
        VkRenderPassBeginInfo rb = Init<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        rb.renderPass = mainPass;
        rb.framebuffer = mainFramebuffer;
        rb.renderArea.extent = {kWidth, kHeight};
        rb.clearValueCount = 2;
        rb.pClearValues = clears;
        vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        const VkViewport vp = {0.0f, static_cast<float>(kHeight), static_cast<float>(kWidth), -static_cast<float>(kHeight), 0.0f, 1.0f};
        const VkRect2D sc = {{0, 0}, {kWidth, kHeight}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, mainPipeline);
        vkCmdDraw(cmd, 36, kInstances, 0, 0);
        vkCmdEndRenderPass(cmd);
      }
      plp_vulkan_end(timers[0], cmd, pass);
      plp_vulkan_counts(timers[0], pass, 1, 0, 2);
      CHECK_VK(vkEndCommandBuffer(cmd));

      // the constants of this frame and the instances computed in the previous one
      const VkSemaphore waits[2] = {transferDone, computeDone};
      const std::uint64_t values[2] = {frame + 1, frame};
      const VkPipelineStageFlags stages[2] = {VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT};
      submit(graphics.queue, cmd, 2, waits, values, stages, graphicsDone, frame + 1);
      PLP_SCOPE_END();
    }

    PLP_COUNTER("Instances", kInstances);
    ++frame;

    nextFrame += kFrameUs;
    if (nextFrame < plp_time_us())
      nextFrame = plp_time_us(); // after a late frame the schedule moves instead of catching up
    PLP_SCOPE_BEGIN("Wait for next frame");
    SleepUntil(nextFrame);
    PLP_SCOPE_END();
  }

  // ---- shutdown ----

  CHECK_VK(vkDeviceWaitIdle(device));
  for (plp_vulkan* t : timers)
    plp_vulkan_new_frame(t, VK_NULL_HANDLE); // reports the last frames

  plp_vulkan_stats timing = {};
  plp_vulkan_get_stats(timers[0], &timing);
  plp_shutdown();
  std::printf("Wrote GpuSampleVulkan.plprof (%llu frames, %llu graphics passes timed, %llu frames not timed, %llu calibrations)\n",
    static_cast<unsigned long long>(frame), static_cast<unsigned long long>(timing.passes_reported), static_cast<unsigned long long>(timing.frames_skipped),
    static_cast<unsigned long long>(timing.calibrations));

  if (options.image && frame > 0)
  {
    // the last frame's image, copied to the readback buffer once the capture is closed, so the copy is not part of a frame
    VkCommandBuffer cmd = commands[0][0];
    begin(cmd);
    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kWidth, kHeight, 1};
    vkCmdCopyImageToBuffer(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &region);
    CHECK_VK(vkEndCommandBuffer(cmd));
    submit(graphics.queue, cmd, 0, nullptr, nullptr, nullptr, VK_NULL_HANDLE, 0);
    CHECK_VK(vkQueueWaitIdle(graphics.queue));
    WriteBmp(options.image, static_cast<const std::uint8_t*>(readback.mapped), kWidth, kHeight);
    std::printf("Wrote %s\n", options.image);
  }

  for (plp_vulkan*& t : timers)
    plp_vulkan_destroy(t);
  TrackedFree(g_memScene, setup, static_cast<std::size_t>(kInstanceSize) * kInstances);
  for (VkSemaphore s : {graphicsDone, computeDone, transferDone})
    vkDestroySemaphore(device, s, nullptr);
  for (VkCommandPool p : pools)
    vkDestroyCommandPool(device, p, nullptr);
  for (VkPipeline p : {shadowPipeline, mainPipeline, computePipeline})
    vkDestroyPipeline(device, p, nullptr);
  for (VkShaderModule m : {csModule, vsShadowModule, vsModule, fsModule})
    vkDestroyShaderModule(device, m, nullptr);
  plp_memory_free(g_memShaders, shaderBytes);
  vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
  vkDestroyDescriptorPool(device, descriptorPool, nullptr);
  vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
  vkDestroySampler(device, shadowSampler, nullptr);
  vkDestroyFramebuffer(device, shadowFramebuffer, nullptr);
  vkDestroyFramebuffer(device, mainFramebuffer, nullptr);
  vkDestroyRenderPass(device, shadowPass, nullptr);
  vkDestroyRenderPass(device, mainPass, nullptr);
  if (readback.buffer)
    DestroyBuffer(readback);
  DestroyBuffer(stream);
  for (std::uint32_t i = 0; i < kFramesInFlight; ++i)
  {
    DestroyBuffer(upload[i]);
    DestroyBuffer(constants[i]);
  }
  for (Buffer& b : instances)
    DestroyBuffer(b);
  DestroyImage(shadowMap);
  DestroyImage(depth);
  DestroyImage(color);
  vkDestroyDevice(device, nullptr);
  if (messenger)
  {
    auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
    if (destroy)
      destroy(instance, messenger, nullptr);
  }
  vkDestroyInstance(instance, nullptr);
  return 0;
}
