// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include "common/hitch_tracker.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/thread.h"
#include "common/trace_markers.h"
#include "video_core/frame_pacer.h"
#include "video_core/heuristics/front_buffer_pacing_policy.h"
#include "video_core/renderer_vulkan/vk_front_buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

#ifdef ANDROID
#include <android/choreographer.h>
#include <android/hardware_buffer.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <errno.h>
#include <time.h>
#include <vulkan/vulkan_android.h>
#endif

namespace Vulkan {

namespace {

std::atomic<f32> g_active_refresh_hz{0.0f};
std::atomic<f32> g_max_supported_refresh_hz{0.0f};

#ifdef ANDROID
constexpr u64 FRONT_BUFFER_AHB_USAGE_BIT = 1ULL << 32; // AHARDWAREBUFFER_USAGE_FRONT_BUFFER

struct AndroidFrontApi {
    void* lib{};
    int (*is_supported_ahb)(const AHardwareBuffer_Desc*){};
    int (*alloc_ahb)(const AHardwareBuffer_Desc*, AHardwareBuffer**){};
    void (*rel_ahb)(AHardwareBuffer*){};
    int32_t (*win_w)(ANativeWindow*){};
    int32_t (*win_h)(ANativeWindow*){};
    ASurfaceControl* (*create_sc)(ANativeWindow*, const char*){};
    void (*rel_sc)(ASurfaceControl*){};
    ASurfaceTransaction* (*tx_create)(){};
    void (*tx_delete)(ASurfaceTransaction*){};
    void (*tx_apply)(ASurfaceTransaction*){};
    void (*tx_vis)(ASurfaceTransaction*, ASurfaceControl*, enum ASurfaceTransactionVisibility){};
    void (*tx_reparent)(ASurfaceTransaction*, ASurfaceControl*, ASurfaceControl*){};
    void (*tx_z)(ASurfaceTransaction*, ASurfaceControl*, int32_t){};
    void (*tx_buf)(ASurfaceTransaction*, ASurfaceControl*, AHardwareBuffer*, int){};
    void (*tx_transp)(ASurfaceTransaction*, ASurfaceControl*,
                      enum ASurfaceTransactionTransparency){};
    void (*tx_geom)(ASurfaceTransaction*, ASurfaceControl*, const ARect&, const ARect&, int32_t){};

    ALooper* (*looper_prepare)(int){};
    int (*looper_poll_once)(int, int*, int*, void**){};
    void (*looper_wake)(ALooper*){};
    AChoreographer* (*chor_get)(){};
    void (*chor_post_vsync)(AChoreographer*, AChoreographer_vsyncCallback, void*){};
    void (*chor_reg_rr)(AChoreographer*, AChoreographer_refreshRateCallback, void*){};
    void (*chor_unreg_rr)(AChoreographer*, AChoreographer_refreshRateCallback, void*){};
    int64_t (*chor_get_frame_time)(const AChoreographerFrameCallbackData*){};
    size_t (*chor_get_pref_idx)(const AChoreographerFrameCallbackData*){};
    int64_t (*chor_get_exp_pres)(const AChoreographerFrameCallbackData*, size_t){};

