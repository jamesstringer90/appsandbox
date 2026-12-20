#include "vulkan-device.h"
#include "../transport/hdv-gpu.h"
#include "../../src/backend_win/gpu_hdv.h"
#include <algorithm>
#include <array>

TRACELOGGING_DEFINE_PROVIDER(vulkanDiagnostics, "AppSandbox.GpuPv.Vulkan",
    (0x5ef4ec89, 0xee1e, 0x401c, 0xbc, 0xf2, 0xa5, 0x37, 0x92, 0x71, 0x04, 0x2e));

namespace asb {
namespace {

constexpr std::size_t blockBytes = 65536;

class HdvWorker {
    struct Client {
        std::uint32_t pid, key;
        std::uint64_t device;
        std::unique_ptr<VulkanDeviceService> service;
        bool failed = false, nativeHeaps = false, nativeTextures = false;
        std::uint64_t displaySession = 0;
        UINT displayIssued = 0;
        std::shared_ptr<NativeMemoryAccount> account;
    };

    LUID adapter_;
    std::shared_ptr<void> pool_;
    std::size_t bytes_;
    std::byte *base_;
    AsbHdvGpuControl *control_;
    AsbSurfacePoolHeader header_{};
    AsbSurfacePoolEntry *entries_ = nullptr;
    AsbGpuProcessSlot *processes_ = nullptr;
    std::uint32_t dataOffset_ = 0, lastKey_ = 0;
    std::vector<std::uint64_t> owners_;
    std::vector<bool> used_;
    std::shared_ptr<AsbGpuBudgetPage> budget_;
    NativeMemoryAccounts accounts_;
    NativeMemoryLeases charges_;
    struct AllocationAccess {
        AsbStandardSurface surface{};
        std::unordered_map<std::uint32_t, std::array<UINT, 2>> refs;
    };
    std::unordered_map<std::uint64_t, AllocationAccess> access_, nativeAccess_;
    PoolNotify notify_;
    std::unique_ptr<VulkanDeviceService> adapterService_;
    static constexpr DWORD clockInterval = 25;
    std::uint64_t qpcFrequency_ = 0, lastClock_ = 0;
    std::unordered_map<std::uint64_t, Client> clients_;
    DisplayGpuPacket nativeCaps_{};
    std::array<std::uint64_t, DISPLAY_GPU_SLOTS> offers_{};
    VulkanDeviceService *viewer_ = nullptr;
    std::uint64_t session_ = 0;
    std::uint32_t displayProcess_ = 0;
    std::uint64_t displayClient_ = 0, displayChannel_ = 0;
    HRESULT displayStatus_ = S_FALSE;
    bool displayPublished_ = false;

    void cancelOffers()
    {
        if (viewer_ && displayStatus_ == S_OK) viewer_->bindDisplayTargets(nullptr);
        if (SUCCEEDED(displayStatus_)) displayStatus_ = E_ABORT;
        displayChannel_ = 0;
        offers_ = {};
    }

