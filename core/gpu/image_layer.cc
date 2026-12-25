#include "image_layer.hh"
#include "vce_log.hh"
#include "vk_util.hh"
#include "vk_check.hh"
#include <algorithm>
#include <cmath>
#include <cstring>

#define LOG_TAG "ImageLayer"
#define LOGE(...) VCE_LOGE(LOG_TAG, __VA_ARGS__)
#define LOGI(...) VCE_LOGI(LOG_TAG, __VA_ARGS__)

bool ImageLayer::init(VkDevice device, VkPhysicalDevice physicalDevice,
                       AssetReader& assets, VkRenderPass renderPass,
                       VkCommandPool cmdPool, VkQueue queue,
                       OutputEncode encode) {
    device_         = device;
    physicalDevice_ = physicalDevice;
    assets_         = &assets;
    cmdPool_        = cmdPool;
    queue_          = queue;

    VkDescriptorSetLayoutBinding b{};
    b.binding         = 0;
    b.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo sli{};
    sli.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    sli.bindingCount = 1;
    sli.pBindings    = &b;
    VCE_VK_CHECK_OR(vkCreateDescriptorSetLayout(device_, &sli, nullptr, &descLayout_),
                    return false);

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxTextures};
    VkDescriptorPoolCreateInfo pci{};
    pci.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pci.poolSizeCount = 1;
    pci.pPoolSizes    = &ps;
    pci.maxSets       = kMaxTextures;
    VCE_VK_CHECK_OR(vkCreateDescriptorPool(device_, &pci, nullptr, &descPool_), return false);

    // ONE range covering both stages rather than two ranges sharing an offset:
    // the shaders declare a single push block each and Slang lays it out by
    // declaration order, so the C++ side must present it as one contiguous
    // thing to both stages or the offsets disagree.
    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcRange.offset     = 0;
    // dstX,Y,W,H, u0,v0,u1,v1, screenW,H  (vertex)
    // exposure, toneMode, white, clipWarn, whiteNits, headroom (fragment)
    // 64 bytes, half of the 128 Vulkan guarantees.
    pcRange.size       = sizeof(float) * 16;

    VkPipelineLayoutCreateInfo pli{};
    pli.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount         = 1;
    pli.pSetLayouts            = &descLayout_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges    = &pcRange;
    VCE_VK_CHECK_OR(vkCreatePipelineLayout(device_, &pli, nullptr, &pipelineLayout_),
                    return false);

    VkShaderModule vm = vce::vk::loadShaderModule(device_, *assets_, "shaders/image_vert.spv");
    VkShaderModule fm = vce::vk::loadShaderModule(device_, *assets_, "shaders/image_frag.spv");
    if (!vm || !fm) {
        LOGE("image layer shaders missing");
        if (vm) vkDestroyShaderModule(device_, vm, nullptr);
        if (fm) vkDestroyShaderModule(device_, fm, nullptr);
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;   stages[0].module = vm; stages[0].pName = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fm; stages[1].pName = "main";
    // Bake the swapchain's output encoding into the pipeline (OUTPUT_ENCODE in
    // shaders_src/output_encode.slang). Fixed for the pipeline's lifetime, so
    // this costs nothing per fragment. Must outlive the create call below.
    OutputEncodeSpec encodeSpec(encode);
    stages[1].pSpecializationInfo = encodeSpec.get();

    VkPipelineVertexInputStateCreateInfo   vi{}; vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia{}; ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo      vp{}; vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{}; rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo   ms{}; ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // Premultiplied-alpha blend, matching the overlay composite pass so
    // artwork/icons layer correctly under the vector/text UI on top.
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable         = VK_TRUE;
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp        = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.alphaBlendOp        = VK_BLEND_OP_ADD;
    ba.colorWriteMask      = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{}; cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1; cb.pAttachments = &ba;

    VkDynamicState dynSt[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{}; dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = 2; dy.pDynamicStates = dynSt;

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount          = 2; gpci.pStages = stages;
    gpci.pVertexInputState   = &vi; gpci.pInputAssemblyState = &ia;
    gpci.pViewportState      = &vp; gpci.pRasterizationState = &rs;
    gpci.pMultisampleState   = &ms; gpci.pColorBlendState    = &cb;
    gpci.pDynamicState       = &dy; gpci.layout = pipelineLayout_;
    gpci.renderPass          = renderPass; gpci.subpass = 0;
    const VkResult created =
        vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipeline_);
    vkDestroyShaderModule(device_, vm, nullptr);
    vkDestroyShaderModule(device_, fm, nullptr);
    if (!vce_vk_ok(created, "vkCreateGraphicsPipelines(image)", __FILE__, __LINE__)) {
        pipeline_ = VK_NULL_HANDLE;
        return false;
    }

    LOGI("ImageLayer ready");
    return true;
}

