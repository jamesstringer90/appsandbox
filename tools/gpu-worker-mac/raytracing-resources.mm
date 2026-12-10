#include "raytracing-resources.h"
#include "native-diagnostics.h"
#include "metal-state-conversions.h"
#include "native-utility-library.h"
#include "submission.h"
#include "shader-compiler.h"
#define BOOL ASBWindowsBOOL
#include "../transport/command-stream.h"
#undef BOOL

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <os/log.h>
#include <vector>

unsigned long long InstanceContributionsAddress(unsigned long long base,unsigned long long count,
    unsigned long long offset)
{
    return count?base+offset:0;
}

unsigned long long AccelerationStructureChameleonSize(unsigned long long first,unsigned long long second,
    unsigned long long count)
{
    return (first+second+4*count+0x13f)&~0xffULL;
}

bool nativeGpuFamilySupportsIFB(IRGPUFamily family)
{
    return static_cast<std::int32_t>(family)>1009;
}

namespace {
struct AccelerationHeader {
    std::uint64_t dataAddress,instanceContributions,buildBytes,compactBytes,instanceCount,extraBytes;
    std::uint32_t groups,ready,layout,reserved;
};
struct InitializeAccelerationHeader {
    std::uint64_t unused,dataAddress,bytes,instanceCount,contributionOffset,extraBytes;
};
struct CompactAccelerationHeader {
    std::uint64_t unused[2],dataAddress,contributionOffset;
};

__attribute__((used)) std::uint64_t initializeAccelerationHeader(
    AccelerationHeader &out,const InitializeAccelerationHeader &params)
{
    out.dataAddress=params.dataAddress;
    out.buildBytes=params.bytes;out.compactBytes=params.bytes;
    out.instanceCount=params.instanceCount;
    out.instanceContributions=InstanceContributionsAddress(params.bytes,params.instanceCount,params.contributionOffset);
    out.groups=(static_cast<std::uint32_t>(params.instanceCount)+31u)>>5;
    out.ready=1;out.layout=1;
    out.extraBytes=params.extraBytes;
    return out.extraBytes;
}

__attribute__((used)) std::uint64_t copyAndCompactAccelerationHeader(
    AccelerationHeader &out,const AccelerationHeader &in,const CompactAccelerationHeader &params)
{
    out=in;
    out.dataAddress=params.dataAddress;
    out.buildBytes=in.compactBytes;
    out.instanceContributions=InstanceContributionsAddress(in.compactBytes,out.instanceCount,params.contributionOffset);
    return out.instanceContributions;
}

__attribute__((used)) std::uint64_t writeAccelerationSizes(const AccelerationHeader &header,
    std::uint64_t *compacted,std::uint64_t *size,std::uint64_t *copySize,std::uint64_t *instanceCount)
{
    if(compacted)*compacted=AccelerationStructureChameleonSize(header.compactBytes,header.extraBytes,header.instanceCount);
    const auto capacity=AccelerationStructureChameleonSize(std::max(header.buildBytes,header.compactBytes),
        header.extraBytes,header.instanceCount);
    if(size)*size=capacity;
    if(copySize)*copySize=capacity;
    if(instanceCount){const auto instances=header.instanceCount;*instanceCount=instances;return instances;}
    return capacity;
}

struct DescriptorInputs {
    std::uint32_t type,flags,count,layout;
    const void *geometry;

