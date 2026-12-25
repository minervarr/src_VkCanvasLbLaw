#include "headless.hh"
#include "vk_check.hh"
#include "renderer_vk.hh"

#include <cstring>
#include <vector>

bool headless_surface_supported()
{
    uint32_t count = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) != VK_SUCCESS)
        return false;
    std::vector<VkExtensionProperties> exts(count);
    if (count > 0 &&
        vkEnumerateInstanceExtensionProperties(nullptr, &count, exts.data()) != VK_SUCCESS)
        return false;
    for (const auto& e : exts)
        if (std::strcmp(e.extensionName, "VK_EXT_headless_surface") == 0)
            return true;
    return false;
}

std::vector<const char*> HeadlessSurfaceProvider::instance_extensions() const
{
    return { "VK_KHR_surface", "VK_EXT_headless_surface" };
}

VceSurface HeadlessSurfaceProvider::create(VceInstance handle)
{
    const VkInstance instance = vce::vk::toVk(handle);
    auto fn = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT"));
    if (!fn) return 0;

    VkHeadlessSurfaceCreateInfoEXT ci{};
    ci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    if (fn(instance, &ci, nullptr, &surface) != VK_SUCCESS)
        return 0;
    return vce::vk::fromVk(surface);
}
