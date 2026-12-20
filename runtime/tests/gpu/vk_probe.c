// Minimal Turnip/KGSL probe for the rootless guest: loads a Vulkan ICD directly,
// creates a device, fills a buffer on the GPU and reads it back.
// Built with the pinned Android HAL headers by tools/build_api32_turnip.py.
#define VK_NO_PROTOTYPES
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s = %d\n", #x, r_); return 1; } } while (0)

static double now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "libvulkan_freedreno.so";
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { printf("FAIL dlopen %s: %s\n", path, dlerror()); return 1; }
    struct hw_module_t *hmi = (struct hw_module_t *)dlsym(h, HAL_MODULE_INFO_SYM_AS_STR);
    if (!hmi) { printf("FAIL no HMI\n"); return 1; }
    hwvulkan_device_t *hwdev = NULL;
    if (hmi->methods->open(hmi, HWVULKAN_DEVICE_0, (struct hw_device_t **)&hwdev) || !hwdev) { printf("FAIL hwvulkan open\n"); return 1; }
    printf("module %s by %s\n", hmi->name, hmi->author);
    PFN_vkGetInstanceProcAddr gipa = hwdev->GetInstanceProcAddr;

#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    VkInstance inst = VK_NULL_HANDLE;
    PFN_vkCreateInstance vkCreateInstance = hwdev->CreateInstance;
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    double t0 = now_ms();
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    GI(vkEnumeratePhysicalDevices); GI(vkGetPhysicalDeviceProperties); GI(vkCreateDevice);
    GI(vkGetPhysicalDeviceMemoryProperties); GI(vkGetDeviceProcAddr);
    uint32_t n = 0; CHECK(vkEnumeratePhysicalDevices(inst, &n, NULL));
    if (!n) { printf("FAIL no physical devices\n"); return 1; }
    VkPhysicalDevice pd; n = 1; CHECK(vkEnumeratePhysicalDevices(inst, &n, &pd));
    VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd, &p);
    printf("device: %s api %u.%u.%u driver 0x%x (init %.1f ms)\n", p.deviceName,
           VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion),
           p.driverVersion, now_ms() - t0);

    if (!strstr(p.deviceName, "Turnip")) { printf("FAIL expected Turnip\n"); return 1; }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
    VkDevice dev; CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
#define GD(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkGetDeviceQueue); GD(vkCreateBuffer); GD(vkGetBufferMemoryRequirements); GD(vkAllocateMemory);
    GD(vkBindBufferMemory); GD(vkMapMemory); GD(vkCreateCommandPool); GD(vkAllocateCommandBuffers);
    GD(vkBeginCommandBuffer); GD(vkCmdFillBuffer); GD(vkCmdPipelineBarrier); GD(vkEndCommandBuffer); GD(vkQueueSubmit); GD(vkQueueWaitIdle);
    VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

    const VkDeviceSize size = 64u << 20; // 64 MiB
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer buf; CHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, buf, &mr);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkMemoryPropertyFlags required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t mt = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & required) == required) { mt = i; break; }
    if (mt == UINT32_MAX) { printf("FAIL no coherent host-visible memory\n"); return 1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt };
    VkDeviceMemory mem; CHECK(vkAllocateMemory(dev, &mai, NULL, &mem));
    CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    uint32_t *ptr; CHECK(vkMapMemory(dev, mem, 0, size, 0, (void **)&ptr));
    memset(ptr, 0, size);

    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
    VkCommandPool pool; CHECK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cb; CHECK(vkAllocateCommandBuffers(dev, &cbai, &cb));
    // Android loader normally sets the dispatch pointer; ICD-direct use needs no fixup for Mesa.
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CHECK(vkBeginCommandBuffer(cb, &bi));
    vkCmdFillBuffer(cb, buf, 0, size, 0xC0FFEE42u);
    VkMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &barrier, 0, NULL, 0, NULL);
    CHECK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    double t1 = now_ms();
    CHECK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(q));
    double gpu = now_ms() - t1;
    size_t bad = 0;
    for (size_t i = 0; i < size / 4; i++) if (ptr[i] != 0xC0FFEE42u) bad++;
    printf("fill 64MiB on GPU: %.2f ms (%.1f GB/s), mismatches %zu\n", gpu, size / gpu / 1e6, bad);
    if (bad) { printf("POCKET_VK_PROBE_FAIL\n"); return 1; }
    printf("POCKET_VK_PROBE_PASS\n");
    return 0;
}
