#include "backend.h"
#include "hdv-gpu.h"
#include "../../src/core/protocol.h"
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <memory>

using Microsoft::WRL::ComPtr;

thread_local uint64_t *AsbD3DBackend::displaySurface = nullptr;

namespace {
struct DisplayPool {
    LUID adapter;
    uint64_t client, session;
    UINT width, height;
    DXGI_FORMAT format;
    HMODULE module = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGIKeyedMutex> mutexes[DISPLAY_GPU_SLOTS];
    HANDLE handles[DISPLAY_GPU_SLOTS]{};

    ~DisplayPool()
    {
        for (auto handle : handles)
            if (handle) CloseHandle(handle);
    }

    HRESULT create(uint64_t *keys, uint64_t *&reservation)
    {
        ComPtr<IDXGIFactory4> factory;
        auto hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) return hr;
        ComPtr<IDXGIAdapter1> gpu;
        hr = factory->EnumAdapterByLuid(adapter, IID_PPV_ARGS(&gpu));
        if (FAILED(hr)) return hr;
        hr = D3D11CreateDevice(gpu.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED,
            nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
        if (FAILED(hr)) return hr;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = format;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        for (UINT i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
            ComPtr<ID3D11Texture2D> texture;
            reservation = keys + i;
            hr = device->CreateTexture2D(&desc, nullptr, &texture);
            reservation = nullptr;
            if (FAILED(hr)) return hr;
            if (!keys[i]) return DXGI_ERROR_UNSUPPORTED;
            hr = texture.As(&mutexes[i]);
            if (FAILED(hr)) return hr;
            ComPtr<IDXGIResource1> resource;
            hr = texture.As(&resource);
            if (FAILED(hr)) return hr;
            hr = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                              nullptr, &handles[i]);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

    void run(uint64_t *&reservation)
    {
        AsbD3DBackend channel;
        if (FAILED(channel.open()) || !channel.usesHdv()) return;
        AsbD3DReply reply{};
        const uint64_t query[8] = {0, client, ASB_HDV_GPU_DISPLAY_RELEASE};
        if (channel.call(ASB_HDV_GPU_DISPLAY, query, nullptr, 0, &reply) != S_OK ||
            !reply.values[0] || !reply.values[1] || reply.values[1] > DISPLAY_MAX_WIDTH ||
            !reply.values[2] || reply.values[2] > DISPLAY_MAX_HEIGHT ||
            (reply.values[3] != DXGI_FORMAT_B8G8R8A8_UNORM && reply.values[3] != DXGI_FORMAT_R16G16B16A16_FLOAT))
            return;
        session = reply.values[0];
        width = static_cast<UINT>(reply.values[1]);
        height = static_cast<UINT>(reply.values[2]);
        format = static_cast<DXGI_FORMAT>(reply.values[3]);
        const bool release = (reply.values[4] & ASB_HDV_GPU_DISPLAY_RELEASE) != 0;
        uint64_t args[8] = {session};
        static_assert(2 + 2 * DISPLAY_GPU_SLOTS == 8);
        const auto hr = create(args + 2 + DISPLAY_GPU_SLOTS, reservation);
        args[1] = static_cast<UINT>(hr);
        for (UINT i = 0; i < DISPLAY_GPU_SLOTS; ++i)
            args[2 + i] = reinterpret_cast<uintptr_t>(handles[i]);
        const auto bound = channel.call(ASB_HDV_GPU_DISPLAY, args, nullptr, 0, &reply);
        if (hr != S_OK || (bound != S_OK && (release || reply.status))) return;
        for (auto &handle : handles) handle = nullptr;
        if (bound != S_OK) return;
        const uint64_t poll[8] = {session, S_FALSE};
        UINT index = 0;
        auto check = GetTickCount64();
        bool publish = release;
        for (;;) {
            const auto now = GetTickCount64();
            if (publish || now - check >= 250) {
                if (channel.call(ASB_HDV_GPU_DISPLAY, poll, nullptr, 0, &reply) != S_OK) break;
                publish = false;
                check = now;
            }
            const auto result = mutexes[index]->AcquireSync(1, 100);
            if (result == S_OK) {
                if (mutexes[index]->ReleaseSync(0) != S_OK) break;
                index = (index + 1) % DISPLAY_GPU_SLOTS;
            } else if (result != WAIT_TIMEOUT) break;
        }
        const uint64_t finish[8] = {session, S_FALSE, ASB_HDV_GPU_DISPLAY_RELEASE};
        if (release && channel.call(ASB_HDV_GPU_DISPLAY, finish, nullptr, 0, &reply) == S_OK &&
            reply.values[0] == session && reply.values[1] <= DISPLAY_GPU_SLOTS) {
            for (UINT i = static_cast<UINT>(reply.values[1]); i < DISPLAY_GPU_SLOTS; ++i)
                handles[i] = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(args[2 + i]));
        }
    }
};
}

void AsbD3DBackend::start_display(LUID adapter, uint64_t client)
{
    std::unique_ptr<DisplayPool> pool(new (std::nothrow) DisplayPool{});
    if (!pool) return;
    pool->adapter = adapter;
    pool->client = client;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(&start_display), &pool->module)) return;
    const auto callback = [](PTP_CALLBACK_INSTANCE instance, void *context) {
        std::unique_ptr<DisplayPool> display(static_cast<DisplayPool *>(context));
        FreeLibraryWhenCallbackReturns(instance, display->module);
        CallbackMayRunLong(instance);
        display->run(displaySurface);
    };
    if (TrySubmitThreadpoolCallback(callback, pool.get(), nullptr))
        pool.release();
    else FreeLibrary(pool->module);
}
