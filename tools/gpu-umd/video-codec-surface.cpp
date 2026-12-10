#include "video-codec-surface.h"
#include <mfapi.h>
#include <mferror.h>
#include <cstring>

namespace asb {

VideoCodecSurface::VideoCodecSurface(GpuPvTransport &transport) : transport_(transport) {}

VideoCodecSurface::~VideoCodecSurface()
{
    if (texture_) transport_.release(texture_);
    if (buffer_) transport_.release(buffer_);
}

HRESULT VideoCodecSurface::allocate(ID3D12Device &device, DXGI_FORMAT format, UINT width, UINT height, VideoDirection direction, bool cpuInput)
{
    if (buffer_ || texture_ || transfer_ || output_ || !width || !height || (width & 1) || (height & 1) ||
        (format != DXGI_FORMAT_NV12 && format != DXGI_FORMAT_P010 && format != DXGI_FORMAT_Y210 &&
            format != DXGI_FORMAT_YUY2 && format != DXGI_FORMAT_AYUV && format != DXGI_FORMAT_Y410 && format != DXGI_FORMAT_Y416)) return E_INVALIDARG;
    if (cpuInput && direction != VideoDirection::Encode) return E_INVALIDARG;
    direction_ = direction;
    cpuInput_ = cpuInput;
    description_ = {width, height, D3D12_RESOURCE_DIMENSION_TEXTURE2D, static_cast<UINT>(format), 1, 1, 1,
        0, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    auto status = transport_.queryLinearTextureLayout(description_, layout_);
    if (FAILED(status)) return status;
    for (UINT plane = 0; plane < planarVideoPlanes(description_.format); ++plane) {
        LinearSubresourceLayout subresource{};
        UINT64 total = 0;
        if (!describeLinearTexture(description_, layout_, plane, subresource, total) ||
            total != layout_.bytes || subresource.offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ||
            subresource.rowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ||
            subresource.rowPitch > UINT_MAX) return E_UNEXPECTED;
    }
    D3D12_HEAP_PROPERTIES heap{};
    const bool encode = direction == VideoDirection::Encode;
    const bool readback = encode && !cpuInput;
    heap.Type = readback ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = layout_.bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    status = device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        readback ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&transfer_));
    if (FAILED(status)) return status;
    status = transport_.importVideoBuffer(transfer_->GetGPUVirtualAddress(), desc.Width, buffer_);
    if (FAILED(status)) return status;
    status = transport_.createLinearTexture(buffer_, 0, description_, texture_, layout_);
    if (FAILED(status) || encode) return status;
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.Format = format;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    return device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&output_));
}

