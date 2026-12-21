#include "video-codec-surface.h"
#include "video-decoder-mft.h"

#include <dxgi1_6.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <vfwmsgs.h>
#include <cfgmgr32.h>
#include <winternl.h>
#pragma warning(push)
#pragma warning(disable : 4201)
#include <d3dkmthk.h>
#pragma warning(pop)
#include <initguid.h>
#define GUID_DEFS_ONLY
#include <ntddvdeo.h>
#undef GUID_DEFS_ONLY
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <deque>
#include <optional>
#include <numeric>
#include <string>
#include <thread>

namespace {
using namespace asb;
using Microsoft::WRL::ComPtr;
constexpr DWORD maxPacket = MAXDWORD, maxHeader = 65536;
constexpr auto avc = videoFourcc('a', 'v', 'c', '1'), hevc = videoFourcc('h', 'v', 'c', '1');
constexpr auto vp9 = videoFourcc('v', 'p', '0', '9');
constexpr auto av1 = videoFourcc('a', 'v', '0', '1');
constexpr auto mjpeg = videoFourcc('j', 'p', 'e', 'g');
constexpr std::size_t maxOutputTypes = 6;
std::atomic<ULONG> moduleReferences{0};
constexpr const GUID *colorAttributes[] = {&MF_MT_VIDEO_PRIMARIES, &MF_MT_TRANSFER_FUNCTION, &MF_MT_YUV_MATRIX,
    &MF_MT_VIDEO_NOMINAL_RANGE, &MF_MT_VIDEO_CHROMA_SITING, &MF_MT_MAX_MASTERING_LUMINANCE,
    &MF_MT_MIN_MASTERING_LUMINANCE, &MF_MT_MAX_LUMINANCE_LEVEL, &MF_MT_MAX_FRAME_AVERAGE_LUMINANCE_LEVEL};

struct CodecProfile {
    const CLSID &id;
    const wchar_t *name;
    std::uint32_t codec;
    std::array<const GUID *, 2> coded;
    std::array<const GUID *, maxOutputTypes> raw;
    bool probeInputSession = false;
    VideoDirection direction = VideoDirection::Decode;
};

constexpr CodecProfile profiles[] = {
    {videoAvcDecoderClass, L"App Sandbox Metal GPU H.264 Decoder", avc,
        {&MFVideoFormat_H264, &MFVideoFormat_H264_ES},
        {&MFVideoFormat_NV12, &MFVideoFormat_P010, &MFVideoFormat_YUY2, &MFVideoFormat_Y210, &MFVideoFormat_AYUV, &MFVideoFormat_Y410}},
    {videoHevcDecoderClass, L"App Sandbox Metal GPU HEVC Decoder", hevc,
        {&MFVideoFormat_HEVC, &MFVideoFormat_HEVC_ES},
        {&MFVideoFormat_NV12, &MFVideoFormat_P010, &MFVideoFormat_Y210, &MFVideoFormat_AYUV, &MFVideoFormat_Y410, &MFVideoFormat_YUY2}},
    {videoVp9DecoderClass, L"App Sandbox Metal GPU VP9 Decoder", vp9,
        {&MFVideoFormat_VP90, nullptr}, {&MFVideoFormat_NV12, &MFVideoFormat_P010}},
    {videoAv1DecoderClass, L"App Sandbox Metal GPU AV1 Decoder", av1,
        {&MFVideoFormat_AV1, nullptr}, {&MFVideoFormat_NV12, &MFVideoFormat_P010}, true},
    {videoProRes4444DecoderClass, L"App Sandbox Metal GPU ProRes 4444 Decoder", videoFourcc('a', 'p', '4', 'h'),
        {&videoProRes4444, &videoProRes4444SampleEntry}, {&MFVideoFormat_Y416}, true},
    {videoProRes4444XQDecoderClass, L"App Sandbox Metal GPU ProRes 4444 XQ Decoder", videoFourcc('a', 'p', '4', 'x'),
        {&videoProRes4444XQ, &videoProRes4444XQSampleEntry}, {&MFVideoFormat_Y416}, true},
    {videoProRes422DecoderClass, L"App Sandbox Metal GPU ProRes 422 Decoder", videoFourcc('a', 'p', 'c', 'n'),
        {&videoProRes422, &videoProRes422SampleEntry}, {&MFVideoFormat_Y210}, true},
    {videoProRes422HQDecoderClass, L"App Sandbox Metal GPU ProRes 422 HQ Decoder", videoFourcc('a', 'p', 'c', 'h'),
        {&videoProRes422HQ, &videoProRes422HQSampleEntry}, {&MFVideoFormat_Y210}, true},
    {videoProRes422LTDecoderClass, L"App Sandbox Metal GPU ProRes 422 LT Decoder", videoFourcc('a', 'p', 'c', 's'),
        {&videoProRes422LT, &videoProRes422LTSampleEntry}, {&MFVideoFormat_Y210}, true},
    {videoProRes422ProxyDecoderClass, L"App Sandbox Metal GPU ProRes 422 Proxy Decoder", videoFourcc('a', 'p', 'c', 'o'),
        {&videoProRes422Proxy, &videoProRes422ProxySampleEntry}, {&MFVideoFormat_Y210}, true},
    {videoMjpegDecoderClass, L"App Sandbox Metal GPU Motion JPEG Decoder", mjpeg,
        {&MFVideoFormat_MJPG}, {&MFVideoFormat_NV12}, true},
    {videoAvcEncoderClass, L"App Sandbox Metal GPU H.264 Encoder", avc,
        {&MFVideoFormat_H264}, {&MFVideoFormat_NV12, &MFVideoFormat_YUY2, &MFVideoFormat_AYUV}, false, VideoDirection::Encode},
    {videoHevcEncoderClass, L"App Sandbox Metal GPU HEVC Encoder", hevc,
        {&MFVideoFormat_HEVC}, {&MFVideoFormat_NV12, &MFVideoFormat_P010, &MFVideoFormat_Y210, &MFVideoFormat_AYUV, &MFVideoFormat_Y410}, false, VideoDirection::Encode},
    {videoProRes4444EncoderClass, L"App Sandbox Metal GPU ProRes 4444 Encoder", videoFourcc('a', 'p', '4', 'h'),
        {&videoProRes4444, &videoProRes4444SampleEntry}, {&MFVideoFormat_Y416}, false, VideoDirection::Encode},
    {videoProRes4444XQEncoderClass, L"App Sandbox Metal GPU ProRes 4444 XQ Encoder", videoFourcc('a', 'p', '4', 'x'),
        {&videoProRes4444XQ, &videoProRes4444XQSampleEntry}, {&MFVideoFormat_Y416}, false, VideoDirection::Encode},
    {videoProRes422EncoderClass, L"App Sandbox Metal GPU ProRes 422 Encoder", videoFourcc('a', 'p', 'c', 'n'),
        {&videoProRes422, &videoProRes422SampleEntry}, {&MFVideoFormat_Y210}, false, VideoDirection::Encode},
    {videoProRes422HQEncoderClass, L"App Sandbox Metal GPU ProRes 422 HQ Encoder", videoFourcc('a', 'p', 'c', 'h'),
        {&videoProRes422HQ, &videoProRes422HQSampleEntry}, {&MFVideoFormat_Y210}, false, VideoDirection::Encode},
    {videoProRes422LTEncoderClass, L"App Sandbox Metal GPU ProRes 422 LT Encoder", videoFourcc('a', 'p', 'c', 's'),
        {&videoProRes422LT, &videoProRes422LTSampleEntry}, {&MFVideoFormat_Y210}, false, VideoDirection::Encode},
    {videoProRes422ProxyEncoderClass, L"App Sandbox Metal GPU ProRes 422 Proxy Encoder", videoFourcc('a', 'p', 'c', 'o'),
        {&videoProRes422Proxy, &videoProRes422ProxySampleEntry}, {&MFVideoFormat_Y210}, false, VideoDirection::Encode},
    {videoMjpegEncoderClass, L"App Sandbox Metal GPU Motion JPEG Encoder", mjpeg,
        {&MFVideoFormat_MJPG}, {&MFVideoFormat_NV12}, false, VideoDirection::Encode},
};

DXGI_FORMAT decoderSurface(REFGUID subtype)
{
    if (subtype == MFVideoFormat_NV12) return DXGI_FORMAT_NV12;
    if (subtype == MFVideoFormat_P010) return DXGI_FORMAT_P010;
    if (subtype == MFVideoFormat_YUY2) return DXGI_FORMAT_YUY2;
    if (subtype == MFVideoFormat_Y210) return DXGI_FORMAT_Y210;
    if (subtype == MFVideoFormat_AYUV) return DXGI_FORMAT_AYUV;
    if (subtype == MFVideoFormat_Y410) return DXGI_FORMAT_Y410;
    if (subtype == MFVideoFormat_Y416) return DXGI_FORMAT_Y416;
    return DXGI_FORMAT_UNKNOWN;
}

std::uint32_t codecSurface(std::uint32_t codec, DXGI_FORMAT format)
{
    return codec == mjpeg && format == DXGI_FORMAT_NV12 ? VideoNV12Full : static_cast<std::uint32_t>(format);
}

struct ModuleObject {
    ModuleObject() { ++moduleReferences; }
    ~ModuleObject() { --moduleReferences; }
};

struct StreamFormat {
    VideoCodecDescription description{};
    VideoEncoderConfiguration encoder{};
    std::uint64_t decoderOptions = 0;
    std::vector<BYTE> header;
    std::array<std::optional<UINT32>, ARRAYSIZE(colorAttributes)> color;
    DXGI_FORMAT surface = DXGI_FORMAT_UNKNOWN;
    UINT outputMask = 0;
    LONG inputStride = 0;
    bool annex = false;
    bool presentationOrder = false;

    void setSurface(DXGI_FORMAT value)
    {
        surface = value;
        description.format = codecSurface(description.codec, value);
    }
};

HRESULT findGraphicsAdapter(IDXGIAdapter1 **adapter)
{
    if (!adapter) return E_POINTER;
    *adapter = nullptr;
    ComPtr<IDXGIFactory1> factory;
    auto status = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(status)) return status;
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> current;
        status = factory->EnumAdapters1(index, &current);
        if (FAILED(status)) return status;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(current->GetDesc1(&desc))) continue;
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            !std::wcscmp(desc.Description, L"App Sandbox Metal GPU")) {
            *adapter = current.Detach();
            return S_OK;
        }
    }
}

HRESULT describeHardware(IMFAttributes &attributes)
{
    ComPtr<IDXGIAdapter1> adapter;
    auto status = findGraphicsAdapter(&adapter);
    if (FAILED(status)) return status;
    DXGI_ADAPTER_DESC1 description{};
    status = adapter->GetDesc1(&description);
    if (FAILED(status)) return status;
    wchar_t vendor[16]{};
    if (swprintf_s(vendor, L"VEN_%04X", description.VendorId) < 0) return E_UNEXPECTED;
    auto interfaceClass = GUID_DISPLAY_DEVICE_ARRIVAL;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        ULONG count = 0;
        auto result = CM_Get_Device_Interface_List_SizeW(&count, &interfaceClass, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (result != CR_SUCCESS) return HRESULT_FROM_WIN32(CM_MapCrToWin32Err(result, ERROR_GEN_FAILURE));
        if (count < 2) return DXGI_ERROR_NOT_FOUND;
        std::vector<wchar_t> interfaces(count);
        result = CM_Get_Device_Interface_ListW(&interfaceClass, nullptr, interfaces.data(), count, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (result == CR_BUFFER_SMALL) continue;
        if (result != CR_SUCCESS) return HRESULT_FROM_WIN32(CM_MapCrToWin32Err(result, ERROR_GEN_FAILURE));
        for (const auto *name = interfaces.data(); *name; name += std::wcslen(name) + 1) {
            D3DKMT_OPENADAPTERFROMDEVICENAME native{};
            native.pDeviceName = name;
            if (D3DKMTOpenAdapterFromDeviceName(&native) < 0) continue;
            const D3DKMT_CLOSEADAPTER close{native.hAdapter};
            D3DKMTCloseAdapter(&close);
            if (native.AdapterLuid.LowPart != description.AdapterLuid.LowPart ||
                native.AdapterLuid.HighPart != description.AdapterLuid.HighPart) continue;
            status = attributes.SetString(MFT_ENUM_HARDWARE_URL_Attribute, name);
            if (SUCCEEDED(status)) status = attributes.SetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, vendor);
            if (SUCCEEDED(status)) status = attributes.SetUINT32(MFT_CODEC_MERIT_Attribute, 0);
            return status;
        }
        return DXGI_ERROR_NOT_FOUND;
    }
    return HRESULT_FROM_WIN32(ERROR_RETRY);
}

