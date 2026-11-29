#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

extern void vk_boot_logf(const char *fmt, ...);

void ohos_probe_log_env(void) {
    static const char *const keys[] = {
        "TOTK_OPERATION_MODE", "TOTK_ROMFS_PATCHES", "TOTK_RENDER_RES", "ODYSSEY_SCENE_START",
        "DM_OHOS_GPU_PROBE", "DM_VK_PRESENT_FILTER", "DM_VK_POLLWAIT", "DM_VK_CB_DRAWS",
        "DM_VK_MT_REPLAY", "DM_VK_PASS_SPLIT", "DM_VK_MEM_DIAG", "DM_VK_PASS_TIMES",
        "DM_VK_PROF_SLOW", "DM_VK_PROF_MS", "DM_NVN_PROF", "DM_NVN_TSV", "DM_NVN_TSV_CALLS", "SMO_DISABLE_SPIN_SAMPLER",
        "SMO_VKLOG_NO_FLUSH"
    };
    char buf[1024];
    int off = snprintf(buf, sizeof(buf), "[env-active]");
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *v = getenv(keys[i]);
        if (v && *v && off > 0 && (size_t)off < sizeof(buf)) {
            off += snprintf(buf + off, sizeof(buf) - (size_t)off, " %s=%s", keys[i], v);
        }
    }
    vk_boot_logf("%s", buf);
}

static int has_vk_ext(const VkExtensionProperties *ex, uint32_t ne, const char *name) {
    for (uint32_t i = 0; i < ne; i++) {
        if (strcmp(ex[i].extensionName, name) == 0) return 1;
    }
    return 0;
}

void ohos_probe_vk_extensions(const VkExtensionProperties *ex, uint32_t ne) {
    if (!ex) return;
    vk_boot_logf("[vk-ext] count=%u", ne);
    for (uint32_t i = 0; i < ne; i += 6) {
        char buf[1024];
        int off = 0;
        uint32_t end = i + 6 < ne ? i + 6 : ne;
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, "[vk-ext] [%u..%u]", i, end - 1);
        for (uint32_t j = i; j < end && off > 0 && (size_t)off < sizeof(buf); j++) {
            off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s%s(v%u)",
                            j == i ? " " : ", ", ex[j].extensionName, ex[j].specVersion);
        }
        vk_boot_logf("%s", buf);
    }
    vk_boot_logf("[vk-ext-key] ext_mem_host=%d ext_mem_dmabuf=%d khr_mem_fd=%d ohos_ext_mem=%d desc_buf=%d push_desc=%d depth_clip_ctl=%d",
                 has_vk_ext(ex, ne, "VK_EXT_external_memory_host"),
                 has_vk_ext(ex, ne, "VK_EXT_external_memory_dma_buf"),
                 has_vk_ext(ex, ne, "VK_KHR_external_memory_fd"),
                 has_vk_ext(ex, ne, "VK_OHOS_external_memory"),
                 has_vk_ext(ex, ne, "VK_EXT_descriptor_buffer"),
                 has_vk_ext(ex, ne, "VK_KHR_push_descriptor"),
                 has_vk_ext(ex, ne, "VK_EXT_depth_clip_control"));
}

typedef struct {
    char extensionName[256];
    uint32_t version;
} ohos_xeg_ext_prop_t;

typedef VkResult (VKAPI_PTR *pfn_xeg_enum_ext_t)(VkPhysicalDevice, uint32_t *, ohos_xeg_ext_prop_t *);