    bool core_loaded = false;
    bool vsync_loaded = false;
    bool front_ahb_supported = false;
};

const AndroidFrontApi& GetAndroidFrontApi() {
    static const AndroidFrontApi api = [] {
        AndroidFrontApi a{};
        a.lib = dlopen("libandroid.so", RTLD_NOW);
        if (!a.lib) {
            return a;
        }
        auto load = [&]<typename Fn>(Fn& out, const char* sym) {
            out = reinterpret_cast<Fn>(dlsym(a.lib, sym));
        };
        load(a.is_supported_ahb, "AHardwareBuffer_isSupported");
        load(a.alloc_ahb, "AHardwareBuffer_allocate");
        load(a.rel_ahb, "AHardwareBuffer_release");
        load(a.win_w, "ANativeWindow_getWidth");
        load(a.win_h, "ANativeWindow_getHeight");
        load(a.create_sc, "ASurfaceControl_createFromWindow");
        load(a.rel_sc, "ASurfaceControl_release");
        load(a.tx_create, "ASurfaceTransaction_create");
        load(a.tx_delete, "ASurfaceTransaction_delete");
        load(a.tx_apply, "ASurfaceTransaction_apply");
        load(a.tx_vis, "ASurfaceTransaction_setVisibility");
        load(a.tx_reparent, "ASurfaceTransaction_reparent");
        load(a.tx_z, "ASurfaceTransaction_setZOrder");
        load(a.tx_buf, "ASurfaceTransaction_setBuffer");
        load(a.tx_transp, "ASurfaceTransaction_setBufferTransparency");
        load(a.tx_geom, "ASurfaceTransaction_setGeometry");

        load(a.looper_prepare, "ALooper_prepare");
        load(a.looper_poll_once, "ALooper_pollOnce");
        load(a.looper_wake, "ALooper_wake");
        load(a.chor_get, "AChoreographer_getInstance");
        load(a.chor_post_vsync, "AChoreographer_postVsyncCallback");
        load(a.chor_reg_rr, "AChoreographer_registerRefreshRateCallback");
        load(a.chor_unreg_rr, "AChoreographer_unregisterRefreshRateCallback");
        load(a.chor_get_frame_time, "AChoreographerFrameCallbackData_getFrameTimeNanos");
        load(a.chor_get_pref_idx,
             "AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex");
        load(a.chor_get_exp_pres,
             "AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos");

        a.core_loaded = a.alloc_ahb && a.rel_ahb && a.win_w && a.win_h && a.create_sc && a.rel_sc &&
                        a.tx_create && a.tx_delete && a.tx_apply && a.tx_vis && a.tx_z &&
                        a.tx_buf && a.tx_transp && a.tx_geom;
        a.vsync_loaded =
            a.looper_prepare && a.looper_poll_once && a.looper_wake && a.chor_get &&
            a.chor_post_vsync &&
            ((a.chor_get_pref_idx && a.chor_get_exp_pres) || a.chor_get_frame_time);

        if (a.core_loaded && a.vsync_loaded && a.is_supported_ahb) {
            AHardwareBuffer_Desc desc{};
            desc.width = 256;
            desc.height = 256;
            desc.layers = 1;
            desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            desc.usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                         AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                         AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | FRONT_BUFFER_AHB_USAGE_BIT;
            a.front_ahb_supported = a.is_supported_ahb(&desc) != 0;
        }
        return a;
    }();
    return api;
}

s64 MonotonicNowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<s64>(ts.tv_sec) * 1'000'000'000LL + static_cast<s64>(ts.tv_nsec);
}

void SleepUntilMonotonicNs(s64 target_ns) {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(target_ns / 1'000'000'000LL);
    ts.tv_nsec = static_cast<long>(target_ns % 1'000'000'000LL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
}

vk::ImageSubresourceLayers MakeSubresourceLayers() {
    return vk::ImageSubresourceLayers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}
#endif

} // namespace

void SetDisplayRefreshRates(f32 active_hz, f32 max_supported_hz) {
    if (active_hz > 0.0f) {
        g_active_refresh_hz.store(active_hz, std::memory_order_relaxed);
    }
    if (max_supported_hz > 0.0f) {
        g_max_supported_refresh_hz.store(max_supported_hz, std::memory_order_relaxed);
    }
}

bool FrontBuffer::IsDisplayEligibleNow(bool is_main_window, bool is_vsync_enabled,
                                       double frame_limit_percent) {
#ifdef ANDROID
    const bool enabled = Settings::IsDirectFrontBufferEnabled();
    if (!enabled || !is_main_window) {
        return false;
    }
    const auto& api = GetAndroidFrontApi();
    const double active_hz = static_cast<double>(g_active_refresh_hz.load(std::memory_order_relaxed));
    const double max_hz =
        static_cast<double>(g_max_supported_refresh_hz.load(std::memory_order_relaxed));
    const s64 period_ns =
        active_hz > 0.0 ? static_cast<s64>(1'000'000'000.0 / active_hz + 0.5) : 0;

    VideoCore::FrontBufferPacingPolicy policy;
    return policy
        .EvaluateEligibility({
            .enabled = enabled,
            .is_main_window = is_main_window,
            .is_vsync_enabled = is_vsync_enabled,
            .frame_limit_percent = frame_limit_percent,
            .active_period_ns = period_ns,
            .active_refresh_hz = active_hz,
            .max_supported_refresh_hz = max_hz,
            .platform_supported = api.front_ahb_supported,
        })
        .allow;
#else
    (void)is_main_window;
    (void)is_vsync_enabled;
    (void)frame_limit_percent;
    return false;
#endif
}

struct FrontBuffer::Impl {
    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::FrontBufferPacingPolicy policy;

#ifdef ANDROID
    std::mutex mutex;
    ASurfaceControl* sc{};
    AHardwareBuffer* ahb{};
    vk::Image image{};
    vk::DeviceMemory memory{};
    vk::Fence render_done_fence{};
    void* bound_window{};
    u32 width{};
    u32 height{};
    u32 pre_rotation{};
    bool ready = false;
    bool visible = false;
    bool first_frame = true;
    bool platform_failed = false;

    std::jthread vsync_thread;
    std::atomic<ALooper*> vsync_looper{nullptr};
    std::atomic<s64> hw_vsync_ns{0};
    std::atomic<s64> vsync_period_ns{0};

    Impl(const Instance& instance_, Scheduler& scheduler_)
        : instance{instance_}, scheduler{scheduler_} {}

    ~Impl() {
        StopVsyncThread();
        std::scoped_lock lock{mutex};
        DestroyResourcesLocked();
    }

    static void OnRefreshRate(int64_t period_ns, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (period_ns > 1'000'000 && period_ns < 100'000'000) {
            self->vsync_period_ns.store(period_ns, std::memory_order_relaxed);
        }
    }

    static void OnVsync(const AChoreographerFrameCallbackData* cb_data, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (!self->vsync_looper.load(std::memory_order_acquire)) {
            return;
        }
        const auto& api = GetAndroidFrontApi();
        s64 ts = 0;
        if (api.chor_get_pref_idx && api.chor_get_exp_pres) {
            const size_t idx = api.chor_get_pref_idx(cb_data);
            ts = api.chor_get_exp_pres(cb_data, idx);
        }
        if (ts == 0 && api.chor_get_frame_time) {
            ts = api.chor_get_frame_time(cb_data);
        }
        if (ts > 0) {
            self->hw_vsync_ns.store(ts, std::memory_order_release);
        }
        if (AChoreographer* chor = api.chor_get()) {
            api.chor_post_vsync(chor, &Impl::OnVsync, self);
        }
    }

    void StartVsyncThread() {
        const auto& api = GetAndroidFrontApi();
        if (vsync_thread.joinable() || !api.vsync_loaded) {
            return;
        }
        vsync_thread = std::jthread([this](std::stop_token token) {
            Common::SetCurrentThreadName("FrontBufferVsync");
            const auto& api_local = GetAndroidFrontApi();
            ALooper* looper = api_local.looper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
            vsync_looper.store(looper, std::memory_order_release);
            AChoreographer* chor = api_local.chor_get();
            if (chor) {
                if (api_local.chor_reg_rr) {
                    api_local.chor_reg_rr(chor, &Impl::OnRefreshRate, this);
                }
                api_local.chor_post_vsync(chor, &Impl::OnVsync, this);
            }
            while (!token.stop_requested()) {
                api_local.looper_poll_once(100, nullptr, nullptr, nullptr);
            }
            vsync_looper.store(nullptr, std::memory_order_release);
            if (chor && api_local.chor_unreg_rr) {
                api_local.chor_unreg_rr(chor, &Impl::OnRefreshRate, this);
            }
        });
    }

    void StopVsyncThread() {
        if (vsync_thread.joinable()) {
            vsync_thread.request_stop();
            if (ALooper* looper = vsync_looper.load(std::memory_order_acquire)) {
                GetAndroidFrontApi().looper_wake(looper);
            }
            vsync_thread.join();
        }
    }

    void HideLocked() {
        const auto& api = GetAndroidFrontApi();
        if (sc && visible && api.tx_create && api.tx_vis && api.tx_apply && api.tx_delete) {
            ASurfaceTransaction* tx = api.tx_create();
            api.tx_vis(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            api.tx_apply(tx);
            api.tx_delete(tx);
            visible = false;
        }
    }

    void ShowLocked() {
        const auto& api = GetAndroidFrontApi();
        if (sc && ahb && !visible && api.tx_create && api.tx_vis && api.tx_buf && api.tx_apply &&
            api.tx_delete) {
            ASurfaceTransaction* tx = api.tx_create();
            api.tx_vis(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
            api.tx_buf(tx, sc, ahb, -1);
            api.tx_apply(tx);
            api.tx_delete(tx);
            visible = true;
        }
    }

    void DestroyResourcesLocked() {
        HideLocked();
        const vk::Device device = instance.GetDevice();
        if (device && (render_done_fence || image || memory)) {
            std::scoped_lock gpu_lock{scheduler.submit_mutex, scheduler.present_mutex};
            device.waitIdle();
            if (render_done_fence) {
                device.destroyFence(render_done_fence);
                render_done_fence = vk::Fence{};
            }
            if (image) {
                device.destroyImage(image);
                image = vk::Image{};
            }
            if (memory) {
                device.freeMemory(memory);
                memory = vk::DeviceMemory{};
            }
        }
        const auto& api = GetAndroidFrontApi();
        if (sc) {
            if (api.tx_create && api.tx_reparent && api.tx_apply && api.tx_delete) {
                ASurfaceTransaction* tx = api.tx_create();
                api.tx_reparent(tx, sc, nullptr);
                api.tx_apply(tx);
                api.tx_delete(tx);
            }
            if (api.rel_sc) {
                api.rel_sc(sc);
            }
            sc = nullptr;
        }
        if (ahb && api.rel_ahb) {
            api.rel_ahb(ahb);
            ahb = nullptr;
        }
        bound_window = nullptr;
        width = 0;
        height = 0;
        pre_rotation = 0;
        ready = false;
        visible = false;
        first_frame = true;
    }

    bool InitResourcesLocked(ANativeWindow* window, u32 w, u32 h, u32 rot) {
        DestroyResourcesLocked();
        const auto& api = GetAndroidFrontApi();
        if (!api.core_loaded || !api.vsync_loaded || !api.front_ahb_supported || !window ||
            w == 0 || h == 0) {
            platform_failed = true;
            return false;
        }

        const vk::Device device = instance.GetDevice();
        auto get_ahb_props = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            device.getProcAddr("vkGetAndroidHardwareBufferPropertiesANDROID"));
        if (!get_ahb_props) {
            LOG_WARNING(Render_Vulkan,
                        "Direct front-buffer disabled: VK_ANDROID_external_memory_android_hardware_buffer unavailable");
            platform_failed = true;
            return false;
        }

        AHardwareBuffer_Desc desc{};
        desc.width = w;
        desc.height = h;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                     AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                     AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | FRONT_BUFFER_AHB_USAGE_BIT;
        if (api.alloc_ahb(&desc, &ahb) != 0 || !ahb) {
            LOG_WARNING(Render_Vulkan,
                        "Direct front-buffer disabled: AHardwareBuffer_allocate failed");
            platform_failed = true;
            return false;
        }

        VkAndroidHardwareBufferPropertiesANDROID ahb_props{};
        ahb_props.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        if (get_ahb_props(static_cast<VkDevice>(device), ahb, &ahb_props) != VK_SUCCESS) {
            DestroyResourcesLocked();
            platform_failed = true;
            return false;
        }

        VkExternalMemoryImageCreateInfo ext_img_ci{};
        ext_img_ci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        ext_img_ci.handleTypes =
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

        VkImageCreateInfo img_ci{};
        img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img_ci.pNext = &ext_img_ci;
        img_ci.imageType = VK_IMAGE_TYPE_2D;
        img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        img_ci.extent = {w, h, 1};
        img_ci.mipLevels = 1;
        img_ci.arrayLayers = 1;
        img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
        img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        img_ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage raw_img = VK_NULL_HANDLE;
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateImage(static_cast<VkDevice>(device), &img_ci,
                                                        nullptr, &raw_img) != VK_SUCCESS) {
            DestroyResourcesLocked();
            platform_failed = true;
            return false;
        }
        image = raw_img;

        u32 mem_type_idx = 0;
        const auto mem_props = instance.GetPhysicalDevice().getMemoryProperties();
        bool found_mem = false;
        for (u32 i = 0; i < mem_props.memoryTypeCount; ++i) {
            if ((ahb_props.memoryTypeBits & (1u << i)) &&
                (mem_props.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
                mem_type_idx = i;
                found_mem = true;
                break;
            }
        }
        if (!found_mem) {
            for (u32 i = 0; i < mem_props.memoryTypeCount; ++i) {
                if (ahb_props.memoryTypeBits & (1u << i)) {
                    mem_type_idx = i;
                    found_mem = true;
                    break;
                }
            }
        }
        if (!found_mem) {
            DestroyResourcesLocked();
            platform_failed = true;
            return false;
        }

        VkImportAndroidHardwareBufferInfoANDROID import_info{};
        import_info.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
        import_info.buffer = ahb;

        VkMemoryDedicatedAllocateInfo ded_info{};
        ded_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ded_info.pNext = &import_info;
        ded_info.image = raw_img;

        VkMemoryAllocateInfo alloc_info{};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.pNext = &ded_info;
        alloc_info.allocationSize = ahb_props.allocationSize;
        alloc_info.memoryTypeIndex = mem_type_idx;

        VkDeviceMemory raw_mem = VK_NULL_HANDLE;
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateMemory(
                static_cast<VkDevice>(device), &alloc_info, nullptr, &raw_mem) != VK_SUCCESS) {
            LOG_WARNING(Render_Vulkan,
                        "Direct front-buffer disabled: vkAllocateMemory(ImportAHB) failed");
            DestroyResourcesLocked();
            platform_failed = true;
            return false;
        }
        memory = raw_mem;

        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkBindImageMemory(static_cast<VkDevice>(device), raw_img,
                                                            raw_mem, 0) != VK_SUCCESS) {
            DestroyResourcesLocked();
            platform_failed = true;
            return false;
        }

        render_done_fence = device.createFence({});

        sc = api.create_sc(window, "AzaharFrontBuffer");
        if (!sc) {
            LOG_WARNING(Render_Vulkan,
                        "Direct front-buffer disabled: ASurfaceControl_createFromWindow failed");
            DestroyResourcesLocked();
            platform_failed = true;
            return false;
        }

        const int32_t ww = api.win_w(window);
        const int32_t wh = api.win_h(window);
        int32_t xform = 0;
        if (rot == 90) {
            xform = ANATIVEWINDOW_TRANSFORM_ROTATE_270;
        } else if (rot == 270) {
            xform = ANATIVEWINDOW_TRANSFORM_ROTATE_90;
        } else if (rot == 180) {
            xform = ANATIVEWINDOW_TRANSFORM_ROTATE_180;
        }
        const ARect src_rect{0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
        const ARect dst_rect{0, 0, ww > 0 ? ww : static_cast<int32_t>(w),
                             wh > 0 ? wh : static_cast<int32_t>(h)};

        ASurfaceTransaction* tx = api.tx_create();
        api.tx_vis(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        api.tx_z(tx, sc, 1);
        api.tx_transp(tx, sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
        api.tx_geom(tx, sc, src_rect, dst_rect, xform);
        api.tx_buf(tx, sc, ahb, -1);
        api.tx_apply(tx);
        api.tx_delete(tx);

        StartVsyncThread();

        bound_window = window;
        width = w;
        height = h;
        pre_rotation = rot;
        ready = true;
        visible = true;
        first_frame = true;
        LOG_INFO(Render_Vulkan,
                 "Direct front-buffer scanout active ({}x{}, window {}x{}, rot {}, xform {})", w,
                 h, ww, wh, rot, xform);
        return true;
    }
#else
    Impl(const Instance& instance_, Scheduler& scheduler_)
        : instance{instance_}, scheduler{scheduler_} {}
#endif
};

FrontBuffer::FrontBuffer(const Instance& instance, Scheduler& scheduler)
    : impl{std::make_unique<Impl>(instance, scheduler)} {}

FrontBuffer::~FrontBuffer() = default;

void FrontBuffer::OnSurfaceLost() {
#ifdef ANDROID
    std::scoped_lock lock{impl->mutex};
    impl->DestroyResourcesLocked();
    impl->policy.Reset();
#endif
}

void FrontBuffer::Hide() {
#ifdef ANDROID
    std::scoped_lock lock{impl->mutex};
    impl->HideLocked();
#endif
}

void FrontBuffer::ResetPolicy() {
#ifdef ANDROID
    std::scoped_lock lock{impl->mutex};
    impl->policy.Reset();
#endif
}

bool FrontBuffer::Present(const FrameInput& in, bool is_main_window, bool is_vsync_enabled,
                          double frame_limit_percent, VideoCore::FramePacer& pacer) {
#ifdef ANDROID
    std::scoped_lock lock{impl->mutex};
    const auto& api = GetAndroidFrontApi();
    const bool enabled = Settings::IsDirectFrontBufferEnabled();

    // Derive live period & refresh rate from AChoreographer if ticking, else Java Display.getMode().
    s64 period_ns = impl->vsync_period_ns.load(std::memory_order_relaxed);
    double active_hz = static_cast<double>(g_active_refresh_hz.load(std::memory_order_relaxed));
    if (period_ns > 0) {
        active_hz = 1'000'000'000.0 / static_cast<double>(period_ns);
    } else if (active_hz > 0.0) {
        period_ns = static_cast<s64>(1'000'000'000.0 / active_hz + 0.5);
    }
    const double max_hz =
        static_cast<double>(g_max_supported_refresh_hz.load(std::memory_order_relaxed));

    const auto eligibility = impl->policy.EvaluateEligibility({
        .enabled = enabled,
        .is_main_window = is_main_window,
        .is_vsync_enabled = is_vsync_enabled,
        .frame_limit_percent = frame_limit_percent,
        .active_period_ns = period_ns,
        .active_refresh_hz = active_hz,
        .max_supported_refresh_hz = max_hz,
        .platform_supported = api.front_ahb_supported && !impl->platform_failed,
    });

    if (!eligibility.allow) {
        impl->HideLocked();
        return false;
    }

    auto* window = static_cast<ANativeWindow*>(in.native_window);
    if (!window || in.dst_width == 0 || in.dst_height == 0) {
        impl->HideLocked();
        return false;
    }
    if (!impl->ready || impl->bound_window != window || impl->width != in.dst_width ||
        impl->height != in.dst_height || impl->pre_rotation != in.pre_rotation) {
        if (!impl->InitResourcesLocked(window, in.dst_width, in.dst_height, in.pre_rotation)) {
            return false;
        }
        impl->policy.Reset();
    } else if (!impl->visible) {
        impl->ShowLocked();
    }

    CITRA_TRACE_SCOPE("Vulkan::FrontBufferPresent");

    const vk::Device device = impl->instance.GetDevice();
    if (in.present_id != 0) {
        pacer.NoteQueued(in.present_id, std::chrono::steady_clock::now());
        Common::Hitches::NotePresentQueued(in.present_id, in.game_frame, in.submitted,
                                           in.desired_time);
    }

    // Stage 1: Wait until the offscreen 3D frame has completely finished on graphics_queue so the
    // phase check reflects actual GPU completion (never touching the front buffer mid-render).
    {
        device.resetFences(impl->render_done_fence);
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
        const vk::SubmitInfo render_wait_submit{
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &in.render_ready,
            .pWaitDstStageMask = &wait_stage,
        };
        {
            std::scoped_lock submit_lock{impl->scheduler.submit_mutex};
            impl->instance.GetGraphicsQueue().submit(render_wait_submit, impl->render_done_fence);
        }
        (void)device.waitForFences(impl->render_done_fence, true, UINT64_MAX);
    }

    // Stage 2: Phase-lock the fast standalone front-buffer copy into [safe_start_ns, safe_end_ns].
    const s64 hw_vsync_ns = impl->hw_vsync_ns.load(std::memory_order_acquire);
    const s64 before_sleep_ns = MonotonicNowNs();
    const auto schedule = impl->policy.ComputeCopySchedule(
        before_sleep_ns, hw_vsync_ns, period_ns, eligibility.safe_start_ns,
        eligibility.safe_end_ns);
    s64 sleep_ns = 0;
    if (schedule.sleep_until_ns > before_sleep_ns) {
        SleepUntilMonotonicNs(schedule.sleep_until_ns);
        sleep_ns = schedule.sleep_until_ns - before_sleep_ns;
    }

    const vk::CommandBuffer cmdbuf = in.cmdbuf;
    cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

    const std::array pre_barriers{
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout =
                impl->first_frame ? vk::ImageLayout::eUndefined : vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = impl->image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        },
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = in.src_image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        },
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                           vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
                           {}, {}, pre_barriers);

    if (in.src_width == impl->width && in.src_height == impl->height) {
        const vk::ImageCopy region{
            .srcSubresource = MakeSubresourceLayers(),
            .srcOffset = {0, 0, 0},
            .dstSubresource = MakeSubresourceLayers(),
            .dstOffset = {0, 0, 0},
            .extent = {impl->width, impl->height, 1},
        };
        cmdbuf.copyImage(in.src_image, vk::ImageLayout::eTransferSrcOptimal, impl->image,
                         vk::ImageLayout::eTransferDstOptimal, region);
    } else {
        const vk::ImageBlit region{
            .srcSubresource = MakeSubresourceLayers(),
            .srcOffsets =
                std::array{
                    vk::Offset3D{0, 0, 0},
                    vk::Offset3D{static_cast<s32>(in.src_width), static_cast<s32>(in.src_height),
                                 1},
                },
            .dstSubresource = MakeSubresourceLayers(),
            .dstOffsets =
                std::array{
                    vk::Offset3D{0, 0, 0},
                    vk::Offset3D{static_cast<s32>(impl->width), static_cast<s32>(impl->height), 1},
                },
        };
        cmdbuf.blitImage(in.src_image, vk::ImageLayout::eTransferSrcOptimal, impl->image,
                         vk::ImageLayout::eTransferDstOptimal, region,
                         in.filter_linear ? vk::Filter::eLinear : vk::Filter::eNearest);
    }

    const vk::ImageMemoryBarrier post_barrier{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eNone,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = impl->instance.GetGraphicsQueueFamilyIndex(),
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
        .image = impl->image,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                           vk::PipelineStageFlagBits::eBottomOfPipe, {}, {}, {}, post_barrier);
    cmdbuf.end();
    impl->first_frame = false;

    const vk::SubmitInfo blit_submit{
        .commandBufferCount = 1,
        .pCommandBuffers = &cmdbuf,
    };
    {
        const bool own_queue = impl->instance.HasSeparatePresentQueue();
        std::scoped_lock queue_lock{own_queue ? impl->scheduler.present_mutex
                                              : impl->scheduler.submit_mutex};
        (own_queue ? impl->instance.GetPresentQueue() : impl->instance.GetGraphicsQueue())
            .submit(blit_submit, in.present_done);
    }
    (void)device.waitForFences(in.present_done, true, UINT64_MAX);

    const s64 done_ns = MonotonicNowNs();
    const auto feedback = impl->policy.RecordCopyComplete(
        done_ns, schedule.target_vsync_ns, sleep_ns, schedule.slot_index);

    if (schedule.target_vsync_ns > 0 && in.present_id != 0) {
        pacer.NoteDisplayed(in.present_id, static_cast<u64>(schedule.target_vsync_ns),
                            feedback.effective_pacer_margin_ns);
        Common::Hitches::NotePresentShown(in.present_id, static_cast<u64>(schedule.target_vsync_ns),
                                          static_cast<u64>(feedback.margin_ns));
    }

    if (feedback.should_fallback) {
        LOG_WARNING(Render_Vulkan,
                    "Direct front-buffer scanout disengaged after {} consecutive VSync wraps; "
                    "falling back to timed-FIFO swapchain",
                    VideoCore::FrontBufferPacingPolicy::Thresholds::MAX_CONSECUTIVE_WRAPS);
        impl->HideLocked();
    }
    return true;
#else
    (void)in;
    (void)is_main_window;
    (void)is_vsync_enabled;
    (void)frame_limit_percent;
    (void)pacer;
    return false;
#endif
}

} // namespace Vulkan
