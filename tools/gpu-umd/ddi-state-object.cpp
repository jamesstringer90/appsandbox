#include "ddi-state-object.h"
#include "ddi-shaders.h"
#include "shader-ingress.h"
#include "../transport/shader-library-metadata.h"
#include <cstring>
#include <cwchar>
#include <algorithm>
#include <unordered_set>
#include <unordered_map>
#include <set>

namespace asb::ddi {
namespace {

bool exportName(LPCWSTR name,std::string &result)
{
    result.clear();
    if(!name||!*name)return true;
    const auto count=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,name,-1,nullptr,0,nullptr,nullptr);
    if(count<=0||UINT(count)>ASB_GPU_RPC_DATA_CAP)return false;
    result.resize(count);
    if(WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,name,-1,result.data(),count,nullptr,nullptr)!=count)
        return false;
    result.pop_back();return true;
}

struct Projection {
    std::vector<std::byte> bytes;
    std::vector<std::shared_ptr<ShaderIdentifierStore>> inherited;
    std::vector<std::shared_ptr<const WorkGraphProgramDescription>> workGraphs;
    std::vector<std::shared_ptr<const RayLinkLibrary>> rayLibraries;
    std::vector<RayLinkHitGroup> rayHitGroups;
    std::set<const RayLinkLibrary *> directRayLibraries;
    bool projectedRecords=false,hasWorkGraphNodes=false;
    std::size_t limit=ASB_GPU_RPC_DATA_CAP;
    bool append(const void *source,std::size_t size)
    {
        if(size>limit-bytes.size()||(!source&&size))return false;
        const auto at=bytes.size();bytes.resize(at+size);
        if(size)std::memcpy(bytes.data()+at,source,size);
        return true;
    }
    template<class T> bool put(const T &value){return append(&value,sizeof(value));}
    bool name(LPCWSTR value)
    {
        std::string converted;
        return exportName(value,converted)&&put(UINT(converted.size()))&&append(converted.data(),converted.size());
    }
    bool exports(UINT count,const D3D12DDI_EXPORT_DESC_0054 *descriptions)
    {
        if((count&&!descriptions)||!put(count))return false;
        for(UINT i=0;i<count;++i){
            const auto &e=descriptions[i];
            if(!e.Name||!*e.Name||e.Flags||!name(e.Name)||!name(e.ExportToRename))return false;
        }
        return true;
    }
};

using RaySummaryFlags=std::map<std::string,UINT,std::less<>>;
using RaySummaryNames=std::map<std::string,std::set<std::string,std::less<>>,std::less<>>;
std::shared_ptr<const RayLinkLibrary> normalizeRayLibrary(const std::vector<std::uint8_t> &dxil,
    UINT count,const D3D12DDI_EXPORT_DESC_0054 *exports,const RaySummaryFlags &flags,const RaySummaryNames &summaryNames)
{
    ShaderLibraryMetadata source;
    if((count&&!exports)||!readShaderLibraryMetadata(dxil.data(),dxil.size(),source))return {};
    auto library=std::make_shared<RayLinkLibrary>();
    library->sourceExternal=externalLibraryDependencies(source);
    if(!count)library->dxil=dxil;
    else{
        std::map<std::wstring,std::vector<std::wstring>,std::less<>> aliases;
        for(UINT i=0;i<count;++i){
            const auto &e=exports[i];
            if(!e.Name||!*e.Name||e.Flags)return {};
            const std::wstring_view name(e.Name),original=e.ExportToRename&&*e.ExportToRename?
                std::wstring_view(e.ExportToRename):name;
            if(name.find_first_of(L";=,")!=std::wstring_view::npos||original.find_first_of(L";=,")!=std::wstring_view::npos)return {};
            aliases[std::wstring(original)].emplace_back(name);
        }
        std::wstring selectors;
        for(const auto &[original,names]:aliases){
            if(!selectors.empty())selectors+=L";";
            for(std::size_t i=0;i<names.size();++i){
                if(i)selectors+=L",";
                selectors+=names[i];
            }
            if(names.size()!=1||names.front()!=original){selectors+=L"=";selectors+=original;}
        }
        if(!shaderLibraryExportVariant(dxil,selectors.c_str(),library->dxil))return {};
    }
    if(!readShaderLibraryMetadata(library->dxil.data(),library->dxil.size(),library->metadata))return {};
    for(UINT i=0;i<count;++i){
        const auto &e=exports[i];
        std::string name,original;
        if(!exportName(e.Name,name)||!exportName(e.ExportToRename&&*e.ExportToRename?e.ExportToRename:e.Name,original))return {};
        const auto matches=[](const ShaderLibraryMetadata &metadata,const std::string &symbol){
            return std::count_if(metadata.functions.begin(),metadata.functions.end(),[&](const auto &function){
                return function.name==symbol||function.unmangled==symbol;});
        };
        const auto expected=matches(source,original),actual=matches(library->metadata,name);
        if(expected!=actual||(!expected&&(!source.subobjects.count(original)||!library->metadata.subobjects.count(name))))return {};
    }
    for(const auto &function:library->metadata.functions){
        const auto expected=summaryNames.find(function.unmangled);
        if(expected!=summaryNames.end()&&!expected->second.count(function.name))return {};
        auto found=flags.find(function.name);
        if(found==flags.end())found=flags.find(function.unmangled);
        if(found!=flags.end()&&found->second)library->unresolved.insert(function.name);
    }
    return library;
}

void retainRayLibrary(Projection &out,std::shared_ptr<const RayLinkLibrary> library,bool direct=false)
{
    if(!library)return;
    const auto found=std::find_if(out.rayLibraries.begin(),out.rayLibraries.end(),[&](const auto &entry){
        return entry==library||(entry->dxil==library->dxil&&entry->unresolved==library->unresolved&&
            entry->sourceExternal==library->sourceExternal);
    });
    if(found!=out.rayLibraries.end()){if(direct)out.directRayLibraries.insert(found->get());return;}
    if(direct)out.directRayLibraries.insert(library.get());
    out.rayLibraries.push_back(std::move(library));
}

