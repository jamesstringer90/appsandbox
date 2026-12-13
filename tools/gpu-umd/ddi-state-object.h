#pragma once

#include "ddi-recording.h"
#include "../transport/shader-library-metadata.h"
#include <string>

namespace asb::ddi {

struct ShaderIdentifierStore {
    Device *device;
    std::mutex mutex;
    struct Identifier {
        std::uint64_t serial;
        std::shared_ptr<ShaderIdentifierWire> value;
    };
    std::map<std::string,Identifier,std::less<>> identifiers;
    std::vector<std::shared_ptr<ShaderIdentifierStore>> inherited;
    explicit ShaderIdentifierStore(Device *owner):device(owner){}
    ~ShaderIdentifierStore();
};

struct RayLinkLibrary {
    std::vector<std::uint8_t> dxil;
    ShaderLibraryMetadata metadata;
    std::set<std::string,std::less<>> unresolved;
    bool sourceExternal=false;
};

struct RayLinkHitGroup {
    std::string name,intersection,anyHit;
};

struct StateObject {
    Device *device;
    ObjectId identity=0;
    std::uint32_t type=0;
    bool hasWorkGraphNodes=false;
    std::shared_ptr<ShaderIdentifierStore> identifiers;
    std::vector<std::shared_ptr<const WorkGraphProgramDescription>> workGraphs;
    std::vector<std::shared_ptr<const RayLinkLibrary>> rayLibraries;
    std::vector<RayLinkHitGroup> rayHitGroups;
    std::map<std::string,std::shared_ptr<Pipeline>,std::less<>> genericPrograms;
    explicit StateObject(Device *owner):device(owner),identifiers(std::make_shared<ShaderIdentifierStore>(owner)){}
    ~StateObject();
};

SIZE_T APIENTRY stateObjectSize(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *);
HRESULT APIENTRY createStateObject(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *,
    D3D12DDI_HSTATEOBJECT_0054,D3D12DDI_HRTSTATEOBJECT_0054);
void APIENTRY destroyStateObject(D3D12DDI_HDEVICE,D3D12DDI_HSTATEOBJECT_0054);
SIZE_T APIENTRY addToStateObjectSize(D3D12DDI_HDEVICE,const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *);
HRESULT APIENTRY addToStateObject(D3D12DDI_HDEVICE,const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *,
    D3D12DDI_HSTATEOBJECT_0054,D3D12DDI_HRTSTATEOBJECT_0054);
void *APIENTRY getShaderIdentifier(D3D12DDI_HSTATEOBJECT_0054,LPCWSTR);
UINT APIENTRY getShaderStackSize(D3D12DDI_HSTATEOBJECT_0054,LPCWSTR);
UINT APIENTRY getPipelineStackSize(D3D12DDI_HSTATEOBJECT_0054);
void APIENTRY setPipelineStackSize(D3D12DDI_HSTATEOBJECT_0054,UINT);

D3D12DDI_PROGRAM_IDENTIFIER_0108 APIENTRY getProgramIdentifier(D3D12DDI_HSTATEOBJECT_0054,LPCWSTR);
void APIENTRY getWorkGraphMemoryRequirements(D3D12DDI_HSTATEOBJECT_0054,LPCWSTR,D3D12DDI_WORK_GRAPH_MEMORY_REQUIREMENTS_0108 *);
void APIENTRY setWorkGraphProgram(D3D12DDI_HCOMMANDLIST,const D3D12DDI_SET_PROGRAM_DESC_0108 *);
void APIENTRY dispatchGraph(D3D12DDI_HCOMMANDLIST,const D3D12DDI_DISPATCH_GRAPH_DESC_0108 *);

void APIENTRY setPipelineState1(D3D12DDI_HCOMMANDLIST,D3D12DDI_HSTATEOBJECT_0054);
void APIENTRY dispatchRays(D3D12DDI_HCOMMANDLIST,const D3D12DDIARG_DISPATCH_RAYS_0054 *);

}
