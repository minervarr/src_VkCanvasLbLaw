#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include <vector>
#include "platform.hh"
#include "output_target.hh"
#include "record_layout.hh"

// ---------------------------------------------------------------------------
// OverlayRasterizer: renders a Canvas's curve records (20-float Bézier records,
// produced by canvas.cc) into a screen-sized RGBA image via the two-pass
// tiling + coverage compute shaders, then composites that image over whatever
// is already in the render pass (e.g. the camera frame) using premultiplied-
// alpha blending. This is the reusable "draw the canvas" half of the engine,
// kept as its own class so it can attach to any existing VkDevice/render pass
// (here: the camera Renderer) without colliding with that class.
//
// The coverage pass writes premultiplied alpha and leaves untouched pixels at
// (0,0,0,0), so the overlay is transparent everywhere the UI didn't draw.
// ---------------------------------------------------------------------------
// GPU time of the overlay passes of one frame, from timestamp queries.
struct OverlayGpuTimes {
    bool   valid       = false;  // false until a timed frame has completed
    double tilingMs    = 0.0;    // clear + tiling dispatch
    double coverageMs  = 0.0;    // coverage dispatch (+ output clear when it replaces it)
    double compositeMs = 0.0;    // overlay composite draw, after the compute passes
};

class OverlayRasterizer {
public:
    // Owns Vulkan resources; cleanup() is explicit, so a copy would share them.
    OverlayRasterizer() = default;
    OverlayRasterizer(const OverlayRasterizer&) = delete;
    OverlayRasterizer& operator=(const OverlayRasterizer&) = delete;

    static constexpr uint32_t MAX_CURVES           = 32768;
    static constexpr uint32_t CURVE_FLOATS         = vce::rec::kCurveFloats;
    static constexpr uint32_t TILE_SIZE            = 16;
    // Per-tile capacity. Overflow drops a RANDOM subset (the tiling pass grabs
    // slots with atomics in parallel), so headroom matters more than memory:
    // dense plot scenes (curves coiled into a few tiles at far zoom-out) plus
    // bitmap UI (Terminus is one curve per pixel-run) must fit or later-drawn
    // UI vanishes in those tiles. Must match tiling.slang / coverage.slang
    // MAX_PER_TILE and TILE_STRIDE.
    static constexpr uint32_t MAX_CURVES_PER_TILE  = 256;
    static constexpr uint32_t TILE_STRIDE_U32      = MAX_CURVES_PER_TILE + 1;
    // See shaders_src/coverage.slang's MAX_PER_WIND_TILE comment: raised from
    // 64 after tools/coverage_test (vulkan_font_engine) proved silent
    // registration drops past capacity can flip winding parity for a busy
    // tile-row cell.
    static constexpr uint32_t MAX_WINDING_PER_TILE = 1024;
    static constexpr uint32_t WIND_STRIDE_U32      = MAX_WINDING_PER_TILE + 1;

    // Attach to an existing device + render pass. Pipelines and descriptor
    // layouts are created here; the BIG resources (curve buffer, tile/row
    // buffers, full-screen output image — ~17 MB at 1080p) are allocated
    // lazily on the first uploadCurves() with a non-zero count, so hosts on
    // the SDF shape path (Canvas::useShapes(), which never emits curve
    // records) pay nothing for the compute rasterizer they don't use.
    //
    // Returns false when a required shader asset is missing. Vulkan allocation
    // failures throw: the only caller is Renderer's constructor, which unwinds
    // and runs cleanup.
    bool init(VkDevice device, VkPhysicalDevice physicalDevice,
              AssetReader& assets, VkRenderPass renderPass,
              uint32_t width, uint32_t height,
              OutputEncode encode = OutputEncode::Srgb);
    void cleanup();

    // Recreates the size-dependent resources (output image, tile/row buffers)
    // for a new screen size — the curve buffer and pipelines are size-
    // independent and left untouched. Caller must vkDeviceWaitIdle() first
    // (Renderer does this before recreating its swapchain). No-op if either
    // dimension is 0 (minimized window) or unchanged.
    void resize(uint32_t width, uint32_t height);

    bool ready() const { return coveragePipeline_ != VK_NULL_HANDLE &&
                                compPipeline_ != VK_NULL_HANDLE; }

    // Copy curve records (count = number of 20-float records) into the mapped
    // curve buffer for this frame.
    void uploadCurves(const float* curveData, uint32_t count);

    // Antialiasing grid for winding fills (types 4/5/6). Pixels a winding curve
    // touches are sampled on an N x N grid; 1 keeps the cheap single centre
    // sample (hard edges, the original behaviour and the default). Changing it
    // re-runs the compute pass on the next draw.
    void setEdgeGrid(uint32_t n) {
        n = n < 1 ? 1 : (n > 8 ? 8 : n);
        if (n != edgeGrid_) { edgeGrid_ = n; curvesDirty_ = true; }
    }

