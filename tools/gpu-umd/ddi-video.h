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
bool encoderDescription(D3D12DDI_VIDEO_ENCODER_CODEC_0080, const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &,
    DXGI_FORMAT, VideoCodecDescription &, VideoEncoderConfiguration &);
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
