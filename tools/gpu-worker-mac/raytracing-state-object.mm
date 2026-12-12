#include "raytracing-state-object.h"
#include "native-utility-library.h"
#include "metal-state-conversions.h"
#define BOOL ASBWindowsBOOL
#define D3D12_IGNORE_SDK_LAYERS
#include <unknwn.h>
#include <d3d12.h>
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL
#include <atomic>
#include <map>
#include <optional>

namespace asb {

struct NativeRayFunction {
    id<MTLFunction> function=nil;
    id<MTLFunctionHandle> directHandle=nil;
    std::uint64_t handle=0;
    IRShaderStage stage=IRShaderStageInvalid;
    bool usesAtomic64=false,binaryLink=false;
    std::shared_ptr<NativeRootSignature> localMetadataRoot;
    ~NativeRayFunction(){[directHandle release];[function release];}
};

namespace {
using namespace state_object;
using Function=std::shared_ptr<NativeRayFunction>;
using Root=NativeStateObject::Root;
using Export=NativeStateObject::Export;
using Associations=NativeStateObject::Associations;

IRShaderStage compilerStage(std::uint32_t kind)
{
    switch(kind){
    case rayGenerationKind:return IRShaderStageRayGeneration;
    case intersectionKind:return IRShaderStageIntersection;
    case anyHitKind:return IRShaderStageAnyHit;
    case closestHitKind:return IRShaderStageClosestHit;
    case missKind:return IRShaderStageMiss;
    case callableKind:return IRShaderStageCallable;
    default:return IRShaderStageInvalid;
    }
}

RaytracingShaderInput shaderInput(const Export &entry)
{
    if(!entry)return {};
    return {entry->library->dxil.data(),entry->library->dxil.size(),entry->entry.c_str()};
}

Function compileFunction(const MetalDevice &device,const Associations &association,IRShaderStage stage,
    bool procedural,bool binaryLink,const Export &source,const Export &anyHit,std::uint32_t &error)
{
    if(!association.shader||(source&&(!source->library||externalLibraryDependencies(*source->library)))||
        (anyHit&&(!anyHit->library||externalLibraryDependencies(*anyHit->library))))return {};
    static std::atomic<std::uint64_t> functionSequence{0},visibleSequence{0};
    const auto root=[](const std::optional<Root> &r){return r&&*r?(*r)->compilerRoot:nullptr;};
    auto global=root(association.global),local=root(association.local);
    const bool localMetadata=(source&&source->library->usesLocalMetadata)||(anyHit&&anyHit->library->usesLocalMetadata);
    Root localProjection;
    if(localMetadata&&association.local&&*association.local){
        localProjection=(*association.local)->rayMetadataRoot;
        if(localProjection)local=localProjection->compilerRoot;
    }
    const bool atomic64=(source&&source->library->usesAtomic64)||(anyHit&&anyHit->library->usesAtomic64);
    if(atomic64&&(!global||!(*association.global)->atomic64Lock))return {};
    Root empty;
    if(!global&&!local){
        const RootSignatureHeader header{};
        empty=createRootSignature(device,&header,sizeof(header),error);
        if(!empty)return {};
        global=empty->compilerRoot;
    }
    RaytracingCompileSettings settings{stage,global,local,association.shader->second,
        association.pipeline?association.pipeline->second:0,association.pipeline?int(association.pipeline->first):
        IRRayTracingUnlimitedRecursionDepth,procedural,binaryLink,"rt_"+std::to_string(++functionSequence)};
    auto result=std::make_shared<NativeRayFunction>();
    const auto first=shaderInput(source),second=shaderInput(anyHit);
    result->function=compileRaytracingFunction(device,settings,first,anyHit?&second:nullptr,error);
    if(!result->function)return {};
    result->stage=stage;result->usesAtomic64=atomic64;result->binaryLink=binaryLink;
    result->localMetadataRoot=std::move(localProjection);
    if(stage==IRShaderStageIntersection&&!useRaytracingEdgeFilter(device)){
        result->directHandle=[[device.native() functionHandleWithFunction:result->function] retain];
        if(!result->directHandle)return {};
        result->handle=result->directHandle.gpuResourceID._impl;
    }else{
        if(result->function.functionType!=MTLFunctionTypeVisible)return {};
        result->handle=++visibleSequence;
        if(result->handle>UINT32_MAX)return {};
    }
    return result->handle?result:nullptr;
}

std::uint64_t localSamplers(const Associations &association)
{return association.local&&*association.local?(*association.local)->staticSamplers.gpuAddress:0;}

bool compileExport(const MetalDevice &device,const Export &entry,bool binaryLink,std::uint32_t &error)
{
    if(entry->identifier||!entry->dispatchable())return true;
    if(entry->kind==groupKind){
        if(entry->closest){
            entry->shader=compileFunction(device,entry->associations,IRShaderStageClosestHit,entry->groupType!=0,binaryLink,
                entry->closest,{},error);
            if(!entry->shader)return false;
        }
        if(entry->intersection||entry->anyHit){
            entry->intersectionFunction=compileFunction(device,entry->associations,IRShaderStageIntersection,
                entry->groupType!=0,binaryLink,entry->intersection,entry->anyHit,error);
            if(!entry->intersectionFunction)return false;
        }
        entry->identifier=std::make_shared<const StateShaderIdentifier>(ShaderIdentifierWire{
            entry->intersectionFunction?entry->intersectionFunction->handle:0,
            entry->shader?entry->shader->handle:0,localSamplers(entry->associations),0});
    }else{
        entry->shader=compileFunction(device,entry->associations,compilerStage(entry->kind),false,binaryLink,entry,{},error);
        if(!entry->shader)return false;
        entry->identifier=std::make_shared<const StateShaderIdentifier>(ShaderIdentifierWire{
            0,entry->shader->handle,localSamplers(entry->associations),0});
    }
    return true;
}

bool linkPipeline(const MetalDevice &device,NativeStateObject &object,std::uint32_t recursion,std::uint32_t attributes)
{
    const bool edgeFilter=useRaytracingEdgeFilter(device);
    const auto own=[](id<MTLFunction> function){return function?[function autorelease]:nil;};
    id<MTLFunction> kernel=nil,triangle=nil,procedural=nil;
    if(edgeFilter){
        kernel=own(synthesizeIndirectRayFunction(device,IRShaderStageRayGeneration,false,attributes));
        triangle=own(synthesizeIndirectRayFunction(device,IRShaderStageIntersection,false,attributes));
        procedural=own(synthesizeIndirectRayFunction(device,IRShaderStageIntersection,true,attributes));
        if(!triangle||!procedural)return false;
    }else{
        auto library=newNativeUtilityLibrary(device.native());if(!library)return false;
        kernel=own([library newFunctionWithName:@"RaygenIndirection"]);[library release];
    }
    if(!kernel)return false;
    std::map<std::uint64_t,Function> visible,intersections;
    for(const auto &[name,entry]:object.exports){
        if(entry->shader){
            object.usesAtomic64|=entry->shader->usesAtomic64;
            object.usesLocalMetadata|=bool(entry->shader->localMetadataRoot);
            visible.emplace(entry->shader->handle,entry->shader);
        }
        if(entry->intersectionFunction){
            object.usesAtomic64|=entry->intersectionFunction->usesAtomic64;
            object.usesLocalMetadata|=bool(entry->intersectionFunction->localMetadataRoot);
            auto &table=edgeFilter?visible:intersections;
            table.emplace(entry->intersectionFunction->handle,entry->intersectionFunction);
        }
    }
    auto functions=[NSMutableArray<id<MTLFunction>> array];
    auto binary=[NSMutableArray<id<MTLFunction>> array];
    auto groups=[NSMutableDictionary<NSString *,NSMutableArray<id<MTLFunction>> *> dictionary];
    if(edgeFilter){[functions addObject:triangle];[functions addObject:procedural];}
    for(const auto &[handle,entry]:visible){
        if(entry->binaryLink)[binary addObject:entry->function];
        else [functions addObject:entry->function];
        if(edgeFilter)continue;
        NSString *group=entry->stage==IRShaderStageRayGeneration?@"rayGen":
            entry->stage==IRShaderStageClosestHit?@"closestHit":entry->stage==IRShaderStageMiss?@"miss":nil;
        if(group){auto list=groups[group];if(!list){list=[NSMutableArray array];groups[group]=list;}[list addObject:entry->function];}
    }
    for(const auto &[handle,entry]:intersections)[binary addObject:entry->function];
    auto linked=[MTLLinkedFunctions linkedFunctions];linked.functions=functions;
    if(!edgeFilter||binary.count)linked.binaryFunctions=binary;
    if(!edgeFilter)linked.groups=groups;
    auto descriptor=[MTLComputePipelineDescriptor new];descriptor.computeFunction=kernel;descriptor.linkedFunctions=linked;
    descriptor.threadGroupSizeIsMultipleOfThreadExecutionWidth=YES;descriptor.maxTotalThreadsPerThreadgroup=32;
    descriptor.maxCallStackDepth=recursion+1;
    NSError *error=nil;
    object.state=[device.native() newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:&error];
    [descriptor release];
    if(!object.state){if(error)NSLog(@"ASB native raytracing pipeline: %@",error);return false;}
    if(edgeFilter){
        auto intersectionDescriptor=[MTLIntersectionFunctionTableDescriptor new];
        intersectionDescriptor.functionCount=2;
        object.intersectionTable=[object.state newIntersectionFunctionTableWithDescriptor:intersectionDescriptor];
        [intersectionDescriptor release];
        auto triangleHandle=[object.state functionHandleWithFunction:triangle];
        auto proceduralHandle=[object.state functionHandleWithFunction:procedural];
        if(!object.intersectionTable||!triangleHandle||!proceduralHandle)return false;
        [object.intersectionTable setFunction:triangleHandle atIndex:0];
        [object.intersectionTable setFunction:proceduralHandle atIndex:1];
    }
    auto tableDescriptor=[MTLVisibleFunctionTableDescriptor new];
    tableDescriptor.functionCount=visible.empty()?1:visible.rbegin()->first+1;
    object.visibleTable=[object.state newVisibleFunctionTableWithDescriptor:tableDescriptor];[tableDescriptor release];
    if(!object.visibleTable)return false;
    for(const auto &[index,entry]:visible){
        auto handle=[object.state functionHandleWithFunction:entry->function];
        if(!handle)return false;
        [object.visibleTable setFunction:handle atIndex:index];
    }
    return true;
}

std::uint32_t compileNativeGraph(const MetalDevice &device,NativeWorkGraphProgram &program,
    const std::vector<WorkGraphLibraryInput> &graphInputs,std::uint32_t &converterError)
{
    const auto &graph=program.graph;
    std::vector<WorkGraphNodeBindings> bindings;
    bindings.reserve(graph.nodes.size());
    for(std::size_t i=0;i<graph.nodes.size();++i){
        const auto &global=program.globalRoots[i],&local=program.localRoots[i];
        bindings.push_back({global?global->compilerRoot:nullptr,local?local->compilerRoot:nullptr});
    }
    std::vector<Root> recordRoots;
    if(graph.wire.flags&WorkGraphProjectedRecords){
        Root base;
        for(const auto &root:program.globalRoots)if(root){base=root;break;}
        if(!base){
            const RootSignatureHeader empty{};
            base=createRootSignature(device,&empty,sizeof(empty),converterError);
            if(!base)return invalidArgument;
        }
        RootParameterWire record{};record.type=D3D12_ROOT_PARAMETER_TYPE_UAV;
        record.visibility=D3D12_SHADER_VISIBILITY_ALL;record.registerSpace=workGraphRecordSpace;
        record.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
        const auto recordCompanion=[&](const Root &source)->Root{
            Root root=source;
            if(!root->atomic64Lock){
                RootParameterWire lock=record;lock.registerSpace=atomic64LockSpace;
                root=createRootCompanion(device,*root,lock,0);
                if(!root)return {};
                root->atomic64Lock=[device.atomic64Lock() retain];
                if(!root->atomic64Lock)return {};
                root->atomic64LockOffset=root->arguments.back().offset;
            }
            return createRootCompanion(device,*root,record,0);
        };
        program.recordRootAddsLock=!base->atomic64Lock;
        program.recordRoot=recordCompanion(base);
        if(!program.recordRoot)return invalidArgument;
        std::map<const NativeRootSignature *,Root> companions;
        companions.emplace(base.get(),program.recordRoot);
        for(std::size_t i=0;i<bindings.size();++i){
            const auto &root=program.globalRoots[i];
            const auto source=root?root:base;
            auto found=companions.find(source.get());
            if(found==companions.end()){
                auto companion=recordCompanion(source);
                if(!companion)return invalidArgument;
                found=companions.emplace(source.get(),std::move(companion)).first;
            }
            bindings[i].globalRoot=found->second->compilerRoot;
            recordRoots.push_back(found->second);
        }
    }
    auto native=compileWorkGraph(device,graph,graphInputs,bindings,converterError);
    if(!native)return notImplemented;
    if(native->pipelines.size()!=graph.nodes.size()||!program.configureBacking(native->properties))return invalidArgument;
    program.native=std::move(native);
    return 0;
}

}

NativeStateObject::~NativeStateObject(){[intersectionTable release];[visibleTable release];[state release];}
void NativeStateObject::useResources(const std::function<void(id<MTLResource>)> &use) const
{
    if(visibleTable)use(visibleTable);
    if(intersectionTable)use(intersectionTable);
    for(const auto &[name,entry]:exports){
        const auto &root=entry->associations.local;
        if(root&&*root&&(*root)->staticSamplers)use((*root)->staticSamplers);
    }
}
bool NativeStateObject::hasLocalArguments() const
{
    for(const auto &[name,entry]:exports){
        const auto &root=entry->associations.local;
        if(root&&*root&&!(*root)->arguments.empty())return true;
    }
    return false;
}

void NativeStateObject::shaderRecordLayouts(std::vector<ShaderRecordLayout> &layouts) const
{
    layouts.clear();
    if(!usesLocalMetadata)return;
    for(const auto &[name,entry]:exports){
        if(!entry->identifier)continue;
        const auto root=entry->associations.local?*entry->associations.local:nullptr;
        auto companion=entry->shader?entry->shader->localMetadataRoot:nullptr;
        if(!companion&&entry->intersectionFunction)companion=entry->intersectionFunction->localMetadataRoot;
        layouts.push_back({entry->identifier->value,root,std::move(companion)});
    }
}

std::shared_ptr<NativeStateObject> createNativeStateObject(const MetalDevice &device,const void *input,std::size_t size,
    const RootTable &roots,const StateObjectTable &collections,const NativeStateObject *parent,
    std::uint32_t &status,std::uint32_t &converterError)
{
    converterError=0;
    auto object=std::make_shared<NativeStateObject>();
    WorkerGraphDecoder<NativeStateObject> graphDecoder{*object,parent,[&](bool executable){
        return FindMaximumGPUFamily(device.native())>=IRGPUFamilyApple10&&(!executable||device.workGraphsSupported());
    }};
    status=object->decode(input,size,roots,collections,parent,[&]{return device.atomic64Lock()!=nil;},&graphDecoder);
    if(status)return {};
    if(object->type==state_object::executableType){
        status=graphDecoder.compile(roots,[&](NativeWorkGraphProgram &program){
            return compileNativeGraph(device,program,object->workGraphLibraries,converterError);
        });
        return status?nullptr:object;
    }
    auto &exports=object->exports;
    if(exports.empty()){status=0;return object;}
    status=state_object::notImplemented;
    for(auto &[name,entry]:exports){
        if(!compileExport(device,entry,(object->configFlags&4u)!=0,converterError))return {};
    }
    if(object->type==state_object::pipelineType&&!linkPipeline(device,*object,object->pipelineConfig->first,
        object->shaderConfig?object->shaderConfig->second:D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES))return {};
    status=0;return object;
}

}