bool association(Device &device,const D3D12DDI_STATE_SUBOBJECT_0054 &sub,StateAssociationWire &wire)
{
    if(!sub.pDesc)return false;
    wire={};wire.type=static_cast<StateSubobject>(sub.Type);
    const auto rootId=[&](D3D12DDI_HROOTSIGNATURE h){
        auto *root=static_cast<RootSignature *>(h.pDrvPrivate);
        if(!root)return true;
        if(root->device!=&device||!root->identity)return false;
        wire.root=root->identity;return true;
    };
    switch(sub.Type){
    case D3D12DDI_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG:
        wire.first=static_cast<const D3D12DDI_STATE_OBJECT_CONFIG_0054 *>(sub.pDesc)->Flags;return true;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
        return rootId(static_cast<const D3D12DDI_GLOBAL_ROOT_SIGNATURE_0054 *>(sub.pDesc)->hGlobalRootSignature);
    case D3D12DDI_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
        return rootId(static_cast<const D3D12DDI_LOCAL_ROOT_SIGNATURE_0054 *>(sub.pDesc)->hLocalRootSignature);
    case D3D12DDI_STATE_SUBOBJECT_TYPE_NODE_MASK:
        wire.first=static_cast<const D3D12DDI_NODE_MASK_0054 *>(sub.pDesc)->NodeMask;return wire.first<=1;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG:{
        const auto &d=*static_cast<const D3D12DDI_RAYTRACING_SHADER_CONFIG_0054 *>(sub.pDesc);
        wire.first=d.MaxPayloadSizeInBytes;wire.second=d.MaxAttributeSizeInBytes;return true;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG:{
        const auto &d=*static_cast<const D3D12DDI_RAYTRACING_PIPELINE_CONFIG_0054 *>(sub.pDesc);
        wire.first=d.MaxTraceRecursionDepth;
        if(device.transport.raytracing11Supported())
            wire.second=static_cast<const D3D12DDI_RAYTRACING_PIPELINE_CONFIG_0075 *>(sub.pDesc)->Flags;
        return true;
    }
    default:return false;
    }
}

WorkGraphRecordGridWire recordGrid(const D3D12DDI_RECORD_DISPATCH_GRID_0108 *grid)
{
    return grid?WorkGraphRecordGridWire{grid->ByteOffset,grid->NumComponents,grid->b16BitsPerComponent?2u:4u}:
        WorkGraphRecordGridWire{};
}
struct GraphProjection {
    Projection &output;
    const WorkGraphProgramDescription *prior=nullptr;
    std::unordered_map<const D3D12DDI_NODE_0108 *,UINT> indices;
    std::vector<UINT> recordSizes;
    std::vector<std::pair<std::string,UINT>> nodeIds;
    std::map<std::pair<std::string,UINT>,UINT> identities;
    static bool identity(const D3D12DDI_NODE_0108 &node,std::pair<std::string,UINT> &result)
    {
        if(node.NodeType!=D3D12DDI_NODE_TYPE_SHADER_0108)return false;
        const auto &shader=node.Shader;
        const auto assign=[&](const auto *properties){
            if(!properties||!exportName(properties->FinalName.Name,result.first)||result.first.empty())return false;
            result.second=properties->FinalName.ArrayIndex;return true;
        };
        switch(shader.PropertiesType){
        case D3D12DDI_NODE_PROPERTIES_TYPE_BROADCASTING_LAUNCH_0108:return assign(shader.pBroadcastingLaunchNodeProperties);
        case D3D12DDI_NODE_PROPERTIES_TYPE_COALESCING_LAUNCH_0108:return assign(shader.pCoalescingLaunchNodeProperties);
        case D3D12DDI_NODE_PROPERTIES_TYPE_THREAD_LAUNCH_0108:return assign(shader.pThreadLaunchNodeProperties);
        default:return false;
        }
    }
    bool index(const D3D12DDI_NODE_0108 *node,UINT &result) const
    {
        if(!node){result=UINT_MAX;return true;}
        const auto found=indices.find(node);
        if(found!=indices.end()){result=found->second;return true;}
        std::pair<std::string,UINT> id;
        if(!identity(*node,id))return false;
        const auto inherited=identities.find(id);
        if(inherited==identities.end())return false;
        result=inherited->second;return true;
    }
    bool links(const D3D12DDI_NODE_LIST_ENTRY_0108 *list,UINT expected=UINT_MAX)
    {
        std::vector<UINT> values;
        std::unordered_set<const D3D12DDI_NODE_LIST_ENTRY_0108 *> visited;
        for(;list;list=list->pNext){
            UINT i=0;
            if(!visited.insert(list).second||!list->pNode||!index(list->pNode,i)||
                values.size()>=nodeIds.size())return false;
            values.push_back(i);
        }
        if(expected!=UINT_MAX&&values.size()!=expected)return false;
        return output.put(UINT(values.size()))&&output.append(values.data(),values.size()*sizeof(UINT));
    }
    bool nodeOutput(const D3D12DDI_NODE_OUTPUT_0108 &source)
    {
        WorkGraphOutputWire wire{};
        wire.arrayIndex=source.FinalName.ArrayIndex;
        wire.outputIndex=source.OutputIndex;
        wire.ioKind=source.NodeIOKind;wire.ioFlags=source.NodeIOFlags;
        wire.recordBytes=source.RecordSizeInBytes;wire.arraySize=source.ArraySize;
        wire.recordGrid=recordGrid(source.pRecordDispatchGrid);
        if(source.bAllowSparseNodes)wire.fields|=WorkGraphSparseNodes;
        if(source.pMaxRecords){wire.fields|=WorkGraphMaxRecords;wire.maxRecords=*source.pMaxRecords;}
        if(source.pMaxRecordsSharedWithOutputIndex){
            wire.fields|=WorkGraphSharedRecords;wire.sharedRecordsIndex=*source.pMaxRecordsSharedWithOutputIndex;
        }
        return source.FinalName.Name&&*source.FinalName.Name&&output.put(wire)&&
            output.name(source.FinalName.Name)&&links(source.pOutputs);
    }
    template<class Properties>
    bool node(const D3D12DDI_NODE_0108 &description,const Properties &source)
    {
        WorkGraphNodeWire wire{};
        wire.versionAdded=description.VersionAdded;wire.launch=description.Shader.PropertiesType;
        wire.arrayIndex=source.FinalName.ArrayIndex;
        if(source.bProgramEntry)wire.fields|=WorkGraphProgramEntry;
        wire.inputKind=source.InputNodeIOKind;wire.inputFlags=source.InputNodeIOFlags;
        wire.inputRecordBytes=source.InputRecordSizeInBytes;wire.groupSharedBytes=source.GroupSharedUsageInBytes;
        const auto found=indices.find(&description);
        if(found==indices.end()||found->second>=recordSizes.size())return false;
        if(prior&&found->second<prior->nodeRecordBytes.size()&&recordSizes[found->second]!=wire.inputRecordBytes)return false;
        recordSizes[found->second]=wire.inputRecordBytes;
        wire.maxRecursionDepth=source.MaxRecursionDepth;wire.outputCount=source.NumOutputs;
        if(source.pLocalRootArgumentsTableIndex){
            wire.fields|=WorkGraphLocalRoot;wire.localRootIndex=*source.pLocalRootArgumentsTableIndex;
        }
        if(!index(source.pShareInputOfNode,wire.sharedInputIndex))return false;
        if constexpr(std::is_same_v<Properties,D3D12DDI_BROADCASTING_LAUNCH_NODE_PROPERTIES_0108>){
            if(source.pDispatchGrid){
                wire.fields|=WorkGraphDispatchGrid;
                std::memcpy(wire.dispatchGrid,source.pDispatchGrid,sizeof(wire.dispatchGrid));
            }
            if(source.pMaxDispatchGrid){
                wire.fields|=WorkGraphMaxDispatchGrid;
                std::memcpy(wire.maxDispatchGrid,source.pMaxDispatchGrid,sizeof(wire.maxDispatchGrid));
            }
            wire.recordGrid=recordGrid(source.pRecordDispatchGrid);
        }else if constexpr(std::is_same_v<Properties,D3D12DDI_COALESCING_LAUNCH_NODE_PROPERTIES_0108>){
            wire.inputMaxRecords=source.InputMaxRecordArraySize;
        }
        if((source.NumOutputs&&!source.pOutputs)||!description.Shader.Shader||!*description.Shader.Shader||
            !source.FinalName.Name||!*source.FinalName.Name||!output.put(wire)||
            !output.name(source.FinalName.Name)||!output.name(description.Shader.Shader)||
            !links(source.pInputNodes)||!links(source.pNodesSharingInputWithThisNode))return false;
        for(UINT i=0;i<source.NumOutputs;++i)if(!nodeOutput(source.pOutputs[i]))return false;
        return true;
    }
    bool write(const D3D12DDI_WORK_GRAPH_DESC_0108 &description)
    {
        const bool addition=(description.Flags&D3D12DDI_WORK_GRAPH_FLAG_ADD_TO_EXISTING_WORK_GRAPH)!=0;
        if(!description.ProgramName||!*description.ProgramName||
            (description.Flags&~D3D12DDI_WORK_GRAPH_FLAG_ADD_TO_EXISTING_WORK_GRAPH)||addition!=bool(prior))return false;
        if(prior){
            nodeIds=prior->nodeIds;recordSizes=prior->nodeRecordBytes;
            if(nodeIds.size()!=recordSizes.size()||nodeIds.size()>UINT_MAX)return false;
            for(UINT i=0;i<nodeIds.size();++i)if(!identities.emplace(nodeIds[i],i).second)return false;
        }
        std::vector<const D3D12DDI_NODE_0108 *> nodes;
        std::unordered_set<UINT> supplied;
        for(auto *list=description.pNodes;list;list=list->pNext){
            if(!list->pNode||nodes.size()>=description.NumNodes)return false;
            std::pair<std::string,UINT> id;
            if(!identity(*list->pNode,id))return false;
            auto found=identities.find(id);
            if(found==identities.end()){
                if(nodeIds.size()==UINT_MAX)return false;
                found=identities.emplace(id,static_cast<UINT>(nodeIds.size())).first;
                nodeIds.push_back(std::move(id));recordSizes.push_back(0);
            }
            if(!supplied.insert(found->second).second||!indices.emplace(list->pNode,found->second).second)return false;
            nodes.push_back(list->pNode);
        }
        if(nodes.size()!=description.NumNodes&&(!prior||nodeIds.size()!=description.NumNodes))return false;
        std::vector<UINT> entries;
        std::set<UINT> entrySet;
        if(prior)for(const auto &id:prior->entryIds){
            const auto found=identities.find(id);
            if(found==identities.end()||!entrySet.insert(found->second).second)return false;
            entries.push_back(found->second);
        }
        std::unordered_set<const D3D12DDI_NODE_LIST_ENTRY_0108 *> visited;
        std::set<UINT> suppliedEntries;
        for(auto *list=description.pEntrypoints;list;list=list->pNext){
            UINT i=0;
            if(!visited.insert(list).second||!list->pNode||!index(list->pNode,i)||
                !suppliedEntries.insert(i).second||suppliedEntries.size()>description.NumEntrypoints)return false;
            if(entrySet.insert(i).second)entries.push_back(i);
        }
        if(suppliedEntries.size()!=description.NumEntrypoints&&(!prior||entries.size()!=description.NumEntrypoints))return false;
        if(entries.size()>UINT_MAX)return false;
        const UINT flags=UINT(description.Flags)|(output.projectedRecords?WorkGraphProjectedRecords:0u)|
            (addition?WorkGraphInheritedNodes:0u);
        if(!output.put(WorkGraphWire{description.Version,flags,static_cast<UINT>(nodeIds.size()),static_cast<UINT>(entries.size())})||
            !output.name(description.ProgramName)||!output.put(static_cast<UINT>(entries.size()))||
            !output.append(entries.data(),entries.size()*sizeof(UINT))||
            (addition&&!output.put(static_cast<UINT>(nodes.size()))))return false;
        for(const auto *entry:nodes){
            if(entry->NodeType!=D3D12DDI_NODE_TYPE_SHADER_0108||entry->VersionAdded>description.Version||
                (addition&&!output.put(indices.at(entry))))return false;
            const auto &shader=entry->Shader;
            switch(shader.PropertiesType){
            case D3D12DDI_NODE_PROPERTIES_TYPE_BROADCASTING_LAUNCH_0108:
                if(!shader.pBroadcastingLaunchNodeProperties||!node(*entry,*shader.pBroadcastingLaunchNodeProperties))return false;
                break;
            case D3D12DDI_NODE_PROPERTIES_TYPE_COALESCING_LAUNCH_0108:
                if(!shader.pCoalescingLaunchNodeProperties||!node(*entry,*shader.pCoalescingLaunchNodeProperties))return false;
                break;
            case D3D12DDI_NODE_PROPERTIES_TYPE_THREAD_LAUNCH_0108:
                if(!shader.pThreadLaunchNodeProperties||!node(*entry,*shader.pThreadLaunchNodeProperties))return false;
                break;
            default:return false;
            }
        }
        auto program=std::make_shared<WorkGraphProgramDescription>();
        if(!exportName(description.ProgramName,program->name))return false;
        if(!prior){
            std::vector<UINT> versions(nodeIds.size());
            for(const auto *entry:nodes)versions[indices.at(entry)]=entry->VersionAdded;
            std::stable_sort(entries.begin(),entries.end(),[&](auto a,auto b){return versions[a]<versions[b];});
        }
        for(auto entry:entries){
            program->entryRecordBytes.push_back(recordSizes[entry]);
            program->entryIds.push_back(nodeIds[entry]);
        }
        program->nodeIds=std::move(nodeIds);program->nodeRecordBytes=std::move(recordSizes);
        output.workGraphs.push_back(std::move(program));
        return true;
    }
};

constexpr std::uint64_t genericProgramTag=UINT64_C(0x4153424750524f47);
using GenericPrograms=std::map<std::string,std::shared_ptr<Pipeline>,std::less<>>;

HRESULT projectGenericPrograms(Device &device,const D3D12DDIARG_CREATE_STATE_OBJECT_0054 &desc,
    GenericPrograms &programs,const StateObject *parent)
{
    if(device.interfaceVersion<D3D12DDI_SUPPORTED_0108||desc.Type!=D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE)return E_NOTIMPL;
    if(desc.NumSubobjects&&!desc.pSubobjects)return E_INVALIDARG;
    if(parent){if(parent->genericPrograms.empty()||parent->identity)return E_NOTIMPL;programs=parent->genericPrograms;}
    struct Export {
        std::shared_ptr<const ProgramShader> shader;
        RootSignature *root=nullptr;
    };
    std::map<std::string,Export,std::less<>> exports;
    std::set<RootSignature *> roots;
    std::vector<const D3D12DDI_GENERIC_PROGRAM_DESC_0108 *> descriptions;
    const D3D12DDI_FUNCTION_SUMMARY_0054 *summary=nullptr;
    UINT nodeMask=0;
    auto rootOf=[&](const D3D12DDI_STATE_SUBOBJECT_0054 &sub)->RootSignature *{
        if(!sub.pDesc)return nullptr;
        auto *root=static_cast<RootSignature *>(static_cast<const D3D12DDI_GLOBAL_ROOT_SIGNATURE_0054 *>(sub.pDesc)->hGlobalRootSignature.pDrvPrivate);
        return root&&root->device==&device&&root->identity?root:nullptr;
    };
    for(UINT i=0;i<desc.NumSubobjects;++i){
        const auto &sub=desc.pSubobjects[i];
        if(!sub.pDesc)return E_INVALIDARG;
        switch(sub.Type){
        case D3D12DDI_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY:{
            const auto &library=*static_cast<const D3D12DDI_DXIL_LIBRARY_DESC_0054 *>(sub.pDesc);
            if(library.NumExports&&!library.pExports)return E_INVALIDARG;
            auto shader=std::make_shared<ProgramShader>();std::string entry;
            const auto status=shaderProgramDxil(library.pDXILLibrary,shader->stage,shader->bytecode,shader->signature,library.NumExports?nullptr:&entry);
            if(FAILED(status))return status;
            if(!library.NumExports){
                if(!exports.emplace(entry,Export{shader}).second)return E_INVALIDARG;
            }else for(UINT j=0;j<library.NumExports;++j){
                const auto &e=library.pExports[j];std::string name;
                if(e.Flags||!exportName(e.Name,name)||name.empty()||
                    !exports.emplace(std::move(name),Export{shader}).second)return E_INVALIDARG;
            }
            break;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_GENERIC_PROGRAM:
            descriptions.push_back(static_cast<const D3D12DDI_GENERIC_PROGRAM_DESC_0108 *>(sub.pDesc));break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:{
            auto *root=rootOf(sub);if(!root)return E_INVALIDARG;roots.insert(root);break;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_NODE_MASK:
            nodeMask=static_cast<const D3D12DDI_NODE_MASK_0054 *>(sub.pDesc)->NodeMask;if(nodeMask>1)return E_INVALIDARG;break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_SHADER_EXPORT_SUMMARY:
            if(summary)return E_INVALIDARG;summary=static_cast<const D3D12DDI_FUNCTION_SUMMARY_0054 *>(sub.pDesc);break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_BLEND:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_RASTERIZER:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_FLAGS:
        case D3D12DDI_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:break;
        default:return E_NOTIMPL;
        }
    }
    if(summary){
        if(summary->NumExportedFunctions&&!summary->pSummaries)return E_INVALIDARG;
        for(UINT i=0;i<summary->NumExportedFunctions;++i){
            const auto &node=summary->pSummaries[i];
            if(node.NumAssociatedSubobjects&&!node.ppAssociatedSubobjects)return E_INVALIDARG;
            std::string unmangled,mangled;
            if(!exportName(node.ExportNameUnmangled,unmangled)||!exportName(node.ExportNameMangled,mangled))return E_INVALIDARG;
            auto found=exports.find(unmangled);if(found==exports.end())found=exports.find(mangled);
            if(found==exports.end())continue;
            for(UINT j=0;j<node.NumAssociatedSubobjects;++j){
                const auto *sub=node.ppAssociatedSubobjects[j];if(!sub)return E_INVALIDARG;
                if(sub->Type==D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE){
                    auto *root=rootOf(*sub);if(!root||(found->second.root&&found->second.root!=root))return E_INVALIDARG;
                    found->second.root=root;
                }
            }
        }
    }
    for(const auto *description:descriptions){
        std::string name;
        if(!exportName(description->ProgramName,name)||name.empty()||programs.count(name)||
            !description->NumExports||!description->pExports||(description->NumSubobjects&&!description->pSubobjects))return E_INVALIDARG;
        RootSignature *root=nullptr;
        for(UINT i=0;i<description->NumSubobjects;++i){
            const auto *sub=description->pSubobjects[i];if(!sub)return E_INVALIDARG;
            if(sub->Type==D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE){
                auto *selected=rootOf(*sub);if(!selected||(root&&root!=selected))return E_INVALIDARG;root=selected;
            }
        }
        std::array<const ProgramShader *,8> stages{};
        for(UINT i=0;i<description->NumExports;++i){
            std::string key;if(!exportName(description->pExports[i],key)||key.empty())return E_INVALIDARG;
            const auto found=exports.find(key);if(found==exports.end())return E_INVALIDARG;
            auto *shader=found->second.shader.get();
            auto &stage=stages[UINT(shader->stage)];if(stage)return E_INVALIDARG;stage=shader;
            if(auto *selected=found->second.root){if(root&&root!=selected)return E_INVALIDARG;root=selected;}
        }
        if(!root&&roots.size()==1)root=*roots.begin();
        if(!root)return E_INVALIDARG;
        std::shared_ptr<Pipeline> pipeline;
        const auto status=createGenericProgramPipeline(device,*description,stages,*root,nodeMask,pipeline);
        if(FAILED(status))return status;
        programs.emplace(std::move(name),std::move(pipeline));
    }
    return programs.empty()?E_INVALIDARG:S_OK;
}

HRESULT projectStateObject(Device &device,const D3D12DDIARG_CREATE_STATE_OBJECT_0054 &desc,Projection &out,const StateObject *parent)
{
    if(desc.Type!=D3D12DDI_STATE_OBJECT_TYPE_COLLECTION&&desc.Type!=D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE&&
        desc.Type!=D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE)return E_NOTIMPL;
    if(desc.Type==D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE&&
        (device.interfaceVersion<D3D12DDI_SUPPORTED_0108||!device.transport.workGraphsSupported()))return E_NOTIMPL;
    if((desc.NumSubobjects&&!desc.pSubobjects)||!out.put(StateObjectWire{UINT(desc.Type),desc.NumSubobjects}))
        return E_INVALIDARG;
    const bool executable=desc.Type==D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE;
    const bool canLinkRayLibraries=!executable&&device.transport.rayLibraryLinkageSupported();
    const bool inspectGraphLibraries=executable||(desc.Type==D3D12DDI_STATE_OBJECT_TYPE_COLLECTION&&
        device.interfaceVersion>=D3D12DDI_SUPPORTED_0108);
    const bool inspectLibraries=inspectGraphLibraries||(canLinkRayLibraries&&desc.Type==D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
    std::vector<std::vector<std::uint8_t>> graphLibraries;
    if(inspectLibraries){
        graphLibraries.resize(desc.NumSubobjects);
        for(UINT i=0;i<desc.NumSubobjects;++i){
            const auto &sub=desc.pSubobjects[i];if(!sub.pDesc)return E_INVALIDARG;
            if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY){
                const auto &d=*static_cast<const D3D12DDI_DXIL_LIBRARY_DESC_0054 *>(sub.pDesc);
                bool needed=false,nodes=false;
                const auto status=shaderLibraryDxil(d.pDXILLibrary,graphLibraries[i],
                    inspectGraphLibraries?&needed:nullptr,inspectGraphLibraries?&nodes:nullptr);
                if(FAILED(status))return status;
                out.hasWorkGraphNodes|=nodes;
                if(executable)out.projectedRecords|=needed;
                else if(nodes){
                    const auto projected=projectWorkGraphLibrary(graphLibraries[i]);
                    if(FAILED(projected))return projected;
                }
            }else if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG&&executable){
                const auto &config=*static_cast<const D3D12DDI_STATE_OBJECT_CONFIG_0054 *>(sub.pDesc);
                out.projectedRecords|=(config.Flags&D3D12DDI_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS)!=0;
            }else if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION){
                const auto &d=*static_cast<const D3D12DDI_EXISTING_COLLECTION_DESC_0054 *>(sub.pDesc);
                const auto *collection=static_cast<const StateObject *>(d.hExistingCollection.pDrvPrivate);
                if(!collection||collection->device!=&device||!collection->identity)return E_INVALIDARG;
                out.hasWorkGraphNodes|=collection->hasWorkGraphNodes;
                if(executable)out.projectedRecords|=collection->hasWorkGraphNodes;
            }
        }
        if(out.projectedRecords)for(auto &dxil:graphLibraries)if(!dxil.empty()){
            const auto status=projectWorkGraphLibrary(dxil);
            if(FAILED(status))return status;
        }
    }
    bool retainRayLibraries=false;
    if(canLinkRayLibraries&&!out.hasWorkGraphNodes){
        retainRayLibraries=parent&&!parent->rayLibraries.empty();
        for(UINT i=0;i<desc.NumSubobjects;++i){
            const auto &sub=desc.pSubobjects[i];if(!sub.pDesc)return E_INVALIDARG;
            if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG&&desc.Type==D3D12DDI_STATE_OBJECT_TYPE_COLLECTION){
                const auto &config=*static_cast<const D3D12DDI_STATE_OBJECT_CONFIG_0054 *>(sub.pDesc);
                retainRayLibraries|=(config.Flags&(D3D12DDI_STATE_OBJECT_FLAG_ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS|
                    D3D12DDI_STATE_OBJECT_FLAG_ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_DEFINITIONS))!=0;
            }else if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION){
                const auto &d=*static_cast<const D3D12DDI_EXISTING_COLLECTION_DESC_0054 *>(sub.pDesc);
                const auto *collection=static_cast<const StateObject *>(d.hExistingCollection.pDrvPrivate);
                if(!collection||collection->device!=&device||!collection->identity)return E_INVALIDARG;
                retainRayLibraries|=!collection->rayLibraries.empty();
            }else if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY&&
                desc.Type==D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE&&inspectLibraries){
                ShaderLibraryMetadata metadata;
                const auto &code=graphLibraries[i];
                retainRayLibraries|=readShaderLibraryMetadata(code.data(),code.size(),metadata)&&externalLibraryDependencies(metadata);
            }
        }
    }
    RaySummaryFlags raySummaryFlags;
    RaySummaryNames raySummaryNames;
    if(retainRayLibraries){
        if(parent){
            for(const auto &library:parent->rayLibraries)retainRayLibrary(out,library);
            out.rayHitGroups=parent->rayHitGroups;
        }
        for(UINT i=0;i<desc.NumSubobjects;++i){
            const auto &sub=desc.pSubobjects[i];
            if(sub.Type!=D3D12DDI_STATE_SUBOBJECT_TYPE_SHADER_EXPORT_SUMMARY)continue;
            const auto &summary=*static_cast<const D3D12DDI_FUNCTION_SUMMARY_0054 *>(sub.pDesc);
            if(summary.NumExportedFunctions&&!summary.pSummaries)return E_INVALIDARG;
            for(UINT j=0;j<summary.NumExportedFunctions;++j){
                const auto &node=summary.pSummaries[j];
                std::string mangled,unmangled;
                if(!exportName(node.ExportNameMangled,mangled)||!exportName(node.ExportNameUnmangled,unmangled))return E_INVALIDARG;
                if(!mangled.empty())raySummaryFlags[mangled]|=static_cast<UINT>(node.Flags);
                if(!unmangled.empty())raySummaryFlags[unmangled]|=static_cast<UINT>(node.Flags);
                if(!mangled.empty()&&!unmangled.empty())raySummaryNames[unmangled].insert(mangled);
            }
        }
    }
    const RootSignature *metadataRoot=nullptr,*localMetadataRoot=nullptr;
    LocalDescriptorMetadataLayout localLayout;
    bool sharedGlobal=desc.Type==D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE&&!parent;
    bool hasLocalArguments=false,sharedLocal=sharedGlobal&&!retainRayLibraries&&device.transport.rayLocalMetadataSupported();
    constexpr auto localKinds=DescriptorMetadataViews|DescriptorMetadataSamplers|DescriptorMetadataBorder|
        DescriptorMetadataFeedback|DescriptorMetadataPackedBorder;
    auto inspectRoot=[&](const D3D12DDI_STATE_SUBOBJECT_0054 &sub){
        if(!sub.pDesc){sharedGlobal=false;return;}
        if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE){
            const auto *root=static_cast<const RootSignature *>(static_cast<const D3D12DDI_GLOBAL_ROOT_SIGNATURE_0054 *>(sub.pDesc)->hGlobalRootSignature.pDrvPrivate);
            if(!root||root->device!=&device||!root->identity||(metadataRoot&&metadataRoot!=root))sharedGlobal=false;
            else metadataRoot=root;
        }else if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE){
            const auto *root=static_cast<const RootSignature *>(static_cast<const D3D12DDI_LOCAL_ROOT_SIGNATURE_0054 *>(sub.pDesc)->hLocalRootSignature.pDrvPrivate);
            RootSignatureHeader header{};
            if(!root||root->device!=&device||!root->identity||root->wire.size()<sizeof(header)){sharedGlobal=false;return;}
            std::memcpy(&header,root->wire.data(),sizeof(header));
            if(!header.parameterCount&&!header.samplerCount)return;
            hasLocalArguments=true;
            if(!sharedLocal)return;
            LocalDescriptorMetadataLayout layout;
            if(!(root->descriptorMetadata&DescriptorMetadataBorder)||
                !localDescriptorMetadataLayout(root->wire.data(),root->wire.size(),layout)||layout.tables.empty()||
                (localMetadataRoot&&(layout.tables!=localLayout.tables||
                    (root->descriptorMetadata&localKinds)!=(localMetadataRoot->descriptorMetadata&localKinds)))){
                sharedLocal=false;return;
            }
            if(!localMetadataRoot){localMetadataRoot=root;localLayout=std::move(layout);}
        }
    };
    if(sharedGlobal)for(UINT i=0;i<desc.NumSubobjects&&sharedGlobal;++i){
        const auto &sub=desc.pSubobjects[i];if(!sub.pDesc)return E_INVALIDARG;
        if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION)sharedGlobal=false;
        else if(sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_SHADER_EXPORT_SUMMARY){
            const auto &summary=*static_cast<const D3D12DDI_FUNCTION_SUMMARY_0054 *>(sub.pDesc);
            if(summary.NumExportedFunctions&&!summary.pSummaries)return E_INVALIDARG;
            for(UINT j=0;j<summary.NumExportedFunctions&&sharedGlobal;++j){
                const auto &node=summary.pSummaries[j];
                if(node.NumAssociatedSubobjects&&!node.ppAssociatedSubobjects)return E_INVALIDARG;
                for(UINT k=0;k<node.NumAssociatedSubobjects;++k){
                    if(!node.ppAssociatedSubobjects[k])return E_INVALIDARG;
                    inspectRoot(*node.ppAssociatedSubobjects[k]);
                }
            }
        }else inspectRoot(sub);
    }
    auto localBindingsDisjoint=[&](){
        if(!metadataRoot)return true;
        const auto &wire=metadataRoot->wire;
        RootSignatureHeader header{};
        if(wire.size()<sizeof(header))return false;
        std::memcpy(&header,wire.data(),sizeof(header));
        std::size_t samplers=0,flags=0;
        if(!rootSamplerOffsets(header,wire.size(),samplers,flags))return false;
        const auto overlap=[&](UINT type,UINT space,UINT first,UINT count){
            const auto end=count==UINT_MAX?UINT64_MAX:std::uint64_t(first)+count;
            for(const auto &table:localLayout.tables)for(const auto &range:table){
                const auto localEnd=range[3]==UINT_MAX?UINT64_MAX:std::uint64_t(range[2])+range[3];
                if(range[0]==type&&range[1]==space&&std::uint64_t(first)<localEnd&&std::uint64_t(range[2])<end)return true;
            }
            return false;
        };
        const auto ranges=sizeof(header)+std::size_t(header.parameterCount)*sizeof(RootParameterWire);
        for(UINT i=0;i<header.rangeCount;++i){
            RootRangeWire range{};std::memcpy(&range,wire.data()+ranges+std::size_t(i)*sizeof(range),sizeof(range));
            if(overlap(range.type,range.registerSpace,range.shaderRegister,range.count))return false;
        }
        for(UINT i=0;i<header.parameterCount;++i){
            RootParameterWire parameter{};
            std::memcpy(&parameter,wire.data()+sizeof(header)+std::size_t(i)*sizeof(parameter),sizeof(parameter));
            if(parameter.type==D3D12_ROOT_PARAMETER_TYPE_SRV&&overlap(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
                parameter.registerSpace,parameter.shaderRegister,1))return false;
        }
        for(UINT i=0;i<header.samplerCount;++i){
            D3D12_STATIC_SAMPLER_DESC sampler{};
            std::memcpy(&sampler,wire.data()+samplers+std::size_t(i)*sizeof(sampler),sizeof(sampler));
            if(overlap(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,sampler.RegisterSpace,sampler.ShaderRegister,1))return false;
        }
        return true;
    };
    const auto *globalMetadataRoot=metadataRoot;
    if(!sharedGlobal)metadataRoot=nullptr;
    else if(hasLocalArguments)
        metadataRoot=sharedLocal&&localMetadataRoot&&localBindingsDisjoint()?localMetadataRoot:nullptr;
    else if(!metadataRoot||!(metadataRoot->descriptorMetadata&DescriptorMetadataBorder))metadataRoot=nullptr;
    std::map<std::wstring,bool> resolvedExports;
    const bool completeRayPipeline=desc.Type==D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE&&!retainRayLibraries;
    if((desc.Type==D3D12DDI_STATE_OBJECT_TYPE_COLLECTION||completeRayPipeline)&&!out.hasWorkGraphNodes){
        for(UINT i=0;i<desc.NumSubobjects;++i){
            const auto &sub=desc.pSubobjects[i];if(!sub.pDesc)return E_INVALIDARG;
            if(sub.Type!=D3D12DDI_STATE_SUBOBJECT_TYPE_SHADER_EXPORT_SUMMARY)continue;
            const auto &summary=*static_cast<const D3D12DDI_FUNCTION_SUMMARY_0054 *>(sub.pDesc);
            if(!summary.OverallFlags&&!completeRayPipeline)continue;
            if(summary.NumExportedFunctions&&!summary.pSummaries)return E_INVALIDARG;
            for(UINT j=0;j<summary.NumExportedFunctions;++j){
                const auto &node=summary.pSummaries[j];
                for(const auto name:{node.ExportNameUnmangled,node.ExportNameMangled})if(name&&*name){
                    auto [entry,inserted]=resolvedExports.emplace(name,!node.Flags);
                    if(!inserted)entry->second&=!node.Flags;
                }
            }
        }
    }
    constexpr auto metadataKinds=DescriptorMetadataViews|DescriptorMetadataSamplers|DescriptorMetadataBorder|
        DescriptorMetadataFeedback|DescriptorMetadataPackedBorder|DescriptorMetadataPackedStaticBorder;
    const auto projectMetadata=[&](std::vector<std::uint8_t> &code,const RootSignature *root,const RootSignature *partner){
        std::vector<std::uint8_t> variant;
        const auto projected=shaderMipMetadataVariant(code.data(),static_cast<UINT>(code.size()),ShaderStage::Compute,
            root->wire,root->descriptorMetadata&metadataKinds,device.transport.customBorderSupported(),
            device.transport.viewMetadataStride(),device.transport.samplerHeapCapacity(),variant,
            partner?&partner->wire:nullptr,partner?partner->descriptorMetadata&metadataKinds:0u);
        traceDdi("ShaderRayMetadataVariant",code.size(),variant.size(),projected?S_OK:S_FALSE);
        if(projected)code=std::move(variant);
        return projected;
    };
    UINT projectedSubobjects=desc.NumSubobjects;
    auto appendLibrary=[&](std::vector<std::uint8_t> &code,UINT count,const D3D12DDI_EXPORT_DESC_0054 *exports,
        StateSubobject type=StateSubobject::Library){
        const bool localMetadata=type==StateSubobject::Library&&metadataRoot&&metadataRoot==localMetadataRoot&&
            projectMetadata(code,metadataRoot,globalMetadataRoot);
        const auto start=out.bytes.size();
        StateSubobjectWire header{type,0};
        const bool atomic64=!executable&&device.transport.raytracingAtomic64Supported()&&projectRaytracingAtomic64Library(code);
        if(code.size()>=StateLibraryRayLocalMetadata||!out.put(header)||
            !out.put(UINT(code.size())|(atomic64?StateLibraryAtomic64:0u)|(localMetadata?StateLibraryRayLocalMetadata:0u))||
            !out.append(code.data(),code.size())||!out.exports(count,exports))return false;
        header.bytes=UINT(out.bytes.size()-start-sizeof(header));
        std::memcpy(out.bytes.data()+start,&header,sizeof(header));return true;
    };
    for(UINT i=0;i<desc.NumSubobjects;++i){
        const auto &sub=desc.pSubobjects[i];if(!sub.pDesc)return E_INVALIDARG;
        StateSubobjectWire header{static_cast<StateSubobject>(sub.Type),0};
        const auto offset=out.bytes.size();
        if(!out.put(header))return E_INVALIDARG;
        switch(sub.Type){
        case D3D12DDI_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY:{
            const auto &d=*static_cast<const D3D12DDI_DXIL_LIBRARY_DESC_0054 *>(sub.pDesc);
            std::vector<std::uint8_t> dxil;
            if(inspectLibraries){
                if(resolvedExports.empty())dxil=std::move(graphLibraries[i]);
                else dxil=graphLibraries[i];
            }else{
                const auto status=shaderLibraryDxil(d.pDXILLibrary,dxil);if(FAILED(status))return status;
            }
            if(metadataRoot&&metadataRoot!=localMetadataRoot)projectMetadata(dxil,metadataRoot,nullptr);
            if(d.NumExports&&!d.pExports)return E_INVALIDARG;
            if(retainRayLibraries){
                auto linked=normalizeRayLibrary(dxil,d.NumExports,d.pExports,raySummaryFlags,raySummaryNames);
                traceDdi("ShaderRayLibraryNormalize",dxil.size(),linked?linked->dxil.size():0,linked?S_OK:S_FALSE);
                if(linked)retainRayLibrary(out,std::move(linked),true);
                else if(d.NumExports>1)for(UINT j=0;j<d.NumExports;++j){
                    auto selected=normalizeRayLibrary(dxil,1,d.pExports+j,raySummaryFlags,raySummaryNames);
                    traceDdi("ShaderRayLibraryNormalize",dxil.size(),selected?selected->dxil.size():0,selected?S_OK:S_FALSE);
                    retainRayLibrary(out,std::move(selected),true);
                }
            }
            out.bytes.resize(offset);
            ShaderLibraryMetadata metadata;
            const bool hasMetadata=!resolvedExports.empty()&&d.NumExports&&
                readShaderLibraryMetadata(dxil.data(),dxil.size(),metadata);
            bool isolateMixedPipeline=false;
            if(completeRayPipeline&&hasMetadata){
                std::set<std::string,std::less<>> selected;
                for(UINT j=0;j<d.NumExports;++j){
                    const auto &e=d.pExports[j];std::string original;
                    if(!exportName(e.ExportToRename&&*e.ExportToRename?e.ExportToRename:e.Name,original))return E_INVALIDARG;
                    selected.insert(std::move(original));
                }
                isolateMixedPipeline=std::any_of(metadata.functions.begin(),metadata.functions.end(),[&](const auto &function){
                    return function.kind!=6&&!selected.count(function.name)&&!selected.count(function.unmangled);
                });
            }
            if(hasMetadata&&(!completeRayPipeline||isolateMixedPipeline)){
                std::map<std::string,UINT,std::less<>> nameCounts;
                for(const auto &function:metadata.functions)++nameCounts[function.unmangled];
                std::map<std::string,std::string,std::less<>> sourceNames,parents;
                for(const auto &function:metadata.functions){
                    if(function.kind<7||function.kind>12||!function.dependencies.empty()||function.unmangled.empty()||
                        function.unmangled.find_first_of(";=")!=std::string::npos||nameCounts[function.unmangled]!=1)continue;
                    sourceNames.emplace(function.name,function.unmangled);
                    sourceNames.emplace(function.unmangled,function.unmangled);
                    parents.emplace(function.unmangled,function.unmangled);
                }
                auto rootOf=[&](std::string name){
                    while(parents.at(name)!=name)name=parents.at(name);
                    return name;
                };
                auto sourceOf=[&](const D3D12DDI_EXPORT_DESC_0054 &e)->const std::string *{
                    const auto resolved=resolvedExports.find(e.Name);
                    if(resolved==resolvedExports.end()||!resolved->second)return nullptr;
                    std::string source;
                    if(!exportName(e.ExportToRename&&*e.ExportToRename?e.ExportToRename:e.Name,source))return nullptr;
                    const auto found=sourceNames.find(source);
                    return found==sourceNames.end()?nullptr:&found->second;
                };
                std::map<std::string,std::string,std::less<>> aliases;
                for(UINT k=0;k<desc.NumSubobjects;++k){
                    const auto &other=desc.pSubobjects[k];
                    if(other.Type!=D3D12DDI_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY)continue;
                    const auto &library=*static_cast<const D3D12DDI_DXIL_LIBRARY_DESC_0054 *>(other.pDesc);
                    if(library.pDXILLibrary!=d.pDXILLibrary&&(!inspectLibraries||graphLibraries[k]!=dxil))continue;
                    if(library.NumExports&&!library.pExports)return E_INVALIDARG;
                    for(UINT j=0;j<library.NumExports;++j){
                        const auto &e=library.pExports[j];if(!e.Name||!*e.Name||e.Flags)return E_INVALIDARG;
                        if(const auto *source=sourceOf(e)){
                            std::string name;if(!exportName(e.Name,name))return E_INVALIDARG;
                            const auto [found,inserted]=aliases.emplace(name,*source);
                            if(!inserted&&found->second!=*source)return E_INVALIDARG;
                        }
                    }
                }
                for(UINT k=0;k<desc.NumSubobjects;++k){
                    const auto &other=desc.pSubobjects[k];
                    if(other.Type!=D3D12DDI_STATE_SUBOBJECT_TYPE_HIT_GROUP)continue;
                    const auto &group=*static_cast<const D3D12DDI_HIT_GROUP_DESC_0054 *>(other.pDesc);
                    std::string any,intersection;
                    if(!exportName(group.AnyHitShaderImport,any)||!exportName(group.IntersectionShaderImport,intersection))return E_INVALIDARG;
                    const auto a=aliases.find(any),b=aliases.find(intersection);
                    if(a==aliases.end()||b==aliases.end())continue;
                    const auto first=rootOf(a->second),second=rootOf(b->second);
                    if(first!=second)parents[std::max(first,second)]=std::min(first,second);
                }
                std::map<std::string,std::vector<D3D12DDI_EXPORT_DESC_0054>,std::less<>> selected;
                std::vector<D3D12DDI_EXPORT_DESC_0054> remaining;
                for(UINT j=0;j<d.NumExports;++j){
                    const auto &e=d.pExports[j];if(!e.Name||!*e.Name||e.Flags)return E_INVALIDARG;
                    if(const auto *source=sourceOf(e))selected[rootOf(*source)].push_back(e);
                    else remaining.push_back(e);
                }
                UINT emitted=0;
                for(auto &[root,exports]:selected){
                    std::wstring selectors;
                    for(const auto &entry:parents){
                        if(rootOf(entry.first)!=root)continue;
                        const auto &name=entry.first;
                        const auto count=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,name.data(),static_cast<int>(name.size()),nullptr,0);
                        if(count<=0)return E_INVALIDARG;
                        if(!selectors.empty())selectors+=L";";
                        const auto selectorOffset=selectors.size();selectors.resize(selectorOffset+count);
                        if(MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,name.data(),static_cast<int>(name.size()),
                            selectors.data()+selectorOffset,count)!=count)return E_INVALIDARG;
                    }
                    std::vector<std::uint8_t> variant;
                    const auto projected=shaderLibraryExportVariant(dxil,selectors.c_str(),variant);
                    traceDdi("ShaderRayLibraryExportVariant",dxil.size(),variant.size(),projected?S_OK:S_FALSE);
                    if(projected){
                        if(!appendLibrary(variant,static_cast<UINT>(exports.size()),exports.data()))return E_INVALIDARG;
                        ++emitted;
                    }else remaining.insert(remaining.end(),exports.begin(),exports.end());
                }
                if(!remaining.empty()){
                    if(isolateMixedPipeline)for(const auto &e:remaining){
                        std::string original;
                        if(!exportName(e.ExportToRename&&*e.ExportToRename?e.ExportToRename:e.Name,original))return E_INVALIDARG;
                        const auto matches=[&](const ShaderLibraryFunction &f){return f.name==original||f.unmangled==original;};
                        const bool helper=std::any_of(metadata.functions.begin(),metadata.functions.end(),matches)&&
                            std::none_of(metadata.functions.begin(),metadata.functions.end(),[&](const auto &f){return matches(f)&&f.kind!=6;});
                        if(!helper&&!metadata.subobjects.count(original))return E_NOTIMPL;
                    }
                    if(!appendLibrary(dxil,static_cast<UINT>(remaining.size()),remaining.data()))return E_INVALIDARG;
                    ++emitted;
                }
                if(!emitted||emitted-1>UINT_MAX-projectedSubobjects)return E_INVALIDARG;
                projectedSubobjects+=emitted-1;
            }else if(!appendLibrary(dxil,d.NumExports,d.pExports))return E_INVALIDARG;
            continue;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION:{
            const auto &d=*static_cast<const D3D12DDI_EXISTING_COLLECTION_DESC_0054 *>(sub.pDesc);
            auto *collection=static_cast<StateObject *>(d.hExistingCollection.pDrvPrivate);
            if(!collection||collection->device!=&device||!collection->identity||
                !out.put(collection->identity)||!out.exports(d.NumExports,d.pExports))return E_INVALIDARG;
            out.inherited.push_back(collection->identifiers);
            if(retainRayLibraries){
                if(!d.NumExports){
                    for(const auto &library:collection->rayLibraries)retainRayLibrary(out,library);
                    out.rayHitGroups.insert(out.rayHitGroups.end(),collection->rayHitGroups.begin(),collection->rayHitGroups.end());
                }else for(UINT j=0;j<d.NumExports;++j){
                    const auto &e=d.pExports[j];
                    std::string original;if(!exportName(e.ExportToRename&&*e.ExportToRename?e.ExportToRename:e.Name,original))return E_INVALIDARG;
                    for(const auto &group:collection->rayHitGroups)if(group.name==original){
                        auto imported=group;if(!exportName(e.Name,imported.name))return E_INVALIDARG;
                        out.rayHitGroups.push_back(std::move(imported));
                    }
                    bool matched=false;
                    for(const auto &library:collection->rayLibraries){
                        if(std::none_of(library->metadata.functions.begin(),library->metadata.functions.end(),[&](const auto &function){
                            return function.name==original||function.unmangled==original;
                        }))continue;
                        matched=true;
                        if(!e.ExportToRename||!*e.ExportToRename||!std::wcscmp(e.Name,e.ExportToRename))retainRayLibrary(out,library);
                        else retainRayLibrary(out,normalizeRayLibrary(library->dxil,1,&e,raySummaryFlags,raySummaryNames));
                    }
                    if(!matched)for(const auto &library:collection->rayLibraries)retainRayLibrary(out,library);
                }
            }
            break;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_HIT_GROUP:{
            const auto &d=*static_cast<const D3D12DDI_HIT_GROUP_DESC_0054 *>(sub.pDesc);
            if(!d.HitGroupExport||!*d.HitGroupExport||!out.put(UINT(d.Type))||!out.put(UINT(d.SummaryFlags))||
                !out.name(d.HitGroupExport)||!out.name(d.ClosestHitShaderImport)||
                !out.name(d.AnyHitShaderImport)||!out.name(d.IntersectionShaderImport))return E_INVALIDARG;
            if(retainRayLibraries&&d.AnyHitShaderImport&&*d.AnyHitShaderImport&&
                d.IntersectionShaderImport&&*d.IntersectionShaderImport){
                RayLinkHitGroup group;
                if(!exportName(d.HitGroupExport,group.name)||!exportName(d.IntersectionShaderImport,group.intersection)||
                    !exportName(d.AnyHitShaderImport,group.anyHit))return E_INVALIDARG;
                out.rayHitGroups.push_back(std::move(group));
            }
            break;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_WORK_GRAPH:{
            if(device.interfaceVersion<D3D12DDI_SUPPORTED_0108)return E_NOTIMPL;
            const auto &description=*static_cast<const D3D12DDI_WORK_GRAPH_DESC_0108 *>(sub.pDesc);
            const WorkGraphProgramDescription *prior=nullptr;
            if(parent){
                std::string name;
                if(!exportName(description.ProgramName,name)||name.empty())return E_INVALIDARG;
                const auto existing=std::find_if(parent->workGraphs.begin(),parent->workGraphs.end(),[&](const auto &program){return program->name==name;});
                if(existing!=parent->workGraphs.end())prior=existing->get();
            }
            GraphProjection graph{out,prior};
            if(!graph.write(description))return E_INVALIDARG;
            break;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_SHADER_EXPORT_SUMMARY:{
            const auto &d=*static_cast<const D3D12DDI_FUNCTION_SUMMARY_0054 *>(sub.pDesc);
            if((d.NumExportedFunctions&&!d.pSummaries)||!out.put(d.NumExportedFunctions)||
                !out.put(UINT(d.OverallFlags)))return E_INVALIDARG;
            for(UINT j=0;j<d.NumExportedFunctions;++j){
                const auto &node=d.pSummaries[j];
                if((node.NumAssociatedSubobjects&&!node.ppAssociatedSubobjects)||
                    !out.name(node.ExportNameUnmangled)||!out.name(node.ExportNameMangled)||
                    !out.put(UINT(node.Flags))||!out.put(node.NumAssociatedSubobjects))return E_INVALIDARG;
                for(UINT k=0;k<node.NumAssociatedSubobjects;++k){
                    StateAssociationWire wire{};
                    if(!node.ppAssociatedSubobjects[k]||!association(device,*node.ppAssociatedSubobjects[k],wire)||
                        !out.put(wire))return E_INVALIDARG;
                }
            }
            break;
        }
        default:{
            StateAssociationWire wire{};
            if(!association(device,sub,wire))return E_NOTIMPL;
            if(!out.put(wire))return E_INVALIDARG;
            break;
        }
        }
        header.bytes=UINT(out.bytes.size()-offset-sizeof(header));
        std::memcpy(out.bytes.data()+offset,&header,sizeof(header));
    }
    if(retainRayLibraries&&desc.Type==D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE){
        struct Definition {const RayLinkLibrary *library;const ShaderLibraryFunction *function;};
        std::map<std::string,Definition,std::less<>> definitions;
        std::set<std::string,std::less<>> ambiguous;
        for(const auto &library:out.rayLibraries)for(const auto &function:library->metadata.functions){
            const auto [found,inserted]=definitions.emplace(function.name,Definition{library.get(),&function});
            if(!inserted&&found->second.library->dxil!=library->dxil)ambiguous.insert(function.name);
        }
        struct Target {
            const Definition *definition;
            LPCWSTR name,mangled;
            bool needsLink;
        };
        std::map<std::string,Target,std::less<>> targets;
        std::map<std::string,std::string,std::less<>> aliases;
        std::set<std::string,std::less<>> ambiguousAliases;
        std::vector<std::string> orderedTargets;
        for(UINT i=0;i<desc.NumSubobjects;++i){
            const auto &sub=desc.pSubobjects[i];
            if(sub.Type!=D3D12DDI_STATE_SUBOBJECT_TYPE_SHADER_EXPORT_SUMMARY)continue;
            const auto &summary=*static_cast<const D3D12DDI_FUNCTION_SUMMARY_0054 *>(sub.pDesc);
            for(UINT j=0;j<summary.NumExportedFunctions;++j){
                const auto &node=summary.pSummaries[j];
                if(node.Flags||!node.ExportNameUnmangled||!*node.ExportNameUnmangled)continue;
                std::string symbol,name;
                if(!exportName(node.ExportNameMangled,symbol)||!exportName(node.ExportNameUnmangled,name))return E_INVALIDARG;
                const auto found=definitions.find(symbol);
                if(found==definitions.end()||ambiguous.count(symbol))continue;
                const auto &definition=found->second;
                if(definition.function->kind<7||definition.function->kind>12)continue;
                const bool needsLink=!definition.function->dependencies.empty()||
                    (definition.library->sourceExternal&&(out.directRayLibraries.count(definition.library)||
                        definition.library->unresolved.count(symbol)));
                if(targets.emplace(symbol,Target{&definition,node.ExportNameUnmangled,node.ExportNameMangled,needsLink}).second)
                    orderedTargets.push_back(symbol);
                const auto [alias,inserted]=aliases.emplace(name,symbol);
                if(!inserted&&alias->second!=symbol)ambiguousAliases.insert(name);
            }
        }
        const auto resolve=[&](const std::string &name){
            if(targets.count(name))return name;
            const auto alias=aliases.find(name);
            return alias==aliases.end()||ambiguousAliases.count(name)?std::string{}:alias->second;
        };
        std::map<std::string,std::set<std::string,std::less<>>,std::less<>> pairs;
        for(const auto &group:out.rayHitGroups){
            const auto intersection=resolve(group.intersection),anyHit=resolve(group.anyHit);
            if(intersection.empty()||anyHit.empty()||targets.at(intersection).definition->function->kind!=8||
                targets.at(anyHit).definition->function->kind!=9)continue;
            pairs[intersection].insert(anyHit);pairs[anyHit].insert(intersection);
        }
        auto projectLinked=[&](const std::vector<std::string> &selected)->HRESULT{
            std::set<std::string,std::less<>> visited;
            std::set<const RayLinkLibrary *> seenLibraries;
            std::vector<const std::vector<std::uint8_t> *> inputs;
            std::vector<std::string> pending=selected;
            bool complete=true;
            while(!pending.empty()){
                auto dependency=std::move(pending.back());pending.pop_back();
                if(!visited.insert(dependency).second)continue;
                const auto next=definitions.find(dependency);
                if(next==definitions.end()||ambiguous.count(dependency)){complete=false;break;}
                const auto flags=raySummaryFlags.find(dependency);
                if(flags!=raySummaryFlags.end()&&flags->second&&
                    (next->second.function->kind!=6||
                        (flags->second&~UINT(D3D12DDI_EXPORT_SUMMARY_FLAG_UNRESOLVED_RESOURCE_BINDINGS)))){complete=false;break;}
                const auto &resolved=next->second;
                if(seenLibraries.insert(resolved.library).second)inputs.push_back(&resolved.library->dxil);
                pending.insert(pending.end(),resolved.function->dependencies.begin(),resolved.function->dependencies.end());
            }
            std::wstring selectors;
            std::set<std::wstring,std::less<>> uniqueSelectors;
            for(const auto &symbol:selected){
                const auto &target=targets.at(symbol);
                const std::wstring_view selector(target.name);
                if(selector.find_first_of(L";=,")!=std::wstring_view::npos||
                    !uniqueSelectors.emplace(selector).second){complete=false;break;}
                if(!selectors.empty())selectors+=L";";
                selectors+=selector;
            }
            std::vector<std::uint8_t> linked;
            ShaderLibraryMetadata metadata;
            const bool projected=complete&&shaderLibraryLinkVariant(inputs,selectors.c_str(),linked)&&
                readShaderLibraryMetadata(linked.data(),linked.size(),metadata)&&!externalLibraryDependencies(metadata)&&
                std::all_of(selected.begin(),selected.end(),[&](const auto &symbol){
                    return std::any_of(metadata.functions.begin(),metadata.functions.end(),[&](const auto &function){
                        return function.name==symbol&&function.kind==targets.at(symbol).definition->function->kind;
                    });
                });
            traceDdi("ShaderRayLinkageVariant",inputs.size(),linked.size(),projected?S_OK:S_FALSE);
            if(!projected)return S_FALSE;
            std::vector<D3D12DDI_EXPORT_DESC_0054> replacements;
            replacements.reserve(selected.size());
            for(const auto &symbol:selected){
                D3D12DDI_EXPORT_DESC_0054 replacement{};
                replacement.Name=targets.at(symbol).name;replacement.ExportToRename=targets.at(symbol).mangled;
                replacements.push_back(replacement);
            }
            if(projectedSubobjects==UINT_MAX||replacements.size()>UINT_MAX||
                !appendLibrary(linked,static_cast<UINT>(replacements.size()),replacements.data(),StateSubobject::LinkedLibrary))return E_INVALIDARG;
            ++projectedSubobjects;return S_OK;
        };
        std::set<std::string,std::less<>> emitted;
        for(const auto &symbol:orderedTargets){
            if(!targets.at(symbol).needsLink||emitted.count(symbol))continue;
            std::vector<std::string> selected{symbol};
            std::set<std::string,std::less<>> included{symbol};
            for(std::size_t i=0;i<selected.size();++i){
                const auto pair=pairs.find(selected[i]);
                if(pair==pairs.end())continue;
                for(const auto &member:pair->second)
                    if(!emitted.count(member)&&included.insert(member).second)selected.push_back(member);
            }
            if(selected.size()>1){
                const auto status=projectLinked(selected);
                if(FAILED(status))return status;
                if(status==S_OK){emitted.insert(selected.begin(),selected.end());continue;}
            }
            const auto status=projectLinked({symbol});
            if(status!=S_OK)return FAILED(status)?status:E_NOTIMPL;
            emitted.insert(symbol);
        }
    }
    const StateObjectWire projected{UINT(desc.Type),projectedSubobjects};
    std::memcpy(out.bytes.data(),&projected,sizeof(projected));
    return S_OK;
}

}

