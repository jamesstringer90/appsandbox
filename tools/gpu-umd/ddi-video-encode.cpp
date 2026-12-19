#include "ddi-video.h"
#include "ddi-resources.h"
#include <algorithm>
#include <cstring>

namespace asb::ddi {
namespace {
static_assert(encoderMetadataBytes(false) == sizeof(D3D12DDI_VIDEO_ENCODER_OUTPUT_METADATA_0083_0) +
    sizeof(D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_METADATA_0083_0));
static_assert(offsetof(NativeEncodeAv1Metadata, compoundPrediction) == encoderMetadataBytes(false) +
    sizeof(D3D12DDI_VIDEO_ENCODER_AV1_PICTURE_CONTROL_SUBREGIONS_LAYOUT_DATA_TILES_0095));
static_assert(encoderMetadataBytes(true) == offsetof(NativeEncodeAv1Metadata, compoundPrediction) +
    sizeof(D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095));

struct VideoEncoder {
    Device *device;
    VideoEncoderConfiguration options;
    DXGI_FORMAT format;
    bool transform8x8;
};

struct EncoderHeapState : VideoHeapState {
    EncoderHeapState(Device *device, VideoCodecDescription description, VideoAvcProfile profile)
        : VideoHeapState(device, description), profile(profile) {}
    VideoAvcProfile profile;
    UINT av1Level = UINT32_MAX;
    VideoCodecDescription active{};
    VideoEncoderConfiguration options{};
};
using EncoderHeap = std::shared_ptr<EncoderHeapState>;

SIZE_T APIENTRY encoderSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_VIDEO_ENCODER_0082_0 *)
{
    return sizeof(VideoEncoder);
}

HRESULT APIENTRY createEncoder(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_VIDEO_ENCODER_0082_0 *args,
    D3D12DDI_HVIDEOENCODER_0080 output)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !args || !output.pDrvPrivate || args->NodeMask > 1) return E_INVALIDARG;
    VideoCodecDescription description{};
    VideoEncoderConfiguration options{};
    if (args->Flags || args->MaxMotionEstimationPrecision ||
        !encoderDescription(args->EncodeCodec, args->EncodeProfile, args->InputFormat, description, options) ||
        !encoderConfiguration(args->EncodeCodec, args->CodecConfiguration, options) ||
        args->InputFormat == DXGI_FORMAT_UNKNOWN ||
        !supportsEncoderProfile(*device, args->EncodeCodec, args->EncodeProfile, args->InputFormat))
        return DXGI_ERROR_UNSUPPORTED;
    if (options.hevc.minCuLog2) {
        const auto &caps = device->encoders[args->EncodeCodec];
        const auto profiles = options.hevc.flags & EncodeHevcSao ? caps.saoProfiles : caps.noSaoProfiles;
        if (!(profiles & (1u << *args->EncodeProfile.pHEVCProfile))) return DXGI_ERROR_UNSUPPORTED;
    }
    const bool transform8x8 = args->EncodeCodec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264 &&
        (args->CodecConfiguration.pH264Config->ConfigurationFlags &
            D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_USE_ADAPTIVE_8x8_TRANSFORM_0080);
    ::new (output.pDrvPrivate) VideoEncoder{device, options, args->InputFormat, transform8x8};
    return S_OK;
}

void APIENTRY destroyEncoder(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOENCODER_0080 handle)
{
    if (handle.pDrvPrivate) static_cast<VideoEncoder *>(handle.pDrvPrivate)->~VideoEncoder();
}

SIZE_T APIENTRY encoderHeapSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_VIDEO_ENCODER_HEAP_0080_2 *)
{
    return sizeof(EncoderHeap);
}