TextureHandle ImageLayer::create_texture(const uint8_t* rgba, uint32_t w, uint32_t h,
                                          bool mips, TextureFormat fmt) {
    if (!rgba || w == 0 || h == 0) return kInvalidTexture;

    // One place decides the VkFormat, used by BOTH the image and its view
    // below. They used to be two independent literals that happened to agree
    // -- a hazard that only surfaces much later, as a validation error.
    const VkFormat vkfmt = (fmt == TextureFormat::RGBA32F) ? VK_FORMAT_R32G32B32A32_SFLOAT
                         : (fmt == TextureFormat::RGBA16F) ? VK_FORMAT_R16G16B16A16_SFLOAT
                                                           : VK_FORMAT_R8G8B8A8_UNORM;

    // The first vkGetPhysicalDeviceFormatProperties call in this engine.
    // R8G8B8A8_UNORM is mandated by Vulkan, so nothing needed asking before;
    // the float formats are not equally guaranteed. R32G32B32A32_SFLOAT in
    // particular commonly lacks linear filtering, and sampling it with a
    // LINEAR sampler anyway is undefined behaviour, not a soft failure.
    VkFormatProperties fprops{};
    vkGetPhysicalDeviceFormatProperties(physicalDevice_, vkfmt, &fprops);
    const VkFormatFeatureFlags feats = fprops.optimalTilingFeatures;
    if (!(feats & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
        !(feats & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        LOGE("ImageLayer: format %d not sampleable with linear filtering here", (int)vkfmt);
        return kInvalidTexture;   // the caller degrades -- see TextureFormat
    }
    // Mip generation is a vkCmdBlitImage chain, which needs its own features.
    // Silently dropping to a single level beats refusing the upload.
    if (mips && (!(feats & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
                 !(feats & VK_FORMAT_FEATURE_BLIT_DST_BIT))) {
        LOGI("ImageLayer: format %d cannot blit; uploading without mips", (int)vkfmt);
        mips = false;
    }
    VkDeviceSize size = static_cast<VkDeviceSize>(w) * h * bytes_per_pixel(fmt);

    // Every allocation below funnels its failure through abandon(), which
    // frees whatever this call has created so far. `rec` is declared first so
    // the partial record is visible to it.
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    TextureRec rec{};
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    auto abandon = [&]() -> TextureHandle {
        if (cmd) vkFreeCommandBuffers(device_, cmdPool_, 1, &cmd);
        freeRec(rec);
        if (staging)    vkDestroyBuffer(device_, staging, nullptr);
        if (stagingMem) vkFreeMemory(device_, stagingMem, nullptr);
        return kInvalidTexture;
    };

    // Staging buffer (host-visible) holding the source pixels.
    {
        VkBufferCreateInfo bi{};
        bi.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size        = size;
        bi.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VCE_VK_CHECK_OR(vkCreateBuffer(device_, &bi, nullptr, &staging), return abandon());
        VkMemoryRequirements reqs{};
        vkGetBufferMemoryRequirements(device_, staging, &reqs);
        const uint32_t mem_type = vce::vk::findMemoryType(physicalDevice_, 
            reqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mem_type == UINT32_MAX) {
            LOGE("create_texture: no host-visible memory type for staging");
            return abandon();
        }
        VkMemoryAllocateInfo ai{};
        ai.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize  = reqs.size;
        ai.memoryTypeIndex = mem_type;
        VCE_VK_CHECK_OR(vkAllocateMemory(device_, &ai, nullptr, &stagingMem), return abandon());
        VCE_VK_CHECK_OR(vkBindBufferMemory(device_, staging, stagingMem, 0), return abandon());
        void* mapped = nullptr;
        VCE_VK_CHECK_OR(vkMapMemory(device_, stagingMem, 0, size, 0, &mapped), return abandon());
        std::memcpy(mapped, rgba, static_cast<size_t>(size));
        vkUnmapMemory(device_, stagingMem);
    }

    // Full mip chain (mips=true): for textures uploaded larger than they're
    // drawn (fullscreen-quality art shown as a thumbnail), raw bilinear
    // minification samples only 4 source texels per destination texel —
    // aliased/"crispy" thumbnails; a linear-filtered mip chain (generated
    // below via blits) fixes that at the sampler level. mips=false is for
    // callers whose decode size == draw size (e.g. grid tiles decoded to the
    // tile size): level 0 is the only level ever sampled, so the chain's
    // +33% VRAM and per-upload blit pass would buy nothing.
    uint32_t mipLevels = mips
        ? static_cast<uint32_t>(std::floor(std::log2((double)std::max(w, h)))) + 1
        : 1;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType     = VK_IMAGE_TYPE_2D;
    imgInfo.format        = vkfmt;
    imgInfo.extent        = {w, h, 1};
    imgInfo.mipLevels     = mipLevels;
    imgInfo.arrayLayers   = 1;
    imgInfo.samples       = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage         = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                             VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imgInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    VCE_VK_CHECK_OR(vkCreateImage(device_, &imgInfo, nullptr, &rec.image), return abandon());

    VkMemoryRequirements imgReqs{};
    vkGetImageMemoryRequirements(device_, rec.image, &imgReqs);
    const uint32_t img_type = vce::vk::findMemoryType(physicalDevice_, imgReqs.memoryTypeBits,
                                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (img_type == UINT32_MAX) {
        LOGE("create_texture: no device-local memory type for the image");
        return abandon();
    }
    VkMemoryAllocateInfo imgAlloc{};
    imgAlloc.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    imgAlloc.allocationSize  = imgReqs.size;
    imgAlloc.memoryTypeIndex = img_type;
    VCE_VK_CHECK_OR(vkAllocateMemory(device_, &imgAlloc, nullptr, &rec.memory), return abandon());
    VCE_VK_CHECK_OR(vkBindImageMemory(device_, rec.image, rec.memory, 0), return abandon());

    // View/sampler/descriptor set BEFORE submitting any GPU work: the only
    // fallible step (descriptor pool exhaustion) then happens while nothing
    // is in flight, so the failure path can destroy everything immediately.
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image            = rec.image;
    viewInfo.viewType         = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format           = vkfmt;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1};
    VCE_VK_CHECK_OR(vkCreateImageView(device_, &viewInfo, nullptr, &rec.view), return abandon());

    VkSamplerCreateInfo sampInfo{};
    sampInfo.sType        = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampInfo.magFilter    = VK_FILTER_LINEAR;
    sampInfo.minFilter    = VK_FILTER_LINEAR;
    sampInfo.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampInfo.minLod       = 0.0f;
    sampInfo.maxLod       = (float)mipLevels;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VCE_VK_CHECK_OR(vkCreateSampler(device_, &sampInfo, nullptr, &rec.sampler), return abandon());

    VkDescriptorSetAllocateInfo dsAlloc{};
    dsAlloc.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAlloc.descriptorPool     = descPool_;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts        = &descLayout_;
    if (vkAllocateDescriptorSets(device_, &dsAlloc, &rec.descSet) != VK_SUCCESS) {
        LOGE("create_texture: descriptor pool exhausted (max %u textures live)", kMaxTextures);
        return abandon();
    }

    VkDescriptorImageInfo ii{rec.sampler, rec.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr{};
    wr.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet          = rec.descSet;
    wr.descriptorCount = 1;
    wr.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo      = &ii;
    vkUpdateDescriptorSets(device_, 1, &wr, 0, nullptr);

    // One-shot upload: UNDEFINED -> TRANSFER_DST -> copy -> SHADER_READ_ONLY.
    VkCommandBufferAllocateInfo cbAlloc{};
    cbAlloc.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAlloc.commandPool        = cmdPool_;
    cbAlloc.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VCE_VK_CHECK_OR(vkAllocateCommandBuffers(device_, &cbAlloc, &cmd), return abandon());

    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VCE_VK_CHECK_OR(vkBeginCommandBuffer(cmd, &begin), return abandon());

    // All mip levels start UNDEFINED -> TRANSFER_DST (level 0 gets the copy
    // below; the rest are blit destinations in the mip-chain loop).
    VkImageMemoryBarrier toDst{};
    toDst.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toDst.oldLayout        = VK_IMAGE_LAYOUT_UNDEFINED;
    toDst.newLayout        = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toDst.image            = rec.image;
    toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1};
    toDst.srcAccessMask    = 0;
    toDst.dstAccessMask    = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &toDst);

    VkBufferImageCopy region{};
    region.bufferOffset      = 0;
    region.bufferRowLength   = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource  = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset       = {0, 0, 0};
    region.imageExtent       = {w, h, 1};
    vkCmdCopyBufferToImage(cmd, staging, rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    // Blit level i-1 -> level i (linear filter = box-ish downsample), one
    // level at a time. Each source level is transitioned to TRANSFER_SRC
    // right before its blit, then to SHADER_READ_ONLY once no longer needed.
    int32_t mipW = static_cast<int32_t>(w), mipH = static_cast<int32_t>(h);
    for (uint32_t level = 1; level < mipLevels; level++) {
        VkImageMemoryBarrier srcBarrier{};
        srcBarrier.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        srcBarrier.oldLayout        = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        srcBarrier.newLayout        = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        srcBarrier.image            = rec.image;
        srcBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0, 1};
        srcBarrier.srcAccessMask    = VK_ACCESS_TRANSFER_WRITE_BIT;
        srcBarrier.dstAccessMask    = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &srcBarrier);

        int32_t nextW = std::max(mipW / 2, 1), nextH = std::max(mipH / 2, 1);
        VkImageBlit blit{};
        blit.srcOffsets[0] = {0, 0, 0};
        blit.srcOffsets[1] = {mipW, mipH, 1};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1};
        blit.dstOffsets[0] = {0, 0, 0};
        blit.dstOffsets[1] = {nextW, nextH, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
        vkCmdBlitImage(cmd, rec.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

        VkImageMemoryBarrier srcToRead{};
        srcToRead.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        srcToRead.oldLayout        = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        srcToRead.newLayout        = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        srcToRead.image            = rec.image;
        srcToRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0, 1};
        srcToRead.srcAccessMask    = VK_ACCESS_TRANSFER_READ_BIT;
        srcToRead.dstAccessMask    = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &srcToRead);

        mipW = nextW; mipH = nextH;
    }

    // The last level was only ever a blit destination (still TRANSFER_DST).
    VkImageMemoryBarrier lastToRead{};
    lastToRead.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    lastToRead.oldLayout        = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    lastToRead.newLayout        = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    lastToRead.image            = rec.image;
    lastToRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mipLevels - 1, 1, 0, 1};
    lastToRead.srcAccessMask    = VK_ACCESS_TRANSFER_WRITE_BIT;
    lastToRead.dstAccessMask    = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &lastToRead);

    VCE_VK_CHECK_OR(vkEndCommandBuffer(cmd), return abandon());

    // Fenced submit, no queue idle: same-queue submission order already
    // guarantees this upload completes before any later frame's command
    // buffer samples the texture, so nothing needs to block here. The
    // command buffer + staging memory retire via collectGarbage() once the
    // fence signals. (The old vkQueueWaitIdle here stalled the whole GPU
    // once per grid tile while scrolling.)
    PendingUpload pu{};
    pu.cmd        = cmd;
    pu.staging    = staging;
    pu.stagingMem = stagingMem;
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VCE_VK_CHECK_OR(vkCreateFence(device_, &fci, nullptr, &pu.fence), return abandon());

    VkSubmitInfo submit{};
    submit.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers    = &cmd;
    if (!vce_vk_ok(vkQueueSubmit(queue_, 1, &submit, pu.fence),
                   "vkQueueSubmit(texture upload)", __FILE__, __LINE__)) {
        vkDestroyFence(device_, pu.fence, nullptr);
        return abandon();
    }
    pendingUploads_.push_back(pu);

    // Opportunistically reap any earlier uploads whose fences have signaled
    // (queueDrained=false: retired textures wait for the frame fence).
    collectGarbage(false);

    TextureHandle handle = nextHandle_++;
    textures_[handle] = rec;
    return handle;
}

