#include "overlay.hh"
#include "vce_log.hh"
#include "vk_util.hh"
#include "vk_check.hh"
#include <cstring>
#include <cmath>
#include <vector>

#define LOG_TAG "OverlayRasterizer"
#define LOGE(...) VCE_LOGE(LOG_TAG, __VA_ARGS__)
#define LOGI(...) VCE_LOGI(LOG_TAG, __VA_ARGS__)

bool OverlayRasterizer::init(VkDevice device, VkPhysicalDevice physicalDevice,
                             AssetReader& assets, VkRenderPass renderPass,
                             uint32_t width, uint32_t height,
                             OutputEncode encode) {
    encode_         = encode;
    device_         = device;
    physicalDevice_ = physicalDevice;
    assets_         = &assets;
    width_          = width;
    height_         = height;

    if (!createDescriptorLayoutAndPool()) return false;
    if (!createComputePipelines()) return false;
    if (!createCompositePipeline(renderPass)) return false;
    // Buffers / output image / descriptor writes are deferred to
    // ensureResources_() — see init()'s comment in overlay.hh.
    LOGI("OverlayRasterizer ready (%ux%u, resources on demand)", width_, height_);
    return true;
}

bool OverlayRasterizer::ensureResources_() {
    if (resourcesReady_) return true;
    if (!createBuffers()) return false;
    if (!createOutputImage()) return false;
    if (!writeDescriptors()) return false;
    updateCompositeImageDescriptor();
    firstRun_    = true;
    curvesDirty_ = true;
    resourcesReady_ = true;
    LOGI("OverlayRasterizer resources allocated (%ux%u)", width_, height_);
    return true;
}

bool OverlayRasterizer::createDescriptorLayoutAndPool() {
    VkDescriptorSetLayoutBinding bindings[4]{};
    for (int i = 0; i < 4; i++) {
        bindings[i].binding         = i;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[i].descriptorType  = (i == 2) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                               : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }

    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 4;
    layoutInfo.pBindings    = bindings;
    VCE_VK_CHECK_OR(vkCreateDescriptorSetLayout(device_, &layoutInfo, nullptr, &descLayout_),
                    return false);

    VkDescriptorPoolSize poolSizes[2]{};
    poolSizes[0].type            = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    poolSizes[0].descriptorCount = 3;
    poolSizes[1].type            = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    poolSizes[1].descriptorCount = 1;

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes    = poolSizes;
    poolInfo.maxSets       = 1;
    VCE_VK_CHECK_OR(vkCreateDescriptorPool(device_, &poolInfo, nullptr, &descPool_),
                    return false);

    VkDescriptorSetAllocateInfo allocInfo{};
    allocInfo.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocInfo.descriptorPool     = descPool_;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts        = &descLayout_;
    VCE_VK_CHECK_OR(vkAllocateDescriptorSets(device_, &allocInfo, &descSet_),
                    return false);
    return true;
}

bool OverlayRasterizer::createBuffers() {
    const VkDeviceSize curveBufferSize =
        static_cast<VkDeviceSize>(MAX_CURVES) * CURVE_FLOATS * sizeof(float);

    VkBufferCreateInfo cbInfo{};
    cbInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    cbInfo.size        = curveBufferSize;
    cbInfo.usage       = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    cbInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VCE_VK_CHECK_OR(vkCreateBuffer(device_, &cbInfo, nullptr, &curveBuffer_), return false);

    VkMemoryRequirements cbReqs{};
    vkGetBufferMemoryRequirements(device_, curveBuffer_, &cbReqs);
    const uint32_t mem_type = vce::vk::findMemoryType(physicalDevice_, cbReqs.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mem_type == UINT32_MAX) {
        LOGE("overlay: no host-visible memory type for the curve buffer");
        return false;
    }
    VkMemoryAllocateInfo cbAlloc{};
    cbAlloc.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    cbAlloc.allocationSize  = cbReqs.size;
    cbAlloc.memoryTypeIndex = mem_type;
    VCE_VK_CHECK_OR(vkAllocateMemory(device_, &cbAlloc, nullptr, &curveBufferMemory_),
                    return false);
    VCE_VK_CHECK_OR(vkBindBufferMemory(device_, curveBuffer_, curveBufferMemory_, 0),
                    return false);
    VCE_VK_CHECK_OR(vkMapMemory(device_, curveBufferMemory_, 0, curveBufferSize, 0,
                                &curveBufferMapped_),
                    return false);
    std::memset(curveBufferMapped_, 0, static_cast<size_t>(curveBufferSize));

    return createTileRowBuffers();
}