    const asb::RaytracingGeometryWire &at(std::uint32_t index) const
    {
        return layout?*static_cast<const asb::RaytracingGeometryWire *const *>(geometry)[index]:
            static_cast<const asb::RaytracingGeometryWire *>(geometry)[index];
    }
};
struct PrimitiveResult {
    MTL4PrimitiveAccelerationStructureDescriptor *descriptor;
    std::uint64_t refitOptions;
};
std::uint32_t nativeIntersectionConfiguration=0;
bool nativeGeometryWorkaround=false;

static void setAccelerationUsage(MTL4AccelerationStructureDescriptor *descriptor,std::uint32_t flags)
{
    if(flags&0x41)descriptor.usage=descriptor.usage|MTLAccelerationStructureUsageRefit;
    if(flags&8)descriptor.usage=descriptor.usage|MTLAccelerationStructureUsagePreferFastBuild;
    if(flags&4)descriptor.usage=descriptor.usage|MTLAccelerationStructureUsagePreferFastIntersection;
    if(flags&16)descriptor.usage=descriptor.usage|MTLAccelerationStructureUsageMinimizeMemory;
}

static MTL4InstanceAccelerationStructureDescriptor *newInstanceDescriptor(
    const DescriptorInputs &inputs,std::uint64_t address)
{
    auto descriptor=[MTL4InstanceAccelerationStructureDescriptor new];
    setAccelerationUsage(descriptor,inputs.flags);
    descriptor.instanceDescriptorBuffer=MTL4BufferRange(address,NSUIntegerMax);
    descriptor.instanceCount=inputs.count;
    descriptor.instanceDescriptorStride=72;
    descriptor.instanceDescriptorType=MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    descriptor.instanceTransformationMatrixLayout=MTLMatrixLayoutRowMajor;
    return descriptor;
}

static MTLAttributeFormat accelerationVertexFormat(std::uint32_t format,std::uint32_t stride)
{
    switch(format){
    case 6:return static_cast<MTLAttributeFormat>(0x1e);
    case 10:return static_cast<MTLAttributeFormat>(0x1a+(stride!=6));
    case 11:return static_cast<MTLAttributeFormat>(0x14+(stride!=6));
    case 13:return static_cast<MTLAttributeFormat>(0x17+(stride!=6));
    case 16:return MTLAttributeFormatFloat2;
    case 24:return static_cast<MTLAttributeFormat>(0x29);
    case 28:return static_cast<MTLAttributeFormat>(8+(stride!=3));
    case 31:return static_cast<MTLAttributeFormat>(0xb+(stride!=3));
    case 34:return static_cast<MTLAttributeFormat>(0x19);
    case 35:return static_cast<MTLAttributeFormat>(0x13);
    case 37:return static_cast<MTLAttributeFormat>(0x16);
    case 49:return static_cast<MTLAttributeFormat>(7);
    case 51:return static_cast<MTLAttributeFormat>(10);
    default:return MTLAttributeFormatInvalid;
    }
}

static void reportAccelerationFormat(const char *description,std::uint32_t format)
{
    os_log_error(OS_LOG_DEFAULT,"%{public}s: %u",description,format);
    std::printf("[App Sandbox Metal GPU] %s: %u\n",description,format);
}

static void setEmptyTriangleBuffers(MTL4AccelerationStructureTriangleGeometryDescriptor *triangle,
    id<MTLBuffer> dummy)
{
    triangle.vertexFormat=MTLAttributeFormatFloat2;
    triangle.vertexBuffer=MTL4BufferRange(dummy.gpuAddress,NSUIntegerMax);
    triangle.indexBuffer=MTL4BufferRange(dummy.gpuAddress,NSUIntegerMax);
}

static MTL4AccelerationStructureTriangleGeometryDescriptor *newTriangleGeometry(
    const asb::RaytracingGeometryWire &geometry,std::uint32_t index,id<MTLBuffer> dummy,bool prebuild)
{
    auto triangle=[MTL4AccelerationStructureTriangleGeometryDescriptor new];
    const auto &g=geometry.triangles;
    triangle.triangleCount=g.indexCount/3;
    const auto stride=static_cast<std::uint32_t>(g.vertexStride);
    triangle.vertexStride=stride;
    const bool empty=!g.indexCount&&!g.vertexCount;
    const auto format=accelerationVertexFormat(g.vertexFormat,stride);
    if(format!=MTLAttributeFormatInvalid)triangle.vertexFormat=format;
    else if(g.vertexFormat)reportAccelerationFormat("Unsupported raytracing vertex format",g.vertexFormat);
    else if(!empty)reportAccelerationFormat("Unknown raytracing vertex format requires empty geometry",g.vertexFormat);
    triangle.opaque=(geometry.flags&1)!=0;
    triangle.allowDuplicateIntersectionFunctionInvocation=(geometry.flags&2)==0;
    triangle.intersectionFunctionTableOffset=nativeIntersectionConfiguration?index:0;
    if(g.indexFormat){
        triangle.triangleCount=g.indexCount/3;
        if(g.indexFormat==42)triangle.indexType=MTLIndexTypeUInt32;
        else if(g.indexFormat==57)triangle.indexType=MTLIndexTypeUInt16;
        else reportAccelerationFormat("Unsupported raytracing index format",g.indexFormat);
    }else{
        triangle.triangleCount=g.vertexCount/3;
        triangle.indexBuffer=MTL4BufferRange(0,0);
    }

    if(empty)setEmptyTriangleBuffers(triangle,dummy);
    else if(prebuild){
        if(g.indexFormat&&nativeGeometryWorkaround)
            triangle.indexBuffer=MTL4BufferRange(dummy.gpuAddress,NSUIntegerMax);
    }else{
        triangle.vertexBuffer=MTL4BufferRange(g.vertexAddress,NSUIntegerMax);
        if(g.indexFormat)triangle.indexBuffer=MTL4BufferRange(g.indexAddress,NSUIntegerMax);
        if(g.transform){
            triangle.transformationMatrixBuffer=MTL4BufferRange(g.transform,NSUIntegerMax);
            triangle.transformationMatrixLayout=MTLMatrixLayoutRowMajor;
        }
    }
    return triangle;
}

static MTL4AccelerationStructureBoundingBoxGeometryDescriptor *newBoundingBoxGeometry(
    const asb::RaytracingGeometryWire &geometry,std::uint32_t index,bool prebuild)
{
    auto box=[MTL4AccelerationStructureBoundingBoxGeometryDescriptor new];
    box.boundingBoxCount=geometry.aabbs.count;
    if(!prebuild)box.boundingBoxBuffer=MTL4BufferRange(geometry.aabbs.address,NSUIntegerMax);
    box.intersectionFunctionTableOffset=nativeIntersectionConfiguration?index:1;
    box.opaque=(geometry.flags&1)!=0;
    box.allowDuplicateIntersectionFunctionInvocation=(geometry.flags&2)==0;
    box.boundingBoxStride=geometry.aabbs.stride;
    return box;
}

static PrimitiveResult newPrimitiveDescriptor(id<MTLBuffer> dummy,const DescriptorInputs &inputs,
    std::uint64_t *scratch,bool prebuild)
{
    auto descriptor=[MTL4PrimitiveAccelerationStructureDescriptor new];
    setAccelerationUsage(descriptor,inputs.flags);
    auto geometries=[NSMutableArray<MTL4AccelerationStructureGeometryDescriptor *> new];
    for(std::uint32_t i=0;i<inputs.count;++i){
        const auto &geometry=inputs.at(i);
        MTL4AccelerationStructureGeometryDescriptor *native=nil;
        if(geometry.type==0)native=newTriangleGeometry(geometry,i,dummy,prebuild);
        else if(geometry.type==1)native=newBoundingBoxGeometry(geometry,i,prebuild);
        else{
            std::printf("[App Sandbox Metal GPU:%llX] Unknown geometry type %u\n",
                static_cast<unsigned long long>(asb_gpu_thread_id()),geometry.type);
            os_log_fault(OS_LOG_DEFAULT,"Unknown geometry type %u",geometry.type);
            asb_gpu_abort();
        }
        [geometries addObject:native];
        [native release];
    }
    if(scratch)*scratch=0;
    if(!inputs.count){
        auto triangle=[MTL4AccelerationStructureTriangleGeometryDescriptor new];
        triangle.triangleCount=0;
        setEmptyTriangleBuffers(triangle,dummy);
        [geometries addObject:triangle];
        [triangle release];
    }
    descriptor.geometryDescriptors=geometries;
    [geometries release];
    return {descriptor,MTLAccelerationStructureRefitOptionVertexData};
}

static MTL4AccelerationStructureDescriptor *newPrebuildDescriptor(id<MTLBuffer> dummy,
    const DescriptorInputs *inputs,std::uint64_t *scratch)
{
    if(!inputs)return nil;
    if(inputs->type==1)return newPrimitiveDescriptor(dummy,*inputs,scratch,true).descriptor;
    if(inputs->type)return nil;
    if(scratch)*scratch=0;
    return newInstanceDescriptor(*inputs,0);
}

void initialiseDescriptorPolicy(const asb::MetalDevice &device)
{
    static std::once_flag policy;
    std::call_once(policy,[&]{
        nativeIntersectionConfiguration=FindMaximumGPUFamily(device.native())>1009&&!asb::useRaytracingEdgeFilter(device)?2:0;
        nativeGeometryWorkaround=true;
    });
}

bool validGeometry(const asb::RaytracingGeometryWire &geometry)
{
    if(geometry.flags&~3u||geometry.type>1)return false;
    if(geometry.type==1)return !geometry.aabbs.count||geometry.aabbs.stride>=24;
    const auto &t=geometry.triangles;
    if(t.indexFormat!=0&&t.indexFormat!=42&&t.indexFormat!=57)return false;
    if(t.indexFormat==0&&t.indexCount)return false;
    switch(t.vertexFormat){
    case 0:return !t.vertexCount&&!t.indexCount;
    case 6:case 10:case 11:case 13:case 16:case 24:case 28:case 31:
    case 34:case 35:case 37:case 49:case 51:return true;
    default:return false;
    }
}

bool add(std::uint64_t &value,std::uint64_t extra)
{
    if(extra>UINT64_MAX-value)return false;
    value+=extra;return true;
}

bool align256(std::uint64_t &value)
{
    if(!add(value,255))return false;
    value&=~255ull;return true;
}

struct TrianglePositions { float positions[3][3]; std::uint32_t valid; };
static_assert(sizeof(TrianglePositions)==40);
struct TrianglePositionFormat { std::uint32_t encoding,components,bytes; };
TrianglePositionFormat trianglePositionFormat(MTLAttributeFormat format)
{
    switch(format){
    case MTLAttributeFormatFloat2:return {0,2,8};
    case MTLAttributeFormatFloat3:return {0,3,12};
    case MTLAttributeFormatHalf2:return {1,2,4};
    case MTLAttributeFormatHalf3:return {1,3,6};
    case MTLAttributeFormatHalf4:return {1,3,8};
    case MTLAttributeFormatUChar2Normalized:return {2,2,2};
    case MTLAttributeFormatUChar3Normalized:return {2,3,3};
    case MTLAttributeFormatUChar4Normalized:return {2,3,4};
    case MTLAttributeFormatChar2Normalized:return {3,2,2};
    case MTLAttributeFormatChar3Normalized:return {3,3,3};
    case MTLAttributeFormatChar4Normalized:return {3,3,4};
    case MTLAttributeFormatUShort2Normalized:return {4,2,4};
    case MTLAttributeFormatUShort3Normalized:return {4,3,6};
    case MTLAttributeFormatUShort4Normalized:return {4,3,8};
    case MTLAttributeFormatShort2Normalized:return {5,2,4};
    case MTLAttributeFormatShort3Normalized:return {5,3,6};
    case MTLAttributeFormatShort4Normalized:return {5,3,8};
    case MTLAttributeFormatUInt1010102Normalized:return {6,3,4};
    default:return {};
    }
}

struct TrianglePositionParams {
    std::uint64_t vertices,indices,matrix,positions,stride;
    std::uint32_t vertexCount,triangleCount,indexBytes,encoding,components,rowMajor,packed=0,reserved=0;
};
static_assert(sizeof(TrianglePositionParams)==72);
const char trianglePositionSource[]=R"msl(
#include <metal_stdlib>
using namespace metal;
struct Positions {
    packed_float3 p[3];
    uint valid;
};
struct Params {
    ulong vertices,indices,matrix,positions,stride;
    uint vertexCount,triangleCount,indexBytes,encoding,components,rowMajor,packed,reserved;
};
static_assert(sizeof(Positions)==40);
static_assert(sizeof(Params)==72);
ushort word16(const device uchar *p)
{
    return ushort(p[0])|(ushort(p[1])<<8);
}
uint word32(const device uchar *p)
{
    return uint(word16(p))|(uint(word16(p+2))<<16);
}
float loadTrianglePositionComponent(const device uchar *p,uint lane,uint encoding)
{
    switch(encoding){
    case 0:return as_type<float>(word32(p+lane*4));
    case 1:return float(as_type<half>(word16(p+lane*2)));
    case 2:return float(p[lane])/255.0f;
    case 3:return max(-1.0f,float(as_type<char>(p[lane]))/127.0f);
    case 4:return float(word16(p+lane*2))/65535.0f;
    case 5:return max(-1.0f,float(as_type<short>(word16(p+lane*2)))/32767.0f);
    default:return float((word32(p)>>(lane*10))&1023u)/1023.0f;
    }
}
kernel void captureTrianglePositions(constant Params &params [[buffer(3)]],uint triangle [[thread_position_in_grid]])
{
    if(triangle>=params.triangleCount)return;
    Positions result{};
    result.valid=1;
    for(uint lane=0;lane<3;++lane){
        const ulong cursor=ulong(triangle)*3+lane;
        uint index=uint(cursor);
        if(params.indexBytes){
            const device uchar *indices=reinterpret_cast<const device uchar *>(params.indices)+cursor*params.indexBytes;
            index=params.indexBytes==2?word16(indices):word32(indices);
        }
        if(index>=params.vertexCount){
            result.valid=0;
            break;
        }
        const device uchar *vertices=reinterpret_cast<const device uchar *>(params.vertices)+ulong(index)*params.stride;
        float3 p=float3(loadTrianglePositionComponent(vertices,0,params.encoding),loadTrianglePositionComponent(vertices,1,params.encoding),
            params.components>2?loadTrianglePositionComponent(vertices,2,params.encoding):0.0f);
        if(params.matrix){
            const device uchar *m=reinterpret_cast<const device uchar *>(params.matrix);
            const float4 h=float4(p,1.0f);
            for(uint row=0;row<3;++row){
                float4 rowValues;
                for(uint column=0;column<4;++column){
                    const uint index=params.rowMajor?row*4+column:column*3+row;
                    rowValues[column]=as_type<float>(word32(m+index*4));
                }
                p[row]=dot(rowValues,h);
            }
        }
        result.valid &= uint(all(isfinite(p)));
        result.p[lane]=packed_float3(p);
    }
    if(params.packed){
        auto out=reinterpret_cast<device packed_float3 *>(params.positions)+ulong(triangle)*3;
        for(uint lane=0;lane<3;++lane)out[lane]=result.p[lane];
    }else reinterpret_cast<device Positions *>(params.positions)[triangle]=result;
}
)msl";