ShaderIdentifierStore::~ShaderIdentifierStore()
{
    std::lock_guard<std::mutex> lock(device->shaderIdentifierMutex);
    for(auto &[name,entry]:identifiers){
        entry.value.reset();
        const auto found=device->shaderIdentifiers.find(entry.serial);
        if(found!=device->shaderIdentifiers.end()&&found->second.expired())
            device->shaderIdentifiers.erase(found);
    }
}

StateObject::~StateObject()
{
    if(!genericPrograms.empty()){
        std::lock_guard<std::mutex> lock(device->shaderIdentifierMutex);
        for(const auto &[name,pipeline]:genericPrograms){
            const auto found=device->genericPrograms.find(pipeline->identity);
            if(found!=device->genericPrograms.end()&&pipeline.use_count()==1)device->genericPrograms.erase(found);
        }
    }
    if(identity){
        {
            std::lock_guard<std::mutex> lock(device->shaderIdentifierMutex);
            for(std::size_t i=0;i<workGraphs.size();++i)device->workGraphPrograms.erase({identity,i});
        }
        device->error(device->transport.release(identity));
    }
}

SIZE_T APIENTRY stateObjectSize(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *d)
{return h.pDrvPrivate&&d?sizeof(StateObject):0;}

static HRESULT createStateObjectImpl(Device *device,const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *d,
    D3D12DDI_HSTATEOBJECT_0054 state,const StateObject *parent)
{
    if(!device||!d||!state.pDrvPrivate)return E_INVALIDARG;
    try{
        if(d->NumSubobjects&&!d->pSubobjects)return E_INVALIDARG;
        const bool generic=(parent&&!parent->genericPrograms.empty())||
            (d->NumSubobjects&&std::any_of(d->pSubobjects,d->pSubobjects+d->NumSubobjects,[](const auto &sub){
                return sub.Type==D3D12DDI_STATE_SUBOBJECT_TYPE_GENERIC_PROGRAM;}));
        if(generic){
            GenericPrograms programs;
            const auto status=projectGenericPrograms(*device,*d,programs,parent);
            if(FAILED(status))return status;
            auto *object=::new(state.pDrvPrivate) StateObject(device);
            object->type=UINT(d->Type);object->genericPrograms=std::move(programs);
            try{
                std::lock_guard<std::mutex> lock(device->shaderIdentifierMutex);
                for(const auto &[name,pipeline]:object->genericPrograms)device->genericPrograms[pipeline->identity]=pipeline;
            }catch(...){object->~StateObject();throw;}
            return S_OK;
        }
        Projection wire;
        if(device->transport.stateObjectRangesSupported())wire.limit=static_cast<std::size_t>(std::min<std::uint64_t>(UINT_MAX,ASB_D3D_BUFFER_MAX_BYTES));
        auto status=projectStateObject(*device,*d,wire,parent);
        if(FAILED(status))return status;
        if(parent){
            wire.inherited.push_back(parent->identifiers);
            auto merged=parent->workGraphs;
            for(auto &program:wire.workGraphs){
                const auto found=std::find_if(merged.begin(),merged.end(),[&](const auto &existing){return existing->name==program->name;});
                if(found==merged.end())merged.push_back(std::move(program));
                else{
                    const auto &old=**found;
                    if(program->entryIds.size()<old.entryIds.size()||
                        program->entryRecordBytes.size()<old.entryRecordBytes.size()||
                        !std::equal(old.entryIds.begin(),old.entryIds.end(),program->entryIds.begin())||
                        !std::equal(old.entryRecordBytes.begin(),old.entryRecordBytes.end(),program->entryRecordBytes.begin()))return E_INVALIDARG;
                    *found=std::move(program);
                }
            }
            wire.workGraphs=std::move(merged);
        }
        auto *object=::new(state.pDrvPrivate) StateObject(device);
        object->type=UINT(d->Type);
        object->identifiers->inherited=std::move(wire.inherited);
        status=device->transport.createStateObject(wire.bytes.data(),UINT(wire.bytes.size()),object->identity,parent?parent->identity:0);
        if(FAILED(status))object->~StateObject();
        else{
            object->hasWorkGraphNodes=wire.hasWorkGraphNodes||(parent&&parent->hasWorkGraphNodes);
            object->workGraphs=std::move(wire.workGraphs);
            object->rayLibraries=std::move(wire.rayLibraries);
            object->rayHitGroups=std::move(wire.rayHitGroups);
            try{
                std::lock_guard<std::mutex> lock(device->shaderIdentifierMutex);
                for(std::size_t i=0;i<object->workGraphs.size();++i)
                    device->workGraphPrograms.emplace(std::make_pair(object->identity,i),object->workGraphs[i]);
            }catch(...){object->~StateObject();throw;}
        }
        return status;
    }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
}