HRESULT decoderModulePath(std::wstring &path)
{
    static const int anchor = 0;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&anchor), &module)) return HRESULT_FROM_WIN32(GetLastError());
    path.resize(32768);
    const auto length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!length) return HRESULT_FROM_WIN32(GetLastError());
    if (length >= path.size()) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    path.resize(length);
    return S_OK;
}

LSTATUS decoderServerOwner(HKEY root, const wchar_t *server, const std::wstring &path)
{
    std::array<wchar_t, 32768> existing{};
    DWORD length = static_cast<DWORD>(sizeof existing);
    const auto status = RegGetValueW(root, server, nullptr, RRF_RT_REG_SZ, nullptr, existing.data(), &length);
    return status == ERROR_SUCCESS && _wcsicmp(existing.data(), path.c_str()) ? ERROR_ALREADY_EXISTS : status;
}

HRESULT setDecoderServer(const std::wstring &key, const std::wstring &server, const std::wstring &path, bool &created)
{
    created = false;
    HKEY registration = nullptr;
    DWORD disposition = 0;
    auto status = RegCreateKeyExW(HKEY_LOCAL_MACHINE, server.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
        KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &registration, &disposition);
    if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
    if (disposition == REG_OPENED_EXISTING_KEY) {
        status = decoderServerOwner(registration, nullptr, path);
    } else {
        const auto bytes = static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t));
        status = RegSetValueExW(registration, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE *>(path.c_str()), bytes);
    }
    constexpr wchar_t threading[] = L"Both";
    if (status == ERROR_SUCCESS)
        status = RegSetValueExW(registration, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE *>(threading),
            static_cast<DWORD>(sizeof threading));
    RegCloseKey(registration);
    if (disposition == REG_CREATED_NEW_KEY) {
        if (status == ERROR_SUCCESS) created = true;
        else RegDeleteTreeW(HKEY_LOCAL_MACHINE, key.c_str());
    }
    return HRESULT_FROM_WIN32(status);
}

HRESULT registration(bool remove)
{
    std::wstring path;
    auto status = decoderModulePath(path);
    if (FAILED(status)) return status;
    std::array<std::wstring, ARRAYSIZE(profiles)> keys, servers;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        wchar_t id[39]{};
        if (!StringFromGUID2(profiles[i].id, id, ARRAYSIZE(id))) return E_UNEXPECTED;
        keys[i] = std::wstring(L"Software\\Classes\\CLSID\\") + id;
        servers[i] = keys[i] + L"\\InprocServer32";
    }
    const auto unregisterOwned = [&](std::size_t i) {
        const auto owner = decoderServerOwner(HKEY_LOCAL_MACHINE, servers[i].c_str(), path);
        if (owner == ERROR_FILE_NOT_FOUND || owner == ERROR_PATH_NOT_FOUND) return S_OK;
        auto result = HRESULT_FROM_WIN32(owner);
        if (SUCCEEDED(result)) result = MFTUnregister(profiles[i].id);
        if (SUCCEEDED(result)) result = HRESULT_FROM_WIN32(RegDeleteTreeW(HKEY_LOCAL_MACHINE, keys[i].c_str()));
        return result;
    };
    if (remove) {
        auto result = S_OK;
        for (std::size_t i = 0; i < keys.size(); ++i) {
            status = unregisterOwned(i);
            if (FAILED(status) && SUCCEEDED(result)) result = status;
        }
        return result;
    }
    ComPtr<IMFAttributes> attributes;
    status = MFCreateAttributes(&attributes, 3);
    if (SUCCEEDED(status)) status = describeHardware(*attributes.Get());
    if (FAILED(status)) return status;
    GpuPvTransport transport;
    status = transport.open();
    if (FAILED(status)) return status;
    std::array<std::array<MFT_REGISTER_TYPE_INFO, maxOutputTypes>, ARRAYSIZE(profiles)> outputs{};
    std::array<UINT, ARRAYSIZE(profiles)> outputCount{};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        for (const auto *subtype : profiles[i].raw) {
            if (!subtype) continue;
            const auto format = decoderSurface(*subtype);
            const VideoCodecDescription probe{profiles[i].direction, profiles[i].codec, codecSurface(profiles[i].codec, format), 1280, 720, 30, 1,
                profiles[i].direction == VideoDirection::Encode ? 8000000u : 0u};
            bool supported = false;
            status = transport.queryVideoCodec(probe, supported, profiles[i].direction == VideoDirection::Encode ? VideoCodecMftEncode : 0);
            if (FAILED(status)) break;
            if (supported) outputs[i][outputCount[i]++] = {MFMediaType_Video, *subtype};
        }
        if (FAILED(status)) break;
    }
    transport.release(transport.device());
    if (FAILED(status)) return status;
    std::array<bool, ARRAYSIZE(profiles)> created{};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (!outputCount[i]) {
            status = unregisterOwned(i);
            if (FAILED(status)) break;
            continue;
        }
        MFT_REGISTER_TYPE_INFO inputs[2]{};
        UINT inputCount = 0;
        for (const auto *subtype : profiles[i].coded)
            if (subtype) inputs[inputCount++] = {MFMediaType_Video, *subtype};
        wchar_t name[96]{};
        if (wcscpy_s(name, profiles[i].name)) { status = E_UNEXPECTED; break; }
        status = setDecoderServer(keys[i], servers[i], path, created[i]);
        if (SUCCEEDED(status)) {
            const bool encode = profiles[i].direction == VideoDirection::Encode;
            status = MFTRegister(profiles[i].id, encode ? MFT_CATEGORY_VIDEO_ENCODER : MFT_CATEGORY_VIDEO_DECODER, name,
                MFT_ENUM_FLAG_HARDWARE, encode ? outputCount[i] : inputCount, encode ? outputs[i].data() : inputs,
                encode ? inputCount : outputCount[i], encode ? inputs : outputs[i].data(), attributes.Get());
        }
        if (FAILED(status)) break;
    }
    if (FAILED(status)) {
        for (std::size_t i = 0; i < keys.size(); ++i) {
            if (!created[i]) continue;
            MFTUnregister(profiles[i].id);
            RegDeleteTreeW(HKEY_LOCAL_MACHINE, keys[i].c_str());
        }
    }
    if (SUCCEEDED(status) && std::none_of(outputCount.begin(), outputCount.end(), [](UINT count) { return count != 0; }))
        status = MF_E_TOPO_CODEC_NOT_FOUND;
    if (SUCCEEDED(status)) {
        bool decoding = false;
        for (std::size_t i = 0; i < keys.size(); ++i)
            decoding |= outputCount[i] != 0 && profiles[i].direction == VideoDirection::Decode;
        if (decoding) {
            HKEY policy = nullptr;
            auto result = RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                L"SOFTWARE\\Microsoft\\Windows Media Foundation\\HardwareMFT", 0, nullptr,
                REG_OPTION_NON_VOLATILE, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &policy, nullptr);
            if (result == ERROR_SUCCESS) {
                DWORD enabled = 0, bytes = sizeof enabled;
                result = RegGetValueW(policy, nullptr, L"EnableDecoders", RRF_RT_REG_DWORD, nullptr, &enabled, &bytes);
                if (result == ERROR_FILE_NOT_FOUND) {
                    enabled = 1;
                    result = RegSetValueExW(policy, L"EnableDecoders", 0, REG_DWORD,
                        reinterpret_cast<const BYTE *>(&enabled), sizeof enabled);
                }
                RegCloseKey(policy);
            }
            status = HRESULT_FROM_WIN32(result);
        }
    }
    return status;
}

HRESULT updateRegistration(bool remove)
{
    auto status = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(status)) return status;
    try { status = registration(remove); }
    catch (const std::bad_alloc &) { status = E_OUTOFMEMORY; }
    MFShutdown();
    return status;
}

struct Submitted {
    explicit Submitted(GpuPvTransport &client) : client(client), image(client) {}
    ~Submitted() { if (bitstream.object) client.releaseMappedBuffer(bitstream); }
    GpuPvTransport &client;
    VideoCodecSurface image;
    MappedBuffer bitstream{};
    ObjectId ticket = 0;
    ULONGLONG submittedAt = 0;
};

struct CodecEngine {
    ~CodecEngine()
    {
        if (inputManager) inputManager->CloseDeviceHandle(inputHandle);
        if (stream) transport.release(stream);
        pending.clear();
        if (transport.device()) transport.release(transport.device());
        if (event) CloseHandle(event);
    }

