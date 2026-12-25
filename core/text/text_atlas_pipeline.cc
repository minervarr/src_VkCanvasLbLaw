// Split from the original renderer.cc (2026-10-31). The public forwarders
// live in renderer_api.cc; this file owns one subsystem of the frame path.
#include "text_atlas_pass.hh"

#include <cstring>
#include <stdexcept>

#include "text_font.hh"
#include "vce_log.hh"
#include "vk_check.hh"
#include "vk_util.hh"

#define LOG_TAG "vk_canvas_text"
#define LOGI(...) VCE_LOGI(LOG_TAG, __VA_ARGS__)
#define LOGE(...) VCE_LOGE(LOG_TAG, __VA_ARGS__)

namespace vce {

void TextAtlasPass::createPipeline() {
    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.size = sizeof(float) * 4;  // screen.xy scroll.xy (text_vert/text_frag Push)
    VkPipelineLayoutCreateInfo pl{};
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &setLayout_;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pcr;
    VCE_VK_CHECK_THROW(vkCreatePipelineLayout(device_, &pl, nullptr, &pipelineLayout_));

    auto loadShader = [this](const char* path) {
        return vk::loadShaderModule(device_, *assets_, path);
    };
    VkShaderModule vs = loadShader("shaders/text_vert.spv");
    VkShaderModule fs = loadShader("shaders/text_frag.spv");
    if (!vs || !fs) {
        LOGE("text shaders missing");
        if (vs) vkDestroyShaderModule(device_, vs, nullptr);
        if (fs) vkDestroyShaderModule(device_, fs, nullptr);
        return;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                 VK_SHADER_STAGE_VERTEX_BIT,   vs, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                 VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};
    // LINEAR_SURFACE, constant_id 1 in text_frag.slang. Not OUTPUT_ENCODE
    // (that is constant_id 0 on the other shaders, and this shader does not
    // include it). 1 only when the attachment this pipeline is bound in
    // actually blends in linear light. An sRGB pass that failed to build
    // must not leave the constant set: linear values written into the UNORM
    // pass come out too dark.
    // `pass_` is the pass the Renderer told us to record into (the sRGB second
    // pass when there is one); `linearOut_` says whether that pass blends in
    // linear light. 1 only then: linear values written into a UNORM pass come
    // out too dark.
    const bool linearOut = linearOut_;
    VkRenderPass pass = pass_;
    VkSpecializationMapEntry specEntry{};
    specEntry.constantID = 1;
    specEntry.offset = 0;
    specEntry.size = sizeof(int32_t);
    const int32_t linearSurface = linearOut ? 1 : 0;
    VkSpecializationInfo specInfo{};
    specInfo.mapEntryCount = 1;
    specInfo.pMapEntries = &specEntry;
    specInfo.dataSize = sizeof(linearSurface);
    specInfo.pData = &linearSurface;
    stages[1].pSpecializationInfo = &specInfo;

    // The stride comes from TextFont, never from a literal, and the assert
    // below fails the build if the layout changes without this table changing
    // with it. It was `8 * sizeof(float)` with an `attrs[3]` beside it, in two
    // renderers and a shader, and nothing tied the four together.
    static_assert(TextFont::FLOATS_PER_VERT == 9,
                  "text vertex layout changed: update attrs[] and text_vert.slang");
    VkVertexInputBindingDescription bind{
        0, TextFont::FLOATS_PER_VERT * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[4]{
        {0, 0, VK_FORMAT_R32G32_SFLOAT,       0},
        {1, 0, VK_FORMAT_R32G32_SFLOAT,       2 * sizeof(float)},
        {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 4 * sizeof(float)},
        {3, 0, VK_FORMAT_R32_SFLOAT,          8 * sizeof(float)},   // atlas page
    };
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &bind;
    // Derived from the array, not restated: the two disagreeing is a
    // validation error at pipeline creation and nothing at compile time.
    vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(std::size(attrs));
    vi.pVertexAttributeDescriptions = attrs;

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState cba{};
    cba.blendEnable = VK_TRUE;
    // PREMULTIPLIED source. text_frag.slang emits linear(colour) * coverage.
    // On an sRGB view or a linear float surface it leaves that linear, and
    // the hardware blends the page in linear light too. On the legacy UNORM
    // path it encodes first. ONE is the premultiply either way. Do not switch
    // this to SRC_ALPHA: that mixes coverage in gamma and light type on a
    // dark page goes thin. text_cover.hh is the tested pair of formulas.
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;

    VkGraphicsPipelineCreateInfo gp{};
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.stageCount = 2;
    gp.pStages = stages;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &ds;
    gp.layout = pipelineLayout_;
    gp.renderPass = pass;
    gp.subpass = 0;
    if (vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gp, nullptr, &pipeline_) != VK_SUCCESS) {
        LOGE("Failed to create text pipeline");
        pipeline_ = VK_NULL_HANDLE;
    }
    vkDestroyShaderModule(device_, vs, nullptr);
    vkDestroyShaderModule(device_, fs, nullptr);
}

void TextAtlasPass::record(VkCommandBuffer cmd, uint32_t frame,
                           uint32_t width, uint32_t height) {
    if (!ready() || vertCount_ == 0) return;

    VkViewport vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    VkRect2D   sc{{0, 0}, {width, height}};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    float push[4] = {static_cast<float>(width), static_cast<float>(height),
                     0.0f, 0.0f};   // screen.xy, scroll.xy
    vkCmdPushConstants(cmd, pipelineLayout_,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(push), push);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_,
                            0, 1, &descSet_, 0, nullptr);
    VkDeviceSize off = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vbo_[frame], &off);
    vkCmdDraw(cmd, vertCount_, 1, 0, 0);
}

