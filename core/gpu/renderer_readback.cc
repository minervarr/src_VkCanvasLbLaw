// Split from the original renderer.cc (2026-10-31). The public forwarders
// live in renderer_api.cc; this file owns one subsystem of the frame path.
#include "renderer_impl.hh"

bool Renderer::Impl::readbackLastFrame(std::vector<uint8_t>& rgba_out,
                                 uint32_t& out_w, uint32_t& out_h) {
    if (!device_ || device_lost_ || surface_lost_) return false;
    if (last_drawn_image_index_ >= swapchain_images_.size()) return false;

    // The contract is tightly packed RGBA8, PNG-ready with no swizzle, which
    // only holds for the SDR 8-bit target. Under an HDR swapchain the source
    // is FP16 or 10-bit-packed and the copy below would produce garbage — and
    // a PNG could not represent the luminance anyway. Capture pins SDR.
    if (output_.hdr) {
        LOGE("readbackLastFrame: unsupported under an HDR swapchain (target=%s, fmt=%d) — "
             "the PNG path requires the SDR 8-bit target",
             outputTargetName(output_.target), swapchain_format_);
        return false;
    }

    VkImage image = swapchain_images_[last_drawn_image_index_];

    const VkDeviceSize bytes = VkDeviceSize(width_) * height_ * 4;

    // Persistent host staging buffer (HOST_CACHED preferred: the CPU reads it
    // back, and uncached write-combined memory makes that read several times
    // slower). Reallocated only when the frame outgrows it.
    if (rb_buf_ == VK_NULL_HANDLE || rb_size_ < bytes) {
        if (rb_buf_ != VK_NULL_HANDLE &&
            !vce_vk_ok(vkQueueWaitIdle(queue_), "vkQueueWaitIdle(readback)", __FILE__, __LINE__))
            return false;
        destroyReadback();
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device_, &bi, nullptr, &rb_buf_) != VK_SUCCESS) { destroyReadback(); return false; }
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device_, rb_buf_, &req);
        const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        const VkMemoryPropertyFlags want[3] = {
            hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            hv | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT };
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = UINT32_MAX;
        for (VkMemoryPropertyFlags f : want) {
            ai.memoryTypeIndex = vce::vk::findMemoryType(physical_dev_, req.memoryTypeBits, f);
            if (ai.memoryTypeIndex != UINT32_MAX) { rb_coherent_ = (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0; break; }
        }
        if (ai.memoryTypeIndex == UINT32_MAX) {
            LOGE("readbackLastFrame: no host-visible memory type");
            destroyReadback();
            return false;
        }
        if (vkAllocateMemory(device_, &ai, nullptr, &rb_mem_) != VK_SUCCESS ||
            vkBindBufferMemory(device_, rb_buf_, rb_mem_, 0) != VK_SUCCESS ||
            vkMapMemory(device_, rb_mem_, 0, VK_WHOLE_SIZE, 0, &rb_mapped_) != VK_SUCCESS) {
            destroyReadback();
            return false;
        }
        rb_size_ = bytes;
    }
    if (rb_cmd_ == VK_NULL_HANDLE) {
        VkCommandBufferAllocateInfo cai{};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = cmd_pool_;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device_, &cai, &rb_cmd_) != VK_SUCCESS) { rb_cmd_ = VK_NULL_HANDLE; return false; }
    }
    if (rb_fence_ == VK_NULL_HANDLE) {
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(device_, &fci, nullptr, &rb_fence_) != VK_SUCCESS) { rb_fence_ = VK_NULL_HANDLE; return false; }
    }
    VkCommandBuffer cmd = rb_cmd_;
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS) return false;

    // One-shot recording: barrier image PRESENT_SRC -> TRANSFER_SRC, copy the
    // whole image to the buffer, barrier back to PRESENT_SRC. The first barrier
    // waits on every earlier write (the queue executes in submission order, so
    // no vkDeviceWaitIdle: only this submission's own fence is waited below).
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return false;

    auto barrier = [&](VkImageLayout from, VkImageLayout to,
                       VkAccessFlags src_access, VkAccessFlags dst_access,
                       VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        b.srcAccessMask = src_access;
        b.dstAccessMask = dst_access;
        vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    barrier(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;    // tightly packed
    region.bufferImageHeight = 0;
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageOffset = { 0, 0, 0 };
    region.imageExtent = { width_, height_, 1 };
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb_buf_, 1, &region);

    barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return false;

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (!vce_vk_ok(vkQueueSubmit(queue_, 1, &si, rb_fence_), "vkQueueSubmit(readback)", __FILE__, __LINE__))
        return false;
    const bool waited = vce_vk_ok(vkWaitForFences(device_, 1, &rb_fence_, VK_TRUE, UINT64_MAX),
                                  "vkWaitForFences(readback)", __FILE__, __LINE__);
    if (!waited) return false;   // fence left signaled-or-lost: destroyReadback() on teardown
    if (!vce_vk_ok(vkResetFences(device_, 1, &rb_fence_), "vkResetFences(readback)", __FILE__, __LINE__))
        return false;

    if (!rb_coherent_) {
        VkMappedMemoryRange r{};
        r.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        r.memory = rb_mem_;
        r.offset = 0;
        r.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(device_, 1, &r);
    }
    rgba_out.resize(size_t(bytes));
    std::memcpy(rgba_out.data(), rb_mapped_, size_t(bytes));

    out_w = width_;
    out_h = height_;
    return true;
}

void Renderer::Impl::destroyReadback() {
    if (!device_) return;
    if (rb_fence_) vkDestroyFence(device_, rb_fence_, nullptr);
    if (rb_cmd_ && cmd_pool_) vkFreeCommandBuffers(device_, cmd_pool_, 1, &rb_cmd_);
    if (rb_mapped_) vkUnmapMemory(device_, rb_mem_);
    if (rb_buf_) vkDestroyBuffer(device_, rb_buf_, nullptr);
    if (rb_mem_) vkFreeMemory(device_, rb_mem_, nullptr);
    rb_fence_ = VK_NULL_HANDLE; rb_cmd_ = VK_NULL_HANDLE; rb_mapped_ = nullptr;
    rb_buf_ = VK_NULL_HANDLE; rb_mem_ = VK_NULL_HANDLE; rb_size_ = 0; rb_coherent_ = true;
}