void ohos_probe_xengine(VkPhysicalDevice pd) {
    void *hx = dlopen("libxengine.so", RTLD_LAZY);
    if (!hx) {
        const char *err = dlerror();
        vk_boot_logf("[xeg] dlopen libxengine.so failed: %s", err ? err : "unknown");
        return;
    }
    pfn_xeg_enum_ext_t fn_enum = (pfn_xeg_enum_ext_t)dlsym(hx, "HMS_XEG_EnumerateDeviceExtensionProperties");
    if (!fn_enum) {
        vk_boot_logf("[xeg] HMS_XEG_EnumerateDeviceExtensionProperties missing");
        return;
    }
    uint32_t count = 0;
    VkResult vr = fn_enum(pd, &count, NULL);
    /* 复核 P1：部分实现数量查询合法返回 VK_INCOMPLETE，与 VK_SUCCESS 一并接受；
     * 其余 vr 直接返回（此时尚无堆分配）。 */
    if ((vr != VK_SUCCESS && vr != VK_INCOMPLETE) || count == 0) {
        vk_boot_logf("[xeg] count=%u vr=%d", count, (int)vr);
        return;
    }
    const uint32_t cap = count;   /* 第一次返回的容量：第二次枚举以它为上界 */
    ohos_xeg_ext_prop_t *props = (ohos_xeg_ext_prop_t *)calloc(cap, sizeof(*props));
    if (!props) {
        vk_boot_logf("[xeg] calloc(%u) failed", cap);
        return;
    }
    uint32_t count2 = cap;
    vr = fn_enum(pd, &count2, props);
    if (vr != VK_SUCCESS && vr != VK_INCOMPLETE) {
        vk_boot_logf("[xeg] enum2 vr=%d", (int)vr);
        free(props);
        return;
    }
    /* 复核 P1：两次枚举间扩展数可能变化，第二次 count 超过第一次分配容量 cap 时截断，禁止越界读 props。 */
    uint32_t n = count2;
    if (n > cap) {
        vk_boot_logf("[xeg] enum2 count %u > cap %u, truncated", n, cap);
        n = cap;
    }
    int has_su = 0, has_vrs = 0, has_tu = 0;
    vk_boot_logf("[xeg] count=%u vr=%d", n, (int)vr);
    for (uint32_t i = 0; i < n; i++) {
        vk_boot_logf("[xeg] ext[%u]=%s v%u", i, props[i].extensionName, props[i].version);
        if (strcmp(props[i].extensionName, "XEG_spatial_upscale") == 0) has_su = 1;
        if (strcmp(props[i].extensionName, "XEG_adaptive_vrs") == 0) has_vrs = 1;
        if (strcmp(props[i].extensionName, "XEG_temporal_upscale") == 0) has_tu = 1;
    }
    vk_boot_logf("[xeg-key] spatial_upscale=%d adaptive_vrs=%d temporal_upscale=%d", has_su, has_vrs, has_tu);
    free(props);
}

typedef int32_t (*pfn_gp_create_ip_t)(void **);
typedef int32_t (*pfn_gp_destroy_ip_t)(void **);
typedef int32_t (*pfn_gp_set_bundle_t)(void *, const char *);
typedef int32_t (*pfn_gp_init_t)(void *);
typedef int32_t (*pfn_gp_query_gpu_t)(void **);
typedef int32_t (*pfn_gp_destroy_gpu_t)(void **);
typedef int32_t (*pfn_gp_gpu_i32_t)(void *, int32_t *);
typedef int32_t (*pfn_gp_create_tp_t)(void **);
typedef int32_t (*pfn_gp_destroy_tp_t)(void **);
typedef int32_t (*pfn_gp_tp_pred_t)(void *, bool);
typedef int32_t (*pfn_gp_query_therm_t)(void *, void **);
typedef int32_t (*pfn_gp_destroy_therm_t)(void **);
typedef int32_t (*pfn_gp_therm_i32_t)(void *, int32_t *);

