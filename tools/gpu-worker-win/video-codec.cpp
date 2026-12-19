#include "vulkan-device.h"
#include "video-decoder.h"
#include <algorithm>
#include <dxgi.h>

namespace asb {

#define VIDEO_PROC(name) reinterpret_cast<PFN_##name>(deviceProc(device, #name))

struct VideoCodec::Resources {
    VkImage picture{}, references{};
    VkImageView pictureView{}, referenceView{};
    VkQueue graphics{}, video{};
    VkCommandPool pools[2]{};
    VkCommandBuffer commands[2]{};
    VkSemaphore handoff{};
    VkFence complete{};
    std::vector<VkDeviceMemory> memory;
    VkDeviceMemory streamMemory{};
    bool initialized = false, failed = false;
};

VideoCodec::VideoCodec(const VideoDevice &source) : host(source), device(source.device), deviceProc(source.deviceProc) {}

VideoCodec::~VideoCodec()
{
    if (!resources) return;
    auto &r = *resources;
    packer.reset();
    encoder.reset();
    decoder.reset();
    for (auto pool : r.pools) if (pool) VIDEO_PROC(vkDestroyCommandPool)(device, pool, nullptr);
    if (r.handoff) VIDEO_PROC(vkDestroySemaphore)(device, r.handoff, nullptr);
    if (r.complete) VIDEO_PROC(vkDestroyFence)(device, r.complete, nullptr);
    if (decodeQuery) VIDEO_PROC(vkDestroyQueryPool)(device, decodeQuery, nullptr);
    if (session) VIDEO_PROC(vkDestroyVideoSessionKHR)(device, session, nullptr);
    if (mapped) VIDEO_PROC(vkUnmapMemory)(device, r.streamMemory);
    if (bitstream) VIDEO_PROC(vkDestroyBuffer)(device, bitstream, nullptr);
    for (auto view : {r.pictureView, r.referenceView}) if (view) VIDEO_PROC(vkDestroyImageView)(device, view, nullptr);
    for (auto image : {r.picture, r.references}) if (image) VIDEO_PROC(vkDestroyImage)(device, image, nullptr);
    for (auto allocation : r.memory) VIDEO_PROC(vkFreeMemory)(device, allocation, nullptr);
}

HRESULT videoResult(VkResult status, UINT line)
{
    if (status == VK_SUCCESS) return S_OK;
    TraceLoggingWrite(vulkanDiagnostics, "VulkanFailure", TraceLoggingLevel(2),
        TraceLoggingString("VideoCodec", "Call"), TraceLoggingUInt32(line, "Line"),
        TraceLoggingInt32(static_cast<int>(status), "Result"));
    if (status == VK_ERROR_DEVICE_LOST) return DXGI_ERROR_DEVICE_REMOVED;
    if (status == VK_ERROR_OUT_OF_DEVICE_MEMORY || status == VK_ERROR_OUT_OF_HOST_MEMORY) return E_OUTOFMEMORY;
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT VideoCodec::open(NativeMemoryCharge *charge)
{
    if (resources || !capacity || !device || !deviceProc) return E_INVALIDARG;
    const bool encode = description.direction == VideoDirection::Encode;
    if (family == UINT_MAX || !VIDEO_PROC(vkCreateVideoSessionKHR) ||
        !VIDEO_PROC(vkDestroyVideoSessionKHR) || !VIDEO_PROC(vkGetVideoSessionMemoryRequirementsKHR) ||
        !VIDEO_PROC(vkBindVideoSessionMemoryKHR) || !VIDEO_PROC(vkCmdPipelineBarrier2KHR)) return DXGI_ERROR_UNSUPPORTED;
    resources = std::make_unique<Resources>();
    auto &r = *resources;
    VkVideoSessionCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR};
    info.queueFamilyIndex = family;
    info.pVideoProfile = &profile;
    info.pictureFormat = info.referencePictureFormat = pictureFormat;
    info.maxCodedExtent = extent;
    info.maxDpbSlots = slots;
    info.maxActiveReferencePictures = activeReferences;
    info.pStdHeaderVersion = &caps.stdHeaderVersion;
    auto status = VIDEO_PROC(vkCreateVideoSessionKHR)(device, &info, nullptr, &session);
    if (status != VK_SUCCESS) return videoResult(status);
    UINT count = 0;
    const auto requirements = VIDEO_PROC(vkGetVideoSessionMemoryRequirementsKHR);
    status = requirements(device, session, &count, nullptr);
    if (status != VK_SUCCESS) return videoResult(status);
    std::vector<VkVideoSessionMemoryRequirementsKHR> required(count, {VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR});
    std::vector<VkBindVideoSessionMemoryInfoKHR> bindings(count);
    r.memory.reserve(size_t(count) + 3);
    VkDeviceSize allocated = 0;
    const auto allocate = [&](const VkMemoryRequirements &req, VkMemoryPropertyFlags properties, VkDeviceMemory &memory) {
        for (UINT i = 0; i < host.memory.memoryTypeCount; ++i) {
            if (!(req.memoryTypeBits & (1u << i)) || (host.memory.memoryTypes[i].propertyFlags & properties) != properties)
                continue;
            VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            allocation.memoryTypeIndex = i;
            allocation.allocationSize = req.size;
            if (req.size > UINT64_MAX - allocated ||
                (charge && allocated + req.size > heapBytes && !charge->resize(allocated + req.size))) return E_OUTOFMEMORY;
            const auto result = VIDEO_PROC(vkAllocateMemory)(device, &allocation, nullptr, &memory);
            if (result != VK_SUCCESS) return videoResult(result);
            r.memory.push_back(memory);
            allocated += req.size;
            return S_OK;
        }
        return DXGI_ERROR_UNSUPPORTED;
    };
    if (count) {
        status = requirements(device, session, &count, required.data());
        if (status != VK_SUCCESS) return videoResult(status);
        for (UINT i = 0; i < count; ++i) {
            auto &bind = bindings[i];
            bind.sType = VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR;
            bind.memoryBindIndex = required[i].memoryBindIndex;
            bind.memorySize = required[i].memoryRequirements.size;
            auto hr = allocate(required[i].memoryRequirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, bind.memory);
            if (hr == DXGI_ERROR_UNSUPPORTED) hr = allocate(required[i].memoryRequirements, 0, bind.memory);
            if (FAILED(hr)) return hr;
        }
        status = VIDEO_PROC(vkBindVideoSessionMemoryKHR)(device, session, count, bindings.data());
        if (status != VK_SUCCESS) return videoResult(status);
    }
    const UINT families[] = {host.graphics, family};
    VkVideoProfileListInfoKHR profiles{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &profile};
    for (UINT i = 0; i < 2; ++i) {
        VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool.queueFamilyIndex = families[i];
        status = VIDEO_PROC(vkCreateCommandPool)(device, &pool, nullptr, &r.pools[i]);
        if (status != VK_SUCCESS) return videoResult(status);
        VkCommandBufferAllocateInfo cmd{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cmd.commandPool = r.pools[i];
        cmd.commandBufferCount = 1;
        status = VIDEO_PROC(vkAllocateCommandBuffers)(device, &cmd, &r.commands[i]);
        if (status != VK_SUCCESS) return videoResult(status);
        if (coincident && !i && !av1Profile.filmGrainSupport) continue;
        auto &image = i ? r.references : r.picture;
        auto &view = i ? r.referenceView : r.pictureView;
        VkImageCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &profiles};
        create.imageType = VK_IMAGE_TYPE_2D;
        create.format = info.pictureFormat;
        create.extent = {extent.width, extent.height, 1};
        create.mipLevels = 1;
        create.arrayLayers = i ? slots : 1;
        create.samples = VK_SAMPLE_COUNT_1_BIT;
        if (i && !coincident && !av1Profile.filmGrainSupport)
            create.usage = encode ? VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR : VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
        else {
            create.usage = encode ? VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT :
                VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | (packedFormat ? VK_IMAGE_USAGE_SAMPLED_BIT : VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            if (packedFormat) create.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            if (i) {
                if (!coincident) create.usage &= ~VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR;
                create.usage |= VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
            }
            if (host.graphics != family) {
                create.sharingMode = VK_SHARING_MODE_CONCURRENT;
                create.queueFamilyIndexCount = 2;
                create.pQueueFamilyIndices = families;
            }
        }
        status = VIDEO_PROC(vkCreateImage)(device, &create, nullptr, &image);
        if (status != VK_SUCCESS) return videoResult(status);
        VkMemoryRequirements req{};
        VIDEO_PROC(vkGetImageMemoryRequirements)(device, image, &req);
        VkDeviceMemory memory{};
        const auto hr = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memory);
        if (FAILED(hr)) return hr;
        status = VIDEO_PROC(vkBindImageMemory)(device, image, memory, 0);
        if (status != VK_SUCCESS) return videoResult(status);
        VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        const VkImageViewUsageCreateInfo videoUsage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, nullptr,
            create.usage & ~VK_IMAGE_USAGE_SAMPLED_BIT};
        if (packedFormat) v.pNext = &videoUsage;
        v.image = image;
        v.viewType = i ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        v.format = create.format;
        v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, create.arrayLayers};
        status = VIDEO_PROC(vkCreateImageView)(device, &v, nullptr, &view);
        if (status != VK_SUCCESS) return videoResult(status);
        for (UINT layer = 0; layer < create.arrayLayers; ++layer) {
            auto &picture = i ? dpb[layer] : encode ? input : distinctOutput;
            picture = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, extent, layer, view};
            if (profile.pNext == &encodeHevcProfile)
                picture.codedExtent = {(description.width + 31u) & ~31u, (description.height + 31u) & ~31u};
            else if (encode || profile.pNext == &vp9Profile || profile.pNext == &av1Profile)
                picture.codedExtent = {description.width, description.height};
        }
    }
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &profiles};
    buffer.size = capacity;
    buffer.usage = encode ? VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR : VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR;
    status = VIDEO_PROC(vkCreateBuffer)(device, &buffer, nullptr, &bitstream);
    if (status != VK_SUCCESS) return videoResult(status);
    VkMemoryRequirements req{};
    VIDEO_PROC(vkGetBufferMemoryRequirements)(device, bitstream, &req);
    const auto hr = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, r.streamMemory);
    if (FAILED(hr)) return hr;
    status = VIDEO_PROC(vkBindBufferMemory)(device, bitstream, r.streamMemory, 0);
    if (status != VK_SUCCESS) return videoResult(status);
    void *address = nullptr;
    status = VIDEO_PROC(vkMapMemory)(device, r.streamMemory, 0, capacity, 0, &address);
    if (status != VK_SUCCESS) return videoResult(status);
    mapped = static_cast<std::uint8_t *>(address);
    VIDEO_PROC(vkGetDeviceQueue)(device, family, 0, &r.video);
    VIDEO_PROC(vkGetDeviceQueue)(device, host.graphics, 0, &r.graphics);
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    status = VIDEO_PROC(vkCreateSemaphore)(device, &semaphore, nullptr, &r.handoff);
    if (status != VK_SUCCESS) return videoResult(status);
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    status = VIDEO_PROC(vkCreateFence)(device, &fence, nullptr, &r.complete);
    if (status != VK_SUCCESS) return videoResult(status);
    if (!encode) {
        VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, &profile};
        query.queryType = VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR;
        query.queryCount = 1;
        status = VIDEO_PROC(vkCreateQueryPool)(device, &query, nullptr, &decodeQuery);
        if (status != VK_SUCCESS) return videoResult(status);
    }
    if (charge && allocated < heapBytes) charge->resize(allocated);
    heapBytes = allocated;
    return S_OK;
}

