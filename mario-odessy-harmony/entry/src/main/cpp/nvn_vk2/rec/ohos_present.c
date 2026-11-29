// Native OHOS Vulkan swapchain presentation for nvn_vk2 (ported from infra/nxohos/nx2ohos/nxnative/dm/ohos/gfx_vk_present_ohos.c).
// Replaces the temporary M47A CPU-readback bridge (which caused Maleoon DEVICE_LOST -4) and m43a_s4_stubs.c's empty mtl_present().
//
// Pipeline: game NVN window texture (vk_tex(t)) -> hardware vkCmdBlitImage (aspect-fit letterbox, LINEAR) -> VkSurfaceOHOS swapchain -> vkQueuePresentKHR
// on a dedicated present thread so the game thread never stalls on compositor vsync.
#include "gfx_vk.h"
#include "nvn_mtl.h"
#include <native_window/external_window.h>
#include <math.h>
#include <sched.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern pthread_mutex_t g_vk_queue_mu;   // gfx_vk_core.c: the one queue
extern void *nvn_vk_native_window(void) __attribute__((weak));
extern void nvn_vk_native_window_size(int *w, int *h) __attribute__((weak));
extern void vk_boot_logf(const char *fmt, ...);

static _Atomic int g_live_fps_x10;
static _Atomic uint64_t g_live_presents;
int dm_ohos_live_fps_x10(void) { return atomic_load_explicit(&g_live_fps_x10, memory_order_relaxed); }
uint64_t dm_ohos_present_count(void) { return atomic_load_explicit(&g_live_presents, memory_order_relaxed); }

// Pin the Vulkan replay/submit thread to big/prime CPU cores (ported from nxohos/perf_ohos.c).
void dm_perf_replay_thread(void) {
    const char *e = getenv("DM_PIN_REPLAY"); if (!e || !*e || !strcmp(e, "0")) return;
    int prime = !strcmp(e, "prime"); long n = sysconf(_SC_NPROCESSORS_CONF); if (n > 32) n = 32;
    long mhz[32] = {0}, hi = 0, lo = 0;
    for (long c = 0; c < n; c++) {
        char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", c);
        FILE *f = fopen(p, "r");
        if (f) { if (fscanf(f, "%ld", &mhz[c]) != 1) mhz[c] = 0; fclose(f); }
        mhz[c] /= 1000;
        if (mhz[c] > hi) hi = mhz[c];
        if (mhz[c] && (!lo || mhz[c] < lo)) lo = mhz[c];
    }
    if (!hi || hi == lo) return;
    cpu_set_t set; CPU_ZERO(&set); char l[96] = ""; size_t o = 0;
    for (long c = 0; c < n; c++)
        if (prime ? mhz[c] == hi : mhz[c] > lo) { CPU_SET(c, &set); o += (size_t)snprintf(l + o, sizeof l - o, " %ld", c); }
    if (sched_setaffinity(0, sizeof set, &set) == 0)
        VKLOG("[perf] replay thread pinned to CPUs%s (%s, up to %ld MHz)", l, prime ? "prime" : "big", hi);
}

void *dm_front_window(void) {
    return nvn_vk_native_window ? nvn_vk_native_window() : NULL;
}
void dm_ohos_surface_size(int *w, int *h) {
    if (nvn_vk_native_window_size) { nvn_vk_native_window_size(w, h); return; }
    if (w) *w = 0;
    if (h) *h = 0;
}

static VkSurfaceKHR g_surf; static VkSwapchainKHR g_swap;
static VkExtent2D g_sext; static VkFormat g_sfmt;
static uint32_t g_ni; static VkImage g_simg[8]; static VkImageView g_sview[8];
static VkFormat g_want;
static VkCommandPool g_ppool;
static VkSemaphore g_acq[8], g_done_sem[8]; static VkFence g_pfence[8]; static VkCommandBuffer g_pcb[8];
static uint32_t g_pi; static uint64_t g_presents;
static pthread_mutex_t g_present_mu = PTHREAD_MUTEX_INITIALIZER;   // the swapchain against the window going away
static _Atomic int g_lost;                                          // the window was destroyed: rebuild the swapchain on the next present
static VkQueryPool g_pts_q;
static uint8_t g_pts_used[8];
static int present_gpu_probe_on(void) {
    static int on = -1; if (on < 0) { const char *e = getenv("DM_OHOS_GPU_PROBE"); on = e && atoi(e); } return on;
}

