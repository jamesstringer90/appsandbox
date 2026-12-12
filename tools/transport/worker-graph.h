#pragma once

#include "worker-state-object.h"

namespace asb {

struct WorkGraphOutputDefinition {
    WorkGraphOutputWire wire{};
    std::string name;
    std::vector<std::uint32_t> targets;
};
struct WorkGraphNodeDefinition {
    WorkGraphNodeWire wire{};
    std::string name,shader;
    std::vector<std::uint32_t> inputs,sharedInputs;
    std::vector<WorkGraphOutputDefinition> outputs;
};
struct WorkGraphDefinition {
    WorkGraphWire wire{};
    std::string name;
    std::vector<std::uint32_t> entries;
    std::vector<WorkGraphNodeDefinition> nodes;
};
struct WorkGraphLibraryInput {
    const std::uint8_t *bytecode=nullptr;
    std::size_t bytes=0;
    std::vector<std::pair<std::string,std::string>> exports;
    std::shared_ptr<const std::vector<std::uint8_t>> storage;
};
struct NativeWorkGraphNode {
    std::uint32_t threadgroup[3]{},grid[3]{};
    std::uint32_t ordinal=0,arrayBase=0,gridElements=0,gridOffset=0,gridElementSize=0,recordBytes=0,maxRecords=0;
    bool dynamicGrid=false,recursive=false;
    std::uint32_t recordIndexOffset=UINT32_MAX,trackingCounterOffset=UINT32_MAX;
    std::uint32_t recursionDepth=0;
    std::uint64_t recursionOutput=0;
    struct Output {std::uint32_t maxRecords;std::vector<std::uint32_t> targets;};
    std::vector<Output> outputs;
};

struct NativeWorkGraphQueueLayout {
    static constexpr std::uint32_t indirectCommands=4096;
    struct ScheduledNode {std::uint32_t shader,depth,next=UINT32_MAX;};
    struct Output {std::uint32_t nodeIndex,maxRecords;};
    struct QueueStorage {std::uint64_t minimum,preferred;};
    std::vector<ScheduledNode> scheduled;
    std::vector<std::uint32_t> sharedQueueSource;
    std::vector<std::vector<Output>> shaderOutputs,reservations;
    std::vector<QueueStorage> storage;
};

template<class Signature>
struct WorkerGraphProgram {
    WorkGraphDefinition graph;
    std::vector<std::shared_ptr<Signature>> globalRoots,localRoots;
    WorkGraphMemoryRequirementsWire requirements{};
    std::shared_ptr<const NativeWorkGraphQueueLayout> queueLayout;

