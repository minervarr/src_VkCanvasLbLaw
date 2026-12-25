#pragma once
// Vulkan interop for the Renderer. renderer.hh and platform.hh are Vulkan-free;
// anything that needs a raw handle, a Vulkan enum, or to record commands into
// the frame's render pass includes THIS header instead.
//
// Three groups:
//   * handle conversion for SurfaceProvider implementers (VceInstance/VceSurface
//     are opaque in platform.hh);
//   * accessors to the Renderer's device objects (for a consumer that shares
//     the device, such as a GPU-side glyph baker or a video decoder);
//   * the render-pass seam: a RenderPassHook the Renderer calls while it records
//     a frame, which is how the text atlas pipeline lives in vk_canvas_text
//     without vk_canvas_gpu knowing any font type.

#if defined(__ANDROID__) && !defined(VK_USE_PLATFORM_ANDROID_KHR)
#define VK_USE_PLATFORM_ANDROID_KHR
#endif
#include <vulkan/vulkan.h>
#if defined(__ANDROID__)
#include <vulkan/vulkan_android.h>
#include <android/hardware_buffer.h>
#endif

#include <cstddef>
#include <cstdint>
#include <memory>

#include "platform.hh"
#include "renderer.hh"

namespace vce::vk {

// ── Opaque handles <-> Vulkan handles ───────────────────────────────────────
inline VkInstance toVk(VceInstance h) { return static_cast<VkInstance>(h); }
inline VceInstance fromVk(VkInstance h) { return static_cast<VceInstance>(h); }
inline VceSurface fromVk(VkSurfaceKHR s) {
#if VK_USE_64_BIT_PTR_DEFINES
    return reinterpret_cast<VceSurface>(s);
#else
    return static_cast<VceSurface>(s);
#endif
}
inline VkSurfaceKHR toVkSurface(VceSurface s) {
#if VK_USE_64_BIT_PTR_DEFINES
    return reinterpret_cast<VkSurfaceKHR>(s);
#else
    return static_cast<VkSurfaceKHR>(s);
#endif
}

// ── Raw handles ─────────────────────────────────────────────────────────────
VkInstance       instance(const Renderer& r);
VkDevice         device(const Renderer& r);
VkPhysicalDevice physicalDevice(const Renderer& r);
VkCommandPool    commandPool(const Renderer& r);
VkQueue          queue(const Renderer& r);
VkPhysicalDeviceType physicalDeviceType(const Renderer& r);

// Everything a second Vulkan library needs to ADOPT this Renderer's device
// (for example `vkc::import_device` of vk_compute, see ADR 0011), gathered in
// one call. Handles are borrowed: the Renderer keeps owning them and must
// outlive every object the other library creates from them.
struct DeviceInterop {
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;  // the loader the Renderer links
    VkInstance       instance         = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice   = VK_NULL_HANDLE;
    VkDevice         device           = VK_NULL_HANDLE;
    VkQueue          queue            = VK_NULL_HANDLE;
    uint32_t         queueFamily      = 0;
    uint32_t         queueIndex       = 0;   // index of `queue` inside the family
    uint32_t         queueCount       = 1;   // queues the Renderer created in that family
    uint32_t         instanceApiVersion = 0; // VkApplicationInfo::apiVersion it asked for
    uint32_t         deviceApiVersion   = 0; // what the physical device reports
    // The optional device features the Renderer ENABLED at vkCreateDevice.
    // Vulkan cannot report this afterwards, so it is stated here. The Renderer
    // enables the 1.0 sampler/storage-image features, the 1.1
    // shaderDrawParameters feature and, when the device offers the KHR
    // extensions, the buffer device address and timeline semaphores (so a
    // vk_compute context can import this device): no 64-bit types, no
    // VK_EXT_memory_budget.
    struct Enabled {
        bool timelineSemaphore = false, bufferDeviceAddress = false;
        bool shaderFloat64 = false, shaderInt64 = false, shaderInt16 = false;
        bool shaderInt8 = false, storage16bit = false, storage8bit = false;
        bool memoryBudget = false;
    } enabled;
};
DeviceInterop deviceInterop(const Renderer& r);

// Y'CbCr description of an external (decoded) image, in Vulkan's own terms.
// See Renderer::set_external_* for the contract; call before the first frame.
void setExternalColour(Renderer& r,
                       VkSamplerYcbcrModelConversion model,
                       VkSamplerYcbcrRange range,
                       const VkChromaLocation* xChromaOffset = nullptr,
                       const VkChromaLocation* yChromaOffset = nullptr);

// ── The render-pass seam ────────────────────────────────────────────────────

// What a hook needs to build its own pipelines and buffers. Valid from
// attach() until detach(); the Renderer owns every handle in it.
struct PassHost {
    VkInstance       instance        = VK_NULL_HANDLE;
    VkPhysicalDevice physical        = VK_NULL_HANDLE;
    VkDevice         device          = VK_NULL_HANDLE;
    VkQueue          queue           = VK_NULL_HANDLE;
    VkCommandPool    commandPool     = VK_NULL_HANDLE;
    uint32_t         queueFamily     = 0;
    uint32_t         framesInFlight  = 2;
    // The render pass the hook records into: the UI pass, or the sRGB second
    // pass when the Renderer runs one. Pipelines must be compatible with it.
    VkRenderPass     renderPass      = VK_NULL_HANDLE;
    // True when that pass blends in linear light (sRGB view or float surface),
    // so the hook's fragment stage must leave its output linear.
    bool             linearSurface   = false;
    AssetReader*     assets          = nullptr;
    DeviceCaps       caps{};
};

// One hook per Renderer, registered with setRenderPassHook(). The Renderer
// calls these from draw(), in this order:
//   beginDraw()                     before anything is recorded
//   upload(frame, data, floats)     after this frame slot's fence was waited on
//   hasWork()                       to decide whether the second pass is needed
//   record(cmd, frame, w, h)        inside the render pass, after every other layer
// attach() runs when the hook is registered; detach() runs before the device is
// destroyed, after the queue is idle. The hook must free every GPU object there.
class RenderPassHook {
public:
    virtual ~RenderPassHook() = default;
    virtual void attach(const PassHost& host) = 0;
    virtual void detach() = 0;
    virtual void beginDraw() {}
    virtual void upload(uint32_t frame, const float* data, size_t floats) = 0;
    virtual bool hasWork() const = 0;
    virtual void record(VkCommandBuffer cmd, uint32_t frame,
                        uint32_t width, uint32_t height) = 0;
    // True once after the hook changed what it draws behind the host's back
    // (the text pass baking glyphs); feeds Renderer::takeTextAtlasBaked().
    virtual bool takeRedraw() { return false; }
};

// Registers `hook` (attaching it to the live device) and drops the previous
// one, which is detached first. nullptr removes the hook.
void setRenderPassHook(Renderer& r, std::shared_ptr<RenderPassHook> hook);
RenderPassHook* renderPassHook(const Renderer& r);

} // namespace vce::vk
