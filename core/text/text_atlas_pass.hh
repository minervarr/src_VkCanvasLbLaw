#pragma once
// The GPU half of text: the atlas image, the quad pipeline and the per-frame
// vertex buffers. It is a RenderPassHook (renderer_vk.hh): the Renderer calls it
// from draw() while it records the frame, so vk_canvas_gpu knows no font type
// and this code lives next to TextCanvas in vk_canvas_text.
//
// Hosts do not name this class. They call uploadTextAtlas() (text_atlas.hh),
// which creates and registers one per Renderer.

#include <cstdint>
#include <vector>

#include "renderer_vk.hh"
#include "text_font.hh"

namespace vce {

class TextAtlasPass final : public vk::RenderPassHook {
public:
    // vk::RenderPassHook
    void attach(const vk::PassHost& host) override;
    void detach() override;
    void beginDraw() override;
    void upload(uint32_t frame, const float* data, size_t floats) override;
    bool hasWork() const override { return ready() && vertCount_ > 0; }
    void record(VkCommandBuffer cmd, uint32_t frame, uint32_t width, uint32_t height) override;
    bool takeRedraw() override { const bool b = atlasBaked_; atlasBaked_ = false; return b; }

    // Create (or refresh) the pipeline, atlas and vertex buffers from `font`.
    // `bakes` = the font draw() should bake pending sizes of (nullptr: host owns baking).
    void uploadAtlas(const TextFont& font);
    void setAutoBakeFont(TextFont* font) { autoBakeFont_ = font; }

    bool     ready() const { return pipeline_ != VK_NULL_HANDLE; }
    VkImage  atlasImage() const { return atlasImage_; }
    uint32_t atlasLayers() const { return atlasLayers_; }
    uint32_t atlasGeneration() const { return atlasGen_; }

private:
    static constexpr uint32_t kFramesInFlight = 2;
    // Initial capacity for the per-frame text VBO. It GROWS on demand and is
    // rounded to whole glyphs, so it is not a ceiling; a fixed ceiling used to
    // cut dense screens mid-page. See
    // docs/decisions/0008-growing-gpu-buffer-capacity.md.
    static constexpr uint32_t kInitialVerts = 16384;

    void createPipeline();
    bool uploadFull(const uint8_t* pixels, uint32_t w, uint32_t h,
                    uint32_t layers, uint32_t channels);
    void updatePages(const TextFont& font);
    bool ensureVboCapacity(uint32_t frame, uint32_t verts);
    void cleanup();

    // From the host, valid between attach() and detach().
    VkInstance       instance_  = VK_NULL_HANDLE;
    VkPhysicalDevice physical_  = VK_NULL_HANDLE;
    VkDevice         device_    = VK_NULL_HANDLE;
    VkQueue          queue_     = VK_NULL_HANDLE;
    VkCommandPool    cmdPool_   = VK_NULL_HANDLE;
    VkRenderPass     pass_      = VK_NULL_HANDLE;
    bool             linearOut_ = false;
    AssetReader*     assets_    = nullptr;
    DeviceCaps       caps_{};

    TextFont* autoBakeFont_ = nullptr;
    bool      atlasBaked_   = false;

    VkImage             atlasImage_   = VK_NULL_HANDLE;
    VkDeviceMemory      atlasMemory_  = VK_NULL_HANDLE;
    VkImageView         atlasView_    = VK_NULL_HANDLE;
    VkSampler           atlasSampler_ = VK_NULL_HANDLE;
    uint32_t            atlasW_       = 0;
    uint32_t            atlasH_       = 0;
    uint32_t            atlasLayers_  = 1;   // atlas pages, as array layers
    uint32_t            atlasGen_     = 0;   // ++ on every image (re)creation
    VkFormat            atlasFormat_  = VK_FORMAT_R8G8B8A8_UNORM;

    VkBuffer            vbo_[kFramesInFlight]       = {};
    VkDeviceMemory      vboMemory_[kFramesInFlight] = {};
    void*               vboMapped_[kFramesInFlight] = {};
    uint32_t            vboVerts_[kFramesInFlight]  = {};  // capacity, in vertices
    uint32_t            vertCount_ = 0;                    // for the frame being recorded

    VkDescriptorSetLayout setLayout_      = VK_NULL_HANDLE;
    VkDescriptorPool      descPool_       = VK_NULL_HANDLE;
    VkDescriptorSet       descSet_        = VK_NULL_HANDLE;
    VkPipelineLayout      pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline            pipeline_       = VK_NULL_HANDLE;
};

} // namespace vce