bool OverlayRasterizer::createTileRowBuffers() {
    const uint32_t tileCountX = (width_  + TILE_SIZE - 1) / TILE_SIZE;
    const uint32_t tileCountY = (height_ + TILE_SIZE - 1) / TILE_SIZE;

    auto makeDeviceBuffer = [&](VkDeviceSize size, VkBuffer& buf, VkDeviceMemory& mem) {
        VkBufferCreateInfo bi{};
        bi.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size        = size;
        bi.usage       = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VCE_VK_CHECK_OR(vkCreateBuffer(device_, &bi, nullptr, &buf), return false);
        VkMemoryRequirements reqs{};
        vkGetBufferMemoryRequirements(device_, buf, &reqs);
        const uint32_t type = vce::vk::findMemoryType(physicalDevice_, reqs.memoryTypeBits,
                                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) {
            LOGE("overlay: no device-local memory type for a tile buffer");
            return false;
        }
        VkMemoryAllocateInfo ai{};
        ai.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize  = reqs.size;
        ai.memoryTypeIndex = type;
        VCE_VK_CHECK_OR(vkAllocateMemory(device_, &ai, nullptr, &mem), return false);
        VCE_VK_CHECK_OR(vkBindBufferMemory(device_, buf, mem, 0), return false);
        return true;
    };

    if (!makeDeviceBuffer(static_cast<VkDeviceSize>(tileCountX) * tileCountY * TILE_STRIDE_U32 * sizeof(uint32_t),
                          tileBuffer_, tileBufferMemory_))
        return false;
    // + one trailing counter per tile-row (see tiling.slang)
    return makeDeviceBuffer((static_cast<VkDeviceSize>(tileCountX) * tileCountY * WIND_STRIDE_U32 + tileCountY) * sizeof(uint32_t),
                            rowBuffer_, rowBufferMemory_);
}