    // Record (BEFORE the render pass): clear tile/row buffers, run tiling +
    // coverage compute into the overlay image, then barrier it to be sampled.
    void recordDispatch(VkCommandBuffer cmd);

    // Record (INSIDE the render pass, after the camera quad): draw a fullscreen
    // triangle sampling the overlay image, premultiplied-alpha blended. The
    // overlay is rotated by rotation_deg (0/90/180/270) about its centre so it
    // stays upright to the user as the device turns.
    void recordComposite(VkCommandBuffer cmd, int rotation_deg);

    // Dev/bench option: timestamp queries around tiling / coverage / composite.
    // Off by default (no query pool, no commands). Call before the first frame
    // is recorded; queueFamily is the family the frames are submitted on.
    // Returns false when the queue family has no timestamp support.
    bool setGpuTiming(bool on, uint32_t queueFamily);
    // Latest completed timed frame. Poll only after that frame finished on the
    // GPU (fence / queue idle); while it is in flight the previous values stay.
    OverlayGpuTimes gpuTimes();

private:
    // The swapchain's output encoding, baked into the overlay pipeline as the
    // OUTPUT_ENCODE specialization constant at init(). Implementation detail:
    // callers ask the Renderer (activeEncode()), not this.
    OutputEncode encode_ = OutputEncode::Srgb;

    VkDevice         device_         = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    AssetReader*     assets_         = nullptr;
    uint32_t         width_  = 0;
    uint32_t         height_ = 0;
    uint32_t         curveCount_ = 0;
    uint32_t         hasWinding_ = 0;   // 1 if any uploaded curve is type 4/5/6
    uint32_t         edgeGrid_   = 1;   // see setEdgeGrid()

    // Compute (curve rasterisation) resources
    VkDescriptorSetLayout descLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool      descPool_   = VK_NULL_HANDLE;
    VkDescriptorSet       descSet_    = VK_NULL_HANDLE;

    VkBuffer       curveBuffer_       = VK_NULL_HANDLE;
    VkDeviceMemory curveBufferMemory_ = VK_NULL_HANDLE;
    void*          curveBufferMapped_ = nullptr;
    VkBuffer       tileBuffer_        = VK_NULL_HANDLE;
    VkDeviceMemory tileBufferMemory_  = VK_NULL_HANDLE;
    VkBuffer       rowBuffer_         = VK_NULL_HANDLE;
    VkDeviceMemory rowBufferMemory_   = VK_NULL_HANDLE;

    VkImage        outputImage_       = VK_NULL_HANDLE;
    VkDeviceMemory outputImageMemory_ = VK_NULL_HANDLE;
    VkImageView    outputImageView_   = VK_NULL_HANDLE;
    VkSampler      outputSampler_     = VK_NULL_HANDLE;

    VkPipelineLayout computePipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline       tilingPipeline_        = VK_NULL_HANDLE;
    VkPipeline       coveragePipeline_      = VK_NULL_HANDLE;

    // Composite (overlay-over-camera) graphics resources
    VkDescriptorSetLayout compSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool      compPool_      = VK_NULL_HANDLE;
    VkDescriptorSet       compSet_       = VK_NULL_HANDLE;
    VkPipelineLayout      compLayout_    = VK_NULL_HANDLE;
    VkPipeline            compPipeline_  = VK_NULL_HANDLE;

    bool createDescriptorLayoutAndPool();
    bool createBuffers();
    // The tile/row (winding) buffers alone — the part of createBuffers() that
    // is screen-size-dependent; re-run by resize(). The curve buffer is fixed
    // at MAX_CURVES and created once by createBuffers().
    bool createTileRowBuffers();
    bool createOutputImage();
    bool createComputePipelines();
    bool writeDescriptors();
    bool createCompositePipeline(VkRenderPass renderPass);
    // Rewrites just compSet_'s image binding to the current outputImageView_
    // — used standalone by resize() after the output image is recreated,
    // since createCompositePipeline() (pipeline + descriptor set + this same
    // write) only runs once at init().
    void updateCompositeImageDescriptor();


    VkQueryPool      queryPool_     = VK_NULL_HANDLE;
    float            timestampNs_   = 0.0f;   // timestampPeriod
    uint32_t         timestampMask_ = 0;      // valid bits are 64 or fewer; see gpuTimes()
    uint32_t         timestampBits_ = 0;
    bool             timedFrame_    = false;  // a frame wrote timestamps (results pending/available)
    bool             timedNow_      = false;  // the frame being recorded writes them
    OverlayGpuTimes  lastTimes_{};

    std::vector<float> lastCurves_;
    bool curvesDirty_ = true;
    bool firstRun_    = true;

    // Lazy big-resource allocation (see init()'s comment).
    bool resourcesReady_ = false;
    bool ensureResources_();
};
