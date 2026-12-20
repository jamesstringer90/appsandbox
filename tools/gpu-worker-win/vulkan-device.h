#pragma once

#include <windows.h>
#include <TraceLoggingProvider.h>
#include "../transport/worker-memory.h"
#include <memory>
#include "../../src/backend_win/gpu_broker.h"

TRACELOGGING_DECLARE_PROVIDER(vulkanDiagnostics);

namespace asb {

class VulkanDeviceService {
public:
    static std::unique_ptr<VulkanDeviceService> create(const LUID &adapter, std::shared_ptr<void> pool,
        std::size_t poolBytes, PoolNotify notify, AsbGpuBudgetPage &budget, UINT64 &localBytes, DeviceReply &result);
    ~VulkanDeviceService();
    std::unique_ptr<VulkanDeviceService> createClient(const std::shared_ptr<NativeMemoryAccount> &account);
    HRESULT shareAllocation(const AsbStandardSurface &surface, bool cancel);
    HRESULT importAllocation(const AsbStandardSurface &surface, bool readOnly, std::uint64_t &object);
    HRESULT publishSurface(const AsbStandardSurface &surface, const std::shared_ptr<NativeMemoryAccount> &account);
    DeviceReply openSurface(const DeviceRequest &request, const AsbStandardSurface &surface, bool readOnly,
                            const TextureDescription *description);
    void closeSurface(const AsbStandardSurface &surface);

    static constexpr std::uint64_t transportFeatures = RequiredTransportFeatures &
        ~(TransportFeatureSharedFP16 | TransportFeatureSharedRGB10A2);
    static constexpr std::uint64_t extendedFeatures = ExtendedTransportFeatureAtomicCopy32;
    LUID adapter() const;
    HRESULT display(const DisplayGpuPacket &packet, AsbGpuDisplayReply &reply);
    HRESULT bindDisplayTargets(const std::uint64_t *keys);
    bool hasQueue() const;
    bool hasDisplaySource(const DisplayGpuPacket &packet) const;
    bool notifyCompletion(std::uint64_t id, std::uint32_t &status, HANDLE interrupt);
    bool supportsCompute() const;
    bool sampleClock(std::uint64_t &frequency, std::uint64_t &ticks, std::uint64_t &qpc) const;
    DeviceReply dispatch(const DeviceRequest &request, std::vector<std::byte> payload, std::vector<std::uint8_t> &output);

    struct State;
private:
    explicit VulkanDeviceService(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

}