    HRESULT initialize(const StreamFormat &format, IMFDXGIDeviceManager *manager)
    {
        encoding = format.description.direction == VideoDirection::Encode;
        ComPtr<IDXGIAdapter1> adapter;
        auto status = findGraphicsAdapter(&adapter);
        if (FAILED(status)) return status;
        if (manager) {
            ComPtr<ID3D11Device> managed;
            HANDLE handle = nullptr;
            status = manager->OpenDeviceHandle(&handle);
            if (FAILED(status)) return status;
            status = manager->GetVideoService(handle, IID_PPV_ARGS(&managed));
            manager->CloseDeviceHandle(handle);
            if (FAILED(status)) return status;
            ComPtr<ID3D11On12Device1> on12;
            status = managed.As(&on12);
            LUID actual{};
            if (status == E_NOINTERFACE && encoding) {
                ComPtr<IDXGIDevice> dxgi;
                ComPtr<IDXGIAdapter> source;
                DXGI_ADAPTER_DESC desc{};
                status = managed.As(&dxgi);
                if (SUCCEEDED(status)) status = dxgi->GetAdapter(&source);
                if (SUCCEEDED(status)) status = source->GetDesc(&desc);
                if (FAILED(status)) return MF_E_UNSUPPORTED_D3D_TYPE;
                actual = desc.AdapterLuid;
                status = managed.As(&inputIdentity);
                if (SUCCEEDED(status)) status = manager->OpenDeviceHandle(&inputHandle);
                if (FAILED(status)) return status;
                inputManager = manager;
            } else {
                if (SUCCEEDED(status)) status = on12->GetD3D12Device(IID_PPV_ARGS(&device));
                if (FAILED(status)) return MF_E_UNSUPPORTED_D3D_TYPE;
                actual = device->GetAdapterLuid();
                interop = on12;
            }
            DXGI_ADAPTER_DESC1 expected{};
            if (FAILED(adapter->GetDesc1(&expected))) return E_UNEXPECTED;
            if (actual.LowPart != expected.AdapterLuid.LowPart || actual.HighPart != expected.AdapterLuid.HighPart)
                return MF_E_UNSUPPORTED_D3D_TYPE;
        }
        if (!device) {
            status = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
            if (FAILED(status)) return status;
        }
        status = transport.open();
        if (FAILED(status)) return status;
        bool supported = false;
        status = transport.queryVideoCodec(format.description, supported, encoding ? VideoCodecMftEncode : 0);
        if (FAILED(status)) return status;
        if (!supported) return MF_E_INVALIDMEDIATYPE;
        if (format.presentationOrder) {
            const auto feature = format.description.codec == avc ? VideoCodecAvcPresentationOrder : VideoCodecPresentationOrder;
            status = transport.queryVideoCodec(format.description, ordered, feature);
            if (FAILED(status)) return status;
        }
        D3D12_COMMAND_QUEUE_DESC queueDescription{};
        queueDescription.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        status = device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&queue));
        if (FAILED(status)) return status;
        if (!interop && !inputManager) {
            ComPtr<ID3D11Device> gpu11;
            IUnknown *queues[] = {queue.Get()};
            status = D3D11On12CreateDevice(device.Get(), 0, nullptr, 0, queues, 1, 0, &gpu11, nullptr, nullptr);
            if (SUCCEEDED(status)) status = gpu11.As(&interop);
            if (FAILED(status)) return status;
        }
        status = device->CreateCommandAllocator(queueDescription.Type, IID_PPV_ARGS(&allocator));
        if (SUCCEEDED(status)) status = device->CreateCommandList(0, queueDescription.Type, allocator.Get(),
            nullptr, IID_PPV_ARGS(&commands));
        if (SUCCEEDED(status)) status = commands->Close();
        if (SUCCEEDED(status)) status = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        if (FAILED(status)) return status;
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return event ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }

    HRESULT submit(const StreamFormat &format, IMFSample &input, bool forceKeyFrame)
    {
        if (format.description.direction == VideoDirection::Encode) return submitEncode(format, input, forceKeyFrame);
        ComPtr<IMFMediaBuffer> source;
        auto status = input.ConvertToContiguousBuffer(&source);
        if (FAILED(status)) return status;
        DWORD length = 0;
        status = source->GetCurrentLength(&length);
        if (FAILED(status) || !length) return FAILED(status) ? status : MF_E_INVALID_STREAM_DATA;
        auto job = std::make_unique<Submitted>(transport);
        status = transport.createMappedBuffer(length, job->bitstream);
        if (FAILED(status)) return status;
        BYTE *bytes = nullptr;
        DWORD lockedBytes = 0;
        status = source->Lock(&bytes, nullptr, &lockedBytes);
        if (FAILED(status)) return status;
        if (bytes && lockedBytes == length) std::memcpy(job->bitstream.allocation.cpu, bytes, length);
        source->Unlock();
        if (!bytes || lockedBytes != length) return MF_E_INVALID_STREAM_DATA;
        if (!stream) {
            const auto &header = format.header;
            const void *configuration = header.empty() ? nullptr : header.data();
            UINT size = static_cast<UINT>(header.size());
            if (!size && format.annex) {
                configuration = job->bitstream.allocation.cpu;
                size = (std::min)(length, static_cast<DWORD>(maxHeader));
            }
            status = transport.openVideoCodec(format.description, configuration, size, stream, nullptr,
                ordered ? VideoPacketMode::SamplePresentation : VideoPacketMode::Sample, format.decoderOptions);
            if (FAILED(status)) return status;
        }
        status = job->image.allocate(*device.Get(), format.surface, format.description.width, format.description.height);
        if (FAILED(status)) return status;
        LONGLONG time = 0, duration = 0;
        input.GetSampleTime(&time);
        input.GetSampleDuration(&duration);
        UINT32 key = FALSE;
        input.GetUINT32(MFSampleExtension_CleanPoint, &key);
        const VideoCodecPacket packet{job->bitstream.object, 0, length, job->image.texture(), time, (std::max)(0ll, duration),
            0, (key ? VideoKeyFrame : 0u) | (format.annex ? VideoAnnexB : 0u)};
        pending.push_back(std::move(job));
        auto &queued = *pending.back();
        status = transport.submitVideoCodec(stream, packet, queued.ticket);
        if (FAILED(status)) pending.pop_back();
        else queued.submittedAt = GetTickCount64();
        return status;
    }

    HRESULT copyNativeInput(const StreamFormat &format, ID3D11Device &device11, ID3D11DeviceContext &context,
        ID3D11Resource &surface, UINT subresource)
    {
        ComPtr<IUnknown> identity;
        if (FAILED(device11.QueryInterface(IID_PPV_ARGS(&identity))) || identity.Get() != inputIdentity.Get())
            return MF_E_UNSUPPORTED_D3D_TYPE;
        ComPtr<ID3D11Texture2D> texture;
        auto status = surface.QueryInterface(IID_PPV_ARGS(&texture));
        if (FAILED(status)) return MF_E_UNSUPPORTED_D3D_TYPE;
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (desc.Format != format.surface || desc.Width != format.description.width || desc.Height != format.description.height ||
            desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || subresource >= desc.ArraySize) return MF_E_INVALIDMEDIATYPE;
        if (!sharedInput) {
            desc.ArraySize = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
            status = device11.CreateTexture2D(&desc, nullptr, &inputTexture);
            ComPtr<IDXGIResource1> resource;
            if (SUCCEEDED(status)) status = inputTexture.As(&resource);
            HANDLE handle = nullptr;
            if (SUCCEEDED(status)) status = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                nullptr, &handle);
            if (FAILED(status)) return status;
            ComPtr<ID3D12Resource> shared;
            status = device->OpenSharedHandle(handle, IID_PPV_ARGS(&shared));
            CloseHandle(handle);
            if (FAILED(status)) return status;
            const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
            status = device11.CreateQuery(&query, &inputReady);
            if (FAILED(status)) return status;
            sharedInput = std::move(shared);
        }
        ComPtr<ID3D11Device> locked;
        status = inputManager->LockDevice(inputHandle, IID_PPV_ARGS(&locked), TRUE);
        if (FAILED(status)) return status;
        context.CopySubresourceRegion(inputTexture.Get(), 0, 0, 0, 0, &surface, subresource, nullptr);
        context.End(inputReady.Get());
        context.Flush();
        const auto start = GetTickCount64();
        while ((status = context.GetData(inputReady.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE) {
            if (GetTickCount64() - start >= 15000) {
                status = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                break;
            }
            SwitchToThread();
        }
        const auto unlocked = inputManager->UnlockDevice(inputHandle, FALSE);
        return FAILED(status) ? status : unlocked;
    }

    HRESULT submitEncode(const StreamFormat &format, IMFSample &input, bool forceKeyFrame)
    {
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFDXGIBuffer> dxgi;
        ComPtr<ID3D11Resource> surface;
        ComPtr<ID3D11On12Device2> on12;
        DWORD count = 0;
        UINT subresource = 0;
        auto status = input.GetBufferCount(&count);
        if (FAILED(status) || !count) return MF_E_INVALID_STREAM_DATA;
        status = count == 1 ? input.GetBufferByIndex(0, &buffer) : input.ConvertToContiguousBuffer(&buffer);
        if (FAILED(status)) return status;
        status = buffer.As(&dxgi);
        const bool cpuInput = status == E_NOINTERFACE;
        if (!cpuInput) {
            if (SUCCEEDED(status)) status = dxgi->GetResource(IID_PPV_ARGS(&surface));
            if (SUCCEEDED(status)) status = dxgi->GetSubresourceIndex(&subresource);
            if (SUCCEEDED(status) && !inputManager) status = interop.As(&on12);
            if (FAILED(status)) return MF_E_UNSUPPORTED_D3D_TYPE;
        }
        auto job = std::make_unique<Submitted>(transport);
        const auto &description = format.description;
        if (!stream) {
            const bool configured = format.encoder.customized();
            status = transport.openVideoCodec(description, configured ? &format.encoder : nullptr,
                configured ? static_cast<UINT>(format.encoder.wireBytes()) : 0, stream);
            if (FAILED(status)) return status;
        }
        status = job->image.allocate(*device.Get(), format.surface, description.width, description.height, VideoDirection::Encode, cpuInput);
        if (FAILED(status)) return status;
        const auto capacity = (std::min)(std::uint64_t(maxPacket),
            std::uint64_t(description.width) * description.height * 8 + maxHeader);
        status = transport.createMappedBuffer(capacity, job->bitstream);
        if (FAILED(status)) return status;
        if (cpuInput) {
            status = job->image.writeInput(*buffer.Get(), format.inputStride);
        } else {
            ComPtr<ID3D11Device> sourceDevice;
            ComPtr<ID3D11DeviceContext> sourceContext;
            surface->GetDevice(&sourceDevice);
            if (!sourceDevice) return MF_E_UNSUPPORTED_D3D_TYPE;
            sourceDevice->GetImmediateContext(&sourceContext);
            if (!sourceContext) return MF_E_UNSUPPORTED_D3D_TYPE;
            ComPtr<ID3D12Resource> source;
            if (inputManager) {
                status = copyNativeInput(format, *sourceDevice.Get(), *sourceContext.Get(), *surface.Get(), subresource);
                if (FAILED(status)) return status;
                source = sharedInput;
                subresource = 0;
            } else {
                status = on12->UnwrapUnderlyingResource(surface.Get(), queue.Get(), IID_PPV_ARGS(&source));
                if (FAILED(status)) return MF_E_UNSUPPORTED_D3D_TYPE;
                sourceContext->Flush();
            }
            status = allocator->Reset();
            if (SUCCEEDED(status)) status = commands->Reset(allocator.Get(), nullptr);
            if (SUCCEEDED(status)) status = job->image.recordInput(*commands.Get(), *source.Get(), subresource);
            if (SUCCEEDED(status)) status = commands->Close();
            const auto previous = sequence;
            if (SUCCEEDED(status)) status = executeTransfer();
            if (on12) {
                ID3D12Fence *fences[] = {fence.Get()};
                const auto returned = on12->ReturnUnderlyingResource(surface.Get(), sequence != previous ? 1 : 0, &sequence, fences);
                if (SUCCEEDED(status)) status = returned;
            }
        }
        if (FAILED(status)) return status;
        LONGLONG time = 0, duration = 0;
        input.GetSampleTime(&time);
        input.GetSampleDuration(&duration);
        const VideoCodecPacket packet{job->bitstream.object, 0, capacity, job->image.texture(), time,
            (std::max)(0ll, duration), 0, (format.annex ? VideoAnnexB : 0u) | (forceKeyFrame ? VideoForceKeyFrame : 0u)};
        pending.push_back(std::move(job));
        auto &queued = *pending.back();
        status = transport.submitVideoCodec(stream, packet, queued.ticket);
        if (FAILED(status)) pending.pop_back();
        else queued.submittedAt = GetTickCount64();
        return status;
    }

    HRESULT executeTransfer()
    {
        ID3D12CommandList *lists[] = {commands.Get()};
        queue->ExecuteCommandLists(1, lists);
        const auto fenceValue = sequence + 1;
        auto status = queue->Signal(fence.Get(), fenceValue);
        if (SUCCEEDED(status)) {
            sequence = fenceValue;
            status = fence->SetEventOnCompletion(fenceValue, event);
        }
        if (SUCCEEDED(status) && WaitForSingleObject(event, 15000) != WAIT_OBJECT_0)
            status = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if (SUCCEEDED(status)) status = device->GetDeviceRemovedReason();
        return status;
    }

    HRESULT encodedSample(const Submitted &job, const VideoCodecReceipt &receipt, IMFSample **value)
    {
        if (!receipt.bytes || receipt.bytes > job.bitstream.allocation.logicalBytes || receipt.bytes > maxPacket ||
            receipt.configurationBytes) return MF_E_INVALID_STREAM_DATA;
        ComPtr<IMFMediaBuffer> buffer;
        auto status = MFCreateMemoryBuffer(static_cast<DWORD>(receipt.bytes), &buffer);
        BYTE *target = nullptr;
        if (SUCCEEDED(status)) status = buffer->Lock(&target, nullptr, nullptr);
        if (SUCCEEDED(status)) {
            std::memcpy(target, job.bitstream.allocation.cpu, static_cast<std::size_t>(receipt.bytes));
            status = buffer->Unlock();
        }
        if (SUCCEEDED(status)) status = buffer->SetCurrentLength(static_cast<DWORD>(receipt.bytes));
        ComPtr<IMFSample> sample;
        if (SUCCEEDED(status)) status = MFCreateSample(&sample);
        if (SUCCEEDED(status)) status = sample->AddBuffer(buffer.Get());
        if (SUCCEEDED(status)) status = sample->SetSampleTime(receipt.time);
        if (SUCCEEDED(status) && receipt.duration > 0) status = sample->SetSampleDuration(receipt.duration);
        if (SUCCEEDED(status)) status = sample->SetUINT32(MFSampleExtension_CleanPoint, (receipt.flags & VideoKeyFrame) != 0);
        if (SUCCEEDED(status)) *value = sample.Detach();
        return status;
    }

    HRESULT output(IMFSample **result)
    {
        *result = nullptr;
        if (pending.empty()) return S_FALSE;
        VideoCodecReceipt receipt{};
        ObjectId completed = 0;
        auto selected = pending.begin();
        auto status = transport.pollVideoCodec(stream, ordered ? 0 : (*selected)->ticket, receipt, &completed);
        if (status == S_FALSE)
            return GetTickCount64() - (*selected)->submittedAt < 15000 ? S_FALSE : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if (FAILED(status)) return status;
        if (ordered) {
            selected = std::find_if(pending.begin(), pending.end(), [completed](const auto &job) { return job->ticket == completed; });
            if (selected == pending.end()) return E_UNEXPECTED;
        }
        auto &front = **selected;
        if (encoding) {
            status = encodedSample(front, receipt, result);
            pending.erase(selected);
            return status;
        }
        status = allocator->Reset();
        if (SUCCEEDED(status)) status = commands->Reset(allocator.Get(), nullptr);
        if (SUCCEEDED(status)) status = front.image.record(*commands.Get());
        if (SUCCEEDED(status)) status = commands->Close();
        if (FAILED(status)) return status;
        status = executeTransfer();
        if (SUCCEEDED(status)) status = front.image.sample(*interop.Get(), receipt, result);
        pending.erase(selected);
        return status;
    }

    unsigned capacity() const { return ordered ? VideoPresentationCapacity : VideoSampleCapacity; }

    HRESULT drain()
    {
        if (!stream || drainComplete) return S_OK;
        if (!drainTicket) {
            auto status = transport.drainVideoCodec(stream, drainTicket);
            if (FAILED(status)) return status;
            drainedAt = GetTickCount64();
        }
        VideoCodecReceipt receipt{};
        const auto status = transport.pollVideoCodec(stream, drainTicket, receipt);
        if (status == S_OK) drainComplete = true;
        return status == S_FALSE && GetTickCount64() - drainedAt >= 15000 ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : status;
    }

    GpuPvTransport transport;
    ObjectId stream = 0, drainTicket = 0;
    ULONGLONG drainedAt = 0;
    bool drainComplete = false;
    bool ordered = false;
    bool encoding = false;
    std::deque<std::unique_ptr<Submitted>> pending;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D11On12Device> interop;
    ComPtr<IMFDXGIDeviceManager> inputManager;
    HANDLE inputHandle = nullptr;
    ComPtr<IUnknown> inputIdentity;
    ComPtr<ID3D11Texture2D> inputTexture;
    ComPtr<ID3D12Resource> sharedInput;
    ComPtr<ID3D11Query> inputReady;
    HANDLE event = nullptr;
    UINT64 sequence = 0;
};