    void resetDisplay()
    {
        if (viewer_) {
            AsbGpuDisplayReply reply{};
            viewer_->display({}, reply);
        }
        viewer_ = nullptr;
        session_ = 0;
        displayProcess_ = 0;
        displayClient_ = displayChannel_ = 0;
        InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&control_->displaySession), 0);
        InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&control_->displayClient), 0);
        displayStatus_ = S_FALSE;
        displayPublished_ = false;
        nativeCaps_ = {};
        offers_ = {};
    }

    void detachViewer(VulkanDeviceService *service)
    {
        if (service && service == viewer_) resetDisplay();
    }

    HRESULT display(const DisplayGpuPacket &packet, AsbGpuDisplayReply &reply)
    {
        if (!packet.session) return E_INVALIDARG;
        if (!packet.process_id && !packet.type) {
            if (packet.session == session_) resetDisplay();
            return S_OK;
        }
        if (packet.magic != DISPLAY_GPU_MAGIC || packet.version != DISPLAY_GPU_VERSION || packet.status)
            return E_INVALIDARG;
        if (packet.type == DISPLAY_GPU_QUERY) {
            if (!viewer_ || !displayProcess_ || packet.session != session_ || packet.process_id != nativeCaps_.process_id ||
                packet.slot > DISPLAY_GPU_SLOTS || packet.reserved)
                return E_INVALIDARG;
            const auto channel = clients_.find(displayChannel_);
            if (packet.slot == DISPLAY_GPU_SLOTS) {
                if (packet.handle) {
                    if (channel == clients_.end() || !channel->second.displayIssued ||
                        offers_[channel->second.displayIssued - 1] != packet.handle) return E_INVALIDARG;
                    --channel->second.displayIssued;
                }
                cancelOffers();
                return S_OK;
            }
            if (displayStatus_ != S_OK) return displayStatus_;
            if (channel == clients_.end() || channel->second.displaySession != session_ ||
                packet.handle || channel->second.displayIssued != packet.slot) return E_INVALIDARG;
            if (!displayPublished_) return S_FALSE;
            reply.guest_handles[packet.slot] = offers_[packet.slot];
            ++channel->second.displayIssued;
            return S_OK;
        }
        if (packet.type != DISPLAY_GPU_CAPS || !packet.process_id) return E_INVALIDARG;
        resetDisplay();
        auto candidate = clients_.end(), match = clients_.end();
        bool multiple = false;
        for (auto it = clients_.begin(); it != clients_.end(); ++it) {
            const auto &client = it->second;
            if (client.pid != packet.process_id || !client.service || client.failed || !client.service->hasQueue()) continue;
            if (candidate != clients_.end()) {
                if (candidate->second.key != client.key) return E_INVALIDARG;
                multiple = true;
            }
            candidate = it;
            if (!client.service->hasDisplaySource(packet)) continue;
            if (match != clients_.end()) return E_INVALIDARG;
            match = it;
        }
        if (candidate == clients_.end()) return DXGI_ERROR_UNSUPPORTED;
        if (multiple && match == clients_.end()) return E_INVALIDARG;
        if (multiple) candidate = match;
        auto *source = candidate->second.service.get();
        const auto hr = source->display(packet, reply);
        if (SUCCEEDED(hr)) {
            displayProcess_ = candidate->second.key;
            displayClient_ = candidate->first;
            nativeCaps_ = packet;
            viewer_ = source;
            session_ = packet.session;
            InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&control_->displayClient), displayClient_);
            InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&control_->displaySession), session_);
        }
        return hr;
    }

    bool owned(std::uint64_t client, std::uint32_t slot, std::uint64_t key) const
    {
        return key && slot < owners_.size() && owners_[slot] == client &&
            entries_[slot].surface.resource_key == key &&
            !(loadPoolWord(entries_[slot].native_lease) & ASB_SURFACE_LEASE_CLOSED);
    }

    bool reclaim(std::uint32_t slot, std::uint64_t key)
    {
        if (slot >= owners_.size() || !owners_[slot])
            return false;
        auto &entry = entries_[slot];
        if (entry.surface.resource_key != key ||
            loadPoolWord(entry.native_lease) != ((key << 32) | ASB_SURFACE_LEASE_CLOSED))
            return false;
        const auto first = (entry.offset - dataOffset_) / blockBytes;
        std::fill_n(used_.begin() + first, entry.surface.bytes / blockBytes, false);
        entry = {};
        owners_[slot] = 0;
        charges_[slot].reset();
        return true;
    }

    void closeSurface(std::uint32_t slot)
    {
        auto &entry = entries_[slot];
        if (entry.surface.flags & ASB_SURFACE_RESERVED)
            entry.native_lease = entry.surface.resource_key << 32;
        const auto prior = InterlockedOr64(reinterpret_cast<volatile LONG64 *>(&entry.native_lease),
                                           ASB_SURFACE_LEASE_CLOSED);
        if (!(prior & ASB_SURFACE_LEASE_COUNT))
            reclaim(slot, entry.surface.resource_key);
    }

    HRESULT reserve(std::uint64_t client, AsbStandardSurface &surface)
    {
        if (surface.magic != ASB_STANDARD_SURFACE_MAGIC || surface.version != ASB_STANDARD_SURFACE_VERSION ||
            !surface.bytes ||
            surface.bytes % blockBytes || surface.epoch || surface.slot || surface.resource_key)
            return E_INVALIDARG;
        if (surface.kind == ASB_SURFACE_KIND_BUFFER) {
            if (surface.width || surface.height || surface.format || surface.row_pitch ||
                (surface.flags & ~ASB_SURFACE_CPU_WRITE_COMBINE))
                return E_INVALIDARG;
        } else if (surface.kind != 1 || !asb_valid_surface_layout(&surface) ||
                   (surface.flags & ~(ASB_SURFACE_SIMULTANEOUS_ACCESS | ASB_SURFACE_UNORDERED_ACCESS)) ||
                   surface.flags == ASB_SURFACE_UNORDERED_ACCESS) {
            return E_INVALIDARG;
        }
        const auto free = std::find(owners_.begin(), owners_.end(), 0);
        if (free == owners_.end() || lastKey_ == UINT32_MAX || surface.bytes > bytes_ - dataOffset_)
            return E_OUTOFMEMORY;
        const auto count = surface.bytes / blockBytes;
        std::size_t run = 0;
        for (std::size_t i = 0; i < used_.size(); ++i) {
            run = used_[i] ? 0 : run + 1;
            if (run != count)
                continue;
            const auto first = i + 1 - count;
            if (surface.kind == ASB_SURFACE_KIND_BUFFER) {
                if (!reserveNativeMemory(clients_.at(client).account, surface.bytes, charges_[free - owners_.begin()]))
                    return E_OUTOFMEMORY;
            }
            std::fill_n(used_.begin() + first, count, true);
            *free = client;
            surface.slot = static_cast<std::uint32_t>(free - owners_.begin());
            surface.resource_key = ++lastKey_;
            surface.epoch = header_.epoch;
            surface.flags |= ASB_SURFACE_RESERVED;
            auto &entry = entries_[surface.slot];
            entry.offset = dataOffset_ + first * blockBytes;
            std::memset(base_ + entry.offset, 0, surface.bytes);
            entry.surface = surface;
            return S_OK;
        }
        return E_OUTOFMEMORY;
    }

    HRESULT bind(const AsbHdvGpuRequest &request, AsbGpuControlMessage &reply)
    {
        const auto &message = request.message.control;
        if (message.epoch || message.sequence || message.object ||
            (message.value & ~std::uint64_t(ASB_HDV_GPU_NATIVE_HEAP | ASB_HDV_GPU_NATIVE_TEXTURE)) ||
            ((message.value & ASB_HDV_GPU_NATIVE_TEXTURE) && !(message.value & ASB_HDV_GPU_NATIVE_HEAP)))
            return E_INVALIDARG;
        const auto found = clients_.find(message.client);
        if (found == clients_.end()) {
            if (clients_.size() >= ASB_GPU_RPC_MAX_CLIENTS)
                return E_OUTOFMEMORY;
            AsbGpuProcessSlot *available = nullptr;
            for (std::size_t i = 0; i < ASB_PROCESS_POOL_SLOTS; ++i) {
                auto &slot = processes_[i];
                if (slot.key == request.process_key) {
                    if (slot.process_id != request.process_id)
                        return E_ACCESSDENIED;
                    available = &slot;
                    break;
                }
                if (!slot.key && !available)
                    available = &slot;
            }
            if (!available)
                return E_OUTOFMEMORY;
            Client client{request.process_id, request.process_key, request.device, {}, false,
                          (message.value & ASB_HDV_GPU_NATIVE_HEAP) != 0, (message.value & ASB_HDV_GPU_NATIVE_TEXTURE) != 0};
            client.account = accounts_.acquire(client.key, budget_,
                (header_.features & ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET) != 0);
            clients_.emplace(message.client, std::move(client));
            if (!available->key) {
                available->process_id = request.process_id;
                InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&available->key), request.process_key);
            }
        } else if (found->second.pid != request.process_id || found->second.key != request.process_key ||
                   found->second.device != request.device) {
            return E_ACCESSDENIED;
        }
        reply.epoch = header_.epoch;
        reply.object = ASB_GPU_RPC_MAGIC;
        reply.value = ASB_GPU_RPC_REQUIRED_FEATURES;
        return S_OK;
    }

    HRESULT displayPool(Client &client, const DeviceRequest &request, DeviceReply &reply)
    {
        const auto &args = request.args;
        if (args[0] && args[0] == client.displaySession && args[1] == S_FALSE && args[2] == ASB_HDV_GPU_DISPLAY_RELEASE) {
            if (request.client == displayChannel_ && session_ == args[0]) cancelOffers();
            reply.values[0] = client.displaySession;
            reply.values[1] = client.displayIssued;
            return S_OK;
        }
        if (!viewer_ || client.key != displayProcess_) return S_FALSE;
        if (!args[0]) {
            if (args[1] != displayClient_ || displayChannel_ || client.displaySession || displayStatus_ != S_FALSE)
                return S_FALSE;
            displayChannel_ = request.client;
            client.displaySession = session_;
            displayPublished_ = !(args[2] & ASB_HDV_GPU_DISPLAY_RELEASE);
            reply.values[0] = session_;
            reply.values[1] = nativeCaps_.width;
            reply.values[2] = nativeCaps_.height;
            reply.values[3] = nativeCaps_.format;
            reply.values[4] = ASB_HDV_GPU_DISPLAY_RELEASE;
            return S_OK;
        }
        if (request.client != displayChannel_ || args[0] != session_) return S_FALSE;
        if (args[1] == S_FALSE) {
            if (displayStatus_ != S_OK) return S_FALSE;
            displayPublished_ = true;
            return S_OK;
        }
        if (displayStatus_ != S_FALSE) return S_FALSE;
        if (args[1]) {
            displayStatus_ = FAILED(static_cast<HRESULT>(args[1])) ? static_cast<HRESULT>(args[1]) : E_INVALIDARG;
            return S_FALSE;
        }
        const auto handles = args + 2;
        const auto keys = handles + DISPLAY_GPU_SLOTS;
        for (UINT i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
            const auto entry = access_.find(keys[i]);
            if (entry == access_.end() || !entry->second.refs.count(client.key) || !handles[i] || handles[i] == UINT64_MAX ||
                std::find(handles, handles + i, handles[i]) != handles + i ||
                std::find(keys, keys + i, keys[i]) != keys + i)
                return displayStatus_ = E_ACCESSDENIED;
            const auto owner = clients_.find(owners_[entry->second.surface.slot]);
            if (owner == clients_.end() || owner->second.key != client.key) return displayStatus_ = E_ACCESSDENIED;
        }
        displayStatus_ = viewer_->bindDisplayTargets(keys);
        if (SUCCEEDED(displayStatus_)) std::copy_n(handles, DISPLAY_GPU_SLOTS, offers_.begin());
        return displayStatus_;
    }

    DeviceReply dispatch(Client &client, const DeviceRequest &request, std::vector<std::byte> input,
        std::vector<std::uint8_t> &output)
    {
        DeviceReply reply{};
        if (request.opcode == ASB_D3D_RELEASE_CLIENT) {
            if (!input.empty())
                reply.status = static_cast<std::uint32_t>(E_INVALIDARG);
            else {
                detachViewer(client.service.get());
                client.service.reset();
            }
            return reply;
        }
        if (client.failed) {
            reply.status = ASB_GPU_CONTROL_DEVICE_REMOVED;
            return reply;
        }
        if (request.opcode == ASB_HDV_GPU_DISPLAY) {
            reply.status = input.empty() ? displayPool(client, request, reply) : E_INVALIDARG;
            return reply;
        }
        if (!client.service) {
            if (request.opcode != static_cast<std::uint32_t>(DeviceOperation::CreateDevice) ||
                request.args[0] != client.pid || !input.empty()) {
                reply.status = static_cast<std::uint32_t>(E_ACCESSDENIED);
                return reply;
            }
            client.service = adapterService_->createClient(client.account);
        }
        if (request.opcode == ASB_D3D_OPEN_PRIMARY_SURFACE) {
            AsbStandardSurface surface{};
            if (input.size() < sizeof(surface)) {
                reply.status = static_cast<std::uint32_t>(E_INVALIDARG);
                return reply;
            }
            std::memcpy(&surface, input.data(), sizeof(surface));
            const auto access = access_.find(surface.resource_key);
            if (surface.slot >= owners_.size() || access == access_.end() || !access->second.refs.count(client.key) ||
                std::memcmp(&surface, &entries_[surface.slot].surface, sizeof(surface))) {
                reply.status = static_cast<std::uint32_t>(E_ACCESSDENIED);
                return reply;
            }
            TextureDescription description{};
            const bool extended = input.size() > sizeof(surface);
            if (extended && (!(surface.flags & ASB_SURFACE_UNORDERED_ACCESS) ||
                !owned(request.client, surface.slot, surface.resource_key) ||
                !decodeTextureDescription(input.data() + sizeof(surface), input.size() - sizeof(surface), description))) {
                reply.status = static_cast<std::uint32_t>(E_INVALIDARG);
                return reply;
            }
            return client.service->openSurface(request, surface, !access->second.refs.at(client.key)[0],
                                                extended ? &description : nullptr);
        }
        if (request.opcode == ASB_D3D_OPEN_SHARED_BUFFER) {
            AsbStandardSurface surface{};
            if (!decodeSharedBuffer(request, input, surface) ||
                !owned(request.client, surface.slot, surface.resource_key)) {
                reply.status = static_cast<std::uint32_t>(E_ACCESSDENIED);
                return reply;
            }
        }
        reply = client.service->dispatch(request, std::move(input), output);
        if (!reply.status && request.opcode == static_cast<std::uint32_t>(DeviceOperation::ExecuteRecordings) &&
            (control_->capabilities & ASB_HDV_GPU_CLOCK))
            sampleClock();
        if (!reply.status && request.opcode == static_cast<std::uint32_t>(DeviceOperation::CreateDevice)) {
            applyPoolFeatures(reply, header_, client.nativeHeaps);
            if (!client.nativeTextures) reply.values[5] &= ~ExtendedTransportFeatureNativeTexture;
            reply.values[5] = hdvWireFeatures(reply.values[5]);
        }
        return reply;
    }

    HRESULT call(Client &client, const AsbGpuControlMessage &message, AsbGpuControlMessage &receipt, UINT slot, HANDLE interrupt)
    {
        if (!message.sequence || !owned(message.client, static_cast<std::uint32_t>(message.object), message.object >> 32) ||
            processIdentity(base_, header_.process_offset, client.pid, client.key) != client.key)
            return E_ACCESSDENIED;
        PoolPin pin(pool_, notify_, header_.epoch);
        auto *address = pin.acquireFrame(bytes_, message);
        if (!address)
            return E_INVALIDARG;
        const bool timing = TraceLoggingProviderEnabled(vulkanDiagnostics, 5, 2) != FALSE;
        LARGE_INTEGER start{};
        if (timing) QueryPerformanceCounter(&start);
        AsbGpuRpcFrame frame{};
        asb_gpu_read(&frame, address, sizeof(frame));
        DeviceRequest request{};
        if (!asb_gpu_rpc_decode_request(&message, &frame, &request))
            return E_INVALIDARG;
        const bool execute = request.opcode == static_cast<std::uint32_t>(DeviceOperation::ExecuteRecordings);
        if (!execute && message.type == ASB_HDV_GPU_EXECUTE) return E_INVALIDARG;
        if (execute) request.args[3] = message.type == ASB_HDV_GPU_EXECUTE ? ExecuteAsync : 0;
        receipt.value = 0;
        if (frame.completed != frame.sequence) {
            DeviceReply reply{};
            try {
                std::vector<std::byte> input(frame.input_bytes);
                if (!input.empty())
                    asb_gpu_read(input.data(), address + ASB_GPU_RPC_DATA_OFFSET, input.size());
                std::vector<std::uint8_t> output;
                reply = dispatch(client, request, std::move(input), output);
                if (execute && !reply.status && reply.values[1] == ExecuteAsync) {
                    reply.values[1] = 0;
                    auto &status = control_->queueStatus[slot];
                    if (client.service->notifyCompletion(request.args[0], status, interrupt))
                        receipt.value = ASB_HDV_GPU_QUEUE_PENDING;
                    else
                        reply.status = ASB_GPU_CONTROL_DEVICE_REMOVED;
                }
                if (!reply.status && !output.empty()) {
                    if (output.size() > frame.output_capacity) {
                        reply.status = static_cast<std::uint32_t>(HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
                    } else {
                        asb_gpu_write(address + ASB_GPU_RPC_DATA_OFFSET, output.data(), output.size());
                        reply.dataBytes = static_cast<std::uint32_t>(output.size());
                    }
                }
            } catch (const std::bad_alloc &) {
                reply.status = static_cast<std::uint32_t>(E_OUTOFMEMORY);
            }
            if (reply.status == ASB_GPU_CONTROL_DEVICE_REMOVED && !client.failed) {
                client.failed = true;
                detachViewer(client.service.get());
            }
            asb_gpu_rpc_publish_reply(address, message.sequence, &reply);
            if (timing) {
                LARGE_INTEGER end;
                QueryPerformanceCounter(&end);
                TraceLoggingWrite(vulkanDiagnostics, "RpcTiming", TraceLoggingLevel(5), TraceLoggingKeyword(2),
                    TraceLoggingUInt32(client.pid, "GuestPid"), TraceLoggingUInt64(message.client, "Client"),
                    TraceLoggingUInt64(message.sequence, "Sequence"), TraceLoggingUInt32(request.opcode, "Opcode"),
                    TraceLoggingUInt64(start.QuadPart, "StartQpc"), TraceLoggingUInt64(end.QuadPart - start.QuadPart, "ElapsedQpc"),
                    TraceLoggingBool(receipt.value == ASB_HDV_GPU_QUEUE_PENDING, "Deferred"),
                    TraceLoggingHexUInt32(reply.status, "Status"));
            }
        }
        return S_OK;
    }

    void unbind(std::uint64_t client)
    {
        if (client == displayChannel_) cancelOffers();
        detachViewer(clients_.at(client).service.get());
        clients_.erase(client);
        for (std::uint32_t i = 0; i < owners_.size(); ++i)
            if (owners_[i] == client && !access_.count(entries_[i].surface.resource_key))
                closeSurface(i);
    }

    void publish(AsbStandardSurface &surface)
    {
        auto &entry = entries_[surface.slot];
        surface.flags &= ~ASB_SURFACE_RESERVED;
        entry.surface = surface;
        InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&entry.native_lease), surface.resource_key << 32);
    }

    HRESULT allocation(const AsbHdvGpuRequest &request, AsbStandardSurface &surface)
    {
        const auto &message = request.message.control;
        const bool texture = surface.kind == ASB_SURFACE_KIND_NATIVE_TEXTURE;
        const bool native = texture || surface.kind == ASB_SURFACE_KIND_NATIVE_HEAP;
        if (message.epoch != header_.epoch || message.sequence || message.object || message.value > 1 ||
            (!native && (surface.kind != 1 || surface.slot >= owners_.size() ||
             std::memcmp(&surface, &entries_[surface.slot].surface, sizeof(surface)))))
            return E_INVALIDARG;
        auto &allocations = native ? nativeAccess_ : access_;
        const auto key = surface.resource_key;
        if (message.type == ASB_HDV_GPU_PUBLISH_SURFACE) {
            if (!native) {
                const auto owner = clients_.find(owners_[surface.slot]);
                if (!(surface.flags & ASB_SURFACE_RESERVED) || owner == clients_.end() ||
                    owner->second.key != request.process_key || owner->second.pid != request.process_id)
                    return E_ACCESSDENIED;
            }
            auto inserted = allocations.try_emplace(key);
            if (!inserted.second) return E_INVALIDARG;
            const auto reservation = surface;
            HRESULT hr = E_ACCESSDENIED;
            try {
                if (native) {
                    for (const auto &[id, client] : clients_) {
                        if (!client.nativeHeaps || (texture && !client.nativeTextures) ||
                            !client.service || client.key != request.process_key ||
                            client.pid != request.process_id) continue;
                        hr = client.service->shareAllocation(surface, false);
                        if (hr != E_ACCESSDENIED) break;
                    }
                } else {
                    publish(surface);
                    hr = adapterService_->publishSurface(surface, clients_.at(owners_[surface.slot]).account);
                }
            } catch (const std::bad_alloc &) {
                hr = E_OUTOFMEMORY;
            }
            if (FAILED(hr)) {
                if (!native) entries_[surface.slot].surface = surface = reservation;
                allocations.erase(inserted.first);
            } else inserted.first->second.surface = surface;
            return hr;
        }
        const auto access = allocations.find(key);
        if (access == allocations.end() || std::memcmp(&surface, &access->second.surface, sizeof(surface)))
            return E_ACCESSDENIED;
        auto &refs = access->second.refs;
        if (message.type == ASB_GPU_CONTROL_SURFACE_CLOSED) {
            allocations.erase(access);
            adapterService_->closeSurface(surface);
            if (!native) closeSurface(surface.slot);
            return S_OK;
        }
        if (!request.process_key || !request.process_id) return E_INVALIDARG;
        if (message.type == ASB_HDV_GPU_OPEN_SURFACE) {
            auto &count = refs[request.process_key][message.value];
            if (count == UINT_MAX) return E_OUTOFMEMORY;
            ++count;
            return S_OK;
        }
        if (message.type == ASB_HDV_GPU_DROP_SURFACE) {
            const auto ref = refs.find(request.process_key);
            if (ref == refs.end() || !ref->second[message.value]) return E_ACCESSDENIED;
            --ref->second[message.value];
            if (!ref->second[0] && !ref->second[1]) refs.erase(ref);
            return S_OK;
        }
        return E_INVALIDARG;
    }

    HRESULT sampleClock(AsbGpuControlMessage *reply = nullptr)
    {
        lastClock_ = GetTickCount64();
        AsbGpuControlMessage sample{ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION,
                                    ASB_GPU_CONTROL_CLOCK_SAMPLE, header_.epoch, 0, reply ? reply->sequence : 0};
        if (reply) *reply = sample;
        std::uint64_t frequency = 0, ticks = 0, qpc = 0;
        constexpr std::uint64_t ns = 1000000000;
        if (!qpcFrequency_ || !adapterService_->sampleClock(frequency, ticks, qpc) ||
            !frequency || !qpc || qpc / qpcFrequency_ >= UINT64_MAX / ns)
            return DXGI_ERROR_UNSUPPORTED;
        sample.client = frequency;
        sample.object = ticks;
        sample.value = qpc / qpcFrequency_ * ns + qpc % qpcFrequency_ * ns / qpcFrequency_;
        if (reply) *reply = sample;
        auto *version = reinterpret_cast<volatile LONG *>(&control_->clock_version);
        InterlockedIncrement(version);
        control_->clock = sample;
        InterlockedIncrement(version);
        return S_OK;
    }

    HRESULT handle(const AsbHdvGpuRequest &request, AsbGpuSurfaceAdmission &reply, UINT requestSlot, HANDLE interrupt)
    {
        const auto &message = request.message.control;
        if (message.type == ASB_GPU_CONTROL_QUERY_MEMORY) reply.control.type = ASB_GPU_CONTROL_MEMORY_INFO;
        if (message.magic != ASB_GPU_CONTROL_MAGIC || message.version != ASB_GPU_CONTROL_VERSION ||
            message.status || message.reserved)
            return E_INVALIDARG;
        if (message.type == ASB_GPU_CONTROL_QUERY_CLOCK) {
            if (request.device || request.process_id || request.process_key || message.client ||
                message.epoch != header_.epoch || !message.sequence || message.object || message.value)
                return E_INVALIDARG;
            return sampleClock(&reply.control);
        }
        if (!message.client && !request.device && message.type != ASB_GPU_CONTROL_PROCESS_EXIT)
            return allocation(request, reply.surface);
        if (!request.process_id || !request.process_key)
            return E_INVALIDARG;
        if (message.type == ASB_GPU_CONTROL_PROCESS_EXIT) {
            if (message.epoch != header_.epoch || message.client || request.device)
                return E_INVALIDARG;
            for (std::size_t i = 0; i < ASB_PROCESS_POOL_SLOTS; ++i) {
                auto &slot = processes_[i];
                if (slot.key != request.process_key || slot.process_id != request.process_id)
                    continue;
                InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&slot.key), 0);
                slot.process_id = 0;
                for (auto it = clients_.begin(); it != clients_.end();) {
                    const auto current = it++;
                    if (current->second.key == request.process_key)
                        unbind(current->first);
                }
                break;
            }
            return S_OK;
        }
        if (!message.client || !request.device)
            return E_INVALIDARG;
        if (message.type == ASB_GPU_CONTROL_RPC_INFO)
            return bind(request, reply.control);
        auto found = clients_.find(message.client);
        if (message.epoch != header_.epoch || found == clients_.end() || found->second.key != request.process_key ||
            found->second.pid != request.process_id || found->second.device != request.device)
            return E_ACCESSDENIED;
        if (message.type == ASB_GPU_CONTROL_RPC_CALL || message.type == ASB_HDV_GPU_EXECUTE)
            return call(found->second, message, reply.control, requestSlot, interrupt);
        if (message.type == ASB_GPU_CONTROL_QUERY_MEMORY) {
            const auto &client = found->second;
            if (!message.sequence || message.object != client.pid || message.value > 1)
                return E_INVALIDARG;
            if (processIdentity(base_, header_.process_offset, client.pid, client.key) != client.key)
                return E_ACCESSDENIED;
            reply.control.object = message.value ? 0 : budget_->capacity;
            reply.control.value = message.value ? client.account->sharedUsed() : client.account->residentUsed();
            return S_OK;
        }
        if (message.sequence || message.object || message.value)
            return E_INVALIDARG;
        if (message.type == ASB_GPU_CONTROL_CLIENT_EXIT) {
            unbind(message.client);
            return S_OK;
        }
        auto &surface = reply.surface;
        if (message.type == ASB_GPU_CONTROL_RESERVE_SURFACE)
            return reserve(message.client, surface);
        if (surface.kind == ASB_SURFACE_KIND_NATIVE_HEAP || surface.kind == ASB_SURFACE_KIND_NATIVE_TEXTURE) {
            const auto &client = found->second;
            if (!client.service || !client.nativeHeaps ||
                (surface.kind == ASB_SURFACE_KIND_NATIVE_TEXTURE && !client.nativeTextures)) return E_ACCESSDENIED;
            if (message.type == ASB_GPU_CONTROL_CANCEL_SURFACE) return client.service->shareAllocation(surface, true);
            if (message.type != ASB_GPU_CONTROL_NATIVE_SHARE_OPEN) return E_INVALIDARG;
            const auto allocation = nativeAccess_.find(surface.resource_key);
            if (allocation == nativeAccess_.end() || std::memcmp(&surface, &allocation->second.surface, sizeof(surface)))
                return E_ACCESSDENIED;
            const auto &refs = allocation->second.refs;
            const auto access = refs.find(client.key);
            if (access == refs.end()) return E_ACCESSDENIED;
            return client.service->importAllocation(surface, !access->second[0], reply.control.object);
        }
        if (!owned(message.client, surface.slot, surface.resource_key))
            return E_ACCESSDENIED;
        auto &entry = entries_[surface.slot];
        if (std::memcmp(&surface, &entry.surface, sizeof(surface)))
            return E_INVALIDARG;
        if (message.type == ASB_HDV_GPU_PUBLISH_SURFACE && (surface.flags & ASB_SURFACE_RESERVED)) {
            if (surface.kind != ASB_SURFACE_KIND_BUFFER) return E_INVALIDARG;
            publish(surface);
            return S_OK;
        }
        if (message.type == ASB_GPU_CONTROL_CANCEL_SURFACE && (surface.flags & ASB_SURFACE_RESERVED)) {
            closeSurface(surface.slot);
            return S_OK;
        }
        if (message.type == ASB_GPU_CONTROL_SURFACE_CLOSED && surface.kind == ASB_SURFACE_KIND_BUFFER &&
            !(surface.flags & ASB_SURFACE_RESERVED)) {
            closeSurface(surface.slot);
            return S_OK;
        }
        return E_INVALIDARG;
    }