HRESULT APIENTRY createStateObject(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *d,
    D3D12DDI_HSTATEOBJECT_0054 state,D3D12DDI_HRTSTATEOBJECT_0054)
{
    return createStateObjectImpl(static_cast<Device *>(h.pDrvPrivate),d,state,nullptr);
}

SIZE_T APIENTRY addToStateObjectSize(D3D12DDI_HDEVICE h,const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *d)
{return h.pDrvPrivate&&d?sizeof(StateObject):0;}

HRESULT APIENTRY addToStateObject(D3D12DDI_HDEVICE h,const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *d,
    D3D12DDI_HSTATEOBJECT_0054 state,D3D12DDI_HRTSTATEOBJECT_0054)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if(!device||!d)return E_INVALIDARG;
    const auto *parent=static_cast<const StateObject *>(d->StateObjectToGrowFrom.pDrvPrivate);
    if(!parent||parent->device!=device||(!parent->identity&&parent->genericPrograms.empty())||parent->type!=UINT(d->Type))return E_INVALIDARG;
    if(d->Type==D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE){
        if(!device->transport.raytracing11Supported())return E_NOTIMPL;
    }else if(d->Type==D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE){
        if(device->interfaceVersion<D3D12DDI_SUPPORTED_0108)return E_NOTIMPL;
    }else return E_INVALIDARG;
    const D3D12DDIARG_CREATE_STATE_OBJECT_0054 description{d->Type,d->NumSubobjects,d->pSubobjects};
    return createStateObjectImpl(device,&description,state,parent);
}