    bool configureBacking(const std::vector<NativeWorkGraphNode> &nodes)
    {
        using NodeOutput=NativeWorkGraphQueueLayout::Output;
        const auto originalCount=graph.nodes.size();
        if(!originalCount||originalCount!=nodes.size()||originalCount>UINT32_MAX)return false;
        auto layout=std::make_shared<NativeWorkGraphQueueLayout>();
        auto &scheduled=layout->scheduled;
        scheduled.resize(originalCount,{UINT32_MAX,0});
        for(std::uint32_t i=0;i<originalCount;++i){
            const auto ordinal=nodes[i].ordinal;
            if(ordinal>=originalCount||scheduled[ordinal].shader!=UINT32_MAX)return false;
            scheduled[ordinal]={i,0};
        }
        for(std::uint32_t i=0;i<originalCount;++i){
            const auto &properties=nodes[i];
            if(!properties.recursive)continue;
            if(properties.recursionOutput>=properties.outputs.size()||properties.recursionDepth>UINT32_MAX-scheduled.size())
                return false;
            auto parent=properties.ordinal;
            for(std::uint64_t depth=1;depth<=properties.recursionDepth;++depth){
                const auto ordinal=static_cast<std::uint32_t>(scheduled.size());
                scheduled[parent].next=ordinal;
                scheduled.push_back({i,static_cast<std::uint32_t>(depth)});
                parent=ordinal;
            }
        }
        const auto count=scheduled.size();
        auto &sharedQueueSource=layout->sharedQueueSource;
        sharedQueueSource.resize(count,UINT32_MAX);
        for(std::uint32_t i=0;i<originalCount;++i){
            auto source=graph.nodes[i].wire.sharedInputIndex;
            if(source==UINT32_MAX)continue;
            if(nodes[i].recursive||std::find(graph.entries.begin(),graph.entries.end(),i)!=graph.entries.end())
                return false;
            std::size_t depth=0;
            for(;;){
                if(source>=originalCount||source==i||depth++>=originalCount)return false;
                const auto next=graph.nodes[source].wire.sharedInputIndex;
                if(next==UINT32_MAX)break;
                source=next;
            }
            if(nodes[source].recursive||nodes[source].recordBytes!=nodes[i].recordBytes||
                nodes[source].trackingCounterOffset!=UINT32_MAX||nodes[i].trackingCounterOffset!=UINT32_MAX)
                return false;
            const auto ordinal=nodes[i].ordinal,sourceOrdinal=nodes[source].ordinal;
            sharedQueueSource[ordinal]=sourceOrdinal;
        }
        const auto outputTargets=[&](std::uint32_t state,std::size_t output){
            const auto &instance=scheduled[state];
            const auto &properties=nodes[instance.shader];
            if(properties.recursive&&output==properties.recursionOutput){
                if(instance.next!=UINT32_MAX)return std::vector<std::uint32_t>{instance.next};
                return std::vector<std::uint32_t>{};
            }
            std::vector<std::uint32_t> targets;
            targets.reserve(properties.outputs[output].targets.size());
            for(const auto node:properties.outputs[output].targets)
                targets.push_back(node<originalCount?nodes[node].ordinal:UINT32_MAX);
            return targets;
        };
        layout->shaderOutputs.resize(count);
        layout->reservations.resize(count);
        layout->storage.resize(count);
        std::vector<std::uint64_t> minimumRecords(count,1);
        for(std::uint32_t i=0;i<count;++i){
            const auto &instance=scheduled[i];
            const auto &properties=nodes[instance.shader];
            if(graph.nodes[instance.shader].wire.launch==2)
                minimumRecords[i]=std::max<std::uint64_t>(minimumRecords[i],properties.maxRecords);
            std::uint32_t sharedRecordLimit=0;
            for(const auto &output:properties.outputs)
                sharedRecordLimit=std::max(sharedRecordLimit,output.maxRecords);
            std::map<std::uint32_t,std::uint64_t> reservations;
            for(std::size_t slot=0;slot<properties.outputs.size();++slot){
                auto targets=outputTargets(i,slot);
                if(targets.empty()&&(!properties.recursive||slot!=properties.recursionOutput||instance.next!=UINT32_MAX))
                    return false;
                for(const auto target:targets)
                    if(target>=count||sharedQueueSource[target]!=UINT32_MAX)return false;
                const auto firstTarget=std::min_element(targets.begin(),targets.end(),[&](auto a,auto b){
                    return graph.nodes[scheduled[a].shader].wire.arrayIndex<graph.nodes[scheduled[b].shader].wire.arrayIndex;
                });
                layout->shaderOutputs[i].push_back(firstTarget==targets.end()?NodeOutput{UINT32_MAX,0}
                    :NodeOutput{*firstTarget,properties.outputs[slot].maxRecords});
                std::sort(targets.begin(),targets.end());
                targets.erase(std::unique(targets.begin(),targets.end()),targets.end());
                const auto recordLimit=properties.outputs[slot].maxRecords
                    ?properties.outputs[slot].maxRecords:sharedRecordLimit;
                for(const auto target:targets){
                    auto &records=reservations[target];
                    records+=recordLimit;
                    if(records>UINT32_MAX)return false;
                }
            }
            for(const auto &[target,records]:reservations){
                if(!records)continue;
                layout->reservations[i].push_back({target,static_cast<std::uint32_t>(records)});
                minimumRecords[target]=std::max(minimumRecords[target],records);
            }
        }
        std::uint64_t minimum=0,preferred=0;
        for(std::size_t i=0;i<count;++i){
            const auto source=sharedQueueSource[i];
            if(source!=UINT32_MAX)minimumRecords[source]=std::max(minimumRecords[source],minimumRecords[i]);
        }
        for(std::size_t i=0;i<count;++i){
            if(sharedQueueSource[i]!=UINT32_MAX)continue;
            const auto recordBytes=std::uint64_t(nodes[scheduled[i].shader].recordBytes);
            const auto bytes=(recordBytes+7)&~UINT64_C(7);
            if(!bytes)continue;
            const auto maxBytes=std::min(UINT64_C(1)<<32,recordBytes*UINT32_MAX);
            const auto maxRecords=maxBytes/bytes;
            if(minimumRecords[i]>maxRecords)return false;
            auto &queue=layout->storage[i];
            queue.minimum=bytes*minimumRecords[i];
            queue.preferred=bytes*std::min(maxRecords,minimumRecords[i]*NativeWorkGraphQueueLayout::indirectCommands);
            if(queue.minimum>UINT64_MAX-minimum||queue.preferred>UINT64_MAX-preferred)return false;
            minimum+=queue.minimum;
            preferred+=queue.preferred;
        }
        requirements={minimum,preferred,preferred>minimum?8u:0u,0};
        queueLayout=std::move(layout);
        return true;
    }
};

template<class Program>
struct WorkerGraphState {
    using GraphProgramType=Program;
    std::vector<std::shared_ptr<Program>> workGraphs;
    std::vector<WorkGraphLibraryInput> workGraphLibraries;
    std::size_t workGraphIndex(std::string_view name) const
    {
        for(std::size_t i=0;i<workGraphs.size();++i)if(workGraphs[i]->graph.name==name)return i;
        return SIZE_MAX;
    }
    bool queryGraph(std::string_view name,StateObjectQuery query,std::uint64_t object,
        std::uint64_t device,void *values) const
    {
        const auto index=workGraphIndex(name);
        if(index==SIZE_MAX)return false;
        const auto &program=workGraphs[index];
        if(query==StateObjectQuery::ProgramIdentifier){
            const WorkGraphProgramIdentifierWire identifier=program->graph.nodes.empty()?WorkGraphProgramIdentifierWire{}:
                WorkGraphProgramIdentifierWire{object,index,device,workGraphProgramTag};
            std::memcpy(values,&identifier,sizeof(identifier));
        }else{
            std::memcpy(values,&program->requirements,sizeof(program->requirements));
        }
        return true;
    }
};

namespace state_object {

inline bool readGraphLinks(Reader &reader,std::uint32_t nodeCount,std::vector<std::uint32_t> &links)
{
    std::uint32_t count=0;
    if(!reader.get(count)||count>nodeCount||count>reader.bytes/sizeof(std::uint32_t))return false;
    links.resize(count);
    if(!reader.take(links.data(),links.size()*sizeof(std::uint32_t)))return false;
    return std::all_of(links.begin(),links.end(),[nodeCount](auto index){return index<nodeCount;});
}
inline bool validGraphRecordGrid(const WorkGraphRecordGridWire &grid,std::uint32_t recordBytes)
{
    if(!grid.componentCount)return !grid.byteOffset&&!grid.elementBytes;
    return grid.componentCount<=3&&(grid.elementBytes==2||grid.elementBytes==4)&&
        grid.byteOffset<=recordBytes&&grid.componentCount*grid.elementBytes<=recordBytes-grid.byteOffset;
}
template<class State>
bool readWorkGraph(Reader &reader,WorkGraphDefinition &graph,const State *parent)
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

template<class State>
struct WorkerGraphDecoder {
    State &object;
    const State *parent;
    std::function<bool(bool)> supported;
    std::vector<WorkGraphDefinition> graphs;
    std::vector<StateAssociationWire> defaults;
    std::vector<typename State::Summary> summaries;