public:
    ~HdvWorker()
    {
        resetDisplay();
        TraceLoggingUnregister(vulkanDiagnostics);
    }

    HdvWorker(LUID adapter, std::shared_ptr<void> pool, std::size_t bytes)
        : adapter_(adapter), pool_(std::move(pool)), bytes_(bytes), base_(static_cast<std::byte *>(pool_.get())),
          control_(reinterpret_cast<AsbHdvGpuControl *>(base_ + bytes_))
    {
        TraceLoggingRegister(vulkanDiagnostics);
    }

    HRESULT initialize(UINT64 &localBytes)
    {
        if (!readPoolHeader(base_, bytes_, header_, &dataOffset_))
            return E_INVALIDARG;
        entries_ = reinterpret_cast<AsbSurfacePoolEntry *>(base_ + sizeof(header_));
        processes_ = reinterpret_cast<AsbGpuProcessSlot *>(base_ + header_.process_offset);
        owners_.resize(header_.slots);
        used_.resize((bytes_ - dataOffset_) / blockBytes);
        notify_ = [this](const AsbGpuControlMessage &message) {
            return message.type == ASB_GPU_CONTROL_SURFACE_RETIRED && message.epoch == header_.epoch &&
                message.client && message.client <= owners_.size() &&
                reclaim(static_cast<std::uint32_t>(message.client - 1), message.sequence);
        };
        DeviceReply result{};
        auto &page = control_->budget;
        if (!validPoolBudget(header_, dataOffset_, page) ||
            page.committed || page.shared_committed || (page.capacity | page.shared_capacity) % blockBytes)
            return E_INVALIDARG;
        budget_ = std::make_shared<AsbGpuBudgetPage>(page);
        budget_->shared_capacity = std::min(budget_->shared_capacity, header_.bytes);
        charges_.resize(header_.slots);
        adapterService_ = VulkanDeviceService::create(adapter_, pool_, bytes_, notify_, *budget_, localBytes, result);
        if (!adapterService_)
            return static_cast<HRESULT>(result.status);
        page.shared_capacity = std::min(asb_gpu_shared_memory_budget(page.shared_capacity), budget_->shared_capacity);
        adapter_ = adapterService_->adapter();
        std::memcpy(&control_->adapter_luid, &adapter_, sizeof(adapter_));
        control_->epoch = header_.epoch;
        control_->capabilities |= ASB_HDV_GPU_NATIVE_HEAP | ASB_HDV_GPU_DISPLAY_NOTIFY | ASB_HDV_GPU_QUEUE_NOTIFY;
        if (header_.features & ASB_SURFACE_POOL_FEATURE_NATIVE_TEXTURE)
            control_->capabilities |= ASB_HDV_GPU_NATIVE_TEXTURE;
        if (adapterService_->supportsCompute())
            control_->capabilities |= ASB_HDV_GPU_COMPUTE;
        LARGE_INTEGER frequency{};
        if (QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0 && frequency.QuadPart <= UINT32_MAX) {
            qpcFrequency_ = static_cast<std::uint64_t>(frequency.QuadPart);
            if (SUCCEEDED(sampleClock()))
                control_->capabilities |= ASB_HDV_GPU_CLOCK;
        }
        control_->version = ASB_HDV_GPU_VERSION;
        return S_OK;
    }

    HRESULT run(HANDLE doorbell, HANDLE interrupt, HANDLE stop, HANDLE parent, HANDLE pipe, HANDLE ready)
    {
        const HANDLE events[] = {stop, parent, doorbell};
        std::uint64_t completed = 0;
        bool waitingForOffers = false;
        for (;;) {
            const bool sampling = !clients_.empty() && (control_->capabilities & ASB_HDV_GPU_CLOCK);
            const auto timeout = sampling ? clockInterval : INFINITE;
            const auto wait = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, timeout);
            if (wait == WAIT_OBJECT_0 || wait == WAIT_OBJECT_0 + 1)
                return S_OK;
            if (wait != WAIT_OBJECT_0 + 2 && wait != WAIT_TIMEOUT)
                return HRESULT_FROM_WIN32(GetLastError());
            DWORD available = 0;
            if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
                return HRESULT_FROM_WIN32(GetLastError());
            if (available) {
                AsbGpuDisplayRequest request{};
                DWORD length = 0;
                if (!ReadFile(pipe, &request, sizeof(request), &length, nullptr) || length != sizeof(request))
                    return E_FAIL;
                const auto &packet = request.packet;
                AsbGpuDisplayReply reply{};
                std::copy_n(request.handles, DISPLAY_GPU_FENCE_SLOTS, reply.handles);
                try {
                    reply.status = display(packet, reply);
                } catch (const std::bad_alloc &) {
                    reply.status = E_OUTOFMEMORY;
                }
                for (auto &handle : reply.handles) {
                    if (handle) CloseHandle(handle);
                    handle = nullptr;
                }
                if (reply.status == S_OK && packet.type == DISPLAY_GPU_CAPS) {
                    waitingForOffers = true;
                    if (!SetEvent(interrupt)) return HRESULT_FROM_WIN32(GetLastError());
                }
                if (!WriteFile(pipe, &reply, sizeof(reply), &length, nullptr) || length != sizeof(reply))
                    return E_FAIL;
            }
            const auto submitted = loadPoolWord(control_->submitted);
            if (submitted < completed || submitted - completed > ASB_GPU_CONTROL_MAX_PENDING)
                return E_INVALIDARG;
            const auto start = completed;
            while (completed < submitted) {
                const auto index = completed % ASB_GPU_CONTROL_MAX_PENDING;
                AsbHdvGpuRequest request{};
                asb_gpu_read(&request, &control_->requests[index], sizeof(request));
                auto reply = request.message;
                reply.control = asb_gpu_rpc_receipt(&request.message.control, 0, 0,
                    request.message.control.type == ASB_GPU_CONTROL_RPC_CALL || request.message.control.type == ASB_HDV_GPU_EXECUTE
                        ? ASB_GPU_RPC_NOT_ACCEPTED : 0);
                try {
                    reply.control.status = handle(request, reply, static_cast<UINT>(index), interrupt);
                } catch (const std::bad_alloc &) {
                    reply.control.status = static_cast<std::uint32_t>(E_OUTOFMEMORY);
                }
                control_->replies[index] = reply;
                InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&control_->completed), ++completed);
            }
            if (completed != start && !SetEvent(interrupt))
                return HRESULT_FROM_WIN32(GetLastError());
            if (waitingForOffers && (!viewer_ || FAILED(displayStatus_) || (displayStatus_ == S_OK && displayPublished_))) {
                waitingForOffers = false;
                if (!SetEvent(ready)) return HRESULT_FROM_WIN32(GetLastError());
            }
            if (sampling && GetTickCount64() - lastClock_ >= clockInterval)
                sampleClock();
        }
    }
};

}
}