static int present_cmp_dbl(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static void present_gpu_note(double ms, const char *filt) {
    static double ring[300];
    static int n = 0;
    ring[n++ % 300] = ms;
    if (n % 300 != 0) return;
    double tmp[300];
    memcpy(tmp, ring, sizeof(tmp));
    qsort(tmp, 300, sizeof(double), present_cmp_dbl);
    VKLOG("[present-gpu] blit(%s) 300f: p50 %.2f / p95 %.2f / max %.2f ms",
          filt, tmp[150], tmp[285], tmp[299]);
}

static void swap_destroy(void) {
    memset(g_pts_used, 0, sizeof(g_pts_used));
    if (g_swap) {
        vkDeviceWaitIdle(V.dev);
        for (uint32_t i = 0; i < g_ni; i++) {
            if (g_sview[i]) vkDestroyImageView(V.dev, g_sview[i], NULL);
            g_sview[i] = VK_NULL_HANDLE; g_simg[i] = VK_NULL_HANDLE;
        }
        vkDestroySwapchainKHR(V.dev, g_swap, NULL); g_swap = VK_NULL_HANDLE; g_ni = 0;
    }
    if (g_surf) { vkDestroySurfaceKHR(V.inst, g_surf, NULL); g_surf = VK_NULL_HANDLE; }
    g_sext = (VkExtent2D){0, 0};
}

static int swap_make(void) {
    if (g_swap && !atomic_load(&g_lost)) return 1;
    swap_destroy(); atomic_store(&g_lost, 0);
    OHNativeWindow *win = (OHNativeWindow *)dm_front_window();
    if (!win) return 0;
    if (!vkCreateSurfaceOHOS || !vkCreateSwapchainKHR) {
        VKRED_ONCE(69, "present: vkCreateSurfaceOHOS=%p vkCreateSwapchainKHR=%p (missing WSI entry points)",
                   (void *)vkCreateSurfaceOHOS, (void *)vkCreateSwapchainKHR);
        return 0;
    }
    VkSurfaceCreateInfoOHOS si = {VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_OHOS, NULL, 0, win};
    VkResult r = vkCreateSurfaceOHOS(V.inst, &si, NULL, &g_surf);
    if (r < 0) { VKRED_ONCE(70, "vkCreateSurfaceOHOS: %d", r); return 0; }
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.pd, g_surf, &caps) < 0) { VKRED_ONCE(71, "surface capabilities failed"); swap_destroy(); return 0; }
    uint32_t nf = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(V.pd, g_surf, &nf, NULL);
    VkSurfaceFormatKHR fs[32]; if (nf > 32) nf = 32;
    if (!nf || vkGetPhysicalDeviceSurfaceFormatsKHR(V.pd, g_surf, &nf, fs) < 0) { VKRED_ONCE(72, "surface formats failed"); swap_destroy(); return 0; }
    // Pick exact (format, colorSpace) pair reported by driver (Maleoon aborts if colorSpace mismatches).
    VkFormat want = g_want ? g_want : VK_FORMAT_R8G8B8A8_UNORM;
    g_sfmt = fs[0].format; VkColorSpaceKHR cs = fs[0].colorSpace;
    for (uint32_t i = 0; i < nf; i++) if (fs[i].format == want) { g_sfmt = want; cs = fs[i].colorSpace; break; }
    VkSurfaceTransformFlagBitsKHR tr = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    if (!(caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)) {
        VKRED_ONCE(80, "surface has no IDENTITY transform (0x%x)", caps.supportedTransforms);
        swap_destroy(); return 0;
    }
    int ww = 0, wh = 0; dm_ohos_surface_size(&ww, &wh);
    g_sext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)ww, (uint32_t)wh};
    if (!g_sext.width || !g_sext.height) { VKRED_ONCE(73, "window has no size yet"); swap_destroy(); return 0; }
    if (g_sext.width < caps.minImageExtent.width) g_sext.width = caps.minImageExtent.width;
    if (g_sext.height < caps.minImageExtent.height) g_sext.height = caps.minImageExtent.height;
    if (g_sext.width > caps.maxImageExtent.width) g_sext.width = caps.maxImageExtent.width;
    if (g_sext.height > caps.maxImageExtent.height) g_sext.height = caps.maxImageExtent.height;
    OH_NativeWindow_NativeWindowHandleOpt(win, SET_BUFFER_GEOMETRY, (int32_t)g_sext.width, (int32_t)g_sext.height);
    uint32_t nmodes = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(V.pd, g_surf, &nmodes, NULL);
    VkPresentModeKHR pm[16]; if (nmodes > 16) nmodes = 16;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (nmodes && vkGetPhysicalDeviceSurfacePresentModesKHR(V.pd, g_surf, &nmodes, pm) >= 0) {
        mode = pm[0];
        for (uint32_t i = 0; i < nmodes; i++) if (pm[i] == VK_PRESENT_MODE_FIFO_KHR) mode = pm[i];
    }
    uint32_t n = caps.minImageCount + 1; if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR alpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        VKRED_ONCE(78, "surface cannot be a transfer destination (usage 0x%x): no way to blit", caps.supportedUsageFlags);
        swap_destroy(); return 0;
    }
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkSwapchainCreateInfoKHR sc = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, g_surf, n, g_sfmt, cs,
                                   g_sext, 1, usage,
                                   VK_SHARING_MODE_EXCLUSIVE, 0, NULL, tr, alpha, mode, VK_TRUE, VK_NULL_HANDLE};
    r = vkCreateSwapchainKHR(V.dev, &sc, NULL, &g_swap);
    if (r < 0) { VKRED_ONCE(74, "vkCreateSwapchainKHR: %d (%ux%u usage=%#x alpha=%#x fmt=%d cs=%d)", r, g_sext.width, g_sext.height, usage, alpha, g_sfmt, cs); g_swap = VK_NULL_HANDLE; swap_destroy(); return 0; }
    vkGetSwapchainImagesKHR(V.dev, g_swap, &g_ni, NULL); if (g_ni > 8) g_ni = 8;
    vkGetSwapchainImagesKHR(V.dev, g_swap, &g_ni, g_simg);
    for (uint32_t i = 0; i < g_ni; i++) {
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, g_simg[i], VK_IMAGE_VIEW_TYPE_2D, g_sfmt,
                                    {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                                    {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VKCHK(vkCreateImageView(V.dev, &vi, NULL, &g_sview[i]));
    }
    if (!g_ppool) {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, V.qf};
        VKCHK(vkCreateCommandPool(V.dev, &pci, NULL, &g_ppool));
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_ppool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 8};
        VKCHK(vkAllocateCommandBuffers(V.dev, &ai, g_pcb));
        for (int i = 0; i < 8; i++) {
            VkSemaphoreCreateInfo s = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VKCHK(vkCreateSemaphore(V.dev, &s, NULL, &g_acq[i]));
            VKCHK(vkCreateSemaphore(V.dev, &s, NULL, &g_done_sem[i]));
            VkFenceCreateInfo f = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
            VKCHK(vkCreateFence(V.dev, &f, NULL, &g_pfence[i]));
        }
        if (!g_pts_q && present_gpu_probe_on() && V.props.limits.timestampComputeAndGraphics && V.props.limits.timestampPeriod > 0.0f &&
            vkCreateQueryPool && vkCmdResetQueryPool && vkCmdWriteTimestamp && vkGetQueryPoolResults) {
            VkQueryPoolCreateInfo qci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 16};
            if (vkCreateQueryPool(V.dev, &qci, NULL, &g_pts_q) != VK_SUCCESS) g_pts_q = VK_NULL_HANDLE;
        }
    }
    VKLOG("ohos swapchain: %ux%u, %u images, format %d (cs %d), usage %#x, alpha %#x, mode %d",
          g_sext.width, g_sext.height, g_ni, g_sfmt, cs, caps.supportedUsageFlags, alpha, mode);
    return 1;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to,
                              VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkFilter present_filter_cfg(const char **out_name) {
    static int init = 0;
    static VkFilter filt = VK_FILTER_LINEAR;
    static const char *fname = "linear";
    if (!init) {
        const char *e = getenv("DM_VK_PRESENT_FILTER");
        if (e && strcmp(e, "nearest") == 0) { filt = VK_FILTER_NEAREST; fname = "nearest"; }
        init = 1;
    }
    if (out_name) *out_name = fname;
    return filt;
}

