#include "ddi-meta-command.h"
#include "gdeflate-shader.h"

#include <algorithm>
#include <cstring>
#include <new>

namespace asb::ddi {
namespace {
constexpr GUID gdeflateId={0x1bddd090,0xc47e,0x459c,{0x8f,0x81,0x42,0xc9,0xf9,0x7a,0x53,0x08}};
struct GDeflateQueryInput {std::uint16_t version,streams;std::uint32_t flags;std::uint64_t format;};
struct GDeflateQueryOutput {std::uint16_t version,streams;std::uint32_t flags;std::uint64_t scratchBytes,reserved;};
struct GDeflateCreation {std::uint64_t version,format,streams,flags;};
struct GDeflateExecution {
    std::uint64_t input,inputBytes,output,outputBytes,control,controlBytes,scratch,scratchBytes,streams,status,statusBytes;
};
struct MetaCommand {Device *device;ObjectId pipeline;std::uint64_t streams;};
static_assert(sizeof(GDeflateQueryInput)==16&&sizeof(GDeflateQueryOutput)==24&&sizeof(GDeflateExecution)==88);

constexpr D3D12DDIARG_META_COMMAND_PARAMETER_DESC creationParameters[]={
    {L"Version",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}},
    {L"Format",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}},
    {L"MaxStreams",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}},
    {L"Flags",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}}
};
constexpr D3D12DDIARG_META_COMMAND_PARAMETER_DESC executionParameters[]={
    {L"InputBuffer",D3D12DDI_META_COMMAND_PARAMETER_TYPE_GPU_VIRTUAL_ADDRESS,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS},
    {L"InputBufferSize",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}},
    {L"OutputBuffer",D3D12DDI_META_COMMAND_PARAMETER_TYPE_GPU_VIRTUAL_ADDRESS,D3D12DDI_META_COMMAND_PARAMETER_FLAG_OUTPUT,D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS},
    {L"OutputBufferSize",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}},
    {L"ControlBuffer",D3D12DDI_META_COMMAND_PARAMETER_TYPE_GPU_VIRTUAL_ADDRESS,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS},
    {L"ControlBufferSize",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}},
    {L"ScratchBuffer",D3D12DDI_META_COMMAND_PARAMETER_TYPE_GPU_VIRTUAL_ADDRESS,D3D12DDI_META_COMMAND_PARAMETER_FLAG_OUTPUT,D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS},
    {L"ScratchBufferSize",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}},
    {L"StreamCount",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}},
    {L"StatusBuffer",D3D12DDI_META_COMMAND_PARAMETER_TYPE_GPU_VIRTUAL_ADDRESS,D3D12DDI_META_COMMAND_PARAMETER_FLAG_OUTPUT,D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS},
    {L"StatusBufferSize",D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64,D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT,{}}
};

HRESULT ensurePipeline(Device &device,ObjectId &pipeline)
{
    std::lock_guard<std::mutex> lock(device.metaCommandMutex);
    if(!device.gdeflatePipeline){
        struct RootWire {RootSignatureHeader header;RootParameterWire parameter;RootRangeWire ranges[2];};
        const RootWire wire{{1,2,0,0},{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,D3D12_SHADER_VISIBILITY_ALL,0,2,0,0,0,0},
            {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,0},
             {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,3,0,0,D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,1}}};
        ObjectId root=0,shader=0;
        auto status=device.transport.createRootSignature(&wire,sizeof(wire),root);
        if(SUCCEEDED(status))status=device.transport.createShader(ShaderStage::Compute,asbGDeflateShader,
            static_cast<UINT>(sizeof(asbGDeflateShader)),shader);
        if(SUCCEEDED(status))status=device.transport.createComputePipeline(shader,root,device.gdeflatePipeline);
        if(shader)device.transport.release(shader);
        if(root)device.transport.release(root);
        if(FAILED(status))return status;
    }
    pipeline=device.gdeflatePipeline;
    return S_OK;
}
}

HRESULT queryMetaCommand(const D3D12DDIARG_GETCAPS &caps,bool supported)
{
    if(!supported||caps.DataSize!=sizeof(D3D12DDICAPS_QUERY_META_COMMAND_CAPS_0061)||!caps.pData)return E_INVALIDARG;
    const auto &query=*static_cast<const D3D12DDICAPS_QUERY_META_COMMAND_CAPS_0061 *>(caps.pData);
    if(!InlineIsEqualGUID(query.CommandId,gdeflateId)||query.QueryInputDataSizeInBytes<sizeof(GDeflateQueryInput)||
        query.QueryOutputDataSizeInBytes<sizeof(GDeflateQueryOutput)||!query.pQueryInputData||!query.pQueryOutputData)return E_INVALIDARG;
    GDeflateQueryInput input{};std::memcpy(&input,query.pQueryInputData,sizeof(input));
    if(input.version!=1||input.format!=1||input.flags||!input.streams)return DXGI_ERROR_UNSUPPORTED;
    const GDeflateQueryOutput output{1,input.streams,0,0,0};
    std::memcpy(query.pQueryOutputData,&output,sizeof(output));
    return S_OK;
}

