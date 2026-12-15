#pragma once

#include "gpupv-transport.h"
#include <d3d11on12.h>
#include <mfobjects.h>
#include <wrl/client.h>

namespace asb {

class VideoCodecSurface {
public:
    explicit VideoCodecSurface(GpuPvTransport &);
    ~VideoCodecSurface();
    VideoCodecSurface(const VideoCodecSurface &) = delete;
    VideoCodecSurface &operator=(const VideoCodecSurface &) = delete;

    HRESULT allocate(ID3D12Device &, DXGI_FORMAT, UINT width, UINT height, VideoDirection = VideoDirection::Decode, bool cpuInput = false);
    HRESULT record(ID3D12GraphicsCommandList &) const;
    HRESULT recordInput(ID3D12GraphicsCommandList &, ID3D12Resource &, UINT subresource) const;
    HRESULT writeInput(IMFMediaBuffer &, LONG stride) const;
    HRESULT sample(ID3D11On12Device &, const VideoCodecReceipt &, IMFSample **) const;
    ObjectId texture() const noexcept { return texture_; }
    ID3D12Resource *resource() const noexcept { return output_.Get(); }

private:
    GpuPvTransport &transport_;
    ObjectId buffer_ = 0, texture_ = 0;
    TextureDescription description_{};
    LinearTextureLayout layout_{};
    Microsoft::WRL::ComPtr<ID3D12Resource> transfer_, output_;
    VideoDirection direction_ = VideoDirection::Decode;
    bool cpuInput_ = false;
};

}