static void record_frame(VkCommandBuffer cb, uint32_t slot, VkImage src, uint32_t idx, int cx, int cy, int cw, int ch, int dw, int dh, int dx, int dy) {
    vk_img_barrier_all(cb);
    if (g_pts_q) {
        vkCmdResetQueryPool(cb, g_pts_q, 2 * slot, 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_pts_q, 2 * slot);
    }
    barrier(cb, g_simg[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = {{0, 0, 0, 1}}; VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, g_simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rg);
    VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{cx, cy, 0}, {cx + cw, cy + ch, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{dx, dy, 0}, {dx + dw, dy + dh, 1}}};
    if (vk_window_bottom_up()) { b.srcOffsets[0].y = cy + ch; b.srcOffsets[1].y = cy; }
    vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, g_simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, present_filter_cfg(NULL));
    barrier(cb, g_simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    if (g_pts_q) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_pts_q, 2 * slot + 1);
        g_pts_used[slot] = 1;
    }
}

#define PRESENT_WAIT_NS (100 * 1000 * 1000ULL)
static double ms_since(const struct timespec *a) { struct timespec b; clock_gettime(CLOCK_MONOTONIC, &b); return (double)(b.tv_sec - a->tv_sec) * 1e3 + (double)(b.tv_nsec - a->tv_nsec) / 1e6; }
static void present_slow(const char *what, double a, double s, double p, double t) {
    static int n; if (n >= 30) return; n++;
    VKLOG("present: %s — acquire %.1f ms, submit %.1f, present %.1f, total %.1f", what, a, s, p, t);
}