bool OverlayRasterizer::createOutputImage() {
    VkImageCreateInfo imgInfo{};
    imgInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType     = VK_IMAGE_TYPE_2D;
    imgInfo.format        = VK_FORMAT_R8G8B8A8_UNORM;
    imgInfo.extent        = {width_, height_, 1};
    imgInfo.mipLevels     = 1;
    imgInfo.arrayLayers   = 1;
    imgInfo.samples       = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage         = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imgInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    VCE_VK_CHECK_OR(vkCreateImage(device_, &imgInfo, nullptr, &outputImage_), return false);

    VkMemoryRequirements imgReqs{};
    vkGetImageMemoryRequirements(device_, outputImage_, &imgReqs);
    const uint32_t img_type = vce::vk::findMemoryType(physicalDevice_, imgReqs.memoryTypeBits,
                                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (img_type == UINT32_MAX) {
        LOGE("overlay: no device-local memory type for the overlay image");
        return false;
    }
    VkMemoryAllocateInfo imgAlloc{};
    imgAlloc.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    imgAlloc.allocationSize  = imgReqs.size;
    imgAlloc.memoryTypeIndex = img_type;
    VCE_VK_CHECK_OR(vkAllocateMemory(device_, &imgAlloc, nullptr, &outputImageMemory_),
                    return false);
    VCE_VK_CHECK_OR(vkBindImageMemory(device_, outputImage_, outputImageMemory_, 0),
                    return false);

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image            = outputImage_;
    viewInfo.viewType         = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format           = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VCE_VK_CHECK_OR(vkCreateImageView(device_, &viewInfo, nullptr, &outputImageView_),
                    return false);

    VkSamplerCreateInfo sampInfo{};
    sampInfo.sType        = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampInfo.magFilter    = VK_FILTER_NEAREST;
    sampInfo.minFilter    = VK_FILTER_NEAREST;
    sampInfo.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VCE_VK_CHECK_OR(vkCreateSampler(device_, &sampInfo, nullptr, &outputSampler_),
                    return false);
    return true;
}

bool OverlayRasterizer::createComputePipelines() {
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushRange.offset     = 0;
    pushRange.size       = sizeof(uint32_t) * 8;   // tiling.slang's block (coverage uses the first 7)

    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount         = 1;
    layoutInfo.pSetLayouts            = &descLayout_;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges    = &pushRange;
    VCE_VK_CHECK_OR(vkCreatePipelineLayout(device_, &layoutInfo, nullptr, &computePipelineLayout_),
                    return false);

    VkShaderModule tilingShader   = vce::vk::loadShaderModule(device_, *assets_, "shaders/tiling.spv");
    VkShaderModule coverageShader = vce::vk::loadShaderModule(device_, *assets_, "shaders/coverage.spv");
    if (!tilingShader || !coverageShader) {
        LOGE("overlay compute shaders missing");
        if (tilingShader) vkDestroyShaderModule(device_, tilingShader, nullptr);
        if (coverageShader) vkDestroyShaderModule(device_, coverageShader, nullptr);
        return false;
    }

    VkComputePipelineCreateInfo infos[2]{};
    for (int i = 0; i < 2; i++) {
        infos[i].sType       = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        infos[i].layout      = computePipelineLayout_;
        infos[i].stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        infos[i].stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        infos[i].stage.pName = "main";
    }
    infos[0].stage.module = tilingShader;
    infos[1].stage.module = coverageShader;
    VkPipeline pipelines[2]{};
    const VkResult created =
        vkCreateComputePipelines(device_, VK_NULL_HANDLE, 2, infos, nullptr, pipelines);
    vkDestroyShaderModule(device_, tilingShader,   nullptr);
    vkDestroyShaderModule(device_, coverageShader, nullptr);
    if (!vce_vk_ok(created, "vkCreateComputePipelines", __FILE__, __LINE__)) {
        // vkCreateComputePipelines writes VK_NULL_HANDLE for failed entries.
        if (pipelines[0]) vkDestroyPipeline(device_, pipelines[0], nullptr);
        if (pipelines[1]) vkDestroyPipeline(device_, pipelines[1], nullptr);
        return false;
    }
    tilingPipeline_   = pipelines[0];
    coveragePipeline_ = pipelines[1];
    return true;
}

bool OverlayRasterizer::writeDescriptors() {
    const VkDeviceSize curveBufferSize =
        static_cast<VkDeviceSize>(MAX_CURVES) * CURVE_FLOATS * sizeof(float);
    const uint32_t tileCountX = (width_  + TILE_SIZE - 1) / TILE_SIZE;
    const uint32_t tileCountY = (height_ + TILE_SIZE - 1) / TILE_SIZE;
    const VkDeviceSize tileBufferSize =
        static_cast<VkDeviceSize>(tileCountX) * tileCountY * TILE_STRIDE_U32 * sizeof(uint32_t);
    const VkDeviceSize rowBufferSize =   // + the per-row counters (see tiling.slang)
        (static_cast<VkDeviceSize>(tileCountX) * tileCountY * WIND_STRIDE_U32 + tileCountY) * sizeof(uint32_t);

    VkDescriptorBufferInfo curveDesc{curveBuffer_, 0, curveBufferSize};
    VkDescriptorBufferInfo tileDesc {tileBuffer_,  0, tileBufferSize};
    VkDescriptorBufferInfo rowDesc  {rowBuffer_,   0, rowBufferSize};
    VkDescriptorImageInfo  imageDesc{VK_NULL_HANDLE, outputImageView_, VK_IMAGE_LAYOUT_GENERAL};

    VkWriteDescriptorSet writes[4]{};
    for (int i = 0; i < 4; i++) {
        writes[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet          = descSet_;
        writes[i].dstBinding      = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[0].pBufferInfo = &curveDesc;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[1].pBufferInfo = &tileDesc;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;  writes[2].pImageInfo  = &imageDesc;
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; writes[3].pBufferInfo = &rowDesc;
    vkUpdateDescriptorSets(device_, 4, writes, 0, nullptr);
    return true;
}

bool OverlayRasterizer::createCompositePipeline(VkRenderPass renderPass) {
    // Descriptor: combined image sampler of the overlay image (fragment stage).
    VkDescriptorSetLayoutBinding b{};
    b.binding         = 0;
    b.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo sli{};
    sli.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    sli.bindingCount = 1;
    sli.pBindings    = &b;
    VCE_VK_CHECK_OR(vkCreateDescriptorSetLayout(device_, &sli, nullptr, &compSetLayout_),
                    return false);

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo pci{};
    pci.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.poolSizeCount = 1;
    pci.pPoolSizes    = &ps;
    pci.maxSets       = 1;
    VCE_VK_CHECK_OR(vkCreateDescriptorPool(device_, &pci, nullptr, &compPool_), return false);

    VkDescriptorSetAllocateInfo sa{};
    sa.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sa.descriptorPool     = compPool_;
    sa.descriptorSetCount = 1;
    sa.pSetLayouts        = &compSetLayout_;
    VCE_VK_CHECK_OR(vkAllocateDescriptorSets(device_, &sa, &compSet_), return false);

    updateCompositeImageDescriptor();

    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcRange.offset     = 0;
    pcRange.size       = sizeof(float) * 4;  // cosA, sinA, w, h

    VkPipelineLayoutCreateInfo pli{};
    pli.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount         = 1;
    pli.pSetLayouts            = &compSetLayout_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges    = &pcRange;
    VCE_VK_CHECK_OR(vkCreatePipelineLayout(device_, &pli, nullptr, &compLayout_), return false);

    VkShaderModule vm = vce::vk::loadShaderModule(device_, *assets_, "shaders/overlay_vert.spv");
    VkShaderModule fm = vce::vk::loadShaderModule(device_, *assets_, "shaders/overlay_frag.spv");
    if (!vm || !fm) {
        LOGE("overlay composite shaders missing");
        if (vm) vkDestroyShaderModule(device_, vm, nullptr);
        if (fm) vkDestroyShaderModule(device_, fm, nullptr);
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;   stages[0].module = vm; stages[0].pName = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fm; stages[1].pName = "main";
    // Bake the swapchain's output encoding in (OUTPUT_ENCODE, see
    // shaders_src/output_encode.slang). Must outlive the create call below.
    OutputEncodeSpec encodeSpec(encode_);
    stages[1].pSpecializationInfo = encodeSpec.get();

    VkPipelineVertexInputStateCreateInfo   vi{}; vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia{}; ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo      vp{}; vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{}; rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo   ms{}; ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // Premultiplied-alpha blend: dst = src + dst*(1-src.a)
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
    gpci.pDynamicState       = &dy; gpci.layout = compLayout_;
    gpci.renderPass          = renderPass; gpci.subpass = 0;
    const VkResult created =
        vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gpci, nullptr, &compPipeline_);
    vkDestroyShaderModule(device_, vm, nullptr);
    vkDestroyShaderModule(device_, fm, nullptr);
    if (!vce_vk_ok(created, "vkCreateGraphicsPipelines(overlay)", __FILE__, __LINE__)) {
        compPipeline_ = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

void OverlayRasterizer::updateCompositeImageDescriptor() {
    // Resources may not exist yet (lazy allocation) — nothing to point at.
    if (outputImageView_ == VK_NULL_HANDLE || compSet_ == VK_NULL_HANDLE) return;
    VkDescriptorImageInfo ii{outputSampler_, outputImageView_, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr{};
    wr.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet          = compSet_;
    wr.descriptorCount = 1;
    wr.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo      = &ii;
    vkUpdateDescriptorSets(device_, 1, &wr, 0, nullptr);
}

void OverlayRasterizer::resize(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return;              // minimized; keep old resources
    if (width == width_ && height == height_) return;
    if (!resourcesReady_) {
        // Nothing allocated yet — just track the size for whenever
        // ensureResources_() eventually runs.
        width_ = width;
        height_ = height;
        return;
    }

    if (outputSampler_)     vkDestroySampler(device_, outputSampler_, nullptr);
    if (outputImageView_)   vkDestroyImageView(device_, outputImageView_, nullptr);
    if (outputImage_)       vkDestroyImage(device_, outputImage_, nullptr);
    if (outputImageMemory_) vkFreeMemory(device_, outputImageMemory_, nullptr);
    outputSampler_ = VK_NULL_HANDLE; outputImageView_ = VK_NULL_HANDLE;
    outputImage_   = VK_NULL_HANDLE; outputImageMemory_ = VK_NULL_HANDLE;

    if (tileBuffer_)       vkDestroyBuffer(device_, tileBuffer_, nullptr);
    if (tileBufferMemory_) vkFreeMemory(device_, tileBufferMemory_, nullptr);
    if (rowBuffer_)        vkDestroyBuffer(device_, rowBuffer_, nullptr);
    if (rowBufferMemory_)  vkFreeMemory(device_, rowBufferMemory_, nullptr);
    tileBuffer_ = VK_NULL_HANDLE; tileBufferMemory_ = VK_NULL_HANDLE;
    rowBuffer_  = VK_NULL_HANDLE; rowBufferMemory_  = VK_NULL_HANDLE;

    width_ = width;
    height_ = height;

    if (!createTileRowBuffers() || !createOutputImage() || !writeDescriptors()) {
        // Cleanup destroys whatever exists; recordDispatch()/recordComposite()
        // stay no-ops until the host recreates the renderer at a sane size.
        resourcesReady_ = false;
        return;
    }
    updateCompositeImageDescriptor(); // rewires compSet_ to the new image

    // Buffers were recreated (fresh, unbound descriptors) and the image's
    // contents are undefined again — force a full re-dispatch next frame.
    firstRun_    = true;
    curvesDirty_ = true;
}

void OverlayRasterizer::uploadCurves(const float* curveData, uint32_t count) {
    if (count > MAX_CURVES) count = MAX_CURVES;
    if (count > 0) ensureResources_();
    
    size_t newSize = static_cast<size_t>(count) * CURVE_FLOATS;
    bool changed = (newSize != lastCurves_.size());
    if (!changed && newSize > 0) {
        changed = (std::memcmp(lastCurves_.data(), curveData, newSize * sizeof(float)) != 0);
    }
    
    if (changed) {
        lastCurves_.assign(curveData, curveData + newSize);
        curvesDirty_ = true;
        // Detect winding curves (types 4/5/6) so the coverage pass can skip its
        // per-pixel tile-row scan entirely when the scene has none.
        hasWinding_ = 0;
        for (uint32_t i = 0; i < count; i++) {
            if (static_cast<uint32_t>(curveData[i * CURVE_FLOATS + 0]) >= 4u) {
                hasWinding_ = 1;
                break;
            }
        }
        if (count > 0 && curveBufferMapped_) {
            std::memcpy(curveBufferMapped_, curveData, newSize * sizeof(float));
        }
    }
    curveCount_ = count;
}

bool OverlayRasterizer::setGpuTiming(bool on, uint32_t queueFamily) {
    if (!on) {
        if (queryPool_) { vkDestroyQueryPool(device_, queryPool_, nullptr); queryPool_ = VK_NULL_HANDLE; }
        return true;
    }
    if (queryPool_) return true;
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &n, nullptr);
    std::vector<VkQueueFamilyProperties> fam(n);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &n, fam.data());
    if (queueFamily >= n || fam[queueFamily].timestampValidBits == 0) return false;
    timestampBits_ = fam[queueFamily].timestampValidBits;
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physicalDevice_, &props);
    timestampNs_ = props.limits.timestampPeriod;
    VkQueryPoolCreateInfo qi{};
    qi.sType      = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qi.queryType  = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = 4;   // start, after tiling, after coverage, after composite
    VCE_VK_CHECK_OR(vkCreateQueryPool(device_, &qi, nullptr, &queryPool_), return false);
    return true;
}

OverlayGpuTimes OverlayRasterizer::gpuTimes() {
    if (!queryPool_ || !timedFrame_) return lastTimes_;
    uint64_t r[4][2] = {};
    const VkResult res = vkGetQueryPoolResults(device_, queryPool_, 0, 4, sizeof(r), r, sizeof(r[0]),
                                               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (res != VK_SUCCESS) return lastTimes_;   // VK_NOT_READY: frame still in flight
    for (auto& q : r) if (!q[1]) return lastTimes_;
    auto ms = [&](int a, int b) {
        uint64_t d = r[b][0] - r[a][0];
        if (timestampBits_ < 64) d &= (uint64_t(1) << timestampBits_) - 1;
        return double(d) * double(timestampNs_) * 1e-6;
    };
    lastTimes_.valid       = true;
    lastTimes_.tilingMs    = ms(0, 1);
    lastTimes_.coverageMs  = ms(1, 2);
    lastTimes_.compositeMs = ms(2, 3);
    return lastTimes_;
}

void OverlayRasterizer::recordDispatch(VkCommandBuffer cmd) {
    timedNow_ = false;
    if (!ready() || !resourcesReady_) return;
    if (!curvesDirty_) return;
    curvesDirty_ = false;
    timedFrame_ = timedNow_ = queryPool_ != VK_NULL_HANDLE;
    if (timedNow_) {
        vkCmdResetQueryPool(cmd, queryPool_, 0, 4);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool_, 0);
    }

    // outputImage: UNDEFINED -> GENERAL for compute writes (contents discarded;
    // the coverage pass rewrites every pixel each frame).
    VkImageMemoryBarrier toGeneral{};
    toGeneral.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toGeneral.oldLayout        = firstRun_ ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
    toGeneral.newLayout        = VK_IMAGE_LAYOUT_GENERAL;
    toGeneral.image            = outputImage_;
    toGeneral.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    toGeneral.srcAccessMask    = firstRun_ ? 0 : VK_ACCESS_SHADER_READ_BIT;
    toGeneral.dstAccessMask    = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, firstRun_ ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &toGeneral);
    firstRun_ = false;

    const uint32_t tileCountX = (width_  + TILE_SIZE - 1) / TILE_SIZE;
    const uint32_t tileCountY = (height_ + TILE_SIZE - 1) / TILE_SIZE;
    uint32_t pushData[8] = {width_, height_, curveCount_, tileCountX, tileCountY, hasWinding_, edgeGrid_, 0u};

    if (curveCount_ == 0) {
        // Nothing to rasterize: the coverage pass would write (0,0,0,0) to every
        // pixel (no curve, no winding), so clear the image instead of running it.
        const VkClearColorValue zero{};
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, outputImage_, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
        if (timedNow_) {
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_, 1);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_, 2);
        }
        VkImageMemoryBarrier clearToRead{};
        clearToRead.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        clearToRead.oldLayout        = VK_IMAGE_LAYOUT_GENERAL;
        clearToRead.newLayout        = VK_IMAGE_LAYOUT_GENERAL;
        clearToRead.image            = outputImage_;
        clearToRead.subresourceRange = rng;
        clearToRead.srcAccessMask    = VK_ACCESS_TRANSFER_WRITE_BIT;
        clearToRead.dstAccessMask    = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &clearToRead);
        return;
    }

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            computePipelineLayout_, 0, 1, &descSet_, 0, nullptr);

    // Reset the per-cell counters (and per-row counters) with the tiling shader's
    // clear mode: one uint per cell instead of filling the whole 41 MB buffers.
    // The winding buffer is only read by coverage when the scene has winding curves.
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tilingPipeline_);
    vkCmdPushConstants(cmd, computePipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pushData), pushData);
    vkCmdDispatch(cmd, (tileCountX * tileCountY + 63) / 64, 1, 1);
    {
        VkBufferMemoryBarrier bb[2]{};
        bb[0].sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bb[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        bb[0].buffer        = tileBuffer_; bb[0].size = VK_WHOLE_SIZE;
        bb[1] = bb[0]; bb[1].buffer = rowBuffer_;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 2, bb, 0, nullptr);
    }

    pushData[7] = 1u;   // assign mode
    vkCmdPushConstants(cmd, computePipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pushData), pushData);
    vkCmdDispatch(cmd, (curveCount_ + 63) / 64, 1, 1);
    {
        VkBufferMemoryBarrier bb[2]{};
        bb[0].sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bb[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bb[0].buffer        = tileBuffer_; bb[0].size = VK_WHOLE_SIZE;
        bb[1] = bb[0]; bb[1].buffer = rowBuffer_;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 2, bb, 0, nullptr);
    }

    if (timedNow_) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_, 1);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, coveragePipeline_);
    vkCmdPushConstants(cmd, computePipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pushData), pushData);
    if (tileCountX > 0 && tileCountY > 0)
        vkCmdDispatch(cmd, tileCountX, tileCountY, 1);
    if (timedNow_) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_, 2);

    // Compute writes to outputImage_ must complete before the composite pass's
    // fragment shader reads it in this same command buffer, or the composite
    // can sample a partially-written frame (visible as a one-frame flash/tear
    // whenever the scene changes).
    VkImageMemoryBarrier toFragRead{};
    toFragRead.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toFragRead.oldLayout        = VK_IMAGE_LAYOUT_GENERAL;
    toFragRead.newLayout        = VK_IMAGE_LAYOUT_GENERAL;
    toFragRead.image            = outputImage_;
    toFragRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    toFragRead.srcAccessMask    = VK_ACCESS_SHADER_WRITE_BIT;
    toFragRead.dstAccessMask    = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toFragRead);
}