void APIENTRY destroyStateObject(D3D12DDI_HDEVICE h,D3D12DDI_HSTATEOBJECT_0054 state)
{
    auto *object=static_cast<StateObject *>(state.pDrvPrivate);
    if(object&&object->device==h.pDrvPrivate)object->~StateObject();
}

void *APIENTRY getShaderIdentifier(D3D12DDI_HSTATEOBJECT_0054 state,LPCWSTR name)
{
    auto *object=static_cast<StateObject *>(state.pDrvPrivate);if(!object||!object->identity)return nullptr;
    try{
        std::string key;if(!exportName(name,key)||key.empty())return nullptr;
        auto &store=*object->identifiers;
        std::lock_guard<std::mutex> lock(store.mutex);
        const auto found=store.identifiers.find(key);
        if(found!=store.identifiers.end())return found->second.value.get();
        DeviceReply reply{};
        const auto status=object->device->transport.queryStateObject(object->identity,key.data(),UINT(key.size()),StateObjectQuery::ShaderIdentifier,reply);
        if(FAILED(status)){object->device->error(status);return nullptr;}
        if(!reply.values[4])return nullptr;
        ShaderIdentifierWire identifier{};std::memcpy(&identifier,reply.values,sizeof(identifier));
        const auto serial=reply.values[5];
        std::lock_guard<std::mutex> deviceLock(object->device->shaderIdentifierMutex);
        std::shared_ptr<ShaderIdentifierWire> value;
        if(serial){
            auto &reference=object->device->shaderIdentifiers[serial];
            value=reference.lock();
            if(!value){value=std::make_shared<ShaderIdentifierWire>(identifier);reference=value;}
        }else value=std::make_shared<ShaderIdentifierWire>(identifier);
        return store.identifiers.emplace(std::move(key),ShaderIdentifierStore::Identifier{serial,std::move(value)}).first->second.value.get();
    }catch(const std::bad_alloc &){object->device->error(E_OUTOFMEMORY);return nullptr;}
}

