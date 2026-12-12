/* Zero-dependency Vulkan instance layer (VK_LAYER_SR_filter) used ONLY during
 * offline `shader-rewarm rewarm` runs of Valve's `fossilize_replay`.
 *
 * Why this exists:
 *   Valve's `fossilize_replay` enables every Vulkan device extension the GPU
 *   driver advertises. On NVIDIA 620.xx drivers, enabling
 *   `VK_NV_push_constant_bank` changes compiled compute-shader push-constant
 *   bank addressing for `VK_EXT_descriptor_heap` pipelines WITHOUT changing
 *   NVIDIA's GLCache lookup key hash. When a real game (such as vkd3d-proton
 *   3.2 / Path of Exile 2) loads that prewarmed shader without enabling
 *   `VK_NV_push_constant_bank`, the GPU hits an immediate GPCCLIENT_GCC MMU
 *   fault (`Xid 109` / `Xid 31` -> `DXGI_ERROR_DEVICE_REMOVED`).
 *
 * Built with `-shared -fPIC -nostdlib` so it has zero libc / GLIBC symbol
 * version dependencies and works across every Linux distro and C library. */

#include <stddef.h>
#include <stdint.h>

typedef int32_t  VkResult;
typedef uint32_t VkFlags;
typedef void    *VkInstance;
typedef void    *VkPhysicalDevice;
typedef void    *VkDevice;
typedef void   (*PFN_vkVoidFunction)(void);

typedef struct {
    char     extensionName[256];
    uint32_t specVersion;
} VkExtensionProperties;

typedef struct VkLayerInstanceLink_ {
    struct VkLayerInstanceLink_ *pNext;
    PFN_vkVoidFunction (*pfnNextGetInstanceProcAddr)(VkInstance, const char *);
    void *pfnNextGetPhysicalDeviceProcAddr;
} VkLayerInstanceLink;

typedef struct {
    int32_t              sType;
    const void          *pNext;
    int32_t              function;
    VkLayerInstanceLink *pLayerInfo;
} VkLayerInstanceCreateInfo;

typedef struct {
    int32_t            sType;
    const void        *pNext;
    VkFlags            flags;
    const void        *pApplicationInfo;
    uint32_t           enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t           enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef VkResult (*PFN_vkCreateInstance)(
    const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef VkResult (*PFN_vkEnumerateDeviceExtensionProperties)(
    VkPhysicalDevice, const char *, uint32_t *, VkExtensionProperties *);

#define VK_SUCCESS                                    0
#define VK_INCOMPLETE                                 5
#define VK_ERROR_INITIALIZATION_FAILED               (-3)
#define VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO 47
#define VK_LAYER_LINK_INFO                            0

#define DEFAULT_DENY_EXTS "VK_NV_push_constant_bank"

static PFN_vkVoidFunction (*next_gipa)(VkInstance, const char *) = NULL;
static PFN_vkEnumerateDeviceExtensionProperties next_enum = NULL;

static int sr_streq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static void sr_copy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--)
        *d++ = *s++;
}

