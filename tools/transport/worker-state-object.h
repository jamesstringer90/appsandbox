#pragma once

#include "device-protocol.h"
#include "shader-library-metadata.h"
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>

namespace asb {

struct StateShaderIdentifier {
    ShaderIdentifierWire value;
    std::uint64_t identity;
    explicit StateShaderIdentifier(ShaderIdentifierWire wire):value(wire)
    {
        static std::atomic<std::uint64_t> sequence{0};
        identity=++sequence;
    }
};

namespace state_object {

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
};

struct Library : ShaderLibraryMetadata {
    std::vector<std::uint8_t> dxil;
    bool usesAtomic64=false,usesLocalMetadata=false;
};

using Config=std::pair<std::uint32_t,std::uint32_t>;
struct ExportName {std::string name,source;};
inline bool readExports(Reader &reader,std::vector<ExportName> &exports)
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

template<class Table>
auto findObject(const Table &table,std::uint64_t key) -> decltype(table.lookup(key))
{
    return table.lookup(key);
}

template<class Key,class T,class Hash,class Equal,class Allocator>
T findObject(const std::unordered_map<Key,T,Hash,Equal,Allocator> &table,std::uint64_t key)
{
    const auto it=table.find(key);
    return it==table.end()?T{}:it->second;
}

template<class Signature,class Function>
struct WorkerStateObject {
    using Root=std::shared_ptr<Signature>;
    struct Associations {
        std::optional<Root> global,local;
        std::optional<Config> shader,pipeline;
    };
    struct Summary {
        std::string unmangled,mangled;
        std::uint32_t flags=0;
        Associations associations;
    };
    struct RaytracingExport {
        std::uint32_t kind=libraryKind,groupType=0,unresolved=0;
        bool hasSummary=false;
        std::shared_ptr<const Library> library;
        std::string entry;
        Associations associations;
        std::string closestName,anyHitName,intersectionName;
        std::shared_ptr<RaytracingExport> closest,anyHit,intersection;
        std::shared_ptr<Function> shader,intersectionFunction;
        std::shared_ptr<const StateShaderIdentifier> identifier;
        bool dispatchable() const
        {
            return !unresolved&&associations.shader&&
                (kind==groupKind||kind==rayGenerationKind||kind==missKind||kind==callableKind);
        }
    };
    using Export=std::shared_ptr<RaytracingExport>;
    using Exports=std::map<std::string,Export,std::less<>>;
    std::uint32_t type=0,configFlags=0;
    Exports exports;
    std::set<std::string,std::less<>> subobjectExports;
    std::set<std::uint64_t> completeCollections;
    std::optional<Config> pipelineConfig,shaderConfig;

    static bool sameRoot(const Root &a,const Root &b)
    {return a==b||(a&&b&&a->cacheKey==b->cacheKey);}

    template<class T> static bool merge(std::optional<T> &destination,const std::optional<T> &source)
    {
        if(!source)return true;
        if(destination){
            if constexpr(std::is_same_v<T,Root>)return sameRoot(*destination,*source);
            else return *destination==*source;
        }
        destination=source;return true;
    }
    static bool merge(Associations &destination,const Associations &source)
    {return merge(destination.global,source.global)&&merge(destination.local,source.local)&&
        merge(destination.shader,source.shader)&&merge(destination.pipeline,source.pipeline);}

