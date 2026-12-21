#include "shader-compiler.h"
#include "native-shader-cache-identity.h"
#include "metal-state-conversions.h"
#include <xxhash.h>
#include "native-utility-library.h"
#define BOOL ASBWindowsBOOL
#include "native-format-record.h"
#undef BOOL
#include <algorithm>
#include <CommonCrypto/CommonDigest.h>
#include <optional>
#include <cctype>
#include <array>
#include <cstring>
#include <vector>
#include <cstdio>
#include <string_view>
#include <unordered_map>
#include <new>

// These are actual exported entry points of the unchanged Apple converter.
extern "C" void IRCompilerSetStreamOutEnabled(IRCompiler *,bool);
extern "C" void IRCompilerSetStripCutIndex(IRCompiler *,IRStripCutIndex);
extern "C" void IRCompilerSetTessellationEnabled(IRCompiler *,bool);
extern "C" void IRCompilerSetHasGeometryShader(IRCompiler *,bool);
extern "C" void IRCompilerSetTessellatorOutputPrimitive(IRCompiler *,IRTessellatorOutputPrimitive);
extern "C" void IRCompilerSetVertexViewportIndexID(IRCompiler *,std::int32_t);
extern "C" void IRCompilerSetVertexRenderTargetIndexID(IRCompiler *,std::int32_t);
extern void IRCompilerSupportUnAlignedTypedBuffers(IRCompiler *,bool);
extern void IRCompilerSupportRGB32TypedBuffers(IRCompiler *,bool);
extern void IRCompilerSupportGloballyCoherent(IRCompiler *,bool);
extern void IRCompilerUnsafePositionInvariance(IRCompiler *,bool);
enum DXIL2AIRYieldMode : unsigned int;
extern void IRCompilerEnableShaderDetection(IRCompiler *,bool);
extern void IRCompilerEnableYield(IRCompiler *,bool,DXIL2AIRYieldMode,unsigned short,unsigned short);
extern void IRCompilerEnableGOSPayloadReadWA(IRCompiler *,bool);
extern void IRCompilerPatchFloatToUnorm(IRCompiler *,bool);
extern void IRCompilerEnableFP64Emulation(IRCompiler *,bool);
extern "C" void IRCompilerAppendShaderIDToEntryPointName(IRCompiler *,bool);
extern "C" void IRCompilerSetNodeShaderDescriptors(IRCompiler *,const void *);
extern "C" void IRCompilerSetNodeShaderDescriptorOverrides(IRCompiler *,const void *);
extern void IRCompilerSetShaderID(IRCompiler *,const std::string &);
extern "C" void IRCompilerSetDebugRTArguments(IRCompiler *,bool,bool,bool,bool,bool,bool,bool,bool);
extern IRObject *IRObjectCreateFromDXIL(const char *,std::size_t);
extern IRObject *IRCompilerAllocCompileAndLink(IRCompiler *,const std::vector<std::string> &,const IRObject *,IRError **);
extern void IRCompilerSetTargetTriple(IRCompiler *,const char *);
extern void IRCompilerSetUnorm8RTMask(IRCompiler *,std::uint8_t);
extern bool MTLPixelFormatNeedsFloat2UnormBias(MTLPixelFormat);
struct D3DMStreamOutDesc {
    struct Entry { std::uint32_t stream,index,start,count,slot; } entries[31];
    std::uint32_t entryCount,strides[4],strideCount,rasterizedStream;
    const char *names[31];
};
static_assert(offsetof(D3DMStreamOutDesc,entryCount)==0x26c);
static_assert(offsetof(D3DMStreamOutDesc,strides)==0x270);
static_assert(offsetof(D3DMStreamOutDesc,strideCount)==0x280);
static_assert(offsetof(D3DMStreamOutDesc,rasterizedStream)==0x284);
static_assert(offsetof(D3DMStreamOutDesc,names)==0x288);
extern bool IRCreateStreamOutFunction(const IRCompiler *,IRMetalLibBinary *,const IRShaderReflection *,const D3DMStreamOutDesc &);

class NodeShaderDescriptor;
struct ShaderBytecode {
    const std::uint8_t *data;
    std::uint32_t bytes;
    std::uint8_t kind;
    std::uint8_t reserved[3]{};
};
struct WorkGraphCompilerOverrides;
struct DXIL2AIRCompilerSettings {
    std::array<std::uint8_t,0xe0> prefix{};
    std::string shaderId;
    std::uint32_t flags=0,minimumFamily=0x3ee;
    std::string target="air64-apple-macosx15.0.0";
    std::uint32_t shaderIndex=UINT32_MAX,options=0;
    std::uint64_t reserved=0;
    const WorkGraphCompilerOverrides *overrides=nullptr;
    std::uint64_t tail=0;
};
class alignas(16) DXIL2AIR {
    std::byte storage[0x130];
public:
    DXIL2AIR() noexcept;
    DXIL2AIR(const ShaderBytecode &,const DXIL2AIRCompilerSettings &);
    ~DXIL2AIR() noexcept;
    DXIL2AIR(const DXIL2AIR &)=delete;
    DXIL2AIR &operator=(const DXIL2AIR &)=delete;
    static bool getNodeShaderDescriptorsForLibraries(std::vector<DXIL2AIR> &,
        std::vector<std::shared_ptr<NodeShaderDescriptor>> &,
        std::vector<std::vector<std::shared_ptr<NodeShaderDescriptor>>> &);
};
static_assert(sizeof(ShaderBytecode)==16&&offsetof(ShaderBytecode,kind)==0xc);
static_assert(sizeof(DXIL2AIR)==0x130&&offsetof(DXIL2AIRCompilerSettings,shaderId)==0xe0&&
    offsetof(DXIL2AIRCompilerSettings,target)==0x100&&offsetof(DXIL2AIRCompilerSettings,overrides)==0x128&&
    sizeof(DXIL2AIRCompilerSettings)==0x138);

extern "C" XXH128_hash_t asb_shader_bytecode_hash128(const char *,unsigned);

namespace {
struct NativeWorkGraphNodeID {
    const char16_t *name;
    std::uint32_t arrayIndex;
};
struct NativeWorkGraphOutputOverride {
    std::uint32_t outputIndex;
    const NativeWorkGraphNodeID *name;
    const std::uint32_t *allowSparse,*maxRecords,*sharedRecords;
};
struct NativeWorkGraphCommonOverride {
    const std::uint32_t *localRoot,*programEntry;
    const NativeWorkGraphNodeID *name,*shareInput;
    std::uint32_t outputCount;
    const NativeWorkGraphOutputOverride *outputs;
};
struct NativeWorkGraphNodeOverride {
    std::uint32_t type=0;
    const char16_t *shader=nullptr;
    std::uint32_t overridesType=4;
    const NativeWorkGraphCommonOverride *overrides=nullptr;
};
static_assert(sizeof(NativeWorkGraphNodeID)==16&&sizeof(NativeWorkGraphOutputOverride)==40&&
    sizeof(NativeWorkGraphCommonOverride)==48&&offsetof(NativeWorkGraphCommonOverride,name)==0x10&&
    sizeof(NativeWorkGraphNodeOverride)==32&&offsetof(NativeWorkGraphNodeOverride,overridesType)==0x10);
using ExportRenames=std::unordered_map<std::u16string,std::u16string>;
using ExplicitNodes=std::vector<NativeWorkGraphNodeOverride *>;
}
struct WorkGraphCompilerOverrides {
    ExportRenames *renames;
    ExplicitNodes *nodes;
};

std::uint32_t GetFinalSampleMask(std::uint32_t samples,std::uint32_t requested)
{
    if(samples>=32)return requested;
    const auto active=(1u<<std::max(samples,1u))-1;
    const auto masked=requested&active;
    return masked==active?UINT32_MAX:masked;
}

