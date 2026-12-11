#include "ddi11-video.h"
#include "video-decode-av1.h"
#include "video-decode-profiles.h"
#include "video-process.h"
#pragma warning(push)
#pragma warning(disable : 4201)
#include <dxva.h>
#pragma warning(pop)
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>

namespace asb::ddi11 {
namespace {

struct VideoSurface {
    Resource resource;
    UINT slice = 0;
    GUID profile{};
};

const DecodeProfile *av1Profile(const GUID &guid)
{
    for (const auto &profile : profiles)
        if (profile.mode == VideoPacketMode::DxvaAv1 && profile.guid == guid) return &profile;
    return nullptr;
}

bool supported(Device &device, const D3D11_1DDI_VIDEO_DECODER_DESC &desc)
{
    const auto *profile = av1Profile(desc.Guid);
    return profile && desc.SampleWidth && desc.SampleHeight &&
        supports(device.transport, *profile, desc.SampleWidth, desc.SampleHeight, {30, 1}, 0, 0, desc.OutputFormat);
}

bool validSurface(const VideoSurface &surface, const VideoCodecDescription &description)
{
    if (!surface.resource || !surface.resource->identity) return false;
    const auto &d = surface.resource->description;
    return d.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        d.width >= description.width && d.height >= description.height &&
        d.format == description.format && d.mipLevels == 1 &&
        d.sampleCount == 1 && surface.slice < d.depthOrArraySize;
}

D3D11_1DDI_VIDEO_DECODER_CONFIG configuration()
{
    D3D11_1DDI_VIDEO_DECODER_CONFIG config{};
    config.guidConfigBitstreamEncryption = noEncryption;
    config.guidConfigMBcontrolEncryption = noEncryption;
    config.guidConfigResidDiffEncryption = noEncryption;
    config.ConfigBitstreamRaw = 1;
    config.ConfigMinRenderTargetBuffCount = 9;
    config.ConfigDecoderSpecific = 1u << 14;
    return config;
}

unsigned bufferIndex(D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE type)
{
    switch (type) {
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS: return 0;
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL: return 1;
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM: return 2;
    default: return 3;
    }
}

struct FrameBuffer {
    Resource resource;
    UINT offset = 0, bytes = 0;
    std::vector<std::byte> data;
};

struct PendingStatus {
    Resource buffer;
    UINT64 completion = 0;
    DXVA_Status_AV1 status{};
};

class Av1Decoder {
public:
    Av1Decoder(Device &owner, const D3D11_1DDI_VIDEO_DECODER_DESC &desc)
        : device(owner), description(codecDescription(*av1Profile(desc.Guid), desc.OutputFormat,
            desc.SampleWidth, desc.SampleHeight, {30, 1}, 0)), profile(desc.Guid) {}
    ~Av1Decoder()
    {
        if (session) device.transport.release(session);
        if (query) device.transport.release(query);
    }

    HRESULT initialize()
    {
        auto status = device.transport.openVideoCodec(description, nullptr, 0, session, nullptr, VideoPacketMode::DxvaAv1);
        if (SUCCEEDED(status)) status = device.transport.createQueryHeap(VideoDecodeStatisticsHeap, 1, query);
        return status;
    }

    HRESULT begin(const VideoSurface &surface)
    {
        if (output.resource || !validSurface(surface, description) || surface.profile != profile ||
            &surface.resource->device != &device) return E_INVALIDARG;
        auto status = collect();
        if (FAILED(status)) return status;
        output = surface;
        return S_OK;
    }

