#pragma once

#include "ddi-recording.h"

namespace asb::ddi {

UINT nativeVideoFeatureVersion(Device &);
bool nativeDecodeFormat(Device &, DXGI_FORMAT);
bool ownsVideoPageable(const Device &, const D3D12DDI_HANDLE_AND_TYPE &);
D3D12DDI_DEVICE_FUNCS_VIDEO_0082_0 videoDeviceTable();
D3D12DDI_COMMAND_QUEUE_FUNCS_VIDEO_0020 videoQueueTable();
D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0094 videoDecodeTable();
D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0094 videoProcessTable();
D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0094 videoEncodeTable();

}