    WorkerGraphDecoder(State &target,const State *prior,std::function<bool(bool)> available)
        :object(target),parent(prior),supported(std::move(available)){}
    void inherit()
    {
        object.workGraphLibraries=parent->workGraphLibraries;
        object.workGraphs=parent->workGraphs;
    }
    bool read(Reader &body)
    {
        graphs.emplace_back();
        return readWorkGraph(body,graphs.back(),parent);
    }
    template<class Input>
    void retain(Input &&input)
    {
        auto &stored=object.workGraphLibraries;
        const auto duplicate=std::find_if(stored.begin(),stored.end(),[&](const auto &other){
            return other.storage==input.storage&&other.exports==input.exports;
        });
        if(duplicate==stored.end())stored.push_back(std::forward<Input>(input));
    }
    void retain(const std::shared_ptr<const Library> &library,const std::vector<ExportName> &names)
    {
        WorkGraphLibraryInput input{library->dxil.data(),library->dxil.size(),{},
            std::shared_ptr<const std::vector<std::uint8_t>>(library,&library->dxil)};
        for(const auto &name:names)input.exports.emplace_back(name.name,name.source);
        retain(std::move(input));
    }
    void importCollection(const State &found,const std::vector<ExportName> &names)
    {
        if(names.empty()){
            for(const auto &input:found.workGraphLibraries)retain(input);
        }else{
            std::map<std::shared_ptr<const Library>,std::vector<ExportName>> imported;
            for(const auto &name:names){
                const auto shader=State::lookup(found.exports,name.source);
                if(shader&&shader->kind==nodeKind&&shader->library)
                    imported[shader->library].push_back({name.name,shader->entry});
            }
            for(const auto &[library,entries]:imported)retain(library,entries);
        }
    }

