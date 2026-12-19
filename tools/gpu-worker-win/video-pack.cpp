#include "video-decoder.h"
#include "spirv.h"

namespace asb {

#define PACK_PROC(name) reinterpret_cast<PFN_##name>(deviceProc(device, #name))

VkFormat packedVideoFormat(UINT format)
{
    switch (format) {
    case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_AYUV: return VK_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_Y210: return VK_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_Y410: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default: return VK_FORMAT_UNDEFINED;
    }
}

struct VideoPacker {
    VkDevice device{};
    PFN_vkGetDeviceProcAddr deviceProc{};
    VkPipeline pipeline{};
    VkPipelineLayout layout{};
    VkDescriptorSetLayout descriptors{};
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    VkImageView planes[DxvaHevcMaxReferences + 1][2]{};
    VkImageView output{};
    std::array<UINT, 2> groups{};

    ~VideoPacker()
    {
        if (pool) PACK_PROC(vkDestroyDescriptorPool)(device, pool, nullptr);
        if (pipeline) PACK_PROC(vkDestroyPipeline)(device, pipeline, nullptr);
        if (layout) PACK_PROC(vkDestroyPipelineLayout)(device, layout, nullptr);
        if (descriptors) PACK_PROC(vkDestroyDescriptorSetLayout)(device, descriptors, nullptr);
        for (auto &layer : planes)
            for (auto view : layer)
                if (view) PACK_PROC(vkDestroyImageView)(device, view, nullptr);
        releaseOutput();
    }

    void releaseOutput()
    {
        if (output) PACK_PROC(vkDestroyImageView)(device, output, nullptr);
        output = VK_NULL_HANDLE;
    }

    HRESULT open(VkDevice logical, PFN_vkGetDeviceProcAddr proc, const VideoCodecDescription &description)
    {
        device = logical;
        deviceProc = proc;
        const auto shader = videoPackShader(description.format);
        const UINT width = description.width / (hevcSurfaceChroma(description.format) == 2 ? 2 : 1);
        groups = {(width + shader.groupSize[0] - 1) / shader.groupSize[0],
                  (description.height + shader.groupSize[1] - 1) / shader.groupSize[1]};
        const VkDescriptorSetLayoutBinding bindings[] = {
            {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}
        };
        const VkDescriptorSetLayoutCreateInfo bindingInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            nullptr, 0, 3, bindings};
        auto status = PACK_PROC(vkCreateDescriptorSetLayout)(device, &bindingInfo, nullptr, &descriptors);
        if (status != VK_SUCCESS) return videoResult(status);
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
        const VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, sizes};
        status = PACK_PROC(vkCreateDescriptorPool)(device, &poolInfo, nullptr, &pool);
        if (status != VK_SUCCESS) return videoResult(status);
        const VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
            pool, 1, &descriptors};
        status = PACK_PROC(vkAllocateDescriptorSets)(device, &allocate, &set);
        if (status != VK_SUCCESS) return videoResult(status);
        const VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT, 0, shader.pushBytes};
        const VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            nullptr, 0, 1, &descriptors, 1, &constants};
        status = PACK_PROC(vkCreatePipelineLayout)(device, &layoutInfo, nullptr, &layout);
        if (status != VK_SUCCESS) return videoResult(status);
        VkShaderModule module{};
        const VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
            shader.words.size() * sizeof(std::uint32_t), shader.words.data()};
        status = PACK_PROC(vkCreateShaderModule)(device, &code, nullptr, &module);
        if (status != VK_SUCCESS) return videoResult(status);
        const VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        const VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr,
            0, stage, layout, VK_NULL_HANDLE, -1};
        status = PACK_PROC(vkCreateComputePipelines)(device, VK_NULL_HANDLE, 1, &compute, nullptr, &pipeline);
        PACK_PROC(vkDestroyShaderModule)(device, module, nullptr);
        return videoResult(status);
    }

    HRESULT view(VkImage image, UINT layer, VkImageAspectFlags aspect, VkFormat format, VkImageView &result)
    {
        const VkImageUsageFlags flags = aspect == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
        const VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, nullptr, flags};
        const VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &usage, 0, image,
            VK_IMAGE_VIEW_TYPE_2D, format, {}, {aspect, 0, 1, layer, 1}};
        return videoResult(PACK_PROC(vkCreateImageView)(device, &info, nullptr, &result));
    }
};

HRESULT VideoCodec::packHevc(VkCommandBuffer commands, VkImage source, UINT sourceLayer, VkImage destination, UINT destinationLayer)
{
    if (!source || !destination || sourceLayer > DxvaHevcMaxReferences) return E_INVALIDARG;
    if (!packer) {
        auto created = std::make_shared<VideoPacker>();
        const auto hr = created->open(device, deviceProc, description);
        if (FAILED(hr)) return hr;
        packer = std::move(created);
    }
    auto &state = *packer;
    auto &planes = state.planes[sourceLayer];
    const bool ten = hevcSurfaceDepth(description.format) != 0;
    if (!planes[0]) {
        const auto hr = state.view(source, sourceLayer, VK_IMAGE_ASPECT_PLANE_0_BIT,
            ten ? VK_FORMAT_R10X6_UNORM_PACK16 : VK_FORMAT_R8_UNORM, planes[0]);
        if (FAILED(hr)) return hr;
    }
    if (!planes[1]) {
        const auto hr = state.view(source, sourceLayer, VK_IMAGE_ASPECT_PLANE_1_BIT,
            ten ? VK_FORMAT_R10X6G10X6_UNORM_2PACK16 : VK_FORMAT_R8G8_UNORM, planes[1]);
        if (FAILED(hr)) return hr;
    }
    const auto hr = state.view(destination, destinationLayer, VK_IMAGE_ASPECT_COLOR_BIT, packedFormat, state.output);
    if (FAILED(hr)) return hr;
    const VkDescriptorImageInfo images[] = {
        {VK_NULL_HANDLE, planes[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {VK_NULL_HANDLE, planes[1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {VK_NULL_HANDLE, state.output, VK_IMAGE_LAYOUT_GENERAL}
    };
    VkWriteDescriptorSet writes[3]{};
    for (UINT i = 0; i < 3; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, state.set, i, 0, 1,
            i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &images[i], nullptr, nullptr};
    }
    PACK_PROC(vkUpdateDescriptorSets)(device, 3, writes, 0, nullptr);
    PACK_PROC(vkCmdBindPipeline)(commands, VK_PIPELINE_BIND_POINT_COMPUTE, state.pipeline);
    PACK_PROC(vkCmdBindDescriptorSets)(commands, VK_PIPELINE_BIND_POINT_COMPUTE, state.layout, 0, 1, &state.set, 0, nullptr);
    const UINT dimensions[] = {description.width / (hevcSurfaceChroma(description.format) == 2 ? 2 : 1), description.height};
    PACK_PROC(vkCmdPushConstants)(commands, state.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dimensions), dimensions);
    PACK_PROC(vkCmdDispatch)(commands, state.groups[0], state.groups[1], 1);
    return S_OK;
}

void VideoCodec::releasePackedView()
{
    if (packer) packer->releaseOutput();
}

#undef PACK_PROC
}