static void present_window(vkimg_t *im, const int crop[4]) {
    static int dbg;
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    int cx = crop ? crop[0] : 0, cy = crop ? crop[1] : 0, cw = crop && crop[2] ? crop[2] : (int)im->w, ch = crop && crop[3] ? crop[3] : (int)im->h;
    uint32_t k = g_pi++ % 8;
    if (vkWaitForFences(V.dev, 1, &g_pfence[k], VK_TRUE, PRESENT_WAIT_NS) == VK_TIMEOUT) return;
    if (g_pts_q && g_pts_used[k]) {
        uint64_t ts[2] = {0, 0};
        if (vkGetQueryPoolResults(V.dev, g_pts_q, 2 * k, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0]) {
            const char *fname = "linear";
            present_filter_cfg(&fname);
            double blit_ms = (double)(ts[1] - ts[0]) * (double)V.props.limits.timestampPeriod * 1e-6;
            present_gpu_note(blit_ms, fname);
        }
        g_pts_used[k] = 0;
    }
    VkFormat want = (im->fmt == VK_FORMAT_R8G8B8A8_SRGB || im->fmt == VK_FORMAT_B8G8R8A8_SRGB || im->fmt == VK_FORMAT_A8B8G8R8_SRGB_PACK32) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    if (want != g_want) { g_want = want; swap_destroy(); if (!swap_make()) return; }
    double s = fmin((double)g_sext.width / cw, (double)g_sext.height / ch);
    int dw = (int)(cw * s), dh = (int)(ch * s), dx = ((int)g_sext.width - dw) / 2, dy = ((int)g_sext.height - dh) / 2;
    uint32_t idx;
    VkResult r = vkAcquireNextImageKHR(V.dev, g_swap, PRESENT_WAIT_NS, g_acq[k], VK_NULL_HANDLE, &idx);
    double acq_ms = ms_since(&t0);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (dbg < 6) VKLOG("present step %d: out of date, rebuilding swapchain", dbg);
        swap_destroy(); atomic_store(&g_lost, 1); if (!swap_make()) return;
        r = vkAcquireNextImageKHR(V.dev, g_swap, PRESENT_WAIT_NS, g_acq[k], VK_NULL_HANDLE, &idx);
    }
    if (r == VK_TIMEOUT || r == VK_NOT_READY) { present_slow("no image from compositor", acq_ms, 0, 0, ms_since(&t0)); return; }
    if (r < 0) { VKRED_ONCE(75, "vkAcquireNextImageKHR: %d", r); return; }
    if (idx >= g_ni) {
        VKRED_ONCE(79, "swapchain image index %u of %u: rebuilding", idx, g_ni);
        VkPipelineStageFlags w0 = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkSubmitInfo eat = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &g_acq[k], &w0, 0, NULL, 0, NULL};
        pthread_mutex_lock(&g_vk_queue_mu); vkQueueSubmit(V.q, 1, &eat, VK_NULL_HANDLE); pthread_mutex_unlock(&g_vk_queue_mu);
        swap_destroy(); atomic_store(&g_lost, 1); return;
    }
    g_pts_used[k] = 0;
    vkResetFences(V.dev, 1, &g_pfence[k]);
    VkCommandBuffer cb = g_pcb[k];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    record_frame(cb, k, im->img, idx, cx, cy, cw, ch, dw, dh, dx, dy);
    vkEndCommandBuffer(cb);
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &g_acq[k], &ws, 1, &cb, 1, &g_done_sem[k]};
    pthread_mutex_lock(&g_vk_queue_mu);
    struct timespec tq; clock_gettime(CLOCK_MONOTONIC, &tq);
    if (vkQueueSubmit(V.q, 1, &si, g_pfence[k])) {
        VkSubmitInfo fix = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &g_acq[k], &ws, 0, NULL, 0, NULL};
        vkQueueSubmit(V.q, 1, &fix, g_pfence[k]);
        pthread_mutex_unlock(&g_vk_queue_mu); VKRED_ONCE(76, "present submit failed"); swap_destroy(); atomic_store(&g_lost, 1); return;
    }
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &g_done_sem[k], 1, &g_swap, &idx, NULL};
    double sub_ms = ms_since(&tq);
    r = vkQueuePresentKHR(V.q, &pi);
    { double prs_ms = ms_since(&tq) - sub_ms, tot = ms_since(&t0);
      if (tot > 50.0) present_slow(r == 0 ? "slow" : "present failed", acq_ms, sub_ms, prs_ms, tot); }
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        uint64_t np = atomic_fetch_add_explicit(&g_live_presents, 1, memory_order_relaxed) + 1;
        static uint64_t win_p; static struct timespec win_t;
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        if (!win_t.tv_sec) { win_t = now; win_p = np; }
        else {
            double dt = (double)(now.tv_sec - win_t.tv_sec) + (double)(now.tv_nsec - win_t.tv_nsec) * 1e-9;
            if (dt >= 0.5) {
                int fx10 = (int)(((double)(np - win_p) / dt) * 10.0 + 0.5);
                atomic_store_explicit(&g_live_fps_x10, fx10, memory_order_relaxed);
                win_t = now; win_p = np;
            }
        }
    }
    if (dbg < 6) { VKLOG("ohos present #%d: src=%ux%u fmt=%d -> swap=%ux%u idx=%u r=%d (%.1f ms)", dbg, im->w, im->h, im->fmt, g_sext.width, g_sext.height, idx, r, ms_since(&t0)); dbg++; }
    pthread_mutex_unlock(&g_vk_queue_mu);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) atomic_store(&g_lost, 1);
}