    HRESULT submit(UINT count, const D3DWDDM2_4DDI_VIDEO_DECODER_BUFFER_DESC *args)
    try {
        if (!output.resource || !count || !args) return E_INVALIDARG;
        std::array<FrameBuffer, 3> additions{};
        for (UINT i = 0; i != count; ++i) {
            const auto &arg = args[i];
            const auto index = bufferIndex(arg.BufferType);
            if (index >= additions.size() || buffers[index].resource || additions[index].resource ||
                arg.pIV || arg.IVSize || arg.SubSampleMappingCount || arg.cBlocksStripeEncrypted ||
                arg.cBlocksStripeClear) return E_INVALIDARG;
            auto res = resource(device, arg.hResource);
            const void *data = nullptr;
            if (!res) return E_INVALIDARG;
            const auto status = res->cpuBytes(arg.DataOffset, arg.DataSize, data);
            if (FAILED(status)) return status;
            auto &buffer = additions[index];
            buffer.resource = std::move(res);
            buffer.offset = arg.DataOffset;
            buffer.bytes = arg.DataSize;
            if (index != 2) {
                const auto *first = static_cast<const std::byte *>(data);
                buffer.data.assign(first, first + arg.DataSize);
            }
        }
        for (unsigned i = 0; i != additions.size(); ++i)
            if (additions[i].resource) buffers[i] = std::move(additions[i]);
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

    HRESULT end()
    {
        const auto status = decode();
        output = {};
        buffers = {};
        return status;
    }

    HRESULT getStatus(void *data, UINT bytes)
    {
        if (!data || !bytes || bytes % sizeof(DXVA_Status_AV1)) return E_INVALIDARG;
        const auto result = collect();
        if (FAILED(result)) return result;
        std::memset(data, 0, bytes);
        auto *dst = static_cast<std::byte *>(data);
        for (UINT i = 0; i != bytes / sizeof(DXVA_Status_AV1) && !completed.empty(); ++i) {
            std::memcpy(dst + i * sizeof(DXVA_Status_AV1), &completed.front(), sizeof(DXVA_Status_AV1));
            completed.pop_front();
        }
        return S_OK;
    }

    Device &device;
    const VideoCodecDescription description;
    const GUID profile;

private:
    HRESULT collect()
    try {
        if (pending.empty()) return S_OK;
        UINT64 value = 0;
        const auto result = device.completedValue(value);
        if (FAILED(result)) return result;
        while (!pending.empty() && pending.front().completion <= value) {
            auto &entry = pending.front();
            VideoDecodeStatistics stats{};
            std::memcpy(&stats, entry.buffer->mapped.allocation.cpu, sizeof(stats));
            entry.status.Status = static_cast<UCHAR>(stats.status);
            entry.status.NumMbsAffected = static_cast<USHORT>(std::min<std::uint64_t>(stats.macroblocksAffected, UINT16_MAX));
            entry.status.BufType = entry.status.Status ? DXVA_BITSTREAM_DATA_BUFFER : 0xff;
            completed.push_back(entry.status);
            freeStatusBuffers.push_back(std::move(entry.buffer));
            pending.pop_front();
        }
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

    HRESULT decode()
    try {
        if (!output.resource || !buffers[0].resource || !buffers[1].resource || !buffers[2].resource ||
            buffers[2].bytes > maxBitstreamBytes) return E_INVALIDARG;
        Av1DecodeFrame frame;
        auto status = frame.prepare(description, buffers[0].data.data(), buffers[0].bytes,
            buffers[1].data.data(), buffers[1].bytes, buffers[2].bytes);
        if (FAILED(status)) return status;
        if (frame.currentPicture == 255) return E_INVALIDARG;
        VideoSurface referenceOutput = output;
        if (frame.applyGrain) {
            referenceOutput = {};
            referenceOutput.profile = profile;
            referenceOutput.resource = std::make_shared<ResourceStorage>(device);
            auto &resource = *referenceOutput.resource;
            resource.description = output.resource->description;
            resource.description.depthOrArraySize = 1;
            resource.description.flags = D3D12_RESOURCE_FLAG_NONE;
            status = device.transport.createTexture(resource.description, resource.identity);
            if (FAILED(status)) return status;
        }
        std::array<DxvaVp9Reference, 8> refs{};
        std::array<bool, 255> retained{};
        for (unsigned slot = 0; slot != refs.size(); ++slot) {
            const auto index = frame.referenceIndices[slot];
            if (index == 255) continue;
            if (index == frame.currentPicture || !validSurface(references[index], description)) return E_INVALIDARG;
            const auto &ref = references[index];
            if ((ref.resource == referenceOutput.resource && ref.slice == referenceOutput.slice) ||
                (ref.resource == output.resource && ref.slice == output.slice)) return E_INVALIDARG;
            retained[index] = true;
            refs[slot] = {ref.resource->identity, ref.slice, 0};
        }
        Resource statsBuffer;
        if (!freeStatusBuffers.empty()) {
            statsBuffer = std::move(freeStatusBuffers.back());
            freeStatusBuffers.pop_back();
        } else {
            statsBuffer = std::make_shared<ResourceStorage>(device);
            status = device.transport.createMappedBuffer(sizeof(VideoDecodeStatistics), statsBuffer->mapped);
            if (FAILED(status)) return status;
            statsBuffer->identity = statsBuffer->mapped.object;
        }
        PendingStatus receipt{};
        receipt.buffer = statsBuffer;
        DXVA_PicParams_AV1 params{};
        std::memcpy(&params, buffers[0].data.data(), sizeof(params));
        receipt.status.StatusReportFeedbackNumber = params.StatusReportFeedbackNumber;
        receipt.status.CurrPic.Index = frame.currentPicture;
        receipt.status.CurrPic.width = params.width;
        receipt.status.CurrPic.height = params.height;
        CommandStream recording;
        frame.record(recording, session, buffers[2].resource->identity, buffers[2].offset, buffers[2].bytes,
            referenceOutput.resource->identity, referenceOutput.slice,
            frame.applyGrain ? output.resource->identity : 0, frame.applyGrain ? output.slice : 0, refs);
        auto &queryPacket = recording.reserveCommand<QueryCommand>(CommandOpcode::EndQuery);
        queryPacket.heap = query;
        queryPacket.type = VideoDecodeStatisticsQuery;
        auto &resolve = recording.reserveCommand<ResolveQueryCommand>(CommandOpcode::ResolveQueryData);
        resolve.heap = query;
        resolve.type = VideoDecodeStatisticsQuery;
        resolve.count = 1;
        resolve.destination = statsBuffer->identity;
        for (const auto &res : {buffers[2].resource, output.resource, referenceOutput.resource, statsBuffer}) {
            status = device.keep(res);
            if (FAILED(status)) return status;
        }
        for (unsigned i = 0; i != retained.size(); ++i) {
            if (!retained[i]) continue;
            status = device.keep(references[i].resource);
            if (FAILED(status)) return status;
        }
        pending.push_back(std::move(receipt));
        device.commands.append(recording);
        status = device.flush();
        if (FAILED(status)) { pending.pop_back(); return status; }
        pending.back().completion = device.lastSubmitted();
        for (unsigned i = 0; i != retained.size(); ++i)
            if (!retained[i]) references[i] = {};
        references[frame.currentPicture] = std::move(referenceOutput);
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

    ObjectId session = 0, query = 0;
    VideoSurface output;
    std::array<VideoSurface, 255> references{};
    std::array<FrameBuffer, 3> buffers{};
    std::deque<PendingStatus> pending;
    std::deque<DXVA_Status_AV1> completed;
    std::vector<Resource> freeStatusBuffers;
};

Device &getDevice(D3D10DDI_HDEVICE h)
{
    return *static_cast<Device *>(h.pDrvPrivate);
}

Av1Decoder *getDecoder(Device &device, D3D11_1DDI_HDECODE h)
{
    auto *decoder = static_cast<Av1Decoder *>(h.pDrvPrivate);
    return decoder && &decoder->device == &device ? decoder : nullptr;
}

void APIENTRY profileCount(D3D10DDI_HDEVICE handle, UINT *count)
{
    auto &device = getDevice(handle);
    *count = 0;
    for (const auto &profile : profiles)
        if (profile.mode == VideoPacketMode::DxvaAv1 && supports(device.transport, profile, 1920, 1080, {30, 1}, 0))
            ++*count;
}

void APIENTRY profile(D3D10DDI_HDEVICE handle, UINT index, GUID *guid)
{
    auto &device = getDevice(handle);
    *guid = {};
    for (const auto &candidate : profiles) {
        if (candidate.mode != VideoPacketMode::DxvaAv1 || !supports(device.transport, candidate, 1920, 1080, {30, 1}, 0))
            continue;
        if (!index--) { *guid = candidate.guid; return; }
    }
    device.error(E_INVALIDARG);
}

void APIENTRY checkFormat(D3D10DDI_HDEVICE handle, const GUID *guid, DXGI_FORMAT format, BOOL *supportedFormat)
{
    auto &device = getDevice(handle);
    *supportedFormat = guid && supported(device, {*guid, 1920, 1080, format});
}

void APIENTRY configCount(D3D10DDI_HDEVICE handle, const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT *count)
{
    *count = desc && supported(getDevice(handle), *desc) ? 1u : 0u;
}

void APIENTRY config(D3D10DDI_HDEVICE handle, const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT index,
    D3D11_1DDI_VIDEO_DECODER_CONFIG *out)
{
    *out = {};
    auto &device = getDevice(handle);
    if (index || !desc || !supported(device, *desc)) return device.error(E_INVALIDARG);
    *out = configuration();
}

void APIENTRY bufferCount(D3D10DDI_HDEVICE handle, const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT *count)
{
    *count = desc && supported(getDevice(handle), *desc) ? 3u : 0u;
}

void APIENTRY bufferInfo(D3D10DDI_HDEVICE handle, const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT index,
    D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *info)
{
    auto &device = getDevice(handle);
    *info = {};
    if (!desc || index >= 3 || !supported(device, *desc)) return device.error(E_INVALIDARG);
    constexpr D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO buffers[]{
        {D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, sizeof(DXVA_PicParams_AV1), D3D10_DDI_USAGE_DYNAMIC},
        {D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL, 64u * 64u * sizeof(DXVA_Tile_AV1), D3D10_DDI_USAGE_DYNAMIC},
        {D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM, maxBitstreamBytes, D3D10_DDI_USAGE_DYNAMIC},
    };
    *info = buffers[index];
}

SIZE_T APIENTRY decoderSize(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODER *)
{
    return sizeof(Av1Decoder);
}

HRESULT APIENTRY createDecoder(D3D10DDI_HDEVICE handle, const D3D11_1DDIARG_CREATEVIDEODECODER *args,
    D3D11_1DDI_HDECODE h, D3D11_1DDI_HRTDECODE)
try {
    auto &device = getDevice(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!args || !h.pDrvPrivate || !supported(device, args->Desc)) return E_INVALIDARG;
    const auto expected = configuration();
    if (args->Config.guidConfigBitstreamEncryption != expected.guidConfigBitstreamEncryption ||
        args->Config.guidConfigMBcontrolEncryption != expected.guidConfigMBcontrolEncryption ||
        args->Config.guidConfigResidDiffEncryption != expected.guidConfigResidDiffEncryption ||
        args->Config.ConfigBitstreamRaw != expected.ConfigBitstreamRaw) return DXGI_ERROR_UNSUPPORTED;
    auto *decoder = ::new (h.pDrvPrivate) Av1Decoder(device, args->Desc);
    const auto result = decoder->initialize();
    if (FAILED(result)) decoder->~Av1Decoder();
    return result;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void APIENTRY destroyDecoder(D3D10DDI_HDEVICE handle, D3D11_1DDI_HDECODE h)
{
    auto &device = getDevice(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (auto *decoder = getDecoder(device, h)) decoder->~Av1Decoder();
}

SIZE_T APIENTRY viewSize(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *)
{
    return sizeof(VideoSurface);
}

HRESULT APIENTRY createView(D3D10DDI_HDEVICE handle, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *args,
    D3D11_1DDI_HVIDEODECODEROUTPUTVIEW h, D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW)
{
    auto &device = getDevice(handle);
    if (!args || !h.pDrvPrivate || args->MipSlice || args->ArraySize != 1 || !av1Profile(args->DecodeProfile))
        return E_INVALIDARG;
    auto res = resource(device, args->hDrvResource);
    if (!res || args->FirstArraySlice >= res->description.depthOrArraySize ||
        !profileFormat(*av1Profile(args->DecodeProfile), static_cast<DXGI_FORMAT>(res->description.format)))
        return E_INVALIDARG;
    ::new(h.pDrvPrivate) VideoSurface{std::move(res), args->FirstArraySlice, args->DecodeProfile};
    return S_OK;
}

void APIENTRY destroyView(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW h)
{
    if (h.pDrvPrivate) static_cast<VideoSurface *>(h.pDrvPrivate)->~VideoSurface();
}

HRESULT APIENTRY beginFrame(D3D10DDI_HDEVICE handle, D3D11_1DDI_HDECODE h,
    const D3DWDDM2_4DDIARG_VIDEODECODERBEGINFRAME *args)
{
    auto &device = getDevice(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto *decoder = getDecoder(device, h);
    if (!decoder || !args || !args->hOutputView.pDrvPrivate || args->pContentKey || args->ContentKeySize)
        return E_INVALIDARG;
    for (const auto &hist : args->Histograms)
        if (hist.hBuffer.pDrvPrivate) return DXGI_ERROR_UNSUPPORTED;
    return decoder->begin(*static_cast<VideoSurface *>(args->hOutputView.pDrvPrivate));
}

HRESULT APIENTRY submitBuffers(D3D10DDI_HDEVICE handle, D3D11_1DDI_HDECODE h, UINT count,
    const D3DWDDM2_4DDI_VIDEO_DECODER_BUFFER_DESC *args)
{
    auto &device = getDevice(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto *decoder = getDecoder(device, h);
    return decoder ? decoder->submit(count, args) : E_INVALIDARG;
}

HRESULT APIENTRY submitLegacy(D3D10DDI_HDEVICE handle, D3D11_1DDI_HDECODE h, UINT count,
    const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *args)
try {
    if (!count || !args) return E_INVALIDARG;
    std::vector<D3DWDDM2_4DDI_VIDEO_DECODER_BUFFER_DESC> converted(count);
    for (UINT i = 0; i != count; ++i) {
        if (args[i].PartialEncryption) return DXGI_ERROR_UNSUPPORTED;
        converted[i].hResource = args[i].hResource;
        converted[i].BufferType = args[i].BufferType;
        converted[i].DataOffset = args[i].DataOffset;
        converted[i].DataSize = args[i].DataSize;
        converted[i].pIV = args[i].pIV;
        converted[i].IVSize = args[i].IVSize;
    }
    return submitBuffers(handle, h, count, converted.data());
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void APIENTRY endFrame(D3D10DDI_HDEVICE handle, D3D11_1DDI_HDECODE h)
{
    auto &device = getDevice(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto *decoder = getDecoder(device, h);
    device.error(decoder ? decoder->end() : E_INVALIDARG);
}

HRESULT APIENTRY extension(D3D10DDI_HDEVICE handle, D3D11_1DDI_HDECODE h,
    const D3D11_1DDIARG_VIDEODECODEREXTENSION *args)
{
    auto &device = getDevice(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto *decoder = getDecoder(device, h);
    if (!decoder || !args) return E_INVALIDARG;
    if (args->Function != 7) return E_NOTIMPL;
    return decoder->getStatus(args->pPrivateOutputData, args->PrivateOutputDataSize);
}

struct ProcessorEnum {
    Device *device;
    D3D11_1DDI_VIDEO_PROCESSOR_CONTENT_DESC description;
    bool rgb;
};

struct Processor {
    ProcessorEnum enumeration;
    RECT source{}, destination{}, target{};
    bool sourceEnabled = false, destinationEnabled = false, targetEnabled = false;
    bool sourceLegacy = true, destinationLegacy = true, yuvBackground = false;
    D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE sourceColor{}, destinationColor{};
    DXGI_COLOR_SPACE_TYPE sourceSpace = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
    DXGI_COLOR_SPACE_TYPE destinationSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE alpha = D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE_OPAQUE;
    float background[4]{0, 0, 0, 1};
};

bool rgbProcessing(Device &device)
{
    for (const auto &profile : profiles)
        if (supports(device.transport, profile, 1920, 1080, {30, 1}, 0, VideoCodecRgbProcessing))
            return true;
    return false;
}

bool processorInput(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010;
}

bool processorOutput(DXGI_FORMAT format, bool rgb)
{
    return processorInput(format) || (rgb && (format == DXGI_FORMAT_B8G8R8A8_UNORM ||
        format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R10G10B10A2_UNORM ||
        format == DXGI_FORMAT_R16G16B16A16_FLOAT));
}

ProcessorEnum *enumerator(Device &device, D3D11_1DDI_HVIDEOPROCESSORENUM h)
{
    auto *value = static_cast<ProcessorEnum *>(h.pDrvPrivate);
    return value && value->device == &device ? value : nullptr;
}

Processor *processor(Device &device, D3D11_1DDI_HVIDEOPROCESSOR h)
{
    auto *value = static_cast<Processor *>(h.pDrvPrivate);
    return value && value->enumeration.device == &device ? value : nullptr;
}

SIZE_T APIENTRY enumSize(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *)
{
    return sizeof(ProcessorEnum);
}

HRESULT APIENTRY createEnum(D3D10DDI_HDEVICE h, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *args,
    D3D11_1DDI_HVIDEOPROCESSORENUM output, D3D11_1DDI_HRTVIDEOPROCESSORENUM)
{
    auto &device = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!args || !output.pDrvPrivate) return E_INVALIDARG;
    const auto &d = args->Desc;
    if (d.InputFrameFormat != D3D11_1DDI_VIDEO_FRAME_FORMAT_PROGRESSIVE ||
        !d.InputWidth || !d.InputHeight || !d.OutputWidth || !d.OutputHeight ||
        d.InputWidth > 8192 || d.InputHeight > 8192 || d.OutputWidth > 8192 || d.OutputHeight > 8192 ||
        !video::sameRate(d.InputFrameRate, d.OutputFrameRate)) return DXGI_ERROR_UNSUPPORTED;
    ::new (output.pDrvPrivate) ProcessorEnum{&device, d, rgbProcessing(device)};
    return S_OK;
}

void APIENTRY destroyEnum(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM value)
{
    if (auto *e = enumerator(getDevice(h), value)) e->~ProcessorEnum();
}

void APIENTRY processorFormat(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM value, DXGI_FORMAT format, UINT *out)
{
    if (!out) return;
    const auto *e = enumerator(getDevice(h), value);
    *out = e ? (processorInput(format) ? UINT(D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) : 0u) |
        (processorOutput(format, e->rgb) ? UINT(D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) : 0u) : 0;
}

void APIENTRY processorCaps(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM value,
    D3D11_1DDI_VIDEO_PROCESSOR_CAPS *out)
{
    if (!out) return;
    *out = {};
    const auto *e = enumerator(getDevice(h), value);
    if (!e) return;
    if (e->rgb) {
        out->DeviceCaps = D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_NOMINAL_RANGE;
        out->FeatureCaps = D3D11_1DDI_VIDEO_PROCESSOR_FEATURE_CAPS_ALPHA_FILL;
    }
    out->RateConversionCapsCount = 1;
    out->MaxInputStreams = 1;
    out->MaxStreamStates = 1;
}

void APIENTRY rateCaps(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM value, UINT index,
    D3D11_1DDI_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS *out)
{
    auto &device = getDevice(h);
    if (!out || index || !enumerator(device, value)) return device.error(E_INVALIDARG);
    *out = {};
}

void APIENTRY processorConversion(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM value,
    D3DWDDM2_0DDI_CHECK_VIDEO_PROCESSOR_FORMAT_CONVERSION *out)
{
    if (!out) return;
    const auto *e = enumerator(getDevice(h), value);
    const video::VideoFormat src{out->InputFormat, static_cast<DXGI_COLOR_SPACE_TYPE>(out->InputColorSpace)},
        dst{out->OutputFormat, static_cast<DXGI_COLOR_SPACE_TYPE>(out->OutputColorSpace)};
    out->Supported = e && (video::processFormats(src, dst) ||
        video::processRgb(e->rgb, src, dst) != VideoRgbConversion::None);
}

SIZE_T APIENTRY processorSize(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEOPROCESSOR *)
{
    return sizeof(Processor);
}

HRESULT APIENTRY createProcessor(D3D10DDI_HDEVICE h, const D3D11_1DDIARG_CREATEVIDEOPROCESSOR *args,
    D3D11_1DDI_HVIDEOPROCESSOR out, D3D11_1DDI_HRTVIDEOPROCESSOR)
{
    auto &device = getDevice(h);
    if (!args || !out.pDrvPrivate || args->RateConversionCapsIndex) return E_INVALIDARG;
    const auto *e = enumerator(device, args->hVideoProcessorEnum);
    if (!e) return E_INVALIDARG;
    ::new (out.pDrvPrivate) Processor{*e};
    return S_OK;
}

void APIENTRY destroyProcessor(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value)
{
    if (auto *p = processor(getDevice(h), value)) p->~Processor();
}

template<class A> SIZE_T APIENTRY processorViewSize(D3D10DDI_HDEVICE, const A *)
{
    return sizeof(VideoSurface);
}

template<class A, class H, class RT, bool Input> HRESULT APIENTRY createProcessorView(D3D10DDI_HDEVICE h, const A *args,
    H out, RT)
{
    auto &device = getDevice(h);
    if (!args || !out.pDrvPrivate || args->MipSlice || args->ArraySize != 1) return E_INVALIDARG;
    if constexpr (Input) {
        if (args->FourCC) return DXGI_ERROR_UNSUPPORTED;
    }
    const auto *e = enumerator(device, args->hDrvVideoProcessorEnum);
    auto res = resource(device, args->hDrvResource);
    if (!e || !res || res->description.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        res->description.mipLevels != 1 || res->description.sampleCount != 1 ||
        args->FirstArraySlice >= res->description.depthOrArraySize) return E_INVALIDARG;
    const auto format = static_cast<DXGI_FORMAT>(res->description.format);
    if (!(Input ? processorInput(format) : processorOutput(format, e->rgb))) return DXGI_ERROR_UNSUPPORTED;
    ::new (out.pDrvPrivate) VideoSurface{std::move(res), args->FirstArraySlice, {}};
    return S_OK;
}

template<class H> void APIENTRY destroyProcessorView(D3D10DDI_HDEVICE, H handle)
{
    if (handle.pDrvPrivate) static_cast<VideoSurface *>(handle.pDrvPrivate)->~VideoSurface();
}

void APIENTRY targetRect(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value, BOOL enable, const RECT *rect)
{
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    if (!p || (enable && !rect)) return d.error(E_INVALIDARG);
    p->targetEnabled = enable;
    if (enable) p->target = *rect;
}

template<bool Source> void APIENTRY streamRect(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value, UINT stream,
    BOOL enable, const RECT *rect)
{
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    if (!p || stream || (enable && !rect)) return d.error(E_INVALIDARG);
    (Source ? p->sourceEnabled : p->destinationEnabled) = enable;
    if (enable) (Source ? p->source : p->destination) = *rect;
}

void APIENTRY backgroundColor(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value, BOOL yuv, const D3D11_1DDI_VIDEO_COLOR *color)
{
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    if (!p || !color) return d.error(E_INVALIDARG);
    p->yuvBackground = yuv;
    std::memcpy(p->background, color, sizeof(p->background));
}

void APIENTRY outputAlpha(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value,
    D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE mode, UINT stream)
{
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    if (!p || (mode == D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE_SOURCE_STREAM && stream))
        return d.error(E_INVALIDARG);
    p->alpha = mode;
}

void APIENTRY outputColor(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value,
    const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *color)
{
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    if (!p || !color) return d.error(E_INVALIDARG);
    p->destinationLegacy = true;
    p->destinationColor = *color;
}

void APIENTRY streamColor(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value, UINT stream,
    const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *color)
{
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    if (!p || stream || !color) return d.error(E_INVALIDARG);
    p->sourceLegacy = true;
    p->sourceColor = *color;
}

void APIENTRY outputColor1(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value, D3DDDI_COLOR_SPACE_TYPE color)
{
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    if (!p) return d.error(E_INVALIDARG);
    p->destinationLegacy = false;
    p->destinationSpace = static_cast<DXGI_COLOR_SPACE_TYPE>(color);
}

void APIENTRY streamColor1(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value, UINT stream, D3DDDI_COLOR_SPACE_TYPE color)
{
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    if (!p || stream) return d.error(E_INVALIDARG);
    p->sourceLegacy = false;
    p->sourceSpace = static_cast<DXGI_COLOR_SPACE_TYPE>(color);
}

DXGI_COLOR_SPACE_TYPE legacySpace(const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE &color, bool planar)
{
    if (!planar) return color.RGB_Range ? DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (color.YCbCr_xvYCC) return DXGI_COLOR_SPACE_CUSTOM;
    const bool full = color.Nominal_Range == D3D11_1DDI_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    return color.YCbCr_Matrix ? (full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709) :
        (full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601);
}

HRESULT APIENTRY processorBlt(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR value,
    D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW out, UINT, UINT count, const D3D11_1DDI_VIDEO_PROCESSOR_STREAM *streams)
try {
    auto &d = getDevice(h);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    auto *p = processor(d, value);
    const auto *dst = static_cast<VideoSurface *>(out.pDrvPrivate);
    if (!p || !dst || !dst->resource || !streams || count != 1 || !streams[0].Enable ||
        streams[0].PastFrames || streams[0].FutureFrames || streams[0].hInputSurfaceRight.pDrvPrivate)
        return DXGI_ERROR_UNSUPPORTED;
    const auto *src = static_cast<VideoSurface *>(streams[0].hInputSurface.pDrvPrivate);
    if (!src || !src->resource || (src->resource == dst->resource && src->slice == dst->slice)) return E_INVALIDARG;
    const auto &source = src->resource->description, &destination = dst->resource->description;
    const auto f = static_cast<DXGI_FORMAT>(source.format), g = static_cast<DXGI_FORMAT>(destination.format);
    const video::VideoFormat sf{f, p->sourceLegacy ? legacySpace(p->sourceColor, processorInput(f)) : p->sourceSpace};
    const video::VideoFormat df{g, p->destinationLegacy ? legacySpace(p->destinationColor, processorInput(g)) : p->destinationSpace};
    RECT sr = p->sourceEnabled ? p->source : RECT{0, 0, LONG(source.width), LONG(source.height)};
    RECT dr = p->destinationEnabled ? p->destination : RECT{0, 0, LONG(destination.width), LONG(destination.height)};
    RECT tr = p->targetEnabled ? p->target : RECT{0, 0, LONG(destination.width), LONG(destination.height)};
    const auto within = [](const RECT &r, const TextureDescription &t) {
        return r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
            UINT64(r.right) <= t.width && UINT(r.bottom) <= t.height;
    };
    if (!within(sr, source) || !within(dr, destination) || !within(tr, destination)) return E_INVALIDARG;
    const auto rgb = video::processRgb(p->enumeration.rgb, sf, df);
    if (rgb != VideoRgbConversion::None) {
        if (p->yuvBackground) return DXGI_ERROR_UNSUPPORTED;
        auto status = d.keep(src->resource);
        if (SUCCEEDED(status)) status = d.keep(dst->resource);
        if (FAILED(status)) return status;
        float bg[4];
        std::memcpy(bg, p->background, sizeof(bg));
        if (p->alpha != D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE_BACKGROUND) bg[3] = 1;
        video::recordRgb(d.commands, src->resource->identity, dst->resource->identity, src->slice, dst->slice,
            rgb, p->alpha == D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE_DESTINATION, sr, dr, tr, bg);
        return S_OK;
    }
    if (!video::processFormats(sf, df) || p->alpha != D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE_OPAQUE ||
        (dr.left != tr.left || dr.top != tr.top || dr.right != tr.right || dr.bottom != tr.bottom) || sr.right - sr.left != dr.right - dr.left ||
        sr.bottom - sr.top != dr.bottom - dr.top) return DXGI_ERROR_UNSUPPORTED;
    const D3D10_DDI_BOX box{sr.left, sr.top, 0, sr.right, sr.bottom, 1};
    return recordCopy(d, dst->resource, dst->slice, dr.left, dr.top, 0, src->resource, src->slice, &box);
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT APIENTRY protectionCaps(D3D10DDI_HDEVICE, const GUID *, const GUID *, D3D11_1DDI_VIDEO_CONTENT_PROTECTION_CAPS *caps)
{
    if (!caps) return E_INVALIDARG;
    *caps = {};
    return S_OK;
}

void APIENTRY videoCapabilities(D3D10DDI_HDEVICE h, D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY type, UINT size, void *data)
{
    auto &d = getDevice(h);
    if (!data) return d.error(E_INVALIDARG);
    std::lock_guard<std::recursive_mutex> lock(d.mutex);
    switch (type) {
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_CAPS: {
        if (size != sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_CAPS)) break;
        auto &a = *static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_CAPS *>(data);
        const auto *profile = av1Profile(a.DecodeProfile);
        a.Caps = profile && (!a.pCryptoType || *a.pCryptoType == noEncryption) &&
            supports(d.transport, *profile, a.SampleWidth, a.SampleHeight, a.FrameRate, a.BitRate) ?
            0 : D3DWDDM2_0DDI_VIDEO_DECODER_CAP_UNSUPPORTED;
        return;
    }
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_DOWNSAMPLING: {
        if (size != sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLING)) break;
        auto &a = *static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLING *>(data);
        a.Supported = a.RealTime = FALSE;
        return;
    }
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT: {
        if (size != sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT)) break;
        static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT *>(data)->Supported = FALSE;
        return;
    }
    case D3DWDDM2_4DDI_VIDEO_CAPABILITY_QUERY_DECODER_HISTOGRAM: {
        if (size != sizeof(D3DWDDM2_4DDI_VIDEO_CAPABILITY_DECODER_HISTOGRAM)) break;
        auto &a = *static_cast<D3DWDDM2_4DDI_VIDEO_CAPABILITY_DECODER_HISTOGRAM *>(data);
        a.Components = static_cast<D3DWDDM2_4DDI_VIDEO_DECODER_HISTOGRAM_COMPONENT_FLAGS>(0);
        a.BinCount = a.CounterBitDepth = 0;
        return;
    }
    default: break;
    }
    d.error(E_INVALIDARG);
}

}

void fillVideoDecoderFunctions(D3DWDDM2_4DDI_VIDEODEVICEFUNCS &table)
{
    table.pfnCalcPrivateVideoProcessorEnumSize = enumSize;
    table.pfnCreateVideoProcessorEnum = createEnum;
    table.pfnDestroyVideoProcessorEnum = destroyEnum;
    table.pfnCheckVideoProcessorFormat = processorFormat;
    table.pfnGetVideoProcessorCaps = processorCaps;
    table.pfnGetVideoProcessorRateConversionCaps = rateCaps;
    table.pfnCheckVideoProcessorFormatConversion = processorConversion;
    table.pfnCalcPrivateVideoProcessorSize = processorSize;
    table.pfnCreateVideoProcessor = createProcessor;
    table.pfnDestroyVideoProcessor = destroyProcessor;
    table.pfnCalcPrivateVideoProcessorInputViewSize = processorViewSize<D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW>;
    table.pfnCalcPrivateVideoProcessorOutputViewSize = processorViewSize<D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW>;
    table.pfnCreateVideoProcessorInputView = createProcessorView<D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW,
        D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW, D3D11_1DDI_HRTVIDEOPROCESSORINPUTVIEW, true>;
    table.pfnCreateVideoProcessorOutputView = createProcessorView<D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW,
        D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW, D3D11_1DDI_HRTVIDEOPROCESSOROUTPUTVIEW, false>;
    table.pfnDestroyVideoProcessorInputView = destroyProcessorView<D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW>;
    table.pfnDestroyVideoProcessorOutputView = destroyProcessorView<D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW>;
    table.pfnVideoProcessorSetOutputTargetRect = targetRect;
    table.pfnVideoProcessorSetStreamSourceRect = streamRect<true>;
    table.pfnVideoProcessorSetStreamDestRect = streamRect<false>;
    table.pfnVideoProcessorSetOutputBackgroundColor = backgroundColor;
    table.pfnVideoProcessorSetOutputAlphaFillMode = outputAlpha;
    table.pfnVideoProcessorSetOutputColorSpace = outputColor;
    table.pfnVideoProcessorSetStreamColorSpace = streamColor;
    table.pfnVideoProcessorSetOutputColorSpace1 = outputColor1;
    table.pfnVideoProcessorSetStreamColorSpace1 = streamColor1;
    table.pfnVideoProcessorBlt = processorBlt;
    table.pfnGetContentProtectionCaps = protectionCaps;
    table.pfnQueryVideoCapabilities = videoCapabilities;
    table.pfnGetVideoDecoderProfileCount = profileCount;
    table.pfnGetVideoDecoderProfile = profile;
    table.pfnCheckVideoDecoderFormat = checkFormat;
    table.pfnGetVideoDecoderConfigCount = configCount;
    table.pfnGetVideoDecoderConfig = config;
    table.pfnGetVideoDecoderBufferTypeCount = bufferCount;
    table.pfnGetVideoDecoderBufferInfo = bufferInfo;
    table.pfnCalcPrivateVideoDecoderSize = decoderSize;
    table.pfnCreateVideoDecoder = createDecoder;
    table.pfnDestroyVideoDecoder = destroyDecoder;
    table.pfnCalcPrivateVideoDecoderOutputViewSize = viewSize;
    table.pfnCreateVideoDecoderOutputView = createView;
    table.pfnDestroyVideoDecoderOutputView = destroyView;
    table.pfnVideoDecoderBeginFrame = beginFrame;
    table.pfnVideoDecoderSubmitBuffers = submitLegacy;
    table.pfnVideoDecoderSubmitBuffers2 = submitBuffers;
    table.pfnVideoDecoderEndFrame = endFrame;
    table.pfnVideoDecoderExtension = extension;
}

}