void configureTrianglePositionRecords(MTL4PrimitiveAccelerationStructureDescriptor *descriptor)
{
    for(MTL4AccelerationStructureGeometryDescriptor *geometry in descriptor.geometryDescriptors){
        if(![geometry isKindOfClass:[MTL4AccelerationStructureTriangleGeometryDescriptor class]])continue;
        auto triangle=static_cast<MTL4AccelerationStructureTriangleGeometryDescriptor *>(geometry);
        if(!triangle.triangleCount||geometry.allowDuplicateIntersectionFunctionInvocation)continue;
        geometry.primitiveDataElementSize=sizeof(TrianglePositions);
        geometry.primitiveDataStride=sizeof(TrianglePositions);
    }
}

MTLAccelerationStructureSizes nullPrimitiveSizes(id<MTLDevice> device,id<MTLBuffer> dummy)
{
    auto primitive=[MTLPrimitiveAccelerationStructureDescriptor new];
    auto triangle=[MTLAccelerationStructureTriangleGeometryDescriptor new];
    triangle.vertexBuffer=dummy;
    triangle.indexBuffer=dummy;
    triangle.triangleCount=0;
    primitive.geometryDescriptors=@[triangle];
    const auto result=[device accelerationStructureSizesWithDescriptor:primitive];
    [triangle release];[primitive release];
    return result;
}
}

namespace asb {

bool raytracingPrebuildInfo(const MetalDevice &device,const void *data,std::size_t bytes,RaytracingPrebuildWire &result)
{
    result={};
    auto native=device.native();
    if(!native||!native.supportsRaytracing||![native supportsFamily:MTLGPUFamilyApple9]||
        !data||bytes<sizeof(RaytracingInputsWire))return false;
    RaytracingInputsWire header{};
    std::memcpy(&header,data,sizeof(header));
    if(header.type>1||header.reserved||header.flags&~0x3fu)return false;
    const std::size_t count=header.type==1?header.count:0;
    if(count>(bytes-sizeof(header))/sizeof(RaytracingGeometryWire)||
        bytes-sizeof(header)!=count*sizeof(RaytracingGeometryWire))return false;
    std::vector<RaytracingGeometryWire> geometry(count);
    if(count)std::memcpy(geometry.data(),static_cast<const std::byte *>(data)+sizeof(header),count*sizeof(geometry[0]));
    if(!std::all_of(geometry.begin(),geometry.end(),validGeometry))return false;
    auto dummy=device.raytracingDummyBuffer();
    if(!dummy)return false;
    initialiseDescriptorPolicy(device);
    const DescriptorInputs inputs{header.type,header.flags,header.count,0,geometry.data()};
    std::uint64_t extraScratch=0;
    auto descriptor=newPrebuildDescriptor(dummy,&inputs,&extraScratch);
    if(!descriptor)return false;
    const bool empty=header.type==1&&!header.count;
    if(header.type==1&&!empty&&asb::useRaytracingEdgeFilter(device))
        configureTrianglePositionRecords(static_cast<MTL4PrimitiveAccelerationStructureDescriptor *>(descriptor));
    const auto sizes=empty?nullPrimitiveSizes(native,dummy):[native accelerationStructureSizesWithDescriptor:descriptor];
    [descriptor release];
    if(!sizes.accelerationStructureSize)return false;
    const auto heap=[native heapAccelerationStructureSizeAndAlignWithSize:sizes.accelerationStructureSize];
    auto resultBytes=std::uint64_t(empty?heap.size:sizes.accelerationStructureSize);
    if(!add(resultBytes,heap.align)||!add(resultBytes,64)||
        (header.type==0&&!add(resultBytes,std::uint64_t(header.count)*4))||!align256(resultBytes))return false;
    auto scratch=std::uint64_t(sizes.buildScratchBufferSize);
    if(!empty&&(!align256(scratch)||!add(scratch,extraScratch)))return false;
    const auto update=empty?std::uint64_t(sizes.refitScratchBufferSize):
        (header.flags&1?std::max<std::uint64_t>(16,sizes.refitScratchBufferSize):0);
    result={resultBytes,scratch,update};
    return true;
}

void raytracingSerializationIdentifier(const MetalDevice &device,std::uint8_t (&identifier)[32])
{
    constexpr std::uint8_t guid[]={0xfc,0x46,0xb4,0xe4,0xbf,0xc2,0x5a,0x43,0xb0,0x79,0xc3,0x72,0x9f,0xe4,0x1c,0xd6};
    std::memcpy(identifier,guid,sizeof(guid));
    const auto os=[NSProcessInfo processInfo].operatingSystemVersion;
    std::uint32_t model=2166136261u;
    for(const unsigned char *c=reinterpret_cast<const unsigned char *>(device.native().name.UTF8String);c&&*c;++c)
        model=(model^*c)*16777619u;
    const std::uint32_t version[]={1,FindMaximumGPUFamily(device.native()),(model^std::uint32_t(useRaytracingEdgeFilter(device)))*16777619u,
        (std::uint32_t(os.majorVersion)<<20)|(std::uint32_t(os.minorVersion)<<10)|std::uint32_t(os.patchVersion)};
    std::memcpy(identifier+16,version,sizeof(version));
}

NativeSerializedAcceleration::~NativeSerializedAcceleration(){[temporary release];[scratch release];[data release];}
NativeAccelerationVisualization::~NativeAccelerationVisualization(){[data release];}
NativeAccelerationStructure::~NativeAccelerationStructure(){[native release];}
AccelerationVisualization NativeAccelerationStructure::visualization() const
{
    std::lock_guard<std::mutex> lock(visualizationMutex_);return visualization_;
}
void NativeAccelerationStructure::setVisualization(AccelerationVisualization value) const
{
    std::lock_guard<std::mutex> lock(visualizationMutex_);visualization_=std::move(value);
}

bool NativeAccelerationStructureTable::hasStructures()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return !structures_.empty();
}

void NativeAccelerationStructureTable::useStructures(const std::function<void(id<MTLResource>)> &use)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for(const auto &[address,structure]:structures_)use(structure->native);
}

std::shared_ptr<const NativeAccelerationStructure> NativeAccelerationStructureTable::resolve(
    const BufferResource &resource,std::uint64_t address,std::uint64_t requiredBytes)
{
    if(!resource.native||!resource.native.heap||resource.native.storageMode!=MTLStorageModePrivate||
        address&(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT-1))return {};
    const auto base=resource.native.gpuAddress+resource.baseOffset;
    if(address<base||address-base>=resource.length)return {};
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found=structures_.find(address);
    if(found!=structures_.end())return requiredBytes<=found->second->capacity?found->second:nullptr;
    auto heap=resource.native.heap;
    const auto size=[resource.native.device heapAccelerationStructureSizeAndAlignWithSize:resource.length];
    if(!size.align||(size.align&(size.align-1)))return {};
    auto offset=address-base;
    if(!add(offset,64)||!add(offset,size.align-1))return {};
    offset&=~(std::uint64_t(size.align)-1);
    if(offset>=resource.length||requiredBytes>resource.length-offset)return {};
    auto nativeOffset=std::uint64_t(resource.native.heapOffset);
    if(!add(nativeOffset,resource.baseOffset)||!add(nativeOffset,offset)||nativeOffset%size.align||
        nativeOffset>heap.size||resource.length-offset>heap.size-nativeOffset)return {};
    auto result=std::make_shared<NativeAccelerationStructure>();
    result->address=base+offset;result->capacity=resource.length-offset;result->alignment=size.align;
    result->native=[heap newAccelerationStructureWithSize:result->capacity offset:nativeOffset];
    if(!result->native)return {};
    structures_.emplace(address,result);return result;
}