void OverlayRasterizer::recordComposite(VkCommandBuffer cmd, int rotation_deg) {
    if (!ready() || !resourcesReady_) return;
    VkViewport vp{0.0f, 0.0f, (float)width_, (float)height_, 0.0f, 1.0f};
    VkRect2D   sc{{0, 0}, {width_, height_}};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, compPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, compLayout_, 0, 1, &compSet_, 0, nullptr);

    // Sampling rotation is the inverse of the desired display rotation.
    float rad = float(rotation_deg) * 0.01745329252f;
    float pc[4] = {std::cos(rad), -std::sin(rad), (float)width_, (float)height_};
    vkCmdPushConstants(cmd, compLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);

    vkCmdDraw(cmd, 3, 1, 0, 0);
    if (timedNow_) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_, 3);
}

void OverlayRasterizer::cleanup() {
    if (device_ == VK_NULL_HANDLE) return;
    if (queryPool_) { vkDestroyQueryPool(device_, queryPool_, nullptr); queryPool_ = VK_NULL_HANDLE; }
    if (compPipeline_)   vkDestroyPipeline(device_, compPipeline_, nullptr);
    if (compLayout_)     vkDestroyPipelineLayout(device_, compLayout_, nullptr);
    if (compPool_)       vkDestroyDescriptorPool(device_, compPool_, nullptr);
    if (compSetLayout_)  vkDestroyDescriptorSetLayout(device_, compSetLayout_, nullptr);

    if (tilingPipeline_)        vkDestroyPipeline(device_, tilingPipeline_, nullptr);
    if (coveragePipeline_)      vkDestroyPipeline(device_, coveragePipeline_, nullptr);
    if (computePipelineLayout_) vkDestroyPipelineLayout(device_, computePipelineLayout_, nullptr);

    if (outputSampler_)   vkDestroySampler(device_, outputSampler_, nullptr);
    if (outputImageView_) vkDestroyImageView(device_, outputImageView_, nullptr);
    if (outputImage_)     vkDestroyImage(device_, outputImage_, nullptr);
    if (outputImageMemory_) vkFreeMemory(device_, outputImageMemory_, nullptr);

    if (curveBufferMapped_) { vkUnmapMemory(device_, curveBufferMemory_); curveBufferMapped_ = nullptr; }
    if (curveBuffer_)       vkDestroyBuffer(device_, curveBuffer_, nullptr);
    if (curveBufferMemory_) vkFreeMemory(device_, curveBufferMemory_, nullptr);
    if (tileBuffer_)        vkDestroyBuffer(device_, tileBuffer_, nullptr);
    if (tileBufferMemory_)  vkFreeMemory(device_, tileBufferMemory_, nullptr);
    if (rowBuffer_)         vkDestroyBuffer(device_, rowBuffer_, nullptr);
    if (rowBufferMemory_)   vkFreeMemory(device_, rowBufferMemory_, nullptr);

    if (descPool_)   vkDestroyDescriptorPool(device_, descPool_, nullptr);
    if (descLayout_) vkDestroyDescriptorSetLayout(device_, descLayout_, nullptr);

    // Reset to the default-constructed state. Copy assignment is deleted on
    // purpose (this type owns handles), so this is explicit rather than
    // `*this = OverlayRasterizer{}`.
    encode_                 = OutputEncode::Srgb;
    device_                 = VK_NULL_HANDLE;
    physicalDevice_         = VK_NULL_HANDLE;
    assets_                 = nullptr;
    width_                  = 0;
    height_                 = 0;
    curveCount_             = 0;
    hasWinding_             = 0;
    descLayout_             = VK_NULL_HANDLE;
    descPool_               = VK_NULL_HANDLE;
    descSet_                = VK_NULL_HANDLE;
    curveBuffer_            = VK_NULL_HANDLE;
    curveBufferMemory_      = VK_NULL_HANDLE;
    curveBufferMapped_      = nullptr;
    tileBuffer_             = VK_NULL_HANDLE;
    tileBufferMemory_       = VK_NULL_HANDLE;
    rowBuffer_              = VK_NULL_HANDLE;
    rowBufferMemory_        = VK_NULL_HANDLE;
    outputImage_            = VK_NULL_HANDLE;
    outputImageMemory_      = VK_NULL_HANDLE;
    outputImageView_        = VK_NULL_HANDLE;
    outputSampler_          = VK_NULL_HANDLE;
    computePipelineLayout_  = VK_NULL_HANDLE;
    tilingPipeline_         = VK_NULL_HANDLE;
    coveragePipeline_       = VK_NULL_HANDLE;
    compSetLayout_          = VK_NULL_HANDLE;
    compPool_               = VK_NULL_HANDLE;
    compSet_                = VK_NULL_HANDLE;
    compLayout_             = VK_NULL_HANDLE;
    compPipeline_           = VK_NULL_HANDLE;
    lastCurves_.clear();
    timedFrame_             = false;
    timedNow_               = false;
    lastTimes_              = OverlayGpuTimes{};
    curvesDirty_            = true;
    firstRun_               = true;
    resourcesReady_         = false;
}
