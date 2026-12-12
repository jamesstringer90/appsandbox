#define INITGUID
#include "platform.h"

#define COM_NO_WINDOWS_H
#include <dxcore_interface.h>
#include <d3dkmthk.h>

#include <array>
#include <atomic>
#include <memory>
#include <new>

extern "C" {
NTSTATUS APIENTRY D3DKMTEnumAdapters2(const D3DKMT_ENUMADAPTERS2 *);
NTSTATUS APIENTRY D3DKMTCloseAdapter(const D3DKMT_CLOSEADAPTER *);
NTSTATUS APIENTRY D3DKMTQueryAdapterInfo(const D3DKMT_QUERYADAPTERINFO *);
NTSTATUS APIENTRY D3DKMTQueryVideoMemoryInfo(D3DKMT_QUERYVIDEOMEMORYINFO *);
}

namespace {

HRESULT result(NTSTATUS status)
{
    if (NT_SUCCESS(status))
        return S_OK;
    switch (static_cast<ULONG>(status)) {
    case 0xc0000002u:
    case 0xc00000bbu:
        return DXGI_ERROR_UNSUPPORTED;
    case 0xc000000du:
        return E_INVALIDARG;
    case 0xc0000017u:
    case 0xc000009au:
        return E_OUTOFMEMORY;
    case 0xc00002b6u:
        return DXGI_ERROR_DEVICE_REMOVED;
    default:
        return HRESULT_FROM_NT(status);
    }
}

template <typename T>
HRESULT query(D3DKMT_HANDLE handle, KMTQUERYADAPTERINFOTYPE type, T &data)
{
    D3DKMT_QUERYADAPTERINFO args{};
    args.hAdapter = handle;
    args.Type = type;
    args.pPrivateDriverData = &data;
    args.PrivateDriverDataSize = sizeof(data);
    return result(D3DKMTQueryAdapterInfo(&args));
}

void closeAdapter(D3DKMT_HANDLE handle)
{
    if (handle) {
        D3DKMT_CLOSEADAPTER args{};
        args.hAdapter = handle;
        D3DKMTCloseAdapter(&args);
    }
}

template <typename T>
HRESULT writeValue(const T &value, size_t size, void *output)
{
    if (!output)
        return E_POINTER;
    if (size < sizeof(value))
        return E_INVALIDARG;
    std::memcpy(output, &value, sizeof(value));
    return S_OK;
}

template <typename Interface, typename Object>
class ComObject : public Interface {
public:
    ULONG STDMETHODCALLTYPE AddRef() final { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() final
    {
        const auto remaining = --references_;
        if (!remaining)
            delete static_cast<Object *>(this);
        return remaining;
    }

protected:
    HRESULT queryInterface(bool supported, void **out)
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (!supported)
            return E_NOINTERFACE;
        *out = static_cast<Interface *>(this);
        AddRef();
        return S_OK;
    }

private:
    std::atomic<ULONG> references_{1};
};

class Adapter final : public ComObject<IDXCoreAdapter1, Adapter> {
public:
    Adapter(IDXCoreAdapterFactory1 *factory, const D3DKMT_ADAPTERINFO &adapter)
        : factory_(factory), handle_(adapter.hAdapter), luid_(adapter.AdapterLuid) { factory_->AddRef(); }

    ~Adapter()
    {
        closeAdapter(handle_);
        factory_->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        return queryInterface(iid == IID_IUnknown || iid == IID_IDXCoreAdapter || iid == IID_IDXCoreAdapter1, out);
    }

    bool STDMETHODCALLTYPE IsValid() override
    {
        D3DKMT_ADAPTERTYPE type{};
        return SUCCEEDED(query(handle_, KMTQAITYPE_ADAPTERTYPE, type));
    }