namespace asb {
NativeWorkGraphMetadata::~NativeWorkGraphMetadata()
{
    for(auto pipeline:pipelines)[pipeline release];
    for(auto pipeline:scheduler)[pipeline release];
    for(auto pipeline:multiInput)[pipeline release];
    for(auto pipeline:sharedInput)[pipeline release];
    for(auto pipeline:trackedInput)[pipeline release];
    [projectedPopulator release];
}


namespace {
bool utf16Name(const std::string &source,std::u16string &result)
{
    auto value=[NSString stringWithUTF8String:source.c_str()];
    if(!value||!value.length)return false;
    result.resize(value.length);
    [value getCharacters:reinterpret_cast<unichar *>(result.data()) range:NSMakeRange(0,value.length)];
    return true;
}
struct WorkGraphNativeOverrides {
    struct Node {
        std::u16string name,shader;
        NativeWorkGraphNodeID id{};
        std::uint32_t entry=0;
        NativeWorkGraphCommonOverride common{};
        NativeWorkGraphNodeOverride override{};
        std::vector<std::u16string> outputNames;
        std::vector<NativeWorkGraphNodeID> outputIDs;
        std::vector<std::uint32_t> outputSparse;
        std::vector<NativeWorkGraphOutputOverride> outputOverrides;
    };
    std::vector<Node> nodes;
    ExplicitNodes pointers;
    bool initialize(const WorkGraphDefinition &graph)
    {
        nodes.resize(graph.nodes.size());pointers.reserve(nodes.size());
        for(std::size_t i=0;i<nodes.size();++i){
            const auto &source=graph.nodes[i];auto &node=nodes[i];
            if(!utf16Name(source.name,node.name)||!utf16Name(source.shader,node.shader))return false;
            node.id={node.name.c_str(),source.wire.arrayIndex};
        }
        for(std::size_t i=0;i<nodes.size();++i){
            const auto &source=graph.nodes[i];auto &node=nodes[i];const auto &w=source.wire;
            node.entry=(w.fields&WorkGraphProgramEntry)!=0;
            node.common.localRoot=w.fields&WorkGraphLocalRoot?&w.localRootIndex:nullptr;
            node.common.programEntry=&node.entry;node.common.name=&node.id;
            if(w.sharedInputIndex!=UINT32_MAX){
                if(w.sharedInputIndex>=nodes.size())return false;
                node.common.shareInput=&nodes[w.sharedInputIndex].id;
            }
            const auto count=source.outputs.size();
            node.outputNames.resize(count);node.outputIDs.resize(count);
            node.outputSparse.resize(count);node.outputOverrides.resize(count);
            for(std::size_t j=0;j<count;++j){
                const auto &output=source.outputs[j];const auto &v=output.wire;
                if(!utf16Name(output.name,node.outputNames[j]))return false;
                node.outputIDs[j]={node.outputNames[j].c_str(),v.arrayIndex};
                node.outputSparse[j]=(v.fields&WorkGraphSparseNodes)!=0;
                node.outputOverrides[j]={v.outputIndex,&node.outputIDs[j],&node.outputSparse[j],
                    v.fields&WorkGraphMaxRecords?&v.maxRecords:nullptr,
                    v.fields&WorkGraphSharedRecords?&v.sharedRecordsIndex:nullptr};
            }
            node.common.outputCount=static_cast<std::uint32_t>(count);
            node.common.outputs=node.outputOverrides.data();
            node.override.shader=node.shader.c_str();node.override.overrides=&node.common;
            pointers.push_back(&node.override);
        }
        return true;
    }
};
void initializeGraphSettings(DXIL2AIRCompilerSettings &settings,const WorkGraphCompilerOverrides &overrides)
{
    const auto set=[&](std::size_t offset,std::uint64_t value,std::size_t bytes){
        std::memcpy(settings.prefix.data()+offset,&value,bytes);
    };
    set(0x1c,UINT64_C(0x0100010100000000),8);
    set(0x68,1,1);set(0x88,UINT64_MAX,8);
    set(0xa0,0x7fffffff,8);set(0xa8,0x7fff,8);
    set(0xb0,UINT64_MAX,8);set(0xb8,0x703f,8);
    set(0xc4,UINT64_C(0x0000000100000001),8);
    set(0xcc,UINT64_C(0x00000000ffffffff),8);set(0xd4,0x0100,2);
    settings.overrides=&overrides;
}
}

id<MTLComputePipelineState> newGraphComputePipeline(id<MTLDevice> device,id<MTLLibrary> library,
    NSString *name,bool indirect)
{
    if(!library||!name)return nil;
    auto function=[library newFunctionWithName:name];
    if(!function)return nil;
    NSError *error=nil;
    id<MTLComputePipelineState> pipeline=nil;
    if(indirect){
        auto desc=[MTLComputePipelineDescriptor new];
        desc.computeFunction=function;desc.supportIndirectCommandBuffers=YES;
        pipeline=[device newComputePipelineStateWithDescriptor:desc options:MTLPipelineOptionNone
            reflection:nil error:&error];
        [desc release];
    }else pipeline=[device newComputePipelineStateWithFunction:function error:&error];
    [function release];
    if(error)NSLog(@"ASB work graph pipeline %@: %@",name,error);
    return pipeline;
}

static void configureCompiler(IRCompiler *,const MetalDevice &,const ShaderCompileSettings &,bool);
static constexpr auto workGraphShaderStage=static_cast<IRShaderStage>(0x11);

std::shared_ptr<NativeWorkGraphMetadata> compileWorkGraph(const MetalDevice &device,const WorkGraphDefinition &graph,
    const std::vector<WorkGraphLibraryInput> &input,const std::vector<WorkGraphNodeBindings> &bindings,
    std::uint32_t &converterError)
{
    converterError=0;
    if(bindings.size()!=graph.nodes.size())return {};
    WorkGraphNativeOverrides explicitNodes;
    if(!explicitNodes.initialize(graph))return {};
    std::vector<ExportRenames> renames(input.size());
    std::vector<WorkGraphCompilerOverrides> overrides(input.size());
    std::vector<DXIL2AIR> engines(input.size());
    for(std::size_t i=0;i<input.size();++i){
        const auto &library=input[i];
        if(!library.bytecode||!library.bytes||library.bytes>UINT32_MAX)return {};
        for(const auto &entry:library.exports){
            std::u16string name,source;
            if(!utf16Name(entry.first,name)||!utf16Name(entry.second,source)||
                !renames[i].emplace(std::move(name),std::move(source)).second)return {};
        }
        overrides[i]={&renames[i],&explicitNodes.pointers};
        DXIL2AIRCompilerSettings settings;
        initializeGraphSettings(settings,overrides[i]);
        const ShaderBytecode bytecode{library.bytecode,static_cast<std::uint32_t>(library.bytes),2};
        auto &engine=engines[i];
        engine.~DXIL2AIR();
        try{::new(static_cast<void *>(&engine)) DXIL2AIR(bytecode,settings);}
        catch(...){::new(static_cast<void *>(&engine)) DXIL2AIR();throw;}
    }
    auto result=std::make_shared<NativeWorkGraphMetadata>();
    result->libraries.resize(input.size());
    if(!DXIL2AIR::getNodeShaderDescriptorsForLibraries(engines,result->descriptors,result->libraries))return {};
    for(const auto &node:explicitNodes.nodes){
        std::shared_ptr<NodeShaderDescriptor> found;
        for(const auto &descriptor:result->descriptors){
            if(!descriptor)return {};
            const auto *bytes=reinterpret_cast<const std::byte *>(descriptor.get());
            std::uint32_t index=0;std::memcpy(&index,bytes+0x38,sizeof(index));
            const auto &name=*reinterpret_cast<const std::u16string *>(bytes+0x40);
            if(index==node.id.arrayIndex&&name==node.name){
                if(found&&found!=descriptor)return {};
                found=descriptor;
            }
        }
        if(!found)return {};
        result->nodes.push_back(std::move(found));
    }
    const auto nativeOrdinal=[](const auto &node){
        std::uint32_t ordinal=0;
        std::memcpy(&ordinal,reinterpret_cast<const std::byte *>(node.get())+0x30,sizeof(ordinal));
        return ordinal;
    };
    auto compilerDescriptors=result->nodes;
    std::stable_sort(compilerDescriptors.begin(),compilerDescriptors.end(),[&](const auto &a,const auto &b){
        return nativeOrdinal(a)<nativeOrdinal(b);
    });
    for(std::size_t i=1;i<compilerDescriptors.size();++i)
        if(nativeOrdinal(compilerDescriptors[i-1])==nativeOrdinal(compilerDescriptors[i]))return {};
    for(std::uint32_t i=0;i<compilerDescriptors.size();++i)
        if(nativeOrdinal(compilerDescriptors[i])!=i)
            std::memcpy(reinterpret_cast<std::byte *>(compilerDescriptors[i].get())+0x30,&i,sizeof(i));
    result->pipelines.resize(result->nodes.size(),nil);
    result->properties.resize(result->nodes.size());
    std::vector<std::optional<std::uint32_t>> outputArrayBases(result->nodes.size());
    for(std::size_t i=0;i<result->nodes.size();++i){
        const auto &node=result->nodes[i];
        std::size_t libraryIndex=input.size();
        for(std::size_t j=0;j<result->libraries.size();++j){
            const auto &library=result->libraries[j];
            if(std::find(library.begin(),library.end(),node)!=library.end()){
                if(libraryIndex!=input.size())return {};
                libraryIndex=j;
            }
        }
        if(libraryIndex==input.size())return {};
        const auto &source=input[libraryIndex];
        const auto *bytes=reinterpret_cast<const std::byte *>(node.get());
        auto &properties=result->properties[i];
        if(graph.nodes[i].wire.launch==3)properties.threadgroup[0]=properties.threadgroup[1]=properties.threadgroup[2]=1;
        else{
            std::uint8_t present=0;std::memcpy(&present,bytes+0xb4,sizeof(present));
            if(!present)return {};
            std::memcpy(properties.threadgroup,bytes+0xa8,sizeof(properties.threadgroup));
            if(!properties.threadgroup[0]||!properties.threadgroup[1]||!properties.threadgroup[2])return {};
        }
        const auto word=[&](std::size_t offset){std::uint32_t value=0;std::memcpy(&value,bytes+offset,4);return value;};
        const auto flag=[&](std::size_t offset){return std::to_integer<std::uint8_t>(bytes[offset])!=0;};
        properties.ordinal=word(0x30);
        properties.recordBytes=word(0xd0);
        const auto &nodeWire=graph.nodes[i].wire;
        if((graph.wire.flags&WorkGraphProjectedRecords)&&nodeWire.inputRecordBytes){
            const auto offset=(std::uint64_t(nodeWire.inputRecordBytes)+3)&~UINT64_C(3);
            const bool counter=(nodeWire.inputFlags&0x100u)!=0;
            const auto index=offset+(counter?4:0);
            if(index+4>properties.recordBytes||properties.recordBytes%4)return {};
            properties.recordIndexOffset=static_cast<std::uint32_t>(index);
            if(counter&&nodeWire.launch==1&&std::find(graph.entries.begin(),graph.entries.end(),i)==graph.entries.end())
                properties.trackingCounterOffset=static_cast<std::uint32_t>(offset);
        }else if(properties.recordBytes!=nodeWire.inputRecordBytes)return {};
        properties.recursive=flag(0x148);
        if(properties.recursive){
            properties.recursionDepth=word(0x134);
            std::memcpy(&properties.recursionOutput,bytes+0x140,sizeof(properties.recursionOutput));
        }
        if(graph.nodes[i].wire.launch==1){
            const auto &wire=graph.nodes[i].wire;
            if(wire.fields&WorkGraphDispatchGrid){
                properties.dynamicGrid=false;
                std::copy_n(wire.dispatchGrid,3,properties.grid);
            }else if(wire.fields&WorkGraphMaxDispatchGrid){
                properties.dynamicGrid=true;
                std::copy_n(wire.maxDispatchGrid,3,properties.grid);
            }else{
                properties.dynamicGrid=flag(0xe0);
                std::memcpy(properties.grid,bytes+(properties.dynamicGrid?0x88:0x98),sizeof(properties.grid));
            }
            if(properties.dynamicGrid){
                if(!flag(0xe0))return {};
                properties.gridElements=word(0xd8);
                properties.gridOffset=word(0xd4);
                properties.gridElementSize=word(0xdc);
            }
        }else if(graph.nodes[i].wire.launch==2)properties.maxRecords=word(0xcc);
        const std::byte *begin=nullptr,*end=nullptr;
        std::memcpy(&begin,bytes+0xe8,sizeof(begin));std::memcpy(&end,bytes+0xf0,sizeof(end));
        const auto extent=reinterpret_cast<std::uintptr_t>(end)-reinterpret_cast<std::uintptr_t>(begin);
        if(extent%0x40||extent/0x40!=graph.nodes[i].outputs.size())return {};
        for(std::size_t j=0;j<extent/0x40;++j){
            const auto *record=begin+j*0x40;
            NativeWorkGraphNode::Output output{};
            std::memcpy(&output.maxRecords,record,sizeof(output.maxRecords));
            const NodeShaderDescriptor *const *first=nullptr,*const *last=nullptr;
            std::memcpy(&first,record+0x20,sizeof(first));std::memcpy(&last,record+0x28,sizeof(last));
            auto count=(reinterpret_cast<std::uintptr_t>(last)-reinterpret_cast<std::uintptr_t>(first))/sizeof(*first);
            if(count>result->nodes.size())return {};
            for(std::size_t k=0;k<count;++k){
                const auto target=std::find_if(result->nodes.begin(),result->nodes.end(),
                    [&](const auto &value){return value.get()==first[k];});
                if(target==result->nodes.end())return {};
                output.targets.push_back(static_cast<std::uint32_t>(target-result->nodes.begin()));
            }
            const auto &wire=graph.nodes[i].outputs[j].wire;
            if(!output.targets.empty()&&(wire.arraySize!=1||(wire.fields&WorkGraphSparseNodes))){
                const auto target=*std::min_element(output.targets.begin(),output.targets.end(),[&](auto a,auto b){
                    return graph.nodes[a].wire.arrayIndex<graph.nodes[b].wire.arrayIndex;
                });
                if(wire.arrayIndex>graph.nodes[target].wire.arrayIndex)return {};
                auto &base=outputArrayBases[target];
                if(base&&*base!=wire.arrayIndex)return {};
                base=wire.arrayIndex;
            }
            properties.outputs.push_back(std::move(output));
        }
        const auto &functionName=*reinterpret_cast<const std::u16string *>(bytes+0x58);
        if(functionName.empty())return {};
        auto name=[NSString stringWithCharacters:reinterpret_cast<const unichar *>(functionName.data())
            length:functionName.size()];
        const char *entry=name.UTF8String;
        if(!entry||!*entry)return {};
        const auto &binding=bindings[i];
        ShaderCompileSettings settings{workGraphShaderStage,IRGPUFamilyApple10,binding.globalRoot,entry,
            nativeCompilerCompatibility(device.native())};
        std::unique_ptr<IRCompiler,decltype(&IRCompilerDestroy)> compiler(IRCompilerCreate(),IRCompilerDestroy);
        if(!compiler)return {};
        configureCompiler(compiler.get(),device,settings,false);
        IRCompilerSetGlobalRootSignature(compiler.get(),binding.globalRoot);
        if(binding.localRoot)IRCompilerSetLocalRootSignature(compiler.get(),binding.localRoot);
        IRCompilerIgnoreRootSignature(compiler.get(),true);
        IRCompilerSetNodeShaderDescriptors(compiler.get(),&compilerDescriptors);
        IRCompilerSetNodeShaderDescriptorOverrides(compiler.get(),&overrides[libraryIndex]);
        IRCompilerAppendShaderIDToEntryPointName(compiler.get(),false);
        using ShaderObject=std::unique_ptr<IRObject,decltype(&IRObjectDestroy)>;
        ShaderObject shader(IRObjectCreateFromDXIL(reinterpret_cast<const char *>(source.bytecode),source.bytes),
            IRObjectDestroy);
        if(!shader)return {};
        IRError *error=nullptr;
        ShaderObject compiled(IRCompilerAllocCompileAndLink(compiler.get(),std::vector<std::string>{entry},
            shader.get(),&error),IRObjectDestroy);
        if(error){
            converterError=IRErrorGetCode(error);
            if(!compiled)NSLog(@"ASB work graph node %@ converter error %u",name,converterError);
            IRErrorDestroy(error);
        }
        if(!compiled)return {};
        std::unique_ptr<IRMetalLibBinary,decltype(&IRMetalLibBinaryDestroy)> binary(
            IRMetalLibBinaryCreate(),IRMetalLibBinaryDestroy);
        if(!binary||!IRObjectGetMetalLibBinary(compiled.get(),workGraphShaderStage,binary.get()))return {};
        auto data=IRMetalLibGetBytecodeData(binary.get());
        NSError *nativeError=nil;
        auto library=data?[device.native() newLibraryWithData:data error:&nativeError]:nil;
        if(!library){if(nativeError)NSLog(@"ASB work graph node library: %@",nativeError);return {};}
        auto pipeline=newGraphComputePipeline(device.native(),library,name,true);
        [library release];
        if(!pipeline)return {};
        result->pipelines[i]=pipeline;
    }
    for(std::size_t i=0;i<result->properties.size();++i)
        result->properties[i].arrayBase=outputArrayBases[i].value_or(graph.nodes[i].wire.arrayIndex);
    auto utility=newNativeUtilityLibrary(device.native());
    if(!utility)return {};
    NSString *names[]={@"WorkGraphGPUScheduler",@"WorkGraphsGPUSchedulerPopulateEntryPointRecords",
        @"WorkGraphsGPUSchedulerParseNodeGPUInput",@"WorkGraphsGPUSchedulerParseMultiNodeGPUInput"};
    for(unsigned i=0;i<result->scheduler.size();++i){
        result->scheduler[i]=newGraphComputePipeline(device.native(),utility,names[i],i==1);
        if(!result->scheduler[i]){[utility release];return {};}
    }
    [utility release];
    const bool sharedInputs=std::any_of(graph.nodes.begin(),graph.nodes.end(),[](const auto &node){
        return node.wire.sharedInputIndex!=UINT32_MAX;
    });
    const bool trackedInputs=std::any_of(result->properties.begin(),result->properties.end(),[](const auto &node){
        return node.recordIndexOffset!=UINT32_MAX;
    });
    const bool projectedEntries=std::any_of(graph.entries.begin(),graph.entries.end(),[&](auto entry){
        return result->properties[entry].recordIndexOffset!=UINT32_MAX;
    });
    if(!createWorkGraphInputPipelines(device.native(),*result,sharedInputs,trackedInputs,projectedEntries))return {};
    return result;
}

IRCompatibilityFlags nativeCompilerCompatibility(id<MTLDevice> device)
{
    return static_cast<IRCompatibilityFlags>(IRCompatibilityFlagBoundsCheck|
        IRCompatibilityFlagVertexPositionInfToNan|IRCompatibilityFlagTextureMinLODClamp|
        IRCompatibilityFlagPositionInvariance|IRCompatibilityFlagSuppress2DComputeDerivativeErrors|
        IRCompatibilityFlagDisableNanInfOptimization|IRCompatibilityFlagEnsureTGMemoryCoherency|
        (nativeFamily10Features(device)?0:(IRCompatibilityFlagSamplerLODBias|
             IRCompatibilityFlagSampleNanToZero|IRCompatibilityFlagForceTextureArray)));
}
namespace {

struct FragmentPolicyValues {
    std::uint8_t dual,feedback,integer,unorm;
    std::uint32_t mask;
};

FragmentPolicyValues fragmentPolicy(const ShaderCompileSettings &settings)
{
    const auto &d=*settings.graphics;
    const std::uint8_t feedback=d.depth.depthEnable&&
        (formatRecord(static_cast<DXGI_FORMAT>(d.depthFormat)).flags&1u);
    const std::uint8_t dual=settings.dualSource?1:0;
    const std::uint8_t integer=settings.integerTargets;
    std::uint8_t unorm=0;
    for(unsigned i=0;i<std::min(d.colorCount,8u);++i)
        if(MTLPixelFormatNeedsFloat2UnormBias(formatRecord(static_cast<DXGI_FORMAT>(d.colorFormats[i])).primaryPixelFormat))
            unorm|=static_cast<std::uint8_t>(1u<<i);
    const bool outputless=singleSampleOutputlessOverride(d)||((d.pipelineFlags&NativeForcedRasterCoverage)&&!d.colorCount);
    const auto mask=outputless?UINT32_MAX:GetFinalSampleMask(d.sampleCount,d.sampleMask);
    return {dual,feedback,integer,unorm,mask};
}

void applyFragmentPolicy(IRCompiler *compiler,const FragmentPolicyValues &policy)
{
    IRCompilerSetDualSourceBlendingConfiguration(compiler,policy.dual?
        IRDualSourceBlendingConfigurationForceEnabled:IRDualSourceBlendingConfigurationForceDisabled);
    IRCompilerSetDepthFeedbackConfiguration(compiler,policy.feedback?
        IRDepthFeedbackConfigurationForceEnabled:IRDepthFeedbackConfigurationForceDisabled);
    IRCompilerSetIntRTMask(compiler,policy.integer);
    IRCompilerSetUnorm8RTMask(compiler,policy.unorm);
    IRCompilerSetSampleMask(compiler,policy.mask);
}

struct ShaderBytecodeIdentity {
    char *bytes;
    std::uint32_t length, unused;
    std::uint64_t digestLow, digestHigh;
};
static_assert(sizeof(ShaderBytecodeIdentity) == 32);
static_assert(offsetof(ShaderBytecodeIdentity, length) == 8);
static_assert(offsetof(ShaderBytecodeIdentity, digestLow) == 16);

ShaderBytecodeIdentity *shaderBytecodeIdentity(
    ShaderBytecodeIdentity *identity,char *bytes,std::uint32_t length)
{
    const auto alignedLength=length&~std::uint32_t{63};
    identity->bytes=bytes;
    identity->length=length;
    const auto hash=alignedLength?asb_shader_bytecode_hash128(bytes,alignedLength):XXH128_hash_t{};
    identity->digestLow=hash.low64;
    identity->digestHigh=hash.high64;
    return identity;
}

struct InputElement11 {
    const char *name;
    std::uint32_t semanticIndex,format,slot,offset,classification,stepRate;
};
struct InputLayout11 {
    const char *names[31];
    struct Element {
        std::uint32_t semanticIndex,format,slot,offset,stepRate,classification;
    } elements[31];
    std::uint32_t count;
};
static_assert(sizeof(InputLayout11)==1000);
__attribute__((used)) InputLayout11 translateInputLayout11(std::uint32_t count,const InputElement11 *source)
{
    InputLayout11 layout{};
    layout.count=count;
    for(std::uint32_t i=0;i<count;++i){
        const auto &entry=source[i];
        layout.names[i]=entry.name;
        layout.elements[i]={entry.semanticIndex,entry.format,entry.slot,entry.offset,entry.stepRate,entry.classification};
    }
    return layout;
}

std::vector<std::byte> shaderStageKey(const ShaderBytecodeIdentity &identity,const std::uint8_t *dxil,
    const ShaderCompileSettings &settings,const FragmentPolicyValues &fragment)
{
    std::vector<std::byte> key;
    auto bytes=[&](const void *data,std::size_t size){
        if(size){const auto *begin=static_cast<const std::byte *>(data);key.insert(key.end(),begin,begin+size);}
    };
    auto scalar=[&](auto value){bytes(&value,sizeof(value));};
    scalar(identity.digestLow);scalar(identity.digestHigh);scalar(identity.length);bytes(dxil,identity.length);
    scalar(static_cast<std::uint32_t>(settings.stage));scalar(static_cast<std::uint32_t>(settings.minimumFamily));
    scalar(static_cast<std::uint64_t>(settings.compatibility));scalar(std::uint8_t(settings.geometryEmulation));
    scalar(std::uint8_t(settings.rootSignature!=nullptr));
    if(settings.rootKey){scalar(std::uint64_t(settings.rootKey->size()));bytes(settings.rootKey->data(),settings.rootKey->size());}
    else scalar(std::uint64_t(0));
    scalar(std::uint8_t(settings.entryPoint!=nullptr));
    if(settings.entryPoint){const auto length=std::strlen(settings.entryPoint);scalar(std::uint64_t(length));bytes(settings.entryPoint,length);}
    scalar(std::uint8_t(settings.graphics!=nullptr));
    if(settings.graphics){
        const auto &d=*settings.graphics;
        scalar(d.topology);
        const auto stage=settings.stage;
        if(stage==IRShaderStageVertex||stage==IRShaderStageHull||stage==IRShaderStageDomain||stage==IRShaderStageGeometry){
            scalar(d.stripCut);
            const bool streamOut=(d.streamOutput.count!=0&&(stage==IRShaderStageGeometry||
                (stage==IRShaderStageVertex&&!d.geometry)))||(settings.forcePassthrough&&stage==IRShaderStageVertex);
            scalar(std::uint8_t(streamOut));
        }
        if(stage==IRShaderStageVertex||stage==IRShaderStageGeometry)scalar(std::uint8_t(d.hull!=0));
        if(stage==IRShaderStageDomain){scalar(std::uint8_t(d.geometry!=0));scalar(static_cast<std::uint32_t>(settings.tessellatorOutput));}
        if(stage==IRShaderStageFragment){
            scalar(fragment.dual);scalar(fragment.feedback);scalar(fragment.integer);scalar(fragment.unorm);scalar(fragment.mask);
        }
        if(stage==IRShaderStageVertex){
            scalar(settings.vertexViewportIndex);scalar(settings.vertexRenderTargetIndex);
            scalar(d.elementCount);bytes(d.elements,std::size_t(d.elementCount)*sizeof(d.elements[0]));
        }
    }
    scalar(std::uint8_t(settings.streamOutput!=nullptr));
    if(settings.streamOutput){
        bytes(settings.streamOutput,sizeof(*settings.streamOutput));
        scalar(std::uint8_t(settings.graphics&&(settings.graphics->pipelineFlags&NativeRasterSampleFrequency)));
    }
    scalar(std::uint8_t(settings.forcePassthrough&&settings.stage==IRShaderStageVertex));
    if(settings.stage==IRShaderStageFragment&&settings.graphics&&(settings.graphics->pipelineFlags&NativeFramebufferLogic))
        scalar(framebufferFetchSpace);
    return key;
}

class NativeStageDiskCache {
public:
    NativeStageDiskCache()
    {
        auto manager=[NSFileManager defaultManager];
        auto base=[[manager URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask] firstObject];
        auto directory=[base URLByAppendingPathComponent:@"com.appsandbox.metal-gpu/shaders" isDirectory:YES];
        if(directory&&[manager createDirectoryAtURL:directory withIntermediateDirectories:YES
            attributes:@{NSFilePosixPermissions:@0700} error:nullptr]){
            directory_=[directory retain];
            trim();
        }
    }
    ~NativeStageDiskCache(){[directory_ release];}