UINT APIENTRY getShaderStackSize(D3D12DDI_HSTATEOBJECT_0054 state,LPCWSTR name)
{
    auto *object=static_cast<StateObject *>(state.pDrvPrivate);if(!object||!object->identity)return UINT_MAX;
    try{
        std::string key;if(!exportName(name,key)||key.empty())return UINT_MAX;
        DeviceReply reply{};
        const auto status=object->device->transport.queryStateObject(object->identity,key.data(),UINT(key.size()),StateObjectQuery::ShaderStackSize,reply);
        if(FAILED(status)){object->device->error(status);return UINT_MAX;}
        return UINT(reply.values[0]);
    }catch(const std::bad_alloc &){object->device->error(E_OUTOFMEMORY);return UINT_MAX;}
}

UINT APIENTRY getPipelineStackSize(D3D12DDI_HSTATEOBJECT_0054){return 0;}
void APIENTRY setPipelineStackSize(D3D12DDI_HSTATEOBJECT_0054,UINT){}

D3D12DDI_PROGRAM_IDENTIFIER_0108 APIENTRY getProgramIdentifier(D3D12DDI_HSTATEOBJECT_0054 state,LPCWSTR name)
{
    D3D12DDI_PROGRAM_IDENTIFIER_0108 result{};
    auto *object=static_cast<StateObject *>(state.pDrvPrivate);if(!object)return result;
    try{
        std::string key;if(!exportName(name,key)||key.empty())return result;
        if(!object->genericPrograms.empty()){
            const auto found=object->genericPrograms.find(key);
            if(found==object->genericPrograms.end())return result;
            const WorkGraphProgramIdentifierWire identifier{found->second->identity,0,object->device->transport.device(),genericProgramTag};
            static_assert(sizeof(result)==sizeof(identifier));std::memcpy(&result,&identifier,sizeof(result));return result;
        }
        DeviceReply reply{};
        const auto status=object->device->transport.queryStateObject(object->identity,key.data(),UINT(key.size()),
            StateObjectQuery::ProgramIdentifier,reply);
        if(FAILED(status)){object->device->error(status);return result;}
        static_assert(sizeof(result)==sizeof(WorkGraphProgramIdentifierWire));
        std::memcpy(&result,reply.values,sizeof(result));
    }catch(const std::bad_alloc &){object->device->error(E_OUTOFMEMORY);}
    return result;
}
void APIENTRY getWorkGraphMemoryRequirements(D3D12DDI_HSTATEOBJECT_0054 state,LPCWSTR name,
    D3D12DDI_WORK_GRAPH_MEMORY_REQUIREMENTS_0108 *result)
{
    if(!result)return;
    *result={};
    auto *object=static_cast<StateObject *>(state.pDrvPrivate);if(!object||!object->identity)return;
    try{
        std::string key;if(!exportName(name,key)||key.empty())return;
        DeviceReply reply{};
        const auto status=object->device->transport.queryStateObject(object->identity,key.data(),UINT(key.size()),
            StateObjectQuery::WorkGraphMemory,reply);
        if(FAILED(status)){object->device->error(status);return;}
        WorkGraphMemoryRequirementsWire requirements{};
        std::memcpy(&requirements,reply.values,sizeof(requirements));
        *result={requirements.minimum,requirements.maximum,requirements.granularity};
    }catch(const std::bad_alloc &){object->device->error(E_OUTOFMEMORY);}
}
void APIENTRY setWorkGraphProgram(D3D12DDI_HCOMMANDLIST h,const D3D12DDI_SET_PROGRAM_DESC_0108 *description)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);if(!list)return;
    if(description&&description->Type==D3D12DDI_PROGRAM_TYPE_GENERIC_PIPELINE_0108){
        WorkGraphProgramIdentifierWire identifier{};
        std::memcpy(&identifier,&description->GenericPipeline.ProgramIdentifier,sizeof(identifier));
        if(identifier.device!=list->device->transport.device()||identifier.tag!=genericProgramTag||identifier.index){
            list->error(E_INVALIDARG);return;
        }
        std::shared_ptr<Pipeline> pipeline;
        {
            std::lock_guard<std::mutex> lock(list->device->shaderIdentifierMutex);
            const auto found=list->device->genericPrograms.find(identifier.object);
            if(found!=list->device->genericPrograms.end())pipeline=found->second.lock();
        }
        if(!pipeline){list->error(E_INVALIDARG);return;}
        setPipeline(h,{pipeline.get()});return;
    }
    if(!description||description->Type!=D3D12DDI_PROGRAM_TYPE_WORK_GRAPH_0108){
        list->error(E_NOTIMPL);return;
    }
    const auto &source=description->WorkGraph;
    WorkGraphProgramIdentifierWire identifier{};
    std::memcpy(&identifier,&source.ProgramIdentifier,sizeof(identifier));
    if(identifier.device!=list->device->transport.device()||identifier.tag!=workGraphProgramTag||
        (source.Flags&~D3D12DDI_SET_WORK_GRAPH_FLAG_INITIALIZE_0108)){
        list->error(E_INVALIDARG);return;
    }
    std::shared_ptr<const WorkGraphProgramDescription> program;
    {
        std::lock_guard<std::mutex> lock(list->device->shaderIdentifierMutex);
        const auto found=list->device->workGraphPrograms.find({identifier.object,identifier.index});
        if(found!=list->device->workGraphPrograms.end())program=found->second.lock();
    }
    if(!program){list->error(E_INVALIDARG);return;}
    list->record([&](CommandStream &stream){
        auto &command=stream.reserveCommand<WorkGraphSetProgramCommand>(CommandOpcode::SetWorkGraphProgram);
        command.identifier=identifier;command.flags=source.Flags;
        command.backingAddress=source.BackingMemory.StartAddress;
        command.backingBytes=source.BackingMemory.SizeInBytes;
        command.localAddress=source.NodeLocalRootArgumentsTable.StartAddress;
        command.localBytes=source.NodeLocalRootArgumentsTable.SizeInBytes;
        command.localStride=source.NodeLocalRootArgumentsTable.StrideInBytes;
        list->graphProgram=std::move(program);
    });
}

