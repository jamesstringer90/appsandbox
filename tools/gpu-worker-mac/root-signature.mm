#include "root-signature.h"
#include "sampler-resources.h"

#define BOOL ASBWindowsBOOL
#define D3D12_IGNORE_SDK_LAYERS
#include <unknwn.h>
#include <d3d12.h>
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL

#include <algorithm>
#include <cstring>
#include <limits>

namespace asb {

NativeRootSignature::~NativeRootSignature()
{
    if (compilerRoot)
        IRRootSignatureDestroy(compilerRoot);
    [staticSamplers release];
    [atomic64Lock release];
    for (auto sampler : samplerStates)
        [sampler release];
}

static std::shared_ptr<NativeRootSignature> createRootSignatureImpl(const MetalDevice &device,
    const void *data, std::size_t bytes, std::uint32_t &converterError,std::uint32_t internalParameters,bool allowPointReduction=false)
{
    converterError = 0;
    static_assert(sizeof(D3D12_STATIC_SAMPLER_DESC) == staticSamplerWireBytes);
    if (!data || bytes < sizeof(RootSignatureHeader))
        return nullptr;
    RootSignatureHeader header{};
    std::memcpy(&header, data, sizeof(header));
    std::size_t samplerOffset=0,flagsOffset=0;
    const bool local=(header.flags&D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)!=0;
    if (!rootSamplerOffsets(header,bytes,samplerOffset,flagsOffset)||header.parameterCount > (local?64u:128u)+internalParameters ||
        (local&&header.flags!=D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE))
        return nullptr;
    const auto *cursor = static_cast<const std::byte *>(data) + sizeof(header);
    std::vector<RootParameterWire> parameters(header.parameterCount);
    std::vector<RootRangeWire> ranges(header.rangeCount);
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(header.samplerCount);
    if (!parameters.empty()) {
        std::memcpy(parameters.data(), cursor, parameters.size() * sizeof(RootParameterWire));
        cursor += parameters.size() * sizeof(RootParameterWire);
    }
    if (!ranges.empty()) {
        std::memcpy(ranges.data(), cursor, ranges.size() * sizeof(RootRangeWire));
        cursor += ranges.size() * sizeof(RootRangeWire);
    }
    std::vector<std::uint32_t> samplerFlags(header.samplerCount);
    if (!samplers.empty())
        std::memcpy(samplers.data(),static_cast<const std::byte *>(data)+samplerOffset,samplers.size()*sizeof(D3D12_STATIC_SAMPLER_DESC));
    if(flagsOffset)std::memcpy(samplerFlags.data(),static_cast<const std::byte *>(data)+flagsOffset,
        samplerFlags.size()*sizeof(std::uint32_t));
    for(auto flags:samplerFlags)if(flags&~(SamplerUintBorder|SamplerNonNormalized))return nullptr;

    std::vector<IRDescriptorRange1> nativeRanges;
    nativeRanges.reserve(ranges.size());
    for (const auto &range : ranges) {
        if (range.type > D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER || !range.count)
            return nullptr;
        nativeRanges.push_back({static_cast<IRDescriptorRangeType>(range.type), range.count,
            range.shaderRegister, range.registerSpace, static_cast<IRDescriptorRangeFlags>(range.flags), range.offset});
    }
    auto result = std::make_shared<NativeRootSignature>();
    std::vector<IRRootParameter1> nativeParameters(parameters.size());
    std::uint32_t cursorOffset = 0, dwords = 0;
    for (std::size_t i = 0; i < parameters.size(); ++i) {
        const auto &source = parameters[i];
        auto &target = nativeParameters[i];
        if (source.type > D3D12_ROOT_PARAMETER_TYPE_UAV || (local&&source.visibility!=D3D12_SHADER_VISIBILITY_ALL))
            return nullptr;
        target.ParameterType = static_cast<IRRootParameterType>(source.type);
        target.ShaderVisibility = static_cast<IRShaderVisibility>(source.visibility);
        std::uint32_t size = 8;
        if (source.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            if (source.constants > (local?1016u:128u) || !source.constants)
                return nullptr;
            size = source.constants * 4;
            dwords += source.constants;
            target.Constants = {source.shaderRegister, source.registerSpace, source.constants};
        } else {
            // The converter's explicit top-level layout aligns addresses
            // to 8 bytes, constants to 4 (installed Apple UserManual.md).
            cursorOffset = (cursorOffset + 7) & ~7u;
            if (source.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                if (!source.rangeCount || source.firstRange > ranges.size() ||
                    source.rangeCount > ranges.size() - source.firstRange)
                    return nullptr;
                bool samplersOnly = ranges[source.firstRange].type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                for (std::size_t r = source.firstRange; r < source.firstRange + source.rangeCount; ++r)
                    if ((ranges[r].type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) != samplersOnly)
                        return nullptr;
                target.DescriptorTable = {source.rangeCount, nativeRanges.data() + source.firstRange};
                ++dwords;
            } else {
                target.Descriptor = {source.shaderRegister, source.registerSpace,
                    static_cast<IRRootDescriptorFlags>(source.flags)};
                dwords += 2;
            }
        }
        if (local ? cursorOffset+size>4064u : dwords > 128u+2u*internalParameters)
            return nullptr;
        result->arguments.push_back({source.type, cursorOffset, size,source.firstRange,source.rangeCount,source.visibility});
        cursorOffset += size;
    }
    std::vector<IRStaticSamplerDescriptor> nativeSamplers;
    nativeSamplers.reserve(samplers.size());
    for (const auto &s : samplers) {
        const auto border=s.BorderColor;
        if(border>D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT)return nullptr;
        const auto compilerBorder=border==D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK_UINT?D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK:
            border==D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT?D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE:border;
        const auto filter=static_cast<std::uint32_t>(s.Filter);
        if(pointMipReductionFilter(filter)&&(!allowPointReduction||local))return nullptr;
        const auto compilerFilter=pointMipAnisotropicFilter(filter)?filter|1u:filter;
        nativeSamplers.push_back({static_cast<IRFilter>(compilerFilter),
            static_cast<IRTextureAddressMode>(s.AddressU), static_cast<IRTextureAddressMode>(s.AddressV),
            static_cast<IRTextureAddressMode>(s.AddressW), s.MipLODBias, s.MaxAnisotropy,
            static_cast<IRComparisonFunction>(s.ComparisonFunc), static_cast<IRStaticBorderColor>(compilerBorder),
            s.MinLOD, s.MaxLOD, s.ShaderRegister, s.RegisterSpace, static_cast<IRShaderVisibility>(s.ShaderVisibility)});
    }
    IRVersionedRootSignatureDescriptor descriptor{};
    result->flags=header.flags;
    result->ranges=std::move(ranges);
    descriptor.version = IRRootSignatureVersion_1_1;
    descriptor.desc_1_1 = {header.parameterCount, nativeParameters.data(), header.samplerCount,
        nativeSamplers.data(), static_cast<IRRootSignatureFlags>(header.flags)};
    IRError *error = nullptr;
    result->compilerRoot = IRRootSignatureCreateFromDescriptor(&descriptor, &error);
    if (error) {
        converterError = IRErrorGetCode(error);
        IRErrorDestroy(error);
    }
    if (!result->compilerRoot)
        return nullptr;

    if (!samplers.empty()) {
        result->staticSamplers = device.newBuffer(samplers.size() * 24,
            MTLResourceStorageModeShared,result->memory);
        if (!result->staticSamplers)
            return nullptr;
        result->samplerStates.reserve(samplers.size());
        auto *storage = static_cast<std::byte *>(result->staticSamplers.contents);
        for (std::size_t i = 0; i < samplers.size(); ++i) {
            auto projected=samplers[i];
            if(pointMipReductionFilter(projected.Filter)){
                if(samplerFlags[i])return nullptr;
                projected.Filter=static_cast<D3D12_FILTER>(std::uint32_t(projected.Filter)|1u);
            }
            auto native = newStaticSampler(device.native(), projected,samplerFlags[i]);
            if (!native)
                return nullptr;
            result->samplerStates.push_back(native);
            std::uint64_t record[3]{};
            staticSamplerRecord(native, samplers[i], record);
            std::memcpy(storage + i * sizeof(record), record, sizeof(record));
        }
        if(!local){
            result->staticSamplerOffset = (cursorOffset + 7) & ~7u;
            cursorOffset = result->staticSamplerOffset + 8;
        }
    }
    result->argumentBytes = local?0u:std::max(8u, (cursorOffset + 7) & ~7u);
    result->recordArgumentBytes=local?cursorOffset:0u;
    result->publicArgumentCount=header.parameterCount-internalParameters;
    result->publicArgumentBytes=result->argumentBytes;
    result->publicStaticSamplerOffset=result->staticSamplerOffset;
    const auto *key=static_cast<const std::byte *>(data);
    result->cacheKey.assign(key,key+bytes);
    return result;
}

std::shared_ptr<NativeRootSignature> createRootCompanion(const MetalDevice &device,const NativeRootSignature &base,
    const RootParameterWire &parameter,std::uint32_t clearFlags)
{
    if(base.isLocal()||base.cacheKey.size()<sizeof(RootSignatureHeader)||base.publicArgumentCount>base.arguments.size())return nullptr;
    RootSignatureHeader header{};std::memcpy(&header,base.cacheKey.data(),sizeof(header));
    if(header.parameterCount!=base.arguments.size()||header.parameterCount==UINT32_MAX)return nullptr;
    const auto params=std::size_t(header.parameterCount)*sizeof(RootParameterWire);
    if(params>base.cacheKey.size()-sizeof(header))return nullptr;
    ++header.parameterCount;header.flags&=~clearFlags;
    try{
        const auto *data=base.cacheKey.data();const auto bytes=base.cacheKey.size();
        std::vector<std::byte> wire(bytes+sizeof(parameter));
        std::memcpy(wire.data(),&header,sizeof(header));
        std::memcpy(wire.data()+sizeof(header),data+sizeof(header),params);
        std::memcpy(wire.data()+sizeof(header)+params,&parameter,sizeof(parameter));
        std::memcpy(wire.data()+sizeof(header)+params+sizeof(parameter),data+sizeof(header)+params,bytes-sizeof(header)-params);
        std::uint32_t error=0;
        auto result=createRootSignatureImpl(device,wire.data(),wire.size(),error,
            header.parameterCount-base.publicArgumentCount,(base.descriptorMetadata&DescriptorMetadataPointMipReduction)!=0);
        if(result&&base.atomic64Lock){
            result->atomic64Lock=[base.atomic64Lock retain];result->atomic64LockOffset=base.atomic64LockOffset;
        }
        if(result&&(base.vertexFetch.original||(parameter.registerSpace==vertexFetchSpaces[0]&&parameter.visibility==D3D12_SHADER_VISIBILITY_VERTEX))){
            result->vertexFetch=base.vertexFetch;
            result->publicArgumentBytes=base.publicArgumentBytes;
            result->publicStaticSamplerOffset=base.publicStaticSamplerOffset;
            result->descriptorMetadata=base.descriptorMetadata;
            result->metadataArguments=base.metadataArguments;
            result->viewRoutingOffset=base.viewRoutingOffset;
            result->streamOutputInstanceOffset=base.streamOutputInstanceOffset;
            result->borderFlagOffset=base.borderFlagOffset;
        }else if(result&&(base.descriptorMetadata&DescriptorMetadataSparse)){
            result->descriptorMetadata|=DescriptorMetadataSparse;
            result->metadataArguments=base.metadataArguments;
        }
        return result;
    }catch(const std::bad_alloc &){return nullptr;}
}

static constexpr std::uint32_t denyFlags=D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS|
    D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS|D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS|
    D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS|D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS|
    D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS|D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS;

static std::shared_ptr<NativeRootSignature> createQueryRoot(const MetalDevice &device,const NativeRootSignature &root)
{
    RootParameterWire tool{};tool.type=D3D12_ROOT_PARAMETER_TYPE_UAV;tool.visibility=D3D12_SHADER_VISIBILITY_ALL;
    tool.registerSpace=UINT32_MAX-1;tool.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
    return createRootCompanion(device,root,tool,denyFlags);
}

std::shared_ptr<NativeRootSignature> createVertexFetchRoot(const MetalDevice &device,
    const std::shared_ptr<NativeRootSignature> &root,const GraphicsPipelineDescription &d)
{
    auto result=root;
    for(std::uint32_t i=0;i<vertexFetchCount(d);++i){
        const auto &element=d.elements[VertexInputElements-1-i];
        RootParameterWire buffer{};buffer.type=D3D12_ROOT_PARAMETER_TYPE_SRV;
        buffer.visibility=D3D12_SHADER_VISIBILITY_VERTEX;buffer.registerSpace=vertexFetchSpaces[i];
        buffer.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
        auto address=createRootCompanion(device,*result,buffer,D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS);
        if(!address)return nullptr;
        RootParameterWire constants{};constants.type=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        constants.visibility=D3D12_SHADER_VISIBILITY_VERTEX;constants.registerSpace=vertexFetchSpaces[i];constants.constants=4;
        result=createRootCompanion(device,*address,constants,0);
        if(!result)return nullptr;
        result->vertexFetch.original=root;
        result->vertexFetch.bindings[i]={element.slot,element.classification,element.stepRate,
            address->arguments.back().offset,result->arguments.back().offset};
        result->vertexFetch.count=i+1;
    }
    if(root->queryRoot)result->queryRoot=createQueryRoot(device,*result);
    return result;
}

static std::shared_ptr<NativeRootSignature> createRootSignatureProjected(const MetalDevice &device,
    const void *data,std::size_t bytes,std::uint32_t &converterError,std::uint32_t descriptorMetadata,std::uint32_t companionCount,bool rayLocal)
{
    auto root=createRootSignatureImpl(device,data,bytes,converterError,0,(descriptorMetadata&DescriptorMetadataPointMipReduction)!=0);
    if(!root)return nullptr;
    const bool local=root->isLocal();
    LocalDescriptorMetadataLayout localLayout;
    if(local){
        if(!rayLocal)return root;
        if(!localDescriptorMetadataLayout(data,bytes,localLayout)||
            companionCount>UINT32_MAX/(localDescriptorMetadataRegisterBase+directViewMetadataRegister+packedBorderCompanionRegisterBase))
            return root;
        descriptorMetadata&=DescriptorMetadataViews|DescriptorMetadataSamplers|DescriptorMetadataBorder|
            DescriptorMetadataFeedback|DescriptorMetadataPackedBorder;
    }
    std::vector<std::byte> metadataWire;
    if(descriptorMetadata){
        RootSignatureHeader original{};std::memcpy(&original,data,sizeof(original));
        const auto params=std::size_t(original.parameterCount)*sizeof(RootParameterWire);
        const auto ranges=std::size_t(original.rangeCount)*sizeof(RootRangeWire);
        std::vector<RootParameterWire> hidden;
        std::vector<RootRangeWire> hiddenRanges;
        std::vector<RootMetadataArgument> mappings;
        std::uint32_t metadataKinds=0;
        std::vector<D3D12_STATIC_SAMPLER_DESC> staticAliases;
        std::vector<std::uint32_t> staticAliasFlags;
        std::size_t originalSamplerOffset=0,originalFlagsOffset=0;
        if(!rootSamplerOffsets(original,bytes,originalSamplerOffset,originalFlagsOffset))return nullptr;
        bool requiresStaticReduction=false;
        if(descriptorMetadata&(DescriptorMetadataPackedStaticBorder|DescriptorMetadataPointMipReduction)){
            const auto *source=static_cast<const std::byte *>(data);
            for(std::uint32_t i=0;i<original.samplerCount;++i){
                D3D12_STATIC_SAMPLER_DESC sampler{};std::uint32_t flags=0;
                std::memcpy(&sampler,source+originalSamplerOffset+std::size_t(i)*sizeof(sampler),sizeof(sampler));
                if(originalFlagsOffset)std::memcpy(&flags,source+originalFlagsOffset+std::size_t(i)*sizeof(flags),sizeof(flags));
                const bool reduction=pointMipReductionFilter(sampler.Filter);
                const bool packed=(descriptorMetadata&DescriptorMetadataPackedStaticBorder)&&
                    staticPackedOpaqueBlack(sampler.Filter,sampler.AddressU,sampler.AddressV,sampler.AddressW,sampler.BorderColor,flags);
                if(!packed&&!reduction)continue;
                if(i>UINT32_MAX/2)return nullptr;
                if(reduction){
                    if(!(descriptorMetadata&DescriptorMetadataPointMipReduction)||flags)return nullptr;
                    requiresStaticReduction=true;
                    metadataKinds|=DescriptorMetadataPointMipReduction;
                    sampler.Filter=static_cast<D3D12_FILTER>((std::uint32_t(sampler.Filter)|1u)&~0x40u);
                    sampler.MipLODBias=0;sampler.MinLOD=0;sampler.MaxLOD=std::numeric_limits<float>::max();sampler.MaxAnisotropy=1;
                }
                sampler.ShaderRegister=i*2;sampler.RegisterSpace=packedStaticSamplerSpace;
                if(packed){
                    metadataKinds|=DescriptorMetadataPackedStaticBorder;
                    sampler.BorderColor=D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
                }
                staticAliases.push_back(sampler);staticAliasFlags.push_back(flags);
                if(packed){
                    ++sampler.ShaderRegister;sampler.BorderColor=D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
                    staticAliases.push_back(sampler);staticAliasFlags.push_back(flags);
                }
            }
        }
        auto appendMetadata=[&](std::uint32_t source,std::uint32_t visibility,std::uint32_t reg,std::uint32_t kind){
            metadataKinds|=kind;
            metadataKinds|=descriptorMetadata&(DescriptorMetadataFeedback|DescriptorMetadataWritableMultisample);
            RootParameterWire tool{};
            tool.type=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;tool.visibility=visibility;
            tool.firstRange=original.rangeCount+static_cast<std::uint32_t>(hiddenRanges.size());
            tool.rangeCount=1;
            RootRangeWire range{};
            range.type=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.count=1;
            range.shaderRegister=reg;range.registerSpace=descriptorMetadataSpace;
            range.flags=D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE|D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
            hiddenRanges.push_back(range);
            mappings.push_back({source,original.parameterCount+static_cast<std::uint32_t>(hidden.size())});
            hidden.push_back(tool);
            if((kind&(DescriptorMetadataViews|DescriptorMetadataFeedback|DescriptorMetadataSparse))&&!(kind&DescriptorMetadataSamplers)&&
                (descriptorMetadata&DescriptorMetadataSparse)){
                static_assert(sparseCompanionRange==D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1);
                tool.firstRange=original.rangeCount+static_cast<std::uint32_t>(hiddenRanges.size());
                range.count=sparseCompanionRange;range.shaderRegister=reg*sparseCompanionRange;range.registerSpace=sparseCompanionSpace;
                hiddenRanges.push_back(range);
                mappings.push_back({source,original.parameterCount+static_cast<std::uint32_t>(hidden.size())});
                hidden.push_back(tool);
                metadataKinds|=DescriptorMetadataSparse;
            }
            if((kind&DescriptorMetadataSamplers)&&(descriptorMetadata&DescriptorMetadataBorder)){
                static_assert(samplerCompanionRange==D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE);
                tool.firstRange=original.rangeCount+static_cast<std::uint32_t>(hiddenRanges.size());
                range.type=D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                range.count=companionCount;
                range.shaderRegister=reg*companionCount;range.registerSpace=samplerCompanionSpace;
                range.flags=D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
                hiddenRanges.push_back(range);
                mappings.push_back({source,original.parameterCount+static_cast<std::uint32_t>(hidden.size())});
                hidden.push_back(tool);
                metadataKinds|=DescriptorMetadataBorder;
                if(descriptorMetadata&DescriptorMetadataPackedBorder){
                    tool.firstRange=original.rangeCount+static_cast<std::uint32_t>(hiddenRanges.size());
                    range.shaderRegister=(reg+packedBorderCompanionRegisterBase)*companionCount;
                    hiddenRanges.push_back(range);
                    mappings.push_back({source,original.parameterCount+static_cast<std::uint32_t>(hidden.size())});
                    hidden.push_back(tool);
                    metadataKinds|=DescriptorMetadataPackedBorder;
                    metadataKinds|=descriptorMetadata&DescriptorMetadataPointMipReduction;
                }
            }
        };
        const bool dynamicReduction=(descriptorMetadata&DescriptorMetadataPointMipReduction)&&
            ((original.flags&D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED)||
                std::any_of(root->ranges.begin(),root->ranges.end(),[](const auto &range){return range.type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;}));
        const bool unclampedViews=(descriptorMetadata&DescriptorMetadataUnclampedViews)&&(requiresStaticReduction||dynamicReduction);
        std::vector<std::uint32_t> aliasSpaces;
        if(unclampedViews&&!unclampedViewBindingSpaces(data,bytes,aliasSpaces))return nullptr;
        for(std::uint32_t i=0;i<root->arguments.size();++i){
            const auto &arg=root->arguments[i];
            if(arg.type==D3D12_ROOT_PARAMETER_TYPE_SRV||arg.type==D3D12_ROOT_PARAMETER_TYPE_UAV){
                if(descriptorMetadata&DescriptorMetadataSparse){
                    RootParameterWire map{};
                    map.type=D3D12_ROOT_PARAMETER_TYPE_SRV;map.visibility=arg.visibility;
                    map.shaderRegister=i;map.registerSpace=sparseRootSpace;map.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
                    mappings.push_back({i,original.parameterCount+static_cast<std::uint32_t>(hidden.size())});
                    hidden.push_back(map);
                    RootParameterWire offset{};
                    offset.type=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;offset.visibility=arg.visibility;
                    offset.shaderRegister=i;offset.registerSpace=sparseRootSpace;offset.constants=2;
                    mappings.push_back({i,original.parameterCount+static_cast<std::uint32_t>(hidden.size())});
                    hidden.push_back(offset);
                    metadataKinds|=DescriptorMetadataSparse;
                }
                continue;
            }
            if(arg.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE||!arg.rangeCount)continue;
            std::uint32_t kind=0;
            for(std::uint32_t j=0;j<arg.rangeCount;++j){
                const auto type=root->ranges[arg.firstRange+j].type;
                if(type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV)kind|=DescriptorMetadataViews;
                if(!local&&type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV)kind|=DescriptorMetadataFeedback|DescriptorMetadataSparse;
                if(type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)kind|=DescriptorMetadataSamplers;
            }
            kind&=descriptorMetadata;
            if(!kind)continue;
            const auto reg=local?localLayout.registers[i]:i;
            if(reg==UINT32_MAX)continue;
            appendMetadata(i,arg.visibility,reg,kind);
            if(unclampedViews&&(kind&DescriptorMetadataViews)){
                RootParameterWire alias{};
                alias.type=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;alias.visibility=arg.visibility;
                alias.firstRange=original.rangeCount+static_cast<std::uint32_t>(hiddenRanges.size());
                std::uint64_t next=0;
                for(std::uint32_t j=0;j<arg.rangeCount;++j){
                    const auto index=arg.firstRange+j;
                    auto range=root->ranges[index];
                    const auto offset=range.offset==D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND?next:range.offset;
                    if(offset>UINT32_MAX)return nullptr;
                    next=range.count==UINT32_MAX?UINT64_MAX:offset+range.count;
                    if(range.type!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV)continue;
                    range.offset=static_cast<std::uint32_t>(offset);range.registerSpace=aliasSpaces[index];
                    range.flags=D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE|D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
                    hiddenRanges.push_back(range);++alias.rangeCount;
                }
                if(alias.rangeCount){
                    mappings.push_back({i,original.parameterCount+static_cast<std::uint32_t>(hidden.size()),true});
                    hidden.push_back(alias);metadataKinds|=DescriptorMetadataUnclampedViews;
                }
            }
        }
        if(descriptorMetadata&(DescriptorMetadataFeedback|DescriptorMetadataSparse)){
            if(original.flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED){
                appendMetadata(directViewMetadataArgument,D3D12_SHADER_VISIBILITY_ALL,directViewMetadataRegister,
                    descriptorMetadata&(DescriptorMetadataFeedback|DescriptorMetadataSparse));
                if(unclampedViews)metadataKinds|=DescriptorMetadataUnclampedViews;
            }
            if((descriptorMetadata&DescriptorMetadataFeedback)&&(original.flags&D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED))
                appendMetadata(directSamplerMetadataArgument,D3D12_SHADER_VISIBILITY_ALL,directSamplerMetadataRegister,
                    DescriptorMetadataFeedback|DescriptorMetadataSamplers);
        }
        if(metadataKinds&(DescriptorMetadataViews|DescriptorMetadataFeedback))
            metadataKinds|=descriptorMetadata&DescriptorMetadataStructuredTriple;
        std::uint32_t atomic64Index=UINT32_MAX;
        bool hasUav=(original.flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)!=0;
        for(const auto &arg:root->arguments){
            hasUav|=arg.type==D3D12_ROOT_PARAMETER_TYPE_UAV;
            if(arg.type==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                for(std::uint32_t i=0;i<arg.rangeCount;++i)hasUav|=root->ranges[arg.firstRange+i].type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        }
        if(hasUav&&(descriptorMetadata&DescriptorMetadataAtomic64)){
            metadataKinds|=DescriptorMetadataAtomic64;
            RootParameterWire lock{};lock.type=D3D12_ROOT_PARAMETER_TYPE_UAV;
            lock.visibility=D3D12_SHADER_VISIBILITY_ALL;lock.registerSpace=atomic64LockSpace;
            lock.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
            atomic64Index=original.parameterCount+static_cast<std::uint32_t>(hidden.size());
            hidden.push_back(lock);
        }
        std::uint32_t viewRoutingIndex=UINT32_MAX;
        if(descriptorMetadata&DescriptorMetadataViewRouting){
            metadataKinds|=DescriptorMetadataViewRouting;
            RootParameterWire routing{};routing.type=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            routing.visibility=D3D12_SHADER_VISIBILITY_ALL;routing.registerSpace=viewRoutingSpace;routing.constants=2;
            viewRoutingIndex=original.parameterCount+static_cast<std::uint32_t>(hidden.size());
            hidden.push_back(routing);
        }
        std::uint32_t streamOutputInstanceIndex=UINT32_MAX;
        if((descriptorMetadata&DescriptorMetadataStreamOutputInstances)&&(original.flags&D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT)){
            metadataKinds|=DescriptorMetadataStreamOutputInstances;
            RootParameterWire instance{};instance.type=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            instance.visibility=D3D12_SHADER_VISIBILITY_VERTEX;instance.registerSpace=streamOutputInstanceSpace;instance.constants=1;
            streamOutputInstanceIndex=original.parameterCount+static_cast<std::uint32_t>(hidden.size());
            hidden.push_back(instance);
        }
        const bool directUnclamped=(metadataKinds&DescriptorMetadataUnclampedViews)&&
            (original.flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED);
        if(!local&&((metadataKinds&(DescriptorMetadataBorder|DescriptorMetadataPackedStaticBorder))||directUnclamped)){
            RootParameterWire flag{};
            flag.type=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            flag.visibility=D3D12_SHADER_VISIBILITY_ALL;
            flag.registerSpace=samplerCompanionSpace;flag.constants=directUnclamped?2u:1u;
            hidden.push_back(flag);
        }
        if(!hidden.empty()||!staticAliases.empty()){
            auto header=original;
            if(metadataKinds&DescriptorMetadataAtomic64)header.flags&=~denyFlags;
            if(metadataKinds&DescriptorMetadataStreamOutputInstances)header.flags&=~D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS;
            if(metadataKinds&DescriptorMetadataViewRouting)header.flags&=~(
                D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS|D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS|D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS|
                D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS|D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS);
            const auto count=static_cast<std::uint32_t>(hidden.size());
            header.parameterCount+=count;header.rangeCount+=static_cast<std::uint32_t>(hiddenRanges.size());
            if(staticAliases.size()>UINT32_MAX-header.samplerCount)return nullptr;
            header.samplerCount+=static_cast<std::uint32_t>(staticAliases.size());
            const auto extra=hidden.size()*sizeof(RootParameterWire);
            const auto extraRanges=hiddenRanges.size()*sizeof(RootRangeWire);
            const auto extraSamplers=staticAliases.size()*sizeof(D3D12_STATIC_SAMPLER_DESC);
            const auto extraFlags=originalFlagsOffset?staticAliasFlags.size()*sizeof(std::uint32_t):0;
            metadataWire.resize(bytes+extra+extraRanges+extraSamplers+extraFlags);
            auto *destination=metadataWire.data();
            const auto *source=static_cast<const std::byte *>(data);
            std::memcpy(destination,&header,sizeof(header));destination+=sizeof(header);
            std::memcpy(destination,source+sizeof(header),params);destination+=params;
            std::memcpy(destination,hidden.data(),extra);destination+=extra;
            std::memcpy(destination,source+sizeof(header)+params,ranges);destination+=ranges;
            std::memcpy(destination,hiddenRanges.data(),extraRanges);destination+=extraRanges;
            const auto originalSamplerBytes=std::size_t(original.samplerCount)*sizeof(D3D12_STATIC_SAMPLER_DESC);
            std::memcpy(destination,source+originalSamplerOffset,originalSamplerBytes);destination+=originalSamplerBytes;
            if(extraSamplers){std::memcpy(destination,staticAliases.data(),extraSamplers);destination+=extraSamplers;}
            if(originalFlagsOffset){
                const auto originalFlagBytes=std::size_t(original.samplerCount)*sizeof(std::uint32_t);
                std::memcpy(destination,source+originalFlagsOffset,originalFlagBytes);destination+=originalFlagBytes;
                if(extraFlags)std::memcpy(destination,staticAliasFlags.data(),extraFlags);
            }
            std::uint32_t error=0;
            auto augmented=createRootSignatureImpl(device,metadataWire.data(),metadataWire.size(),error,count,requiresStaticReduction);
            if(augmented){
                augmented->publicArgumentBytes=root->argumentBytes;
                augmented->publicStaticSamplerOffset=root->staticSamplerOffset;
                augmented->metadataArguments=std::move(mappings);
                augmented->descriptorMetadata=metadataKinds;
                if(atomic64Index!=UINT32_MAX){
                    augmented->atomic64Lock=[device.atomic64Lock() retain];
                    if(!augmented->atomic64Lock)return nullptr;
                    augmented->atomic64LockOffset=augmented->arguments[atomic64Index].offset;
                }
                if(viewRoutingIndex!=UINT32_MAX)augmented->viewRoutingOffset=augmented->arguments[viewRoutingIndex].offset;
                if(streamOutputInstanceIndex!=UINT32_MAX)augmented->streamOutputInstanceOffset=augmented->arguments[streamOutputInstanceIndex].offset;
                if(!local&&((metadataKinds&(DescriptorMetadataBorder|DescriptorMetadataPackedStaticBorder))||directUnclamped))
                    augmented->borderFlagOffset=augmented->arguments.back().offset;
                root=std::move(augmented);
            }else if(local){
                return root;
            }else if(metadataKinds&DescriptorMetadataStreamOutputInstances){
                return createRootSignature(device,data,bytes,converterError,descriptorMetadata&~DescriptorMetadataStreamOutputInstances,companionCount);
            }else if(metadataKinds&DescriptorMetadataAtomic64){
                return createRootSignature(device,data,bytes,converterError,descriptorMetadata&~DescriptorMetadataAtomic64,companionCount);
            }else if(metadataKinds&DescriptorMetadataViewRouting){
                return createRootSignature(device,data,bytes,converterError,descriptorMetadata&~DescriptorMetadataViewRouting,companionCount);
            }else if(metadataKinds&DescriptorMetadataSparse){
                return createRootSignature(device,data,bytes,converterError,descriptorMetadata&~DescriptorMetadataSparse,companionCount);
            }else if(requiresStaticReduction){
                converterError=error;return nullptr;
            }else if(metadataKinds&DescriptorMetadataUnclampedViews){
                return createRootSignature(device,data,bytes,converterError,descriptorMetadata&~DescriptorMetadataUnclampedViews,companionCount);
            }else if(metadataKinds&DescriptorMetadataPackedStaticBorder){
                return createRootSignature(device,data,bytes,converterError,descriptorMetadata&~DescriptorMetadataPackedStaticBorder,companionCount);
            }else if(metadataKinds&DescriptorMetadataPackedBorder){
                return createRootSignature(device,data,bytes,converterError,descriptorMetadata&~(DescriptorMetadataPackedBorder|DescriptorMetadataPointMipReduction),companionCount);
            }else if(metadataKinds&DescriptorMetadataBorder){
                return createRootSignature(device,data,bytes,converterError,descriptorMetadata&~DescriptorMetadataBorder,companionCount);
            }else if((metadataKinds&~DescriptorMetadataStructuredTriple)==(DescriptorMetadataViews|DescriptorMetadataSamplers)){
                return createRootSignature(device,data,bytes,converterError,
                    DescriptorMetadataViews|(descriptorMetadata&DescriptorMetadataStructuredTriple),companionCount);
            }
        }
    }
    // Microsoft PIX uses an additional tool UAV in reserved register
    // space -2. An independent native companion leaves every original
    // parameter, descriptor and static sampler in the application root.
    // Clear deny-stage flags only in the companion; original app shaders
    // cannot gain resource access because their original code is unchanged.
    if(!local)root->queryRoot=createQueryRoot(device,*root);
    return root;
}

std::shared_ptr<NativeRootSignature> createRootSignature(const MetalDevice &device,
    const void *data,std::size_t bytes,std::uint32_t &converterError,std::uint32_t descriptorMetadata,std::uint32_t companionCount)
{
    auto root=createRootSignatureProjected(device,data,bytes,converterError,descriptorMetadata,companionCount,false);
    if(root&&root->isLocal()&&(descriptorMetadata&DescriptorMetadataRayLocal)){
        std::uint32_t error=0;
        auto companion=createRootSignatureProjected(device,data,bytes,error,descriptorMetadata,companionCount,true);
        if(companion&&companion->descriptorMetadata){
            root->descriptorMetadata=companion->descriptorMetadata;
            root->rayMetadataRoot=std::move(companion);
        }
    }
    return root;
}

} // namespace asb
