#pragma once
// Small Vulkan helpers every GPU module used to copy for itself: picking a
// memory type and turning a SPIR-V asset into a VkShaderModule. One definition
// here; overlay, image_layer, the Renderer and the text pass all call it.

#include <vulkan/vulkan.h>

#include <cstdint>
#include <vector>

#include "asset_io.hh"
#include "vce_log.hh"

namespace vce::vk {

// Index of the first memory type allowed by `typeBits` that has every flag in
// `required`; UINT32_MAX when none does. Callers must check: index 0 is a real
// type, and binding to it on a mismatch is invalid usage, not a fallback.
inline uint32_t findMemoryType(VkPhysicalDevice physical, uint32_t typeBits,
                               VkMemoryPropertyFlags required) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        const bool compatible = (typeBits & (1u << i)) != 0;
        const bool hasFlags   = (props.memoryTypes[i].propertyFlags & required) == required;
        if (compatible && hasFlags) return i;
    }
    return UINT32_MAX;
}

// SPIR-V bytes -> module. VK_NULL_HANDLE (and a log line naming `what`) on failure.
inline VkShaderModule createShaderModule(VkDevice device,
                                         const std::vector<uint8_t>& code,
                                         const char* what) {
    VkShaderModuleCreateInfo ci{};
    ci.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = code.size();
    ci.pCode    = reinterpret_cast<const uint32_t*>(code.data());
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &ci, nullptr, &mod) != VK_SUCCESS) {
        VCE_LOGE("vk_canvas", "Could not create shader module: %s", what);
        return VK_NULL_HANDLE;
    }
    return mod;
}

// Reads `path` through the AssetReader and builds the module.
inline VkShaderModule loadShaderModule(VkDevice device, AssetReader& assets,
                                       const char* path) {
    std::vector<uint8_t> code;
    if (!assets.read(path, code)) {
        VCE_LOGE("vk_canvas", "Could not open shader asset: %s", path);
        return VK_NULL_HANDLE;
    }
    return createShaderModule(device, code, path);
}

} // namespace vce::vk