extern "C" HRESULT asb_gpu_hdv_worker(LUID adapter, HANDLE aperture, SIZE_T bytes, HANDLE doorbell, HANDLE interrupt,
                                     HANDLE stop, HANDLE ready, HANDLE parent, HANDLE pipe)
{
    if (!bytes || bytes > ASB_GPUPV_MMIO_SIZE || bytes > SIZE_MAX - ASB_HDV_GPU_CONTROL_BYTES ||
        bytes % 65536 || !aperture || !doorbell || !interrupt || !stop || !ready || !parent || !pipe)
        return E_INVALIDARG;
    auto *view = MapViewOfFile(aperture, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, bytes + ASB_HDV_GPU_CONTROL_BYTES);
    if (!view)
        return HRESULT_FROM_WIN32(GetLastError());
    try {
        std::shared_ptr<void> pool(view, UnmapViewOfFile);
        PROCESS_POWER_THROTTLING_STATE qos{PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0};
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &qos, sizeof(qos));
        asb::HdvWorker worker(adapter, pool, bytes);
        auto *control = reinterpret_cast<AsbHdvGpuControl *>(static_cast<std::byte *>(view) + bytes);
        UINT64 localBytes = 0;
        auto status = worker.initialize(localBytes);
        if (SUCCEEDED(status)) {
            DWORD written = 0;
            if (!WriteFile(pipe, &localBytes, sizeof(localBytes), &written, nullptr) || written != sizeof(localBytes))
                status = E_FAIL;
        }
        InterlockedExchange(reinterpret_cast<volatile LONG *>(&control->status), status);
        if (!SetEvent(ready))
            return HRESULT_FROM_WIN32(GetLastError());
        if (SUCCEEDED(status)) {
            status = worker.run(doorbell, interrupt, stop, parent, pipe, ready);
            InterlockedExchange(reinterpret_cast<volatile LONG *>(&control->status), ASB_GPU_CONTROL_DEVICE_REMOVED);
        }
        return status;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}