    template<class RootTable>
    static bool applyAssociation(Associations &association,const StateAssociationWire &wire,const RootTable &roots)
    {
        if(wire.reserved)return false;
        switch(wire.type){
        case StateSubobject::GlobalRoot:
        case StateSubobject::LocalRoot:{
            if(wire.first||wire.second)return false;
            Root root;
            if(wire.root){
                const auto &found=findObject(roots,wire.root);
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
    static Export lookup(const Exports &table,std::string_view name)
    {
        auto found=table.find(name);
        if(found!=table.end())return found->second;
        if(!name.empty()&&name.front()=='\1'){
            found=table.find(name.substr(1));
            if(found!=table.end())return found->second;
        }else if(!name.empty()&&name.front()=='?'){
            found=table.find(std::string(1,'\1')+std::string(name));
            if(found!=table.end())return found->second;
        }
        return {};
    }
    static bool bindExport(Exports &table,const std::string &name,const Export &entry)
    {
        if(name.empty())return true;
        const auto [found,inserted]=table.emplace(name,entry);
        return inserted||found->second==entry;
    }
    static bool addLibrary(WorkerStateObject &object,const std::shared_ptr<const Library> &library,const std::vector<ExportName> &names)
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
        auto &table=object.exports;
        if(names.empty()){
            for(const auto &[name,entry]:entries)if(!bindExport(table,name,entry))return false;
            object.subobjectExports.insert(library->subobjects.begin(),library->subobjects.end());
        }else{
            for(const auto &name:names){
                const auto entry=lookup(entries,name.source);
                if(entry){
                    if(!bindExport(table,name.name,std::make_shared<RaytracingExport>(*entry)))return false;
                }else if(name.name==name.source&&nameCounts[name.source]>1){
                    for(const auto &source:library->functions)if(source.unmangled==name.source){
                        const auto overload=entries.find(source.name);
                        if(overload!=entries.end()&&!bindExport(table,source.name,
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
    static bool replaceLinkedLibrary(WorkerStateObject &object,const std::shared_ptr<const Library> &library,const std::vector<ExportName> &names)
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

    static bool importExports(WorkerStateObject &object,const WorkerStateObject &collection,const std::vector<ExportName> &names)
    {
        auto &table=object.exports;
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
            return source&&bindExport(table,name,clone(source));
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

    static bool applySummaries(Exports &table,const std::vector<Summary> &summaries)
    {
        std::map<std::string,std::set<std::string>,std::less<>> names;
        for(const auto &summary:summaries)names[summary.unmangled].insert(summary.mangled);
        for(const auto &summary:summaries){
            const bool overloaded=names[summary.unmangled].size()>1;
            const auto mangled=lookup(table,summary.mangled);
            const auto unmangled=overloaded?Export{}:lookup(table,summary.unmangled);
            if(mangled&&unmangled&&mangled!=unmangled)return false;
            auto entry=mangled?mangled:unmangled;
            if(!entry)return false;
            if(!bindExport(table,summary.mangled,entry)||
                (!overloaded&&!bindExport(table,summary.unmangled,entry))||
                !merge(entry->associations,summary.associations))return false;
            entry->hasSummary=true;entry->unresolved=summary.flags;
        }
        return true;
    }

    template<class RootTable>
    static bool uniqueDefault(const std::vector<StateAssociationWire> &all,StateSubobject kind,Associations &out,const RootTable &roots)
    {
        Associations candidate;bool found=false;
        for(const auto &wire:all)if(wire.type==kind){
            if(!applyAssociation(candidate,wire,roots))return true;
            found=true;
        }
        return !found||merge(out,candidate);
    }

    static bool resolveGroup(const Exports &table,RaytracingExport &entry)
    {
        const auto resolve=[&](const std::string &name,Export &shader,std::uint32_t kind){
            if(name.empty())return !shader;
            if(shader)return shader->kind==kind;
            auto found=lookup(table,name);
            if(!found||found->kind!=kind)return false;
            shader=std::move(found);return true;
        };
        return resolve(entry.closestName,entry.closest,closestHitKind)&&
            resolve(entry.anyHitName,entry.anyHit,anyHitKind)&&
            resolve(entry.intersectionName,entry.intersection,intersectionKind)&&
            (entry.groupType==0?!entry.intersection:bool(entry.intersection));
    }

    std::uint64_t identifier(std::string_view name,ShaderIdentifierWire &value) const
    {
        const auto entry=lookup(exports,name);
        if(!entry||!entry->identifier)return 0;
        value=entry->identifier->value;return entry->identifier->identity;
    }
    std::uint32_t shaderStackSize(std::string_view name) const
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

    template<class RootTable,class ObjectTable,class Atomic64,class GraphDecoder=void>
    std::uint32_t decode(const void *input,std::size_t size,const RootTable &roots,
        const ObjectTable &collections,const WorkerStateObject *parent,Atomic64 atomic64,GraphDecoder *graph=nullptr)
    {
        constexpr bool withGraphs=!std::is_void_v<GraphDecoder>;
        if(!input)return invalidArgument;
        Reader reader{static_cast<const std::uint8_t *>(input),size};
        StateObjectWire header{};
        if(!reader.get(header)||(header.type!=collectionType&&header.type!=pipelineType&&header.type!=executableType)||
            header.count>reader.bytes/sizeof(StateSubobjectWire))return invalidArgument;
        type=header.type;
        const bool collection=header.type==collectionType,executable=header.type==executableType;
        if constexpr(withGraphs){
            if(!graph||!graph->supported(executable))return notImplemented;
        }else if(executable)return notImplemented;
        if(parent&&(collection||parent->type!=header.type||!(parent->configFlags&4u)||
            !importExports(*this,*parent,{})))return invalidArgument;
        if(parent&&!executable)completeCollections=parent->completeCollections;
        std::vector<StateAssociationWire> defaults;
        std::vector<Summary> summaries;
        if constexpr(withGraphs){
            if(parent&&executable)graph->inherit();
        }
        std::uint32_t overallFlags=0;
        for(std::uint32_t i=0;i<header.count;++i){
            StateSubobjectWire sub{};Reader body;
            if(!reader.get(sub)||!reader.slice(sub.bytes,body))return invalidArgument;
            switch(sub.type){
            case StateSubobject::Library:
            case StateSubobject::LinkedLibrary:{
                const bool replacement=sub.type==StateSubobject::LinkedLibrary;
                if(replacement&&(collection||executable))return invalidArgument;
                std::uint32_t length=0;Reader data;std::vector<ExportName> names;
                if(!body.get(length)||!body.slice(length&~(StateLibraryAtomic64|StateLibraryRayLocalMetadata),data)||!readExports(body,names))return invalidArgument;
                auto library=std::make_shared<Library>();
                library->usesAtomic64=(length&StateLibraryAtomic64)!=0;
                library->usesLocalMetadata=(length&StateLibraryRayLocalMetadata)!=0;
                if(library->usesLocalMetadata&&(collection||executable||replacement))return invalidArgument;
                if(library->usesAtomic64&&(executable||!atomic64()))return invalidArgument;
                if(!readShaderLibraryMetadata(data.data,data.bytes,*library))return invalidArgument;
                library->dxil.assign(data.data,data.data+data.bytes);
                if(replacement){
                    if(!replaceLinkedLibrary(*this,library,names))return invalidArgument;
                    break;
                }
                if(!addLibrary(*this,library,names))return invalidArgument;
                if constexpr(withGraphs){
                    if(executable||(collection&&std::any_of(library->functions.begin(),library->functions.end(),[](const auto &function){
                        return function.kind==nodeKind;
                    })))graph->retain(library,names);
                }
                break;
            }
            case StateSubobject::WorkGraph:{
                if constexpr(withGraphs){
                    if(!executable)return notImplemented;
                    if(!graph->read(body))return invalidArgument;
                }else return notImplemented;
                break;
            }
            case StateSubobject::Collection:{
                std::uint64_t id=0;std::vector<ExportName> names;
                if(!body.get(id)||!readExports(body,names))return invalidArgument;
                const auto &found=findObject(collections,id);
                if(!found||found->type!=collectionType)return invalidArgument;
                if(!executable&&!collection&&names.empty()&&parent&&parent->completeCollections.count(id))break;
                if(!importExports(*this,*found,names))return invalidArgument;
                if(!executable&&!collection&&names.empty())completeCollections.insert(id);
                if constexpr(withGraphs){
                    if(executable||collection)graph->importCollection(*found,names);
                }
                break;
            }
            case StateSubobject::HitGroup:{
                auto entry=std::make_shared<RaytracingExport>();entry->kind=groupKind;
                std::string name;
                if(!body.get(entry->groupType)||entry->groupType>1||!body.get(entry->unresolved)||
                    (entry->unresolved&~7u)||!body.name(name)||name.empty()||
                    !body.name(entry->closestName)||!body.name(entry->anyHitName)||!body.name(entry->intersectionName)||
                    !bindExport(exports,name,entry))return invalidArgument;
                break;
            }
            case StateSubobject::ExportSummary:{
                std::uint32_t count=0,flags=0;
                if(!body.get(count)||!body.get(flags)||(flags&~7u)||count>body.bytes/16)return invalidArgument;
                overallFlags|=flags;
                for(std::uint32_t j=0;j<count;++j){
                    Summary summary;std::uint32_t associations=0;
                    if(!body.name(summary.unmangled)||!body.name(summary.mangled)||
                        !body.get(summary.flags)||(summary.flags&~7u)||!body.get(associations)||
                        associations>body.bytes/sizeof(StateAssociationWire))return invalidArgument;
                    for(std::uint32_t k=0;k<associations;++k){
                        StateAssociationWire wire{};
                        if(!body.get(wire)||!applyAssociation(summary.associations,wire,roots))return invalidArgument;
                    }
                    summaries.push_back(std::move(summary));
                }
                break;
            }
            default:{
                StateAssociationWire wire{};Associations validation;
                if(!body.get(wire)||wire.type!=sub.type||!applyAssociation(validation,wire,roots))return invalidArgument;
                if(wire.type==StateSubobject::Config)configFlags|=wire.first;
                defaults.push_back(wire);
                break;
            }
            }
            if(body.bytes)return invalidArgument;
        }
        if(executable){
            if(reader.bytes||(parent&&!(configFlags&4u)))return invalidArgument;
            if constexpr(withGraphs){
                if(!parent&&graph->graphs.empty())return notImplemented;
                graph->defaults=std::move(defaults);
                graph->summaries=std::move(summaries);
                return 0;
            }
            return notImplemented;
        }
        for(const auto &name:subobjectExports)if(exports.count(name))return invalidArgument;
        if(reader.bytes||(collection&&overallFlags&&!(configFlags&1u))||
            (parent&&!(configFlags&4u))||!applySummaries(exports,summaries))return invalidArgument;
        if(!collection&&exports.empty())return 0;
        std::set<RaytracingExport *> visited;
        for(auto &[name,entry]:exports){
            if(!visited.insert(entry.get()).second||entry->kind==libraryKind)continue;
            auto &associated=entry->associations;
            if(!associated.global&&!entry->hasSummary&&!uniqueDefault(defaults,StateSubobject::GlobalRoot,associated,roots))return invalidArgument;
            if(!associated.local&&!entry->hasSummary&&!uniqueDefault(defaults,StateSubobject::LocalRoot,associated,roots))return invalidArgument;
            if(!associated.shader&&!uniqueDefault(defaults,StateSubobject::ShaderConfig,associated,roots))return invalidArgument;
            if(!associated.pipeline&&!uniqueDefault(defaults,StateSubobject::PipelineConfig,associated,roots))return invalidArgument;
            if(!collection&&(!merge(pipelineConfig,associated.pipeline)||!merge(shaderConfig,associated.shader)||
                (entry->kind!=groupKind&&entry->unresolved)))return invalidArgument;
        }
        if(!collection){
            if(!pipelineConfig)return invalidArgument;
            for(auto &[name,entry]:exports){
                if(!entry->associations.pipeline)entry->associations.pipeline=pipelineConfig;
                if(!entry->associations.shader)entry->associations.shader=shaderConfig;
            }
        }
        visited.clear();
        for(auto &[name,entry]:exports){
            if(!visited.insert(entry.get()).second||entry->identifier||entry->kind==libraryKind)continue;
            if(entry->kind==groupKind){
                if(!resolveGroup(exports,*entry)){
                    if(collection&&entry->unresolved)continue;
                    return notImplemented;
                }
                for(const auto &shader:{entry->closest,entry->anyHit,entry->intersection}){
                    if(!shader)continue;
                    if(!merge(entry->associations,shader->associations)||(!collection&&shader->unresolved))
                        return notImplemented;
                }
                if(!collection)entry->unresolved=0;
            }
            if(!collection&&(entry->unresolved||!entry->associations.shader))return notImplemented;
        }
        return 0;
    }
};

}

using state_object::WorkerStateObject;

}