    NSString *path(const MetalDevice &device,const std::vector<std::byte> &key,bool filter) const
    {
        if(!directory_||key.size()>UINT32_MAX)return nil;
        const auto context=[NSString stringWithFormat:@"%s/%@/%llu/%u/%u/%u",
            ASB_NATIVE_SHADER_CACHE_IDENTITY,[NSProcessInfo processInfo].operatingSystemVersionString,
            static_cast<unsigned long long>(device.native().registryID),
            unsigned(device.unsafePositionInvariance()),unsigned(ordinaryRgb32TypedBuffersPolicy()),unsigned(filter)];
        auto input=[NSMutableData dataWithData:[context dataUsingEncoding:NSUTF8StringEncoding]];
        [input appendBytes:key.data() length:key.size()];
        if(input.length>UINT32_MAX)return nil;
        unsigned char digest[CC_SHA256_DIGEST_LENGTH];
        if(!CC_SHA256(input.bytes,static_cast<CC_LONG>(input.length),digest))return nil;
        static constexpr char hex[]="0123456789abcdef";
        char name[CC_SHA256_DIGEST_LENGTH*2+1]{};
        for(unsigned i=0;i<CC_SHA256_DIGEST_LENGTH;++i){name[i*2]=hex[digest[i]>>4];name[i*2+1]=hex[digest[i]&15];}
        return [[directory_ URLByAppendingPathComponent:[[NSString stringWithUTF8String:name] stringByAppendingString:@".stage"]] path];
    }

    NSDictionary *load(NSString *path) const
    {
        if(!path)return nil;
        NSData *file=[NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nullptr];
        if(file.length<=CC_SHA256_DIGEST_LENGTH||file.length>UINT32_MAX)return nil;
        const auto *bytes=static_cast<const std::uint8_t *>(file.bytes);
        const auto length=file.length-CC_SHA256_DIGEST_LENGTH;
        std::uint8_t digest[CC_SHA256_DIGEST_LENGTH];
        if(!CC_SHA256(bytes+sizeof(digest),static_cast<CC_LONG>(length),digest)||
            std::memcmp(bytes,digest,sizeof(digest)))return nil;
        auto data=[NSData dataWithBytesNoCopy:const_cast<std::uint8_t *>(bytes+sizeof(digest)) length:length freeWhenDone:NO];
        id record=[NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:nullptr error:nullptr];
        if(![record isKindOfClass:[NSDictionary class]])return nil;
        id key=record[@"key"];
        if(![key isKindOfClass:[NSString class]]||![key isEqualToString:path.lastPathComponent])return nil;
        return record;
    }

