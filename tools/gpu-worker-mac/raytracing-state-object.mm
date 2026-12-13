#include "raytracing-state-object.h"
#include "../transport/shader-library-metadata.h"
#include "work-graph.h"
#include "native-utility-library.h"
#include "metal-state-conversions.h"
#define BOOL ASBWindowsBOOL
#define D3D12_IGNORE_SDK_LAYERS
#include <unknwn.h>
#include <d3d12.h>
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL
#include <algorithm>
#include <atomic>
#include <optional>
#include <set>
#include <cstring>

namespace asb {
namespace {

constexpr std::uint32_t collectionType=0,pipelineType=3,executableType=4,groupKind=UINT32_MAX;
constexpr std::uint32_t libraryKind=6,rayGenerationKind=7,intersectionKind=8,anyHitKind=9,
    closestHitKind=10,missKind=11,callableKind=12,nodeKind=15;
constexpr std::uint32_t invalidArgument=0x80070057,notImplemented=0x80004001;

struct Reader {
    const std::uint8_t *data=nullptr;
    std::size_t bytes=0;
    bool take(void *output,std::size_t size)
    {
        if(size>bytes)return false;
        if(size)std::memcpy(output,data,size);
        data+=size;bytes-=size;return true;
    }
    template<class T> bool get(T &value){return take(&value,sizeof(value));}
    bool slice(std::size_t size,Reader &result)
    {
        if(size>bytes)return false;
        result={data,size};data+=size;bytes-=size;return true;
    }
    bool name(std::string &output)
    {
        std::uint32_t length=0;Reader value;
        if(!get(length)||!slice(length,value)||std::memchr(value.data,0,value.bytes))return false;
        output.assign(reinterpret_cast<const char *>(value.data),value.bytes);return true;
    }
    bool read32(std::size_t at,std::uint32_t &value) const
    {
        if(at>bytes||bytes-at<4)return false;
        std::memcpy(&value,data+at,4);return true;
    }
};

bool readGraphLinks(Reader &reader,std::uint32_t nodeCount,std::vector<std::uint32_t> &links)
{
    std::uint32_t count=0;
    if(!reader.get(count)||count>nodeCount||count>reader.bytes/sizeof(std::uint32_t))return false;
    links.resize(count);
    if(!reader.take(links.data(),links.size()*sizeof(std::uint32_t)))return false;
    return std::all_of(links.begin(),links.end(),[nodeCount](auto index){return index<nodeCount;});
}
bool validGraphRecordGrid(const WorkGraphRecordGridWire &grid,std::uint32_t recordBytes)
{
    if(!grid.componentCount)return !grid.byteOffset&&!grid.elementBytes;
    return grid.componentCount<=3&&(grid.elementBytes==2||grid.elementBytes==4)&&
        grid.byteOffset<=recordBytes&&grid.componentCount*grid.elementBytes<=recordBytes-grid.byteOffset;
}
bool readWorkGraph(Reader &reader,WorkGraphDefinition &graph,const NativeStateObject *parent)
{
    if(!reader.get(graph.wire)||!reader.name(graph.name)||graph.name.empty()||
        (graph.wire.flags&~(1u|WorkGraphProjectedRecords|WorkGraphInheritedNodes))||
        !readGraphLinks(reader,graph.wire.nodeCount,graph.entries)||graph.entries.size()!=graph.wire.entryCount)
        return false;
    std::set<std::uint32_t> entrySet(graph.entries.begin(),graph.entries.end());
    if(entrySet.size()!=graph.entries.size())return false;
    const bool inherited=(graph.wire.flags&WorkGraphInheritedNodes)!=0;
    std::size_t priorCount=0;
    std::uint32_t rows=graph.wire.nodeCount;
    const WorkGraphDefinition *prior=nullptr;
    if(inherited){
        if(!parent||!(graph.wire.flags&1u)||!reader.get(rows))return false;
        const auto index=parent->workGraphIndex(graph.name);
        if(index==SIZE_MAX)return false;
        prior=&parent->workGraphs[index]->graph;
        priorCount=prior->nodes.size();
        if(priorCount>graph.wire.nodeCount||rows>graph.wire.nodeCount||
            rows<graph.wire.nodeCount-priorCount)return false;
    }
    if(rows>reader.bytes/sizeof(WorkGraphNodeWire)||
        graph.wire.nodeCount-priorCount>reader.bytes/sizeof(WorkGraphNodeWire))return false;
    if(prior)graph.nodes=prior->nodes;
    graph.nodes.resize(graph.wire.nodeCount);
    std::set<std::uint32_t> supplied;
    for(std::uint32_t i=0;i<rows;++i){
        std::uint32_t index=i;
        if(inherited&&(!reader.get(index)||index>=graph.wire.nodeCount))return false;
        if(!supplied.insert(index).second)return false;
        auto &node=graph.nodes[index];node={};
        auto &w=node.wire;
        if(!reader.get(w)||w.versionAdded>graph.wire.version||w.launch<1||w.launch>3||
            (w.fields&~(WorkGraphProgramEntry|WorkGraphLocalRoot|WorkGraphDispatchGrid|WorkGraphMaxDispatchGrid))||
            (w.sharedInputIndex!=UINT32_MAX&&w.sharedInputIndex>=graph.wire.nodeCount)||
            !validGraphRecordGrid(w.recordGrid,w.inputRecordBytes)||
            !reader.name(node.name)||node.name.empty()||!reader.name(node.shader)||node.shader.empty()||
            !readGraphLinks(reader,graph.wire.nodeCount,node.inputs)||
            !readGraphLinks(reader,graph.wire.nodeCount,node.sharedInputs)||
            w.outputCount>reader.bytes/sizeof(WorkGraphOutputWire))return false;
        node.outputs.resize(w.outputCount);
        std::set<std::uint32_t> outputs;
        for(auto &output:node.outputs){
            auto &v=output.wire;
            if(!reader.get(v)||(v.fields&~(WorkGraphSparseNodes|WorkGraphMaxRecords|WorkGraphSharedRecords))||
                v.outputIndex>=w.outputCount||!validGraphRecordGrid(v.recordGrid,v.recordBytes)||!outputs.insert(v.outputIndex).second||
                !reader.name(output.name)||output.name.empty()||
                !readGraphLinks(reader,graph.wire.nodeCount,output.targets))return false;
        }
        if(index<priorCount){
            const auto &old=prior->nodes[index];
            if(node.name!=old.name||w.arrayIndex!=old.wire.arrayIndex||node.shader!=old.shader||
                w.versionAdded!=old.wire.versionAdded||w.inputRecordBytes!=old.wire.inputRecordBytes)return false;
        }
        std::sort(node.outputs.begin(),node.outputs.end(),[](const auto &a,const auto &b){return a.wire.outputIndex<b.wire.outputIndex;});
    }
    std::set<std::pair<std::string,std::uint32_t>> ids;
    for(std::uint32_t i=0;i<graph.nodes.size();++i){
        const auto &node=graph.nodes[i];
        if((i>=priorCount&&!supplied.count(i))||!ids.emplace(node.name,node.wire.arrayIndex).second)return false;
    }
    return !reader.bytes;
}

struct Library : ShaderLibraryMetadata {
    std::vector<std::uint8_t> dxil;
    bool usesAtomic64=false,usesLocalMetadata=false;
};

using Root=std::shared_ptr<NativeRootSignature>;
using Config=std::pair<std::uint32_t,std::uint32_t>;
struct Associations {
    std::optional<Root> global,local;
    std::optional<Config> shader,pipeline;
};
bool sameRoot(const Root &a,const Root &b)
{return a==b||(a&&b&&a->cacheKey==b->cacheKey);}

template<class T> bool merge(std::optional<T> &destination,const std::optional<T> &source)
{
    if(!source)return true;
    if(destination){
        if constexpr(std::is_same_v<T,Root>)return sameRoot(*destination,*source);
        else return *destination==*source;
    }
    destination=source;return true;
}
bool merge(Associations &destination,const Associations &source)
{return merge(destination.global,source.global)&&merge(destination.local,source.local)&&
    merge(destination.shader,source.shader)&&merge(destination.pipeline,source.pipeline);}

bool applyAssociation(Associations &association,const StateAssociationWire &wire,const RootTable &roots)
{
    if(wire.reserved)return false;
    switch(wire.type){
    case StateSubobject::GlobalRoot:
    case StateSubobject::LocalRoot:{
        if(wire.first||wire.second)return false;
        Root root;
        if(wire.root){
            const auto &found=roots.lookup(wire.root);
            if(!found||found->isLocal()!=(wire.type==StateSubobject::LocalRoot))return false;
            root=found;
        }
        return merge(wire.type==StateSubobject::LocalRoot?association.local:association.global,std::optional<Root>{root});
    }
    case StateSubobject::ShaderConfig:
        return !wire.root&&wire.second<=32&&merge(association.shader,std::optional<Config>{{wire.first,wire.second}});
    case StateSubobject::PipelineConfig:
        return !wire.root&&wire.first<=31&&!(wire.second&~0x300u)&&
            merge(association.pipeline,std::optional<Config>{{wire.first,wire.second}});
    case StateSubobject::Config:return !wire.root&&!wire.second&&!(wire.first&~7u);
    case StateSubobject::NodeMask:return !wire.root&&!wire.second&&wire.first<=1;
    default:return false;
    }
}
struct ExportName {std::string name,source;};
bool readExports(Reader &reader,std::vector<ExportName> &exports)
{
    std::uint32_t count=0;
    if(!reader.get(count)||count>reader.bytes/8)return false;
    exports.reserve(count);
    for(std::uint32_t i=0;i<count;++i){
        ExportName name;
        if(!reader.name(name.name)||name.name.empty()||!reader.name(name.source))return false;
        if(name.source.empty())name.source=name.name;
        exports.push_back(std::move(name));
    }
    return true;
}
struct Summary {
    std::string unmangled,mangled;
    std::uint32_t flags=0;
    Associations associations;
};
struct NativeFunction {
    id<MTLFunction> function=nil;
    id<MTLFunctionHandle> directHandle=nil;
    std::uint64_t handle=0;
    IRShaderStage stage=IRShaderStageInvalid;
    bool usesAtomic64=false,binaryLink=false;
    Root localMetadataRoot;
    ~NativeFunction(){[directHandle release];[function release];}
};
using Function=std::shared_ptr<NativeFunction>;
struct NativeShaderIdentifier {
    ShaderIdentifierWire value;
    std::uint64_t identity;
    explicit NativeShaderIdentifier(ShaderIdentifierWire wire):value(wire)
    {
        static std::atomic<std::uint64_t> sequence{0};
        identity=++sequence;
    }
};
}

struct RaytracingExport {
    std::uint32_t kind=libraryKind,groupType=0,unresolved=0;
    bool hasSummary=false;
    std::shared_ptr<const Library> library;
    std::string entry;
    Associations associations;
    std::string closestName,anyHitName,intersectionName;
    std::shared_ptr<RaytracingExport> closest,anyHit,intersection;
    Function shader,intersectionFunction;
    std::shared_ptr<const NativeShaderIdentifier> identifier;
};

namespace {
using Export=std::shared_ptr<RaytracingExport>;
using Exports=decltype(NativeStateObject::exports);

Export lookup(const Exports &exports,std::string_view name)
{
    auto found=exports.find(name);
    if(found!=exports.end())return found->second;
    if(!name.empty()&&name.front()=='\1'){
        found=exports.find(name.substr(1));
        if(found!=exports.end())return found->second;
    }else if(!name.empty()&&name.front()=='?'){
        found=exports.find(std::string(1,'\1')+std::string(name));
        if(found!=exports.end())return found->second;
    }
    return {};
}
bool bindExport(Exports &exports,const std::string &name,const Export &entry)
{
    if(name.empty())return true;
    const auto [found,inserted]=exports.emplace(name,entry);
    return inserted||found->second==entry;
}
bool addLibrary(NativeStateObject &object,const std::shared_ptr<const Library> &library,const std::vector<ExportName> &names)
{
    std::map<std::string,Export,std::less<>> entries;
    for(const auto &source:library->functions){
        if(object.type==executableType?source.kind>nodeKind:
            ((source.kind<libraryKind||source.kind>callableKind)&&(source.kind!=nodeKind||object.type==pipelineType)))continue;
        auto entry=std::make_shared<RaytracingExport>();
        entry->library=library;entry->entry=source.unmangled.empty()?source.name:source.unmangled;entry->kind=source.kind;
        if(!entries.emplace(source.name,entry).second)return false;
    }
    std::map<std::string,std::uint32_t,std::less<>> nameCounts;
    for(const auto &source:library->functions)++nameCounts[source.unmangled];
    for(const auto &source:library->functions){
        const auto entry=entries.find(source.name);
        if(entry!=entries.end()&&nameCounts[source.unmangled]==1&&!source.unmangled.empty()&&
            !bindExport(entries,source.unmangled,entry->second))return false;
    }
    auto &exports=object.exports;
    if(names.empty()){
        for(const auto &[name,entry]:entries)if(!bindExport(exports,name,entry))return false;
        object.subobjectExports.insert(library->subobjects.begin(),library->subobjects.end());
    }else{
        for(const auto &name:names){
            const auto entry=lookup(entries,name.source);
            if(entry){
                if(!bindExport(exports,name.name,std::make_shared<RaytracingExport>(*entry)))return false;
            }else if(name.name==name.source&&nameCounts[name.source]>1){
                for(const auto &source:library->functions)if(source.unmangled==name.source){
                    const auto overload=entries.find(source.name);
                    if(overload!=entries.end()&&!bindExport(exports,source.name,
                        std::make_shared<RaytracingExport>(*overload->second)))return false;
                }
            }else{
                if(!library->subobjects.count(name.source))return false;
                object.subobjectExports.insert(name.name);
            }
        }
    }
    return true;
}
bool replaceLinkedLibrary(NativeStateObject &object,const std::shared_ptr<const Library> &library,const std::vector<ExportName> &names)
{
    if(names.empty()||externalLibraryDependencies(*library))return false;
    struct Replacement {Export target;const ShaderLibraryFunction *source;};
    std::vector<Replacement> replacements;
    std::set<RaytracingExport *> targets,required;
    for(const auto &name:names){
        const auto target=lookup(object.exports,name.name);
        if(!target||target->identifier||target->shader||target->intersectionFunction||!target->library||
            target->kind<rayGenerationKind||target->kind>callableKind||!targets.insert(target.get()).second)return false;
        if(target->unresolved||externalLibraryDependencies(*target->library))required.insert(target.get());
        else if(target->kind!=intersectionKind&&target->kind!=anyHitKind)return false;
        const ShaderLibraryFunction *source=nullptr;
        for(const auto &function:library->functions){
            if(function.name!=name.source&&function.unmangled!=name.source)continue;
            if(source||function.kind!=target->kind)return false;
            source=&function;
        }
        if(!source)return false;
        replacements.push_back({target,source});
    }
    if(required.empty())return false;
    if(required.size()!=targets.size()){
        std::vector<std::pair<RaytracingExport *,RaytracingExport *>> pairs;
        for(const auto &[name,group]:object.exports){
            if(group->kind!=groupKind||group->groupType!=1)continue;
            const auto intersection=group->intersection?group->intersection:lookup(object.exports,group->intersectionName);
            const auto anyHit=group->anyHit?group->anyHit:lookup(object.exports,group->anyHitName);
            if(intersection&&anyHit&&targets.count(intersection.get())&&targets.count(anyHit.get()))
                pairs.emplace_back(intersection.get(),anyHit.get());
        }
        for(std::size_t previous=0;required.size()!=previous;){
            previous=required.size();
            for(const auto &[intersection,anyHit]:pairs){
                if(required.count(intersection))required.insert(anyHit);
                if(required.count(anyHit))required.insert(intersection);
            }
        }
        if(required.size()!=targets.size())return false;
    }
    for(const auto &[target,source]:replacements){
        target->library=library;
        target->entry=source->unmangled.empty()?source->name:source->unmangled;
    }
    return true;
}

bool importExports(NativeStateObject &object,const NativeStateObject &collection,const std::vector<ExportName> &names)
{
    auto &exports=object.exports;
    std::map<const RaytracingExport *,Export> imported;
    std::function<Export(const Export &)> clone=[&](const Export &source)->Export{
        if(!source)return {};
        auto &entry=imported[source.get()];
        if(!entry){
            entry=std::make_shared<RaytracingExport>(*source);
            entry->hasSummary=false;
            entry->closest=clone(source->closest);
            entry->anyHit=clone(source->anyHit);
            entry->intersection=clone(source->intersection);
        }
        return entry;
    };
    const auto add=[&](const std::string &name,const Export &source){
        return source&&bindExport(exports,name,clone(source));
    };
    if(names.empty()){
        for(const auto &[name,entry]:collection.exports)if(!add(name,entry))return false;
        object.subobjectExports.insert(collection.subobjectExports.begin(),collection.subobjectExports.end());
    }else{
        for(const auto &name:names){
            if(collection.subobjectExports.count(name.source))object.subobjectExports.insert(name.name);
            else if(!add(name.name,lookup(collection.exports,name.source)))return false;
        }
    }
    return true;
}

void retainGraphLibrary(NativeStateObject &object,const std::shared_ptr<const Library> &library,
    const std::vector<ExportName> &names)
{
    WorkGraphLibraryInput input{library->dxil.data(),library->dxil.size(),{},
        std::shared_ptr<const std::vector<std::uint8_t>>(library,&library->dxil)};
    for(const auto &name:names)input.exports.emplace_back(name.name,name.source);
    const auto duplicate=std::find_if(object.workGraphLibraries.begin(),object.workGraphLibraries.end(),[&](const auto &other){
        return other.storage==input.storage&&other.exports==input.exports;
    });
    if(duplicate==object.workGraphLibraries.end())object.workGraphLibraries.push_back(std::move(input));
}

bool applySummaries(Exports &exports,const std::vector<Summary> &summaries)
{
    std::map<std::string,std::set<std::string>,std::less<>> names;
    for(const auto &summary:summaries)names[summary.unmangled].insert(summary.mangled);
    for(const auto &summary:summaries){
        const bool overloaded=names[summary.unmangled].size()>1;
        const auto mangled=lookup(exports,summary.mangled);
        const auto unmangled=overloaded?Export{}:lookup(exports,summary.unmangled);
        if(mangled&&unmangled&&mangled!=unmangled)return false;
        auto entry=mangled?mangled:unmangled;
        if(!entry)return false;
        if(!bindExport(exports,summary.mangled,entry)||
            (!overloaded&&!bindExport(exports,summary.unmangled,entry))||
            !merge(entry->associations,summary.associations))return false;
        entry->hasSummary=true;entry->unresolved=summary.flags;
    }
    return true;
}

bool uniqueDefault(const std::vector<StateAssociationWire> &all,StateSubobject type,Associations &out,const RootTable &roots)
{
    Associations candidate;bool found=false;
    for(const auto &wire:all)if(wire.type==type){
        if(!applyAssociation(candidate,wire,roots))return true;
        found=true;
    }
    return !found||merge(out,candidate);
}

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
    auto result=std::make_shared<NativeFunction>();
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

bool resolveGroup(const Exports &exports,RaytracingExport &entry)
{
    const auto resolve=[&](const std::string &name,Export &shader,std::uint32_t kind){
        if(name.empty())return !shader;
        if(shader)return shader->kind==kind;
        auto found=lookup(exports,name);
        if(!found||found->kind!=kind)return false;
        shader=std::move(found);return true;
    };
    return resolve(entry.closestName,entry.closest,closestHitKind)&&
        resolve(entry.anyHitName,entry.anyHit,anyHitKind)&&
        resolve(entry.intersectionName,entry.intersection,intersectionKind)&&
        (entry.groupType==0?!entry.intersection:bool(entry.intersection));
}

bool compileExport(const MetalDevice &device,Exports &exports,const Export &entry,bool collection,bool binaryLink,std::uint32_t &error)
{
    if(entry->identifier||entry->kind==libraryKind)return true;
    if(entry->groupType>1)return false;
    if(entry->kind==groupKind){
        if(!resolveGroup(exports,*entry))return collection&&entry->unresolved;
        for(const auto &shader:{entry->closest,entry->anyHit,entry->intersection}){
            if(!shader)continue;
            if(!merge(entry->associations,shader->associations))return false;
            if(shader->unresolved&&!collection)return false;
        }
        if(!collection)entry->unresolved=0;
    }
    if(entry->unresolved||!entry->associations.shader)return collection;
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
        entry->identifier=std::make_shared<const NativeShaderIdentifier>(ShaderIdentifierWire{
            entry->intersectionFunction?entry->intersectionFunction->handle:0,
            entry->shader?entry->shader->handle:0,localSamplers(entry->associations),0});
    }else if(entry->kind==rayGenerationKind||entry->kind==missKind||entry->kind==callableKind){
        entry->shader=compileFunction(device,entry->associations,compilerStage(entry->kind),false,binaryLink,entry,{},error);
        if(!entry->shader)return false;
        entry->identifier=std::make_shared<const NativeShaderIdentifier>(ShaderIdentifierWire{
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

}

NativeStateObject::~NativeStateObject(){[intersectionTable release];[visibleTable release];[state release];}
std::uint64_t NativeStateObject::identifier(std::string_view name,ShaderIdentifierWire &value) const
{
    const auto entry=lookup(exports,name);
    if(!entry||!entry->identifier)return 0;
    value=entry->identifier->value;return entry->identifier->identity;
}
std::uint32_t NativeStateObject::shaderStackSize(std::string_view name) const
{
    const auto entry=lookup(exports,name);
    if(entry&&entry->kind!=groupKind)return 0;
    const auto separator=name.rfind("::");
    if(separator==std::string_view::npos)return UINT32_MAX;
    const auto group=lookup(exports,name.substr(0,separator));const auto part=name.substr(separator+2);
    if(group&&group->kind==groupKind&&((part=="closesthit"&&group->closest)||
        (part=="anyhit"&&group->anyHit)||(part=="intersection"&&group->intersection)))return 0;
    return UINT32_MAX;
}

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

std::size_t NativeStateObject::workGraphIndex(std::string_view name) const
{
    for(std::size_t i=0;i<workGraphs.size();++i)if(workGraphs[i]->graph.name==name)return i;
    return SIZE_MAX;
}

std::shared_ptr<NativeStateObject> createNativeStateObject(const MetalDevice &device,const void *input,std::size_t size,
    const RootTable &roots,const StateObjectTable &collections,const NativeStateObject *parent,
    std::uint32_t &status,std::uint32_t &converterError)
{
    status=invalidArgument;converterError=0;
    Reader reader{static_cast<const std::uint8_t *>(input),size};
    StateObjectWire header{};
    if(!reader.get(header)||(header.type!=collectionType&&header.type!=pipelineType&&header.type!=executableType)||
        header.count>reader.bytes/sizeof(StateSubobjectWire))return {};
    if(FindMaximumGPUFamily(device.native())<IRGPUFamilyApple10){status=notImplemented;return {};}
    auto object=std::make_shared<NativeStateObject>();object->type=header.type;
    const bool collection=header.type==collectionType,executable=header.type==executableType;
    if(executable&&!device.workGraphsSupported()){status=notImplemented;return {};}
    if(parent&&(collection||parent->type!=header.type||!(parent->configFlags&4u)||
        !importExports(*object,*parent,{})))return {};
    if(parent&&!executable)object->completeCollections=parent->completeCollections;
    auto &exports=object->exports;
    std::vector<StateAssociationWire> defaults;
    std::vector<Summary> summaries;
    if(parent&&executable){
        object->workGraphLibraries=parent->workGraphLibraries;
        object->workGraphs=parent->workGraphs;
    }
    auto &graphInputs=object->workGraphLibraries;
    std::vector<WorkGraphDefinition> graphs;
    std::uint32_t configFlags=0,overallFlags=0;
    for(std::uint32_t i=0;i<header.count;++i){
        StateSubobjectWire sub{};Reader body;
        if(!reader.get(sub)||!reader.slice(sub.bytes,body))return {};
        switch(sub.type){
        case StateSubobject::Library:
        case StateSubobject::LinkedLibrary:{
            const bool replacement=sub.type==StateSubobject::LinkedLibrary;
            if(replacement&&(collection||executable))return {};
            std::uint32_t length=0;Reader data;std::vector<ExportName> names;
            if(!body.get(length)||!body.slice(length&~(StateLibraryAtomic64|StateLibraryRayLocalMetadata),data)||!readExports(body,names))return {};
            auto library=std::make_shared<Library>();
            library->usesAtomic64=(length&StateLibraryAtomic64)!=0;
            library->usesLocalMetadata=(length&StateLibraryRayLocalMetadata)!=0;
            if(library->usesLocalMetadata&&(collection||executable||replacement))return {};
            if(library->usesAtomic64&&(executable||!device.atomic64Lock()))return {};
            if(!readShaderLibraryMetadata(data.data,data.bytes,*library))return {};
            library->dxil.assign(data.data,data.data+data.bytes);
            if(replacement){
                if(!replaceLinkedLibrary(*object,library,names))return {};
                break;
            }
            if(!addLibrary(*object,library,names))return {};
            if(executable||(collection&&std::any_of(library->functions.begin(),library->functions.end(),[](const auto &function){
                return function.kind==nodeKind;
            })))retainGraphLibrary(*object,library,names);
            break;
        }
        case StateSubobject::WorkGraph:{
            if(!executable){status=notImplemented;return {};}
            WorkGraphDefinition graph;
            if(!readWorkGraph(body,graph,parent))return {};
            graphs.push_back(std::move(graph));
            break;
        }
        case StateSubobject::Collection:{
            std::uint64_t id=0;std::vector<ExportName> names;
            if(!body.get(id)||!readExports(body,names))return {};
            const auto &found=collections.lookup(id);
            if(!found||found->type!=collectionType)return {};
            if(!executable&&!collection&&names.empty()&&parent&&parent->completeCollections.count(id))break;
            if(!importExports(*object,*found,names))return {};
            if(!executable&&!collection&&names.empty())object->completeCollections.insert(id);
            if(executable||collection){
                if(names.empty()){
                    for(const auto &input:found->workGraphLibraries){
                        const auto duplicate=std::find_if(graphInputs.begin(),graphInputs.end(),[&](const auto &other){
                            return other.storage==input.storage&&other.exports==input.exports;
                        });
                        if(duplicate==graphInputs.end())graphInputs.push_back(input);
                    }
                }else{
                    std::map<std::shared_ptr<const Library>,std::vector<ExportName>> imported;
                    for(const auto &name:names){
                        const auto shader=lookup(found->exports,name.source);
                        if(shader&&shader->kind==nodeKind&&shader->library)
                            imported[shader->library].push_back({name.name,shader->entry});
                    }
                    for(const auto &[library,entries]:imported)retainGraphLibrary(*object,library,entries);
                }
            }
            break;
        }
        case StateSubobject::HitGroup:{
            auto entry=std::make_shared<RaytracingExport>();entry->kind=groupKind;
            std::string name;
            if(!body.get(entry->groupType)||entry->groupType>1||!body.get(entry->unresolved)||
                (entry->unresolved&~7u)||!body.name(name)||name.empty()||
                !body.name(entry->closestName)||!body.name(entry->anyHitName)||!body.name(entry->intersectionName)||
                !bindExport(exports,name,entry))return {};
            break;
        }
        case StateSubobject::ExportSummary:{
            std::uint32_t count=0,flags=0;
            if(!body.get(count)||!body.get(flags)||(flags&~7u)||count>body.bytes/16)return {};
            overallFlags|=flags;
            for(std::uint32_t j=0;j<count;++j){
                Summary summary;std::uint32_t associations=0;
                if(!body.name(summary.unmangled)||!body.name(summary.mangled)||
                    !body.get(summary.flags)||(summary.flags&~7u)||!body.get(associations)||
                    associations>body.bytes/sizeof(StateAssociationWire))return {};
                for(std::uint32_t k=0;k<associations;++k){
                    StateAssociationWire wire{};
                    if(!body.get(wire)||!applyAssociation(summary.associations,wire,roots))return {};
                }
                summaries.push_back(std::move(summary));
            }
            break;
        }
        default:{
            StateAssociationWire wire{};Associations validation;
            if(!body.get(wire)||wire.type!=sub.type||!applyAssociation(validation,wire,roots))return {};
            if(wire.type==StateSubobject::Config)configFlags|=wire.first;
            defaults.push_back(wire);
            break;
        }
        }
        if(body.bytes)return {};
    }
    if(executable){
        if(reader.bytes||(parent&&!(configFlags&4u)))return {};
        if(!parent&&graphs.empty()){status=notImplemented;return {};}
        std::vector<Summary> nodeSummaries;
        for(const auto &summary:summaries){
            const auto unmangled=lookup(exports,summary.unmangled),mangled=lookup(exports,summary.mangled);
            if((unmangled&&unmangled->kind==nodeKind)||(mangled&&mangled->kind==nodeKind))
                nodeSummaries.push_back(summary);
        }
        if(!applySummaries(exports,nodeSummaries))return {};
        std::set<RaytracingExport *> associatedNodes;
        for(const auto &[name,shader]:exports)if(shader->kind==nodeKind&&associatedNodes.insert(shader.get()).second){
            if(!shader->associations.global&&!shader->hasSummary&&
                !uniqueDefault(defaults,StateSubobject::GlobalRoot,shader->associations,roots))return {};
            if(!shader->associations.local&&!shader->hasSummary&&
                !uniqueDefault(defaults,StateSubobject::LocalRoot,shader->associations,roots))return {};
        }
        std::set<std::string,std::less<>> names;
        for(auto &graph:graphs){
            if(!names.insert(graph.name).second)return {};
            const auto previousIndex=object->workGraphIndex(graph.name);
            const bool addition=(graph.wire.flags&1u)!=0;
            if(addition!=(previousIndex!=SIZE_MAX)|| (addition&&!parent))return {};
            const auto previous=addition?object->workGraphs[previousIndex]:nullptr;
            std::map<std::pair<std::string,std::uint32_t>,std::size_t> priorNodes;
            if(previous){
                if(graph.wire.version<=previous->graph.wire.version||
                    ((graph.wire.flags^previous->graph.wire.flags)&WorkGraphProjectedRecords))return {};
                for(std::size_t i=0;i<previous->graph.nodes.size();++i){
                    const auto &node=previous->graph.nodes[i];
                    priorNodes.emplace(std::make_pair(node.name,node.wire.arrayIndex),i);
                }
            }
            auto program=std::make_shared<NativeWorkGraphProgram>();
            if(graph.nodes.empty()){
                if(previous&&!previous->graph.nodes.empty())return {};
                program->graph=std::move(graph);
                if(previous)object->workGraphs[previousIndex]=std::move(program);
                else object->workGraphs.push_back(std::move(program));
                continue;
            }
            std::vector<WorkGraphNodeBindings> bindings;
            bindings.reserve(graph.nodes.size());
            std::set<std::size_t> matchedPrior;
            for(const auto &node:graph.nodes){
                Associations associated;
                bool hasSummary=false;
                if(const auto shader=lookup(exports,node.shader);shader&&shader->kind==nodeKind){
                    associated=shader->associations;hasSummary=shader->hasSummary;
                }
                const auto prior=priorNodes.find({node.name,node.wire.arrayIndex});
                if(prior!=priorNodes.end()){
                    const auto index=prior->second;
                    const auto &old=previous->graph.nodes[index];
                    if(old.shader!=node.shader||old.wire.versionAdded!=node.wire.versionAdded||
                        !merge(associated.global,std::optional<Root>{previous->globalRoots[index]})||
                        !merge(associated.local,std::optional<Root>{previous->localRoots[index]}))return {};
                    matchedPrior.insert(index);
                }else if(previous&&node.wire.versionAdded<=previous->graph.wire.version)return {};
                for(const auto &summary:summaries){
                    if(summary.unmangled!=node.shader&&summary.mangled!=node.shader)continue;
                    if(!merge(associated,summary.associations))return {};
                    hasSummary=true;
                }
                if(!hasSummary&&((!associated.global&&!uniqueDefault(defaults,StateSubobject::GlobalRoot,associated,roots))||
                    (!associated.local&&!uniqueDefault(defaults,StateSubobject::LocalRoot,associated,roots))))return {};
                const auto nativeRoot=[](const std::optional<Root> &root){
                    return root&&*root?(*root)->compilerRoot:nullptr;
                };
                bindings.push_back({nativeRoot(associated.global),nativeRoot(associated.local)});
                program->globalRoots.push_back(associated.global?*associated.global:nullptr);
                program->localRoots.push_back(associated.local?*associated.local:nullptr);
            }
            if(matchedPrior.size()!=priorNodes.size())return {};
            std::vector<Root> recordRoots;
            if(graph.wire.flags&WorkGraphProjectedRecords){
                Root base;
                for(const auto &root:program->globalRoots)if(root){base=root;break;}
                if(!base){
                    const RootSignatureHeader empty{};
                    base=createRootSignature(device,&empty,sizeof(empty),converterError);
                    if(!base)return {};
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
                program->recordRootAddsLock=!base->atomic64Lock;
                program->recordRoot=recordCompanion(base);
                if(!program->recordRoot)return {};
                std::map<const NativeRootSignature *,Root> companions;
                companions.emplace(base.get(),program->recordRoot);
                for(std::size_t i=0;i<bindings.size();++i){
                    const auto &root=program->globalRoots[i];
                    const auto source=root?root:base;
                    auto found=companions.find(source.get());
                    if(found==companions.end()){
                        auto companion=recordCompanion(source);
                        if(!companion)return {};
                        found=companions.emplace(source.get(),std::move(companion)).first;
                    }
                    bindings[i].globalRoot=found->second->compilerRoot;
                    recordRoots.push_back(found->second);
                }
            }
            auto native=compileWorkGraph(device,graph,graphInputs,bindings,converterError);
            if(!native){status=notImplemented;return {};}
            program->native=std::move(native);
            std::stable_sort(graph.entries.begin(),graph.entries.end(),[&](auto a,auto b){
                return graph.nodes[a].wire.versionAdded<graph.nodes[b].wire.versionAdded;
            });
            if(previous){
                std::vector<std::uint32_t> ordered;
                std::set<std::uint32_t> seen;
                for(auto prior:previous->graph.entries){
                    const auto &old=previous->graph.nodes[prior];
                    const auto found=std::find_if(graph.entries.begin(),graph.entries.end(),[&](auto index){
                        const auto &node=graph.nodes[index];
                        return node.name==old.name&&node.wire.arrayIndex==old.wire.arrayIndex;
                    });
                    if(found==graph.entries.end()||!seen.insert(*found).second)return {};
                    ordered.push_back(*found);
                }
                for(auto entry:graph.entries)if(seen.insert(entry).second)ordered.push_back(entry);
                graph.entries=std::move(ordered);
            }
            program->graph=std::move(graph);
            if(!configureNativeWorkGraphBacking(*program))return {};
            if(previous)object->workGraphs[previousIndex]=std::move(program);
            else object->workGraphs.push_back(std::move(program));
        }
        object->configFlags=configFlags;
        status=0;return object;
    }
    for(const auto &name:object->subobjectExports)if(exports.count(name))return {};
    if(reader.bytes||(collection&&overallFlags&&!(configFlags&1u))||
        (parent&&!(configFlags&4u))||!applySummaries(exports,summaries))return {};
    object->configFlags=configFlags;
    if(!collection&&exports.empty()){status=0;return object;}
    std::set<RaytracingExport *> visited;
    std::optional<Config> commonPipeline,commonShader;
    for(auto &[name,entry]:exports){
        if(!visited.insert(entry.get()).second||entry->kind==libraryKind)continue;
        auto &associated=entry->associations;
        if(!associated.global&&!entry->hasSummary&&!uniqueDefault(defaults,StateSubobject::GlobalRoot,associated,roots))return {};
        if(!associated.local&&!entry->hasSummary&&!uniqueDefault(defaults,StateSubobject::LocalRoot,associated,roots))return {};
        if(!associated.shader&&!uniqueDefault(defaults,StateSubobject::ShaderConfig,associated,roots))return {};
        if(!associated.pipeline&&!uniqueDefault(defaults,StateSubobject::PipelineConfig,associated,roots))return {};
        if(!collection&&(!merge(commonPipeline,associated.pipeline)||!merge(commonShader,associated.shader)||
            (entry->kind!=groupKind&&entry->unresolved)))return {};
    }
    if(!collection){
        if(!commonPipeline)return {};
        for(auto &[name,entry]:exports){
            if(!entry->associations.pipeline)entry->associations.pipeline=commonPipeline;
            if(!entry->associations.shader)entry->associations.shader=commonShader;
        }
    }
    status=notImplemented;
    visited.clear();
    for(auto &[name,entry]:exports){
        if(!visited.insert(entry.get()).second)continue;
        if(!compileExport(device,exports,entry,collection,(configFlags&4u)!=0,converterError))return {};
    }
    if(!collection&&!linkPipeline(device,*object,commonPipeline->first,
        commonShader?commonShader->second:D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES))return {};
    status=0;return object;
}

}