HRESULT APIENTRY createEncoderHeap(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_VIDEO_ENCODER_HEAP_0080_2 *args,
    D3D12DDI_HVIDEOENCODERHEAP_0080 output)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !args || !output.pDrvPrivate || args->NodeMask > 1 || !args->pResolutionList)
        return E_INVALIDARG;
    VideoCodecDescription description{};
    VideoEncoderConfiguration options{};
    bool supported = false;
    const auto status = queryEncoderHeap(*device, *args, description, options, supported);
    if (FAILED(status) || !supported) return FAILED(status) ? status : DXGI_ERROR_UNSUPPORTED;
    try {
        auto heap = std::make_shared<EncoderHeapState>(device, description, options.avcProfile);
        if (options.av1.enabled) heap->av1Level = args->EncodeLevel.pAV1LevelSetting->Level;
        ::new (output.pDrvPrivate) EncoderHeap(std::move(heap));
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

void APIENTRY destroyEncoderHeap(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOENCODERHEAP_0080 handle)
{
    if (handle.pDrvPrivate) static_cast<EncoderHeap *>(handle.pDrvPrivate)->~EncoderHeap();
}

const Resource *buffer(Device *device, D3D12DDI_HRESOURCE handle, UINT64 offset, UINT bytes)
{
    auto *resource = static_cast<const Resource *>(handle.pDrvPrivate);
    if (!resource || resource->device != device || !resource->identity || resource->sparseTotalTiles ||
        resource->description.dimension != D3D12DDI_RT_BUFFER || offset > resource->description.width ||
        bytes > resource->description.width - offset) return nullptr;
    return resource;
}

const Resource *surface(const EncoderHeapState &heap, UINT format, D3D12DDI_HRESOURCE handle, UINT slice)
{
    auto *resource = static_cast<const Resource *>(handle.pDrvPrivate);
    if (!resource || resource->device != heap.device || !resource->identity || resource->sparseTotalTiles)
        return nullptr;
    const auto &d = resource->description;
    return d.dimension == D3D12DDI_RT_TEXTURE2D && d.mipLevels == 1 && d.sampleCount == 1 &&
        slice < d.depthOrArraySize && d.format == format && d.width >= heap.description.width &&
        d.height >= heap.description.height ? resource : nullptr;
}

void APIENTRY encodeFrame(D3D12DDI_HCOMMANDLIST handle, D3D12DDI_HVIDEOENCODER_0080 encoderHandle,
    D3D12DDI_HVIDEOENCODERHEAP_0080 heapHandle,
    const D3D12DDI_VIDEO_ENCODER_ENCODEFRAME_INPUT_STREAM_ARGUMENTS_0082_0 *input,
    const D3D12DDI_VIDEO_ENCODER_ENCODEFRAME_OUTPUT_STREAM_ARGUMENTS_0080_2 *output)
{
    auto *list = static_cast<CommandList *>(handle.pDrvPrivate);
    if (!list) return;
    const auto *encoder = static_cast<const VideoEncoder *>(encoderHandle.pDrvPrivate);
    if (!encoder || encoder->device != list->device || !heapHandle.pDrvPrivate || !input || !output)
        return list->error(E_INVALIDARG);
    const auto &heap = *static_cast<const EncoderHeap *>(heapHandle.pDrvPrivate);
    if (!heap || heap->device != list->device || heap->profile != encoder->options.avcProfile ||
        (heap->description.codec == videoFourcc('a','v','0','1')) != (encoder->options.av1.enabled != 0) ||
        (!encoder->options.av1.enabled && heap->description.format != static_cast<UINT>(encoder->format)))
        return list->error(E_INVALIDARG);
    const auto &sequence = input->SequenceControlDesc;
    const auto &group = sequence.CodecGopSequence;
    const auto &control = input->PictureControlDesc;
    const auto &frame = control.PictureControlCodecData;
    auto description = heap->description;
    auto options = encoder->options;
    description.format = encoder->format;
    const bool av1 = options.av1.enabled != 0;
    if (sequence.PictureTargetResolution.Width != description.width ||
        sequence.PictureTargetResolution.Height != description.height) return list->error(E_INVALIDARG);
    if (sequence.SelectedLayoutMode != D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0080_FULL_FRAME &&
        (!av1 || sequence.SelectedLayoutMode != D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0095_UNIFORM_GRID_PARTITION ||
            !singleAv1Tile(sequence.FrameSubregionsLayoutData)))
        return list->error(DXGI_ERROR_UNSUPPORTED);
    if (sequence.IntraRefreshConfig.Mode || sequence.IntraRefreshConfig.IntraRefreshDuration ||
        (sequence.Flags && sequence.Flags != D3D12DDI_VIDEO_ENCODER_SEQUENCE_CONTROL_FLAG_0082_0_GOP_SEQUENCE_CHANGE) ||
        !encoderRateControl(sequence.RateControl, description, options)) return list->error(DXGI_ERROR_UNSUPPORTED);
    const auto &data = output->CompressedBitstream;
    const auto &meta = output->HWLayoutEncoderMetadataDrvBuffer;
    const auto &recon = output->ReconstructedPicture;
    const auto *source = surface(*heap, description.format, input->hDrvInputTexture2D, input->InputFrameSubresource);
    const auto *bits = buffer(list->device, data.hDrvBuffer, data.Offset, 1);
    const auto *metadata = buffer(list->device, meta.hDrvBuffer, meta.Offset, encoderMetadataBytes(av1));
    const bool reference = (control.Flags & D3D12DDI_VIDEO_ENCODER_PICTURE_CONTROL_FLAG_0080_USED_AS_REFERENCE_PICTURE) != 0;
    const auto *reconstructed = surface(*heap, description.format, recon.hDrvTexture2D, recon.InputFrameSubresource);
    if (!source || !bits || !metadata || bits == metadata || (meta.Offset & 7) ||
        (reference && !reconstructed)) return list->error(E_INVALIDARG);
    EncodeFrameCommand command{};
    const auto &refs = control.ReferenceFrames;
    const auto setReference = [&](UINT index) -> HRESULT {
        if (!refs.hDrvTexture2Ds || index >= refs.NumTexture2Ds) return E_INVALIDARG;
        const UINT slice = refs.pSubresources ? refs.pSubresources[index] : 0;
        const auto *previous = surface(*heap, description.format, refs.hDrvTexture2Ds[index], slice);
        if (!previous) return E_INVALIDARG;
        command.reference = previous->identity;
        command.referenceSlice = slice;
        return S_OK;
    };
    const auto prepareAv1 = [&]() -> HRESULT {
        const auto *picture = frame.pAV1PicData;
        const auto *gop = group.pAV1SequenceStructure;
        if (!picture || frame.DataSize != sizeof(*picture) || !gop || group.DataSize != sizeof(*gop)) return E_INVALIDARG;
        const bool key = picture->FrameType == D3D12DDI_VIDEO_ENCODER_AV1_FRAME_TYPE_0095_KEY_FRAME;
        UINT allowed = key ? D3D12DDI_VIDEO_ENCODER_AV1_PICTURE_CONTROL_0095_FLAG_ENABLE_ERROR_RESILIENT_MODE : 0;
        if (options.av1.flags & D3D12DDI_VIDEO_ENCODER_AV1_FEATURE_0095_FLAG_MOTION_MODE_SWITCHABLE)
            allowed |= D3D12DDI_VIDEO_ENCODER_AV1_PICTURE_CONTROL_0095_FLAG_MOTION_MODE_SWITCHABLE;
        if (options.av1.flags & D3D12DDI_VIDEO_ENCODER_AV1_FEATURE_0095_FLAG_ALLOW_HIGH_PRECISION_MV)
            allowed |= D3D12DDI_VIDEO_ENCODER_AV1_PICTURE_CONTROL_0095_FLAG_ALLOW_HIGH_PRECISION_MV;
        if ((!key && picture->FrameType != D3D12DDI_VIDEO_ENCODER_AV1_FRAME_TYPE_0095_INTER_FRAME) ||
            (UINT(picture->Flags) & ~allowed) || picture->CompoundPredictionType || picture->QPMapValuesCount ||
            picture->TemporalLayerIndexPlus1 > 1 || picture->SpatialLayerIndexPlus1 > 1 || gop->InterFramePeriod > 1 ||
            picture->TxMode != D3D12DDI_VIDEO_ENCODER_AV1_TX_MODE_0095_SELECT ||
            (!key && picture->InterpolationFilter != D3D12DDI_VIDEO_ENCODER_AV1_INTERPOLATION_FILTERS_0095_SWITCHABLE) ||
            picture->OrderHint >= (1u << options.av1.orderHintBits) || picture->RefreshFrameFlags > 255 ||
            (!key && reference != (picture->RefreshFrameFlags != 0)) || av1EncodeLevel(description, options) > heap->av1Level)
            return DXGI_ERROR_UNSUPPORTED;
        for (const auto type : picture->FrameRestorationConfig.FrameRestorationType)
            if (type) return DXGI_ERROR_UNSUPPORTED;
        command.keyFrame = key;
        command.flags = picture->Flags;
        command.pictureOrder = picture->OrderHint;
        command.refreshFrameFlags = picture->RefreshFrameFlags;
        command.referenceIndex = key ? 0 : picture->ReferenceIndices[0];
        command.primaryRefFrame = picture->PrimaryRefFrame;
        command.txMode = picture->TxMode;
        command.interpolationFilter = picture->InterpolationFilter;
        if (key) {
            if (refs.NumTexture2Ds || command.primaryRefFrame != 7 || command.refreshFrameFlags != 255)
                return E_INVALIDARG;
            return S_OK;
        }
        if (command.primaryRefFrame > 6 || command.referenceIndex >= 8) return E_INVALIDARG;
        const auto &dpb = picture->ReferenceFramesReconPictureDescriptors;
        const auto index = dpb[command.referenceIndex].ReconstructedPictureResourceIndex;
        for (const auto slot : picture->ReferenceIndices) {
            if (slot >= 8 || dpb[slot].ReconstructedPictureResourceIndex != index ||
                dpb[slot].TemporalLayerIndexPlus1 > 1 || dpb[slot].SpatialLayerIndexPlus1 > 1)
                return DXGI_ERROR_UNSUPPORTED;
        }
        return setReference(index);
    };
    const auto prepare = [&](const auto *picture, const auto *gop) -> HRESULT {
        if (!picture || frame.DataSize != sizeof(*picture) || !gop || group.DataSize != sizeof(*gop)) return E_INVALIDARG;
        if (gop->PPicturePeriod > 1 || gop->log2_max_pic_order_cnt_lsb_minus4 > 12 ||
            picture->TemporalLayerIndex || picture->QPMapValuesCount || picture->List1ReferenceFramesCount ||
            picture->List0RefPicModificationsCount || picture->List1RefPicModificationsCount)
            return DXGI_ERROR_UNSUPPORTED;
        command.pictureOrder = picture->PictureOrderCountNumber;
        command.pocBits = gop->log2_max_pic_order_cnt_lsb_minus4 + 4;
        constexpr bool hevc = std::is_same_v<decltype(picture), const D3D12DDI_VIDEO_ENCODER_PICTURE_CONTROL_CODEC_DATA_HEVC_0082_0 *>;
        if constexpr (hevc) {
            command.keyFrame = picture->FrameType == D3D12DDI_VIDEO_ENCODER_FRAME_TYPE_HEVC_0080_IDR_FRAME;
            if ((!command.keyFrame && picture->FrameType != D3D12DDI_VIDEO_ENCODER_FRAME_TYPE_HEVC_0080_P_FRAME) ||
                command.pictureOrder > INT32_MAX || (command.keyFrame && command.pictureOrder) ||
                picture->Flags || picture->slice_pic_parameter_set_id > 63 || hevcEncodeLevel(description, options) == UINT32_MAX)
                return DXGI_ERROR_UNSUPPORTED;
            command.frameNumber = command.idrId = command.pocType = 0;
            command.ppsId = picture->slice_pic_parameter_set_id;
        } else {
            const bool key = picture->FrameType == D3D12DDI_VIDEO_ENCODER_FRAME_TYPE_H264_0080_IDR_FRAME;
            const bool overrideCount = picture->Flags ==
                D3D12DDI_VIDEO_ENCODER_PICTURE_CONTROL_CODEC_DATA_H264_FLAG_0099_0_REQUEST_NUM_REF_IDX_ACTIVE_OVERRIDE_FLAG_SLICE &&
                list->device->enabledVideoVersion >= D3D12DDI_FEATURE_VERSION_VIDEO_0099_0;
            const auto *marking = picture->pRefPicMarkingOperationsCommands;
            const bool retirePrevious = picture->adaptive_ref_pic_marking_mode_flag != 0;
            if (retirePrevious && (key || !marking || picture->RefPicMarkingOperationsCommandsCount != 2 ||
                marking[0].memory_management_control_operation != 1 || marking[0].difference_of_pic_nums_minus1 ||
                marking[1].memory_management_control_operation)) return DXGI_ERROR_UNSUPPORTED;
            if ((!key && picture->FrameType != D3D12DDI_VIDEO_ENCODER_FRAME_TYPE_H264_0080_P_FRAME) ||
                (gop->pic_order_cnt_type != 0 && gop->pic_order_cnt_type != 2) || gop->log2_max_frame_num_minus4 > 12 ||
                (picture->Flags && !overrideCount) || (!retirePrevious && picture->RefPicMarkingOperationsCommandsCount) ||
                picture->pic_parameter_set_id > 255 || picture->idr_pic_id > 65535) return DXGI_ERROR_UNSUPPORTED;
            if (!encoder->transform8x8) options.avcProfile = VideoAvcProfile::Main;
            command.keyFrame = key;
            command.frameNumber = picture->FrameDecodingOrderNumber;
            command.ppsId = picture->pic_parameter_set_id;
            command.idrId = picture->idr_pic_id;
            command.flags = (retirePrevious && reference ? EncodeAvcRetirePrevious : 0u) |
                (overrideCount && !key ? EncodeAvcOverrideReferenceCount : 0u) |
                (options.avcProfile == VideoAvcProfile::High ? EncodeAvcTransform8x8 : 0u) |
                (options.cabac ? EncodeAvcCabac : 0u);
            command.pocType = gop->pic_order_cnt_type;
            command.frameBits = gop->log2_max_frame_num_minus4 + 4;
        }
        if (picture->List0ReferenceFramesCount != (command.keyFrame ? 0u : 1u)) return DXGI_ERROR_UNSUPPORTED;
        if (!command.keyFrame) {
            if (!picture->pList0ReferenceFrames || !picture->pReferenceFramesReconPictureDescriptors ||
                picture->pList0ReferenceFrames[0] >= picture->ReferenceFramesReconPictureDescriptorsCount)
                return E_INVALIDARG;
            const auto &entry = picture->pReferenceFramesReconPictureDescriptors[picture->pList0ReferenceFrames[0]];
            const auto index = entry.ReconstructedPictureResourceIndex;
            if (index >= refs.NumTexture2Ds || entry.IsLongTermReference) return DXGI_ERROR_UNSUPPORTED;
            if constexpr (hevc) {
                if (!entry.IsRefUsedByCurrentPic || entry.TemporalLayerIndex ||
                    entry.PictureOrderCountNumber >= command.pictureOrder ||
                    command.pictureOrder - entry.PictureOrderCountNumber > (1u << (command.pocBits - 1)))
                    return DXGI_ERROR_UNSUPPORTED;
            }
            return setReference(index);
        }
        return S_OK;
    };
    const auto prepared = av1 ? prepareAv1() : options.hevc.minCuLog2 ? prepare(frame.pHEVCPicData, group.pHEVCGroupOfPictures) :
        prepare(frame.pH264PicData, group.pH264GroupOfPictures);
    if (FAILED(prepared)) return list->error(prepared);
    list->record([&](CommandStream &stream) {
        std::lock_guard<std::mutex> lock(heap->mutex);
        if (!heap->session) {
            const auto status = list->device->transport.openVideoCodec(description, &options,
                static_cast<UINT>(options.wireBytes()), heap->session, nullptr, VideoPacketMode::NativeEncode);
            if (FAILED(status)) return list->error(status);
            heap->options = options;
            heap->active = description;
        } else if (std::memcmp(&options, &heap->options, sizeof(options)) ||
            std::memcmp(&description, &heap->active, sizeof(description))) return list->error(DXGI_ERROR_UNSUPPORTED);
        if (list->videoHeaps.empty() || list->videoHeaps.back() != heap) list->videoHeaps.push_back(heap);
        auto &packet = stream.reserveCommand<EncodeFrameCommand>(CommandOpcode::EncodeFrame);
        command.header = packet.header;
        packet = command;
        traceDdi("EncodeFrame", heap->session, options.hevc.minCuLog2 || av1 ? packet.pictureOrder : packet.frameNumber);
        packet.encoder = heap->session;
        packet.input = source->identity;
        packet.bitstream = bits->identity;
        packet.metadata = metadata->identity;
        packet.offset = data.Offset;
        packet.bytes = std::min<UINT64>(bits->description.width - data.Offset, 64ull * 1024 * 1024);
        packet.metadataOffset = meta.Offset;
        packet.inputSlice = input->InputFrameSubresource;
        packet.reconstruction = reference ? reconstructed->identity : 0;
        packet.reconstructionSlice = reference ? recon.InputFrameSubresource : 0;
    });
}

void APIENTRY resolveMetadata(D3D12DDI_HCOMMANDLIST handle,
    const D3D12DDI_VIDEO_ENCODER_RESOLVE_METADATA_INPUT_ARGUMENTS_0080_2 *input,
    const D3D12DDI_VIDEO_ENCODER_RESOLVE_METADATA_OUTPUT_ARGUMENTS_0082_0 *output)
{
    auto *list = static_cast<CommandList *>(handle.pDrvPrivate);
    if (!list) return;
    if (!input || !output) return list->error(E_INVALIDARG);
    const bool hevc = input->EncoderCodec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC;
    const bool av1 = input->EncoderCodec == D3D12DDI_VIDEO_ENCODER_CODEC_0095_AV1;
    const auto metadataBytes = encoderMetadataBytes(av1);
    if ((!hevc && !av1 && input->EncoderCodec != D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264) ||
        (input->EncoderInputFormat != DXGI_FORMAT_NV12 && !((av1 || hevc) && input->EncoderInputFormat == DXGI_FORMAT_P010)))
        return list->error(E_INVALIDARG);
    const auto &src = input->HWLayoutEncoderMetadataDrvBuffer;
    const auto &dst = output->ResolvedLayoutEncoderMetadataDrvBuffer;
    const auto *source = buffer(list->device, src.hDrvBuffer, src.Offset, metadataBytes);
    const auto *destination = buffer(list->device, dst.hDrvBuffer, dst.Offset, metadataBytes);
    if (!source || !destination || source == destination || ((src.Offset | dst.Offset) & 7))
        return list->error(E_INVALIDARG);
    list->record([&](CommandStream &stream) {
        traceDdi("ResolveEncoderOutputMetadata", source->identity, destination->identity);
        stream.CopyBufferRegion(destination->identity, dst.Offset, source->identity, src.Offset, metadataBytes);
    });
}
}

bool ownsEncoderPageable(const Device &device, const D3D12DDI_HANDLE_AND_TYPE &object)
{
    if (!object.Handle) return false;
    if (object.Type == D3D12DDI_HT_0080_VIDEO_ENCODER)
        return static_cast<const VideoEncoder *>(object.Handle)->device == &device;
    const auto &heap = *static_cast<const EncoderHeap *>(object.Handle);
    return heap && heap->device == &device;
}

void installEncoder(D3D12DDI_DEVICE_FUNCS_VIDEO_0082_0 &table)
{
    table.pfnCalcPrivateVideoEncoderSize = &encoderSize;
    table.pfnCreateVideoEncoder = &createEncoder;
    table.pfnDestroyVideoEncoder = &destroyEncoder;
    table.pfnCalcPrivateVideoEncoderHeapSize = &encoderHeapSize;
    table.pfnCreateVideoEncoderHeap = &createEncoderHeap;
    table.pfnDestroyVideoEncoderHeap = &destroyEncoderHeap;
}

void installEncoder(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0094 &table)
{
    table.pfnEncodeFrame = &encodeFrame;
    table.pfnResolveEncoderOutputMetadata = &resolveMetadata;
}
}