    void store(NSString *path,NSMutableDictionary *record)
    {
        if(!path||!record)return;
        record[@"key"]=path.lastPathComponent;
        auto data=[NSPropertyListSerialization dataWithPropertyList:record format:NSPropertyListBinaryFormat_v1_0 options:0 error:nullptr];
        if(!data.length||data.length>UINT32_MAX-CC_SHA256_DIGEST_LENGTH)return;
        std::uint8_t digest[CC_SHA256_DIGEST_LENGTH];
        if(!CC_SHA256(data.bytes,static_cast<CC_LONG>(data.length),digest))return;
        auto file=[NSMutableData dataWithBytes:digest length:sizeof(digest)];
        [file appendData:data];
        if(![file writeToFile:path options:NSDataWritingAtomic error:nullptr])return;
        std::lock_guard<std::mutex> lock(mutex_);
        written_+=file.length;
        if(written_>=256ull*1024*1024){written_=0;trim();}
    }

private:
    void trim()
    {
        auto manager=[NSFileManager defaultManager];
        auto files=[manager contentsOfDirectoryAtURL:directory_
            includingPropertiesForKeys:@[NSURLIsRegularFileKey,NSURLFileSizeKey,NSURLContentModificationDateKey]
            options:NSDirectoryEnumerationSkipsHiddenFiles error:nullptr];
        std::uint64_t total=0;
        NSMutableArray *entries=[NSMutableArray array];
        for(NSURL *file in files){
            if(file.lastPathComponent.length!=70||![file.pathExtension isEqualToString:@"stage"])continue;
            NSDictionary *values=[file resourceValuesForKeys:@[NSURLIsRegularFileKey,NSURLFileSizeKey,NSURLContentModificationDateKey] error:nullptr];
            if(![values[NSURLIsRegularFileKey] boolValue]||!values[NSURLFileSizeKey]||!values[NSURLContentModificationDateKey])continue;
            total+=[values[NSURLFileSizeKey] unsignedLongLongValue];
            [entries addObject:@[file,values[NSURLFileSizeKey],values[NSURLContentModificationDateKey]]];
        }
        constexpr std::uint64_t budget=4ull*1024*1024*1024;
        if(total<=budget)return;
        [entries sortUsingComparator:^NSComparisonResult(NSArray *a,NSArray *b){return [a[2] compare:b[2]];}];
        for(NSArray *entry in entries){
            if(total<=budget)break;
            if([manager removeItemAtURL:entry[0] error:nullptr])total-=[entry[1] unsignedLongLongValue];
        }
    }
    NSURL *directory_=nil;
    std::mutex mutex_;
    std::uint64_t written_=0;
};

NativeStageDiskCache &nativeStageDiskCache()
{
    static NativeStageDiskCache cache;
    return cache;
}

void cacheLibraryData(NSMutableDictionary *record,NSString *name,dispatch_data_t data)
{
    if(!record||!data)return;
    const void *bytes=nullptr;
    std::size_t size=0;
    auto mapping=dispatch_data_create_map(data,&bytes,&size);
    if(mapping){
        if(size)record[name]=[NSData dataWithBytes:bytes length:size];
        dispatch_release(mapping);
    }
}

id<MTLLibrary> cachedStageLibrary(id<MTLDevice> device,id bytes)
{
    if(![bytes isKindOfClass:[NSData class]]||![bytes length])return nil;
    auto data=dispatch_data_create([bytes bytes],[bytes length],dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),
        DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    if(!data)return nil;
    auto library=[device newLibraryWithData:data error:nullptr];
    dispatch_release(data);
    return library;
}

struct OutputSemantic {
    std::string name;
    std::uint32_t index,reg,mask,stream;
};

// A complete DXIL container carries OSG1 (the original, unconverted D3D
// semantic names, stream and component registers). A stripped WDK program
// has no OSG1, so use the runtime's output signature and the converter's
// own reflection only when the two complete ordered signatures agree.
bool sourceOutputSemantics(const std::uint8_t *dxil,std::size_t length,
    const StreamOutputWire &wire,IRShaderReflection *reflection,std::vector<OutputSemantic> &result,
    std::uint32_t &passthroughPrimitives,NSArray *&outputs)
{
    auto json=IRShaderReflectionCopyJSONString(reflection);
    if (!json) return false;
    auto data=[NSData dataWithBytes:json length:std::strlen(json)];
    IRShaderReflectionReleaseString(json);
    NSError *jsonError=nil;
    id metadata=[NSJSONSerialization JSONObjectWithData:data options:0 error:&jsonError];
    if (![metadata isKindOfClass:[NSDictionary class]]) return false;
    id state=metadata[@"state"];
    if (![state isKindOfClass:[NSDictionary class]]) return false;
    outputs=state[@"vertex_outputs"];
    if (![outputs isKindOfClass:[NSArray class]]) return false;
    passthroughPrimitives=[state[@"max_primitives_per_mesh_threadgroup"] unsignedIntValue];
    auto read=[&](std::size_t at) { std::uint32_t n=0;std::memcpy(&n,dxil+at,4);return n; };
    if (length>=32 && read(0)==0x43425844 && read(28)<=(length-32)/4) {
        for (std::uint32_t i=0;i<read(28);++i) {
            const auto offset=read(32+4*i);
            if (offset>length-8) return false;
            if (read(offset)!=0x3147534f) continue; // OSG1
            const auto bytes=read(offset+4);
            if (bytes<8 || bytes>length-offset-8) return false;
            const auto base=std::size_t(offset)+8;
            const auto count=read(base),first=read(base+4);
            if (first>bytes || count>(bytes-first)/32) return false;
            for (std::uint32_t j=0;j<count;++j) {
                const auto row=base+first+32*j;
                const auto nameOffset=read(row+4);
                if (nameOffset>=bytes) return false;
                const auto *name=reinterpret_cast<const char *>(dxil+base+nameOffset);
                const auto *end=static_cast<const char *>(std::memchr(name,0,bytes-nameOffset));
                if (!end) return false;
                result.push_back({std::string(name,end),read(row+8),read(row+20),read(row+24)&15,read(row)});
            }
            return true;
        }
    }
    if (wire.signatureCount>128 || [outputs count]!=wire.signatureCount) return false;
    for (std::uint32_t i=0;i<wire.signatureCount;++i) {
        const auto &s=wire.signature[i];
        NSDictionary *entry=outputs[i];
        if (![entry isKindOfClass:[NSDictionary class]] || !s.mask || s.mask>15 ||
            [entry[@"columnCount"] unsignedIntValue]!=static_cast<unsigned>(__builtin_popcount(s.mask))) return false;
        NSString *nativeName=entry[@"name"];
        if (![nativeName isKindOfClass:[NSString class]]) return false;
        const char *utf8=nativeName.UTF8String;
        if (!utf8) return false;
        std::string name(utf8);
        // The original converter records the canonical lower-case semantic
        // and its decimal index in this name. DDI system value POSITION is 1.
        auto suffix=name.size();
        while(suffix && std::isdigit(static_cast<unsigned char>(name[suffix-1]))) --suffix;
        if (!suffix || suffix==name.size()) return false;
        std::uint32_t index=0;
        for(auto j=suffix;j<name.size();++j){
            if(index>(UINT32_MAX-9)/10)return false;
            index=index*10+static_cast<unsigned>(name[j]-'0');
        }
        name.resize(suffix);
        if ((s.systemValue==1)!=(name=="sv_position")) return false;
        result.push_back({std::move(name),index,s.reg,s.mask,s.stream});
    }
    return true;
}

id<MTLLibrary> streamOutLibrary(id<MTLDevice> device,const IRCompiler *compiler,IRShaderReflection *reflection,
    const std::uint8_t *dxil,std::uint32_t length,const StreamOutputWire &wire,std::uint32_t &passthroughPrimitives,
    NSMutableDictionary *cacheRecord)
{
    if (!wire.count || wire.count>31 || wire.strideCount>4) return nil;
    std::vector<OutputSemantic> semantics;NSArray *outputs=nil;
    if (!sourceOutputSemantics(dxil,length,wire,reflection,semantics,passthroughPrimitives,outputs)){ NSLog(@"ASB SO capture source signature rejected count=%u",wire.count);return nil;}
    D3DMStreamOutDesc desc{};
    desc.strideCount=wire.strideCount;desc.rasterizedStream=wire.rasterizedStream;
    std::memcpy(desc.strides,wire.strides,sizeof(desc.strides));
    for(unsigned i=0;i<wire.count;++i){
        const auto &e=wire.entries[i];
        if(e.stream>=4||e.slot>=4||!e.mask||e.mask>15)return nil;
        auto remaining=e.mask;
        while(remaining){
            const auto first=static_cast<unsigned>(__builtin_ctz(remaining));
            const OutputSemantic *semantic=nullptr;
            for(const auto &s:semantics)if(s.stream==e.stream&&s.reg==e.reg&&(s.mask&(1u<<first))){
                if(semantic){NSLog(@"ASB SO capture overlapping register=%u bit=%u",e.reg,first);return nil;}semantic=&s;
            }
            if(!semantic||desc.entryCount==31){NSLog(@"ASB SO capture semantic missing reg=%u mask=%u",e.reg,e.mask);return nil;}
            auto count=1u;
            while(first+count<4&&(remaining&semantic->mask&(1u<<(first+count))))++count;
            const auto row=desc.entryCount++;
            desc.entries[row]={e.stream,semantic->index,first-static_cast<unsigned>(__builtin_ctz(semantic->mask)),count,e.slot};
            desc.names[row]=semantic->name.c_str();
            remaining&=~(((1u<<count)-1)<<first);
        }
    }
    std::unique_ptr<IRMetalLibBinary,decltype(&IRMetalLibBinaryDestroy)> binary(IRMetalLibBinaryCreate(),IRMetalLibBinaryDestroy);
    if(!binary||!IRCreateStreamOutFunction(compiler,binary.get(),reflection,desc)){
        NSLog(@"ASB SO capture native synthesis rejected count=%u reflection=%@",desc.entryCount,outputs);
        return nil;
    }
    NSError *error=nil;
    auto data=IRMetalLibGetBytecodeData(binary.get());
    auto library=data?[device newLibraryWithData:data error:&error]:nil;
    if(!library)NSLog(@"ASB SO capture native library rejected %@",error);
    if(library)cacheLibraryData(cacheRecord,@"streamOut",data);
    return library;
}

id<MTLLibrary> emptyStreamOutLibrary(id<MTLDevice> device,const IRCompiler *compiler,IRShaderReflection *reflection,
    NSMutableDictionary *cacheRecord)
{
    // The actual converter emits its vertex-to-mesh passthrough functions
    // only with stream-output emulation enabled. For non-SO restart variants
    // request its genuine zero-declaration synthesis and specialize SO off.
    // The native linker requires the private function even at that setting.
    D3DMStreamOutDesc empty{};
    std::unique_ptr<IRMetalLibBinary,decltype(&IRMetalLibBinaryDestroy)> binary(IRMetalLibBinaryCreate(),IRMetalLibBinaryDestroy);
    if(!binary||!IRCreateStreamOutFunction(compiler,binary.get(),reflection,empty))return nil;
    NSError *error=nil;auto data=IRMetalLibGetBytecodeData(binary.get());
    auto library=data?[device newLibraryWithData:data error:&error]:nil;
    if(library)cacheLibraryData(cacheRecord,@"streamOut",data);
    return library;
}

// Windows's DDI exposes the input register rather than the public API's
// semantic name. Recover that association from the genuine DXIL container
// signature (Microsoft DxilContainer.h, DxilProgramSignatureElement).
// The real Apple reflection's attributeIndex is not a D3D register: in
// separate-stage-in mode actual shaders report zero for every attribute.
struct VertexSignatureEntry {
    std::uint32_t reg, semanticIndex;
    std::string_view semantic;
};
std::uint32_t signatureWord(const std::uint8_t *p)
{
    std::uint32_t word=0;std::memcpy(&word,p,sizeof(word));return word;
}
bool fragmentStencilExport(const std::uint8_t *bytes,std::size_t size)
{
    if(!bytes||size<32||signatureWord(bytes)!=0x43425844u||signatureWord(bytes+24)!=size)return false;
    const auto parts=signatureWord(bytes+28);
    if(parts>(size-32)/4)return false;
    for(std::uint32_t i=0;i<parts;++i){
        const auto offset=signatureWord(bytes+32+4ull*i);
        if(offset>size-8)return false;
        const auto length=signatureWord(bytes+offset+4);
        if(length>size-offset-8)return false;
        if(signatureWord(bytes+offset)!=0x3147534fu)continue;
        if(length<8)return false;
        const auto *part=bytes+offset+8;
        const auto count=signatureWord(part),first=signatureWord(part+4);
        if(first<8||first>length||count>(length-first)/32)return false;
        for(std::uint32_t n=0;n<count;++n)
            if(signatureWord(part+first+32ull*n+12)==69)return true;
        return false;
    }
    return false;
}

class AirMetadataRepair {
    struct Operand {unsigned kind;std::uint64_t value;};
    using Abbreviation=std::vector<Operand>;
    using Abbreviations=std::vector<Abbreviation>;
    struct Cursor {
        const std::uint8_t *bytes;
        std::size_t pos,end;
        bool valid=true;
        std::uint64_t read(unsigned width){
            if(!width||width>64||pos>end||width>end-pos){valid=false;return 0;}
            std::uint64_t value=0;
            for(unsigned i=0;i<width;++i)value|=std::uint64_t((bytes[(pos+i)/8]>>((pos+i)%8))&1u)<<i;
            pos+=width;return value;
        }
        std::uint64_t vbr(unsigned width){
            if(width<2||width>32){valid=false;return 0;}
            const std::uint64_t mask=(1ull<<(width-1))-1;
            std::uint64_t value=0;
            for(unsigned shift=0;valid;shift+=width-1){
                const auto part=read(width),payload=part&mask;
                if(shift>=64||payload>(UINT64_MAX>>shift)){valid=false;return 0;}
                value|=payload<<shift;
                if(!(part>> (width-1)))return value;
            }
            return 0;
        }
        void align(){const auto next=(pos+31)&~std::size_t(31);if(next>end)valid=false;else pos=next;}
    };
    std::uint8_t *bytes_;
    Cursor reader_;
    std::unordered_map<unsigned,Abbreviations> blockInfo_;
    struct StringEdit {std::size_t lengthBit,offset,blobEnd;};
    std::vector<StringEdit> edits_;
    static constexpr std::string_view oldTag="air.StencilRef",newTag="air.stencil";
    static constexpr std::string_view oldQueryName="air.next_intersection_query.instancing.triangle_data",
        newQueryName="asb_next_intersection_query_instancing_triangle_data";
    static_assert(oldQueryName.size()==newQueryName.size());
    struct NameReference {std::uint64_t offset,bytes;bool declaration;};
    std::vector<NameReference> names_;
    std::size_t stringTable_=0,stringTableBytes_=0;
    std::uint64_t moduleVersion_=0;
    bool query_=false;