class CodecTransform final : public IMFTransform, public IMFMediaEventGenerator, public IMFShutdown, public ICodecAPI, ModuleObject {
public:
    explicit CodecTransform(const CodecProfile &profile) : profile_(profile) {}

    HRESULT initialize()
    {
        auto status = MFCreateEventQueue(&events_);
        if (SUCCEEDED(status)) status = MFCreateAttributes(&attributes_, 3);
        if (SUCCEEDED(status)) status = MFCreateAttributes(&inputAttributes_, 0);
        if (SUCCEEDED(status)) status = MFCreateAttributes(&outputAttributes_, 0);
        if (SUCCEEDED(status) && encoding()) status = inputAttributes_->SetUINT32(MF_SA_REQUIRED_SAMPLE_COUNT_PROGRESSIVE, 1);
        if (SUCCEEDED(status)) status = attributes_->SetUINT32(MF_TRANSFORM_ASYNC, TRUE);
        if (SUCCEEDED(status)) status = attributes_->SetUINT32(MF_SA_D3D11_AWARE, TRUE);
        if (SUCCEEDED(status)) status = attributes_->SetUINT32(MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, TRUE);
        if (SUCCEEDED(status)) status = describeHardware(*attributes_.Get());
        if (SUCCEEDED(status)) status = attributes_->SetGUID(MFT_TRANSFORM_CLSID_Attribute, profile_.id);
        if (SUCCEEDED(status)) {
            GpuPvTransport transport;
            const bool connected = SUCCEEDED(transport.open());
            for (const auto *subtype : profile_.raw) {
                if (!subtype) continue;
                const auto surface = decoderSurface(*subtype);
                bool supported = !encoding() && profile_.codec != mjpeg && profile_.codec != av1 && (surface == DXGI_FORMAT_NV12 ||
                    (surface == DXGI_FORMAT_P010 && profile_.codec != avc));
                if (connected) {
                    const VideoCodecDescription probe{profile_.direction, profile_.codec, codecSurface(profile_.codec, surface),
                        1280, 720, 30, 1, encoding() ? 8000000u : 0u};
                    std::uint64_t features = 0;
                    bool available = false;
                    if (SUCCEEDED(transport.queryVideoCodec(probe, available, encoding() ? VideoCodecMftEncode : 0, &features))) {
                        supported = supported || available;
                        if (available && (features & VideoCodecMftProperties)) {
                            codecPropertiesTransport_ = true;
                            std::uint64_t properties = 0;
                            bool queried = false;
                            if (SUCCEEDED(transport.queryVideoCodec(probe, queried, VideoCodecMftProperties, nullptr, nullptr, 0, &properties)) && queried)
                                codecProperties_.fetch_or(properties);
                        }
                    }
                }
                if (supported) outputs_[outputCount_++] = subtype;
            }
            if (connected) transport.release(transport.device());
            if (!outputCount_) status = MF_E_TOPO_CODEC_NOT_FOUND;
        }
        return status;
    }

    STDMETHODIMP QueryInterface(REFIID iid, void **object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == IID_IUnknown || iid == __uuidof(IMFTransform)) *object = static_cast<IMFTransform *>(this);
        else if (iid == __uuidof(IMFMediaEventGenerator)) *object = static_cast<IMFMediaEventGenerator *>(this);
        else if (iid == __uuidof(IMFShutdown)) *object = static_cast<IMFShutdown *>(this);
        else if (iid == __uuidof(ICodecAPI) && codecPropertiesTransport_)
            *object = static_cast<ICodecAPI *>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override
    {
        const auto count = --references_;
        if (!count) delete this;
        return count;
    }