    bool STDMETHODCALLTYPE IsAttributeSupported(REFGUID attr) override
    {
        D3DKMT_ADAPTERTYPE type{};
        if (FAILED(query(handle_, KMTQAITYPE_ADAPTERTYPE, type)) || !type.RenderSupported)
            return false;
        if (attr == DXCORE_ADAPTER_ATTRIBUTE_D3D12_CORE_COMPUTE ||
            attr == DXCORE_ADAPTER_ATTRIBUTE_D3D12_GENERIC_ML)
            return true;
        if (attr == DXCORE_HARDWARE_TYPE_ATTRIBUTE_GPU)
            return !type.SoftwareDevice;
        return !type.ComputeOnly && (attr == DXCORE_ADAPTER_ATTRIBUTE_D3D11_GRAPHICS ||
            attr == DXCORE_ADAPTER_ATTRIBUTE_D3D12_GRAPHICS || attr == DXCORE_ADAPTER_ATTRIBUTE_D3D12_GENERIC_MEDIA);
    }

    bool STDMETHODCALLTYPE IsPropertySupported(DXCoreAdapterProperty property) override
    {
        size_t size = 0;
        return SUCCEEDED(GetPropertySize(property, &size));
    }

    HRESULT STDMETHODCALLTYPE GetPropertySize(DXCoreAdapterProperty property, size_t *size) override
    {
        using Prop = DXCoreAdapterProperty;
        if (!size)
            return E_POINTER;
        *size = 0;
        switch (property) {
        case Prop::InstanceLuid: *size = sizeof(luid_); break;
        case Prop::DriverVersion:
        case Prop::DedicatedAdapterMemory:
        case Prop::DedicatedSystemMemory:
        case Prop::SharedSystemMemory: *size = sizeof(uint64_t); break;
        case Prop::DriverDescription: return description(size, 0, nullptr);
        case Prop::HardwareID: *size = sizeof(DXCoreHardwareID); break;
        case Prop::KmdModelVersion:
        case Prop::ComputePreemptionGranularity:
        case Prop::GraphicsPreemptionGranularity:
        case Prop::PhysicalAdapterCount: *size = sizeof(uint32_t); break;
        case Prop::IsHardware:
        case Prop::IsIntegrated:
        case Prop::IsDetachable: *size = sizeof(bool); break;
        case Prop::HardwareIDParts: *size = sizeof(DXCoreHardwareIDParts); break;
        default: return DXGI_ERROR_INVALID_CALL;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetProperty(DXCoreAdapterProperty property, size_t size, void *out) override
    {
        using Prop = DXCoreAdapterProperty;
        switch (property) {
        case Prop::InstanceLuid:
            return writeValue(luid_, size, out);
        case Prop::DriverVersion: {
            D3DKMT_UMD_DRIVER_VERSION data{};
            const auto hr = query(handle_, KMTQAITYPE_UMD_DRIVER_VERSION, data);
            return FAILED(hr) && hr != DXGI_ERROR_UNSUPPORTED ? hr : writeValue(static_cast<uint64_t>(data.DriverVersion.QuadPart), size, out);
        }
        case Prop::DriverDescription: {
            size_t needed = 0;
            return out ? description(&needed, size, out) : E_POINTER;
        }
        case Prop::HardwareID:
        case Prop::HardwareIDParts: {
            D3DKMT_QUERY_DEVICE_IDS data{};
            const auto hr = query(handle_, KMTQAITYPE_PHYSICALADAPTERDEVICEIDS, data);
            if (FAILED(hr))
                return hr;
            const auto &ids = data.DeviceIds;
            if (property == Prop::HardwareIDParts)
                return writeValue(DXCoreHardwareIDParts{ids.VendorID, ids.DeviceID, ids.SubSystemID, ids.SubVendorID, ids.RevisionID}, size, out);
            const auto subsystem = ((ids.SubSystemID & 0xffffu) << 16) | (ids.SubVendorID & 0xffffu);
            return writeValue(DXCoreHardwareID{ids.VendorID, ids.DeviceID, subsystem, ids.RevisionID}, size, out);
        }
        case Prop::KmdModelVersion: {
            D3DKMT_DRIVERVERSION data{};
            const auto hr = query(handle_, KMTQAITYPE_DRIVERVERSION_RENDER, data);
            return FAILED(hr) ? hr : writeValue(static_cast<uint32_t>(data), size, out);
        }
        case Prop::ComputePreemptionGranularity:
        case Prop::GraphicsPreemptionGranularity: {
            D3DKMT_WDDM_1_2_CAPS data{};
            const auto hr = query(handle_, KMTQAITYPE_WDDM_1_2_CAPS, data);
            if (FAILED(hr))
                return hr;
            const auto &caps = data.PreemptionCaps;
            const auto value = property == Prop::ComputePreemptionGranularity ?
                static_cast<uint32_t>(caps.ComputePreemptionGranularity) : static_cast<uint32_t>(caps.GraphicsPreemptionGranularity);
            return writeValue(value, size, out);
        }
        case Prop::DedicatedAdapterMemory:
        case Prop::DedicatedSystemMemory:
        case Prop::SharedSystemMemory: {
            D3DKMT_SEGMENTSIZEINFO data{};
            const auto hr = query(handle_, KMTQAITYPE_GETSEGMENTSIZE, data);
            if (FAILED(hr))
                return hr;
            if (property == Prop::DedicatedAdapterMemory)
                return writeValue(data.DedicatedVideoMemorySize, size, out);
            if (property == Prop::DedicatedSystemMemory)
                return writeValue(data.DedicatedSystemMemorySize, size, out);
            return writeValue(data.SharedSystemMemorySize, size, out);
        }
        case Prop::IsHardware:
        case Prop::IsIntegrated:
        case Prop::IsDetachable: {
            D3DKMT_ADAPTERTYPE data{};
            const auto hr = query(handle_, KMTQAITYPE_ADAPTERTYPE, data);
            if (FAILED(hr))
                return hr;
            const bool value = property == Prop::IsHardware ? !data.SoftwareDevice :
                               property == Prop::IsIntegrated ? data.HybridIntegrated != 0 : data.Detachable != 0;
            return writeValue(value, size, out);
        }
        case Prop::PhysicalAdapterCount: {
            D3DKMT_PHYSICAL_ADAPTER_COUNT data{};
            const auto hr = query(handle_, KMTQAITYPE_PHYSICALADAPTERCOUNT, data);
            return FAILED(hr) ? hr : writeValue(data.Count, size, out);
        }
        default:
            return DXGI_ERROR_INVALID_CALL;
        }
    }

    bool STDMETHODCALLTYPE IsQueryStateSupported(DXCoreAdapterState state) override
    {
        return state == DXCoreAdapterState::IsDriverUpdateInProgress || state == DXCoreAdapterState::AdapterMemoryBudget;
    }

    HRESULT STDMETHODCALLTYPE QueryState(DXCoreAdapterState state, size_t inputSize, const void *input,
                                         size_t outputSize, void *out) override
    {
        if (state == DXCoreAdapterState::IsDriverUpdateInProgress) {
            if (inputSize)
                return E_INVALIDARG;
            BOOL updating = FALSE;
            const auto hr = query(handle_, KMTQAITYPE_CHECKDRIVERUPDATESTATUS_RENDER, updating);
            return FAILED(hr) ? hr : writeValue(updating != FALSE, outputSize, out);
        }
        if (state != DXCoreAdapterState::AdapterMemoryBudget)
            return DXGI_ERROR_INVALID_CALL;
        if (!input || !out)
            return E_POINTER;
        DXCoreAdapterMemoryBudgetNodeSegmentGroup group{};
        if (inputSize != sizeof(group) || outputSize < sizeof(DXCoreAdapterMemoryBudget))
            return E_INVALIDARG;
        std::memcpy(&group, input, sizeof(group));
        if (group.segmentGroup != DXCoreSegmentGroup::Local && group.segmentGroup != DXCoreSegmentGroup::NonLocal)
            return E_INVALIDARG;

        D3DKMT_QUERYVIDEOMEMORYINFO data{};
        data.hAdapter = handle_;
        data.PhysicalAdapterIndex = group.nodeIndex;
        data.MemorySegmentGroup = group.segmentGroup == DXCoreSegmentGroup::Local ?
            D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL : D3DKMT_MEMORY_SEGMENT_GROUP_NON_LOCAL;
        const auto hr = result(D3DKMTQueryVideoMemoryInfo(&data));
        if (FAILED(hr))
            return hr;
        return writeValue(DXCoreAdapterMemoryBudget{data.Budget, data.CurrentUsage,
                          data.AvailableForReservation, data.CurrentReservation}, outputSize, out);
    }

    bool STDMETHODCALLTYPE IsSetStateSupported(DXCoreAdapterState) override { return false; }

    HRESULT STDMETHODCALLTYPE SetState(DXCoreAdapterState, size_t, const void *, size_t, const void *) override
    {
        return DXGI_ERROR_INVALID_CALL;
    }

    HRESULT STDMETHODCALLTYPE GetFactory(REFIID iid, void **out) override { return factory_->QueryInterface(iid, out); }

    HRESULT STDMETHODCALLTYPE GetPropertyWithInput(DXCoreAdapterProperty, size_t, const void *, size_t, void *) override
    {
        return DXGI_ERROR_INVALID_CALL;
    }

private:
    HRESULT description(size_t *size, size_t capacity, void *out)
    {
        D3DKMT_DRIVER_DESCRIPTION data{};
        const auto hr = query(handle_, KMTQAITYPE_DRIVER_DESCRIPTION_RENDER, data);
        D3DKMT_ADAPTERREGISTRYINFO registry{};
        const WCHAR *name = data.DriverDescription;
        size_t capacityChars = ARRAYSIZE(data.DriverDescription);
        if (FAILED(hr)) {
            const auto fallback = query(handle_, KMTQAITYPE_ADAPTERREGISTRYINFO, registry);
            if (FAILED(fallback))
                return fallback;
            name = registry.AdapterString;
            capacityChars = ARRAYSIZE(registry.AdapterString);
        }
        const auto *end = std::wmemchr(name, 0, capacityChars);
        if (!end)
            return DXGI_ERROR_DRIVER_INTERNAL_ERROR;
        const auto chars = static_cast<int>(end - name + 1);
        const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, chars, nullptr, 0, nullptr, nullptr);
        if (!bytes)
            return DXGI_ERROR_DRIVER_INTERNAL_ERROR;
        *size = bytes;
        if (!out)
            return S_OK;
        if (capacity < *size)
            return E_INVALIDARG;
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, chars, static_cast<char *>(out), bytes, nullptr, nullptr))
            return DXGI_ERROR_DRIVER_INTERNAL_ERROR;
        return S_OK;
    }