    bool abbreviation(Abbreviation &out){
        const auto count=reader_.vbr(5);
        if(!count||count>reader_.end-reader_.pos)return false;
        out.reserve(static_cast<std::size_t>(count));
        for(std::uint64_t i=0;i<count&&reader_.valid;++i){
            if(reader_.read(1))out.push_back({0,reader_.vbr(8)});
            else{
                const auto kind=static_cast<unsigned>(reader_.read(3));
                if(kind<1||kind>5)return false;
                const auto width=(kind==1||kind==2)?reader_.vbr(5):0;
                if((kind==1&&(!width||width>64))||(kind==2&&(width<2||width>32)))return false;
                out.push_back({kind,width});
            }
        }
        return reader_.valid;
    }
    std::uint64_t scalar(Operand op){
        switch(op.kind){
        case 0:return op.value;
        case 1:return reader_.read(static_cast<unsigned>(op.value));
        case 2:return reader_.vbr(static_cast<unsigned>(op.value));
        case 4:return reader_.read(6);
        default:reader_.valid=false;return 0;
        }
    }
    struct Record {
        std::array<std::uint64_t,7> values{};
        std::size_t count=0,blob=0,blobSize=0;
        bool hasBlob=false;
        void append(std::uint64_t value){if(count<values.size())values[count]=value;++count;}
    };
    bool record(const Abbreviation &ab,Record &value){
        for(std::size_t i=0;i<ab.size()&&reader_.valid;++i){
            const auto &op=ab[i];
            if(op.kind==3){
                if(i+2!=ab.size()||ab[i+1].kind==0||ab[i+1].kind==3||ab[i+1].kind==5)return false;
                const auto count=reader_.vbr(6);
                if(count>reader_.end-reader_.pos)return false;
                for(std::uint64_t n=0;n<count&&reader_.valid;++n)value.append(scalar(ab[i+1]));
                ++i;
            }else if(op.kind==5){
                if(i+1!=ab.size()||value.hasBlob)return false;
                const auto size=reader_.vbr(6);reader_.align();
                if(!reader_.valid||size>(reader_.end-reader_.pos)/8)return false;
                value.hasBlob=true;value.blob=reader_.pos/8;value.blobSize=static_cast<std::size_t>(size);
                reader_.pos+=size*8;reader_.align();
            }else value.append(scalar(op));
        }
        return reader_.valid;
    }
    bool strings(const Record &record){
        if(record.count!=3||!record.hasBlob)return false;
        const auto count=record.values[1],offset=record.values[2];
        if(!count||offset>record.blobSize||count>offset*8/6)return false;
        Cursor lengths{bytes_,record.blob*8,(record.blob+static_cast<std::size_t>(offset))*8};
        auto position=record.blob+static_cast<std::size_t>(offset);
        const auto end=record.blob+record.blobSize;
        bool found=false;
        for(std::uint64_t n=0;n<count;++n){
            const auto lengthBit=lengths.pos;const auto length=lengths.vbr(6);
            if(!lengths.valid||length>end-position)return false;
            if(length==oldTag.size()&&std::memcmp(bytes_+position,oldTag.data(),oldTag.size())==0){
                if(found||lengths.pos!=lengthBit+6)return false;
                edits_.push_back({lengthBit,position,end});found=true;
            }
            position+=static_cast<std::size_t>(length);
        }
        return true;
    }
    bool processRecord(unsigned id,const Record &r){
        if(!query_)return id!=15||!r.count||r.values[0]!=35||strings(r);
        if(!r.count)return false;
        const auto kind=r.values[0];
        if(id==8){
            if(kind==1){
                if(r.count!=2||moduleVersion_)return false;
                moduleVersion_=r.values[1];
            }else if(kind==7||kind==8||kind==9||kind==12||kind==14||kind==18){
                if(r.count<3||(kind==8&&r.count<7))return false;
                names_.push_back({r.values[1],r.values[2],kind==8&&r.values[4]==0&&r.values[5]==1&&r.values[6]==0});
            }
        }else if(id==23){
            if(kind!=1||r.count!=1||!r.hasBlob||stringTable_)return false;
            stringTable_=r.blob;stringTableBytes_=r.blobSize;
        }
        return true;
    }
    bool block(unsigned id,unsigned width,std::size_t end){
        if(width<2||width>32||end>reader_.end)return false;
        auto inherited=blockInfo_.find(id);
        Abbreviations ab=inherited==blockInfo_.end()?Abbreviations{}:inherited->second;
        unsigned info=UINT32_MAX;
        const auto outer=reader_.end;reader_.end=end;
        while(reader_.pos<end&&reader_.valid){
            const auto code=reader_.read(width);
            if(code==0){reader_.align();break;}
            if(code==1){
                const auto child=reader_.vbr(8),childWidth=reader_.vbr(4);reader_.align();
                const auto words=reader_.read(32);
                if(!reader_.valid||child>UINT32_MAX||childWidth<2||childWidth>32||words>(end-reader_.pos)/32)return false;
                const auto childEnd=reader_.pos+32*static_cast<std::size_t>(words);
                const bool parse=child==0||child==8||(!query_&&child==15)||(query_&&child==23);
                if(parse&&!((id==UINT32_MAX&&(child==0||child==8||child==23))||
                    (id==8&&(child==0||child==15))))return false;
                if(parse&&!block(static_cast<unsigned>(child),static_cast<unsigned>(childWidth),childEnd))return false;
                reader_.pos=childEnd;
            }else if(code==2){
                Abbreviation a;if(!abbreviation(a))return false;
                if(id==0){if(info==UINT32_MAX)return false;blockInfo_[info].push_back(std::move(a));}
                else ab.push_back(std::move(a));
            }else if(code==3){
                const auto kind=reader_.vbr(6),count=reader_.vbr(6);
                if(count>(end-reader_.pos)/6)return false;
                Record r;r.append(kind);
                for(std::uint64_t i=0;i<count&&reader_.valid;++i){
                    const auto value=reader_.vbr(6);
                    r.append(value);
                    if(id==0&&kind==1&&i==0){if(count!=1||value>UINT32_MAX)return false;info=static_cast<unsigned>(value);}
                }
                if(query_&&!processRecord(id,r))return false;
            }else{
                if(code-4>=ab.size())return false;
                Record r;if(!record(ab[code-4],r)||!processRecord(id,r))return false;
            }
        }
        const bool valid=reader_.valid&&reader_.pos==end;reader_.end=outer;return valid;
    }
public:
    AirMetadataRepair(std::uint8_t *bytes,std::size_t size):bytes_(bytes),reader_{bytes,32,size*8}{}
    bool apply(bool query=false){
        query_=query;
        if(reader_.end<32||signatureWord(bytes_)!=0xdec04342u||!block(UINT32_MAX,2,reader_.end))return false;
        if(query_){
            if(moduleVersion_!=2||!stringTable_||!stringTableBytes_)return false;
            const auto *table=bytes_+stringTable_;
            const NameReference *target=nullptr;
            for(const auto &name:names_){
                if(name.offset>stringTableBytes_||name.bytes>stringTableBytes_-name.offset)return false;
                if(name.bytes==oldQueryName.size()&&std::memcmp(table+name.offset,oldQueryName.data(),name.bytes)==0){
                    if(target||!name.declaration)return false;
                    target=&name;
                }
            }
            if(!target||std::search(table,table+stringTableBytes_,newQueryName.begin(),newQueryName.end())!=table+stringTableBytes_)return false;
            for(const auto &name:names_)if(&name!=target&&name.offset<target->offset+target->bytes&&target->offset<name.offset+name.bytes)return false;
            std::memcpy(bytes_+stringTable_+target->offset,newQueryName.data(),newQueryName.size());
            return true;
        }
        if(edits_.size()!=1)return false;
        const auto &edit=edits_.front();
        for(unsigned i=0;i<6;++i){
            const auto pos=edit.lengthBit+i;const auto mask=std::uint8_t(1u<<(pos%8));
            bytes_[pos/8]=std::uint8_t((bytes_[pos/8]&~mask)|(((newTag.size()>>i)&1u)<<(pos%8)));
        }
        std::memcpy(bytes_+edit.offset,newTag.data(),newTag.size());
        std::memmove(bytes_+edit.offset+newTag.size(),bytes_+edit.offset+oldTag.size(),edit.blobEnd-edit.offset-oldTag.size());
        std::memset(bytes_+edit.blobEnd-(oldTag.size()-newTag.size()),0,oldTag.size()-newTag.size());
        return true;
    }
};

bool repairedShaderLibrary(dispatch_data_t original,dispatch_data_t &repaired,bool query=false)
{
    repaired=nullptr;
    const void *raw=nullptr;std::size_t length=0;
    auto mapping=dispatch_data_create_map(original,&raw,&length);
    if(!mapping)return false;
    const auto *data=static_cast<const std::uint8_t *>(raw);
    const std::string_view malformed=query?"air.next_intersection_query.instancing.triangle_data":"air.StencilRef";
    const bool needsRepair=std::search(data,data+length,malformed.begin(),malformed.end())!=data+length;
    if(!needsRepair){dispatch_release(mapping);return true;}
    std::vector<std::uint8_t> library(data,data+length);dispatch_release(mapping);
    const auto *p=library.data();
    auto word64=[&](std::size_t at){std::uint64_t value=0;std::memcpy(&value,p+at,8);return value;};
    if(length<96||signatureWord(p)!=0x424c544du||word64(16)!=length)return false;
    const auto functions=word64(24),functionBytes=word64(32),air=word64(72),airBytes=word64(80);
    if(functions<88||functions>length-8||functionBytes<8||functionBytes>length-functions-4||
        air<96||air>length||airBytes<20||airBytes>length-air||signatureWord(p+functions)!=1||
        signatureWord(p+air)!=0x0b17c0deu)return false;
    const auto bitcodeOffset=signatureWord(p+air+8),bitcodeBytes=signatureWord(p+air+12);
    if(bitcodeOffset<20||bitcodeOffset>airBytes||bitcodeBytes>airBytes-bitcodeOffset||bitcodeBytes<4)return false;
    std::size_t hash=0;bool validType=false,offsetValid=false,ended=false;
    for(auto pos=functions+8;pos+4<=functions+functionBytes+4;){
        const auto tag=signatureWord(p+pos);
        if(tag==0x54444e45u){ended=true;break;}
        if(pos+6>functions+functionBytes)return false;
        std::uint16_t size=0;std::memcpy(&size,p+pos+4,2);pos+=6;
        if(size>functions+functionBytes-pos)return false;
        if(tag==0x48534148u){if(size!=32||hash)return false;hash=pos;}
        else if(tag==0x45505954u){if(size!=1)return false;validType=query||p[pos]==1;}
        else if(tag==0x5446464fu){if(size!=24)return false;offsetValid=word64(pos+16)==0;}
        pos+=size;
    }
    if(!validType||!offsetValid||!ended||!hash)return false;
    auto *bc=library.data()+air+bitcodeOffset;
    if(!AirMetadataRepair(bc,bitcodeBytes).apply(query))return false;
    std::vector<std::uint8_t> identity(p+hash,p+hash+32);
    identity.insert(identity.end(),bc,bc+bitcodeBytes);
    if(identity.size()>UINT32_MAX||!CC_SHA256(identity.data(),static_cast<CC_LONG>(identity.size()),library.data()+hash))return false;
    repaired=dispatch_data_create(library.data(),library.size(),dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return repaired!=nullptr;
}

bool vertexSignature(const std::uint8_t *bytes,std::size_t size,
    std::vector<VertexSignatureEntry> &entries)
{
    if(!bytes||size<32||signatureWord(bytes)!=0x43425844u||signatureWord(bytes+24)!=size)return false;
    const auto parts=signatureWord(bytes+28);
    if(parts>(size-32)/4)return false;
    for(std::uint32_t i=0;i<parts;++i){
        const auto offset=signatureWord(bytes+32+4*i);
        if(offset>size-8)return false;
        const auto kind=signatureWord(bytes+offset),length=signatureWord(bytes+offset+4);
        if(length>size-offset-8)return false;
        const bool modern=kind==0x31475349u; // ISG1
        if(!modern&&kind!=0x4e475349u)continue; // ISGN
        const auto *part=bytes+offset+8;
        if(length<8)return false;
        const auto count=signatureWord(part),first=signatureWord(part+4);
        const std::uint32_t stride=modern?32:24, prefix=modern?4:0;
        if(count>128||first<8||first>length||count>(length-first)/stride)return false;
        for(std::uint32_t n=0;n<count;++n){
            const auto *row=part+first+n*stride;
            if(modern&&signatureWord(row))return false;
            const auto nameOffset=signatureWord(row+prefix);
            if(nameOffset>=length)return false;
            const auto *name=reinterpret_cast<const char *>(part+nameOffset);
            const auto *end=static_cast<const char *>(std::memchr(name,0,length-nameOffset));
            if(!end||end==name)return false;
            const auto reg=signatureWord(row+prefix+16);
            // System-generated inputs may have no physical IA register.
            if(reg==UINT32_MAX)continue;
            if(reg>=VertexInputSlots)return false;
            entries.push_back({reg,signatureWord(row+prefix+4),std::string_view(name,end-name)});
        }
        return true;
    }
    return false;
}
bool equalSemantic(std::string_view a,std::string_view b)
{
    if(a.size()!=b.size())return false;
    auto lower=[](char c){return c>='A'&&c<='Z'?char(c-'A'+'a'):c;};
    for(std::size_t i=0;i<a.size();++i)if(lower(a[i])!=lower(b[i]))return false;
    return true;
}

id<MTLLibrary> stageInLibrary(id<MTLDevice> device, const IRCompiler *compiler,
    IRShaderReflection *reflection, const GraphicsPipelineDescription &description,
    const std::uint8_t *dxil,std::uint32_t dxilBytes,NSMutableDictionary *cacheRecord)
{
    IRVersionedVSInfo info{};
    if (!IRShaderReflectionCopyVertexInfo(reflection, IRReflectionVersion_1_0, &info)) {
        std::fprintf(stderr,"Native stage-in: vertex reflection unavailable\n");
        return nil;
    }
    IRVersionedInputLayoutDescriptor layout{};
    layout.version = IRInputLayoutDescriptorVersion_1;
    auto &target = layout.desc_1_0;
    std::array<std::string, 31> semantics;
    std::uint32_t slotEnd[VertexInputSlots]{};
    std::vector<VertexSignatureEntry> signature;
    const auto &source=info.info_1_0;
    const bool signatureAvailable=vertexSignature(dxil,dxilBytes,signature);
    std::vector<bool> matched(source.num_vertex_inputs,false);
    bool valid = signatureAvailable||!source.num_vertex_inputs;
    for (unsigned i = 0; i < description.elementCount && valid; ++i) {
        const auto &element = description.elements[i];
        const auto &format = formatRecord(static_cast<DXGI_FORMAT>(element.format));
        if (element.slot >= VertexInputSlots || !format.ordinaryCastClass || element.classification > 1) {
            valid = false;
            break;
        }
        const auto offset = element.offset == UINT32_MAX ? slotEnd[element.slot] : element.offset;
        if (offset > UINT32_MAX - format.ordinaryCastClass) {
            valid = false;
            break;
        }
        slotEnd[element.slot] = std::max(slotEnd[element.slot], offset + format.ordinaryCastClass);
        const VertexSignatureEntry *field=nullptr;
        std::size_t reflectedIndex=0;
        for(const auto &candidate:signature){
            if(candidate.reg!=element.inputRegister)continue;
            const auto full=std::string(candidate.semantic)+std::to_string(candidate.semanticIndex);
            for(std::size_t n=0;n<source.num_vertex_inputs;++n){
                const auto *name=source.vertex_inputs[n].name;
                if(matched[n]||!name||!equalSemantic(full,name))continue;
                if(field){valid=false;break;} // DDI has no component mask to disambiguate two elements.
                field=&candidate;reflectedIndex=n;
            }
            if(!valid)break;
        }
        if(!valid)break;
        if (!field)
            continue; // The shader does not consume this input element.
        const auto index = target.numElements;
        if (index >= semantics.size()) { valid = false; break; }
        matched[reflectedIndex]=true;
        // Use the actual reflection's canonical spelling and the actual
        // signature semantic index; names themselves may end in digits.
        semantics[index].assign(source.vertex_inputs[reflectedIndex].name,field->semantic.size());
        target.semanticNames[index] = semantics[index].c_str();
        target.inputElementDescs[index] = {field->semanticIndex, static_cast<IRFormat>(element.format), element.slot,
            offset, element.stepRate, static_cast<IRInputClassification>(element.classification)};
        ++target.numElements;
    }
    // All consumed user attributes require a real layout. System-generated
    // vertex/instance IDs are represented separately in the reflection.
    if (target.numElements != info.info_1_0.num_vertex_inputs)
        valid = false;
    if (!valid) {
        std::fprintf(stderr,"Native stage-in: input layout rejected, declared=%u matched=%u reflected=%zu signature=%zu available=%u\n",
            description.elementCount,target.numElements,static_cast<std::size_t>(info.info_1_0.num_vertex_inputs),signature.size(),unsigned(signatureAvailable));
        for(const auto &v:signature)std::fprintf(stderr,"  signature register=%u semantic=%.*s%u\n",
            v.reg,static_cast<int>(v.semantic.size()),v.semantic.data(),v.semanticIndex);
        for (std::size_t i=0;i<info.info_1_0.num_vertex_inputs;++i) {
            const auto &a=info.info_1_0.vertex_inputs[i];
            std::fprintf(stderr,"  reflected register=%u semantic=%s\n",unsigned(a.attributeIndex),a.name?a.name:"(none)");
        }
    }
    IRShaderReflectionReleaseVertexInfo(&info);
    if (!valid)
        return nil;
    std::unique_ptr<IRMetalLibBinary, decltype(&IRMetalLibBinaryDestroy)> binary(
        IRMetalLibBinaryCreate(), IRMetalLibBinaryDestroy);
    if (!binary || !IRMetalLibSynthesizeStageInFunction(compiler, reflection, &layout, binary.get())) {
        std::fprintf(stderr,"Native stage-in: Apple synthesis failed, elements=%u\n",target.numElements);
        return nil;
    }
    auto data = IRMetalLibGetBytecodeData(binary.get());
    if (!data)
        return nil;
    NSError *error = nil;
    const auto library=[device newLibraryWithData:data error:&error];
    if(!library&&error) NSLog(@"ASB native stage-in library failed: %@",error);
    if(library)cacheLibraryData(cacheRecord,@"stageIn",data);
    return library;
}
} // namespace

std::shared_ptr<const NativeShader> MetalDevice::compileCachedShader(std::vector<std::byte> key,
    std::uint32_t &error,const std::function<std::shared_ptr<const NativeShader>(const std::vector<std::byte> &)> &compile) const
{
    std::shared_ptr<ShaderStageEntry> entry;
    {
        std::unique_lock<std::mutex> lock(shaderMutex_);
        const auto found=shaderStages_.find(key);
        if(found!=shaderStages_.end()){
            entry=found->second;
            entry->ready.wait(lock,[&]{return entry->complete;});
            error=entry->error;
            return entry->shader;
        }
        entry=std::make_shared<ShaderStageEntry>();
        shaderStages_.emplace(key,entry);
    }
    const auto finish=[&](std::shared_ptr<const NativeShader> shader){
        std::lock_guard<std::mutex> lock(shaderMutex_);
        entry->shader=std::move(shader);entry->error=error;entry->complete=true;
        if(!entry->shader)shaderStages_.erase(key);
        entry->ready.notify_all();
    };
    try{
        auto result=compile(key);
        finish(result);
        return result;
    }catch(...){finish(nullptr);throw;}
}

id<MTLFunction> NativeShader::newPrimaryFunction() const
{
    std::lock_guard<std::mutex> lock(functionMutex);
    if(!primaryFunction)primaryFunction=[library newFunctionWithName:[NSString stringWithUTF8String:functionName.c_str()]];
    return [primaryFunction retain];
}

id<MTLFunction> NativeShader::newInlineRayQueryFilterFunction() const
{
    return [inlineRayQueryFilterLibrary newFunctionWithName:@"asb_next_intersection_query_instancing_triangle_data"];
}

MTL4LibraryFunctionDescriptor *NativeShader::newInlineRayQueryFilterDescriptor() const
{
    if(!inlineRayQueryFilterLibrary)return nil;
    auto descriptor=[MTL4LibraryFunctionDescriptor new];
    descriptor.library=inlineRayQueryFilterLibrary;
    descriptor.name=@"asb_next_intersection_query_instancing_triangle_data";
    return descriptor;
}

id<MTLFunction> NativeShader::newStageInFunction() const
{
    std::lock_guard<std::mutex> lock(functionMutex);
    if(!stageInFunction&&stageInLibrary)stageInFunction=[stageInLibrary newFunctionWithName:stageInLibrary.functionNames.firstObject];
    return [stageInFunction retain];
}

NSArray<id<MTLFunction>> *NativeShader::newStreamOutFunctions() const
{
    auto function=[streamOutLibrary newFunctionWithName:@"irconverter_stream_out_shader"];
    if(!function)return nil;
    auto functions=[[NSArray alloc] initWithObjects:function,nil];
    [function release];return functions;
}

static const std::uint8_t *shaderContainerPart(const std::uint8_t *bytes,std::size_t size,std::uint32_t kind,std::uint32_t &length)
{
    if(size<32||signatureWord(bytes)!=0x43425844u||signatureWord(bytes+24)!=size)return nullptr;
    const auto parts=signatureWord(bytes+28);
    if(parts>(size-32)/4)return nullptr;
    for(std::uint32_t i=0;i<parts;++i){
        const auto offset=signatureWord(bytes+32+4ull*i);
        if(offset<32+4ull*parts||offset>size-8)return nullptr;
        const auto partLength=signatureWord(bytes+offset+4);
        if(partLength>size-offset-8)return nullptr;
        if(signatureWord(bytes+offset)==kind){length=partLength;return bytes+offset+8;}
    }
    return nullptr;
}

static std::uint64_t shaderFeatureFlags(const std::uint8_t *dxil,std::size_t bytes)
{
    std::uint32_t length=0;
    const auto *part=shaderContainerPart(dxil,bytes,0x30494653u,length);
    if(!part||length<8)return 0;
    return std::uint64_t(signatureWord(part))|(std::uint64_t(signatureWord(part+4))<<32);
}

ShaderBindings shaderBindings(const std::vector<std::uint8_t> &dxil)
{
    ShaderBindings result;
    constexpr std::uint64_t uavsAtEveryStage=0x4u;
    result.usesUav=(shaderFeatureFlags(dxil.data(),dxil.size())&uavsAtEveryStage)!=0;
    std::uint32_t length=0;
    const auto *part=shaderContainerPart(dxil.data(),dxil.size(),0x30565350u,length);
    if(!part||length<8)return result;
    const auto runtimeBytes=signatureWord(part);
    if(runtimeBytes<24||(runtimeBytes&3)||runtimeBytes>length-8)return result;
    const auto *bindings=part+4ull+runtimeBytes;
    const auto count=signatureWord(bindings);
    if(!count){result.complete=true;return result;}
    if(length-runtimeBytes<12)return result;
    const auto stride=signatureWord(bindings+4);
    if(stride<16||(stride&3)||count>(length-runtimeBytes-12)/stride)return result;
    constexpr std::uint32_t sampler=1,cbv=2,firstUavType=6,lastUavType=9;
    result.complete=true;
    for(std::uint32_t i=0;i<count;++i){
        const auto *record=bindings+8+std::uint64_t(i)*stride;
        const auto type=signatureWord(record);
        if(type==sampler)continue;
        if(type<cbv||type>lastUavType){result.complete=false;continue;}
        const auto first=signatureWord(record+8),last=signatureWord(record+12);
        if(type>=firstUavType)result.usesUav=true;
        if(first>last||last==UINT32_MAX){result.complete=false;continue;}
        const auto kind=type==cbv?IRDescriptorRangeTypeCBV:type<firstUavType?IRDescriptorRangeTypeSRV:IRDescriptorRangeTypeUAV;
        result.ranges.push_back({kind,signatureWord(record+4),first,last});
    }
    return result;
}

bool shaderUsesInlineRaytracing(const std::vector<std::uint8_t> &dxil)
{
    return (shaderFeatureFlags(dxil.data(),dxil.size())&0x100000u)!=0;
}

static void configureCompiler(IRCompiler *compiler,const MetalDevice &device,const ShaderCompileSettings &settings,bool configureRoot=true)
{
    IRCompilerSetCompatibilityFlags(compiler, settings.compatibility);
    IRCompilerUnsafePositionInvariance(compiler,device.unsafePositionInvariance());
    IRCompilerSupportUnAlignedTypedBuffers(compiler,true);
    IRCompilerSupportRGB32TypedBuffers(compiler,ordinaryRgb32TypedBuffersPolicy()!=0);
    IRCompilerSupportGloballyCoherent(compiler,true);
    const auto osVersion=[NSProcessInfo processInfo].operatingSystemVersion;
    const bool recentOS=osVersion.majorVersion>14||(osVersion.majorVersion==14&&osVersion.minorVersion>=4);
    const bool enableYield=recentOS&&(settings.minimumFamily==IRGPUFamilyApple9||settings.minimumFamily==IRGPUFamilyApple10);
    IRCompilerEnableShaderDetection(compiler,recentOS&&settings.minimumFamily>=IRGPUFamilyApple8&&settings.minimumFamily<=IRGPUFamilyApple10);
    IRCompilerEnableYield(compiler,enableYield,static_cast<DXIL2AIRYieldMode>(enableYield?3:0),enableYield?128:0,enableYield?2048:0);
    IRCompilerEnableGOSPayloadReadWA(compiler,true);
    IRCompilerPatchFloatToUnorm(compiler,true);
    IRCompilerEnableFP64Emulation(compiler,true);
    IRCompilerEnableGeometryAndTessellationEmulation(compiler, settings.geometryEmulation);
    IRCompilerSetStageInGenerationMode(compiler,
        IRStageInCodeGenerationModeUseSeparateStageInFunction);
    IRCompilerSetValidationFlags(compiler, IRCompilerValidationFlagNone);
    const auto targetTriple=std::string("air64-apple-macosx")+std::to_string(static_cast<unsigned>(osVersion.majorVersion))+"."+
        std::to_string(static_cast<unsigned>(osVersion.minorVersion))+"."+std::to_string(static_cast<unsigned>(osVersion.patchVersion));
    IRCompilerSetTargetTriple(compiler,targetTriple.c_str());
    IRCompilerSetMinimumGPUFamily(compiler, settings.minimumFamily);
    if(configureRoot){
        IRCompilerSetGlobalRootSignature(compiler,settings.rootSignature);
        IRCompilerIgnoreRootSignature(compiler,settings.rootSignature!=nullptr);
    }
    IRCompilerIgnoreDebugInformation(compiler, true);
}

namespace { id<MTLLibrary> newInlineRayQueryFilter(const MetalDevice &device); }

namespace {
bool populateShaderReflection(NativeShader &result,IRShaderReflection *reflection,const ShaderBytecodeIdentity &identity,
    const ShaderCompileSettings &settings,const std::uint8_t *dxil,std::uint32_t length)
{
    const char *function = IRShaderReflectionGetEntryPointFunctionName(reflection);
    if (!function || !*function)
        return false;
    MTLSize threads = MTLSizeMake(1, 1, 1);
    if (settings.stage == IRShaderStageCompute) {
        IRVersionedCSInfo info{};
        if (!IRShaderReflectionCopyComputeInfo(reflection, IRReflectionVersion_1_0, &info))
            return false;
        const auto &size = info.info_1_0.tg_size;
        threads = MTLSizeMake(size[0], size[1], size[2]);
        IRShaderReflectionReleaseComputeInfo(&info);
        if (!threads.width || !threads.height || !threads.depth)
            return false;
    }
    if(settings.stage==IRShaderStageFragment){
        IRVersionedFSInfo info{};
        if(IRShaderReflectionCopyFragmentInfo(reflection,IRReflectionVersion_1_0,&info)){
            if(info.info_1_0.num_render_targets>=0&&info.info_1_0.num_render_targets<=8)
                result.fragmentTargets=static_cast<std::uint32_t>(info.info_1_0.num_render_targets);
            IRShaderReflectionReleaseFragmentInfo(&info);
        }
    }
    switch (settings.stage) {
    case IRShaderStageVertex: {
        IRVersionedVSInfo info{};
        if (!IRShaderReflectionCopyVertexInfo(reflection, IRReflectionVersion_1_0, &info)) return false;
        result.vertexOutputBytes = info.info_1_0.vertex_output_size_in_bytes;
        IRShaderReflectionReleaseVertexInfo(&info);
        break;
    }
    case IRShaderStageGeometry: {
        IRVersionedGSInfo info{};
        if (!IRShaderReflectionCopyGeometryInfo(reflection, IRReflectionVersion_1_0, &info)) return false;
        const auto &g = info.info_1_0;
        result.geometry = {g.input_primitive,g.max_input_primitives_per_mesh_threadgroup,
            g.max_payload_size_in_bytes,g.instance_count,geometryOutputVertices(dxil,length),g.is_passthrough,
            g.is_passthrough?g.viewport_array_index_record_id:-1,g.is_passthrough?g.rt_array_index_record_id:-1};
        IRShaderReflectionReleaseGeometryInfo(&info);
        break;
    }
    case IRShaderStageHull: {
        IRVersionedHSInfo info{};
        if (!IRShaderReflectionCopyHullInfo(reflection, IRReflectionVersion_1_0,&info)) return false;
        result.hull = info.info_1_0;
        result.hull.patch_constant_function = nullptr;
        IRShaderReflectionReleaseHullInfo(&info);
        break;
    }
    case IRShaderStageDomain: {
        IRVersionedDSInfo info{};
        if (!IRShaderReflectionCopyDomainInfo(reflection, IRReflectionVersion_1_0,&info)) return false;
        result.domain = info.info_1_0;
        IRShaderReflectionReleaseDomainInfo(&info);
        break;
    }
    case IRShaderStageMesh: {
        IRVersionedMSInfo info{};
        if (!IRShaderReflectionCopyMeshInfo(reflection, IRReflectionVersion_1_0,&info)) return false;
        const auto &m = info.info_1_0;
        threads=MTLSizeMake(m.num_threads[0],m.num_threads[1],m.num_threads[2]);
        result.meshPayloadBytes = m.max_payload_size_in_bytes;
        result.meshMaximumVertices=m.max_vertex_output_count;
        result.meshMaximumPrimitives=m.max_primitive_output_count;
        result.meshPrimitiveVertices=m.primitive_topology<=IRMeshShaderPrimitiveTopologyTriangle?
            static_cast<std::uint32_t>(m.primitive_topology)+1:0;
        IRShaderReflectionReleaseMeshInfo(&info);
        break;
    }
    case IRShaderStageAmplification: {
        IRVersionedASInfo info{};
        if (!IRShaderReflectionCopyAmplificationInfo(reflection, IRReflectionVersion_1_0,&info)) return false;
        const auto &m = info.info_1_0;
        threads=MTLSizeMake(m.num_threads[0],m.num_threads[1],m.num_threads[2]);
        result.meshPayloadBytes = m.max_payload_size_in_bytes;
        IRShaderReflectionReleaseAmplificationInfo(&info);
        break;
    }
    default: break;
    }
    result.functionName = function;
    result.threadsPerGroup = threads;
    result.digestLow = identity.digestLow;
    result.digestHigh = identity.digestHigh;
    result.bytecodeLength = identity.length;
    return true;
}

bool needsStreamOutLibrary(const ShaderCompileSettings &settings)
{
    return settings.streamOutput||(settings.forcePassthrough&&settings.stage==IRShaderStageVertex);
}

std::shared_ptr<NativeShader> loadNativeStage(const MetalDevice &device,NSDictionary *record,
    const ShaderBytecodeIdentity &identity,const ShaderCompileSettings &settings,
    const std::uint8_t *dxil,std::uint32_t length,bool useFilter)
{
    if(!record)return nullptr;
    id json=record[@"reflection"],passthrough=record[@"passthrough"],filtered=record[@"inlineFilter"];
    if(![json isKindOfClass:[NSString class]]||![passthrough isKindOfClass:[NSNumber class]]||
        ![filtered isKindOfClass:[NSNumber class]]||[passthrough unsignedLongLongValue]>UINT32_MAX||
        [filtered boolValue]!=useFilter)return nullptr;
    const char *reflectionJson=[json UTF8String];
    if(!reflectionJson)return nullptr;
    std::unique_ptr<IRShaderReflection,decltype(&IRShaderReflectionDestroy)> reflection(
        IRShaderReflectionCreateFromJSON(reflectionJson),IRShaderReflectionDestroy);
    if(!reflection)return nullptr;
    auto result=std::make_shared<NativeShader>();
    if(!populateShaderReflection(*result,reflection.get(),identity,settings,dxil,length))return nullptr;
    result->passthroughPrimitives=[passthrough unsignedIntValue];
    result->library=cachedStageLibrary(device.native(),record[@"library"]);
    if(!result->library)return nullptr;
    if(useFilter){
        result->inlineRayQueryFilterLibrary=newInlineRayQueryFilter(device);
        if(!result->inlineRayQueryFilterLibrary)return nullptr;
    }
    if(needsStreamOutLibrary(settings)){
        result->streamOutLibrary=cachedStageLibrary(device.native(),record[@"streamOut"]);
        if(!result->streamOutLibrary)return nullptr;
    }
    if(settings.stage==IRShaderStageVertex&&settings.graphics){
        result->stageInLibrary=cachedStageLibrary(device.native(),record[@"stageIn"]);
        if(!result->stageInLibrary)return nullptr;
    }
    return result;
}
}

std::shared_ptr<const NativeShader> compileShader(const MetalDevice &device,
    const std::uint8_t *dxil, std::uint32_t length,
    const ShaderCompileSettings &settings, std::uint32_t &converterError)
{
    converterError = 0;
    if (!dxil || !length || settings.stage == IRShaderStageInvalid || (settings.rootSignature&&!settings.rootKey) ||
        (settings.graphics&&settings.graphics->elementCount>VertexInputElements))
        return nullptr;

    ShaderBytecodeIdentity identity{};
    shaderBytecodeIdentity(&identity,
        reinterpret_cast<char *>(const_cast<std::uint8_t *>(dxil)), length);
    const auto fragment=settings.stage==IRShaderStageFragment&&settings.graphics?fragmentPolicy(settings):FragmentPolicyValues{};
    auto key=shaderStageKey(identity,dxil,settings,fragment);
    return device.compileCachedShader(std::move(key),converterError,[&](const std::vector<std::byte> &cacheKey)->std::shared_ptr<const NativeShader>{
    const bool filterStage=settings.stage==IRShaderStageCompute||(!settings.geometryEmulation&&
        (settings.stage==IRShaderStageVertex||settings.stage==IRShaderStageFragment||
         settings.stage==IRShaderStageMesh||settings.stage==IRShaderStageAmplification));
    const bool useFilter=filterStage&&(shaderFeatureFlags(dxil,length)&0x100000u)&&useRaytracingEdgeFilter(device);
    auto &disk=nativeStageDiskCache();
    auto path=disk.path(device,cacheKey,useFilter);
    if(auto cached=loadNativeStage(device,disk.load(path),identity,settings,dxil,length,useFilter))return cached;
    NSMutableDictionary *cacheRecord=path?[NSMutableDictionary dictionary]:nil;
    std::unique_ptr<IRCompiler, decltype(&IRCompilerDestroy)> compiler(
        IRCompilerCreate(), IRCompilerDestroy);
    if (!compiler)
        return nullptr;

    configureCompiler(compiler.get(),device,settings);
    if (settings.graphics) {
        if(settings.stage==IRShaderStageVertex||settings.stage==IRShaderStageHull||
            settings.stage==IRShaderStageDomain||settings.stage==IRShaderStageGeometry){
            const bool streamOut=(settings.graphics->streamOutput.count!=0&&
                (settings.stage==IRShaderStageGeometry||
                 (settings.stage==IRShaderStageVertex&&!settings.graphics->geometry)))||
                (settings.forcePassthrough&&settings.stage==IRShaderStageVertex);
            IRCompilerSetStreamOutEnabled(compiler.get(),streamOut);
            IRCompilerSetStripCutIndex(compiler.get(),static_cast<IRStripCutIndex>(settings.graphics->stripCut));
        }
        if(settings.stage==IRShaderStageVertex||settings.stage==IRShaderStageGeometry)
            IRCompilerSetTessellationEnabled(compiler.get(),settings.graphics->hull!=0);
        if(settings.stage==IRShaderStageVertex){
            IRCompilerSetVertexViewportIndexID(compiler.get(),settings.vertexViewportIndex);
            IRCompilerSetVertexRenderTargetIndexID(compiler.get(),settings.vertexRenderTargetIndex);
        }
        if(settings.stage==IRShaderStageDomain){
            IRCompilerSetHasGeometryShader(compiler.get(),settings.graphics->geometry!=0);
            IRCompilerSetTessellatorOutputPrimitive(compiler.get(),settings.tessellatorOutput);
        }
        if(settings.stage==IRShaderStageVertex&&settings.graphics->topology==IRInputTopologyPoint)
            IRCompilerSetInputTopology(compiler.get(),IRInputTopologyPoint);
        if (settings.stage == IRShaderStageFragment) {
            applyFragmentPolicy(compiler.get(),fragment);
            if(settings.graphics->pipelineFlags&NativeFramebufferLogic)
                IRCompilerSetFramebufferFetchResourceSpace(compiler.get(),framebufferFetchSpace);
        }
    }

    std::unique_ptr<IRObject, decltype(&IRObjectDestroy)> input(
        IRObjectCreateFromDXIL(dxil, length, IRBytecodeOwnershipCopy), IRObjectDestroy);
    if (!input)
        return nullptr;
    IRError *error = nullptr;
    std::unique_ptr<IRObject, decltype(&IRObjectDestroy)> compiled(
        IRCompilerAllocCompileAndLink(compiler.get(), settings.entryPoint, input.get(), &error),
        IRObjectDestroy);
    if (error) {
        converterError = IRErrorGetCode(error);
        std::fprintf(stderr,"Native Apple shader converter: stage=%u bytes=%u error=0x%x\n",
            static_cast<unsigned>(settings.stage),length,converterError);
        IRErrorDestroy(error);
    }
    if (!compiled || IRObjectGetMetalIRShaderStage(compiled.get()) != settings.stage)
        return nullptr;
    std::unique_ptr<IRShaderReflection, decltype(&IRShaderReflectionDestroy)> reflection(
        IRShaderReflectionCreate(), IRShaderReflectionDestroy);
    if (!reflection || !IRObjectGetReflection(compiled.get(), settings.stage, reflection.get()))
        return nullptr;
    auto result=std::make_shared<NativeShader>();
    if(!populateShaderReflection(*result,reflection.get(),identity,settings,dxil,length))return nullptr;
    std::unique_ptr<IRMetalLibBinary, decltype(&IRMetalLibBinaryDestroy)> binary(
        IRMetalLibBinaryCreate(), IRMetalLibBinaryDestroy);
    if (!binary || !IRObjectGetMetalLibBinary(compiled.get(), settings.stage, binary.get()))
        return nullptr;

    dispatch_data_t data = IRMetalLibGetBytecodeData(binary.get());
    if (!data)
        return nullptr;
    dispatch_data_t repaired=nullptr;
    if(settings.stage==IRShaderStageFragment&&fragmentStencilExport(dxil,length)&&!repairedShaderLibrary(data,repaired))return nullptr;
    id<MTLLibrary> inlineQueryFilter=nil;
    dispatch_data_t filtered=nullptr;
    const auto nativeData=repaired?repaired:data;
    if(useFilter&&
        repairedShaderLibrary(nativeData,filtered,true)&&filtered)inlineQueryFilter=newInlineRayQueryFilter(device);
    NSError *metalError = nil;
    id<MTLLibrary> library = [device.native() newLibraryWithData:inlineQueryFilter?filtered:nativeData error:&metalError];
    if(!library&&inlineQueryFilter){
        [inlineQueryFilter release];inlineQueryFilter=nil;metalError=nil;
        library=[device.native() newLibraryWithData:nativeData error:&metalError];
    }
    if(library)cacheLibraryData(cacheRecord,@"library",inlineQueryFilter?filtered:nativeData);
    if(filtered)dispatch_release(filtered);
    if(repaired)dispatch_release(repaired);
    if (!library) {
        [inlineQueryFilter release];
        if(metalError) NSLog(@"ASB native shader library failed: %@",metalError);
        return nullptr;
    }
    result->library = library;
    result->inlineRayQueryFilterLibrary=inlineQueryFilter;
    if(settings.streamOutput&&settings.streamOutput->count){
        result->streamOutLibrary=streamOutLibrary(device.native(),compiler.get(),reflection.get(),dxil,length,
            *settings.streamOutput,result->passthroughPrimitives,cacheRecord);
        if(!result->streamOutLibrary)return nullptr;
    }else if(settings.streamOutput||(settings.forcePassthrough&&settings.stage==IRShaderStageVertex)){
        result->streamOutLibrary=emptyStreamOutLibrary(device.native(),compiler.get(),reflection.get(),cacheRecord);
        if(!result->streamOutLibrary)return nullptr;
    }
    if (settings.stage == IRShaderStageVertex && settings.graphics) {
        result->stageInLibrary = stageInLibrary(device.native(), compiler.get(), reflection.get(), *settings.graphics,dxil,length,cacheRecord);
        if (!result->stageInLibrary)
            return nullptr;
        if(settings.geometryEmulation&&!result->passthroughPrimitives){
            auto json=IRShaderReflectionCopyJSONString(reflection.get());
            if(json){
                auto data=[NSData dataWithBytes:json length:std::strlen(json)];
                IRShaderReflectionReleaseString(json);
                NSError *jsonError=nil;
                id reflected=[NSJSONSerialization JSONObjectWithData:data options:0 error:&jsonError];
                if([reflected isKindOfClass:[NSDictionary class]]){
                    id state=reflected[@"state"];
                    if([state isKindOfClass:[NSDictionary class]])
                        result->passthroughPrimitives=[state[@"max_primitives_per_mesh_threadgroup"] unsignedIntValue];
                }
            }
        }
    }
    if(cacheRecord&&cacheRecord[@"library"]&&(!result->stageInLibrary||cacheRecord[@"stageIn"])&&
        (!result->streamOutLibrary||cacheRecord[@"streamOut"])&&(bool(result->inlineRayQueryFilterLibrary)==useFilter)){
        const auto json=IRShaderReflectionCopyJSONString(reflection.get());
        if(json){
            auto reflectionJson=[NSString stringWithUTF8String:json];
            IRShaderReflectionReleaseString(json);
            if(reflectionJson){
                cacheRecord[@"reflection"]=reflectionJson;
                cacheRecord[@"passthrough"]=@(result->passthroughPrimitives);
                cacheRecord[@"inlineFilter"]=@(useFilter);
                disk.store(path,cacheRecord);
            }
        }
    }
    return result;
    });
}

id<MTLFunction> compileRaytracingFunction(const MetalDevice &device,const RaytracingCompileSettings &settings,
    const RaytracingShaderInput &source,const RaytracingShaderInput *anyHit,std::uint32_t &converterError)
{
    converterError=0;
    const auto family=static_cast<IRGPUFamily>(FindMaximumGPUFamily(device.native()));
    if(family<IRGPUFamilyApple10)return nil;
    std::unique_ptr<IRCompiler,decltype(&IRCompilerDestroy)> compiler(IRCompilerCreate(),IRCompilerDestroy);
    if(!compiler)return nil;
    ShaderCompileSettings common{settings.stage,family,settings.globalRoot,nullptr,
        nativeCompilerCompatibility(device.native())};
    configureCompiler(compiler.get(),device,common,false);
    if(settings.globalRoot)IRCompilerSetGlobalRootSignature(compiler.get(),settings.globalRoot);
    if(settings.localRoot)IRCompilerSetLocalRootSignature(compiler.get(),settings.localRoot);
    IRCompilerSetShaderID(compiler.get(),settings.shaderId);
    IRCompilerAppendShaderIDToEntryPointName(compiler.get(),true);
    IRCompilerIgnoreRootSignature(compiler.get(),false);
    IRCompilerSetDebugRTArguments(compiler.get(),false,false,false,false,true,false,false,false);
    IRCompilerSetHitgroupType(compiler.get(),settings.procedural?IRHitGroupTypeProceduralPrimitive:IRHitGroupTypeTriangles);
    std::unique_ptr<IRRayTracingPipelineConfiguration,decltype(&IRRayTracingPipelineConfigurationDestroy)> configuration(
        IRRayTracingPipelineConfigurationCreate(),IRRayTracingPipelineConfigurationDestroy);
    if(!configuration)return nil;
    IRRayTracingPipelineConfigurationSetMaxAttributeSizeInBytes(configuration.get(),settings.attributes);
    IRRayTracingPipelineConfigurationSetPipelineFlags(configuration.get(),static_cast<IRRaytracingPipelineFlags>(settings.flags));
    IRRayTracingPipelineConfigurationSetMaxRecursiveDepth(configuration.get(),settings.recursion);
    IRRayTracingPipelineConfigurationSetRayGenerationCompilationMode(configuration.get(),IRRayGenerationCompilationVisibleFunction);
    IRRayTracingPipelineConfigurationSetIntersectionFunctionCompilationMode(configuration.get(),useRaytracingEdgeFilter(device)?
        IRIntersectionFunctionCompilationVisibleFunction:IRIntersectionFunctionCompilationIntersectionFunctionBufferFunction);
    IRRayTracingPipelineConfigurationEnableDirectStateAccess(configuration.get(),false);
    IRCompilerSetRayTracingPipelineConfiguration(compiler.get(),configuration.get());

    using Input=std::unique_ptr<IRObject,decltype(&IRObjectDestroy)>;
    auto object=[](const RaytracingShaderInput &input){
        return Input(input.bytes?IRObjectCreateFromDXIL(reinterpret_cast<const char *>(input.bytecode),input.bytes):nullptr,IRObjectDestroy);
    };
    auto first=object(source);
    auto second=anyHit?object(*anyHit):Input(nullptr,IRObjectDestroy);
    if((source.bytes&&!first)||(anyHit&&!second)||(!first&&!second))return nil;
    IRError *error=nullptr;
    const bool separateLibraries=first&&second&&(source.bytes!=anyHit->bytes||
        std::memcmp(source.bytecode,anyHit->bytecode,source.bytes)!=0);
    std::vector<std::string> entries;
    if(first)entries.emplace_back(source.entry);
    if(second)entries.emplace_back(anyHit->entry);
    static std::mutex rayLinkMutex;
    Input compiled(nullptr,IRObjectDestroy);
    {
        std::lock_guard<std::mutex> lock(rayLinkMutex);
        compiled.reset(separateLibraries?
            IRCompilerAllocCombineCompileAndLink(compiler.get(),source.entry,first.get(),anyHit->entry,second.get(),&error):
            IRCompilerAllocCompileAndLink(compiler.get(),entries,first?first.get():second.get(),&error));
    }
    if(error){
        converterError=IRErrorGetCode(error);IRErrorDestroy(error);
        std::fprintf(stderr,"ASB native raytracing compiler: stage=%u error=0x%x\n",unsigned(settings.stage),converterError);
    }
    if(!compiled)return nil;
    const auto stage=IRObjectGetMetalIRShaderStage(compiled.get());
    std::unique_ptr<IRShaderReflection,decltype(&IRShaderReflectionDestroy)> reflection(IRShaderReflectionCreate(),IRShaderReflectionDestroy);
    std::unique_ptr<IRMetalLibBinary,decltype(&IRMetalLibBinaryDestroy)> binary(IRMetalLibBinaryCreate(),IRMetalLibBinaryDestroy);
    if(!reflection||!binary||!IRObjectGetReflection(compiled.get(),stage,reflection.get())||
        !IRObjectGetMetalLibBinary(compiled.get(),stage,binary.get()))return nil;
    auto data=IRMetalLibGetBytecodeData(binary.get());if(!data)return nil;
    NSError *nativeError=nil;
    id<MTLLibrary> library=[device.native() newLibraryWithData:data error:&nativeError];
    if(!library){if(nativeError)NSLog(@"ASB native raytracing library: %@",nativeError);return nil;}
    const char *entry=IRShaderReflectionGetEntryPointFunctionName(reflection.get());
    NSString *name=entry&&*entry?[NSString stringWithUTF8String:entry]:nil;
    if(!name||![library.functionNames containsObject:name])
        name=library.functionNames.count==1?library.functionNames.firstObject:nil;
    id<MTLFunction> function=nil;
    if(name){
        if(settings.stage==IRShaderStageIntersection&&!useRaytracingEdgeFilter(device)){
            auto descriptor=[MTLIntersectionFunctionDescriptor new];descriptor.name=name;
            descriptor.options=MTLFunctionOptionCompileToBinary|MTLFunctionOptionPipelineIndependent;
            function=[library newIntersectionFunctionWithDescriptor:descriptor error:&nativeError];[descriptor release];
        }else{
            auto descriptor=[MTLFunctionDescriptor new];descriptor.name=name;
            if(settings.binaryLink)descriptor.options=MTLFunctionOptionCompileToBinary;
            function=[library newFunctionWithDescriptor:descriptor error:&nativeError];[descriptor release];
        }
    }
    [library release];
    if(!function&&nativeError)NSLog(@"ASB native raytracing function: %@",nativeError);
    return function;
}

namespace {
struct RaytracingEdgeWrapper {
    const unsigned char *original;
    std::size_t originalBytes;
    const unsigned char *linked;
    std::size_t linkedBytes;
};
#include <raytracing-edge-filter.inc>

id<MTLLibrary> newInlineRayQueryFilter(const MetalDevice &device)
{
    if(inlineRayQueryFilter.empty())return nil;
    auto data=dispatch_data_create(inlineRayQueryFilter.data(),inlineRayQueryFilter.size(),
        dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    if(!data)return nil;
    NSError *error=nil;
    auto library=[device.native() newLibraryWithData:data error:&error];
    dispatch_release(data);
    return library;
}

bool matchesEdgeWrapper(dispatch_data_t data,const RaytracingEdgeWrapper &wrapper)
{
    if(!data||dispatch_data_get_size(data)!=wrapper.originalBytes)return false;
    const void *bytes=nullptr;
    std::size_t size=0;
    auto mapping=dispatch_data_create_map(data,&bytes,&size);
    if(!mapping)return false;
    const bool matches=size==wrapper.originalBytes&&std::memcmp(bytes,wrapper.original,size)==0;
    dispatch_release(mapping);
    return matches;
}

dispatch_data_t linkedEdgeWrapper(const RaytracingEdgeWrapper &wrapper)
{
    return dispatch_data_create(wrapper.linked,wrapper.linkedBytes,dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),
        ^{});
}

dispatch_data_t synthesizeRaytracingLibrary(const MetalDevice &device,IRShaderStage stage,bool procedural,std::uint32_t attributes)
{
    const auto family=static_cast<IRGPUFamily>(FindMaximumGPUFamily(device.native()));
    if(family<IRGPUFamilyApple10)return nil;
    const bool dispatch=stage==IRShaderStageRayGeneration;
    std::unique_ptr<IRCompiler,decltype(&IRCompilerDestroy)> compiler(IRCompilerCreate(),IRCompilerDestroy);
    std::unique_ptr<IRMetalLibBinary,decltype(&IRMetalLibBinaryDestroy)> binary(IRMetalLibBinaryCreate(),IRMetalLibBinaryDestroy);
    std::unique_ptr<IRRayTracingPipelineConfiguration,decltype(&IRRayTracingPipelineConfigurationDestroy)> configuration(
        IRRayTracingPipelineConfigurationCreate(),IRRayTracingPipelineConfigurationDestroy);
    if(!compiler||!binary||!configuration)return nil;
    ShaderCompileSettings common{stage,family,nullptr,nullptr,nativeCompilerCompatibility(device.native())};
    configureCompiler(compiler.get(),device,common,false);
    IRCompilerSetHitgroupType(compiler.get(),procedural?IRHitGroupTypeProceduralPrimitive:IRHitGroupTypeTriangles);
    if(!dispatch)IRRayTracingPipelineConfigurationSetMaxAttributeSizeInBytes(configuration.get(),attributes);
    IRRayTracingPipelineConfigurationSetRayGenerationCompilationMode(configuration.get(),IRRayGenerationCompilationVisibleFunction);
    IRRayTracingPipelineConfigurationSetIntersectionFunctionCompilationMode(configuration.get(),IRIntersectionFunctionCompilationVisibleFunction);
    IRRayTracingPipelineConfigurationEnableDirectStateAccess(configuration.get(),false);
    IRCompilerSetRayTracingPipelineConfiguration(compiler.get(),configuration.get());
    const auto success=dispatch?IRMetalLibSynthesizeIndirectRayDispatchFunction(compiler.get(),binary.get()):
        IRMetalLibSynthesizeIndirectIntersectionFunction(compiler.get(),binary.get());
    if(!success)return nil;
    auto data=IRMetalLibGetBytecodeData(binary.get());
    if(data)dispatch_retain(data);
    return data;
}
}

bool useRaytracingEdgeFilter(const MetalDevice &device)
{
    if(edgeWrappers.empty()||FindMaximumGPUFamily(device.native())<IRGPUFamilyApple10)return false;
    static const bool compatible=[&]{
        for(std::uint32_t attributes=0;attributes<edgeWrappers.size();++attributes){
            const auto &wrapper=edgeWrappers[attributes];
            auto original=synthesizeRaytracingLibrary(device,IRShaderStageIntersection,false,attributes);
            const bool matches=matchesEdgeWrapper(original,wrapper);
            if(original)dispatch_release(original);
            if(!matches)return false;
            auto linked=linkedEdgeWrapper(wrapper);
            if(!linked)return false;
            auto library=[device.native() newLibraryWithData:linked error:nullptr];
            dispatch_release(linked);
            if(!library)return false;
            [library release];
        }
        return true;
    }();
    return compatible;
}

id<MTLFunction> synthesizeIndirectRayFunction(const MetalDevice &device,IRShaderStage stage,bool procedural,std::uint32_t attributes)
{
    const bool dispatch=stage==IRShaderStageRayGeneration;
    dispatch_data_t data=nil;
    if(dispatch||procedural)data=synthesizeRaytracingLibrary(device,stage,procedural,attributes);
    else if(attributes<edgeWrappers.size())data=linkedEdgeWrapper(edgeWrappers[attributes]);
    if(!data)return nil;
    NSError *error=nil;
    auto library=[device.native() newLibraryWithData:data error:&error];
    dispatch_release(data);
    if(!library){if(error)NSLog(@"ASB indirect ray function library: %@",error);return nil;}
    auto name=dispatch?@"RaygenIndirection":procedural?@"irconverter.wrapper.intersection.function.procedural":
        @"irconverter.wrapper.intersection.function.triangle";
    if(![library.functionNames containsObject:name]&&library.functionNames.count==1)name=library.functionNames.firstObject;
    auto function=[library newFunctionWithName:name];
    [library release];
    if(function&&function.functionType!=(dispatch?MTLFunctionTypeKernel:MTLFunctionTypeIntersection)){
        [function release];return nil;
    }
    return function;
}

} // namespace asb
