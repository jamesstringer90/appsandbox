#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

struct AccelerationHeader {
    ulong resource,contributions,originalSize,compactedSize,instances,alignment;
    uint groups[3];
    uint reserved;
};
static_assert(sizeof(AccelerationHeader)==64,"AccelerationHeader layout");

struct InitializeArgs {
    device AccelerationHeader *header;
    ulong resource,size,instances,address,alignment;
};

kernel void InitialiseBVHKernel(constant InitializeArgs *records [[buffer(3)]],uint index [[thread_position_in_grid]])
{
    constant auto &args=records[index];
    device auto &out=*args.header;
    out.resource=args.resource;
    out.originalSize=out.compactedSize=args.size;
    out.instances=args.instances;
    out.contributions=args.instances?args.address+args.size:0;
    out.groups[0]=(uint(args.instances)+31u)>>5;
    out.groups[1]=out.groups[2]=1;
    out.alignment=args.alignment;
}

struct SizeArgs {
    constant AccelerationHeader *header;
    device ulong *compacted,*current,*serialized,*pointerCount,*visualization;
    ulong visualizationBytes,serializedBytes,serializedPointerCount;
};

static ulong accelerationCurrentSize(constant AccelerationHeader &header)
{
    return (max(header.originalSize,header.compactedSize)+header.alignment+319+4*header.instances)&~255ul;
}

kernel void WriteSizes(constant SizeArgs *records [[buffer(3)]],uint index [[thread_position_in_grid]])
{
    constant auto &args=records[index];
    constant auto &header=*args.header;
    const ulong extra=header.alignment+319+4*header.instances;
    if(args.compacted)*args.compacted=(header.compactedSize+extra)&~255ul;
    const ulong size=accelerationCurrentSize(header);
    if(args.current)*args.current=size;
    if(args.serialized)*args.serialized=args.serializedBytes;
    if(args.pointerCount)*args.pointerCount=args.serializedPointerCount;
    if(args.visualization)*args.visualization=args.visualizationBytes;
}

struct CompactArgs {
    constant AccelerationHeader *source;
    device AccelerationHeader *destination;
    ulong identity,address;
};

kernel void CopyAndCompactHeaderKernel(constant CompactArgs &args [[buffer(3)]])
{
    const auto previous=*args.source;
    device auto &out=*args.destination;
    out=previous;
    out.resource=args.identity;
    out.originalSize=previous.compactedSize;
    out.contributions=previous.instances?args.address+previous.compactedSize:0;
}

kernel void CopyAndCompactInstanceContributionsKernel(constant CompactArgs &args [[buffer(3)]],
    uint index [[thread_position_in_grid]])
{
    constant auto &source=*args.source;
    if(index>=source.instances)return;
    auto from=reinterpret_cast<constant const uint *>(source.contributions);
    auto to=reinterpret_cast<device uint *>(args.address+source.compactedSize);
    to[index]=from[index];
}

struct DxrInstance {
    float transform[12];
    uint maskAndId,flagsAndContribution;
    ulong acceleration;
};
static_assert(sizeof(DxrInstance)==64,"DxrInstance layout");
struct SerializeAccelerationHeaderArgs {
    constant AccelerationHeader *source;
    device ulong *destination;
    constant DxrInstance *instances;
    ulong pointerCount;
};
kernel void SerializeAccelerationHeader(constant SerializeAccelerationHeaderArgs &args [[buffer(3)]],
    uint index [[thread_position_in_grid]])
{
    if(!index)args.destination[5]=accelerationCurrentSize(*args.source);
    if(index<args.pointerCount)args.destination[7+index]=args.instances[index].acceleration;
}
struct NativeInstance {
    float transform[12];
    uint options,mask,tableOffset,userId;
    ulong acceleration;
};
static_assert(sizeof(NativeInstance)==72,"NativeInstance layout");

static constant DxrInstance &instanceAt(bool indirect,constant DxrInstance *source,
    constant ulong *pointers,uint index)
{
    return indirect?*reinterpret_cast<constant DxrInstance *>(pointers[index]):source[index];
}

