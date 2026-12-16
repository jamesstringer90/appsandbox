#pragma once

#include "ddi11-device.h"
#include "video-decode-profiles.h"

namespace asb::ddi11 {

struct VideoSurface {
    Resource resource;
    UINT slice = 0;
    GUID profile{};
};

inline bool nativeDecodeProfile(const DecodeProfile &profile)
{
    return profile.mode == VideoPacketMode::DxvaAvc || profile.mode == VideoPacketMode::DxvaVp9 ||
        profile.mode == VideoPacketMode::DxvaAv1 ||
        (profile.mode == VideoPacketMode::DxvaHevc && hevcSurfaceChroma(profile.format) == 1);
}

void fillVideoDecoderFunctions(D3DWDDM2_4DDI_VIDEODEVICEFUNCS &);

}