#if defined(__x86_64__)
static long sr_sys_openat(const char *path, int flags) {
    long ret;
    register long r10 __asm__("r10") = 0;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(257L /* SYS_openat */), "D"(-100L /* AT_FDCWD */),
          "S"(path), "d"((long)flags), "r"(r10)
        : "rcx", "r11", "memory");
    return ret;
}
static long sr_sys_read(int fd, void *buf, size_t len) {
    long ret;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(0L /* SYS_read */), "D"((long)fd), "S"(buf), "d"(len)
        : "rcx", "r11", "memory");
    return ret;
}
static long sr_sys_close(int fd) {
    long ret;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(3L /* SYS_close */), "D"((long)fd)
        : "rcx", "r11", "memory");
    return ret;
}
static void *sr_sys_mmap(size_t len) {
    long ret;
    register long r10 __asm__("r10") = 0x22L; /* MAP_PRIVATE | MAP_ANONYMOUS */
    register long r8  __asm__("r8")  = -1L;
    register long r9  __asm__("r9")  = 0L;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(9L /* SYS_mmap */), "D"(0L), "S"(len), "d"(3L /* PROT_READ|PROT_WRITE */),
          "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory");
    if (ret < 0 && ret >= -4095)
        return NULL;
    return (void *)ret;
}
static void sr_sys_munmap(void *addr, size_t len) {
    long ret;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(11L /* SYS_munmap */), "D"(addr), "S"(len)
        : "rcx", "r11", "memory");
    (void)ret;
}
#define SR_HAVE_SYSCALLS 1
#elif defined(__aarch64__)
static long sr_sys_openat(const char *path, int flags) {
    register long x8 __asm__("x8") = 56; /* SYS_openat */
    register long x0 __asm__("x0") = -100; /* AT_FDCWD */
    register long x1 __asm__("x1") = (long)path;
    register long x2 __asm__("x2") = (long)flags;
    register long x3 __asm__("x3") = 0;
    __asm__ volatile ("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static long sr_sys_read(int fd, void *buf, size_t len) {
    register long x8 __asm__("x8") = 63; /* SYS_read */
    register long x0 __asm__("x0") = (long)fd;
    register long x1 __asm__("x1") = (long)buf;
    register long x2 __asm__("x2") = (long)len;
    __asm__ volatile ("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static long sr_sys_close(int fd) {
    register long x8 __asm__("x8") = 57; /* SYS_close */
    register long x0 __asm__("x0") = (long)fd;
    __asm__ volatile ("svc 0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}
static void *sr_sys_mmap(size_t len) {
    register long x8 __asm__("x8") = 222; /* SYS_mmap */
    register long x0 __asm__("x0") = 0;
    register long x1 __asm__("x1") = (long)len;
    register long x2 __asm__("x2") = 3; /* PROT_READ | PROT_WRITE */
    register long x3 __asm__("x3") = 0x22; /* MAP_PRIVATE | MAP_ANONYMOUS */
    register long x4 __asm__("x4") = -1;
    register long x5 __asm__("x5") = 0;
    __asm__ volatile ("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    if (x0 < 0 && x0 >= -4095)
        return NULL;
    return (void *)x0;
}
static void sr_sys_munmap(void *addr, size_t len) {
    register long x8 __asm__("x8") = 215; /* SYS_munmap */
    register long x0 __asm__("x0") = (long)addr;
    register long x1 __asm__("x1") = (long)len;
    __asm__ volatile ("svc 0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
}
#define SR_HAVE_SYSCALLS 1
#else
#define SR_HAVE_SYSCALLS 0
#endif

static char g_deny_buf[4096];
static int  g_deny_loaded = 0;

static void load_deny_env(void) {
    if (g_deny_loaded)
        return;
    g_deny_loaded = 1;
    g_deny_buf[0] = '\0';

#if SR_HAVE_SYSCALLS
    int fd = (int)sr_sys_openat("/proc/self/environ", 0 /* O_RDONLY */);
    if (fd < 0)
        return;

    size_t raw_cap = 65536;
    char *raw = (char *)sr_sys_mmap(raw_cap);
    if (!raw) {
        sr_sys_close(fd);
        return;
    }

    size_t total = 0;
    while (total + 1 < raw_cap) {
        long n = sr_sys_read(fd, raw + total, raw_cap - 1 - total);
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    sr_sys_close(fd);
    raw[total] = '\0';

    const char prefix[] = "SR_DENY_EXTS=";
    size_t plen = sizeof(prefix) - 1;
    size_t i = 0;
    while (i < total) {
        size_t start = i;
        while (i < total && raw[i] != '\0')
            i++;
        size_t len = i - start;
        if (len > plen) {
            int match = 1;
            for (size_t k = 0; k < plen; k++) {
                if (raw[start + k] != prefix[k]) {
                    match = 0;
                    break;
                }
            }
            if (match) {
                size_t vlen = len - plen;
                if (vlen >= sizeof(g_deny_buf))
                    vlen = sizeof(g_deny_buf) - 1;
                sr_copy(g_deny_buf, raw + start + plen, vlen);
                g_deny_buf[vlen] = '\0';
                break;
            }
        }
        i++;
    }
    sr_sys_munmap(raw, raw_cap);
#endif
}

static int is_denied(const char *ext) {
    load_deny_env();
    const char *list = g_deny_buf[0] ? g_deny_buf : DEFAULT_DENY_EXTS;
    if (sr_streq(list, "none") || sr_streq(list, "0"))
        return 0;

    const char *p = list;
    while (*p) {
        const char *q = p;
        while (*q && *q != ',')
            q++;
        size_t len = (size_t)(q - p);
        if (len > 0) {
            size_t k = 0;
            while (k < len && ext[k] == p[k])
                k++;
            if (k == len && ext[k] == '\0')
                return 1;
        }
        p = (*q == ',') ? (q + 1) : q;
    }
    return 0;
}

static VkResult my_create_instance(const VkInstanceCreateInfo *pCreateInfo,
                                   const void *pAllocator,
                                   VkInstance *pInstance) {
    VkLayerInstanceCreateInfo *chain = (VkLayerInstanceCreateInfo *)pCreateInfo->pNext;
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                      chain->function == VK_LAYER_LINK_INFO)) {
        chain = (VkLayerInstanceCreateInfo *)chain->pNext;
    }
    if (!chain || !chain->pLayerInfo)
        return VK_ERROR_INITIALIZATION_FAILED;

    next_gipa = chain->pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->pLayerInfo = chain->pLayerInfo->pNext;

    PFN_vkCreateInstance next_ci =
        (PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance");
    if (!next_ci)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult r = next_ci(pCreateInfo, pAllocator, pInstance);
    if (r == VK_SUCCESS && pInstance && *pInstance) {
        next_enum = (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(
            *pInstance, "vkEnumerateDeviceExtensionProperties");
    }
    return r;
}

static VkResult my_enum(VkPhysicalDevice pd,
                        const char *layer,
                        uint32_t *pCount,
                        VkExtensionProperties *pProps) {
    if (!next_enum || !pCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (layer && layer[0])
        return next_enum(pd, layer, pCount, pProps);

    uint32_t total = 0;
    VkResult r = next_enum(pd, layer, &total, NULL);
    if (r != VK_SUCCESS)
        return r;
    if (total == 0) {
        *pCount = 0;
        return VK_SUCCESS;
    }

#if SR_HAVE_SYSCALLS
    size_t bytes = (size_t)total * sizeof(VkExtensionProperties);
    size_t map_len = (bytes + 4095UL) & ~4095UL;
    VkExtensionProperties *all = (VkExtensionProperties *)sr_sys_mmap(map_len);
    if (!all)
        return next_enum(pd, layer, pCount, pProps);
#else
    if (total > 512)
        return next_enum(pd, layer, pCount, pProps);
    VkExtensionProperties all_buf[512];
    VkExtensionProperties *all = all_buf;
#endif

    r = next_enum(pd, layer, &total, all);
    if (r != VK_SUCCESS) {
#if SR_HAVE_SYSCALLS
        sr_sys_munmap(all, map_len);
#endif
        return r;
    }

    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; i++) {
        if (!is_denied(all[i].extensionName)) {
            if (kept != i)
                sr_copy(&all[kept], &all[i], sizeof(all[0]));
            kept++;
        }
    }

    if (!pProps) {
        *pCount = kept;
#if SR_HAVE_SYSCALLS
        sr_sys_munmap(all, map_len);
#endif
        return VK_SUCCESS;
    }

    uint32_t n = (*pCount < kept) ? *pCount : kept;
    sr_copy(pProps, all, sizeof(all[0]) * n);
    *pCount = n;
#if SR_HAVE_SYSCALLS
    sr_sys_munmap(all, map_len);
#endif
    return (n < kept) ? VK_INCOMPLETE : VK_SUCCESS;
}

__attribute__((visibility("default")))
PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance inst, const char *name) {
    if (!name)
        return NULL;
    if (sr_streq(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (sr_streq(name, "vkCreateInstance"))
        return (PFN_vkVoidFunction)my_create_instance;
    if (sr_streq(name, "vkEnumerateDeviceExtensionProperties"))
        return (PFN_vkVoidFunction)my_enum;
    if (next_gipa)
        return next_gipa(inst, name);
    return NULL;
}
