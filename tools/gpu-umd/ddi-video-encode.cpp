#include "ddi-video.h"
#include "ddi-resources.h"
#include <algorithm>
#include <cstring>

namespace asb::ddi {
namespace {
constexpr UINT metadataBytes = sizeof(D3D12DDI_VIDEO_ENCODER_OUTPUT_METADATA_0083_0) +
    sizeof(D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_METADATA_0083_0);
static_assert(metadataBytes == 96);

struct VideoEncoder {
    Device *device;
    VideoEncoderConfiguration options;
    bool transform8x8;
};

struct EncoderHeapState : VideoHeapState {
    EncoderHeapState(Device *device, VideoCodecDescription description, VideoAvcProfile profile)
        : VideoHeapState(device, description), profile(profile) {}
    VideoAvcProfile profile;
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
        !nativeEncodeFormat(*device, args->InputFormat)) return DXGI_ERROR_UNSUPPORTED;
    const auto flags = args->CodecConfiguration.pH264Config->ConfigurationFlags;
    ::new (output.pDrvPrivate) VideoEncoder{device, options,
        (flags & D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_USE_ADAPTIVE_8x8_TRANSFORM_0080) != 0};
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
    if (args->Flags || args->ResolutionsListCount != 1 ||
        !encoderDescription(args->EncodeCodec, args->EncodeProfile, DXGI_FORMAT_UNKNOWN, description, options))
        return DXGI_ERROR_UNSUPPORTED;
    description.width = args->pResolutionList->Width;
    description.height = args->pResolutionList->Height;
    bool supported = false;
    auto status = device->transport.queryVideoCodec(description, supported, VideoCodecNativeEncode, nullptr,
        &options, static_cast<UINT>(options.wireBytes()));
    if (FAILED(status) || !supported) return FAILED(status) ? status : DXGI_ERROR_UNSUPPORTED;
    try {
        ::new (output.pDrvPrivate) EncoderHeap(std::make_shared<EncoderHeapState>(device, description, options.avcProfile));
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

const Resource *surface(const EncoderHeapState &heap, D3D12DDI_HRESOURCE handle, UINT slice)
{
    auto *resource = static_cast<const Resource *>(handle.pDrvPrivate);
    if (!resource || resource->device != heap.device || !resource->identity || resource->sparseTotalTiles)
        return nullptr;
    const auto &d = resource->description;
    return d.dimension == D3D12DDI_RT_TEXTURE2D && d.mipLevels == 1 && d.sampleCount == 1 &&
        slice < d.depthOrArraySize && d.format == heap.description.format && d.width >= heap.description.width &&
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
    if (!heap || heap->device != list->device || heap->profile != encoder->options.avcProfile)
        return list->error(E_INVALIDARG);
    const auto &sequence = input->SequenceControlDesc;
    const auto &group = sequence.CodecGopSequence;
    const auto *gop = group.pH264GroupOfPictures;
    const auto &control = input->PictureControlDesc;
    const auto &frame = control.PictureControlCodecData;
    const auto *picture = frame.pH264PicData;
    auto description = heap->description;
    auto options = encoder->options;
    if (!picture || frame.DataSize != sizeof(*picture) || !gop || group.DataSize != sizeof(*gop) ||
        sequence.PictureTargetResolution.Width != description.width ||
        sequence.PictureTargetResolution.Height != description.height) return list->error(E_INVALIDARG);
    const bool key = picture->FrameType == D3D12DDI_VIDEO_ENCODER_FRAME_TYPE_H264_0080_IDR_FRAME;
    const bool overrideCount = picture->Flags ==
        D3D12DDI_VIDEO_ENCODER_PICTURE_CONTROL_CODEC_DATA_H264_FLAG_0099_0_REQUEST_NUM_REF_IDX_ACTIVE_OVERRIDE_FLAG_SLICE &&
        list->device->enabledVideoVersion >= D3D12DDI_FEATURE_VERSION_VIDEO_0099_0;
    const auto *marking = picture->pRefPicMarkingOperationsCommands;
    const bool retirePrevious = picture->adaptive_ref_pic_marking_mode_flag != 0;
    if (retirePrevious && (key || !marking || picture->RefPicMarkingOperationsCommandsCount != 2 ||
        marking[0].memory_management_control_operation != 1 || marking[0].difference_of_pic_nums_minus1 ||
        marking[1].memory_management_control_operation)) return list->error(DXGI_ERROR_UNSUPPORTED);
    if ((!key && picture->FrameType != D3D12DDI_VIDEO_ENCODER_FRAME_TYPE_H264_0080_P_FRAME) ||
        sequence.SelectedLayoutMode || sequence.IntraRefreshConfig.Mode || sequence.IntraRefreshConfig.IntraRefreshDuration ||
        (sequence.Flags && sequence.Flags != D3D12DDI_VIDEO_ENCODER_SEQUENCE_CONTROL_FLAG_0082_0_GOP_SEQUENCE_CHANGE) ||
        gop->PPicturePeriod > 1 || (gop->pic_order_cnt_type != 0 && gop->pic_order_cnt_type != 2) ||
        gop->log2_max_frame_num_minus4 > 12 || gop->log2_max_pic_order_cnt_lsb_minus4 > 12 ||
        picture->TemporalLayerIndex || (picture->Flags && !overrideCount) || picture->QPMapValuesCount || picture->List1ReferenceFramesCount ||
        picture->List0ReferenceFramesCount != (key ? 0u : 1u) || (!retirePrevious && picture->RefPicMarkingOperationsCommandsCount) ||
        picture->List0RefPicModificationsCount || picture->List1RefPicModificationsCount ||
        picture->pic_parameter_set_id > 255 || picture->idr_pic_id > 65535 ||
        !encoderRateControl(sequence.RateControl, description, options)) return list->error(DXGI_ERROR_UNSUPPORTED);
    const auto &data = output->CompressedBitstream;
    const auto &meta = output->HWLayoutEncoderMetadataDrvBuffer;
    const auto &recon = output->ReconstructedPicture;
    const auto *source = surface(*heap, input->hDrvInputTexture2D, input->InputFrameSubresource);
    const auto *bits = buffer(list->device, data.hDrvBuffer, data.Offset, 1);
    const auto *metadata = buffer(list->device, meta.hDrvBuffer, meta.Offset, metadataBytes);
    const bool reference = (control.Flags & D3D12DDI_VIDEO_ENCODER_PICTURE_CONTROL_FLAG_0080_USED_AS_REFERENCE_PICTURE) != 0;
    const auto *reconstructed = surface(*heap, recon.hDrvTexture2D, recon.InputFrameSubresource);
    if (!source || !bits || !metadata || bits == metadata || (meta.Offset & 7) ||
        (reference && !reconstructed)) return list->error(E_INVALIDARG);
    if (!encoder->transform8x8) options.avcProfile = VideoAvcProfile::Main;
    list->record([&](CommandStream &stream) {
        std::lock_guard<std::mutex> lock(heap->mutex);
        ObjectId previousId = 0;
        UINT previousSlice = 0;
        if (!key) {
            const auto &refs = control.ReferenceFrames;
            if (!picture->pList0ReferenceFrames || !picture->pReferenceFramesReconPictureDescriptors ||
                !refs.hDrvTexture2Ds || picture->pList0ReferenceFrames[0] >= picture->ReferenceFramesReconPictureDescriptorsCount)
                return list->error(E_INVALIDARG);
            const auto &entry = picture->pReferenceFramesReconPictureDescriptors[picture->pList0ReferenceFrames[0]];
            const auto index = entry.ReconstructedPictureResourceIndex;
            if (index >= refs.NumTexture2Ds || entry.IsLongTermReference) return list->error(DXGI_ERROR_UNSUPPORTED);
            const UINT slice = refs.pSubresources ? refs.pSubresources[index] : 0;
            const auto *previous = surface(*heap, refs.hDrvTexture2Ds[index], slice);
            if (!previous) return list->error(E_INVALIDARG);
            previousId = previous->identity;
            previousSlice = slice;
        }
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
        traceDdi("EncodeFrame", heap->session, picture->FrameDecodingOrderNumber);
        packet.encoder = heap->session;
        packet.input = source->identity;
        packet.bitstream = bits->identity;
        packet.metadata = metadata->identity;
        packet.offset = data.Offset;
        packet.bytes = std::min<UINT64>(bits->description.width - data.Offset, 64ull * 1024 * 1024);
        packet.metadataOffset = meta.Offset;
        packet.inputSlice = input->InputFrameSubresource;
        packet.keyFrame = key;
        packet.pictureOrder = picture->PictureOrderCountNumber;
        packet.frameNumber = picture->FrameDecodingOrderNumber;
        packet.ppsId = picture->pic_parameter_set_id;
        packet.idrId = picture->idr_pic_id;
        packet.flags = (retirePrevious && reference ? EncodeAvcRetirePrevious : 0u) |
            (overrideCount && !key ? EncodeAvcOverrideReferenceCount : 0u) |
            (options.avcProfile == VideoAvcProfile::High ? EncodeAvcTransform8x8 : 0u) |
            (options.cabac ? EncodeAvcCabac : 0u);
        packet.pocType = gop->pic_order_cnt_type;
        packet.pocBits = gop->log2_max_pic_order_cnt_lsb_minus4 + 4;
        packet.frameBits = gop->log2_max_frame_num_minus4 + 4;
        packet.reference = previousId;
        packet.referenceSlice = previousSlice;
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
    if (!input || !output || input->EncoderCodec != D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264 ||
        input->EncoderInputFormat != DXGI_FORMAT_NV12) return list->error(E_INVALIDARG);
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
