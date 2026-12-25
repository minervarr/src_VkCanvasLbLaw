#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include <unordered_map>
#include <vector>
#include "platform.hh"
#include "texture.hh"
#include "output_target.hh"

// ImageLayer: uploads app-supplied RGBA pixel buffers as sampled textures and
// draws them as textured quads (album art, icons) — the raster counterpart to
// OverlayRasterizer's vector/text path. Textures are drawn as a background
// layer inside the same render pass, before the vector overlay composites on
// top, so icons/text always sit visually above artwork.
class ImageLayer {
public:
    // Owns Vulkan resources; cleanup() is explicit, so a copy would share them.
    ImageLayer() = default;
    ImageLayer(const ImageLayer&) = delete;
    ImageLayer& operator=(const ImageLayer&) = delete;

    // Attach to an existing device + render pass. cmdPool/queue are reused
    // (borrowed, not owned) for the one-shot upload command buffer in
    // create_texture() — Renderer already owns a graphics command pool/queue
    // by the time this is called. Returns false when a required shader asset
    // is missing; Vulkan allocation failures throw (constructor-only path).
    bool init(VkDevice device, VkPhysicalDevice physicalDevice,
              AssetReader& assets, VkRenderPass renderPass,
              VkCommandPool cmdPool, VkQueue queue,
              OutputEncode encode = OutputEncode::Srgb);
    void cleanup();

    bool ready() const { return pipeline_ != VK_NULL_HANDLE; }

    // Uploads `rgba` (w*h*4 bytes, straight alpha, row-major top-to-bottom) as
    // a new sampled texture. Blocks until the upload completes (vkQueueWaitIdle
    // on the borrowed queue) — fine for the load-time/art-change frequency
    // this engine uses it at, not meant for streaming/video-rate uploads.
    // mips=false skips the mip chain (−33% VRAM, no blit pass) — right for
    // textures drawn at (or above) their upload resolution, where mips would
    // never be sampled; keep true whenever the texture is minified.
    // `fmt` selects the storage format; it defaults to the 8-bit path this
    // has always used, so existing callers are unaffected. A float format is
    // for LINEAR, unclipped image data whose range exceeds the display's --
    // see TextureFormat in texture.hh. Returns kInvalidTexture if the device
    // cannot sample the requested format, which lets a caller degrade rather
    // than fail.
    TextureHandle create_texture(const uint8_t* pixels, uint32_t w, uint32_t h,
                                 bool mips = true,
                                 TextureFormat fmt = TextureFormat::RGBA8_UNORM);
    void destroy_texture(TextureHandle handle);

    // Deferred GPU-safety reaper. create_texture() submits its upload with a
    // fence instead of vkQueueWaitIdle, and destroy_texture() only unlinks the
    // texture; the actual Vulkan destruction happens here. queueDrained=true
    // means the caller has just proven all previously submitted work finished
    // (Renderer::draw() calls this right after its frame-fence wait; cleanup()
    // after device idle), which is what makes freeing retired textures safe.
    // With queueDrained=false only fence-signaled upload staging is reclaimed.
    // See docs/decisions/0008-growing-gpu-buffer-capacity.md.
    void collectGarbage(bool queueDrained);

    // Record (INSIDE the render pass, before the vector overlay composite):
    // draw every entry in `draws` as a textured quad, screen-space pixels.
    void recordComposite(VkCommandBuffer cmd, const std::vector<ImageDraw>& draws,
                          uint32_t screenW, uint32_t screenH);

private:
    struct TextureRec {
        VkImage        image  = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView    view   = VK_NULL_HANDLE;
        VkSampler      sampler = VK_NULL_HANDLE;
        VkDescriptorSet descSet = VK_NULL_HANDLE;
    };

    VkDevice         device_         = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    AssetReader*     assets_         = nullptr;
    VkCommandPool    cmdPool_        = VK_NULL_HANDLE;
    VkQueue          queue_          = VK_NULL_HANDLE;

    VkDescriptorSetLayout descLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool      descPool_   = VK_NULL_HANDLE;
    static constexpr uint32_t kMaxTextures = 256;

    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline       pipeline_       = VK_NULL_HANDLE;

    std::unordered_map<TextureHandle, TextureRec> textures_;
    TextureHandle nextHandle_ = 1;

    // Retire lists drained by collectGarbage() — see its comment.
    struct PendingUpload {
        VkCommandBuffer cmd        = VK_NULL_HANDLE;
        VkBuffer        staging    = VK_NULL_HANDLE;
        VkDeviceMemory  stagingMem = VK_NULL_HANDLE;
        VkFence         fence      = VK_NULL_HANDLE;
    };
    std::vector<PendingUpload> pendingUploads_;
    std::vector<TextureRec>    pendingDestroy_;
    void freeRec(const TextureRec& rec);

};