void ImageLayer::destroy_texture(TextureHandle handle) {
    auto it = textures_.find(handle);
    if (it == textures_.end()) return;
    // Only unlink: recordComposite() can no longer bind it, but a previous
    // frame's command buffer may still be executing with its descriptor set
    // bound — actual destruction is deferred to collectGarbage(true), which
    // Renderer::draw() calls right after proving the previous frame finished
    // (its frame-fence wait). Replaces a per-destroy vkQueueWaitIdle.
    pendingDestroy_.push_back(it->second);
    textures_.erase(it);
}

void ImageLayer::freeRec(const TextureRec& rec) {
    if (rec.descSet) vkFreeDescriptorSets(device_, descPool_, 1, &rec.descSet);
    if (rec.sampler) vkDestroySampler(device_, rec.sampler, nullptr);
    if (rec.view)    vkDestroyImageView(device_, rec.view, nullptr);
    if (rec.image)   vkDestroyImage(device_, rec.image, nullptr);
    if (rec.memory)  vkFreeMemory(device_, rec.memory, nullptr);
}

void ImageLayer::collectGarbage(bool queueDrained) {
    if (device_ == VK_NULL_HANDLE) return;

    // Upload staging: safe to free as soon as its own fence signals.
    for (size_t i = 0; i < pendingUploads_.size(); ) {
        PendingUpload& pu = pendingUploads_[i];
        if (vkGetFenceStatus(device_, pu.fence) == VK_SUCCESS) {
            vkFreeCommandBuffers(device_, cmdPool_, 1, &pu.cmd);
            vkDestroyBuffer(device_, pu.staging, nullptr);
            vkFreeMemory(device_, pu.stagingMem, nullptr);
            vkDestroyFence(device_, pu.fence, nullptr);
            pendingUploads_[i] = pendingUploads_.back();
            pendingUploads_.pop_back();
        } else {
            i++;
        }
    }

    // Retired textures: only when the caller has proven every previously
    // submitted command buffer (which may still bind them) has finished.
    if (queueDrained) {
        for (const TextureRec& rec : pendingDestroy_) freeRec(rec);
        pendingDestroy_.clear();
    }
}

