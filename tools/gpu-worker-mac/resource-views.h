#pragma once

#import <Metal/Metal.h>
#include "../transport/device-protocol.h"
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace asb {
struct BufferResource;
class NativeMemoryCharge;

struct TextureViewBacking {
    ~TextureViewBacking() { [base release]; [baseBuffer release]; [ordinary release]; }
    id<MTLTexture> base = nil, ordinary = nil;
    id<MTLBuffer> baseBuffer = nil;
    std::uint64_t bufferOffset = 0, bufferBytes = 0;
    std::shared_ptr<void> bufferSlice;
    std::shared_ptr<NativeMemoryCharge> bufferMemory;
    std::uint32_t baseFormat = 0, ordinaryFormat = 0;
    std::uint32_t mip = 0, slice = 0, volumeDepth = 0, mipCount = 1, sliceCount = 1;
    bool packed4444 = false;
    std::uint64_t resource = 0;
    MultisampleViewLayout multisample;
    std::shared_ptr<NativeMemoryCharge> memory;
};

// View records can be copied without another RPC. Retain the Metal view
// in the resource's cache until the corresponding resource is destroyed.
struct NativeView {
    ~NativeView() { [texture release]; }
    NativeView() = default;
    NativeView(const NativeView &) = delete;
    NativeView &operator=(const NativeView &) = delete;
    ViewDescription description{};
    std::uint64_t identity = 0;
    std::uint64_t record[3]{};
    id<MTLTexture> texture = nil;
    NSUInteger depthPlane = 0, renderLayers = 1;
    std::shared_ptr<TextureViewBacking> backing;
};
using ViewKey = std::array<std::byte, sizeof(ViewDescription)>;
class ViewTable {
public:
    struct Index {
        std::unordered_map<std::uint64_t, const NativeView *> identities;
        std::unordered_map<std::uint64_t, std::vector<const NativeView *>> shaderRecords;
        std::unordered_set<std::uint64_t> shaderResources;
        bool packedBorderViews=false;
    };
    const NativeView *find(const ViewKey &) const;
    const NativeView *insert(const ViewKey &, std::shared_ptr<NativeView>);
    void eraseResource(std::uint64_t);
    void clear() noexcept { state_.reset(); }
    const Index &index() const;
    const NativeView *findClear(std::uint64_t resource, const std::uint64_t (&record)[3]) const;
private:
    struct State {
        std::map<ViewKey, std::shared_ptr<NativeView>> entries;
        mutable std::mutex lookupMutex;
        mutable std::unique_ptr<Index> lookup;
        mutable std::unique_ptr<std::map<std::array<std::uint64_t, 4>, const NativeView *>> clearRecords;
    };
    State &write();
    std::shared_ptr<State> state_;
};

std::uint32_t bufferViewLogicalStride(const ViewDescription &);
bool makeBufferView(const BufferResource &resource, const BufferResource *counter,
                    NativeView &view);
bool makePooledBufferView(const BufferResource &,const ViewDescription &,id<MTLTextureViewPool>,NSUInteger index,
    std::uint64_t (&record)[3]);
bool makeTextureView(id<MTLTexture> texture, NativeView &view,bool packed4444=false);
} // namespace asb