// Present thread: mtl_present queues a frame and returns immediately so game/replay thread doesn't stall on vsync.
#define PQ_N 4
static struct { vkimg_t *im; int crop[4], has_crop; uint64_t n; } g_pq[PQ_N];
static uint64_t g_pq_head, g_pq_tail, g_pq_done;
static pthread_mutex_t g_pq_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_pq_cv = PTHREAD_COND_INITIALIZER;
static _Atomic int g_redraw;
void dm_overlay_redraw(void) { atomic_store(&g_redraw, 1); pthread_mutex_lock(&g_pq_mu); pthread_cond_broadcast(&g_pq_cv); pthread_mutex_unlock(&g_pq_mu); }
static void *present_thread(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk present");
    typeof(g_pq[0]) last = {0};
    for (;;) {
        pthread_mutex_lock(&g_pq_mu);
        while (g_pq_tail == g_pq_head && !atomic_load(&g_redraw)) pthread_cond_wait(&g_pq_cv, &g_pq_mu);
        atomic_store(&g_redraw, 0);
        if (g_pq_tail == g_pq_head) {
            pthread_mutex_unlock(&g_pq_mu);
            if (last.im) { pthread_mutex_lock(&g_present_mu); if (swap_make()) present_window(last.im, last.has_crop ? last.crop : NULL); pthread_mutex_unlock(&g_present_mu); }
            continue;
        }
        typeof(g_pq[0]) e = g_pq[g_pq_tail % PQ_N];
        pthread_mutex_unlock(&g_pq_mu);
        if (e.im) { last = e; pthread_mutex_lock(&g_present_mu); if (swap_make()) present_window(e.im, e.has_crop ? e.crop : NULL); pthread_mutex_unlock(&g_present_mu); }
        pthread_mutex_lock(&g_pq_mu); g_pq_tail++; g_pq_done = e.n; pthread_cond_broadcast(&g_pq_cv); pthread_mutex_unlock(&g_pq_mu);
    }
    return NULL;
}
static void present_thread_start(void) { pthread_t t; pthread_create(&t, NULL, present_thread, NULL); pthread_detach(t); }
static uint64_t present_enqueue(vkimg_t *im, const int crop[4], uint64_t n) {
    static int sync = -1; static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (sync < 0) sync = getenv("DM_VK_SYNC_PRESENT") != NULL;
    if (sync || !dm_front_window()) {
        if (sync && im) { pthread_mutex_lock(&g_present_mu); if (swap_make()) present_window(im, crop); pthread_mutex_unlock(&g_present_mu); }
        pthread_mutex_lock(&g_pq_mu); if (g_pq_tail == g_pq_head) g_pq_done = n; pthread_mutex_unlock(&g_pq_mu);
        return n;
    }
    pthread_once(&once, present_thread_start);
    pthread_mutex_lock(&g_pq_mu);
    while (g_pq_head - g_pq_tail >= PQ_N) pthread_cond_wait(&g_pq_cv, &g_pq_mu);
    typeof(g_pq[0]) *e = &g_pq[g_pq_head % PQ_N]; e->im = im; e->n = n; e->has_crop = crop != NULL; if (crop) memcpy(e->crop, crop, sizeof e->crop);
    g_pq_head++; pthread_cond_broadcast(&g_pq_cv);
    pthread_mutex_unlock(&g_pq_mu);
    return n;
}