struct ContributionArgs {
    ulong indirect;
    constant DxrInstance *source;
    constant ulong *pointers;
    device uint *destination;
};

kernel void MapInstanceContributions(constant ContributionArgs &args [[buffer(3)]],uint index [[thread_position_in_grid]])
{
    args.destination[index]=instanceAt(args.indirect!=0,args.source,args.pointers,index).flagsAndContribution&0xffffff;
}

struct RemapArgs {
    ulong flags;
    constant DxrInstance *source;
    constant ulong *pointers;
    device NativeInstance *destination;
    ulong emulateHitGroups,nullResource;
    device DxrInstance *visualization;
    constant ulong *identities;
};

kernel void MapDXRInstanceDescsToMetalInstanceDescs(constant RemapArgs &args [[buffer(3)]],
    uint index [[thread_position_in_grid]])
{
    constant auto &input=instanceAt((args.flags&255)!=0,args.source,args.pointers,index);
    if(args.visualization){
        device auto &snapshot=args.visualization[index];
        for(uint i=0;i<12;++i)snapshot.transform[i]=input.transform[i];
        snapshot.maskAndId=input.maskAndId;snapshot.flagsAndContribution=input.flagsAndContribution;
        snapshot.acceleration=input.acceleration;
    }
    device auto &output=args.destination[index];
    const bool rowMajor=(args.flags&0xff00)!=0;
    for(uint i=0;i<12;++i)
        output.transform[i]=input.transform[rowMajor?i:(i%3)*4+i/3];
    output.options=(input.flagsAndContribution>>24)&15;
    output.mask=input.maskAndId>>24;
    output.tableOffset=uint(args.emulateHitGroups)?0:input.flagsAndContribution&0xffffff;
    output.userId=input.maskAndId&0xffffff;
    ulong resource=0;
    if(args.identities)resource=args.identities[index];
    else {
        const auto header=reinterpret_cast<constant AccelerationHeader *>(input.acceleration);
        resource=header?header->resource:0;
    }
    output.acceleration=resource?resource:args.nullResource;
}

struct VisualizationCopyArgs {
    constant uchar *source;
    device uchar *destination;
    ulong bytes;
};

kernel void CopyAccelerationVisualizationBytes(constant VisualizationCopyArgs &args [[buffer(3)]],
    uint index [[thread_position_in_grid]])
{
    const ulong offset=ulong(index)*16;
    if(offset>=args.bytes)return;
    if(((ulong(args.source)|ulong(args.destination))&15)==0&&args.bytes-offset>=16){
        const auto value=*reinterpret_cast<constant uint4 *>(args.source+offset);
        *reinterpret_cast<device uint4 *>(args.destination+offset)=value;
    }else for(ulong i=0;i<min(16ul,args.bytes-offset);++i)args.destination[offset+i]=args.source[offset+i];
}

struct RayGroupArgs {
    ulong descriptor[13];
    ulong root,resources,samplers,visible,intersection,intersectionTables;
    uint groups[3],info0,info1,reserved;
    ulong infoAddress;
};
static_assert(sizeof(RayGroupArgs)==184,"RayGroupArgs layout");

struct PatchArgs {
    constant uchar *source;
    device RayGroupArgs *destination;
    uint stride;
    uint mode;
    ulong commands;
    uint firstCommand,raygenCount;
    ulong raygenInfo;
};

kernel void patchExecuteIndirectDispatchRays(constant PatchArgs &args [[buffer(3)]],uint index [[thread_position_in_grid]])
{
    auto source=reinterpret_cast<constant ulong *>(args.source+uint(index*args.stride));
    device auto &output=args.destination[index];
    for(uint i=0;i<13;++i)output.descriptor[i]=source[i];
    auto size=reinterpret_cast<constant uint *>(source)+22;
    output.groups[0]=(size[0]+31u)>>5;
    output.groups[1]=size[1];
    output.groups[2]=size[2];
}