    STDMETHODIMP IsSupported(const GUID *api) override
    {
        if (!api) return E_POINTER;
        return codecControl(*api) == CodecControl::Unsupported ? S_FALSE : S_OK;
    }
    STDMETHODIMP IsModifiable(const GUID *api) override
    {
        if (!api) return E_POINTER;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto control = codecControl(*api);
        return control != CodecControl::Unsupported && (!inputAccepted_ || control == CodecControl::ForceKeyFrame || control == CodecControl::SelectLayer) && !stopped_ ? S_OK : S_FALSE;
    }
    STDMETHODIMP GetParameterRange(const GUID *api, VARIANT *minimum, VARIANT *maximum, VARIANT *delta) override
    {
        if (!api || !minimum || !maximum || !delta) return E_POINTER;
        const auto control = codecControl(*api);
        if (control == CodecControl::Unsupported) return E_INVALIDARG;
        if (control == CodecControl::Rate || booleanControl(control)) return VFW_E_CODECAPI_ENUMERATED;
        const bool nonzero = control == CodecControl::BitRate || control == CodecControl::MaxBitRate || control == CodecControl::Buffer;
        const ULONG minValue = nonzero ? 1u : 0u;
        const ULONG maxValue = nonzero || control == CodecControl::ForceKeyFrame ? UINT32_MAX :
            control == CodecControl::Gop ? UINT32_MAX : (control == CodecControl::BFrames || control == CodecControl::SelectLayer) ? 0u :
            (control == CodecControl::Qp || control == CodecControl::MinQp || control == CodecControl::MaxQp) ? 51u : 100u;
        controlVariant(control, minValue, *minimum);
        controlVariant(control, maxValue, *maximum);
        controlVariant(control, 1, *delta);
        return S_OK;
    }
    STDMETHODIMP GetParameterValues(const GUID *api, VARIANT **values, ULONG *count) override
    {
        if (!api || !values || !count) return E_POINTER;
        *values = nullptr;
        *count = 0;
        const auto control = codecControl(*api);
        if (control == CodecControl::Unsupported) return E_INVALIDARG;
        if (control != CodecControl::Rate && !booleanControl(control)) return VFW_E_CODECAPI_LINEAR_RANGE;
        ULONG rates[4]{};
        ULONG supported = 0;
        if (control == CodecControl::Rate) {
            if (codecProperties_ & VideoPropertyRateConstant) rates[supported++] = eAVEncCommonRateControlMode_CBR;
            if (codecProperties_ & VideoPropertyRateAverage) rates[supported++] = eAVEncCommonRateControlMode_UnconstrainedVBR;
            if (codecProperties_ & VideoPropertyRateQuality) rates[supported++] = eAVEncCommonRateControlMode_Quality;
            if (codecProperties_ & VideoPropertyRatePeak) rates[supported++] = eAVEncCommonRateControlMode_PeakConstrainedVBR;
        } else supported = 2;
        if (!supported) return E_INVALIDARG;
        auto *result = static_cast<VARIANT *>(CoTaskMemAlloc(supported * sizeof(VARIANT)));
        if (!result) return E_OUTOFMEMORY;
        for (ULONG i = 0; i < supported; ++i) controlVariant(control, control == CodecControl::Rate ? rates[i] : i, result[i]);
        *values = result;
        *count = supported;
        return S_OK;
    }
    STDMETHODIMP GetDefaultValue(const GUID *api, VARIANT *value) override
    {
        if (!api || !value) return E_POINTER;
        const auto control = codecControl(*api);
        if (control == CodecControl::Unsupported) return E_INVALIDARG;
        if (control == CodecControl::Cabac || control == CodecControl::Buffer || control == CodecControl::MaxBitRate ||
            control == CodecControl::Qp) return VFW_E_CODECAPI_NO_DEFAULT;
        controlVariant(control, control == CodecControl::LowLatency && !encoding() ? TRUE : defaultControl(control), *value);
        return S_OK;
    }
    STDMETHODIMP GetValue(const GUID *api, VARIANT *value) override
    {
        if (!api || !value) return E_POINTER;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto control = codecControl(*api);
        if (control == CodecControl::Unsupported) return E_INVALIDARG;
        ULONG current = defaultControl(control);
        switch (control) {
        case CodecControl::Rate:
            if (encoderSettings_.rateControl == VideoRateControl::ConstantBitRate) current = eAVEncCommonRateControlMode_CBR;
            else if (encoderSettings_.rateControl == VideoRateControl::Quality) current = eAVEncCommonRateControlMode_Quality;
            else if (encoderSettings_.rateControl == VideoRateControl::PeakConstrainedVbr) current = eAVEncCommonRateControlMode_PeakConstrainedVBR;
            break;
        case CodecControl::BitRate:
            current = encoderBitRate_ ? encoderBitRate_ : format_.description.bitRate ? format_.description.bitRate : current;
            break;
        case CodecControl::MaxBitRate:
            if (!(encoderSettings_.options & VideoEncoderMaxBitRate)) return VFW_E_CODECAPI_NO_CURRENT_VALUE;
            current = encoderSettings_.maxBitRate;
            break;
        case CodecControl::Qp:
            if (!(encoderSettings_.options & VideoEncoderFixedQp)) return VFW_E_CODECAPI_NO_CURRENT_VALUE;
            current = encoderSettings_.fixedQp;
            break;
        case CodecControl::MinQp:
            current = encoderSettings_.minQp;
            break;
        case CodecControl::MaxQp:
            current = encoderSettings_.maxQp;
            break;
        case CodecControl::LowLatency:
            current = encoding() ? encoderSettings_.lowLatency :
                !(decoderOptions_ & VideoDecodeRealtimeSpecified) || (decoderOptions_ & VideoDecodeRealtime);
            break;
        case CodecControl::ForceKeyFrame:
            current = forceKeyFrame_;
            break;
        case CodecControl::Buffer:
            if (!(encoderSettings_.options & VideoEncoderBufferSize)) return VFW_E_CODECAPI_NO_CURRENT_VALUE;
            current = encoderSettings_.bufferBytes;
            break;
        case CodecControl::Quality:
            if (encoderSettings_.options & VideoEncoderQuality) current = encoderSettings_.quality;
            break;
        case CodecControl::Gop:
            if (encoderSettings_.options & VideoEncoderKeyInterval) current = encoderSettings_.keyFrameInterval;
            break;
        case CodecControl::Speed:
            if (encoderSettings_.options & VideoEncoderSpeed) current = encoderSettings_.qualityVsSpeed;
            break;
        case CodecControl::Cabac:
            if (!(encoderSettings_.options & VideoEncoderCabac)) return VFW_E_CODECAPI_NO_CURRENT_VALUE;
            current = encoderSettings_.cabac;
            break;
        default: break;
        }
        controlVariant(control, current, *value);
        return S_OK;
    }
    STDMETHODIMP SetValue(const GUID *api, VARIANT *value) override
    {
        if (!api || !value) return E_POINTER;
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return MF_E_SHUTDOWN;
        const auto control = codecControl(*api);
        if (control == CodecControl::Unsupported) return E_INVALIDARG;
        if ((inputAccepted_ || outstanding_) && control != CodecControl::ForceKeyFrame && control != CodecControl::SelectLayer) return MF_E_INVALIDREQUEST;
        ULONG requested = 0;
        if (booleanControl(control)) {
            if (value->vt != VT_BOOL) return E_INVALIDARG;
            requested = value->boolVal != VARIANT_FALSE;
        } else if (control == CodecControl::Qp) {
            if (value->vt != VT_UI8) return E_INVALIDARG;
            requested = static_cast<ULONG>(value->ullVal & 0xffff);
        } else {
            if (value->vt != VT_UI4) return E_INVALIDARG;
            requested = value->ulVal;
        }
        if (control == CodecControl::ForceKeyFrame) {
            forceKeyFrame_ = requested != 0;
            return S_OK;
        }
        if (!encoding()) {
            if (control != CodecControl::LowLatency) return E_INVALIDARG;
            decoderOptions_ = VideoDecodeRealtimeSpecified | (requested ? VideoDecodeRealtime : 0u);
            format_.decoderOptions = decoderOptions_;
            ++generation_;
            trigger_.notify_one();
            return S_OK;
        }
        auto settings = encoderSettings_;
        auto bitRate = encoderBitRate_;
        switch (control) {
        case CodecControl::Rate:
            if (requested == eAVEncCommonRateControlMode_CBR && (codecProperties_ & VideoPropertyRateConstant))
                settings.rateControl = VideoRateControl::ConstantBitRate;
            else if (requested == eAVEncCommonRateControlMode_UnconstrainedVBR && (codecProperties_ & VideoPropertyRateAverage))
                settings.rateControl = VideoRateControl::AverageBitRate;
            else if (requested == eAVEncCommonRateControlMode_Quality && (codecProperties_ & VideoPropertyRateQuality))
                settings.rateControl = VideoRateControl::Quality;
            else if (requested == eAVEncCommonRateControlMode_PeakConstrainedVBR && (codecProperties_ & VideoPropertyRatePeak))
                settings.rateControl = VideoRateControl::PeakConstrainedVbr;
            else return E_INVALIDARG;
            break;
        case CodecControl::BitRate:
            if (!requested) return E_INVALIDARG;
            bitRate = requested;
            if (profile_.codec != avc && profile_.codec != hevc && settings.rateControl == VideoRateControl::Default)
                settings.rateControl = codecProperties_ & VideoPropertyRateAverage ? VideoRateControl::AverageBitRate :
                    codecProperties_ & VideoPropertyRateConstant ? VideoRateControl::ConstantBitRate : VideoRateControl::PeakConstrainedVbr;
            break;
        case CodecControl::MaxBitRate:
            if (!requested) return E_INVALIDARG;
            settings.options |= VideoEncoderMaxBitRate;
            settings.maxBitRate = requested;
            break;
        case CodecControl::Qp:
            if (requested > 51) return E_INVALIDARG;
            settings.options |= VideoEncoderFixedQp;
            settings.fixedQp = requested;
            break;
        case CodecControl::MinQp:
            if (requested > settings.maxQp) return E_INVALIDARG;
            settings.options |= VideoEncoderMinQp;
            settings.minQp = requested;
            break;
        case CodecControl::MaxQp:
            if (requested > 51 || requested < settings.minQp) return E_INVALIDARG;
            settings.options |= VideoEncoderMaxQp;
            settings.maxQp = requested;
            break;
        case CodecControl::LowLatency:
            settings.options |= VideoEncoderLowLatency;
            settings.lowLatency = requested;
            break;
        case CodecControl::Buffer:
            if (!requested) return E_INVALIDARG;
            settings.options |= VideoEncoderBufferSize;
            settings.bufferBytes = requested;
            break;
        case CodecControl::Quality:
            if (requested > 100) return E_INVALIDARG;
            settings.options |= VideoEncoderQuality;
            settings.quality = requested;
            break;
        case CodecControl::Gop:
            settings.options |= VideoEncoderKeyInterval;
            settings.keyFrameInterval = requested;
            break;
        case CodecControl::Speed:
            if (requested > 100) return E_INVALIDARG;
            settings.options |= VideoEncoderSpeed;
            settings.qualityVsSpeed = requested;
            break;
        case CodecControl::Cabac:
            settings.options |= VideoEncoderCabac;
            settings.cabac = requested;
            break;
        case CodecControl::SelectLayer:
            return requested ? E_INVALIDARG : S_OK;
        case CodecControl::BFrames:
            if (requested) return E_INVALIDARG;
            break;
        default: return E_INVALIDARG;
        }
        if ((settings.options & VideoEncoderFixedQp) && (settings.fixedQp < settings.minQp || settings.fixedQp > settings.maxQp))
            return E_INVALIDARG;
        auto next = format_;
        settings.avcProfile = next.encoder.avcProfile;
        next.encoder = settings;
        next.encoder.options |= format_.encoder.options & VideoEncoderAspectRatio;
        next.encoder.aspectWidth = format_.encoder.aspectWidth;
        next.encoder.aspectHeight = format_.encoder.aspectHeight;
        if (bitRate) next.description.bitRate = bitRate;
        if (inputType_ && outputType_) {
            const auto status = queryEncodeConfiguration(next);
            if (FAILED(status)) return status;
        }
        encoderSettings_ = settings;
        encoderBitRate_ = bitRate;
        format_ = std::move(next);
        ++generation_;
        trigger_.notify_one();
        return S_OK;
    }
    STDMETHODIMP RegisterForEvent(const GUID *, LONG_PTR) override { return E_NOTIMPL; }
    STDMETHODIMP UnregisterForEvent(const GUID *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllDefaults() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return MF_E_SHUTDOWN;
        if (inputAccepted_ || outstanding_) return MF_E_INVALIDREQUEST;
        if (!encoding()) {
            decoderOptions_ = format_.decoderOptions = 0;
            ++generation_;
            trigger_.notify_one();
            return S_OK;
        }
        encoderSettings_ = {};
        encoderBitRate_ = 0;
        forceKeyFrame_ = false;
        const auto profile = format_.encoder.avcProfile;
        const auto aspect = format_.encoder.options & VideoEncoderAspectRatio;
        const auto aspectWidth = format_.encoder.aspectWidth, aspectHeight = format_.encoder.aspectHeight;
        format_.encoder = {};
        format_.encoder.avcProfile = profile;
        format_.encoder.options = aspect;
        format_.encoder.aspectWidth = aspectWidth;
        format_.encoder.aspectHeight = aspectHeight;
        UINT32 rate = 0;
        if (outputType_) outputType_->GetUINT32(MF_MT_AVG_BITRATE, &rate);
        format_.description.bitRate = rate ? rate : 8000000;
        ++generation_;
        trigger_.notify_one();
        return S_OK;
    }
    STDMETHODIMP SetValueWithNotify(const GUID *api, VARIANT *value, GUID **changed, ULONG *count) override
    {
        if (!api || !value || !changed || !count) return E_POINTER;
        *changed = nullptr;
        *count = 0;
        auto *result = static_cast<GUID *>(CoTaskMemAlloc(sizeof(GUID)));
        if (!result) return E_OUTOFMEMORY;
        const auto status = SetValue(api, value);
        if (FAILED(status)) { CoTaskMemFree(result); return status; }
        *result = *api;
        *changed = result;
        *count = 1;
        return S_OK;
    }
    STDMETHODIMP SetAllDefaultsWithNotify(GUID **, ULONG *) override { return E_NOTIMPL; }
    STDMETHODIMP GetAllSettings(IStream *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllSettings(IStream *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllSettingsWithNotify(IStream *, GUID **, ULONG *) override { return E_NOTIMPL; }

    STDMETHODIMP GetStreamLimits(DWORD *minIn, DWORD *maxIn, DWORD *minOut, DWORD *maxOut) override
    {
        if (!minIn || !maxIn || !minOut || !maxOut) return E_POINTER;
        *minIn = *maxIn = *minOut = *maxOut = 1;
        return S_OK;
    }
    STDMETHODIMP GetStreamCount(DWORD *in, DWORD *out) override
    {
        if (!in || !out) return E_POINTER;
        *in = *out = 1;
        return S_OK;
    }
    STDMETHODIMP GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputStreamInfo(DWORD id, MFT_INPUT_STREAM_INFO *value) override
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!value) return E_POINTER;
        std::lock_guard<std::mutex> lock(mutex_);
        *value = {};
        value->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER | MFT_INPUT_STREAM_HOLDS_BUFFERS;
        if (encoding()) {
            value->dwFlags |= MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE;
            if (inputType_) {
                GUID subtype{};
                UINT32 bytes = 0;
                if (FAILED(inputType_->GetUINT32(MF_MT_SAMPLE_SIZE, &bytes)) &&
                    SUCCEEDED(inputType_->GetGUID(MF_MT_SUBTYPE, &subtype))) {
                    const auto &desc = format_.description;
                    const auto status = MFCalculateImageSize(subtype, desc.width, desc.height, &bytes);
                    if (FAILED(status)) return status;
                }
                value->cbSize = bytes;
            }
        }
        return S_OK;
    }
    STDMETHODIMP GetOutputStreamInfo(DWORD id, MFT_OUTPUT_STREAM_INFO *value) override
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!value) return E_POINTER;
        *value = {};
        value->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES | MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER | MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        if (!encoding()) value->dwFlags |= MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE;
        return S_OK;
    }
    STDMETHODIMP GetAttributes(IMFAttributes **value) override { return attributes_.CopyTo(value); }
    STDMETHODIMP GetInputStreamAttributes(DWORD id, IMFAttributes **value) override
    { return id ? MF_E_INVALIDSTREAMNUMBER : inputAttributes_.CopyTo(value); }
    STDMETHODIMP GetOutputStreamAttributes(DWORD id, IMFAttributes **value) override
    { return id ? MF_E_INVALIDSTREAMNUMBER : outputAttributes_.CopyTo(value); }
    STDMETHODIMP DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputAvailableType(DWORD id, DWORD index, IMFMediaType **value) override
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (encoding()) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (index >= outputCount_) return MF_E_NO_MORE_TYPES;
            return encodeAvailableType(*outputs_[index], true, value);
        }
        return index < profile_.coded.size() && profile_.coded[index] ? mediaType(*profile_.coded[index], value) : MF_E_NO_MORE_TYPES;
    }
    STDMETHODIMP GetOutputAvailableType(DWORD id, DWORD index, IMFMediaType **value) override
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!value) return E_POINTER;
        *value = nullptr;
        std::lock_guard<std::mutex> lock(mutex_);
        if (encoding())
            return index < profile_.coded.size() && profile_.coded[index] ? encodeAvailableType(*profile_.coded[index], false, value) : MF_E_NO_MORE_TYPES;
        if (!inputType_) return MF_E_TRANSFORM_TYPE_NOT_SET;
        for (std::size_t i = 0; i < outputCount_; ++i) {
            if (!(format_.outputMask & (1u << i))) continue;
            if (!index) return outputType(*outputs_[i], value);
            --index;
        }
        return MF_E_NO_MORE_TYPES;
    }
    STDMETHODIMP SetInputType(DWORD id, IMFMediaType *type, DWORD flags) override
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~static_cast<DWORD>(MFT_SET_TYPE_TEST_ONLY)) return E_INVALIDARG;
        if (encoding()) return setEncodeType(true, type, flags);
        try {
            StreamFormat next{};
            if (type) {
                GUID major{}, subtype{};
                UINT32 width = 0, height = 0, fps = 30, denominator = 1;
                if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Video ||
                    FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
                    FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width, &height)) ||
                    !width || !height || (width & 1) || (height & 1) || width > 8192 || height > 8192)
                    return MF_E_INVALIDMEDIATYPE;
                if (!std::any_of(profile_.coded.begin(), profile_.coded.end(), [&](const auto *supported) {
                    return supported && subtype == *supported;
                })) return MF_E_INVALIDMEDIATYPE;
                if (FAILED(MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &fps, &denominator)) || !fps || !denominator)
                    { fps = 30; denominator = 1; }
                next.description = {VideoDirection::Decode, profile_.codec, 0, width, height, fps, denominator, 0};
                next.outputMask = (1u << outputCount_) - 1;
                if (profile_.probeInputSession) {
                    auto probe = next.description;
                    probe.format = codecSurface(profile_.codec, decoderSurface(*profile_.raw[0]));
                    GpuPvTransport transport;
                    auto status = transport.open();
                    if (FAILED(status)) return status;
                    bool supported = false;
                    status = transport.queryVideoCodec(probe, supported);
                    transport.release(transport.device());
                    if (FAILED(status)) return status;
                    if (!supported) return MF_E_INVALIDMEDIATYPE;
                }
                UINT32 bytes = 0;
                const bool bitstreamHeader = profile_.codec == avc || profile_.codec == hevc;
                const bool hasSequenceHeader = bitstreamHeader || profile_.codec == av1;
                if (hasSequenceHeader && SUCCEEDED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &bytes)) && bytes) {
                    if (bytes > maxHeader) return MF_E_INVALIDMEDIATYPE;
                    next.header.resize(bytes);
                    const auto status = type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, next.header.data(), bytes, nullptr);
                    if (FAILED(status)) return status;
                }
                next.annex = bitstreamHeader && (next.header.empty() || next.header.front() == 0);
                if (hasSequenceHeader && !next.header.empty()) {
                    const auto status = queryOutputConfiguration(next);
                    if (FAILED(status)) return status;
                }
                UINT32 noReorder = FALSE;
                if (bitstreamHeader) type->GetUINT32(MF_MT_VIDEO_NO_FRAME_ORDERING, &noReorder);
                next.presentationOrder = bitstreamHeader && !noReorder;
                for (std::size_t i = 0; i != next.color.size(); ++i) {
                    UINT32 value = 0;
                    if (SUCCEEDED(type->GetUINT32(*colorAttributes[i], &value))) next.color[i] = value;
                }
            }
            if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
            ComPtr<IMFMediaType> snapshot;
            if (type) {
                auto status = MFCreateMediaType(&snapshot);
                if (SUCCEEDED(status)) status = type->CopyAllItems(snapshot.Get());
                if (FAILED(status)) return status;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_) return MF_E_SHUTDOWN;
            next.decoderOptions = decoderOptions_;
            if (active_) {
                if (!snapshot || change_ || draining_ || inputEnded_)
                    return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
                BOOL equal = FALSE;
                if (inputType_ && SUCCEEDED(inputType_->Compare(snapshot.Get(), MF_ATTRIBUTES_MATCH_ALL_ITEMS, &equal)) && equal)
                    return S_OK;
                change_.emplace(FormatChange{std::move(next), input_.size(), ChangePhase::Draining});
                trigger_.notify_one();
            } else {
                if (outstanding_ || !output_.empty()) return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
                useFormat(std::move(next));
                ++generation_;
            }
            inputType_ = std::move(snapshot);
            return S_OK;
        } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
    }
    STDMETHODIMP SetOutputType(DWORD id, IMFMediaType *type, DWORD flags) override
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~static_cast<DWORD>(MFT_SET_TYPE_TEST_ONLY)) return E_INVALIDARG;
        if (encoding()) return setEncodeType(false, type, flags);
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return MF_E_SHUTDOWN;
        if (!inputType_ && type) return MF_E_TRANSFORM_TYPE_NOT_SET;
        DXGI_FORMAT surface = DXGI_FORMAT_UNKNOWN;
        if (type) {
            GUID major{}, subtype{};
            UINT32 width = 0, height = 0;
            if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Video ||
                FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
                FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width, &height)) ||
                width != format_.description.width || height != format_.description.height)
                return MF_E_INVALIDMEDIATYPE;
            surface = decoderSurface(subtype);
            if (surface == DXGI_FORMAT_UNKNOWN || !availableSurface(format_, surface)) return MF_E_INVALIDMEDIATYPE;
            UINT32 range = MFNominalRange_Unknown;
            if (profile_.codec == mjpeg && SUCCEEDED(type->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range)) &&
                range != MFNominalRange_Unknown && range != MFNominalRange_0_255)
                return MF_E_INVALIDMEDIATYPE;
        }
        if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
        const bool negotiating = change_ && change_->phase == ChangePhase::Negotiating;
        if (active_ && (!negotiating || !type))
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        if ((!active_ && outstanding_) || !output_.empty())
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        ComPtr<IMFMediaType> snapshot;
        if (type) {
            auto status = MFCreateMediaType(&snapshot);
            if (SUCCEEDED(status)) status = type->CopyAllItems(snapshot.Get());
            if (SUCCEEDED(status) && profile_.codec == mjpeg)
                status = snapshot->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
            if (FAILED(status)) return status;
        }
        outputType_ = std::move(snapshot);
        format_.setSurface(surface);
        change_.reset();
        ++generation_;
        trigger_.notify_one();
        return S_OK;
    }
    STDMETHODIMP GetInputCurrentType(DWORD id, IMFMediaType **value) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return currentType(id, inputType_, value);
    }
    STDMETHODIMP GetOutputCurrentType(DWORD id, IMFMediaType **value) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return currentType(id, outputType_, value);
    }
    STDMETHODIMP GetInputStatus(DWORD id, DWORD *flags) override
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!flags) return E_POINTER;
        std::lock_guard<std::mutex> lock(mutex_);
        *flags = tokens_ ? MFT_INPUT_STATUS_ACCEPT_DATA : 0;
        return S_OK;
    }
    STDMETHODIMP GetOutputStatus(DWORD *flags) override
    {
        if (!flags) return E_POINTER;
        std::lock_guard<std::mutex> lock(mutex_);
        *flags = !output_.empty() || (change_ && change_->phase == ChangePhase::Ready) ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
        return S_OK;
    }
    STDMETHODIMP SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD id, IMFMediaEvent *) override
    { return id ? MF_E_INVALIDSTREAMNUMBER : E_NOTIMPL; }
    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE message, ULONG_PTR value) override
    {
        if (!unlocked()) return MF_E_TRANSFORM_ASYNC_LOCKED;
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return MF_E_SHUTDOWN;
        switch (message) {
        case MFT_MESSAGE_SET_D3D_MANAGER: {
            if (active_ || outstanding_) return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
            ComPtr<IMFDXGIDeviceManager> manager;
            if (value) {
                const auto status = reinterpret_cast<IUnknown *>(value)->QueryInterface(IID_PPV_ARGS(&manager));
                if (FAILED(status)) return status;
            }
            manager_ = std::move(manager);
            ++generation_;
            return S_OK;
        }
        case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
            return inputType_ && outputType_ ? S_OK : MF_E_TRANSFORM_TYPE_NOT_SET;
        case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
            if (!inputType_ || !outputType_) return MF_E_TRANSFORM_TYPE_NOT_SET;
            if (active_ || draining_) return MF_E_INVALIDREQUEST;
            if (!worker_.joinable()) {
                try { worker_ = std::thread([this] { work(); }); }
                catch (const std::system_error &) { return E_OUTOFMEMORY; }
            }
            active_ = true;
            inputEnded_ = inputAccepted_ = false;
            trigger_.notify_one();
            return requestInput();
        case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
            if (value) return MF_E_INVALIDSTREAMNUMBER;
            tokens_ = 0;
            inputEnded_ = true;
            return S_OK;
        case MFT_MESSAGE_COMMAND_DRAIN:
            if (!active_) return MF_E_INVALIDREQUEST;
            tokens_ = 0;
            draining_ = true;
            trigger_.notify_one();
            return S_OK;
        case MFT_MESSAGE_NOTIFY_END_STREAMING:
            if (draining_) return S_OK;
            [[fallthrough]];
        case MFT_MESSAGE_COMMAND_FLUSH:
            clear();
            return S_OK;
        default:
            return S_OK;
        }
    }
    STDMETHODIMP ProcessInput(DWORD id, IMFSample *sample, DWORD flags) override
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!sample) return E_POINTER;
        if (flags) return E_INVALIDARG;
        if (!unlocked()) return MF_E_TRANSFORM_ASYNC_LOCKED;
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return MF_E_SHUTDOWN;
        if (!active_ || !tokens_ || draining_) return MF_E_NOTACCEPTING;
        try { input_.push_back({ComPtr<IMFSample>(sample), forceKeyFrame_}); }
        catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
        forceKeyFrame_ = false;
        --tokens_;
        ++outstanding_;
        inputAccepted_ = true;
        trigger_.notify_one();
        return S_OK;
    }
    STDMETHODIMP ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *buffers, DWORD *status) override
    {
        if (!buffers || !status) return E_POINTER;
        if (count != 1 || flags || buffers->dwStreamID || buffers->pSample) return E_INVALIDARG;
        if (!unlocked()) return MF_E_TRANSFORM_ASYNC_LOCKED;
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return MF_E_SHUTDOWN;
        *status = buffers->dwStatus = 0;
        buffers->pEvents = nullptr;
        if (output_.empty()) {
            if (change_ && change_->phase == ChangePhase::Ready) {
                format_ = std::move(change_->format);
                outputType_.Reset();
                change_->phase = ChangePhase::Negotiating;
                buffers->dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
                return MF_E_TRANSFORM_STREAM_CHANGE;
            }
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        }
        buffers->pSample = output_.front().Detach();
        output_.pop_front();
        --outstanding_;
        const auto requested = requestInput();
        if (FAILED(requested)) QueueEvent(MEError, GUID_NULL, requested, nullptr);
        return S_OK;
    }
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent **value) override { return events_->GetEvent(flags, value); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback *callback, IUnknown *state) override
    { return events_->BeginGetEvent(callback, state); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult *result, IMFMediaEvent **value) override
    { return events_->EndGetEvent(result, value); }
    STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extended, HRESULT status, const PROPVARIANT *value) override
    { return events_->QueueEventParamVar(type, extended, status, value); }
    STDMETHODIMP Shutdown() override
    {
        std::thread worker;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_) return MF_E_SHUTDOWN;
            stopped_ = true;
            clear();
            worker = std::move(worker_);
        }
        const auto status = events_ ? events_->Shutdown() : S_OK;
        if (worker.joinable()) worker.join();
        return status;
    }
    STDMETHODIMP GetShutdownStatus(MFSHUTDOWN_STATUS *value) override
    {
        if (!value) return E_POINTER;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stopped_) return MF_E_INVALIDREQUEST;
        *value = MFSHUTDOWN_COMPLETED;
        return S_OK;
    }