void ImageLayer::recordComposite(VkCommandBuffer cmd, const std::vector<ImageDraw>& draws,
                                  uint32_t screenW, uint32_t screenH) {
    if (!ready() || draws.empty()) return;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    VkViewport vp{0.0f, 0.0f, (float)screenW, (float)screenH, 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &vp);

    for (const ImageDraw& d : draws) {
        auto it = textures_.find(d.tex);
        if (it == textures_.end()) continue;

        VkRect2D scissor;
        if (d.hasClip) {
            int32_t sx = (int32_t)d.clipX, sy = (int32_t)d.clipY;
            uint32_t sw = (uint32_t)d.clipW, sh = (uint32_t)d.clipH;
            scissor = {{sx, sy}, {sw, sh}};
        } else {
            scissor = {{0, 0}, {screenW, screenH}};
        }
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_,
                                0, 1, &it->second.descSet, 0, nullptr);

        // Order and count must match the cbuffer PC block in BOTH
        // image_vert.slang and image_frag.slang. See the comment there.
        float pc[16] = {d.x, d.y, d.w, d.h, d.u0, d.v0, d.u1, d.v1,
                        (float)screenW, (float)screenH,
                        d.exposure, d.toneMode, d.white, d.clipWarn,
                        d.whiteNits, d.headroom};
        vkCmdPushConstants(cmd, pipelineLayout_,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(pc), pc);
        vkCmdDraw(cmd, 4, 1, 0, 0);
    }
}