namespace {
struct InitialiseParams {std::uint64_t header,id,size,instances,address,alignment;};
struct InstanceContributionParams {std::uint64_t indirect,source,pointers,destination;};
struct RemapInstanceParams {std::uint64_t flags,source,pointers,destination,emulateHitGroups,nullId,visualization,identities;};
struct WriteSizesParams {std::uint64_t header,compacted,current,serialized,pointers,visualization,visualizationBytes,serializedBytes,pointerCount;};
static_assert(sizeof(SerializedAccelerationHeader)==sizeof(D3D12_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER));
struct SerializeHeaderParams {std::uint64_t source,destination,instances,pointerCount;};
struct CopyAndCompactParams {std::uint64_t source,destination,resourceId,address;};
static_assert(sizeof(InitialiseParams)==48&&sizeof(InstanceContributionParams)==32&&
    sizeof(RemapInstanceParams)==64&&sizeof(WriteSizesParams)==72&&sizeof(CopyAndCompactParams)==32);

bool bufferRange(BufferAddressIndex &addresses,std::uint64_t address,std::uint64_t bytes,
    const NativeRaytracingKernels::ResourceUse &use,id<MTLBuffer> internal=nil)
{
    if(internal){
        const auto base=internal.gpuAddress;
        if(!base||address<base||address-base>internal.length||bytes>internal.length-(address-base))return false;
        use(internal);return true;
    }
    NSUInteger offset=0;
    const auto *buffer=addresses.resolve(address,bytes,offset);
    if(!buffer)return false;
    use(buffer->native);return true;
}

bool stridedBytes(std::uint64_t count,std::uint64_t stride,std::uint64_t element,std::uint64_t &bytes)
{
    bytes=0;if(!count)return true;
    if(stride&&(count-1)>(UINT64_MAX-element)/stride)return false;
    bytes=(count-1)*stride+element;return true;
}

bool stridedRange(BufferAddressIndex &addresses,std::uint64_t address,std::uint64_t count,
    std::uint64_t stride,std::uint64_t element,const NativeRaytracingKernels::ResourceUse &use,id<MTLBuffer> internal=nil)
{
    std::uint64_t bytes=0;
    return stridedBytes(count,stride,element,bytes)&&(!bytes||bufferRange(addresses,address,bytes,use,internal));
}

std::uint64_t triangleVertexBytes(const RaytracingGeometryWire &geometry)
{
    const auto &t=geometry.triangles;
    switch(t.vertexFormat){
    case 6:return 12;
    case 10:case 11:case 13:return std::uint32_t(t.vertexStride)==6?6:8;
    case 16:return 8;
    case 24:case 34:case 35:case 37:return 4;
    case 28:case 31:return std::uint32_t(t.vertexStride)==3?3:4;
    case 49:case 51:return 2;
    default:return 0;
    }
}

bool geometryRanges(const RaytracingGeometryWire &geometry,BufferAddressIndex &addresses,
    const NativeRaytracingKernels::ResourceUse &use,id<MTLBuffer> internal=nil)
{
    if(!validGeometry(geometry))return false;
    if(geometry.type==1)return stridedRange(addresses,geometry.aabbs.address,geometry.aabbs.count,
        geometry.aabbs.stride,24,use,internal);
    const auto &t=geometry.triangles;
    const auto element=triangleVertexBytes(geometry);
    const auto stride=std::uint32_t(t.vertexStride)?std::uint64_t(std::uint32_t(t.vertexStride)):element;
    if(t.vertexCount&&!element)return false;
    if(t.transform&&(!bufferRange(addresses,t.transform,48,use,internal)||(t.transform&15)))return false;
    if(t.vertexCount&&!stridedRange(addresses,t.vertexAddress,t.vertexCount,stride,element,use,internal))return false;
    const auto indexBytes=t.indexFormat==42?4u:t.indexFormat==57?2u:0u;
    return !t.indexCount||(indexBytes&&stridedRange(addresses,t.indexAddress,t.indexCount,indexBytes,indexBytes,use,internal));
}

struct VisualizationSource {std::uint64_t address,offset,bytes;};
std::shared_ptr<NativeAccelerationVisualization> visualizationPlan(const RaytracingInputsWire &input,
    const RaytracingGeometryWire *geometry,std::vector<VisualizationSource> &sources)
{
    static_assert(sizeof(RaytracingGeometryWire)==sizeof(D3D12_RAYTRACING_GEOMETRY_DESC));
    static_assert(sizeof(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_TOOLS_VISUALIZATION_HEADER)==8);
    static_assert(sizeof(D3D12_RAYTRACING_INSTANCE_DESC)==64);
    auto plan=std::make_shared<NativeAccelerationVisualization>();
    plan->type=input.type;plan->count=input.count;plan->flags=input.flags&~0x20u;plan->bytes=8;
    const auto finalize=[&]{
        plan->serializedPayload=sizeof(SerializedAccelerationHeader)+sizeof(RaytracingInputsWire)+
            (plan->type?0:std::uint64_t(plan->count)*8);
        if(!add(plan->serializedPayload,15))return false;
        plan->serializedPayload&=~15ull;plan->serializedBytes=plan->serializedPayload;
        return add(plan->serializedBytes,plan->bytes);
    };
    if(!input.type){
        const auto bytes=std::uint64_t(input.count)*64;
        if(bytes){plan->ranges.push_back({plan->bytes,bytes});plan->bytes+=bytes;}
        plan->decodedBytes=plan->bytes;return finalize()?plan:nullptr;
    }
    plan->bytes+=std::uint64_t(input.count)*sizeof(RaytracingGeometryWire);
    plan->decodedBytes=plan->bytes;
    auto decodedRegion=[&](std::uint64_t bytes,std::uint64_t &offset){
        offset=0;if(!bytes)return true;
        if(!add(plan->decodedBytes,15))return false;
        plan->decodedBytes&=~15ull;offset=plan->decodedBytes;
        return add(plan->decodedBytes,bytes);
    };
    auto region=[&](std::uint64_t address,std::uint64_t bytes,std::uint64_t &offset){
        offset=0;if(!bytes)return true;
        if(!add(plan->bytes,15))return false;
        plan->bytes&=~15ull;offset=plan->bytes;
        if(!add(plan->bytes,bytes))return false;
        plan->ranges.push_back({offset,bytes});sources.push_back({address,offset,bytes});return true;
    };
    plan->geometry.resize(input.count);plan->decodedGeometry.resize(input.count);
    for(std::uint32_t i=0;i<input.count;++i){
        const auto &g=geometry[i];auto &out=plan->geometry[i];auto &decoded=plan->decodedGeometry[i];
        out={};out.type=g.type;out.flags=g.flags;decoded=out;
        std::uint64_t bytes=0;
        if(g.type==1){
            out.aabbs=g.aabbs;decoded.aabbs=g.aabbs;
            if(!stridedBytes(g.aabbs.count,g.aabbs.stride,24,bytes)||
                !region(g.aabbs.address,bytes,out.aabbs.address)||!decodedRegion(bytes,decoded.aabbs.address))return {};
        }else{
            const auto &t=g.triangles;out.triangles=t;
            const auto indexBytes=t.indexFormat==42?4u:t.indexFormat==57?2u:0u;
            if(!region(t.transform,t.transform?48:0,out.triangles.transform)||
                !region(t.indexAddress,std::uint64_t(t.indexCount)*indexBytes,out.triangles.indexAddress)||
                !stridedBytes(t.vertexCount,std::uint32_t(t.vertexStride)?std::uint64_t(std::uint32_t(t.vertexStride)):triangleVertexBytes(g),
                    triangleVertexBytes(g),bytes)||
                !region(t.vertexAddress,bytes,out.triangles.vertexAddress))return {};
            const auto triangles=(t.indexFormat?t.indexCount:t.vertexCount)/3;
            auto &d=decoded.triangles;d.vertexFormat=DXGI_FORMAT_R32G32B32_FLOAT;
            d.vertexCount=triangles*3;d.vertexStride=12;
            if(!decodedRegion(std::uint64_t(d.vertexCount)*12,d.vertexAddress))return {};
        }
    }
    return finalize()?plan:nullptr;
}

std::shared_ptr<const NativeAccelerationStructure> resolveStructure(BufferAddressIndex &addresses,std::uint64_t address,
    std::uint64_t bytes,const NativeRaytracingKernels::ResourceUse &use)
{
    NSUInteger offset=0;
    const auto *buffer=addresses.resolve(address,64,offset,D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE);
    if(!buffer)buffer=addresses.resolve(address,64,offset,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if(!buffer||!buffer->accelerationStructures)return {};
    auto structure=buffer->accelerationStructures->resolve(*buffer,address,bytes);
    if(structure){use(buffer->native);use(structure->native);}
    return structure;
}

bool postbuildParams(WriteSizesParams &params,std::uint64_t source,std::uint32_t type,std::uint64_t destination,
    const NativeAccelerationVisualization *visualization,BufferAddressIndex &addresses,const NativeRaytracingKernels::ResourceUse &use)
{
    if(type>3||((type==1||type==2)&&!visualization))return false;
    if((destination&7)||!bufferRange(addresses,destination,type==2?16:8,use))return false;
    params={};params.header=source;
    if(type==0)params.compacted=destination;
    else if(type==1){params.visualization=destination;params.visualizationBytes=visualization->decodedBytes;}
    else if(type==3)params.current=destination;
    else {params.serialized=destination;params.pointers=destination+8;params.serializedBytes=visualization->serializedBytes;
        params.pointerCount=visualization->type?0:visualization->count;}
    return true;
}

void asBarrier(id<MTL4ComputeCommandEncoder> encoder,MTLStages after,MTLStages before)
{
    [encoder barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:MTL4VisibilityOptionResourceAlias];
}
}

NativeRaytracingKernels::~NativeRaytracingKernels()
{
    for(auto pipeline:pipelines_)[pipeline release];
    [library_ release];
}

id<MTLComputePipelineState> NativeRaytracingKernels::pipeline(Kernel kernel)
{
    if(pipelines_[kernel])return pipelines_[kernel];
    auto compiler=device_.modernCompiler();
    if(!compiler)return nil;
    auto library=library_;
    if(kernel==CaptureTrianglePositions){
        NSError *error=nil;
        auto options=[MTLCompileOptions new];options.mathMode=MTLMathModeSafe;
        library=[[device_.native() newLibraryWithSource:[NSString stringWithUTF8String:trianglePositionSource]
            options:options error:&error] autorelease];
        [options release];
        if(!library&&error)NSLog(@"ASB triangle position kernel library: %@",error);
    }else if(!library){
        library=library_=newNativeUtilityLibrary(device_.native());
    }
    if(!library)return nil;
    const NSString *names[]={@"InitialiseBVHKernel",@"MapInstanceContributions",@"MapDXRInstanceDescsToMetalInstanceDescs",@"WriteSizes",
        @"CopyAndCompactHeaderKernel",@"CopyAndCompactInstanceContributionsKernel",@"patchExecuteIndirectDispatchRays",@"captureTrianglePositions",@"CopyAccelerationVisualizationBytes",@"SerializeAccelerationHeader",@"ProjectRayShaderTable"};
    auto function=[MTL4LibraryFunctionDescriptor new];
    function.library=library;function.name=(NSString *)names[kernel];
    auto descriptor=[MTL4ComputePipelineDescriptor new];descriptor.computeFunctionDescriptor=function;
    [function release];NSError *error=nil;
    pipelines_[kernel]=[compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    [descriptor release];
    if(!pipelines_[kernel]&&error)NSLog(@"ASB acceleration structure kernel: %@",error);
    return pipelines_[kernel];
}

bool NativeRaytracingKernels::dispatch(Kernel kernel,const void *params,std::size_t bytes,std::uint32_t count,
    id<MTL4ComputeCommandEncoder> encoder,id<MTL4ArgumentTable> table,NativeTransientStorage &storage,const ResourceUse &use)
{
    if(!count)return true;
    auto state=pipeline(kernel);
    if(!state)return false;
    auto allocation=storage.allocate(device_.native(),bytes,16);
    if(!allocation.buffer)return false;
    std::memcpy(static_cast<std::byte *>(allocation.buffer.contents)+allocation.offset,params,bytes);
    use(allocation.buffer);
    [table setAddress:allocation.buffer.gpuAddress+allocation.offset atIndex:3];
    [encoder setComputePipelineState:state];[encoder setArgumentTable:table];
    [encoder dispatchThreads:MTLSizeMake(count,1,1) threadsPerThreadgroup:MTLSizeMake(std::min<std::uint32_t>(count,32),1,1)];
    return true;
}

bool NativeRaytracingKernels::copyVisualizationBytes(std::uint64_t source,std::uint64_t destination,std::uint64_t bytes,
    id<MTL4ComputeCommandEncoder> encoder,id<MTL4ArgumentTable> table,NativeTransientStorage &storage,const ResourceUse &use)
{
    struct Params {std::uint64_t source,destination,bytes;};
    constexpr auto maxBatch=std::uint64_t(UINT32_MAX)*16;
    while(bytes){
        const auto batch=std::min(bytes,maxBatch);
        const Params params{source,destination,batch};
        if(!dispatch(CopyVisualizationBytes,&params,sizeof(params),static_cast<std::uint32_t>((batch+15)/16),
            encoder,table,storage,use))return false;
        source+=batch;destination+=batch;bytes-=batch;
    }
    return true;
}

bool NativeRaytracingKernels::patchDispatch(std::uint64_t source,std::uint32_t stride,std::uint64_t destination,
    std::uint32_t count,id<MTL4ComputeCommandEncoder> encoder,id<MTL4ArgumentTable> table,
    NativeTransientStorage &storage,const ResourceUse &use)
{
    if(!source||!destination||stride<sizeof(IRDispatchRaysDescriptor)||(stride&7))return false;
    struct Params {
        std::uint64_t source,destination;
        std::uint32_t stride;
        std::uint8_t visibleRaygen,icb;
        std::uint16_t reserved;
        std::uint64_t commands;
        std::uint32_t commandOffset,raygenCount;
        std::uint64_t raygenInfo;
    };
    static_assert(sizeof(Params)==48);
    const auto limit=UINT32_MAX/stride+1;
    for(std::uint64_t start=0;start<count;){
        const auto batch=static_cast<std::uint32_t>(std::min<std::uint64_t>(count-start,limit));
        const Params params{source+start*stride,destination+start*184,stride,1,0,0,0,0,0,0};
        if(!dispatch(PatchDispatch,&params,sizeof(params),batch,encoder,table,storage,use))return false;
        start+=batch;
    }
    return true;
}

bool NativeRaytracingKernels::projectShaderTable(std::uint64_t source,std::uint64_t bytes,std::uint64_t stride,
    std::uint64_t &destination,std::uint64_t &destinationBytes,std::uint64_t &destinationStride,
    std::uint32_t expandedBytes,std::uint32_t deferredCount,const std::vector<RayRecordLayout> &layouts,
    const std::vector<RayRecordMetadataMapping> &mappings,BufferAddressIndex &addresses,
    id<MTL4ComputeCommandEncoder> encoder,id<MTL4ArgumentTable> table,NativeTransientStorage &storage,const ResourceUse &use)
{
    destination=source;destinationBytes=bytes;destinationStride=stride;
    if(!bytes)return true;
    const auto sourceStride=stride?stride:bytes;
    if(!source||source&7||sourceStride<sizeof(ShaderIdentifierWire)||sourceStride&7||
        bytes<sizeof(ShaderIdentifierWire)||layouts.empty()||layouts.size()>UINT32_MAX||
        mappings.size()>UINT32_MAX||!bufferRange(addresses,source,bytes,use))return false;
    const auto count=bytes/sourceStride+(bytes%sourceStride!=0);
    const auto maxBuffer=std::uint64_t(device_.native().maxBufferLength);
    if(sourceStride>maxBuffer||sourceStride>UINT64_MAX-31)return false;
    const auto outputStride=(std::max<std::uint64_t>(sourceStride,expandedBytes)+31)&~31ull;
    if(!count||count>UINT32_MAX||!outputStride||outputStride>maxBuffer||count>maxBuffer/outputStride||
        layouts.size()>maxBuffer/sizeof(RayRecordLayout)||mappings.size()>maxBuffer/sizeof(RayRecordMetadataMapping)||
        (deferredCount&&count>maxBuffer/(std::uint64_t(deferredCount)*24)))return false;
    const auto layoutBytes=layouts.size()*sizeof(RayRecordLayout),mappingBytes=mappings.size()*sizeof(RayRecordMetadataMapping);
    auto layoutData=storage.allocate(device_.native(),layoutBytes,16);
    auto mappingData=storage.allocate(device_.native(),std::max<std::size_t>(mappingBytes,16),16);
    auto output=storage.allocate(device_.native(),count*outputStride,64,MTLStorageModePrivate);
    NativeTransientStorage::Allocation deferred;
    if(deferredCount)deferred=storage.allocate(device_.native(),count*std::uint64_t(deferredCount)*24,16,MTLStorageModePrivate);
    if(!layoutData.buffer||!mappingData.buffer||!output.buffer||(deferredCount&&!deferred.buffer))return false;
    std::memcpy(static_cast<std::byte *>(layoutData.buffer.contents)+layoutData.offset,layouts.data(),layoutBytes);
    if(mappingBytes)std::memcpy(static_cast<std::byte *>(mappingData.buffer.contents)+mappingData.offset,mappings.data(),mappingBytes);
    use(layoutData.buffer);use(mappingData.buffer);use(output.buffer);
    if(deferred.buffer)use(deferred.buffer);
    destination=output.buffer.gpuAddress+output.offset;
    destinationBytes=count*outputStride;destinationStride=stride?outputStride:0;
    struct Params {
        std::uint64_t source,destination,deferred,layouts,mappings,sourceBytes,sourceStride,destinationStride;
        std::uint32_t layoutCount,deferredCount;
    };
    static_assert(sizeof(Params)==72);
    const Params params{source,destination,deferred.buffer?deferred.buffer.gpuAddress+deferred.offset:0,
        layoutData.buffer.gpuAddress+layoutData.offset,mappingData.buffer.gpuAddress+mappingData.offset,
        bytes,sourceStride,outputStride,static_cast<std::uint32_t>(layouts.size()),deferredCount};
    return dispatch(ProjectShaderTable,&params,sizeof(params),static_cast<std::uint32_t>(count),encoder,table,storage,use);
}

bool NativeRaytracingKernels::build(const RaytracingBuildCommand &command,const RaytracingGeometryWire *geometry,
    const RaytracingPostbuildWire *postbuild,BufferAddressIndex &addresses,id<MTL4ComputeCommandEncoder> encoder,
    id<MTL4ArgumentTable> table,NativeTransientStorage &storage,const ResourceUse &use,AccelerationVisualizations &lifetimes,
    NativeSerializedAcceleration *serialized,const ResumeEncoder &resume)
{
    const auto &input=command.inputs;
    auto native=device_.native();
    if(!native.supportsRaytracing||!encoder||!table||input.type>1||input.reserved||input.flags&~0x3fu||
        command.layout>1||(input.type==1&&(command.layout||command.instances)))return false;
    const bool update=(input.flags&0x20)!=0;
    if(update!=bool(command.source)||!command.destination||(serialized&&(update||!serialized->data||!resume)))return false;
    const auto internal=serialized?serialized->data:nil;
    auto dummy=device_.raytracingDummyBuffer();if(!dummy)return false;
    use(dummy);initialiseDescriptorPolicy(device_);
    const DescriptorInputs inputs{input.type,input.flags,input.count,0,geometry};
    MTL4AccelerationStructureDescriptor *descriptor=nil;
    std::uint64_t instanceAddress=0,extraScratch=0,refitOptions=1;
    const auto instanceCount=input.type==0?input.count:0u;
    if(input.type==0){
        if(instanceCount&&!bufferRange(addresses,command.instances,std::uint64_t(instanceCount)*(command.layout?8:64),use,internal))return false;
        if(instanceCount){
            auto remapped=storage.allocate(native,std::uint64_t(instanceCount)*72,16);
            if(!remapped.buffer)return false;
            instanceAddress=remapped.buffer.gpuAddress+remapped.offset;use(remapped.buffer);
        }else instanceAddress=dummy.gpuAddress;
        descriptor=[newInstanceDescriptor(inputs,instanceAddress) autorelease];
    }else{
        for(std::uint32_t i=0;i<input.count;++i)if(!geometryRanges(geometry[i],addresses,use,internal))return false;
        const auto result=newPrimitiveDescriptor(dummy,inputs,&extraScratch,false);
        descriptor=[result.descriptor autorelease];refitOptions=result.refitOptions;
        if(internal&&input.count){
            auto primitive=static_cast<MTL4PrimitiveAccelerationStructureDescriptor *>(descriptor);
            if(primitive.geometryDescriptors.count!=input.count)return false;
            for(std::uint32_t i=0;i<input.count;++i){
                const auto &g=geometry[i];std::uint64_t bytes=0;
                if(g.type==1){
                    auto box=static_cast<MTL4AccelerationStructureBoundingBoxGeometryDescriptor *>(primitive.geometryDescriptors[i]);
                    if(!stridedBytes(g.aabbs.count,g.aabbs.stride,24,bytes))return false;
                    if(bytes)box.boundingBoxBuffer=MTL4BufferRange(g.aabbs.address,bytes);
                }else{
                    const auto &t=g.triangles;
                    if(!t.vertexCount&&!t.indexCount)continue;
                    auto triangle=static_cast<MTL4AccelerationStructureTriangleGeometryDescriptor *>(primitive.geometryDescriptors[i]);
                    const auto element=triangleVertexBytes(g),stride=std::uint32_t(t.vertexStride)?std::uint64_t(std::uint32_t(t.vertexStride)):element;
                    if(!stridedBytes(t.vertexCount,stride,element,bytes))return false;
                    triangle.vertexBuffer=MTL4BufferRange(t.vertexAddress,bytes);
                    if(t.indexFormat)triangle.indexBuffer=MTL4BufferRange(t.indexAddress,std::uint64_t(t.indexCount)*(t.indexFormat==42?4u:2u));
                    if(t.transform)triangle.transformationMatrixBuffer=MTL4BufferRange(t.transform,48);
                }
            }
        }
    }
    if(!descriptor)return false;
    std::vector<TrianglePositionParams> captures;
    if(input.type==1&&input.count&&useRaytracingEdgeFilter(device_)){
        auto primitive=static_cast<MTL4PrimitiveAccelerationStructureDescriptor *>(descriptor);
        if(primitive.geometryDescriptors.count!=input.count)return false;
        configureTrianglePositionRecords(primitive);
        for(std::uint32_t i=0;i<input.count;++i){
            if(geometry[i].type!=0)continue;
            auto triangle=static_cast<MTL4AccelerationStructureTriangleGeometryDescriptor *>(primitive.geometryDescriptors[i]);
            const auto count=triangle.triangleCount;
            if(!count||triangle.allowDuplicateIntersectionFunctionInvocation)continue;
            const auto format=trianglePositionFormat(triangle.vertexFormat);
            const auto stride=triangle.vertexStride?triangle.vertexStride:format.bytes;
            if(!format.bytes||count>UINT32_MAX)return false;
            const auto &positions=geometry[i].triangles;
            const auto indexBytes=triangle.indexBuffer.bufferAddress?
                (triangle.indexType==MTLIndexTypeUInt16?2u:4u):0u;
            if(!stridedRange(addresses,triangle.vertexBuffer.bufferAddress,positions.vertexCount,stride,format.bytes,use,internal))
                return false;
            const auto length=count*sizeof(TrianglePositions);
            const auto allocation=storage.allocate(native,length,16,MTLStorageModePrivate);
            if(!allocation.buffer)return false;
            use(allocation.buffer);
            const auto destination=allocation.buffer.gpuAddress+allocation.offset;
            triangle.primitiveDataBuffer=MTL4BufferRange(destination,length);
            captures.push_back({triangle.vertexBuffer.bufferAddress,triangle.indexBuffer.bufferAddress,
                triangle.transformationMatrixBuffer.bufferAddress,destination,stride,
                positions.vertexCount,static_cast<std::uint32_t>(count),indexBytes,format.encoding,format.components,
                triangle.transformationMatrixLayout==MTLMatrixLayoutRowMajor});
        }
        if(!captures.empty())refitOptions|=MTLAccelerationStructureRefitOptionPerPrimitiveData;
    }
    const auto sizes=[native accelerationStructureSizesWithDescriptor:descriptor];
    const auto aligned=[native heapAccelerationStructureSizeAndAlignWithSize:sizes.accelerationStructureSize];
    std::uint64_t required=aligned.size;
    if(!sizes.accelerationStructureSize||!aligned.align||!add(required,std::uint64_t(instanceCount)*4))return false;
    const auto destination=resolveStructure(addresses,command.destination,serialized?0:required,use);
    if(!destination)return false;
    const bool compactRebuild=serialized&&required>destination->capacity;
    auto buildTarget=destination->native;
    if(serialized){
        if(compactRebuild){
            if(!device_.reserveMemory(aligned.size,serialized->temporaryMemory))return false;
            serialized->temporary=[native newAccelerationStructureWithSize:aligned.size];
            if(!serialized->temporary)return false;
            buildTarget=serialized->temporary;use(buildTarget);
        }
    }
    const auto source=update?resolveStructure(addresses,command.source,0,use):nullptr;
    if(update&&!source)return false;
    const auto scratchBytes=update?sizes.refitScratchBufferSize:sizes.buildScratchBufferSize;
    auto scratchAddress=command.scratch;
    if(scratchBytes&&serialized){
        serialized->scratch=device_.newBuffer(scratchBytes,MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked,serialized->scratchMemory);
        if(!serialized->scratch)return false;
        scratchAddress=serialized->scratch.gpuAddress;use(serialized->scratch);
    }else if(scratchBytes&&((command.scratch&255)||!bufferRange(addresses,command.scratch,scratchBytes,use)))return false;
    MTL4BufferRange scratch(scratchBytes?scratchAddress:0,scratchBytes);
    std::vector<VisualizationSource> visualizationSources;
    auto visualization=visualizationPlan(input,geometry,visualizationSources);
    if(!visualization||visualization->bytes>native.maxBufferLength)return false;
    if(!visualization->ranges.empty()){
        if(serialized){
            if(serialized->payloadOffset>internal.length||visualization->bytes>internal.length-serialized->payloadOffset)return false;
            visualization->data=[internal retain];visualization->dataOffset=serialized->payloadOffset;
            visualization->memory=serialized->memory;
        }else visualization->data=device_.newBuffer(visualization->bytes,
            MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked,visualization->memory);
        if(!visualization->data)return false;
        use(visualization->data);
    }
    lifetimes.push_back(visualization);
    std::vector<WriteSizesParams> writes(command.postbuildCount);bool compacted=false;
    for(std::uint32_t i=0;i<command.postbuildCount;++i){
        if(postbuild[i].reserved||!postbuildParams(writes[i],command.destination,postbuild[i].type,postbuild[i].destination,visualization.get(),addresses,use))return false;
        compacted|=postbuild[i].type==0;
    }
    auto initialise=[&](std::uint64_t size){
        if(command.destination==command.source)return true;
        const InitialiseParams params{command.destination,destination->native.gpuResourceID._impl,
            size,instanceCount,destination->address,aligned.align};
        return dispatch(Initialise,&params,sizeof(params),1,encoder,table,storage,use);
    };
    auto writeContributions=[&](std::uint64_t size){
        if(!instanceCount)return true;
        const InstanceContributionParams contributions{command.layout,command.instances,command.instances,destination->address+size};
        return dispatch(InstanceContributions,&contributions,sizeof(contributions),instanceCount,encoder,table,storage,use);
    };
    if(!compactRebuild&&(!initialise(aligned.size)||!writeContributions(aligned.size)))return false;
    if(instanceCount){
        auto nullStructure=device_.nullRaytracingAccelerationStructure();if(!nullStructure)return false;
        use(nullStructure);
        const RemapInstanceParams remap{std::uint64_t(command.layout)|0x100u,command.instances,command.instances,
            instanceAddress,nativeIntersectionConfiguration==0,nullStructure.gpuResourceID._impl,
            serialized?0:visualization->dataAddress()+visualization->ranges.front().offset,serialized?serialized->identities:0};
        if(!dispatch(InstanceDescriptors,&remap,sizeof(remap),instanceCount,encoder,table,storage,use))return false;
    }
    for(const auto &capture:captures)
        if(!dispatch(CaptureTrianglePositions,&capture,sizeof(capture),capture.triangleCount,encoder,table,storage,use))return false;
    if(!serialized)for(const auto &range:visualizationSources)
        if(!copyVisualizationBytes(range.address,visualization->dataAddress()+range.offset,range.bytes,
            encoder,table,storage,use))return false;
    asBarrier(encoder,MTLStageDispatch,MTLStageAccelerationStructure);
    if(update)[encoder refitAccelerationStructure:source->native descriptor:descriptor destination:destination->native
        scratchBuffer:scratch options:static_cast<MTLAccelerationStructureRefitOptions>(refitOptions)];
    else [encoder buildAccelerationStructure:buildTarget descriptor:descriptor scratchBuffer:scratch];
    if(compactRebuild){
        auto size=storage.allocate(native,sizeof(std::uint64_t),8);
        if(!size.buffer)return false;
        use(size.buffer);
        asBarrier(encoder,MTLStageAccelerationStructure,MTLStageAccelerationStructure);
        [encoder writeCompactedAccelerationStructureSize:buildTarget toBuffer:MTL4BufferRange(size.buffer.gpuAddress+size.offset,8)];
        encoder=resume();if(!encoder)return false;
        std::uint64_t compactSize=0;std::memcpy(&compactSize,static_cast<const std::byte *>(size.buffer.contents)+size.offset,sizeof(compactSize));
        if(!compactSize||compactSize>destination->capacity||std::uint64_t(instanceCount)*4>destination->capacity-compactSize)return false;
        use(buildTarget);use(destination->native);use(internal);
        if(!bufferRange(addresses,command.destination,64,use)||!writeContributions(compactSize)||!initialise(compactSize))return false;
        asBarrier(encoder,MTLStageDispatch,MTLStageAccelerationStructure);
        [encoder copyAndCompactAccelerationStructure:buildTarget toAccelerationStructure:destination->native];
    }
    if(compacted){
        asBarrier(encoder,MTLStageAccelerationStructure,MTLStageAccelerationStructure);
        [encoder writeCompactedAccelerationStructureSize:destination->native toBuffer:MTL4BufferRange(command.destination+24,8)];
    }
    if(!writes.empty()){
        asBarrier(encoder,MTLStageAccelerationStructure,MTLStageDispatch);
        if(!dispatch(WriteSizes,writes.data(),writes.size()*sizeof(writes[0]),command.postbuildCount,encoder,table,storage,use))return false;
    }
    destination->setVisualization(std::move(visualization));
    return true;
}

bool NativeRaytracingKernels::emit(const RaytracingEmitCommand &command,const std::uint64_t *sources,
    BufferAddressIndex &addresses,id<MTL4ComputeCommandEncoder> encoder,id<MTL4ArgumentTable> table,
    NativeTransientStorage &storage,const ResourceUse &use)
{
    if(command.type>3)return false;
    if(!command.count)return true;
    const auto stride=command.type==2?16u:8u;
    if(std::uint64_t(command.count)*stride>UINT64_MAX-command.destination)return false;
    std::vector<WriteSizesParams> writes(command.count);
    for(std::uint32_t i=0;i<command.count;++i){
        const auto destination=command.destination+std::uint64_t(i)*stride;
        const auto source=resolveStructure(addresses,sources[i],0,use);
        if(!source)return false;
        const auto visualization=(command.type==1||command.type==2)?source->visualization():AccelerationVisualization{};
        if(!postbuildParams(writes[i],sources[i],command.type,destination,
            visualization.get(),addresses,use))return false;
        if(command.type==0)[encoder writeCompactedAccelerationStructureSize:source->native toBuffer:MTL4BufferRange(sources[i]+24,8)];
    }
    if(command.type==0)asBarrier(encoder,MTLStageAccelerationStructure,MTLStageDispatch);
    return dispatch(WriteSizes,writes.data(),writes.size()*sizeof(writes[0]),command.count,encoder,table,storage,use);
}

bool NativeRaytracingKernels::serializedHeader(const void *bytes,std::size_t size,SerializedAccelerationHeader &header) const
{
    if(!bytes||size<sizeof(header))return false;
    std::memcpy(&header,bytes,sizeof(header));
    std::uint8_t identifier[32];raytracingSerializationIdentifier(device_,identifier);
    if(std::memcmp(identifier,header.identifier,sizeof(identifier))||!header.deserializedBytes||
        (header.deserializedBytes&255)||header.pointerCount>UINT32_MAX||
        header.serializedBytes>device_.native().maxBufferLength)return false;
    auto payload=sizeof(header)+header.pointerCount*8+sizeof(RaytracingInputsWire);
    if(!add(payload,15))return false;
    payload&=~15ull;
    return payload<=header.serializedBytes&&header.serializedBytes-payload>=8;
}

bool NativeRaytracingKernels::deserialize(const RaytracingCopyCommand &command,const SerializedAccelerationHeader &expected,
    NativeSerializedAcceleration &serialized,BufferAddressIndex &addresses,id<MTL4ComputeCommandEncoder> encoder,
    id<MTL4ArgumentTable> table,NativeTransientStorage &storage,const ResourceUse &use,AccelerationVisualizations &lifetimes,const ResumeEncoder &resume)
{
    if(command.mode!=4||command.reserved||!command.source||!command.destination||
        command.source==command.destination||(command.source&255)||(command.destination&255)||
        !serialized.data||serialized.data.storageMode!=MTLStorageModeShared||!serialized.data.contents||
        serialized.data.length!=expected.serializedBytes)return false;
    auto *bytes=static_cast<std::byte *>(serialized.data.contents);
    SerializedAccelerationHeader header{};
    if(!serializedHeader(bytes,serialized.data.length,header)||std::memcmp(&header,&expected,sizeof(header)))return false;
    NSUInteger destinationOffset=0;
    const auto *destination=addresses.resolve(command.destination,header.deserializedBytes,destinationOffset,D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE);
    if(!destination)destination=addresses.resolve(command.destination,header.deserializedBytes,destinationOffset,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if(!destination||destination->descriptorType!=UINT32_MAX||destination->transportAnchor||destination->queueCompletion)return false;
    const auto metadata=sizeof(header)+header.pointerCount*8;
    RaytracingInputsWire input{};std::memcpy(&input,bytes+metadata,sizeof(input));
    if(input.type>1||input.reserved||(input.flags&~0x1fu)||header.pointerCount!=(input.type?0u:input.count))return false;
    const auto payload=(metadata+sizeof(input)+15)&~15ull;
    const auto payloadBytes=header.serializedBytes-payload;
    std::uint32_t raw[2];std::memcpy(raw,bytes+payload,sizeof(raw));
    if(raw[0]!=input.type||raw[1]!=input.count)return false;
    const auto geometryCount=input.type?input.count:0u;
    if(geometryCount>(payloadBytes-8)/sizeof(RaytracingGeometryWire))return false;
    std::vector<RaytracingGeometryWire> geometry(geometryCount);
    if(geometryCount)std::memcpy(geometry.data(),bytes+payload+8,geometry.size()*sizeof(geometry[0]));
    if(!std::all_of(geometry.begin(),geometry.end(),validGeometry))return false;
    std::vector<VisualizationSource> ranges;
    const auto plan=visualizationPlan(input,geometry.data(),ranges);
    if(!plan||plan->serializedPayload!=payload||plan->serializedBytes!=header.serializedBytes||
        plan->geometry.size()!=geometry.size()||
        (geometryCount&&std::memcmp(plan->geometry.data(),geometry.data(),geometry.size()*sizeof(geometry[0]))))return false;
    serialized.payloadOffset=payload;
    auto base=std::uint64_t(serialized.data.gpuAddress);
    if(!base||!add(base,payload)||payloadBytes>UINT64_MAX-base)return false;
    use(serialized.data);
    for(auto &g:geometry){
        auto rebase=[&](std::uint64_t &address){if(address)address+=base;};
        if(g.type==1)rebase(g.aabbs.address);
        else{
            auto &triangle=g.triangles;
            const auto indexBytes=triangle.indexFormat==42?4u:triangle.indexFormat==57?2u:0u;
            if(triangle.indexCount){
                const auto length=std::uint64_t(triangle.indexCount)*indexBytes;
                if(!indexBytes||triangle.indexAddress>payloadBytes||length>payloadBytes-triangle.indexAddress)return false;
                const auto *indices=bytes+payload+triangle.indexAddress;
                for(std::uint32_t i=0;i<triangle.indexCount;++i){
                    std::uint32_t index=0;std::memcpy(&index,indices+std::uint64_t(i)*indexBytes,indexBytes);
                    if(index>=triangle.vertexCount)return false;
                }
            }
            rebase(triangle.transform);rebase(triangle.indexAddress);rebase(triangle.vertexAddress);
        }
    }
    RaytracingBuildCommand build{};build.destination=command.destination;build.inputs=input;
    if(header.pointerCount){
        const auto &range=plan->ranges.front();
        if(range.offset>payloadBytes||range.bytes>payloadBytes-range.offset||
            range.bytes!=header.pointerCount*sizeof(D3D12_RAYTRACING_INSTANCE_DESC))return false;
        build.instances=base+range.offset;
        serialized.identities=serialized.data.gpuAddress+sizeof(header);
        for(std::uint32_t i=0;i<input.count;++i){
            auto *pointer=bytes+sizeof(header)+std::uint64_t(i)*8;
            std::uint64_t address=0;std::memcpy(&address,pointer,sizeof(address));
            std::uint64_t identity=0;
            if(address){
                const auto source=resolveStructure(addresses,address,0,use);
                if(!source||address==command.destination)return false;
                const auto v=source->visualization();if(v&&!v->type)return false;
                identity=source->native.gpuResourceID._impl;
            }
            auto *instance=bytes+payload+range.offset+std::uint64_t(i)*sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
            std::memcpy(instance+56,&address,sizeof(address));std::memcpy(pointer,&identity,sizeof(identity));
        }
    }
    return this->build(build,geometry.data(),nullptr,addresses,encoder,table,storage,use,lifetimes,&serialized,resume);
}

bool NativeRaytracingKernels::copy(const RaytracingCopyCommand &command,BufferAddressIndex &addresses,
    id<MTL4ComputeCommandEncoder> encoder,id<MTL4ArgumentTable> table,NativeTransientStorage &storage,const ResourceUse &use,
    AccelerationVisualizations &lifetimes)
{
    if(command.reserved||command.mode>3||command.source==command.destination)return false;
    const auto source=resolveStructure(addresses,command.source,0,use);
    if(!source)return false;
    const auto visualization=source->visualization();
    if(command.mode==3){
        if(!visualization||(command.source&255)||(command.destination&255))return false;
        NSUInteger offset=0;
        const auto *destination=addresses.resolve(command.destination,visualization->serializedBytes,offset);
        if(!destination||destination->descriptorType!=UINT32_MAX||destination->transportAnchor||destination->queueCompletion||
            offset>destination->native.length||visualization->serializedBytes>destination->native.length-offset)return false;
        use(destination->native);
        lifetimes.push_back(visualization);
        const auto &v=*visualization;
        if(v.data)use(v.data);
        const auto pointers=v.type?0u:v.count;
        const auto metadataBytes=v.serializedPayload+8+v.geometry.size()*sizeof(RaytracingGeometryWire);
        auto metadata=storage.allocate(device_.native(),metadataBytes,16);
        if(!metadata.buffer)return false;
        use(metadata.buffer);
        auto *data=static_cast<std::byte *>(metadata.buffer.contents)+metadata.offset;
        SerializedAccelerationHeader header{};
        raytracingSerializationIdentifier(device_,header.identifier);
        header.serializedBytes=v.serializedBytes;header.pointerCount=pointers;
        std::memcpy(data,&header,sizeof(header));
        const RaytracingInputsWire inputs{v.type,v.flags,v.count,0};
        std::memcpy(data+sizeof(header)+std::uint64_t(pointers)*8,&inputs,sizeof(inputs));
        const std::uint32_t visualizationHeader[]={v.type,v.count};
        std::memcpy(data+v.serializedPayload,visualizationHeader,sizeof(visualizationHeader));
        if(!v.geometry.empty())std::memcpy(data+v.serializedPayload+8,v.geometry.data(),v.geometry.size()*sizeof(v.geometry[0]));
        if(!copyVisualizationBytes(metadata.buffer.gpuAddress+metadata.offset,command.destination,metadataBytes,
            encoder,table,storage,use))return false;
        auto end=metadataBytes-v.serializedPayload;
        for(const auto &range:v.ranges){
            if(range.offset<end||range.offset>v.bytes||range.bytes>v.bytes-range.offset)return false;
            const auto pad=range.offset-end;
            if(pad){
                auto zero=storage.allocate(device_.native(),pad,16);
                if(!zero.buffer)return false;
                use(zero.buffer);
                if(!copyVisualizationBytes(zero.buffer.gpuAddress+zero.offset,command.destination+v.serializedPayload+end,pad,
                    encoder,table,storage,use))return false;
            }
            if(!copyVisualizationBytes(v.dataAddress()+range.offset,command.destination+v.serializedPayload+range.offset,range.bytes,
                encoder,table,storage,use))return false;
            end=range.offset+range.bytes;
        }
        if(end!=v.bytes)return false;
        asBarrier(encoder,MTLStageDispatch,MTLStageDispatch);
        const SerializeHeaderParams params{command.source,command.destination,
            pointers?v.dataAddress()+v.ranges.front().offset:0,pointers};
        return dispatch(SerializeHeader,&params,sizeof(params),std::max(1u,pointers),encoder,table,storage,use);
    }
    if(command.mode==2){
        if(!visualization||(command.destination&255)||
            !bufferRange(addresses,command.destination,visualization->decodedBytes,use))return false;
        lifetimes.push_back(visualization);
        if(visualization->data)use(visualization->data);
        const auto metadataBytes=std::uint64_t(8)+visualization->decodedGeometry.size()*sizeof(RaytracingGeometryWire);
        auto metadata=storage.allocate(device_.native(),metadataBytes,16);
        if(!metadata.buffer)return false;
        use(metadata.buffer);
        auto *data=static_cast<std::byte *>(metadata.buffer.contents)+metadata.offset;
        const std::uint32_t header[]{visualization->type,visualization->count};
        std::memcpy(data,header,sizeof(header));
        for(std::size_t i=0;i<visualization->decodedGeometry.size();++i){
            auto geometry=visualization->decodedGeometry[i];
            auto rebase=[&](std::uint64_t &address){if(address)address+=command.destination;};
            if(geometry.type==1)rebase(geometry.aabbs.address);
            else{rebase(geometry.triangles.transform);rebase(geometry.triangles.indexAddress);rebase(geometry.triangles.vertexAddress);}
            std::memcpy(data+8+i*sizeof(geometry),&geometry,sizeof(geometry));
        }
        if(!copyVisualizationBytes(metadata.buffer.gpuAddress+metadata.offset,command.destination,metadataBytes,encoder,table,storage,use))return false;
        if(!visualization->type){
            for(const auto &range:visualization->ranges)
                if(!copyVisualizationBytes(visualization->dataAddress()+range.offset,command.destination+range.offset,
                    range.bytes,encoder,table,storage,use))return false;
        }else for(std::size_t i=0;i<visualization->geometry.size();++i){
            const auto &g=visualization->geometry[i];const auto &d=visualization->decodedGeometry[i];
            if(g.type==1){
                std::uint64_t bytes=0;
                if(!stridedBytes(g.aabbs.count,g.aabbs.stride,24,bytes))return false;
                if(bytes&&!copyVisualizationBytes(visualization->dataAddress()+g.aabbs.address,
                    command.destination+d.aabbs.address,bytes,encoder,table,storage,use))return false;
                continue;
            }
            const auto triangles=d.triangles.vertexCount/3;
            if(!triangles)continue;
            const auto &t=g.triangles;
            const auto format=trianglePositionFormat(accelerationVertexFormat(t.vertexFormat,std::uint32_t(t.vertexStride)));
            if(!format.bytes)return false;
            const auto address=[&](std::uint64_t offset){return offset?visualization->dataAddress()+offset:0;};
            const auto indexBytes=t.indexFormat==42?4u:t.indexFormat==57?2u:0u;
            const TrianglePositionParams params{address(t.vertexAddress),address(t.indexAddress),address(t.transform),
                command.destination+d.triangles.vertexAddress,std::uint32_t(t.vertexStride)?std::uint32_t(t.vertexStride):format.bytes,t.vertexCount,triangles,
                indexBytes,format.encoding,format.components,1,1};
            if(!dispatch(CaptureTrianglePositions,&params,sizeof(params),triangles,encoder,table,storage,use))return false;
        }
        return true;
    }
    const auto destination=resolveStructure(addresses,command.destination,0,use);
    if(!destination||source->native==destination->native)return false;
    auto contributions=pipeline(CopyContributions);
    if(!contributions)return false;
    const CopyAndCompactParams params{command.source,command.destination,destination->native.gpuResourceID._impl,destination->address};
    [encoder copyAndCompactAccelerationStructure:source->native toAccelerationStructure:destination->native];
    asBarrier(encoder,MTLStageAccelerationStructure,MTLStageDispatch);
    if(!dispatch(CopyHeader,&params,sizeof(params),1,encoder,table,storage,use))return false;
    asBarrier(encoder,MTLStageDispatch,MTLStageDispatch);
    [encoder setComputePipelineState:contributions];
    [encoder dispatchThreadgroupsWithIndirectBuffer:command.source+48 threadsPerThreadgroup:MTLSizeMake(32,1,1)];
    destination->setVisualization(visualization);
    return true;
}

}