private:
    enum class ChangePhase { Draining, Ready, Negotiating };
    struct FormatChange {
        StreamFormat format;
        std::size_t oldSamples;
        ChangePhase phase;
    };

    ~CodecTransform() { Shutdown(); }

    bool encoding() const noexcept { return profile_.direction == VideoDirection::Encode; }

    bool availableSurface(const StreamFormat &format, DXGI_FORMAT surface) const
    {
        for (std::size_t i = 0; i < outputCount_; ++i)
            if ((format.outputMask & (1u << i)) && decoderSurface(*outputs_[i]) == surface) return true;
        return false;
    }

    HRESULT queryOutputConfiguration(StreamFormat &format)
    {
        if (!outputCount_) return MF_E_INVALIDMEDIATYPE;
        GpuPvTransport transport;
        auto status = transport.open();
        if (FAILED(status)) return status;
        auto probe = format.description;
        probe.format = codecSurface(probe.codec, decoderSurface(*outputs_[0]));
        std::uint64_t features = 0;
        bool supported = false;
        status = transport.queryVideoCodec(probe, supported, 0, &features);
        if (SUCCEEDED(status) && (features & VideoCodecConfigurationQuery)) {
            format.outputMask = 0;
            for (std::size_t i = 0; i < outputCount_; ++i) {
                probe.format = codecSurface(probe.codec, decoderSurface(*outputs_[i]));
                status = transport.queryVideoCodec(probe, supported, VideoCodecConfigurationQuery, nullptr,
                    format.header.data(), static_cast<UINT>(format.header.size()));
                if (FAILED(status)) break;
                if (supported) {
                    format.outputMask |= 1u << i;
                    if (features & VideoCodecMftProperties) {
                        std::uint64_t properties = 0;
                        bool queried = false;
                        if (SUCCEEDED(transport.queryVideoCodec(probe, queried, VideoCodecMftProperties, nullptr,
                            format.header.data(), static_cast<UINT>(format.header.size()), &properties)) && queried)
                            codecProperties_.fetch_or(properties);
                    }
                }
            }
        }
        transport.release(transport.device());
        if (FAILED(status)) return status;
        return format.outputMask ? S_OK : MF_E_INVALIDMEDIATYPE;
    }

    enum class CodecControl { Unsupported, Rate, BitRate, MaxBitRate, Buffer, Quality, Qp, MinQp, MaxQp, Gop, Speed, Cabac, BFrames, SelectLayer, LowLatency, ForceKeyFrame };
    CodecControl codecControl(REFGUID api) const noexcept
    {
        const auto capabilities = codecProperties_.load();
        const auto available = [&](std::uint64_t properties) { return (capabilities & properties) != 0; };
        if (!encoding())
            return api == CODECAPI_AVLowLatencyMode && available(VideoPropertyLowLatency) ? CodecControl::LowLatency : CodecControl::Unsupported;
        constexpr auto rates = VideoPropertyRateAverage | VideoPropertyRateConstant | VideoPropertyRateQuality | VideoPropertyRatePeak;
        if (api == CODECAPI_AVEncCommonRateControlMode && available(rates)) return CodecControl::Rate;
        if (api == CODECAPI_AVEncCommonMeanBitRate && available(rates & ~VideoPropertyRateQuality)) return CodecControl::BitRate;
        if (api == CODECAPI_AVEncCommonBufferSize && available(VideoPropertyBuffer)) return CodecControl::Buffer;
        if (api == CODECAPI_AVEncCommonMaxBitRate && available(VideoPropertyMaxBitRate)) return CodecControl::MaxBitRate;
        if (api == CODECAPI_AVEncVideoSelectLayer && (profile_.codec == avc || profile_.codec == hevc)) return CodecControl::SelectLayer;
        if (api == CODECAPI_AVEncVideoMinQP && available(VideoPropertyMinQp)) return CodecControl::MinQp;
        if (api == CODECAPI_AVEncVideoMaxQP && available(VideoPropertyMaxQp)) return CodecControl::MaxQp;
        if (api == CODECAPI_AVEncVideoEncodeQP && available(VideoPropertyQp)) return CodecControl::Qp;
        if (api == CODECAPI_AVLowLatencyMode && available(VideoPropertyLowLatency)) return CodecControl::LowLatency;
        if (api == CODECAPI_AVEncVideoForceKeyFrame && available(VideoPropertyForceKeyFrame)) return CodecControl::ForceKeyFrame;
        if (api == CODECAPI_AVEncCommonQuality && available(VideoPropertyQuality)) return CodecControl::Quality;
        if (api == CODECAPI_AVEncMPVGOPSize && available(VideoPropertyGop)) return CodecControl::Gop;
        if (api == CODECAPI_AVEncCommonQualityVsSpeed && available(VideoPropertySpeed)) return CodecControl::Speed;
        if (api == CODECAPI_AVEncMPVDefaultBPictureCount && available(VideoPropertyBFrames)) return CodecControl::BFrames;
        if (api == CODECAPI_AVEncH264CABACEnable && available(VideoPropertyCabac)) return CodecControl::Cabac;
        return CodecControl::Unsupported;
    }
    static ULONG defaultControl(CodecControl control) noexcept
    {
        switch (control) {
        case CodecControl::Rate: return eAVEncCommonRateControlMode_UnconstrainedVBR;
        case CodecControl::BitRate: return 8000000;
        case CodecControl::MaxQp: return 51;
        case CodecControl::Quality: case CodecControl::Speed: return 50;
        default: return 0;
        }
    }
    static bool booleanControl(CodecControl control) noexcept
    {
        return control == CodecControl::Cabac || control == CodecControl::LowLatency;
    }
    static void controlVariant(CodecControl control, ULONG value, VARIANT &result) noexcept
    {
        result = {};
        if (booleanControl(control)) {
            result.vt = VT_BOOL;
            result.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
        } else if (control == CodecControl::Qp) {
            result.vt = VT_UI8;
            result.ullVal = value;
        } else {
            result.vt = VT_UI4;
            result.ulVal = value;
        }
    }
    HRESULT queryEncodeConfiguration(const StreamFormat &format)
    {
        GpuPvTransport transport;
        auto status = transport.open();
        if (FAILED(status)) return status;
        bool supported = false;
        const bool configured = format.encoder.customized();
        status = transport.queryVideoCodec(format.description, supported,
            VideoCodecMftEncode | (configured ? VideoCodecMftEncodeConfiguration : 0), nullptr,
            configured ? &format.encoder : nullptr, configured ? static_cast<UINT>(format.encoder.wireBytes()) : 0);
        transport.release(transport.device());
        if (FAILED(status)) return status;
        return supported ? S_OK : MF_E_INVALIDMEDIATYPE;
    }

    UINT32 compressionProfile(DXGI_FORMAT format) const
    {
        if (profile_.codec == avc) {
            if (format == DXGI_FORMAT_YUY2) return eAVEncH264VProfile_422;
            if (format == DXGI_FORMAT_AYUV) return eAVEncH264VProfile_444;
            if (format == DXGI_FORMAT_NV12) return eAVEncH264VProfile_High;
        }
        if (profile_.codec == hevc) {
            if (format == DXGI_FORMAT_P010) return eAVEncH265VProfile_Main_420_10;
            if (format == DXGI_FORMAT_Y210) return eAVEncH265VProfile_Main_422_10;
            if (format == DXGI_FORMAT_AYUV) return eAVEncH265VProfile_Main_444_8;
            if (format == DXGI_FORMAT_Y410) return eAVEncH265VProfile_Main_444_10;
            if (format == DXGI_FORMAT_NV12) return eAVEncH265VProfile_Main_420_8;
        }
        return 0;
    }

    HRESULT encodeAvailableType(REFGUID subtype, bool raw, IMFMediaType **value)
    {
        if (!value) return E_POINTER;
        *value = nullptr;
        ComPtr<IMFMediaType> type;
        auto status = mediaType(subtype, &type);
        const auto &desc = format_.description;
        if (SUCCEEDED(status) && desc.width) status = MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, desc.width, desc.height);
        if (SUCCEEDED(status) && desc.frameRateNumerator)
            status = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, desc.frameRateNumerator, desc.frameRateDenominator);
        if (SUCCEEDED(status)) status = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(status) && raw) status = type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        if (SUCCEEDED(status) && raw) status = type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        if (SUCCEEDED(status) && !raw && (profile_.codec == avc || profile_.codec == hevc)) {
            status = type->SetUINT32(MF_MT_AVG_BITRATE, desc.bitRate ? desc.bitRate : 8000000);
            const auto profile = compressionProfile(format_.surface);
            if (SUCCEEDED(status) && profile) status = type->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
        }
        if (SUCCEEDED(status) && !raw) status = type->SetUINT32(MF_MT_VIDEO_NO_FRAME_ORDERING, TRUE);
        if (SUCCEEDED(status)) *value = type.Detach();
        return status;
    }

    HRESULT setEncodeType(bool input, IMFMediaType *type, DWORD flags)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return MF_E_SHUTDOWN;
        if (!(flags & MFT_SET_TYPE_TEST_ONLY) && active_ && !type)
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        StreamFormat next{};
        next.description.direction = VideoDirection::Encode;
        next.description.codec = profile_.codec;
        next.encoder = encoderSettings_;
        next.encoder.avcProfile = VideoAvcProfile::Default;
        next.annex = profile_.codec == avc || profile_.codec == hevc;
        auto *raw = input ? type : inputType_.Get();
        auto *coded = input ? outputType_.Get() : type;
        bool invalidateOther = false;
        if (raw && coded && !active_ && !draining_ && inputEnded_ && !outstanding_ && output_.empty()) {
            UINT32 rawWidth = 0, rawHeight = 0, rawFps = 0, rawDenominator = 0;
            UINT32 codedWidth = 0, codedHeight = 0, codedFps = 0, codedDenominator = 0;
            if (SUCCEEDED(MFGetAttributeSize(raw, MF_MT_FRAME_SIZE, &rawWidth, &rawHeight)) &&
                SUCCEEDED(MFGetAttributeSize(coded, MF_MT_FRAME_SIZE, &codedWidth, &codedHeight)) &&
                SUCCEEDED(MFGetAttributeRatio(raw, MF_MT_FRAME_RATE, &rawFps, &rawDenominator)) &&
                SUCCEEDED(MFGetAttributeRatio(coded, MF_MT_FRAME_RATE, &codedFps, &codedDenominator)) &&
                (rawWidth != codedWidth || rawHeight != codedHeight ||
                 std::uint64_t(rawFps) * codedDenominator != std::uint64_t(codedFps) * rawDenominator)) {
                invalidateOther = true;
                if (input) coded = nullptr;
                else raw = nullptr;
            }
        }
        for (auto *candidate : {raw, coded}) {
            if (!candidate) continue;
            GUID major{}, subtype{};
            UINT32 width = 0, height = 0, fps = 0, denominator = 0;
            if (FAILED(candidate->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Video ||
                FAILED(candidate->GetGUID(MF_MT_SUBTYPE, &subtype))) return MF_E_INVALIDMEDIATYPE;
            if (candidate == raw && !std::any_of(outputs_.begin(), outputs_.begin() + outputCount_, [&](const auto *supported) {
                return *supported == subtype;
            })) return MF_E_INVALIDMEDIATYPE;
            const auto size = MFGetAttributeSize(candidate, MF_MT_FRAME_SIZE, &width, &height);
            const auto rate = MFGetAttributeRatio(candidate, MF_MT_FRAME_RATE, &fps, &denominator);
            if (candidate == raw && !coded && (size == MF_E_ATTRIBUTENOTFOUND || rate == MF_E_ATTRIBUTENOTFOUND))
                return MF_E_TRANSFORM_TYPE_NOT_SET;
            if (FAILED(size) || FAILED(rate) ||
                !width || !height || (width & 1) || (height & 1) || width > 8192 || height > 8192 || !fps || !denominator)
                return MF_E_INVALIDMEDIATYPE;
            auto &desc = next.description;
            if (desc.width && (width != desc.width || height != desc.height ||
                std::uint64_t(fps) * desc.frameRateDenominator != std::uint64_t(desc.frameRateNumerator) * denominator))
                return MF_E_INVALIDMEDIATYPE;
            desc.width = width;
            desc.height = height;
            desc.frameRateNumerator = fps;
            desc.frameRateDenominator = denominator;
            UINT32 interlace = MFVideoInterlace_Unknown;
            if (SUCCEEDED(candidate->GetUINT32(MF_MT_INTERLACE_MODE, &interlace)) &&
                interlace != MFVideoInterlace_Unknown && interlace != MFVideoInterlace_Progressive) return MF_E_INVALIDMEDIATYPE;
            if (candidate == raw) {
                next.setSurface(decoderSurface(subtype));
                UINT32 stride = 0;
                if (SUCCEEDED(candidate->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) next.inputStride = static_cast<LONG>(stride);
                if (next.inputStride < 0) return MF_E_INVALIDMEDIATYPE;
                UINT32 range = MFNominalRange_Unknown, codedRange = MFNominalRange_Unknown;
                candidate->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range);
                if (coded) coded->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &codedRange);
                if (range == MFNominalRange_Unknown) range = codedRange;
                if (codedRange != MFNominalRange_Unknown && range != codedRange) return MF_E_INVALIDMEDIATYPE;
                if (range == MFNominalRange_0_255 && next.surface == DXGI_FORMAT_NV12 &&
                    (profile_.codec == avc || profile_.codec == hevc)) {
                    desc.format = VideoNV12Full;
                } else if (range != MFNominalRange_Unknown &&
                    range != static_cast<UINT32>(profile_.codec == mjpeg ? MFNominalRange_0_255 : MFNominalRange_16_235)) {
                    return MF_E_INVALIDMEDIATYPE;
                }
            } else {
                if (!std::any_of(profile_.coded.begin(), profile_.coded.end(), [&](const auto *supported) {
                    return supported && *supported == subtype;
                })) return MF_E_INVALIDMEDIATYPE;
                if (profile_.codec == avc || profile_.codec == hevc) {
                    if (FAILED(candidate->GetUINT32(MF_MT_AVG_BITRATE, &desc.bitRate)) || !desc.bitRate) desc.bitRate = 8000000;
                    UINT32 profile = 0;
                    const auto expected = compressionProfile(next.surface);
                    if (SUCCEEDED(candidate->GetUINT32(MF_MT_MPEG2_PROFILE, &profile)) && profile && profile != expected) {
                        if (profile_.codec == avc && (next.surface == DXGI_FORMAT_NV12 || next.surface == DXGI_FORMAT_UNKNOWN) &&
                            (profile == eAVEncH264VProfile_Base || profile == eAVEncH264VProfile_Main || profile == eAVEncH264VProfile_High ||
                             profile == eAVEncH264VProfile_ConstrainedBase || profile == eAVEncH264VProfile_ConstrainedHigh))
                            next.encoder.avcProfile = static_cast<VideoAvcProfile>(profile);
                        else if (expected) return MF_E_INVALIDMEDIATYPE;
                    }
                }
            }
        }
        if (profile_.codec == avc || profile_.codec == hevc) {
            UINT32 aspectWidth = 1, aspectHeight = 1;
            if ((coded && SUCCEEDED(MFGetAttributeRatio(coded, MF_MT_PIXEL_ASPECT_RATIO, &aspectWidth, &aspectHeight))) ||
                (raw && SUCCEEDED(MFGetAttributeRatio(raw, MF_MT_PIXEL_ASPECT_RATIO, &aspectWidth, &aspectHeight)))) {
                if (!aspectWidth || !aspectHeight) return MF_E_INVALIDMEDIATYPE;
                const auto divisor = std::gcd(aspectWidth, aspectHeight);
                aspectWidth /= divisor;
                aspectHeight /= divisor;
                if (aspectWidth > UINT16_MAX || aspectHeight > UINT16_MAX) return MF_E_INVALIDMEDIATYPE;
                if (aspectWidth != aspectHeight) {
                    next.encoder.options |= VideoEncoderAspectRatio;
                    next.encoder.aspectWidth = aspectWidth;
                    next.encoder.aspectHeight = aspectHeight;
                }
            }
        }
        if (encoderBitRate_) next.description.bitRate = encoderBitRate_;
        const bool compatible = raw && coded && next.surface == format_.surface && next.inputStride == format_.inputStride &&
            std::memcmp(&next.description, &format_.description, sizeof(next.description)) == 0 &&
            std::memcmp(&next.encoder, &format_.encoder, sizeof(next.encoder)) == 0;
        if (!(flags & MFT_SET_TYPE_TEST_ONLY) && (inputAccepted_ || outstanding_ || !output_.empty()) && !compatible)
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        if (raw && coded && !compatible) {
            const auto status = queryEncodeConfiguration(next);
            if (FAILED(status)) return status;
        }
        if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
        ComPtr<IMFMediaType> snapshot;
        if (type) {
            auto status = MFCreateMediaType(&snapshot);
            if (SUCCEEDED(status)) status = type->CopyAllItems(snapshot.Get());
            if (FAILED(status)) return status;
        }
        auto &current = input ? inputType_ : outputType_;
        current = std::move(snapshot);
        if (invalidateOther) (input ? outputType_ : inputType_).Reset();
        if (!compatible) {
            format_ = std::move(next);
            ++generation_;
            trigger_.notify_one();
        }
        return S_OK;
    }

    bool retainOutput(const StreamFormat &next) const
    {
        const auto &current = format_.description;
        const auto &requested = next.description;
        return outputType_ && requested.codec && current.width == requested.width && current.height == requested.height &&
            current.frameRateNumerator == requested.frameRateNumerator && current.frameRateDenominator == requested.frameRateDenominator &&
            current.codec == requested.codec && availableSurface(next, format_.surface) &&
            ((current.codec != hevc && current.codec != avc) || format_.header == next.header);
    }

    void useFormat(StreamFormat next)
    {
        if (retainOutput(next)) next.setSurface(format_.surface);
        else outputType_.Reset();
        format_ = std::move(next);
    }
    static HRESULT mediaType(REFGUID subtype, IMFMediaType **value)
    {
        if (!value) return E_POINTER;
        *value = nullptr;
        ComPtr<IMFMediaType> type;
        auto status = MFCreateMediaType(&type);
        if (SUCCEEDED(status)) status = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(status)) status = type->SetGUID(MF_MT_SUBTYPE, subtype);
        if (SUCCEEDED(status)) *value = type.Detach();
        return status;
    }
    HRESULT outputType(REFGUID subtype, IMFMediaType **value)
    {
        ComPtr<IMFMediaType> type;
        auto status = mediaType(subtype, &type);
        const auto &description = format_.description;
        if (SUCCEEDED(status)) status = MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, description.width, description.height);
        if (SUCCEEDED(status)) status = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, description.frameRateNumerator,
            description.frameRateDenominator);
        if (SUCCEEDED(status)) status = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(status)) status = type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        if (SUCCEEDED(status)) status = type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        for (std::size_t i = 0; SUCCEEDED(status) && i != format_.color.size(); ++i)
            if (const auto colorValue = format_.color[i]) status = type->SetUINT32(*colorAttributes[i], *colorValue);
        if (SUCCEEDED(status) && profile_.codec == mjpeg)
            status = type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
        if (SUCCEEDED(status)) *value = type.Detach();
        return status;
    }
    static HRESULT currentType(DWORD id, const ComPtr<IMFMediaType> &type, IMFMediaType **value)
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        if (!value) return E_POINTER;
        *value = nullptr;
        return type ? type.CopyTo(value) : MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    bool unlocked() const
    {
        UINT32 value = FALSE;
        return SUCCEEDED(attributes_->GetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, &value)) && value;
    }
    HRESULT needInput()
    {
        ComPtr<IMFMediaEvent> event;
        auto status = MFCreateMediaEvent(METransformNeedInput, GUID_NULL, S_OK, nullptr, &event);
        if (SUCCEEDED(status)) status = event->SetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, 0);
        if (SUCCEEDED(status)) status = events_->QueueEvent(event.Get());
        if (SUCCEEDED(status)) ++tokens_;
        return status;
    }
    HRESULT requestInput()
    {
        if (!active_ || draining_ || inputEnded_) return S_OK;
        const auto capacity = format_.presentationOrder ? VideoPresentationCapacity : VideoSampleCapacity;
        if (encoding()) {
            if (tokens_ || !input_.empty() || preparingInput_ || outstanding_ >= capacity) return S_OK;
            return needInput();
        }
        while (tokens_ + outstanding_ < capacity) {
            const auto status = needInput();
            if (FAILED(status)) return status;
        }
        return S_OK;
    }
    void clear()
    {
        if (change_ && change_->phase != ChangePhase::Negotiating)
            useFormat(std::move(change_->format));
        change_.reset();
        ++generation_;
        active_ = draining_ = inputEnded_ = inputAccepted_ = preparingInput_ = false;
        tokens_ = outstanding_ = 0;
        input_.clear();
        output_.clear();
        forceKeyFrame_ = false;
        trigger_.notify_one();
    }
    void work() noexcept
    {
        const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(apartment)) {
            std::lock_guard<std::mutex> lock(mutex_);
            clear();
            QueueEvent(MEError, GUID_NULL, apartment, nullptr);
            return;
        }
        try { run(); }
        catch (const std::bad_alloc &) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stopped_) { clear(); QueueEvent(MEError, GUID_NULL, E_OUTOFMEMORY, nullptr); }
        }
        CoUninitialize();
    }
    void run()
    {
        std::unique_ptr<CodecEngine> engine;
        StreamFormat format;
        UINT64 generation = UINT64_MAX;
        bool waitForHost = false;
        for (;;) {
            ComPtr<IMFSample> sample;
            bool forceKeyFrame = false;
            ComPtr<IMFDXGIDeviceManager> manager;
            bool reset = false, drain = false, transition = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const auto canPop = [&] {
                    return active_ && !input_.empty() && (reset || !engine || engine->pending.size() < engine->capacity()) && (!change_ ||
                        (change_->phase == ChangePhase::Draining && change_->oldSamples));
                };
                const auto ready = [&] { return stopped_ || generation_ != generation || canPop(); };
                if (waitForHost) trigger_.wait_for(lock, std::chrono::milliseconds(2), ready);
                else trigger_.wait(lock, [&] {
                    return ready() || (active_ && (change_ ? change_->phase == ChangePhase::Draining : draining_));
                });
                if (stopped_) return;
                if (generation_ != generation) {
                    generation = generation_;
                    reset = true;
                    waitForHost = false;
                    format = format_;
                }
                if (!active_) {
                    lock.unlock();
                    if (reset) engine.reset();
                    continue;
                }
                manager = manager_;
                if (canPop()) {
                    sample = std::move(input_.front().sample);
                    forceKeyFrame = input_.front().forceKeyFrame;
                    input_.pop_front();
                    if (encoding()) preparingInput_ = true;
                    if (change_) --change_->oldSamples;
                }
                transition = change_ && change_->phase == ChangePhase::Draining && !change_->oldSamples;
                drain = transition || (!change_ && draining_ && input_.empty());
            }
            if (reset) engine.reset();
            HRESULT status = S_OK;
            if (!engine && sample) {
                engine = std::make_unique<CodecEngine>();
                status = engine->initialize(format, manager.Get());
            }
            const bool preparedInput = !!sample;
            if (SUCCEEDED(status) && sample) status = engine->submit(format, *sample.Get(), forceKeyFrame);
            sample.Reset();
            HRESULT drainStatus = S_OK;
            if (SUCCEEDED(status) && drain && engine) {
                drainStatus = engine->drain();
                if (FAILED(drainStatus)) status = drainStatus;
            }
            ComPtr<IMFSample> result;
            if (SUCCEEDED(status) && engine && !engine->pending.empty()) status = engine->output(&result);
            const bool drained = SUCCEEDED(status) && drain && drainStatus == S_OK && (!engine || engine->pending.empty());
            waitForHost = engine && (!engine->pending.empty() || (drain && !drained));
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stopped_ || generation != generation_) continue;
                if (preparedInput && encoding()) preparingInput_ = false;
                if (FAILED(status)) {
                    clear();
                    QueueEvent(MEError, GUID_NULL, status, nullptr);
                    continue;
                }
                if (result) {
                    output_.push_back(std::move(result));
                    QueueEvent(METransformHaveOutput, GUID_NULL, S_OK, nullptr);
                }
                if (preparedInput && encoding()) {
                    const auto requested = requestInput();
                    if (FAILED(requested)) QueueEvent(MEError, GUID_NULL, requested, nullptr);
                }
                if (drained) {
                    if (transition) {
                        if (retainOutput(change_->format)) {
                            useFormat(std::move(change_->format));
                            change_.reset();
                            ++generation_;
                        } else {
                            change_->phase = ChangePhase::Ready;
                            QueueEvent(METransformHaveOutput, GUID_NULL, S_OK, nullptr);
                        }
                    } else {
                        active_ = draining_ = inputAccepted_ = false;
                        ++generation_;
                        QueueEvent(METransformDrainComplete, GUID_NULL, S_OK, nullptr);
                    }
                }
            }
        }
    }
    std::atomic<ULONG> references_{1};
    std::mutex mutex_;
    std::condition_variable trigger_;
    ComPtr<IMFMediaEventQueue> events_;
    ComPtr<IMFAttributes> attributes_, inputAttributes_, outputAttributes_;
    ComPtr<IMFMediaType> inputType_, outputType_;
    ComPtr<IMFDXGIDeviceManager> manager_;
    const CodecProfile &profile_;
    StreamFormat format_;
    VideoEncoderConfiguration encoderSettings_{};
    UINT32 encoderBitRate_ = 0;
    std::optional<FormatChange> change_;
    struct InputSample { ComPtr<IMFSample> sample; bool forceKeyFrame; };
    std::deque<InputSample> input_;
    std::deque<ComPtr<IMFSample>> output_;
    std::thread worker_;
    UINT64 generation_ = 0;
    UINT tokens_ = 0, outstanding_ = 0;
    bool active_ = false, draining_ = false, inputEnded_ = false, inputAccepted_ = false, stopped_ = false;
    std::atomic<std::uint64_t> codecProperties_{0};
    std::uint64_t decoderOptions_ = 0;
    bool codecPropertiesTransport_ = false, forceKeyFrame_ = false, preparingInput_ = false;
    std::array<const GUID *, maxOutputTypes> outputs_{};
    std::size_t outputCount_ = 0;
};