static void *gpu_probe_thread(void *arg) {
    (void)arg;
    void *hg = dlopen("libgame_performance.z.so", RTLD_LAZY);
    if (!hg) {
        const char *err = dlerror();
        vk_boot_logf("[gpu-probe] dlopen libgame_performance.z.so failed: %s", err ? err : "unknown");
        return NULL;
    }
    pfn_gp_create_ip_t gp_create_ip = (pfn_gp_create_ip_t)dlsym(hg, "HMS_GamePerformance_CreateInitParameters");
    pfn_gp_destroy_ip_t gp_destroy_ip = (pfn_gp_destroy_ip_t)dlsym(hg, "HMS_GamePerformance_DestroyInitParameters");
    pfn_gp_set_bundle_t gp_set_bundle = (pfn_gp_set_bundle_t)dlsym(hg, "HMS_GamePerformance_InitParameters_SetBundleName");
    pfn_gp_set_bundle_t gp_set_version = (pfn_gp_set_bundle_t)dlsym(hg, "HMS_GamePerformance_InitParameters_SetAppVersion");
    pfn_gp_init_t gp_init = (pfn_gp_init_t)dlsym(hg, "HMS_GamePerformance_Init");
    pfn_gp_query_gpu_t gp_query_gpu = (pfn_gp_query_gpu_t)dlsym(hg, "HMS_GamePerformance_QueryGpuInfo");
    pfn_gp_destroy_gpu_t gp_destroy_gpu = (pfn_gp_destroy_gpu_t)dlsym(hg, "HMS_GamePerformance_DestroyGpuInfo");
    pfn_gp_gpu_i32_t gp_freq = (pfn_gp_gpu_i32_t)dlsym(hg, "HMS_GamePerformance_GpuInfo_GetCurrentFrequency");
    pfn_gp_gpu_i32_t gp_load = (pfn_gp_gpu_i32_t)dlsym(hg, "HMS_GamePerformance_GpuInfo_GetGpuLoadLevel");
    pfn_gp_gpu_i32_t gp_bw = (pfn_gp_gpu_i32_t)dlsym(hg, "HMS_GamePerformance_GpuInfo_GetBandwidthLoadLevel");

    if (!gp_create_ip || !gp_destroy_ip || !gp_set_bundle || !gp_set_version || !gp_init ||
        !gp_query_gpu || !gp_destroy_gpu || !gp_freq || !gp_load || !gp_bw) {
        vk_boot_logf("[gpu-probe] missing symbols in libgame_performance.z.so");
        return NULL;
    }

    void *ip = NULL;
    int32_t rc_ip = gp_create_ip(&ip);
    if (rc_ip != 0 || !ip) {
        vk_boot_logf("[gpu-probe] CreateInitParameters rc=%d", (int)rc_ip);
        return NULL;
    }
    int32_t rc_bundle = gp_set_bundle(ip, "com.vibecc.smo");
    int32_t rc_version = gp_set_version(ip, "1.4.1");
    int32_t rc_init = gp_init(ip);
    gp_destroy_ip(&ip);
    vk_boot_logf("[gpu-probe] Init rc=%d (bundle=%d version=%d)", (int)rc_init, (int)rc_bundle, (int)rc_version);
    if (rc_init != 0) return NULL;

    pfn_gp_create_tp_t gp_create_tp = (pfn_gp_create_tp_t)dlsym(hg, "HMS_GamePerformance_CreateThermalInfoQueryParameters");
    pfn_gp_destroy_tp_t gp_destroy_tp = (pfn_gp_destroy_tp_t)dlsym(hg, "HMS_GamePerformance_DestroyThermalInfoQueryParameters");
    pfn_gp_tp_pred_t gp_tp_pred = (pfn_gp_tp_pred_t)dlsym(hg, "HMS_GamePerformance_ThermalInfoQueryParameters_SetNeedsPrediction");
    pfn_gp_query_therm_t gp_query_therm = (pfn_gp_query_therm_t)dlsym(hg, "HMS_GamePerformance_QueryThermalInfo");
    pfn_gp_destroy_therm_t gp_destroy_therm = (pfn_gp_destroy_therm_t)dlsym(hg, "HMS_GamePerformance_DestroyThermalInfo");
    pfn_gp_therm_i32_t gp_therm_lvl = (pfn_gp_therm_i32_t)dlsym(hg, "HMS_GamePerformance_ThermalInfo_GetThermalLevel");

    if (gp_create_tp && gp_destroy_tp && gp_query_therm && gp_destroy_therm && gp_therm_lvl) {
        void *tp = NULL;
        int32_t rc_tp = gp_create_tp(&tp);
        if (rc_tp == 0 && tp) {
            if (gp_tp_pred) gp_tp_pred(tp, false);
            void *ti = NULL;
            int32_t rc_qt = gp_query_therm(tp, &ti);
            int32_t tlevel = -1;
            if (rc_qt == 0 && ti) {
                gp_therm_lvl(ti, &tlevel);
                gp_destroy_therm(&ti);
            }
            gp_destroy_tp(&tp);
            vk_boot_logf("[gpu-probe] thermal_check rc=%d level=%d", (int)rc_qt, (int)tlevel);
        } else {
            vk_boot_logf("[gpu-probe] CreateThermalInfoQueryParameters rc=%d", (int)rc_tp);
        }
    } else {
        vk_boot_logf("[gpu-probe] QueryThermalInfo symbols incomplete");
    }

    for (;;) {
        void *gi = NULL;
        int32_t rc = gp_query_gpu(&gi);
        if (rc == 0 && gi) {
            int32_t freq = -1, load = -1, bw = -1;
            gp_freq(gi, &freq);
            gp_load(gi, &load);
            gp_bw(gi, &bw);
            gp_destroy_gpu(&gi);
            vk_boot_logf("[gpu-freq] freq=%d kHz load=%d bw=%d", (int)freq, (int)load, (int)bw);
        } else {
            vk_boot_logf("[gpu-freq] QueryGpuInfo rc=%d", (int)rc);
        }
        sleep(5);
    }
    return NULL;
}

void ohos_probe_gpu_start(void) {
    static int started = 0;
    if (started) return;
    const char *e = getenv("DM_OHOS_GPU_PROBE");
    if (!e || !atoi(e)) return;
    started = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, gpu_probe_thread, NULL) == 0) {
        pthread_detach(th);
    } else {
        vk_boot_logf("[gpu-probe] pthread_create failed");
    }
}
