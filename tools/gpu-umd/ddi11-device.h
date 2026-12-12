#pragma once

#include "gpupv-transport.h"
#include <algorithm>
#include <winternl.h>
#pragma warning(push)
#pragma warning(disable : 4201)
#include <d3d10umddi.h>
#pragma warning(pop)

namespace asb::ddi11 {

struct ResourceStorage;
struct TilePool;
struct NativeQuery;
struct NativeQuerySegment;
class GraphicsState;

class Device {
public:
    explicit Device(const D3D10DDIARG_CREATEDEVICE &);
    ~Device();
    Device(const Device &) = delete;
    Device &operator=(const Device &) = delete;

    HRESULT initialize();
    HRESULT flush();
    HRESULT wait(bool noWait);
    template<class F> HRESULT submitMappings(F submit)
    {
        const auto status = flush();
        return FAILED(status) ? status : submit(queue_, &submitted_);
    }
    HRESULT completedValue(UINT64 &value);
    UINT64 lastSubmitted() const noexcept { return submitted_; }
    void error(HRESULT status, const char *where = __builtin_FUNCTION(), UINT line = __builtin_LINE()) const;
    HRESULT keep(const std::shared_ptr<ResourceStorage> &);
    HRESULT beginQuery(const std::shared_ptr<NativeQuery> &);
    HRESULT endQuery(const std::shared_ptr<NativeQuery> &);
    HRESULT queryData(const std::shared_ptr<NativeQuery> &, void *, UINT, UINT);
    HRESULT bindPredicate(const std::shared_ptr<NativeQuery> &, BOOL);
    HRESULT discardQuery(const std::shared_ptr<NativeQuery> &);

    GpuPvTransport transport;
    CommandStream commands;
    std::unique_ptr<GraphicsState> graphics;
    D3D10DDI_HRTDEVICE runtime{};
    D3D10DDI_HRTCORELAYER core{};
    const D3DDDI_DEVICECALLBACKS *kernel = nullptr;
    PFND3D10DDI_SETERROR_CB setError = nullptr;
    DXGI_DDI_BASE_CALLBACKS *dxgi = nullptr;
    HANDLE context = nullptr;
    std::recursive_mutex mutex;
private:
    ObjectId queue_ = 0;
    MappedBuffer completion_{};
    UINT64 submitted_ = 0;
    struct KeptResource {
        std::shared_ptr<ResourceStorage> resource;
        UINT64 generation;
    };
    std::vector<KeptResource> resources_;
    std::vector<std::shared_ptr<NativeQuery>> activeQueries_, pendingEvents_;
    std::vector<std::shared_ptr<NativeQuerySegment>> pendingQueries_;
    std::shared_ptr<ResourceStorage> predicate_;
    BOOL predicateValue_ = FALSE;
    HRESULT beginQuerySegment(NativeQuery &, bool);
    HRESULT endQuerySegment(NativeQuery &);
    HRESULT recordPredicate();
};

struct ResourceStorage : std::enable_shared_from_this<ResourceStorage> {
    explicit ResourceStorage(Device &owner) : device(owner) {}
    ~ResourceStorage();
    Device &device;
    TextureDescription description{};
    ObjectId identity = 0, backingHeap = 0;
    ObjectId gpuAddress = 0;
    UINT64 generation = 0, lastUse = 0;
    bool pendingUse = false;
    MappedBuffer mapped{}, streamCounter{};
    LinearTextureLayout linear{};
    AsbStandardSurface surface{};
    D3DKMT_HANDLE allocation = 0;
    D3D10DDI_HRTRESOURCE runtime{};
    UINT usage = 0, mapFlags = 0, bindFlags = 0, miscFlags = 0, structureStride = 0;
    FLOAT minLOD = 0;
    UINT totalTiles = 0, packedMips = 0, packedTiles = 0;
    std::shared_ptr<TilePool> tilePool;
    bool ownsAllocation = false;
    std::vector<UINT> mappedSubresources;
    bool mapActive(UINT subresource=UINT_MAX) const noexcept
    {
        return subresource==UINT_MAX ? !mappedSubresources.empty() :
            std::find(mappedSubresources.begin(),mappedSubresources.end(),subresource)!=mappedSubresources.end();
    }
    HRESULT allocate(const D3D11DDIARG_CREATERESOURCE &, D3D10DDI_HRTRESOURCE);
    HRESULT open(const D3D10DDIARG_OPENRESOURCE &, D3D10DDI_HRTRESOURCE);
    void releaseAllocation();
    HRESULT map(UINT subresource, D3D10_DDI_MAP, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE &);
    HRESULT unmap(UINT subresource);
    HRESULT cpuBytes(UINT64 offset, UINT64 bytes, const void *&) const;
    bool buffer() const noexcept { return description.dimension == D3D12_RESOURCE_DIMENSION_BUFFER; }
private:
    HRESULT allocateSurface(const D3D11DDIARG_CREATERESOURCE &);
    HRESULT initializeData(const D3D11DDIARG_CREATERESOURCE &);
    HRESULT discardDynamicBuffer(bool noWait);
};

using Resource = std::shared_ptr<ResourceStorage>;
struct NativeQuerySegment {
    explicit NativeQuerySegment(Device &owner) : device(owner) {}
    ~NativeQuerySegment();
    Device &device;
    ObjectId heap = 0;
    Resource result;
    UINT64 completion = 0;
};

struct NativeQuery {
    explicit NativeQuery(Device &owner) : device(owner) {}
    Device &device;
    D3D10DDI_QUERY type{};
    UINT heapType = 0, queryType = 0, fields = 0, bytes = 0;
    bool active = false, issued = false, eventPending = false, predicate = false;
    UINT64 eventCompletion = 0;
    UINT64 clockFrequency = 0, clockBegin = 0;
    bool clockDisjoint = false;
    std::vector<std::shared_ptr<NativeQuerySegment>> segments;
};

Resource resource(Device &, D3D10DDI_HRESOURCE);
void fillResourceFunctions(D3DWDDM2_6DDI_DEVICEFUNCS &);
void fillQueryFunctions(D3DWDDM2_6DDI_DEVICEFUNCS &);
void fillPresentationFunctions(DXGI1_6_1_DDI_BASE_FUNCTIONS &);
HRESULT recordCopy(Device &, const Resource &destination, UINT dstSubresource, UINT x, UINT y, UINT z,
    const Resource &source, UINT srcSubresource, const D3D10_DDI_BOX *);

}
