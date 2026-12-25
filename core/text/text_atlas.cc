// Free-function front of the text atlas pass: finds or creates the one
// TextAtlasPass per Renderer and registers it as the Renderer's pass hook.

#include "text_atlas.hh"
#include "text_atlas_vk.hh"
#include "text_atlas_pass.hh"
#include "vce_log.hh"

namespace vce {

namespace {

TextAtlasPass* passOf(const Renderer& r) {
    return dynamic_cast<TextAtlasPass*>(vk::renderPassHook(r));
}

TextAtlasPass& ensurePass(Renderer& r) {
    if (TextAtlasPass* p = passOf(r)) return *p;
    if (vk::renderPassHook(r))
        VCE_LOGE("vk_canvas_text", "Renderer already has another pass hook; replacing it");
    auto pass = std::make_shared<TextAtlasPass>();
    TextAtlasPass* raw = pass.get();
    vk::setRenderPassHook(r, std::move(pass));
    return *raw;
}

} // namespace

void uploadTextAtlas(Renderer& renderer, const TextFont& font) {
    TextAtlasPass& p = ensurePass(renderer);
    p.setAutoBakeFont(nullptr);      // a const font cannot be baked by us
    p.uploadAtlas(font);
}

void uploadTextAtlas(Renderer& renderer, TextFont& font) {
    TextAtlasPass& p = ensurePass(renderer);
    p.setAutoBakeFont(&font);        // draw() bakes its pending misses
    p.uploadAtlas(font);
}

bool textAtlasReady(const Renderer& renderer) {
    const TextAtlasPass* p = passOf(renderer);
    return p && p->ready();
}

VkImage  textAtlasImage(const Renderer& r)      { const auto* p = passOf(r); return p ? p->atlasImage() : VK_NULL_HANDLE; }
uint32_t textAtlasLayers(const Renderer& r)     { const auto* p = passOf(r); return p ? p->atlasLayers() : 0; }
uint32_t textAtlasGeneration(const Renderer& r) { const auto* p = passOf(r); return p ? p->atlasGeneration() : 0; }

} // namespace vce