HRESULT VideoCodecSurface::record(ID3D12GraphicsCommandList &list) const
{
    if (!transfer_ || !output_ || direction_ != VideoDirection::Decode) return E_UNEXPECTED;
    for (UINT plane = 0; plane < planarVideoPlanes(description_.format); ++plane) {
        LinearSubresourceLayout subresource{};
        UINT64 total = 0;
        if (!describeLinearTexture(description_, layout_, plane, subresource, total)) return E_UNEXPECTED;
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = transfer_.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = subresource.offset;
        src.PlacedFootprint.Footprint = {
            static_cast<DXGI_FORMAT>(planarVideoPlaneFormat(description_.format, plane)),
            static_cast<UINT>(subresource.width), static_cast<UINT>(subresource.height), 1,
            static_cast<UINT>(subresource.rowPitch)};
        dst.pResource = output_.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = plane;
        list.CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {output_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
    list.ResourceBarrier(1, &barrier);
    return S_OK;
}

HRESULT VideoCodecSurface::recordInput(ID3D12GraphicsCommandList &list, ID3D12Resource &input, UINT subresource) const
{
    if (!transfer_ || direction_ != VideoDirection::Encode || cpuInput_) return E_UNEXPECTED;
    const auto desc = input.GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != description_.width ||
        desc.Height != description_.height || desc.Format != static_cast<DXGI_FORMAT>(description_.format) ||
        desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || subresource >= desc.DepthOrArraySize) return MF_E_INVALIDMEDIATYPE;
    const auto planes = planarVideoPlanes(description_.format);
    D3D12_RESOURCE_BARRIER barriers[2]{};
    for (UINT plane = 0; plane < planes; ++plane) {
        barriers[plane].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[plane].Transition = {&input, subresource + plane * desc.DepthOrArraySize,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    }
    list.ResourceBarrier(planes, barriers);
    for (UINT plane = 0; plane < planes; ++plane) {
        LinearSubresourceLayout layout{};
        UINT64 total = 0;
        if (!describeLinearTexture(description_, layout_, plane, layout, total)) return E_UNEXPECTED;
        D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
        source.pResource = &input;
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        source.SubresourceIndex = barriers[plane].Transition.Subresource;
        destination.pResource = transfer_.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint.Offset = layout.offset;
        destination.PlacedFootprint.Footprint = {
            static_cast<DXGI_FORMAT>(planarVideoPlaneFormat(description_.format, plane)),
            static_cast<UINT>(layout.width), static_cast<UINT>(layout.height), 1, static_cast<UINT>(layout.rowPitch)};
        list.CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        barriers[plane].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barriers[plane].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    }
    list.ResourceBarrier(planes, barriers);
    return S_OK;
}

HRESULT VideoCodecSurface::writeInput(IMFMediaBuffer &input, LONG stride) const
{
    if (!transfer_ || direction_ != VideoDirection::Encode || !cpuInput_) return E_UNEXPECTED;
    Microsoft::WRL::ComPtr<IMF2DBuffer2> buffer2d;
    BYTE *first = nullptr, *start = nullptr;
    DWORD length = 0;
    auto status = input.QueryInterface(IID_PPV_ARGS(&buffer2d));
    if (SUCCEEDED(status)) {
        status = buffer2d->Lock2DSize(MF2DBuffer_LockFlags_Read, &first, &stride, &start, &length);
    } else if (status == E_NOINTERFACE) {
        status = input.Lock(&start, nullptr, &length);
        first = start;
    }
    if (FAILED(status)) return status;
    const auto unlock = [&] { return buffer2d ? buffer2d->Unlock2D() : input.Unlock(); };
    const auto firstAddress = reinterpret_cast<std::uintptr_t>(first), startAddress = reinterpret_cast<std::uintptr_t>(start);
    if (!start || firstAddress < startAddress || firstAddress - startAddress > length || stride < 0) {
        unlock();
        return MF_E_INVALID_STREAM_DATA;
    }
    const auto source = [&](BYTE *target) -> HRESULT {
        UINT64 offset = firstAddress - startAddress;
        for (UINT plane = 0; plane < planarVideoPlanes(description_.format); ++plane) {
            LinearSubresourceLayout subresource{};
            UINT64 total = 0;
            if (!describeLinearTexture(description_, layout_, plane, subresource, total) || total != layout_.bytes)
                return E_UNEXPECTED;
            const auto &p = layout_.planes[plane];
            const UINT64 bytes = ((subresource.width + p.blockWidth - 1) / p.blockWidth) * p.blockBytes;
            const UINT64 rows = (subresource.height + p.blockHeight - 1) / p.blockHeight;
            const UINT64 pitch = stride ? static_cast<UINT64>(stride) : bytes;
            if (!rows || !bytes || pitch < bytes || offset > length || bytes > length - offset ||
                rows - 1 > (length - offset - bytes) / pitch) return MF_E_INVALID_STREAM_DATA;
            for (UINT64 row = 0; row < rows; ++row)
                std::memcpy(target + subresource.offset + row * subresource.rowPitch, start + offset + row * pitch, static_cast<std::size_t>(bytes));
            offset += rows * pitch;
        }
        return S_OK;
    };
    void *mapped = nullptr;
    const D3D12_RANGE readRange{0, 0};
    status = transfer_->Map(0, &readRange, &mapped);
    if (SUCCEEDED(status)) {
        status = mapped ? source(static_cast<BYTE *>(mapped)) : E_UNEXPECTED;
        const D3D12_RANGE written{0, static_cast<SIZE_T>(layout_.bytes)};
        transfer_->Unmap(0, &written);
    }
    const auto unlocked = unlock();
    return FAILED(status) ? status : unlocked;
}

HRESULT VideoCodecSurface::sample(ID3D11On12Device &interop, const VideoCodecReceipt &frame, IMFSample **value) const
{
    if (!value) return E_POINTER;
    *value = nullptr;
    if (!output_) return E_UNEXPECTED;
    using Microsoft::WRL::ComPtr;
    D3D11_RESOURCE_FLAGS flags{};
    flags.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> texture;
    auto status = interop.CreateWrappedResource(output_.Get(), &flags, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, IID_PPV_ARGS(&texture));
    if (FAILED(status)) return status;
    ComPtr<IMFMediaBuffer> buffer;
    status = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), texture.Get(), 0, FALSE, &buffer);
    if (FAILED(status)) return status;
    ComPtr<IMFSample> result;
    status = MFCreateSample(&result);
    if (SUCCEEDED(status)) status = result->AddBuffer(buffer.Get());
    if (SUCCEEDED(status)) status = result->SetSampleTime(frame.time);
    if (SUCCEEDED(status) && frame.duration > 0) status = result->SetSampleDuration(frame.duration);
    if (SUCCEEDED(status) && (frame.flags & VideoKeyFrame)) status = result->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    if (SUCCEEDED(status)) *value = result.Detach();
    return status;
}

}
