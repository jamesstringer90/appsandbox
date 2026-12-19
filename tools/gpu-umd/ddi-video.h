#pragma once

#include "ddi-recording.h"

namespace asb::ddi {

struct VideoHeapState {
    VideoHeapState(Device *device, VideoCodecDescription description)
        : device(device), description(description) {}
    ~VideoHeapState() { if (session) device->transport.release(session); }
    Device *device;
    const VideoCodecDescription description;
    ObjectId session = 0;
    std::mutex mutex;
};

UINT nativeVideoFeatureVersion(Device &);
UINT decodeProfileMask(Device &);
bool nativeEncodeFormat(Device &, DXGI_FORMAT);
inline std::uint64_t encoderFeatures(const VideoCodecDescription &description)
{
    return VideoCodecNativeEncode | (description.codec == videoFourcc('h','v','c','1') ? VideoCodecNativeHevcEncode :
        description.codec == videoFourcc('a','v','0','1') ? VideoCodecNativeAv1Encode : 0);
}
inline bool singleAv1Tile(const D3D12DDI_VIDEO_ENCODER_PICTURE_CONTROL_SUBREGIONS_LAYOUT_DATA_0080_2 &layout)
{
    const auto *tiles = layout.pTilesPartition_AV1;
    return tiles && layout.DataSize == sizeof(*tiles) && tiles->RowCount == 1 && tiles->ColCount == 1 &&
        !tiles->ContextUpdateTileId;
}
inline constexpr UINT encoderMetadataBytes(bool av1)
{
    return static_cast<UINT>(av1 ? sizeof(NativeEncodeAv1Metadata) : sizeof(NativeEncodeMetadata));
}
bool supportsEncoderProfile(Device &, D3D12DDI_VIDEO_ENCODER_CODEC_0080,
    const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &, DXGI_FORMAT = DXGI_FORMAT_UNKNOWN);
bool encoderDescription(D3D12DDI_VIDEO_ENCODER_CODEC_0080, const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &,
    DXGI_FORMAT, VideoCodecDescription &, VideoEncoderConfiguration &);
HRESULT queryEncoderHeap(Device &, const D3D12DDIARG_CREATE_VIDEO_ENCODER_HEAP_0080_2 &,
    VideoCodecDescription &, VideoEncoderConfiguration &, bool &, std::uint64_t * = nullptr);
bool encoderRateControl(const D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_0080_2 &, VideoCodecDescription &, VideoEncoderConfiguration &);
bool encoderConfiguration(D3D12DDI_VIDEO_ENCODER_CODEC_0080, const D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_0082_0 &,
    VideoEncoderConfiguration &);
bool ownsEncoderPageable(const Device &, const D3D12DDI_HANDLE_AND_TYPE &);
void installEncoder(D3D12DDI_DEVICE_FUNCS_VIDEO_0082_0 &);
void installEncoder(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0094 &);
bool nativeDecodeFormat(Device &, DXGI_FORMAT);
bool ownsVideoPageable(const Device &, const D3D12DDI_HANDLE_AND_TYPE &);
D3D12DDI_DEVICE_FUNCS_VIDEO_0082_0 videoDeviceTable();
D3D12DDI_COMMAND_QUEUE_FUNCS_VIDEO_0020 videoQueueTable();
D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0094 videoDecodeTable();
D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0094 videoProcessTable();
D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0094 videoEncodeTable();

}
