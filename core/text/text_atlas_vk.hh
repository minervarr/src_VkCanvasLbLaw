#pragma once
// Raw Vulkan handles of the text atlas, for a consumer that writes the atlas
// itself (a GPU glyph baker). Moved here from Renderer::textAtlas*().

#include "renderer_vk.hh"

namespace vce {

VkImage  textAtlasImage(const Renderer& renderer);
uint32_t textAtlasLayers(const Renderer& renderer);
// Bumped every time the atlas IMAGE is (re)created, and therefore emptied. A
// consumer that wrote pixels into it has to notice that and write them again —
// and it cannot do so by comparing VkImage handles, because Vulkan recycles
// them: destroying a 2-page atlas and creating a 3-page one hands back the same
// handle value, and every glyph baked into the old image is silently gone.
uint32_t textAtlasGeneration(const Renderer& renderer);

} // namespace vce