void TextAtlasPass::cleanup() {
    // Every handle is nulled out after destruction (not just guarded on
    // entry) so this is safe to call twice in a row and so uploadTextAtlas() can
    // reliably tell "torn down" from "still live" to rebuild the atlas at a
    // larger size (see uploadTextAtlas()'s reinit branch) instead of silently
    // no-op'ing on a second call.
    for (uint32_t f = 0; f < kFramesInFlight; f++) {
        if (vboMapped_[f]) { vkUnmapMemory(device_, vboMemory_[f]); vboMapped_[f] = nullptr; }
        if (vbo_[f])       { vkDestroyBuffer(device_, vbo_[f], nullptr); vbo_[f] = VK_NULL_HANDLE; }
        if (vboMemory_[f]) { vkFreeMemory(device_, vboMemory_[f], nullptr); vboMemory_[f] = VK_NULL_HANDLE; }
        vboVerts_[f] = 0;
    }
    if (pipeline_)   { vkDestroyPipeline(device_, pipeline_, nullptr); pipeline_ = VK_NULL_HANDLE; }
    if (pipelineLayout_) { vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr); pipelineLayout_ = VK_NULL_HANDLE; }
    if (descPool_)   { vkDestroyDescriptorPool(device_, descPool_, nullptr); descPool_ = VK_NULL_HANDLE; }
    if (setLayout_)  { vkDestroyDescriptorSetLayout(device_, setLayout_, nullptr); setLayout_ = VK_NULL_HANDLE; }
    if (atlasSampler_) { vkDestroySampler(device_, atlasSampler_, nullptr); atlasSampler_ = VK_NULL_HANDLE; }
    if (atlasView_)  { vkDestroyImageView(device_, atlasView_, nullptr); atlasView_ = VK_NULL_HANDLE; }
    if (atlasImage_) { vkDestroyImage(device_, atlasImage_, nullptr); atlasImage_ = VK_NULL_HANDLE; }
    if (atlasMemory_) { vkFreeMemory(device_, atlasMemory_, nullptr); atlasMemory_ = VK_NULL_HANDLE; }
}


// ── vk::RenderPassHook ─────────────────────────────────────────────────────

void TextAtlasPass::attach(const vk::PassHost& host) {
    instance_  = host.instance;
    physical_  = host.physical;
    device_    = host.device;
    queue_     = host.queue;
    cmdPool_   = host.commandPool;
    pass_      = host.renderPass;
    linearOut_ = host.linearSurface;
    assets_    = host.assets;
    caps_      = host.caps;
}

void TextAtlasPass::detach() {
    if (device_) cleanup();
    instance_ = VK_NULL_HANDLE;
    physical_ = VK_NULL_HANDLE;
    device_   = VK_NULL_HANDLE;
    queue_    = VK_NULL_HANDLE;
    cmdPool_  = VK_NULL_HANDLE;
    pass_     = VK_NULL_HANDLE;
    assets_   = nullptr;
}

// Pending glyph bakes (a per-size raster cache that saw a size it has no cells
// for) are finished HERE, before anything is recorded, so a new size needs no
// host code. Zero work when nothing is pending: one virtual call and an
// empty-set test. This frame's quads were laid out before the cells existed, so
// the glyph first appears on the next frame; see takeRedraw().
void TextAtlasPass::beginDraw() {
    if (autoBakeFont_ && autoBakeFont_->hasPendingBakes() &&
        autoBakeFont_->bakePending() > 0) {
        uploadAtlas(*autoBakeFont_);
        atlasBaked_ = true;
    }
}

void TextAtlasPass::upload(uint32_t frame, const float* data, size_t floats) {
    constexpr uint32_t kFloatsPerVert = TextFont::FLOATS_PER_VERT;
    uint32_t verts = static_cast<uint32_t>(floats / kFloatsPerVert);

    // The buffer grows to fit rather than the text being cut off. If the
    // allocation genuinely fails, fall back to whatever capacity survives —
    // rounded down to a whole number of quads, so the tail is a missing
    // glyph and never half of one.
    if (ready() && verts > 0) {
        if (!ensureVboCapacity(frame, verts))
            verts = vboVerts_[frame] -
                    vboVerts_[frame] % static_cast<uint32_t>(TextFont::VERTS_PER_GLYPH);
        if (vboMapped_[frame] && verts > 0)
            std::memcpy(vboMapped_[frame], data,
                        static_cast<size_t>(verts) * kFloatsPerVert * sizeof(float));
        else
            verts = 0;
    } else {
        verts = 0;
    }
    vertCount_ = verts;
}

} // namespace vce