class Factory final : public IClassFactory, ModuleObject {
public:
    explicit Factory(const CodecProfile &profile) : profile_(profile) {}

    STDMETHODIMP QueryInterface(REFIID iid, void **object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid != IID_IUnknown && iid != IID_IClassFactory) return E_NOINTERFACE;
        *object = static_cast<IClassFactory *>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override
    {
        const auto count = --references_;
        if (!count) delete this;
        return count;
    }
    STDMETHODIMP CreateInstance(IUnknown *outer, REFIID iid, void **object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        try {
            ComPtr<CodecTransform> transform;
            transform.Attach(new CodecTransform(profile_));
            auto status = transform->initialize();
            if (SUCCEEDED(status)) status = transform->QueryInterface(iid, object);
            return status;
        } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
    }
    STDMETHODIMP LockServer(BOOL lock) override
    {
        if (lock) ++moduleReferences;
        else --moduleReferences;
        return S_OK;
    }
private:
    std::atomic<ULONG> references_{1};
    const CodecProfile &profile_;
};
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID cls, REFIID iid, void **object)
{
    if (!object) return E_POINTER;
    *object = nullptr;
    const auto profile = std::find_if(std::begin(profiles), std::end(profiles),
        [&](const CodecProfile &candidate) { return candidate.id == cls; });
    if (profile == std::end(profiles)) return CLASS_E_CLASSNOTAVAILABLE;
    auto *factory = new (std::nothrow) Factory(*profile);
    if (!factory) return E_OUTOFMEMORY;
    const auto status = factory->QueryInterface(iid, object);
    factory->Release();
    return status;
}

extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    return moduleReferences.load() ? S_FALSE : S_OK;
}

extern "C" HRESULT WINAPI DllRegisterServer()
{
    return updateRegistration(false);
}

extern "C" HRESULT WINAPI DllUnregisterServer()
{
    return updateRegistration(true);
}