void APIENTRY dispatchGraph(D3D12DDI_HCOMMANDLIST h,const D3D12DDI_DISPATCH_GRAPH_DESC_0108 *description)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);if(!list)return;
    if(!description||!list->graphProgram||UINT(description->Mode)>3u){list->error(E_INVALIDARG);return;}
    list->record([&](CommandStream &stream){
        const auto mode=UINT(description->Mode);
        if(mode==1||mode==3){
            auto &command=stream.reserveCommand<WorkGraphDispatchCommand>(CommandOpcode::DispatchGraph);
            command.mode=mode;command.gpuAddress=mode==1?description->NodeGPUInput:description->MultiNodeGPUInput;
            return;
        }
        const auto count=mode==0?1u:description->MultiNodeCPUInput.NumNodeInputs;
        const auto *source=mode==0?&description->NodeCPUInput:description->MultiNodeCPUInput.pNodeInputs;
        const auto sourceStride=mode==0?sizeof(D3D12DDI_NODE_CPU_INPUT_0108):description->MultiNodeCPUInput.NodeInputStrideInBytes;
        if(count&&(!source||sourceStride>SIZE_MAX||(sourceStride&&sourceStride<sizeof(*source))||
            (sourceStride&&count-1>(SIZE_MAX-sizeof(*source))/sourceStride)))throw std::length_error("graph input array");
        std::vector<WorkGraphCpuInputWire> inputs;
        inputs.reserve(count);
        std::size_t extent=sizeof(WorkGraphDispatchCommand);
        if(count>(SIZE_MAX-extent)/sizeof(WorkGraphCpuInputWire))throw std::length_error("graph inputs");
        extent+=count*sizeof(WorkGraphCpuInputWire);
        for(UINT i=0;i<count;++i){
            D3D12DDI_NODE_CPU_INPUT_0108 entry{};
            std::memcpy(&entry,reinterpret_cast<const std::byte *>(source)+i*sourceStride,sizeof(entry));
            if(entry.EntrypointIndex>=list->graphProgram->entryRecordBytes.size())throw std::length_error("graph entry");
            const auto size=list->graphProgram->entryRecordBytes[entry.EntrypointIndex];
            const auto stride=entry.RecordStrideInBytes;
            const auto stored=entry.NumRecords?(stride?entry.NumRecords:1u):0u;
            if((stored&&size&&!entry.pRecords)||(stride&&stride<size)||
                (stride&&stored&&stored-1>(SIZE_MAX-size)/stride)||
                (size&&stored>(SIZE_MAX-extent-7)/size))throw std::length_error("graph records");
            const auto bytes=std::uint64_t(size)*stored;
            inputs.push_back({entry.EntrypointIndex,entry.NumRecords,stride?size:0,bytes});
            extent+=static_cast<std::size_t>((bytes+7)&~UINT64_C(7));
        }
        auto &command=stream.reserveCommand<WorkGraphDispatchCommand>(CommandOpcode::DispatchGraph,extent);
        command.mode=mode;command.inputCount=count;
        auto *target=reinterpret_cast<std::byte *>(&command+1);
        if(count)std::memcpy(target,inputs.data(),inputs.size()*sizeof(WorkGraphCpuInputWire));
        target+=inputs.size()*sizeof(WorkGraphCpuInputWire);
        for(UINT i=0;i<count;++i){
            D3D12DDI_NODE_CPU_INPUT_0108 entry{};
            std::memcpy(&entry,reinterpret_cast<const std::byte *>(source)+i*sourceStride,sizeof(entry));
            const auto &layout=inputs[i];
            const auto size=list->graphProgram->entryRecordBytes[layout.entryIndex];
            if(layout.bytes){
                if(!layout.stride||entry.RecordStrideInBytes==size)
                    std::memcpy(target,entry.pRecords,static_cast<std::size_t>(layout.bytes));
                else for(UINT j=0;j<entry.NumRecords;++j)
                    std::memcpy(target+std::size_t(j)*size,
                        static_cast<const std::byte *>(entry.pRecords)+j*entry.RecordStrideInBytes,size);
            }
            target+=static_cast<std::size_t>((layout.bytes+7)&~UINT64_C(7));
        }
    });
}