HRESULT APIENTRY enumerateMetaCommands(D3D12DDI_HDEVICE h,UINT *count,D3D12DDIARG_META_COMMAND_DESC *descs)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if(!device||!count)return E_INVALIDARG;
    if(!device->transport.gdeflateSupported()){*count=0;return S_OK;}
    if(descs){
        if(!*count)return E_INVALIDARG;
        descs[0]={gdeflateId,L"DirectStorage",D3D12DDI_GRAPHICS_STATE_NONE,
            D3D12DDI_GRAPHICS_STATE_COMPUTE_ROOT_SIGNATURE|D3D12DDI_GRAPHICS_STATE_PIPELINE_STATE};
    }
    *count=1;return S_OK;
}

HRESULT APIENTRY enumerateMetaCommandParameters(D3D12DDI_HDEVICE h,GUID id,D3D12DDI_META_COMMAND_PARAMETER_STAGE stage,
    UINT *count,D3D12DDIARG_META_COMMAND_PARAMETER_DESC *descs)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if(!device||!count||!device->transport.gdeflateSupported()||!InlineIsEqualGUID(id,gdeflateId))return E_INVALIDARG;
    const D3D12DDIARG_META_COMMAND_PARAMETER_DESC *parameters=nullptr;
    UINT size=0;
    switch(stage){
    case D3D12DDI_META_COMMAND_PARAMETER_STAGE_CREATION:parameters=creationParameters;size=static_cast<UINT>(std::size(creationParameters));break;
    case D3D12DDI_META_COMMAND_PARAMETER_STAGE_INITIALIZATION:break;
    case D3D12DDI_META_COMMAND_PARAMETER_STAGE_EXECUTION:parameters=executionParameters;size=static_cast<UINT>(std::size(executionParameters));break;
    default:return E_INVALIDARG;
    }
    if(descs&&size){
        if(*count<size)return E_INVALIDARG;
        std::copy_n(parameters,size,descs);
    }
    *count=size;return S_OK;
}

SIZE_T APIENTRY metaCommandSize(D3D12DDI_HDEVICE h,GUID id,UINT,const void *,SIZE_T)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    return device&&device->transport.gdeflateSupported()&&InlineIsEqualGUID(id,gdeflateId)?sizeof(MetaCommand):0;
}

HRESULT APIENTRY createMetaCommand(D3D12DDI_HDEVICE h,GUID id,UINT node,const void *params,SIZE_T size,
    D3D12DDI_HMETACOMMAND_0052 handle,D3D12DDI_HRTMETACOMMAND_0052)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if(!device||!handle.pDrvPrivate||!params||size<sizeof(GDeflateCreation)||node>1)return E_INVALIDARG;
    if(!device->transport.gdeflateSupported()||!InlineIsEqualGUID(id,gdeflateId))return DXGI_ERROR_UNSUPPORTED;
    GDeflateCreation create{};std::memcpy(&create,params,sizeof(create));
    if(create.version!=1||create.format!=1||create.flags)return DXGI_ERROR_UNSUPPORTED;
    if(create.streams>UINT16_MAX)return E_INVALIDARG;
    ObjectId pipeline=0;
    const auto status=ensurePipeline(*device,pipeline);
    if(FAILED(status))return status;
    new(handle.pDrvPrivate) MetaCommand{device,pipeline,create.streams?create.streams:UINT16_MAX};
    return S_OK;
}

void APIENTRY destroyMetaCommand(D3D12DDI_HDEVICE,D3D12DDI_HMETACOMMAND_0052 handle)
{
    if(auto *command=static_cast<MetaCommand *>(handle.pDrvPrivate))command->~MetaCommand();
}

void APIENTRY metaCommandRequiredInfo(D3D12DDI_HMETACOMMAND_0052,D3D12DDI_META_COMMAND_PARAMETER_STAGE,
    UINT,D3D12DDIARG_META_COMMAND_REQUIRED_PARAMETER_INFO *info)
{
    if(info)*info={};
}

void APIENTRY initializeMetaCommand(D3D12DDI_HCOMMANDLIST h,D3D12DDI_HMETACOMMAND_0052 meta,const void *,SIZE_T size)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);
    const auto *command=static_cast<const MetaCommand *>(meta.pDrvPrivate);
    if(list&&(!command||command->device!=list->device||size))list->error(E_INVALIDARG);
}

void APIENTRY executeMetaCommand(D3D12DDI_HCOMMANDLIST h,D3D12DDI_HMETACOMMAND_0052 meta,const void *params,SIZE_T size)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);
    if(!list)return;
    const auto *command=static_cast<const MetaCommand *>(meta.pDrvPrivate);
    if(!command||command->device!=list->device||!params||size<sizeof(GDeflateExecution)){
        list->error(E_INVALIDARG);return;
    }
    GDeflateExecution e{};std::memcpy(&e,params,sizeof(e));
    if(e.status||e.statusBytes){list->error(E_NOTIMPL);return;}
    if(!e.streams)return;
    if(e.streams>command->streams||!e.input||!e.inputBytes||!e.output||!e.outputBytes||
        !e.control||e.controlBytes<gdeflateControlBytes(e.streams)){
        list->error(E_INVALIDARG);return;
    }
    const GDeflateCommand wire{0,command->pipeline,e.input,e.inputBytes,e.output,e.outputBytes,e.control,e.controlBytes,e.streams};
    list->record([&](CommandStream &stream){stream.GDeflate(wire);});
}
}