    IDXCoreAdapterFactory1 *factory_;
    D3DKMT_HANDLE handle_;
    LUID luid_;
};

struct ReleaseAdapter {
    void operator()(Adapter *adapter) const { adapter->Release(); }
};

using AdapterPtr = std::unique_ptr<Adapter, ReleaseAdapter>;

class AdapterList final : public ComObject<IDXCoreAdapterList, AdapterList> {
public:
    AdapterList(IDXCoreAdapterFactory1 *factory, std::vector<AdapterPtr> adapters)
        : factory_(factory), adapters_(std::move(adapters)) { factory_->AddRef(); }

    ~AdapterList() { factory_->Release(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        return queryInterface(iid == IID_IUnknown || iid == IID_IDXCoreAdapterList, out);
    }

    HRESULT STDMETHODCALLTYPE GetAdapter(uint32_t index, REFIID iid, void **out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (index >= adapters_.size())
            return E_INVALIDARG;
        return adapters_[index]->QueryInterface(iid, out);
    }

    uint32_t STDMETHODCALLTYPE GetAdapterCount() override { return static_cast<uint32_t>(adapters_.size()); }

    bool STDMETHODCALLTYPE IsStale() override
    {
        return std::any_of(adapters_.begin(), adapters_.end(), [](const auto &adapter) { return !adapter->IsValid(); });
    }

    HRESULT STDMETHODCALLTYPE GetFactory(REFIID iid, void **out) override { return factory_->QueryInterface(iid, out); }

    HRESULT STDMETHODCALLTYPE Sort(uint32_t count, const DXCoreAdapterPreference *preferences) override
    {
        if (!count || !preferences)
            return E_INVALIDARG;
        for (uint32_t i = 0; i < count; ++i)
            if (!IsAdapterPreferenceSupported(preferences[i]))
                return E_INVALIDARG;
        using Preference = DXCoreAdapterPreference;
        const auto score = [](Adapter &adapter, Preference preference) -> uint64_t {
            using Prop = DXCoreAdapterProperty;
            if (preference == Preference::HighPerformance) {
                uint64_t memory = 0;
                adapter.GetProperty(Prop::DedicatedAdapterMemory, sizeof(memory), &memory);
                return memory;
            }
            bool match = false;
            adapter.GetProperty(preference == Preference::Hardware ? Prop::IsHardware : Prop::IsIntegrated, sizeof(match), &match);
            return match;
        };
        try {
            std::stable_sort(adapters_.begin(), adapters_.end(), [&](const auto &a, const auto &b) {
                for (uint32_t i = 0; i < count; ++i) {
                    const auto left = score(*a, preferences[i]);
                    const auto right = score(*b, preferences[i]);
                    if (left != right)
                        return left > right;
                }
                return false;
            });
        } catch (const std::bad_alloc &) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    bool STDMETHODCALLTYPE IsAdapterPreferenceSupported(DXCoreAdapterPreference preference) override
    {
        return preference == DXCoreAdapterPreference::Hardware || preference == DXCoreAdapterPreference::MinimumPower ||
               preference == DXCoreAdapterPreference::HighPerformance;
    }

private:
    IDXCoreAdapterFactory1 *factory_;
    std::vector<AdapterPtr> adapters_;
};

struct AdapterHandles {
    ~AdapterHandles() { for (const auto &adapter : devices) closeAdapter(adapter.hAdapter); }

    HRESULT enumerate()
    {
        D3DKMT_ENUMADAPTERS2 args{};
        args.NumAdapters = devices.size();
        args.pAdapters = devices.data();
        const auto hr = result(D3DKMTEnumAdapters2(&args));
        if (FAILED(hr))
            return hr;
        if (args.NumAdapters > devices.size())
            return E_UNEXPECTED;
        count = args.NumAdapters;
        return S_OK;
    }

    std::array<D3DKMT_ADAPTERINFO, 64> devices{};
    uint32_t count = 0;
};

class Factory final : public ComObject<IDXCoreAdapterFactory1, Factory> {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        return queryInterface(iid == IID_IUnknown || iid == IID_IDXCoreAdapterFactory || iid == IID_IDXCoreAdapterFactory1, out);
    }

    HRESULT STDMETHODCALLTYPE CreateAdapterList(uint32_t count, const GUID *attributes, REFIID iid, void **out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (!count || !attributes)
            return E_INVALIDARG;
        return list(iid, out, [&](Adapter &adapter) {
            return std::all_of(attributes, attributes + count, [&](const auto &attr) { return adapter.IsAttributeSupported(attr); });
        });
    }

    HRESULT STDMETHODCALLTYPE GetAdapterByLuid(const LUID &luid, REFIID iid, void **out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        AdapterHandles handles;
        const auto hr = handles.enumerate();
        if (FAILED(hr))
            return hr;
        for (uint32_t i = 0; i < handles.count; ++i) {
            auto &info = handles.devices[i];
            if (info.AdapterLuid.LowPart != luid.LowPart || info.AdapterLuid.HighPart != luid.HighPart)
                continue;
            auto adapter = own(info);
            return adapter ? adapter->QueryInterface(iid, out) : E_OUTOFMEMORY;
        }
        return DXGI_ERROR_NOT_FOUND;
    }

    bool STDMETHODCALLTYPE IsNotificationTypeSupported(DXCoreNotificationType) override { return false; }

    HRESULT STDMETHODCALLTYPE RegisterEventNotification(IUnknown *, DXCoreNotificationType, PFN_DXCORE_NOTIFICATION_CALLBACK,
                                                         void *, uint32_t *cookie) override
    {
        if (!cookie)
            return E_POINTER;
        *cookie = 0;
        return DXGI_ERROR_INVALID_CALL;
    }

    HRESULT STDMETHODCALLTYPE UnregisterEventNotification(uint32_t) override { return DXGI_ERROR_INVALID_CALL; }

    HRESULT STDMETHODCALLTYPE CreateAdapterListByWorkload(DXCoreWorkload workload, DXCoreRuntimeFilterFlags runtime,
        DXCoreHardwareTypeFilterFlags hardware, REFIID iid, void **out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (workload > DXCoreWorkload::MachineLearning ||
            (static_cast<uint32_t>(runtime) & ~3u) || (static_cast<uint32_t>(hardware) & ~15u))
            return E_INVALIDARG;
        const GUID *workloadAttributes[] = {&DXCORE_ADAPTER_ATTRIBUTE_D3D12_GRAPHICS, &DXCORE_ADAPTER_ATTRIBUTE_D3D12_CORE_COMPUTE,
            &DXCORE_ADAPTER_ATTRIBUTE_D3D12_GENERIC_MEDIA, &DXCORE_ADAPTER_ATTRIBUTE_D3D12_GENERIC_ML};
        return list(iid, out, [&](Adapter &adapter) {
            if (hardware != DXCoreHardwareTypeFilterFlags::None &&
                ((hardware & DXCoreHardwareTypeFilterFlags::GPU) == DXCoreHardwareTypeFilterFlags::None ||
                 !adapter.IsAttributeSupported(DXCORE_HARDWARE_TYPE_ATTRIBUTE_GPU)))
                return false;
            if (runtime == DXCoreRuntimeFilterFlags::D3D11)
                return workload == DXCoreWorkload::Graphics && adapter.IsAttributeSupported(DXCORE_ADAPTER_ATTRIBUTE_D3D11_GRAPHICS);
            return adapter.IsAttributeSupported(*workloadAttributes[static_cast<uint32_t>(workload)]);
        });
    }

private:
    AdapterPtr own(D3DKMT_ADAPTERINFO &info)
    {
        AdapterPtr adapter(new (std::nothrow) Adapter(this, info));
        if (adapter)
            info.hAdapter = 0;
        return adapter;
    }

    template <typename Filter>
    HRESULT list(REFIID iid, void **out, Filter &&filter)
    {
        if (iid != IID_IUnknown && iid != IID_IDXCoreAdapterList)
            return E_NOINTERFACE;
        AdapterHandles handles;
        const auto hr = handles.enumerate();
        if (FAILED(hr))
            return hr;
        try {
            std::vector<AdapterPtr> adapters;
            adapters.reserve(handles.count);
            for (uint32_t i = 0; i < handles.count; ++i) {
                auto adapter = own(handles.devices[i]);
                if (!adapter)
                    return E_OUTOFMEMORY;
                if (filter(*adapter))
                    adapters.push_back(std::move(adapter));
            }
            auto *list = new (std::nothrow) AdapterList(this, std::move(adapters));
            if (!list)
                return E_OUTOFMEMORY;
            *out = static_cast<IDXCoreAdapterList *>(list);
            return S_OK;
        } catch (const std::bad_alloc &) {
            return E_OUTOFMEMORY;
        }
    }
};

}

extern "C" __attribute__((visibility("default"))) HRESULT WINAPI DXCoreCreateAdapterFactory(REFIID iid, void **out)
{
    if (!out)
        return E_POINTER;
    *out = nullptr;
    if (iid != IID_IUnknown && iid != IID_IDXCoreAdapterFactory && iid != IID_IDXCoreAdapterFactory1)
        return E_NOINTERFACE;
    auto *factory = new (std::nothrow) Factory;
    if (!factory)
        return E_OUTOFMEMORY;
    *out = static_cast<IDXCoreAdapterFactory1 *>(factory);
    return S_OK;
}

extern "C" __attribute__((visibility("default"))) HRESULT WINAPI DXCoreCreateInternalFactory(REFIID, void **out)
{
    if (!out)
        return E_POINTER;
    *out = nullptr;
    return E_NOINTERFACE;
}