void APIENTRY setPipelineState1(D3D12DDI_HCOMMANDLIST h,D3D12DDI_HSTATEOBJECT_0054 state)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);
    if(!list)return;
    const auto *object=static_cast<const StateObject *>(state.pDrvPrivate);
    if(!object||object->device!=list->device||object->type!=D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE){
        list->error(E_INVALIDARG);return;
    }
    list->record([&](CommandStream &stream){stream.SetPipelineState1(object->identity);});
}

void APIENTRY dispatchRays(D3D12DDI_HCOMMANDLIST h,const D3D12DDIARG_DISPATCH_RAYS_0054 *d)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);if(!list)return;
    if(!d){list->error(E_INVALIDARG);return;}
    if(!d->Width||!d->Height||!d->Depth)return;
    RaytracingDispatchCommand command{};
    command.rayGeneration=d->RayGenerationShaderRecord.StartAddress;
    command.rayGenerationBytes=d->RayGenerationShaderRecord.SizeInBytes;
    const auto table=[](const D3D12DDI_GPU_VIRTUAL_ADDRESS_RANGE_AND_STRIDE &x){
        return RaytracingShaderTableWire{x.StartAddress,x.SizeInBytes,x.StrideInBytes};
    };
    command.miss=table(d->MissShaderTable);command.hit=table(d->HitGroupTable);command.callable=table(d->CallableShaderTable);
    command.width=d->Width;command.height=d->Height;command.depth=d->Depth;
    list->record([&](CommandStream &stream){stream.DispatchRays(command);});
}

}
