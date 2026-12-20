// Test-only libvulkan.so shim: forwards the Vulkan loader entry points straight to
// a Turnip hwvulkan HAL (POCKET_VK_ICD, default /data/local/tmp/vulkan.pocket.so).
// Lets Zink find the GPU without modifying the guest's read-only /vendor.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <android/log.h>
#include <stdio.h>
#define TRACE(...) do { if (getenv("POCKET_VK_TRACE")) fprintf(stderr, "[vkshim] " __VA_ARGS__); } while (0)

struct hw_module_t;
struct hw_device_t { uint32_t tag, version; struct hw_module_t *module; uint64_t reserved[12]; int (*close)(struct hw_device_t *); };
struct hw_module_methods_t { int (*open)(const struct hw_module_t *, const char *, struct hw_device_t **); };
struct hw_module_t { uint32_t tag; uint16_t mv, hv; const char *id, *name, *author; struct hw_module_methods_t *methods; void *dso; uint64_t reserved[25]; };
typedef struct {
    struct hw_device_t common;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
} hwvulkan_device_t;

static hwvulkan_device_t *g_dev;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static _Atomic(PFN_vkGetDeviceProcAddr) device_proc;

__attribute__((visibility("default"))) VkResult vkCreateInstance(const VkInstanceCreateInfo *, const VkAllocationCallbacks *, VkInstance *);

// Zink resolves both dispatch functions with dlsym before it creates an
// instance. The single HAL only exposes the device resolver after creation.
__attribute__((visibility("default"))) PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char *name) {
    PFN_vkGetDeviceProcAddr resolve = atomic_load(&device_proc);
    return resolve ? resolve(device, name) : NULL;
}

static void load(void) {
    const char *path = getenv("POCKET_VK_ICD");
    if (!path) path = "/data/local/tmp/vulkan.pocket.so";
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { __android_log_print(ANDROID_LOG_ERROR, "pocket-vkshim", "dlopen %s: %s", path, dlerror()); return; }
    struct hw_module_t *hmi = dlsym(h, "HMI");
    TRACE("loaded %s hmi=%p\n", path, (void *)hmi);
    if (!hmi || hmi->methods->open(hmi, "vk0", (struct hw_device_t **)&g_dev)) g_dev = NULL;
}

__attribute__((visibility("default"))) PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance inst, const char *name) {
    pthread_once(&g_once, load);
    TRACE("gipa %p %s dev=%p\n", (void *)inst, name, (void *)g_dev);
    if (!g_dev) return NULL;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)vkCreateInstance;
    if (!inst && !strcmp(name, "vkEnumerateInstanceExtensionProperties")) return (PFN_vkVoidFunction)g_dev->EnumerateInstanceExtensionProperties;
    return g_dev->GetInstanceProcAddr(inst, name);
}

__attribute__((visibility("default"))) VkResult vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out) {
    pthread_once(&g_once, load);
    if (!g_dev) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult result = g_dev->CreateInstance(ci, a, out);
    if (result == VK_SUCCESS)
        atomic_store(&device_proc, (PFN_vkGetDeviceProcAddr)g_dev->GetInstanceProcAddr(*out, "vkGetDeviceProcAddr"));
    return result;
}

__attribute__((visibility("default"))) VkResult vkEnumerateInstanceExtensionProperties(const char *layer, uint32_t *n, VkExtensionProperties *p) {
    pthread_once(&g_once, load);
    return g_dev ? g_dev->EnumerateInstanceExtensionProperties(layer, n, p) : VK_ERROR_INITIALIZATION_FAILED;
}

__attribute__((visibility("default"))) VkResult vkEnumerateInstanceVersion(uint32_t *v) {
    pthread_once(&g_once, load);
    PFN_vkEnumerateInstanceVersion f = g_dev ? (PFN_vkEnumerateInstanceVersion)g_dev->GetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion") : NULL;
    if (f) return f(v);
    *v = VK_API_VERSION_1_0;
    return VK_SUCCESS;
}

__attribute__((visibility("default"))) VkResult vkEnumerateInstanceLayerProperties(uint32_t *n, VkLayerProperties *p) {
    (void)p; *n = 0; return VK_SUCCESS;
}
