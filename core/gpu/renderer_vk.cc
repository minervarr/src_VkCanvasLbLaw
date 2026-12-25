// Vulkan interop for the Renderer (renderer_vk.hh): raw handles and the
// render-pass hook registration. The only other place, besides renderer_api.cc,
// that reaches into Renderer::Impl.
#include "renderer_impl.hh"

struct RendererVk {
    static Renderer::Impl&       impl(Renderer& r)       { return *r.impl_; }
    static const Renderer::Impl& impl(const Renderer& r) { return *r.impl_; }
};

namespace vce::vk {

VkInstance       instance(const Renderer& r)       { return RendererVk::impl(r).instance_; }
VkDevice         device(const Renderer& r)         { return RendererVk::impl(r).device_; }
VkPhysicalDevice physicalDevice(const Renderer& r) { return RendererVk::impl(r).physical_dev_; }
VkCommandPool    commandPool(const Renderer& r)    { return RendererVk::impl(r).cmd_pool_; }
VkQueue          queue(const Renderer& r)          { return RendererVk::impl(r).queue_; }
VkPhysicalDeviceType physicalDeviceType(const Renderer& r) {
    return RendererVk::impl(r).device_type_;
}

// Keep `enabled` in step with Renderer::Impl::create_logical_device(): it lists
// what that function turns on. Of the optional features below it can turn on only
// bufferDeviceAddress and timelineSemaphore (when the device offers the KHR extensions).
DeviceInterop deviceInterop(const Renderer& r) {
    const auto& i = RendererVk::impl(r);
    DeviceInterop d;
    d.getInstanceProcAddr = vkGetInstanceProcAddr;
    d.instance            = i.instance_;
    d.physicalDevice      = i.physical_dev_;
    d.device              = i.device_;
    d.queue               = i.queue_;
    d.queueFamily         = i.queue_family_;
    d.queueIndex          = 0;
    d.queueCount          = 1;
    d.instanceApiVersion  = VK_API_VERSION_1_1;
    d.deviceApiVersion    = i.caps_.api_version;
    d.enabled.bufferDeviceAddress = i.device_bda_;
    d.enabled.timelineSemaphore   = i.device_timeline_;
    return d;
}

void setExternalColour(Renderer& r, VkSamplerYcbcrModelConversion model,
                       VkSamplerYcbcrRange range,
                       const VkChromaLocation* xChromaOffset,
                       const VkChromaLocation* yChromaOffset) {
    RendererVk::impl(r).set_external_colour(model, range, xChromaOffset, yChromaOffset);
}

void setRenderPassHook(Renderer& r, std::shared_ptr<RenderPassHook> hook) {
    RendererVk::impl(r).setHook(std::move(hook));
}

RenderPassHook* renderPassHook(const Renderer& r) {
    return RendererVk::impl(r).hook_.get();
}

} // namespace vce::vk