void vk_window_lost(void) {
    if (!V.dev) return;
    pthread_mutex_lock(&g_present_mu); swap_destroy(); atomic_store(&g_lost, 1); pthread_mutex_unlock(&g_present_mu);
}
void dm_ohos_window_resized(void) {
    atomic_store(&g_lost, 1);
    if (!V.dev) return;
    pthread_mutex_lock(&g_present_mu); swap_destroy(); pthread_mutex_unlock(&g_present_mu);
}

uint64_t mtl_present(const tex_t *t, double period, const int crop[4]) {
    (void)period;
    vk_init();
    { uint64_t vk_replay_ns(void); double vk_gpu_ms_recent(void);
      static uint64_t last_exec; uint64_t ex = vk_replay_ns(), rp = ex - last_exec; last_exec = ex;
      double g = vk_gpu_ms_recent(); dm_perf_frame_cost((int64_t)rp, g > 0 ? (int64_t)(g * 1e6) : 0); }
    uint64_t n = ++g_presents;
    vkimg_t *im = vk_tex(t);
    if (n == 300 || (n > 300 && n % 1800 == 0)) {
        extern void vk_pipeline_cache_save(void) __attribute__((weak));
        if (vk_pipeline_cache_save) vk_pipeline_cache_save();
    }
    if (n % 300 == 0 && im) {
        extern struct { uint64_t draws, skip_prog, skip_rt, skip_pipe, passes, folded, dispatches, pipes_built, rt_kept, ns_exec, ns_desc, ns_pipe, max_pass_draws; } g_vkst;
        VKLOG("replay up to present %llu: draws %llu, skipped (prog %llu, rt %llu, pipe %llu), passes %llu, dispatches %llu; win tex %ux%u fmt %d layout %d",
              (unsigned long long)n, (unsigned long long)g_vkst.draws, (unsigned long long)g_vkst.skip_prog, (unsigned long long)g_vkst.skip_rt, (unsigned long long)g_vkst.skip_pipe,
              (unsigned long long)g_vkst.passes, (unsigned long long)g_vkst.dispatches, im->w, im->h, im->fmt, im->layout);
    }
    if (!im) { VKRED_ONCE(77, "present: no image for the window texture"); return present_enqueue(NULL, NULL, n); }
    if (im->layout != VK_IMAGE_LAYOUT_GENERAL) return present_enqueue(NULL, NULL, n);
    { void vk_pass_frame(void); void vk_tex_sweep(void); vk_pass_frame(); vk_tex_sweep(); }
    return present_enqueue(im, crop, n);
}
void mtl_present_wait(uint64_t tk) {
    if (!tk) return;
    pthread_mutex_lock(&g_pq_mu);
    while (g_pq_done < tk) pthread_cond_wait(&g_pq_cv, &g_pq_mu);
    pthread_mutex_unlock(&g_pq_mu);
}
double mtl_presented_time(uint64_t n) { (void)n; return 0.0; }
int mtl_link_active(void) { return 0; }
int mtl_link_wait_tick(int vsyncs, uint64_t timeout_ns) { (void)vsyncs; (void)timeout_ns; return 0; }
int mtl_has_window(void) { return dm_front_window() != NULL; }
int mtl_display_hz(void) { return 60; }
int mtl_fps_target(void) { return 60; }
void mtl_xv_window_tex(uint64_t serial) { (void)serial; }
void mtl_prog_release(prog_t *p) { (void)p; }
uint32_t mtl_present_qos(void) { return 0; }