void ImageLayer::cleanup() {
    if (device_ == VK_NULL_HANDLE) return;
    // Caller (Renderer::cleanup) has already vkDeviceWaitIdle'd, so every
    // pending upload fence is signaled and no command buffer can still
    // reference a retired texture — drain both lists unconditionally.
    for (PendingUpload& pu : pendingUploads_) {
        vkFreeCommandBuffers(device_, cmdPool_, 1, &pu.cmd);
        vkDestroyBuffer(device_, pu.staging, nullptr);
        vkFreeMemory(device_, pu.stagingMem, nullptr);
        vkDestroyFence(device_, pu.fence, nullptr);
    }
    pendingUploads_.clear();
    for (const TextureRec& rec : pendingDestroy_) freeRec(rec);
    pendingDestroy_.clear();
    for (auto& [handle, rec] : textures_) freeRec(rec);
    textures_.clear();

    if (pipeline_)       vkDestroyPipeline(device_, pipeline_, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    if (descPool_)       vkDestroyDescriptorPool(device_, descPool_, nullptr);
    if (descLayout_)     vkDestroyDescriptorSetLayout(device_, descLayout_, nullptr);

    // Reset to the default-constructed state. Copy assignment is deleted on
    // purpose (this type owns handles), so this is explicit rather than
    // `*this = ImageLayer{}`.
    device_         = VK_NULL_HANDLE;
    physicalDevice_ = VK_NULL_HANDLE;
    assets_         = nullptr;
    cmdPool_        = VK_NULL_HANDLE;
    queue_          = VK_NULL_HANDLE;
    descLayout_     = VK_NULL_HANDLE;
    descPool_       = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    pipeline_       = VK_NULL_HANDLE;
    nextHandle_     = 1;
}