struct RayRecordLayout {
    ulong identifier[4];
    uint publicBytes,firstMapping,mappingCount,reserved;
};
struct RayRecordMetadataMapping {
    uint source,target,descriptorCount,metadataStride;
    ulong descriptorBase,metadataBase,metadataSize;
    uint deferredIndex,reserved;
};
struct ProjectShaderTableArgs {
    device const uchar *source;
    device uchar *destination;
    device ulong *deferred;
    constant RayRecordLayout *layouts;
    constant RayRecordMetadataMapping *mappings;
    ulong sourceBytes,sourceStride,destinationStride;
    uint layoutCount,deferredCount;
};
static_assert(sizeof(RayRecordLayout)==48&&sizeof(RayRecordMetadataMapping)==48,"Shader record layout");

kernel void ProjectRayShaderTable(constant ProjectShaderTableArgs &args [[buffer(3)]],
    uint index [[thread_position_in_grid]])
{
    const ulong sourceOffset=ulong(index)*args.sourceStride,destinationOffset=ulong(index)*args.destinationStride;
    auto output=reinterpret_cast<device ulong *>(args.destination+destinationOffset);
    for(ulong j=0;j<args.destinationStride/8;++j)output[j]=0;
    if(sourceOffset>=args.sourceBytes)return;
    const ulong available=min(args.sourceStride,args.sourceBytes-sourceOffset);
    if(available<32)return;
    auto input=reinterpret_cast<device const ulong *>(args.source+sourceOffset);
    uint selected=args.layoutCount,low=0,high=args.layoutCount;
    while(low<high){
        const uint middle=low+(high-low)/2;
        constant auto &id=args.layouts[middle].identifier;
        int order=0;
        for(uint j=0;j<4;++j)if(input[j]!=id[j]){
            order=input[j]<id[j]?-1:1;break;
        }
        if(!order){selected=middle;break;}
        if(order<0)high=middle;
        else low=middle+1;
    }
    if(selected==args.layoutCount)return;
    constant auto &layout=args.layouts[selected];
    if(layout.publicBytes>available)return;
    for(ulong j=0;j<available/8;++j)output[j]=input[j];
    for(ulong j=available&~7ul;j<available;++j)
        args.destination[destinationOffset+j]=args.source[sourceOffset+j];
    for(uint i=0;i<layout.mappingCount;++i){
        constant auto &mapping=args.mappings[layout.firstMapping+i];
        const ulong address=input[mapping.source/8];
        ulong result=0;
        if(mapping.metadataBase&&address>=mapping.descriptorBase){
            const ulong offset=address-mapping.descriptorBase,slot=offset/24;
            if(offset%24==0&&slot<mapping.descriptorCount){
                if(mapping.deferredIndex==0xffffffffu)result=mapping.metadataBase+offset;
                else{
                    const ulong delta=slot*mapping.metadataStride;
                    if(delta<mapping.metadataSize){
                        auto record=args.deferred+(ulong(index)*args.deferredCount+mapping.deferredIndex)*3;
                        record[0]=mapping.metadataBase+delta;record[1]=0;record[2]=mapping.metadataSize-delta;
                        result=ulong(record);
                    }
                }
            }
        }
        output[mapping.target/8]=result;
    }
}

struct RaygenArguments;
using RaygenFunction=void(constant uchar *,constant uchar *,constant uchar *,constant uchar *,
    constant RaygenArguments *,uint3);

struct RaygenArguments {
    ulong rays[13];
    constant uchar *root;
    constant uchar *resources;
    constant uchar *samplers;
    visible_function_table<RaygenFunction> visible;
    intersection_function_table<> intersection;
    ulong intersectionTables;
};
static_assert(sizeof(RaygenArguments)==152,"RaygenArguments layout");

kernel void RaygenIndirection(constant RaygenArguments &args [[buffer(3)]],uint3 index [[thread_position_in_grid]])
{
    auto shader=reinterpret_cast<constant ulong *>(args.rays[0]);
    const uint handle=uint(shader[1]);
    const auto descriptor=reinterpret_cast<constant uint *>(args.rays);
    if(!handle||handle>=args.visible.size()||any(index>uint3(descriptor[22],descriptor[23],descriptor[24])))return;
    [[function_groups("rayGen")]] args.visible[handle](args.root,reinterpret_cast<constant uchar *>(shader),
        args.resources,args.samplers,&args,index);
}