    template<class RootTable,class Compile>
    std::uint32_t compile(const RootTable &roots,Compile compileProgram)
    {
        using Root=typename State::Root;
        auto &exports=object.exports;
        std::vector<typename State::Summary> nodeSummaries;
        for(const auto &summary:summaries){
            const auto unmangled=State::lookup(exports,summary.unmangled),mangled=State::lookup(exports,summary.mangled);
            if((unmangled&&unmangled->kind==nodeKind)||(mangled&&mangled->kind==nodeKind))
                nodeSummaries.push_back(summary);
        }
        if(!State::applySummaries(exports,nodeSummaries))return invalidArgument;
        std::set<typename State::RaytracingExport *> associatedNodes;
        for(const auto &[name,shader]:exports)if(shader->kind==nodeKind&&associatedNodes.insert(shader.get()).second){
            if(!shader->associations.global&&!shader->hasSummary&&
                !State::uniqueDefault(defaults,StateSubobject::GlobalRoot,shader->associations,roots))return invalidArgument;
            if(!shader->associations.local&&!shader->hasSummary&&
                !State::uniqueDefault(defaults,StateSubobject::LocalRoot,shader->associations,roots))return invalidArgument;
        }
        std::set<std::string,std::less<>> names;
        for(auto &definition:graphs){
            auto program=std::make_shared<typename State::GraphProgramType>();
            program->graph=std::move(definition);
            auto &graph=program->graph;
            if(!names.insert(graph.name).second)return invalidArgument;
            const auto previousIndex=object.workGraphIndex(graph.name);
            const bool addition=(graph.wire.flags&1u)!=0;
            if(addition!=(previousIndex!=SIZE_MAX)|| (addition&&!parent))return invalidArgument;
            const auto previous=addition?object.workGraphs[previousIndex]:nullptr;
            std::map<std::pair<std::string,std::uint32_t>,std::size_t> priorNodes;
            if(previous){
                if(graph.wire.version<=previous->graph.wire.version||
                    ((graph.wire.flags^previous->graph.wire.flags)&WorkGraphProjectedRecords))return invalidArgument;
                for(std::size_t i=0;i<previous->graph.nodes.size();++i){
                    const auto &node=previous->graph.nodes[i];
                    priorNodes.emplace(std::make_pair(node.name,node.wire.arrayIndex),i);
                }
            }
            if(graph.nodes.empty()){
                if(previous&&!previous->graph.nodes.empty())return invalidArgument;
                if(previous)object.workGraphs[previousIndex]=std::move(program);
                else object.workGraphs.push_back(std::move(program));
                continue;
            }
            std::set<std::size_t> matchedPrior;
            for(const auto &node:graph.nodes){
                typename State::Associations associated;
                bool hasSummary=false;
                if(const auto shader=State::lookup(exports,node.shader);shader&&shader->kind==nodeKind){
                    associated=shader->associations;hasSummary=shader->hasSummary;
                }
                const auto prior=priorNodes.find({node.name,node.wire.arrayIndex});
                if(prior!=priorNodes.end()){
                    const auto index=prior->second;
                    const auto &old=previous->graph.nodes[index];
                    if(old.shader!=node.shader||old.wire.versionAdded!=node.wire.versionAdded||
                        !State::merge(associated.global,std::optional<Root>{previous->globalRoots[index]})||
                        !State::merge(associated.local,std::optional<Root>{previous->localRoots[index]}))return invalidArgument;
                    matchedPrior.insert(index);
                }else if(previous&&node.wire.versionAdded<=previous->graph.wire.version)return invalidArgument;
                for(const auto &summary:summaries){
                    if(summary.unmangled!=node.shader&&summary.mangled!=node.shader)continue;
                    if(!State::merge(associated,summary.associations))return invalidArgument;
                    hasSummary=true;
                }
                if(!hasSummary&&((!associated.global&&!State::uniqueDefault(defaults,StateSubobject::GlobalRoot,associated,roots))||
                    (!associated.local&&!State::uniqueDefault(defaults,StateSubobject::LocalRoot,associated,roots))))return invalidArgument;
                program->globalRoots.push_back(associated.global?*associated.global:nullptr);
                program->localRoots.push_back(associated.local?*associated.local:nullptr);
            }
            if(matchedPrior.size()!=priorNodes.size())return invalidArgument;
            const auto status=compileProgram(*program);
            if(status)return status;
            if(!program->queueLayout)return invalidArgument;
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
                    if(found==graph.entries.end()||!seen.insert(*found).second)return invalidArgument;
                    ordered.push_back(*found);
                }
                for(auto entry:graph.entries)if(seen.insert(entry).second)ordered.push_back(entry);
                graph.entries=std::move(ordered);
            }
            if(previous)object.workGraphs[previousIndex]=std::move(program);
            else object.workGraphs.push_back(std::move(program));
        }
        return 0;
    }
};

}

using state_object::WorkerGraphDecoder;

}
