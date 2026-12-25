#pragma once
// Platform seam: everything the engine core needs from the host platform.
// Android implements these over AAssetManager/ANativeWindow/ALooper
// (android_platform.hh); desktop backends implement them over the filesystem
// and their native window system. Core code must depend only on this header,
// never on platform SDK headers.

#include <cstdint>
#include <vector>

// AssetReader — reads a bundled asset (APK assets on Android, exe-relative dir
// on desktop) by relative path, e.g. "shaders/tiling.spv". Defined in
// asset_io.hh, in this repository; the font engine has its own vfe::AssetReader
// and text/font_assets.hh adapts between the two.
#include "asset_io.hh"

// Owns the native window handle; the renderer never sees it.
// instance_extensions() is queried before vkCreateInstance; create() may be
// called again after the platform recreates its window (Android
// APP_CMD_TERM_WINDOW / APP_CMD_INIT_WINDOW cycle).
//
// This header is Vulkan-free: the handles cross the seam as opaque values.
// VceInstance is a VkInstance, VceSurface a VkSurfaceKHR; backends convert with
// vce::vk::toVk / fromVk / toVkSurface from renderer_vk.hh.
using VceInstance = void*;
using VceSurface  = uint64_t;   // 0 = no surface (VK_NULL_HANDLE)

struct SurfaceExtent {
    uint32_t width  = 0;
    uint32_t height = 0;
};

struct SurfaceProvider {
    virtual std::vector<const char*> instance_extensions() const = 0;
    virtual VceSurface    create(VceInstance instance) = 0;
    virtual SurfaceExtent extent() const = 0;   // current drawable size in px
    virtual ~SurfaceProvider() = default;
};

// Wakes the platform's render loop from another thread (ALooper_wake on
// Android; PostMessage/SetEvent on Win32) so a pushed frame presents promptly.
struct FrameWaker {
    virtual void wake() = 0;
    virtual ~FrameWaker() = default;
};

// Filled once at physical-device selection. The renderer gates optional
// techniques on THIS, never on the platform: a capable phone gets the full
// path, a weak desktop GPU gets the fallback. Extend per-feature as needed.
struct DeviceCaps {
    uint32_t     api_version                       = 0;
    uint32_t     max_image_dim_2d                  = 0;
    // Layers a 2D array image may have. Vulkan guarantees at least 256, so a
    // paged glyph atlas runs out of memory long before it runs out of layers —
    // this is here so the renderer can SAY so rather than fail obscurely.
    uint32_t     max_image_array_layers            = 0;
    uint32_t     max_compute_workgroup_invocations = 0;
    uint64_t     max_storage_buffer_range          = 0;
    bool         has_sampler_ycbcr_conversion      = false;  // gates camera path
    bool         has_external_memory_ahb           = false;  // Android HWB import
};