HRESULT VideoCodec::process(const VideoFrame *decode, const EncodeFrameCommand *encode, std::uint8_t *metadata,
                            std::uint8_t *destination, VkImage y, VkImage uv, UINT layer)
{
    if (!resources || !session || !y || (!uv && !packedFormat) || bool(decode) == bool(encode) ||
        bool(encode) != (description.direction == VideoDirection::Encode)) return E_INVALIDARG;
    auto &r = *resources;
    if (r.failed) return DXGI_ERROR_DEVICE_REMOVED;
    const auto graphics = r.commands[0], video = r.commands[1];
    for (UINT i = 0; i < 2; ++i) {
        auto status = VIDEO_PROC(vkResetCommandPool)(device, r.pools[i], 0);
        if (status != VK_SUCCESS) return videoResult(status);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        status = VIDEO_PROC(vkBeginCommandBuffer)(r.commands[i], &begin);
        if (status != VK_SUCCESS) return videoResult(status);
    }
    const auto barrier = [&](VkCommandBuffer cmd, VkImage image, UINT layers, VkImageLayout oldLayout, VkImageLayout layout) {
        VkImageMemoryBarrier2 change{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        change.srcStageMask = change.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        change.srcAccessMask = oldLayout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        change.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        change.oldLayout = oldLayout;
        change.newLayout = layout;
        change.srcQueueFamilyIndex = change.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        change.image = image;
        change.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &change;
        VIDEO_PROC(vkCmdPipelineBarrier2KHR)(cmd, &dependency);
    };
    constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
    const auto transfer = encode ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const auto operation = encode ? VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
    const auto reference = encode ? VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
    applyGrain = decode && decode->av1 && (decode->av1->picture.grain.flags & 1u);
    if (applyGrain && !av1Profile.filmGrainSupport) return DXGI_ERROR_UNSUPPORTED;
    barrier(video, r.references, slots, r.initialized ? reference : VK_IMAGE_LAYOUT_UNDEFINED, reference);
    if (!coincident || applyGrain) barrier(video, r.picture, 1, encode ? transfer : VK_IMAGE_LAYOUT_UNDEFINED, operation);
    const auto hr = encode ? encodeFrame(video, *encode) : decodeFrame(video, *decode);
    if (FAILED(hr)) return hr;
    const auto widthPixels = decode ? std::min(output.codedExtent.width, description.width) : description.width;
    const auto heightPixels = decode ? std::min(output.codedExtent.height, description.height) : description.height;
    const auto transferPlanes = [&](VkImage luma, VkImage chroma, UINT slice, bool fromDpb) {
        const auto image = fromDpb ? r.references : r.picture;
        const auto layers = fromDpb ? slots : 1u;
        barrier(graphics, image, layers, encode ? VK_IMAGE_LAYOUT_UNDEFINED : fromDpb ? reference : operation, transfer);
        std::vector<VkImageCopy> regions;
        for (UINT i = 0; i < 2; ++i) {
            const auto plane = i ? chroma : luma;
            barrier(graphics, plane, slice + 1, general, general);
            const VkImageSubresourceLayers native{UINT(i ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT), 0, fromDpb ? decodedSlot : 0u, 1};
            const VkImageSubresourceLayers separate{VK_IMAGE_ASPECT_COLOR_BIT, 0, slice, 1};
            VkImageCopy copy{encode ? separate : native, {}, encode ? native : separate, {},
                             {(widthPixels + i) >> i, (heightPixels + i) >> i, 1}};
            regions.clear();
            regions.push_back(copy);
            if (encode) {
                const auto width = copy.extent.width, height = copy.extent.height;
                for (UINT x = width; x < (extent.width >> i); ++x) {
                    copy.srcOffset.x = int(width - 1);
                    copy.dstOffset.x = int(x);
                    copy.extent.width = 1;
                    regions.push_back(copy);
                }
                const auto columns = regions.size();
                for (UINT row = height; row < (extent.height >> i); ++row) {
                    for (size_t column = 0; column < columns; ++column) {
                        copy = regions[column];
                        copy.srcOffset.y = int(height - 1);
                        copy.dstOffset.y = int(row);
                        copy.extent.height = 1;
                        regions.push_back(copy);
                    }
                }
            }
            VIDEO_PROC(vkCmdCopyImage)(graphics, encode ? plane : image, encode ? general : transfer,
                encode ? image : plane, encode ? transfer : general, UINT(regions.size()), regions.data());
            if (decode) barrier(graphics, plane, slice + 1, general, general);
        }
        if (fromDpb) barrier(graphics, image, layers, transfer, reference);
    };
    if (packedFormat) {
        const auto image = coincident ? r.references : r.picture;
        const auto layers = coincident ? slots : 1u;
        constexpr auto sampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier(graphics, image, layers, coincident ? reference : operation, sampled);
        barrier(graphics, y, layer + 1, general, general);
        const auto result = packHevc(graphics, image, coincident ? decodedSlot : 0, y, layer);
        if (FAILED(result)) {
            hevcDecoder.reset();
            return result;
        }
        barrier(graphics, y, layer + 1, general, general);
        if (coincident) barrier(graphics, image, layers, sampled, reference);
    } else if (applyGrain && decode->grainY) {
        transferPlanes(y, uv, layer, true);
        transferPlanes(decode->grainY, decode->grainUV, decode->grainLayer, false);
    } else {
        transferPlanes(y, uv, layer, coincident && !applyGrain);
    }
    const auto fail = [&](VkResult status) {
        if (packedFormat) releasePackedView();
        r.failed = true;
        return videoResult(status);
    };
    for (auto commands : r.commands) {
        const auto status = VIDEO_PROC(vkEndCommandBuffer)(commands);
        if (status != VK_SUCCESS) return fail(status);
    }
    auto status = VIDEO_PROC(vkResetFences)(device, 1, &r.complete);
    if (status != VK_SUCCESS) return fail(status);
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkQueue first = encode ? r.graphics : r.video, second = encode ? r.video : r.graphics;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = submit.signalSemaphoreCount = 1;
    submit.pCommandBuffers = encode ? &graphics : &video;
    submit.pSignalSemaphores = &r.handoff;
    status = VIDEO_PROC(vkQueueSubmit)(first, 1, &submit, VK_NULL_HANDLE);
    if (status != VK_SUCCESS) return fail(status);
    submit.signalSemaphoreCount = 0;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &r.handoff;
    submit.pWaitDstStageMask = &stage;
    submit.pCommandBuffers = encode ? &video : &graphics;
    status = VIDEO_PROC(vkQueueSubmit)(second, 1, &submit, r.complete);
    if (status != VK_SUCCESS) {
        VIDEO_PROC(vkQueueWaitIdle)(first);
        return fail(status);
    }
    status = VIDEO_PROC(vkWaitForFences)(device, 1, &r.complete, VK_TRUE, UINT64_MAX);
    if (status != VK_SUCCESS) {
        VIDEO_PROC(vkQueueWaitIdle)(second);
        return fail(status);
    }
    r.initialized = true;
    if (packedFormat) releasePackedView();
    if (encode) return finishEncode(metadata, destination, encode->bytes);
    std::int32_t result = 0;
    status = VIDEO_PROC(vkGetQueryPoolResults)(device, decodeQuery, 0, 1, sizeof(result), &result, sizeof(result),
        VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
    if (status != VK_SUCCESS) return fail(status);
    if (result <= 0) {
        decoder.reset();
        hevcDecoder.reset();
        vp9Decoder.reset();
        av1Decoder.reset();
        return S_FALSE;
    }
    return S_OK;
}

#undef VIDEO_PROC
}
