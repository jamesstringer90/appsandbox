#if defined(_WIN32)
#include "shader-ingress.h"
#include "ddi11-graphics.h"
#include "ddi11-video.h"
#include <algorithm>
#include <cstring>
#include <iterator>

namespace asb::ddi11 {
namespace {

constexpr UINT constantSlots = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
constexpr UINT interfaceSlots = D3D11_SHADER_MAX_INTERFACES;
constexpr UINT interfaceBytes = interfaceSlots * 8 * sizeof(UINT);
constexpr UINT resourceSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
constexpr UINT samplerSlots = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
constexpr UINT unorderedSlots = D3D11_1_UAV_SLOT_COUNT;
constexpr std::array<ShaderStage, 5> graphicsStages{
    ShaderStage::Vertex, ShaderStage::Fragment, ShaderStage::Geometry, ShaderStage::Hull, ShaderStage::Domain};
constexpr UINT visibility[]{D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL,
    D3D12_SHADER_VISIBILITY_ALL, D3D12_SHADER_VISIBILITY_GEOMETRY,
    D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN};
constexpr UINT stageIndex(ShaderStage stage) { return static_cast<UINT>(stage); }
constexpr UINT uavSlots(ShaderStage stage)
{
    return stage == ShaderStage::Fragment || stage == ShaderStage::Compute ? unorderedSlots : 0;
}

Device &deviceFrom(D3D10DDI_HDEVICE h) { return *static_cast<Device *>(h.pDrvPrivate); }

template<class T, class H> T handleValue(H h)
{
    return h.pDrvPrivate ? *static_cast<const T *>(h.pDrvPrivate) : T{};
}

template<class T, class H> void putValue(H h, T value)
{
    ::new (h.pDrvPrivate) T(std::move(value));
}

template<class T, class A> SIZE_T APIENTRY stateSize(D3D10DDI_HDEVICE, const A *)
{
    return sizeof(T);
}

template<class T, class H> void APIENTRY destroyState(D3D10DDI_HDEVICE h, H handle)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (handle.pDrvPrivate) static_cast<T *>(handle.pDrvPrivate)->~T();
}

BlendWire defaultBlend()
{
    BlendWire result{};
    for (auto &target : result.targets)
        target = {0, 0, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
            D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    return result;
}

DepthStencilWire defaultDepth()
{
    DepthStencilWire result{};
    result.depthEnable = TRUE;
    result.depthWrite = D3D12_DEPTH_WRITE_MASK_ALL;
    result.depthFunc = D3D12_COMPARISON_FUNC_LESS;
    result.readMask = result.writeMask = 255;
    result.frontEnable = result.backEnable = TRUE;
    result.front = result.back = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        D3D12_COMPARISON_FUNC_ALWAYS};
    return result;
}

RasterizerWire defaultRaster()
{
    return {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE, 0, 0};
}

HRESULT copySignature(const D3D11_1DDIARG_SIGNATURE_ENTRY2 *source, UINT count,
    std::vector<D3D12DDIARG_SIGNATURE_ENTRY_0012> &destination)
{
    if (count && !source) return E_INVALIDARG;
    destination.resize(count);
    for (UINT i = 0; i != count; ++i) {
        const auto &entry = source[i];
        destination[i] = {entry.SystemValue, entry.Register, entry.Mask, entry.Stream,
            entry.RegisterComponentType, entry.MinPrecision};
        if (entry.SystemValue == D3D10_SB_NAME_POSITION ||
            (entry.SystemValue == D3D10_SB_NAME_UNDEFINED &&
                (entry.RegisterComponentType == D3D10_SB_REGISTER_COMPONENT_SINT32 ||
                 entry.RegisterComponentType == D3D10_SB_REGISTER_COMPONENT_UINT32)))
            destination[i].MinPrecision = D3D11_SB_OPERAND_MIN_PRECISION_DEFAULT;
    }
    return S_OK;
}

HRESULT compileShader(NativeShader &shader, const UINT *code,
    const D3D11_1DDIARG_STAGE_IO_SIGNATURES *standard,
    const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *tessellation)
{
    D3D12DDIARG_CREATE_SHADER_0026 description{};
    description.pShaderCode = code;
    D3D12DDIARG_STAGE_IO_SIGNATURES io{};
    D3D12DDIARG_TESSELLATION_IO_SIGNATURES tess{};
    std::vector<D3D12DDIARG_SIGNATURE_ENTRY_0012> input, output, patch;
    HRESULT status = S_OK;
    if (tessellation) {
        status = copySignature(tessellation->pInputSignature, tessellation->NumInputSignatureEntries, input);
        if (SUCCEEDED(status)) status = copySignature(tessellation->pOutputSignature, tessellation->NumOutputSignatureEntries, output);
        if (SUCCEEDED(status)) status = copySignature(tessellation->pPatchConstantSignature,
            tessellation->NumPatchConstantSignatureEntries, patch);
        tess.pInputSignature = input.data();
        tess.NumInputSignatureEntries = static_cast<UINT>(input.size());
        tess.pOutputSignature = output.data();
        tess.NumOutputSignatureEntries = static_cast<UINT>(output.size());
        tess.pPatchConstantSignature = patch.data();
        tess.NumPatchConstantSignatureEntries = static_cast<UINT>(patch.size());
        description.IOSignatures.Tessellation = &tess;
    } else {
        if (standard) {
            status = copySignature(standard->pInputSignature, standard->NumInputSignatureEntries, input);
            if (SUCCEEDED(status)) status = copySignature(standard->pOutputSignature, standard->NumOutputSignatureEntries, output);
        }
        io.pInputSignature = input.data();
        io.NumInputSignatureEntries = static_cast<UINT>(input.size());
        io.pOutputSignature = output.data();
        io.NumOutputSignatureEntries = static_cast<UINT>(output.size());
        description.IOSignatures.Standard = &io;
    }
    if (FAILED(status)) return status;
    std::vector<std::uint8_t> dxil;
    status = ddi::shaderDxil(description, shader.stage, dxil);
    if (FAILED(status)) return status;
    const auto &so = shader.streamOutput;
    if (shader.stage == ShaderStage::Geometry && so.requiresCapture()) {
        for (UINT i = 1; i < so.count; ++i) {
            if (so.entry(i).stream == so.entry(0).stream) continue;
            shader.streamSource = dxil;
            break;
        }
    }
    status = ddi::shaderLegacyRegisterLinkage(dxil, shader.stage, shader.interfaceLayout,
        shader.streamSource.empty() ? nullptr : &so);
    if (FAILED(status)) return status;
    shader.writesViewportIndex = ddi::shaderWritesViewportIndex(dxil);
    if (shader.stage == ShaderStage::Fragment) {
        shader.outputMask = output.empty() ? 0 : 0x80000000u;
        for (const auto &entry : output)
            if ((entry.SystemValue == D3D10_SB_NAME_UNDEFINED || UINT(entry.SystemValue) == 64) && entry.Mask && entry.Register < 8)
                shader.outputMask |= 1u << entry.Register;
    }
    status = shader.device.transport.createShader(shader.stage, dxil.data(), static_cast<UINT>(dxil.size()), shader.identity);
    if (SUCCEEDED(status)) shader.bytecode = std::move(dxil);
    return status;
}

SIZE_T APIENTRY shaderSize(D3D10DDI_HDEVICE, const UINT *, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *)
{
    return sizeof(Shader);
}
SIZE_T APIENTRY tessellationSize(D3D10DDI_HDEVICE, const UINT *, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *)
{
    return sizeof(Shader);
}

void createShader(Device &device, ShaderStage stage, const UINT *code, D3D10DDI_HSHADER h,
    const D3D11_1DDIARG_STAGE_IO_SIGNATURES *io, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *tess)
{
    if (!h.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &value = *::new (h.pDrvPrivate) Shader{};
    if (!code) return device.error(E_INVALIDARG);
    try {
        auto shader = std::make_shared<NativeShader>(device);
        shader->stage = stage;
        const auto status = compileShader(*shader, code, io, tess);
        if (FAILED(status)) return device.error(status);
        value = std::move(shader);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

template<ShaderStage Stage> void APIENTRY createStandardShader(D3D10DDI_HDEVICE h, const UINT *code,
    D3D10DDI_HSHADER shader, D3D10DDI_HRTSHADER, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *io)
{
    createShader(deviceFrom(h), Stage, code, shader, io, nullptr);
}

template<ShaderStage Stage> void APIENTRY createTessellationShader(D3D10DDI_HDEVICE h, const UINT *code,
    D3D10DDI_HSHADER shader, D3D10DDI_HRTSHADER, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *io)
{
    createShader(deviceFrom(h), Stage, code, shader, nullptr, io);
}

void APIENTRY createComputeShader(D3D10DDI_HDEVICE h, const UINT *code,
    D3D10DDI_HSHADER shader, D3D10DDI_HRTSHADER)
{
    createShader(deviceFrom(h), ShaderStage::Compute, code, shader, nullptr, nullptr);
}

SIZE_T APIENTRY streamShaderSize(D3D10DDI_HDEVICE, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *,
    const D3D11_1DDIARG_STAGE_IO_SIGNATURES *)
{
    return sizeof(Shader);
}

bool completeStreamOutputSignature(const UINT *code, std::vector<D3D11_1DDIARG_SIGNATURE_ENTRY2> &output)
{
    if (!code || DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(code[0]) != D3D10_SB_GEOMETRY_SHADER)
        return false;
    const UINT words = code[1];
    if (words < 2 || words > ASB_GPU_RPC_DATA_CAP / sizeof(UINT)) return false;
    UINT stream = 0;
    for (UINT offset = 2; offset < words;) {
        const UINT token = code[offset];
        const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
        UINT length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
        if (opcode == D3D10_SB_OPCODE_CUSTOMDATA ||
            (DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token) &&
                (opcode == D3D11_SB_OPCODE_DCL_FUNCTION_TABLE || opcode == D3D11_SB_OPCODE_DCL_INTERFACE ||
                 opcode == D3D11_SB_OPCODE_INTERFACE_CALL))) {
            if (words - offset < 2) return false;
            length = code[offset + 1];
            if (length < 2) return false;
        }
        if (!length || length > words - offset) return false;
        const bool streamDecl = opcode == D3D11_SB_OPCODE_DCL_STREAM;
        const bool systemValue = opcode == D3D10_SB_OPCODE_DCL_OUTPUT_SGV || opcode == D3D10_SB_OPCODE_DCL_OUTPUT_SIV;
        if (streamDecl || systemValue || opcode == D3D10_SB_OPCODE_DCL_OUTPUT) {
            const UINT end = offset + length;
            UINT operand = offset + 1;
            if (DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token) || operand >= end) return false;
            const UINT declaration = code[operand++];
            const auto type = DECODE_D3D10_SB_OPERAND_TYPE(declaration);
            if (type != (streamDecl ? D3D11_SB_OPERAND_TYPE_STREAM : D3D10_SB_OPERAND_TYPE_OUTPUT) ||
                DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(declaration) != D3D10_SB_OPERAND_INDEX_1D ||
                DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, declaration) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
                return false;
            UINT extension = declaration;
            while (DECODE_IS_D3D10_SB_OPERAND_EXTENDED(extension)) {
                if (operand >= end) return false;
                extension = code[operand++];
            }
            if (operand >= end) return false;
            const UINT reg = code[operand++];
            if (streamDecl) {
                if (reg >= D3D11_SO_STREAM_COUNT || operand != end) return false;
                stream = reg;
            } else {
                if (DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(declaration) != D3D10_SB_OPERAND_4_COMPONENT ||
                    DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(declaration) != D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE ||
                    reg >= D3D11_GS_OUTPUT_REGISTER_COUNT || end - operand != UINT(systemValue))
                    return false;
                const auto name = systemValue ? DECODE_D3D10_SB_NAME(code[operand]) : D3D10_SB_NAME_UNDEFINED;
                UINT mask = DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(declaration) >> 4;
                for (const auto &entry : output)
                    if (entry.Stream == stream && entry.Register == reg) mask &= ~UINT(entry.Mask);
                while (mask) {
                    UINT first = 0;
                    while (!(mask & (1u << first))) ++first;
                    UINT part = 1u << first;
                    for (UINT i = first + 1; i < 4 && (mask & (1u << i)); ++i) part |= 1u << i;
                    output.push_back({name, reg, static_cast<BYTE>(part), static_cast<BYTE>(stream),
                        name == D3D10_SB_NAME_POSITION ? D3D10_SB_REGISTER_COMPONENT_FLOAT32 :
                        systemValue ? D3D10_SB_REGISTER_COMPONENT_UNKNOWN : D3D10_SB_REGISTER_COMPONENT_UINT32,
                        D3D11_SB_OPERAND_MIN_PRECISION_DEFAULT});
                    mask &= ~part;
                }
            }
        }
        offset += length;
    }
    return true;
}

void APIENTRY createStreamShader(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *args,
    D3D10DDI_HSHADER handle, D3D10DDI_HRTSHADER, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *io)
{
    auto &device = deviceFrom(h);
    if (!handle.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &value = *::new (handle.pDrvPrivate) Shader{};
    try {
        auto shader = std::make_shared<NativeShader>(device);
        shader->stage = ShaderStage::Geometry;
        if (!args || !ddi::projectStreamOutput(shader->streamOutput, args->NumEntries,
            args->pOutputStreamDecl, args->NumStrides, args->BufferStridesInBytes, args->RasterizedStream))
            return device.error(E_INVALIDARG);
        D3D11_1DDIARG_STAGE_IO_SIGNATURES signature = io ? *io : D3D11_1DDIARG_STAGE_IO_SIGNATURES{};
        std::vector<D3D11_1DDIARG_SIGNATURE_ENTRY2> output;
        if (signature.NumOutputSignatureEntries > std::size(shader->streamOutput.signature) ||
            (signature.NumOutputSignatureEntries && !signature.pOutputSignature)) return device.error(E_INVALIDARG);
        if (signature.NumOutputSignatureEntries)
            output.assign(signature.pOutputSignature, signature.pOutputSignature + signature.NumOutputSignatureEntries);
        if (args->pShaderCode && !completeStreamOutputSignature(args->pShaderCode, output))
            return device.error(E_INVALIDARG);
        if (output.size() > std::size(shader->streamOutput.signature)) return device.error(E_INVALIDARG);
        if (!shader->streamOutput.wide()) shader->streamOutput.signatureCount = static_cast<UINT>(output.size());
        for (UINT i = 0; i != shader->streamOutput.signatureCount; ++i) {
            const auto &entry = output[i];
            shader->streamOutput.signature[i] = {UINT(entry.SystemValue), entry.Register, entry.Mask, entry.Stream};
        }
        if (args->pShaderCode) {
            signature.pOutputSignature = output.data();
            signature.NumOutputSignatureEntries = static_cast<UINT>(output.size());
            const auto status = compileShader(*shader, args->pShaderCode, &signature, nullptr);
            if (FAILED(status)) return device.error(status);
        }
        value = std::move(shader);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

template<ShaderStage Stage> void bindShaderState(Device &device, D3D10DDI_HSHADER shader, UINT count,
    const UINT *tables, const D3D11DDIARG_POINTERDATA *pointers)
{
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto value = handleValue<Shader>(shader);
    if (value && (&value->device != &device || value->stage != Stage)) return device.error(E_INVALIDARG);
    if (count > interfaceSlots || (count && (!value || !value->interfaceLayout || !tables || !pointers)))
        return device.error(E_INVALIDARG);
    auto &bindings = device.graphics->stages[stageIndex(Stage)];
    Resource interfaceData;
    try {
        if (value && value->interfaceLayout && count) {
            std::array<UINT, interfaceSlots * 8> data{};
            for (UINT i = 0; i != count; ++i) {
                if (pointers[i].uReserved) return device.error(E_INVALIDARG);
                data[i * 4] = tables[i];
                auto *location = data.data() + (count + i) * 4;
                location[0] = pointers[i].uCBID;
                location[1] = pointers[i].uCBOffset;
                location[2] = pointers[i].uBaseTex;
                location[3] = pointers[i].uBaseSamp;
            }
            if (bindings.interfaceData && std::memcmp(bindings.interfaceData->mapped.allocation.cpu,
                data.data(), interfaceBytes) == 0) {
                interfaceData = bindings.interfaceData;
            } else {
                interfaceData = std::make_shared<ResourceStorage>(device);
                auto &resource = *interfaceData;
                resource.description.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                resource.description.width = interfaceBytes;
                resource.description.height = 1;
                resource.description.depthOrArraySize = resource.description.mipLevels = 1;
                resource.description.sampleCount = 1;
                resource.description.layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                const auto status = device.transport.createMappedBuffer(interfaceBytes, resource.mapped);
                if (FAILED(status)) return device.error(status);
                resource.identity = resource.mapped.object;
                resource.gpuAddress = resource.mapped.gpuAddress;
                std::memcpy(resource.mapped.allocation.cpu, data.data(), interfaceBytes);
            }
        }
        if (bindings.interfaceData != interfaceData)
            device.graphics->invalidateResources(1u << stageIndex(Stage));
        bindings.shader = std::move(value);
        bindings.interfaceData = std::move(interfaceData);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

template<ShaderStage Stage> void APIENTRY bindShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER shader)
{
    bindShaderState<Stage>(deviceFrom(h), shader, 0, nullptr, nullptr);
}

template<ShaderStage Stage> void APIENTRY bindShaderWithIfaces(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER shader, UINT count,
    const UINT *tables, const D3D11DDIARG_POINTERDATA *pointers)
{
    bindShaderState<Stage>(deviceFrom(h), shader, count, tables, pointers);
}

ViewDescription baseView(ViewKind kind, const Resource &res, D3D10DDIRESOURCE_TYPE dimension, DXGI_FORMAT format)
{
    ViewDescription description{};
    description.kind = kind;
    description.resource = res->identity;
    description.dimension = static_cast<UINT>(dimension);
    description.format = format;
    description.components = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    description.mipCount = 1;
    description.sliceCount = 1;
    return description;
}

void createView(Device &device, void *storage, const Resource &res, ViewDescription description, bool hasCounter = false)
{
    if (!storage) return device.error(E_INVALIDARG);
    auto &result = *::new (storage) View{};
    if (!res) return device.error(E_INVALIDARG);
    try {
        auto view = std::make_shared<NativeView>();
        view->resource = res;
        if (hasCounter) {
            auto counter = std::make_shared<ResourceStorage>(device);
            counter->description.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            counter->description.width = sizeof(UINT);
            counter->description.height = 1;
            counter->description.depthOrArraySize = counter->description.mipLevels = 1;
            const auto status = device.transport.createMappedBuffer(sizeof(UINT), counter->mapped);
            if (FAILED(status)) return device.error(status);
            counter->identity = counter->mapped.object;
            counter->gpuAddress = counter->mapped.gpuAddress;
            if (!counter->identity || !counter->gpuAddress || !counter->mapped.allocation.cpu)
                return device.error(E_UNEXPECTED);
            std::memset(counter->mapped.allocation.cpu, 0, sizeof(UINT));
            description.counter = counter->identity;
            view->counter = std::move(counter);
        }
        view->description = description;
        const auto status = view->resolve();
        if (FAILED(status)) return device.error(status);
        result = std::move(view);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

void APIENTRY createSRV(D3D10DDI_HDEVICE h, const D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW *args,
    D3D10DDI_HSHADERRESOURCEVIEW view, D3D10DDI_HRTSHADERRESOURCEVIEW)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = args ? resource(device, args->hDrvResource) : Resource{};
    if (!res) return createView(device, view.pDrvPrivate, {}, {});
    auto description = baseView(ViewKind::ShaderResource, res, args->ResourceDimension, args->Format);
    switch (args->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        description.firstElement = args->Buffer.FirstElement;
        description.elementCount = args->Buffer.NumElements;
        description.structureStride = res->structureStride;
        break;
    case D3D11DDIRESOURCE_BUFFEREX:
        description.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.firstElement = args->BufferEx.FirstElement;
        description.elementCount = args->BufferEx.NumElements;
        description.flags = args->BufferEx.Flags;
        description.structureStride = res->structureStride;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        description.firstMip = args->Tex1D.MostDetailedMip;
        description.mipCount = args->Tex1D.MipLevels;
        description.firstSlice = args->Tex1D.FirstArraySlice;
        description.sliceCount = args->Tex1D.ArraySize;
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        description.firstMip = args->Tex2D.MostDetailedMip;
        description.mipCount = args->Tex2D.MipLevels;
        description.firstSlice = args->Tex2D.FirstArraySlice;
        description.sliceCount = args->Tex2D.ArraySize;
        description.plane = args->Tex2D.PlaneSlice;
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        description.firstMip = args->Tex3D.MostDetailedMip;
        description.mipCount = args->Tex3D.MipLevels;
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        description.firstMip = args->TexCube.MostDetailedMip;
        description.mipCount = args->TexCube.MipLevels;
        description.firstSlice = args->TexCube.First2DArrayFace;
        description.sliceCount = args->TexCube.NumCubes;
        break;
    default: return createView(device, view.pDrvPrivate, {}, {});
    }
    createView(device, view.pDrvPrivate, res, description);
}

void APIENTRY createUAV(D3D10DDI_HDEVICE h, const D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW *args,
    D3D11DDI_HUNORDEREDACCESSVIEW view, D3D11DDI_HRTUNORDEREDACCESSVIEW)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = args ? resource(device, args->hDrvResource) : Resource{};
    if (!res) return createView(device, view.pDrvPrivate, {}, {});
    auto description = baseView(ViewKind::UnorderedAccess, res, args->ResourceDimension, args->Format);
    bool counter = false;
    switch (args->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        description.firstElement = args->Buffer.FirstElement;
        description.elementCount = args->Buffer.NumElements;
        description.structureStride = res->structureStride;
        description.flags = args->Buffer.Flags & D3D11_DDI_BUFFER_UAV_FLAG_RAW;
        counter = (args->Buffer.Flags & (D3D11_DDI_BUFFER_UAV_FLAG_APPEND | D3D11_DDI_BUFFER_UAV_FLAG_COUNTER)) != 0;
        if ((args->Buffer.Flags & ~(D3D11_DDI_BUFFER_UAV_FLAG_RAW | D3D11_DDI_BUFFER_UAV_FLAG_APPEND |
            D3D11_DDI_BUFFER_UAV_FLAG_COUNTER)) || (counter && (!res->structureStride || description.flags || args->Format)))
            return createView(device, view.pDrvPrivate, {}, {});
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        description.firstMip = args->Tex1D.MipSlice;
        description.firstSlice = args->Tex1D.FirstArraySlice;
        description.sliceCount = args->Tex1D.ArraySize;
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        description.firstMip = args->Tex2D.MipSlice;
        description.firstSlice = args->Tex2D.FirstArraySlice;
        description.sliceCount = args->Tex2D.ArraySize;
        description.plane = args->Tex2D.PlaneSlice;
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        description.firstMip = args->Tex3D.MipSlice;
        description.firstSlice = args->Tex3D.FirstW;
        description.sliceCount = args->Tex3D.WSize;
        break;
    default: return createView(device, view.pDrvPrivate, {}, {});
    }
    createView(device, view.pDrvPrivate, res, description, counter);
}

void APIENTRY createRTV(D3D10DDI_HDEVICE h, const D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW *args,
    D3D10DDI_HRENDERTARGETVIEW view, D3D10DDI_HRTRENDERTARGETVIEW)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = args ? resource(device, args->hDrvResource) : Resource{};
    if (!res) return createView(device, view.pDrvPrivate, {}, {});
    auto description = baseView(ViewKind::RenderTarget, res, args->ResourceDimension, args->Format);
    switch (args->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        description.firstElement = args->Buffer.FirstElement;
        description.elementCount = args->Buffer.NumElements;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        description.firstMip = args->Tex1D.MipSlice;
        description.firstSlice = args->Tex1D.FirstArraySlice;
        description.sliceCount = args->Tex1D.ArraySize;
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        description.firstMip = args->Tex2D.MipSlice;
        description.firstSlice = args->Tex2D.FirstArraySlice;
        description.sliceCount = args->Tex2D.ArraySize;
        description.plane = args->Tex2D.PlaneSlice;
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        description.firstMip = args->Tex3D.MipSlice;
        description.firstSlice = args->Tex3D.FirstW;
        description.sliceCount = args->Tex3D.WSize;
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        description.firstMip = args->TexCube.MipSlice;
        description.firstSlice = args->TexCube.FirstArraySlice;
        description.sliceCount = args->TexCube.ArraySize;
        break;
    default: return createView(device, view.pDrvPrivate, {}, {});
    }
    createView(device, view.pDrvPrivate, res, description);
}

void APIENTRY createDSV(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *args,
    D3D10DDI_HDEPTHSTENCILVIEW view, D3D10DDI_HRTDEPTHSTENCILVIEW)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = args ? resource(device, args->hDrvResource) : Resource{};
    if (!res) return createView(device, view.pDrvPrivate, {}, {});
    auto description = baseView(ViewKind::DepthStencil, res, args->ResourceDimension, args->Format);
    description.flags = args->Flags;
    switch (args->ResourceDimension) {
    case D3D10DDIRESOURCE_TEXTURE1D:
        description.firstMip = args->Tex1D.MipSlice;
        description.firstSlice = args->Tex1D.FirstArraySlice;
        description.sliceCount = args->Tex1D.ArraySize;
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        description.firstMip = args->Tex2D.MipSlice;
        description.firstSlice = args->Tex2D.FirstArraySlice;
        description.sliceCount = args->Tex2D.ArraySize;
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        description.firstMip = args->TexCube.MipSlice;
        description.firstSlice = args->TexCube.FirstArraySlice;
        description.sliceCount = args->TexCube.ArraySize;
        break;
    default: return createView(device, view.pDrvPrivate, {}, {});
    }
    createView(device, view.pDrvPrivate, res, description);
}

void APIENTRY createSampler(D3D10DDI_HDEVICE h, const D3D10_DDI_SAMPLER_DESC *args,
    D3D10DDI_HSAMPLER sampler, D3D10DDI_HRTSAMPLER)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!sampler.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &value = *::new (sampler.pDrvPrivate) NativeSampler{};
    if (!args) return device.error(E_INVALIDARG);
    D3D12_SAMPLER_DESC desc{};
    desc.Filter = static_cast<D3D12_FILTER>(args->Filter);
    desc.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(args->AddressU);
    desc.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(args->AddressV);
    desc.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(args->AddressW);
    desc.MipLODBias = args->MipLODBias;
    desc.MaxAnisotropy = args->MaxAnisotropy;
    desc.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(args->ComparisonFunc);
    std::memcpy(desc.BorderColor, args->BorderColor, sizeof(desc.BorderColor));
    desc.MinLOD = args->MinLOD;
    desc.MaxLOD = args->MaxLOD;
    device.error(ddi::createNativeSamplerRecord(device.transport, desc, 0,
        device.transport.customBorderSupported(), device.transport.packedBorderSupported(), value));
}

void recordReadAfterWrite(Device &device,const Resource &value)
try {
    const auto status = device.keep(value);
    if (FAILED(status)) return device.error(status);
    BarrierCommand barrier{};
    barrier.resource = value->identity;
    barrier.kind = static_cast<UINT>(BarrierKind::Enhanced);
    barrier.beforeSync = barrier.afterSync = D3D12_BARRIER_SYNC_ALL;
    barrier.beforeAccess = barrier.afterAccess = D3D12_BARRIER_ACCESS_COMMON;
    barrier.subresource = UINT_MAX;
    device.commands.ResourceBarrier(barrier);
} catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }

void APIENTRY resourceReadAfterWrite(D3D10DDI_HDEVICE h,D3D10DDI_HRESOURCE handle)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    recordReadAfterWrite(device,resource(device,handle));
}

void APIENTRY shaderViewReadAfterWrite(D3D10DDI_HDEVICE h,D3D10DDI_HSHADERRESOURCEVIEW handle,D3D10DDI_HRESOURCE res)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto view=handleValue<View>(handle);
    const auto value=resource(device,res);
    if (!view || view->resource != value) return device.error(E_INVALIDARG);
    recordReadAfterWrite(device,value);
}

template<ShaderStage Stage> void APIENTRY bindViews(D3D10DDI_HDEVICE h, UINT first, UINT count,
    const D3D10DDI_HSHADERRESOURCEVIEW *views)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &slots = device.graphics->stages[stageIndex(Stage)].views;
    if (first > slots.size() || count > slots.size() - first || (count && !views)) return device.error(E_INVALIDARG);
    for (UINT i = 0; i != count; ++i) {
        auto value = handleValue<View>(views[i]);
        if (slots[first + i] == value) continue;
        slots[first + i] = std::move(value);
        device.graphics->invalidateResources(1u << stageIndex(Stage));
    }
}

HRESULT bindUavs(Device &device, ShaderStage stage, UINT first, UINT count,
    const D3D11DDI_HUNORDEREDACCESSVIEW *views, const UINT *initialCounts)
try {
    auto &bindings = device.graphics->stages[stageIndex(stage)];
    auto &slots = bindings.uavs;
    static_assert(std::tuple_size_v<decltype(ShaderBindings::uavs)> <= 64);
    if (first > slots.size() || count > slots.size() - first || (count && !views)) return E_INVALIDARG;
    for (UINT i = 0; i != count; ++i) {
        auto value = handleValue<View>(views[i]);
        if (value && (value->description.kind != ViewKind::UnorderedAccess || &value->resource->device != &device))
            return E_INVALIDARG;
        if (value && value->counter && initialCounts && initialCounts[i] != UINT_MAX) {
            const auto status = device.keep(value->counter);
            if (FAILED(status)) return status;
            auto &packet = device.commands.reserveCommand<ImmediateWriteCommand>(CommandOpcode::WriteBufferImmediate,
                sizeof(ImmediateWriteCommand) + sizeof(ImmediateWriteEntry));
            packet.count = 1;
            *reinterpret_cast<ImmediateWriteEntry *>(&packet + 1) = {value->counter->gpuAddress, initialCounts[i], 0};
        }
        if (slots[first + i] == value) continue;
        if (slots[first + i]) --slots[first + i]->resource->indexWriters;
        if (value) {
            ++value->resource->indexWriters;
            value->resource->invalidateIndices();
        }
        device.graphics->invalidateResources(1u << stageIndex(stage));
        if(stage==ShaderStage::Fragment){
            const auto bit=UINT64_C(1)<<(first+i);
            const auto format=value?value->description.format:0u;
            const bool scalar=value&&!value->counter&&!value->description.flags&&!value->description.structureStride&&
                (format==DXGI_FORMAT_R32_UINT||format==DXGI_FORMAT_R32_SINT)&&
                (value->resource->buffer()||value->resource->description.format==format);
            if(scalar)bindings.scalarIntegerUavSlots|=bit;
            else bindings.scalarIntegerUavSlots&=~bit;
        }
        slots[first + i] = std::move(value);
    }
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void APIENTRY bindComputeUavs(D3D10DDI_HDEVICE h, UINT first, UINT count,
    const D3D11DDI_HUNORDEREDACCESSVIEW *views, const UINT *initialCounts)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.error(bindUavs(device, ShaderStage::Compute, first, count, views, initialCounts));
}

void APIENTRY copyStructureCount(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE destination, UINT offset,
    D3D11DDI_HUNORDEREDACCESSVIEW source)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto dst = resource(device, destination);
    const auto src = handleValue<View>(source);
    if (!dst || !dst->buffer() || !src || !src->counter || &src->counter->device != &device ||
        offset % sizeof(UINT) || offset > dst->description.width || sizeof(UINT) > dst->description.width - offset)
        return device.error(E_INVALIDARG);
    auto status = device.keep(dst);
    if (SUCCEEDED(status)) status = device.keep(src->counter);
    if (FAILED(status)) return device.error(status);
    dst->invalidateIndices();
    try { device.commands.CopyBufferRegion(dst->identity, dst->uploadOffset + UINT64(offset), src->counter->identity, 0, sizeof(UINT)); }
    catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

template<ShaderStage Stage> void APIENTRY bindConstants(D3D10DDI_HDEVICE h, UINT first, UINT count,
    const D3D10DDI_HRESOURCE *buffers, const UINT *offsets, const UINT *sizes)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &slots = device.graphics->stages[stageIndex(Stage)].constants;
    if (first > slots.size() || count > slots.size() - first || (count && !buffers)) return device.error(E_INVALIDARG);
    for (UINT i = 0; i != count; ++i) {
        auto &slot = slots[first + i];
        ConstantBinding value{resource(device, buffers[i]), offsets ? offsets[i] : 0, sizes ? sizes[i] : UINT_MAX};
        if (slot.resource == value.resource && slot.first == value.first && slot.count == value.count) continue;
        slot = std::move(value);
        device.graphics->invalidateResources(1u << stageIndex(Stage));
    }
}

template<ShaderStage Stage> void APIENTRY bindSamplers(D3D10DDI_HDEVICE h, UINT first, UINT count,
    const D3D10DDI_HSAMPLER *samplers)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &slots = device.graphics->stages[stageIndex(Stage)].samplers;
    if (first > slots.size() || count > slots.size() - first || (count && !samplers)) return device.error(E_INVALIDARG);
    for (UINT i = 0; i != count; ++i) {
        const auto value = handleValue<NativeSampler>(samplers[i]);
        if (!std::memcmp(&slots[first + i], &value, sizeof(value))) continue;
        slots[first + i] = value;
        device.graphics->invalidateSamplers(1u << stageIndex(Stage));
    }
}

void APIENTRY createInputLayout(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEELEMENTLAYOUT *args,
    D3D10DDI_HELEMENTLAYOUT layout, D3D10DDI_HRTELEMENTLAYOUT)
{
    auto &device = deviceFrom(h);
    if (!layout.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &value = *::new (layout.pDrvPrivate) InputLayout{};
    if (!args || args->NumElements > VertexInputElements || (args->NumElements && !args->pVertexElements))
        return device.error(E_INVALIDARG);
    value.count = args->NumElements;
    std::array<UINT, VertexInputSlots> slotEnd{};
    std::array<bool, VertexInputSlots> seen{}, unknown{};
    for (UINT i = 0; i != value.count; ++i) {
        const auto &element = args->pVertexElements[i];
        value.elements[i] = {element.InputSlot, element.AlignedByteOffset, UINT(element.Format), UINT(element.InputSlotClass),
            element.InstanceDataStepRate, element.InputRegister};
        if (element.InputSlot >= VertexInputSlots) return device.error(E_INVALIDARG);
        const auto slot = element.InputSlot;
        FormatInfo format{};
        const auto status = device.transport.queryFormatInfo(UINT(element.Format), format);
        if (FAILED(status)) return device.error(status);
        const auto offset = element.AlignedByteOffset == UINT_MAX ? slotEnd[slot] : element.AlignedByteOffset;
        if (!format.vertexFormatBytes || offset > UINT_MAX - format.vertexFormatBytes) {
            unknown[slot] = true;
            continue;
        }
        const auto end = offset + format.vertexFormatBytes;
        slotEnd[slot] = std::max(slotEnd[slot], end);
        auto &minimum = value.minimumElementBytes[slot];
        minimum = seen[slot] ? std::min(minimum, end) : end;
        seen[slot] = true;
    }
    for (UINT slot = 0; slot != VertexInputSlots; ++slot)
        if (unknown[slot]) value.minimumElementBytes[slot] = 0;
}

void APIENTRY bindInputLayout(D3D10DDI_HDEVICE h, D3D10DDI_HELEMENTLAYOUT layout)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.graphics->layout = handleValue<InputLayout>(layout);
}

void APIENTRY bindTopology(D3D10DDI_HDEVICE h, D3D10_DDI_PRIMITIVE_TOPOLOGY topology)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.graphics->topology = static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology);
}

void APIENTRY bindVertices(D3D10DDI_HDEVICE h, UINT first, UINT count, const D3D10DDI_HRESOURCE *buffers,
    const UINT *strides, const UINT *offsets)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &slots = device.graphics->vertices;
    if (first > slots.size() || count > slots.size() - first || (count && (!buffers || !strides || !offsets)))
        return device.error(E_INVALIDARG);
    for (UINT i = 0; i != count; ++i) slots[first + i] = {resource(device, buffers[i]), offsets[i], strides[i]};
}

void APIENTRY bindIndex(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE buffer, DXGI_FORMAT format, UINT offset)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.graphics->index = {resource(device, buffer), offset, 0};
    device.graphics->indexFormat = format;
}

void APIENTRY bindStreamTargets(D3D10DDI_HDEVICE h, UINT count, UINT clear,
    const D3D10DDI_HRESOURCE *buffers, const UINT *offsets)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &targets = device.graphics->streamTargets;
    if (count > targets.size() || clear > targets.size() - count || (count && (!buffers || !offsets)))
        return device.error(E_INVALIDARG);
    try {
        auto next = targets;
        for (UINT i = 0; i != count; ++i) {
            auto res = resource(device, buffers[i]);
            if (res) {
                if (!res->buffer() || !(res->bindFlags & D3D10_DDI_BIND_STREAM_OUTPUT) || !res->gpuAddress ||
                    (offsets[i] != UINT_MAX && offsets[i] % 4))
                    return device.error(E_INVALIDARG);
                if (!res->streamCounter.object) {
                    const auto status = device.transport.createMappedBuffer(sizeof(UINT64), res->streamCounter);
                    if (FAILED(status)) return device.error(status);
                    std::memset(res->streamCounter.allocation.cpu, 0, sizeof(UINT64));
                }
                if (offsets[i] != UINT_MAX) {
                    auto status = device.keep(res);
                    if (FAILED(status)) return device.error(status);
                    auto &packet = device.commands.reserveCommand<ImmediateWriteCommand>(CommandOpcode::WriteBufferImmediate,
                        sizeof(ImmediateWriteCommand) + 2 * sizeof(ImmediateWriteEntry));
                    packet.count = 2;
                    auto *entries = reinterpret_cast<ImmediateWriteEntry *>(&packet + 1);
                    const auto filled = std::min<UINT64>(offsets[i], res->description.width);
                    entries[0] = {res->streamCounter.gpuAddress, static_cast<UINT>(filled), 0};
                    entries[1] = {res->streamCounter.gpuAddress + 4, 0, 0};
                }
            }
            next[i] = std::move(res);
        }
        for (UINT i = count; i != count + clear; ++i) next[i].reset();
        targets = std::move(next);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

void APIENTRY createBlend(D3D10DDI_HDEVICE h, const D3D11_1_DDI_BLEND_DESC *args,
    D3D10DDI_HBLENDSTATE state, D3D10DDI_HRTBLENDSTATE)
{
    auto &device = deviceFrom(h);
    if (!state.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &value = *::new (state.pDrvPrivate) BlendWire{};
    if (!args) return device.error(E_INVALIDARG);
    value.alphaToCoverage = args->AlphaToCoverageEnable;
    value.independent = args->IndependentBlendEnable;
    for (UINT i = 0; i != 8; ++i) {
        const auto &target = args->RenderTarget[i];
        value.targets[i] = {UINT(target.BlendEnable != FALSE), UINT(target.LogicOpEnable != FALSE),
            UINT(target.SrcBlend), UINT(target.DestBlend), UINT(target.BlendOp), UINT(target.SrcBlendAlpha), UINT(target.DestBlendAlpha),
            UINT(target.BlendOpAlpha), UINT(target.LogicOp), target.RenderTargetWriteMask};
    }
}

void APIENTRY bindBlend(D3D10DDI_HDEVICE h, D3D10DDI_HBLENDSTATE state, const FLOAT factor[4], UINT mask)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &graphics = *device.graphics;
    graphics.blend = state.pDrvPrivate ? handleValue<BlendWire>(state) : defaultBlend();
    graphics.sampleMask = mask;
    for (UINT i = 0; i != 4; ++i) graphics.blendFactor[i] = factor ? factor[i] : 1.0f;
}

void APIENTRY createDepth(D3D10DDI_HDEVICE h, const D3D10_DDI_DEPTH_STENCIL_DESC *args,
    D3D10DDI_HDEPTHSTENCILSTATE state, D3D10DDI_HRTDEPTHSTENCILSTATE)
{
    auto &device = deviceFrom(h);
    if (!state.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &value = *::new (state.pDrvPrivate) DepthStencilWire{};
    if (!args) return device.error(E_INVALIDARG);
    value.depthEnable = args->DepthEnable != FALSE;
    value.depthWrite = args->DepthWriteMask;
    value.depthFunc = args->DepthFunc;
    value.stencilEnable = args->StencilEnable != FALSE;
    value.frontEnable = args->FrontEnable != FALSE;
    value.backEnable = args->BackEnable != FALSE;
    value.readMask = args->StencilReadMask;
    value.writeMask = args->StencilWriteMask;
    const auto face = [](const D3D10_DDI_DEPTH_STENCILOP_DESC &f) {
        return StencilFaceWire{UINT(f.StencilFailOp), UINT(f.StencilDepthFailOp), UINT(f.StencilPassOp), UINT(f.StencilFunc)};
    };
    value.front = face(args->FrontFace);
    value.back = face(args->BackFace);
}

void APIENTRY bindDepth(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILSTATE state, UINT reference)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.graphics->depth = state.pDrvPrivate ? handleValue<DepthStencilWire>(state) : defaultDepth();
    device.graphics->stencilRef = reference;
}

void APIENTRY createRaster(D3D10DDI_HDEVICE h, const D3DWDDM2_0DDI_RASTERIZER_DESC *args,
    D3D10DDI_HRASTERIZERSTATE state, D3D10DDI_HRTRASTERIZERSTATE)
{
    auto &device = deviceFrom(h);
    if (!state.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &value = *::new (state.pDrvPrivate) RasterizerWire{};
    if (!args) return device.error(E_INVALIDARG);
    value = {UINT(args->FillMode), UINT(args->CullMode), UINT(args->FrontCounterClockwise != FALSE), args->DepthBias,
        args->DepthBiasClamp, args->SlopeScaledDepthBias, UINT(args->DepthClipEnable != FALSE),
        UINT(args->ScissorEnable != FALSE), UINT(args->MultisampleEnable != FALSE), UINT(args->AntialiasedLineEnable != FALSE),
        args->ForcedSampleCount, UINT(args->ConservativeRasterizationMode)};
}

void APIENTRY bindRaster(D3D10DDI_HDEVICE h, D3D10DDI_HRASTERIZERSTATE state)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.graphics->raster = state.pDrvPrivate ? handleValue<RasterizerWire>(state) : defaultRaster();
}

void APIENTRY bindViewports(D3D10DDI_HDEVICE h, UINT count, UINT, const D3D10_DDI_VIEWPORT *values)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &graphics = *device.graphics;
    if (count > graphics.viewports.size() || (count && !values)) return device.error(E_INVALIDARG);
    graphics.viewportCount = count;
    for (UINT i = 0; i != count; ++i)
        graphics.viewports[i] = {values[i].TopLeftX, values[i].TopLeftY, values[i].Width, values[i].Height,
            values[i].MinDepth, values[i].MaxDepth};
}

void APIENTRY bindScissors(D3D10DDI_HDEVICE h, UINT count, UINT, const D3D10_DDI_RECT *values)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &graphics = *device.graphics;
    if (count > graphics.scissors.size() || (count && !values)) return device.error(E_INVALIDARG);
    graphics.scissorCount = count;
    for (UINT i = 0; i != count; ++i)
        graphics.scissors[i] = {values[i].left, values[i].top, values[i].right, values[i].bottom};
}

void APIENTRY bindTargets(D3D10DDI_HDEVICE h, const D3D10DDI_HRENDERTARGETVIEW *targets, UINT count, UINT clear,
    D3D10DDI_HDEPTHSTENCILVIEW depth, const D3D11DDI_HUNORDEREDACCESSVIEW *uavs, const UINT *initialCounts, UINT firstUav,
    UINT countUav, UINT rangeStart, UINT rangeSize)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto &graphics = *device.graphics;
    auto &bindings = graphics.stages[stageIndex(ShaderStage::Fragment)];
    auto &slots = bindings.uavs;
    if (count > graphics.targets.size() || clear > graphics.targets.size() - count ||
        (count && !targets) || firstUav > slots.size() || countUav > slots.size() - firstUav ||
        (countUav && !uavs) || rangeStart > slots.size() || rangeSize > slots.size() - rangeStart)
        return device.error(E_INVALIDARG);
    for (UINT i = 0; i != count; ++i) graphics.targets[i] = handleValue<View>(targets[i]);
    for (UINT i = count; i != count + clear; ++i) graphics.targets[i].reset();
    graphics.targetCount = count;
    graphics.depthTarget = handleValue<View>(depth);
    for (UINT i = rangeStart; i < rangeStart + rangeSize; ++i)
        if ((i < firstUav || i >= firstUav + countUav) && slots[i]) {
            graphics.invalidateResources(1u << stageIndex(ShaderStage::Fragment));
            --slots[i]->resource->indexWriters;
            slots[i].reset();
            bindings.scalarIntegerUavSlots&=~(UINT64_C(1)<<i);
        }
    device.error(bindUavs(device, ShaderStage::Fragment, firstUav, countUav, uavs, initialCounts));
}

HRESULT recordClear(Device &device, const View &view, const FLOAT *color, UINT flags, FLOAT depth, UINT8 stencil,
    UINT count = 0, const D3D12_RECT *rects = nullptr)
try {
    if (!view || (count && !rects)) return E_INVALIDARG;
    auto status = view->resolve();
    if (SUCCEEDED(status)) status = device.keep(view->resource);
    if (FAILED(status)) return status;
    if (view->description.kind == ViewKind::RenderTarget) {
        if (!color) return E_INVALIDARG;
        device.commands.ClearRenderTargetView(view->record.view[0], color, count, rects);
    } else if (view->description.kind == ViewKind::DepthStencil) {
        device.commands.ClearDepthStencilView(view->record.view[0], flags, depth, stencil, count, rects);
    } else return E_INVALIDARG;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void APIENTRY generateMips(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW handle)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!handle.pDrvPrivate) return device.error(E_INVALIDARG);
    const auto &view = *static_cast<const View *>(handle.pDrvPrivate);
    if (!view || !view->resource || view->resource->mapActive()) return device.error(E_INVALIDARG);
    const auto &res = view->resource;
    if (!(res->miscFlags & D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP) ||
        (res->bindFlags & (D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE)) !=
            (D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE) || view->description.mipCount <= 1)
        return;
    try {
        auto status = view->resolve();
        if (SUCCEEDED(status)) status = device.keep(res);
        if (FAILED(status)) return device.error(status);
        auto &command = device.commands.reserveCommand<GenerateMipsCommand>(CommandOpcode::GenerateMips);
        command.view = view->description;
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

HRESULT clearVideoView(Device &device, const VideoSurface &surface, const FLOAT *color, const D3D12_RECT *rects, UINT count)
try {
    const auto &res = surface.resource;
    if (!res || &res->device != &device || surface.slice >= res->description.depthOrArraySize) return E_INVALIDARG;
    const auto &desc = res->description;
    const auto planes = planarVideoPlanes(desc.format);
    if (planes > 1 && desc.format != DXGI_FORMAT_NV12 && desc.format != DXGI_FORMAT_P010) return DXGI_ERROR_UNSUPPORTED;
    std::vector<D3D12_RECT> regions;
    regions.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        const D3D12_RECT rect{std::max(0L, rects[i].left), std::max(0L, rects[i].top),
            std::min(static_cast<LONG>(desc.width), rects[i].right), std::min(static_cast<LONG>(desc.height), rects[i].bottom)};
        if (rect.right > rect.left && rect.bottom > rect.top) regions.push_back(rect);
    }
    if (count && regions.empty()) return S_OK;
    NativeView views[2];
    for (UINT plane = 0; plane < planes; ++plane) {
        auto format = static_cast<DXGI_FORMAT>(desc.format);
        if (format == DXGI_FORMAT_NV12) format = plane ? DXGI_FORMAT_R8G8_UINT : DXGI_FORMAT_R8_UINT;
        else if (format == DXGI_FORMAT_P010) format = plane ? DXGI_FORMAT_R16G16_UINT : DXGI_FORMAT_R16_UINT;
        auto &view = views[plane];
        view.resource = res;
        view.description = baseView(ViewKind::RenderTarget, res, D3D10DDIRESOURCE_TEXTURE2D, format);
        view.description.firstSlice = surface.slice;
        view.description.plane = plane;
        const auto status = view.resolve();
        if (FAILED(status)) return status;
    }
    const auto status = device.keep(res);
    if (FAILED(status)) return status;
    device.commands.ClearRenderTargetView(views[0].record.view[0], color, static_cast<UINT>(regions.size()), regions.data());
    if (planes > 1) {
        for (auto &rect : regions)
            rect = {rect.left / 2, rect.top / 2, (rect.right + 1) / 2, (rect.bottom + 1) / 2};
        const FLOAT chroma[]{color[1], color[2], 0, 0};
        device.commands.ClearRenderTargetView(views[1].record.view[0], chroma, static_cast<UINT>(regions.size()), regions.data());
    }
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void APIENTRY discard(D3D10DDI_HDEVICE h, D3D11DDI_HANDLETYPE type, void *handle,
    const D3D10_DDI_RECT *rects, UINT count)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!handle || (count && !rects)) return device.error(E_INVALIDARG);
    if (type == D3D10DDI_HT_RESOURCE) {
        if (!resource(device, D3D10DDI_HRESOURCE{handle})) device.error(E_INVALIDARG);
    } else if (type == D3D10DDI_HT_RENDERTARGETVIEW || type == D3D10DDI_HT_DEPTHSTENCILVIEW ||
        type == D3D10DDI_HT_SHADERRESOURCEVIEW || type == D3D11DDI_HT_UNORDEREDACCESSVIEW) {
        const auto &view = *static_cast<const View *>(handle);
        if (!view || !view->resource || &view->resource->device != &device) device.error(E_INVALIDARG);
    } else device.error(E_INVALIDARG);
}

void APIENTRY clearView(D3D10DDI_HDEVICE h, D3D11DDI_HANDLETYPE type, void *handle,
    const FLOAT color[4], const D3D10_DDI_RECT *rects, UINT count)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!handle || !color || (count && !rects)) return device.error(E_INVALIDARG);
    if (type == D3D10DDI_HT_RENDERTARGETVIEW || type == D3D10DDI_HT_DEPTHSTENCILVIEW) {
        const auto &view = *static_cast<const View *>(handle);
        return device.error(recordClear(device, view, color, D3D12_CLEAR_FLAG_DEPTH, color[0], 0, count, rects));
    }
    if (type == D3D11DDI_HT_UNORDEREDACCESSVIEW) {
        const auto &view = *static_cast<const View *>(handle);
        return device.error(device.graphics->clearUav(view, color, CommandOpcode::ClearUnorderedAccessViewFloat, count, rects));
    }
    if (type == D3D11_1DDI_HT_VIDEODECODEROUTPUTVIEW || type == D3D11_1DDI_HT_VIDEOPROCESSORINPUTVIEW ||
        type == D3D11_1DDI_HT_VIDEOPROCESSOROUTPUTVIEW)
        return device.error(clearVideoView(device, *static_cast<const VideoSurface *>(handle), color, rects, count));
    device.error(E_NOTIMPL);
}

template<class T, CommandOpcode Opcode> void APIENTRY clearUAV(D3D10DDI_HDEVICE h,
    D3D11DDI_HUNORDEREDACCESSVIEW view, const T values[4])
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.error(device.graphics->clearUav(handleValue<View>(view), values, Opcode));
}

void APIENTRY clearRTV(D3D10DDI_HDEVICE h, D3D10DDI_HRENDERTARGETVIEW view, FLOAT color[4])
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.error(recordClear(device, handleValue<View>(view), color, 0, 0, 0));
}

void APIENTRY clearDSV(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILVIEW view, UINT flags, FLOAT depth, UINT8 stencil)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.error(recordClear(device, handleValue<View>(view), nullptr, flags, depth, stencil));
}

void APIENTRY drawInstanced(D3D10DDI_HDEVICE h, UINT vertices, UINT instances, UINT start, UINT firstInstance)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!vertices || !instances) return;
    try {
        const auto status = device.graphics->prepare(false);
        if (FAILED(status)) return device.error(status);
        device.commands.DrawInstanced(vertices, instances, start, firstInstance);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

void APIENTRY draw(D3D10DDI_HDEVICE h, UINT count, UINT start)
{
    drawInstanced(h, count, 1, start, 0);
}

void APIENTRY drawIndexedInstanced(D3D10DDI_HDEVICE h, UINT indices, UINT instances, UINT start, INT base, UINT firstInstance)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!indices || !instances) return;
    try {
        const auto status = device.graphics->prepare(false, start, indices);
        if (FAILED(status)) return device.error(status);
        device.commands.DrawIndexedInstanced(indices, instances, start, base, firstInstance);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

void APIENTRY drawIndexed(D3D10DDI_HDEVICE h, UINT count, UINT start, INT base)
{
    drawIndexedInstanced(h, count, 1, start, base, 0);
}

void APIENTRY drawAuto(D3D10DDI_HDEVICE h)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto &binding = device.graphics->vertices[0];
    const auto &res = binding.resource;
    if (!res || !res->buffer() || res->mapActive() ||
        !(res->bindFlags & D3D10_DDI_BIND_STREAM_OUTPUT)) return device.error(E_INVALIDARG);
    if (!res->streamCounter.object || !binding.stride || binding.offset >= res->description.width) return;
    try {
        auto status = device.graphics->prepare(false);
        if (SUCCEEDED(status)) status = device.keep(res);
        if (FAILED(status)) return device.error(status);
        auto &command = device.commands.reserveCommand<DrawAutoCommand>(CommandOpcode::DrawAuto);
        command.buffer = res->identity;
        command.counter = res->streamCounter.object;
        command.offset = binding.offset;
        command.stride = binding.stride;
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

template<D3D12_INDIRECT_ARGUMENT_TYPE Action, class Arguments>
void APIENTRY executeIndirect(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE buffer, UINT offset)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = resource(device, buffer);
    if (!res || !res->buffer() || res->mapActive() || (offset & 3) || offset > res->description.width ||
        sizeof(Arguments) > res->description.width - offset) return device.error(E_INVALIDARG);
    try {
        auto status = device.graphics->prepare(Action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH);
        if (SUCCEEDED(status)) status = device.keep(res);
        if (FAILED(status)) return device.error(status);
        auto &packet = device.commands.reserveCommand<ExecuteIndirectCommand>(CommandOpcode::ExecuteIndirect,
            sizeof(ExecuteIndirectCommand) + sizeof(IndirectArgument));
        packet.arguments = res->identity;
        packet.argumentOffset = offset;
        packet.maxCount = 1;
        packet.stride = sizeof(Arguments);
        packet.argumentCount = 1;
        const IndirectArgument argument{Action,0,0,0};
        std::memcpy(&packet + 1, &argument, sizeof(argument));
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

void APIENTRY dispatch(D3D10DDI_HDEVICE h, UINT x, UINT y, UINT z)
{
    auto &device = deviceFrom(h);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!x || !y || !z) return;
    try {
        const auto status = device.graphics->prepare(true);
        if (FAILED(status)) return device.error(status);
        device.commands.Dispatch(x, y, z);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

}

NativeShader::~NativeShader()
{
    if (identity) device.transport.release(identity);
}

HRESULT NativeView::resolve()
{
    if (!resource || !resource->identity) return E_INVALIDARG;
    const auto minLOD = description.kind == ViewKind::ShaderResource ? resource->minLOD : 0.0f;
    if (generation == resource->generation && description.minLOD == minLOD) return S_OK;
    description.minLOD = minLOD;
    description.resource = resource->identity;
    auto &transport = resource->device.transport;
    if (!counter && !resource->viewRecords && (resource->usage == D3D10_DDI_USAGE_DYNAMIC || resource->allocation)) {
        try { resource->viewRecords = std::make_unique<ddi::ViewRecords>(); }
        catch (const std::bad_alloc &) {}
    }
    const auto status = !counter && resource->viewRecords ?
        ddi::createViewCached(transport, *resource->viewRecords, description, record) :
        transport.createView(description, record);
    generation = SUCCEEDED(status) ? resource->generation : UINT64_MAX;
    return status;
}

struct GraphicsState::DescriptorBatch {
    explicit DescriptorBatch(Device &owner) : device(owner) {}
    ~DescriptorBatch() {
        if (resources.mapped.object) device.transport.releaseMappedBuffer(resources.mapped);
        if (resources.sparseBacking.object) device.transport.releaseMappedBuffer(resources.sparseBacking);
        if (samplers.mapped.object) device.transport.releaseMappedBuffer(samplers.mapped);
    }
    void markWritten(UINT slot)
    {
        if (!written.empty() && written.back().first + written.back().count == slot)
            ++written.back().count;
        else
            written.push_back({slot, 1});
    }
    void reset()
    {
        for (const auto &range : written)
            ddi::clearResourceDescriptorRange(resources, range.first, range.count);
        written.clear();
        completion = 0;
        resourceUsed = samplerUsed = 0;
    }
    struct Range { UINT first, count; };
    std::vector<Range> written;
    Device &device;
    ddi::DescriptorHeap resources{}, samplers{};
    UINT resourceUsed = 0, samplerUsed = 0;
    UINT64 completion = 0;
};

GraphicsState::GraphicsState(Device &owner) : device(owner), blend(defaultBlend()), depth(defaultDepth()), raster(defaultRaster()) {}

GraphicsState::~GraphicsState()
{
    graphicsPipelines_.clear();
    for (const auto &entry : computePipelines_) device.transport.release(entry.second);
    for (const auto &entry : roots_) device.transport.release(entry.second.identity);
}

void GraphicsState::submitted(UINT64 completion)
{
    recorded_ = {};
    for (auto &batch : batches_)
        if (!batch->completion && (batch->resourceUsed || batch->samplerUsed)) batch->completion = completion;
}

HRESULT GraphicsState::root(bool compute, const RootBinding *&result)
{
    const auto count = compute ? 1u : static_cast<UINT>(graphicsStages.size());
    std::array<UINT, 7> key{};
    key[0] = compute;
    for (UINT i = 0; i != count; ++i) {
        const auto stage = compute ? ShaderStage::Compute : graphicsStages[i];
        const auto &shader = stages[stageIndex(stage)].shader;
        key[i + 1] = shader ? shader->interfaceLayout : 0;
    }
    if (const auto found = roots_.find(key); found != roots_.end()) { result = &found->second; return S_OK; }
    std::vector<RootParameterWire> parameters;
    std::vector<RootRangeWire> ranges;
    for (UINT i = 0; i != count; ++i) {
        const auto stage = compute ? ShaderStage::Compute : graphicsStages[i];
        const auto visible = visibility[stageIndex(stage)];
        const UINT first = static_cast<UINT>(ranges.size());
        const UINT interfaceLayout = key[i + 1];
        const UINT cbSlots = constantSlots + (interfaceLayout ? 1u : 0u);
        ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, cbSlots, 0, 0, 0, 0});
        ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, resourceSlots, 0, 0, 0, cbSlots});
        if (compute)
            ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_UAV, unorderedSlots, 0, 0, 0, cbSlots + resourceSlots});
        if (interfaceLayout) {
            ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, constantSlots, 0, 1, 0, 0});
            for (UINT space = 1; space < interfaceLayout; ++space)
                ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, resourceSlots, 0, space, 0, cbSlots});
        }
        parameters.push_back({D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, visible, first,
            static_cast<UINT>(ranges.size()) - first, 0, 0, 0, 0});
        parameters.push_back({D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, visible, static_cast<UINT>(ranges.size()),
            interfaceLayout ? 3u : 1u, 0, 0, 0, 0});
        ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, samplerSlots, 0, 0, 0, 0});
        if (interfaceLayout) {
            ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, samplerSlots, 0, 1, 0, 0});
            ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, samplerSlots, 0, 2, 0, 0});
        }
    }
    if (!compute) {
        parameters.push_back({D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, D3D12_SHADER_VISIBILITY_ALL,
            static_cast<UINT>(ranges.size()), 1, 0, 0, 0, 0});
        ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_UAV, unorderedSlots, 0, 0, 0, 0});
    }
    RootSignatureHeader header{static_cast<UINT>(parameters.size()), static_cast<UINT>(ranges.size()), 0,
        compute ? 0u : UINT(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT)};
    std::vector<std::byte> bytes(sizeof(header) + parameters.size() * sizeof(RootParameterWire) +
        ranges.size() * sizeof(RootRangeWire));
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + sizeof(header), parameters.data(), parameters.size() * sizeof(RootParameterWire));
    std::memcpy(bytes.data() + sizeof(header) + parameters.size() * sizeof(RootParameterWire),
        ranges.data(), ranges.size() * sizeof(RootRangeWire));
    RootBinding binding{};
    const auto status = device.transport.createRootSignature(bytes.data(), static_cast<UINT>(bytes.size()),
        binding.identity, &binding.metadata);
    if (SUCCEEDED(status)) {
        binding.wire = std::move(bytes);
        const auto identity = binding.identity;
        try { result = &roots_.emplace(key, std::move(binding)).first->second; }
        catch (const std::bad_alloc &) { device.transport.release(identity); return E_OUTOFMEMORY; }
    }
    return status;
}

HRESULT GraphicsState::reserveDescriptors(UINT resourceCount, UINT samplerCount, DescriptorBatch *&batch)
{
    UINT64 completed = 0;
    auto status = device.completedValue(completed);
    if (FAILED(status)) return status;
    batch = nullptr;
    for (auto &item : batches_) {
        if (item->completion && item->completion <= completed) item->reset();
        if (!item->completion && resourceCount <= item->resources.count - item->resourceUsed &&
            samplerCount <= item->samplers.count - item->samplerUsed) { batch = item.get(); break; }
    }
    if (!batch) {
        auto item = std::make_unique<DescriptorBatch>(device);
        constexpr UINT tableBatch = 16;
        const UINT resourceCapacity = (static_cast<UINT>(graphicsStages.size()) * (constantSlots + 1 + resourceSlots) + unorderedSlots) * tableBatch;
        const UINT samplerCapacity = static_cast<UINT>(graphicsStages.size()) * samplerSlots * tableBatch;
        status = ddi::initializeDescriptorHeapStorage(device.transport, D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            resourceCapacity, true, item->resources);
        if (SUCCEEDED(status)) status = ddi::initializeDescriptorHeapStorage(device.transport, D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER,
            samplerCapacity, true, item->samplers);
        if (FAILED(status)) return status;
        batch = item.get();
        batches_.push_back(std::move(item));
    }
    return S_OK;
}

HRESULT GraphicsState::clearUav(const View &view, const void *values, CommandOpcode opcode,
    UINT count, const D3D12_RECT *rects)
try {
    if (!view || !values || (count && !rects) || view->description.kind != ViewKind::UnorderedAccess ||
        &view->resource->device != &device) return E_INVALIDARG;
    auto status = view->resolve();
    if (SUCCEEDED(status)) status = device.keep(view->resource);
    if (SUCCEEDED(status) && view->counter) status = device.keep(view->counter);
    DescriptorBatch *batch = nullptr;
    if (SUCCEEDED(status)) status = reserveDescriptors(1, 0, batch);
    if (FAILED(status)) return status;
    const auto slot = batch->resourceUsed++;
    batch->markWritten(slot);
    const auto offset = UINT64(slot) * batch->resources.stride;
    status = ddi::writeNativeViewRecord(device.transport, batch->resources, slot, view->description, view->record,
        &view->resource->description);
    if (FAILED(status)) return status;
    view->resource->invalidateIndices();
    device.commands.ClearUnorderedAccessView(opcode, batch->resources.mapped.gpuAddress + offset,
        view->resource->identity, view->record.view, values, count, rects);
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT GraphicsState::descriptors(bool compute)
{
    const auto count = compute ? 1u : static_cast<UINT>(graphicsStages.size());
    UINT resourceCount = 0, samplerCount = 0;
    for (UINT i = 0; i != count; ++i) {
        const auto stage = compute ? ShaderStage::Compute : graphicsStages[i];
        const auto &shader = stages[stageIndex(stage)].shader;
        if (!shader && !uavSlots(stage)) continue;
        resourceCount += constantSlots + resourceSlots + uavSlots(stage);
        samplerCount += samplerSlots;
        if (shader && shader->interfaceLayout) ++resourceCount;
    }
    DescriptorBatch *batch = nullptr;
    auto status = reserveDescriptors(resourceCount, samplerCount, batch);
    if (FAILED(status)) return status;
    const std::array<ObjectId, 2> heaps{batch->resources.mapped.object, batch->samplers.mapped.object};
    if (recorded_.heaps != heaps) {
        device.commands.SetDescriptorHeaps(2, heaps.data());
        recorded_.heaps = heaps;
        recorded_.resourceStages = recorded_.samplerStages = 0;
        recorded_.emptyStages = 0;
    }
    for (UINT i = 0; i != count; ++i) {
        const auto stage = compute ? ShaderStage::Compute : graphicsStages[i];
        const auto &bindings = stages[stageIndex(stage)];
        const UINT mask = 1u << stageIndex(stage);
        if (!bindings.shader && !uavSlots(stage)) {
            if (!(recorded_.emptyStages & (1u << i))) {
                invalidateResources(mask);
                invalidateSamplers(mask);
                device.commands.SetGraphicsRootDescriptorTable(2 * i, 0);
                device.commands.SetGraphicsRootDescriptorTable(2 * i + 1, 0);
                recorded_.emptyStages |= 1u << i;
            }
            continue;
        }
        if (!compute) recorded_.emptyStages &= ~(1u << i);
        if (!(recorded_.samplerStages & mask)) {
            const UINT samplerBase = batch->samplerUsed;
            batch->samplerUsed += samplerSlots;
            for (UINT slot = 0; slot != samplerSlots; ++slot)
                ddi::writeNativeSamplerRecord(batch->samplers, samplerBase + slot, bindings.samplers[slot]);
            const auto address = batch->samplers.mapped.gpuAddress + UINT64(samplerBase) * batch->samplers.stride;
            if (compute) device.commands.SetComputeRootDescriptorTable(2 * i + 1, address);
            else device.commands.SetGraphicsRootDescriptorTable(2 * i + 1, address);
            recorded_.samplerStages |= mask;
        }
        if (recorded_.resourceStages & mask) continue;
        const UINT base = batch->resourceUsed;
        const UINT cbSlots = constantSlots + (bindings.shader && bindings.shader->interfaceLayout ? 1u : 0u);
        const UINT stageResources = cbSlots + resourceSlots + uavSlots(stage);
        batch->resourceUsed += stageResources;
        const auto stride = batch->resources.stride;
        auto *records = batch->resources.cpu() + UINT64(base) * stride;
        for (UINT slot = 0; slot != constantSlots; ++slot) {
            const auto &binding = bindings.constants[slot];
            if (!binding.resource) continue;
            const auto &resource = *binding.resource;
            const UINT64 offset = UINT64(binding.first) * 16;
            if (offset > resource.description.width || !resource.gpuAddress) return E_INVALIDARG;
            const UINT64 bytes = std::min<UINT64>(resource.description.width - offset, UINT64(binding.count) * 16);
            const std::uint64_t record[]{resource.gpuAddress + offset, 0, bytes};
            batch->markWritten(base + slot);
            std::memcpy(records + slot * stride, record, sizeof(record));
            status = device.keep(binding.resource);
            if (FAILED(status)) return status;
            binding.resource->descriptorStages |= mask;
        }
        if (cbSlots > constantSlots) {
            if (!bindings.interfaceData || !bindings.interfaceData->gpuAddress) return E_INVALIDARG;
            const std::uint64_t record[]{bindings.interfaceData->gpuAddress, 0, interfaceBytes};
            batch->markWritten(base + constantSlots);
            std::memcpy(records + constantSlots * stride, record, sizeof(record));
            status = device.keep(bindings.interfaceData);
            if (FAILED(status)) return status;
        }
        const auto publish = [&](const View &view, UINT slot) -> HRESULT {
            if (!view) return S_OK;
            auto result = view->resolve();
            if (SUCCEEDED(result)) result = device.keep(view->resource);
            if (SUCCEEDED(result) && view->counter) result = device.keep(view->counter);
            if (SUCCEEDED(result)) {
                batch->markWritten(base + slot);
                result = ddi::writeNativeViewRecord(device.transport, batch->resources, base + slot,
                    view->description, view->record, &view->resource->description);
            }
            if (SUCCEEDED(result)) view->resource->descriptorStages |= mask;
            return result;
        };
        for (UINT slot = 0; slot != resourceSlots; ++slot) {
            status = publish(bindings.views[slot], cbSlots + slot);
            if (FAILED(status)) return status;
        }
        for (UINT slot = 0; slot != uavSlots(stage); ++slot) {
            status = publish(bindings.uavs[slot], cbSlots + resourceSlots + slot);
            if (FAILED(status)) return status;
        }
        const auto resourceAddress = batch->resources.mapped.gpuAddress + UINT64(base) * stride;
        if (compute) {
            device.commands.SetComputeRootDescriptorTable(2 * i, resourceAddress);
        } else {
            device.commands.SetGraphicsRootDescriptorTable(2 * i, resourceAddress);
            if (stage == ShaderStage::Fragment)
                device.commands.SetGraphicsRootDescriptorTable(2 * count, resourceAddress + UINT64(cbSlots + resourceSlots) * stride);
        }
        recorded_.resourceStages |= mask;
    }
    return S_OK;
}

HRESULT GraphicsState::resolvePipelines()
{
    for (auto [build, command] : pendingPipelines_) {
        const auto status = build->resolve();
        if (FAILED(status)) return status;
        command->object = build->identity();
    }
    pendingPipelines_.clear();
    return S_OK;
}

HRESULT GraphicsState::pipeline(bool compute, const RootBinding &rootBinding, ObjectId &result,
    ddi::GraphicsPipelineBuild *&pending, UINT firstIndex, UINT indexCount)
{
    const auto rootIdentity = rootBinding.identity;
    if (compute) {
        const auto &shader = stages[stageIndex(ShaderStage::Compute)].shader;
        if (!shader) return E_INVALIDARG;
        const auto found = computePipelines_.find(shader->identity);
        if (found != computePipelines_.end()) { result = found->second; return S_OK; }
        auto status = ddi::publishComputePipelineShared(device.transport, shader->bytecode, rootIdentity,
            rootBinding.wire, rootBinding.metadata, result);
        if (SUCCEEDED(status)) {
            try { computePipelines_.emplace(shader->identity, result); }
            catch (const std::bad_alloc &) { device.transport.release(result); return E_OUTOFMEMORY; }
        }
        return status;
    }
    GraphicsPipelineDescription description{};
    description.root = rootIdentity;
    const auto shaderId = [&](ShaderStage stage) {
        const auto &shader = stages[stageIndex(stage)].shader;
        return shader ? shader->identity : ObjectId(0);
    };
    description.vertex = shaderId(ShaderStage::Vertex);
    description.fragment = shaderId(ShaderStage::Fragment);
    description.geometry = shaderId(ShaderStage::Geometry);
    description.hull = shaderId(ShaderStage::Hull);
    description.domain = shaderId(ShaderStage::Domain);
    if (!description.vertex) return E_INVALIDARG;
    if (topology == D3D_PRIMITIVE_TOPOLOGY_POINTLIST) description.topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    else if (topology == D3D_PRIMITIVE_TOPOLOGY_LINELIST || topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP ||
        topology == D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ || topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ)
        description.topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    else if (topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
        topology <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
        description.topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    else if (topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST || topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ||
        topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ || topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ)
        description.topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    else return E_INVALIDARG;
    const UINT64 indexStride = indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2;
    const bool restartFree = index.resource && (indexCount ?
        index.resource->restartFree(index.offset + indexStride * firstIndex, indexStride * indexCount, true) :
        index.resource->restartFree(0, index.resource->description.width, false) && !(index.offset & 1));
    const bool listRestart=(description.topology!=D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH||
        (description.geometry&&!description.hull&&!description.domain))&&
        device.transport.listPrimitiveRestartSupported() &&
        !restartFree;
    if (listRestart || topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP || topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP ||
        topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ || topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ)
        description.stripCut = indexFormat == DXGI_FORMAT_R16_UINT ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF :
            indexFormat == DXGI_FORMAT_R32_UINT ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF : 0;
    if(listRestart&&description.stripCut)description.pipelineFlags|=NativeListPrimitiveRestart;
    description.sampleCount = 1;
    bool sampleSet = false;
    const auto attachment = [&](const View &view) -> bool {
        if (!view) return true;
        const auto &resource = view->resource->description;
        if (sampleSet && (description.sampleCount != resource.sampleCount || description.sampleQuality != resource.sampleQuality))
            return false;
        description.sampleCount = resource.sampleCount;
        description.sampleQuality = resource.sampleQuality;
        sampleSet = true;
        return true;
    };
    description.colorCount = targetCount;
    for (UINT i = 0; i != targetCount; ++i) {
        if (!attachment(targets[i])) return E_INVALIDARG;
        if (targets[i]) description.colorFormats[i] = targets[i]->description.format;
    }
    if (!attachment(depthTarget)) return E_INVALIDARG;
    if (depthTarget) description.depthFormat = depthTarget->description.format;
    description.blend = blend;
    description.depth = depth;
    if (!depthTarget) description.depth.depthEnable = description.depth.stencilEnable = 0;
    description.raster = raster;
    description.sampleMask = sampleSet ? sampleMask : UINT_MAX;
    description.elementCount = layout.count;
    std::copy_n(layout.elements, layout.count, description.elements);
    const auto &fragment = stages[stageIndex(ShaderStage::Fragment)].shader;
    if (fragment) description.fragmentOutputMask = fragment->outputMask;
    const auto &geometry = stages[stageIndex(ShaderStage::Geometry)].shader;
    if (geometry) description.streamOutput = geometry->streamOutput;
    ddi::projectStreamOutputRasterization(description, bool(fragment), true);
    const bool adjacency = (!geometry||!geometry->identity) && topology >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ &&
        topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
    const bool streamStrip=geometry&&!geometry->identity&&description.streamOutput.count&&
        description.streamOutput.rasterizedStream!=UINT32_MAX&&
        (topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP||topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    const bool passthrough=(adjacency||streamStrip)&&!description.hull&&!description.domain;
    if (passthrough) description.pipelineFlags |= NativeVertexPassthroughGeometry;
    if (!passthrough&&!description.fragment&&!description.geometry&&!description.hull&&!description.domain&&
        !description.streamOutput.count&&!depth.depthEnable&&!depth.stencilEnable&&device.transport.vertexRasterDisabledSupported())
        description.pipelineFlags |= NativeVertexRasterDisabled;
    const std::uint64_t scalarUavSlots=description.fragment&&description.sampleCount>1&&
        (description.depth.depthEnable||description.depth.stencilEnable)?
        stages[stageIndex(ShaderStage::Fragment)].scalarIntegerUavSlots:0;
    GraphicsPipelineKey key{};
    std::memcpy(key.data(), &description, sizeof(description));
    std::memcpy(key.data()+sizeof(description), &scalarUavSlots, sizeof(scalarUavSlots));
    key[sizeof(description)+sizeof(scalarUavSlots)]=std::byte(adjacency);
    for (const auto stage : graphicsStages) {
        const auto &bindings = stages[stageIndex(stage)];
        if (!bindings.shader || !device.transport.customBorderSupported()) continue;
        if (std::any_of(bindings.samplers.begin(), bindings.samplers.end(), [](const auto &sampler) {
            return (sampler.borderFlags & (SamplerMetadataCustomBorder | SamplerMetadataComparisonBorder |
                SamplerMetadataPointMipReduction)) != 0;
        })) continue;
        if (std::any_of(bindings.views.begin(), bindings.views.end(), [](const auto &view) {
            return view && view->resource && view->resource->minLOD != 0;
        })) continue;
        key.back() |= std::byte(1u << stageIndex(stage));
    }
    const auto found = graphicsPipelines_.find(key);
    if (found != graphicsPipelines_.end()) {
        result = found->second.identity();
        if (!result) pending = &found->second;
        return S_OK;
    }
    if (!layout.count) ddi::shaderNullInputLayout(stages[stageIndex(ShaderStage::Vertex)].shader->bytecode, description);
    std::array<ddi::PipelineShaderInput,8> inputs{};
    for (const auto stage : graphicsStages) {
        const auto &shader = stages[stageIndex(stage)].shader;
        if (shader) inputs[stageIndex(stage)] = {&shader->bytecode, !shader->identity,
            shader->streamSource.empty() ? nullptr : &shader->streamSource,
            (key.back() & std::byte(1u << stageIndex(stage))) != std::byte{}, shader};
    }
    std::vector<std::uint8_t> typedUavFragment;
    auto &pixel=inputs[stageIndex(ShaderStage::Fragment)];
    if(scalarUavSlots&&pixel.bytecode&&ddi::shaderEarlyTypedUavStoresVariant(*pixel.bytecode,scalarUavSlots,typedUavFragment)){
        description.fragment=0;
        pixel={&typedUavFragment,false};
    }
    if (!description.geometry && !description.hull && !description.domain && !description.streamOutput.count &&
        !passthrough && device.transport.asyncRenderPipelineSupported())
        description.pipelineFlags |= NativeAsyncRenderPipeline;
    auto entry = graphicsPipelines_.try_emplace(key, device.transport).first;
    try {
        const auto status = entry->second.start(description, rootBinding.wire, rootBinding.metadata, inputs, adjacency);
        if (FAILED(status)) {
            graphicsPipelines_.erase(entry);
            return status;
        }
    } catch (...) {
        graphicsPipelines_.erase(entry);
        throw;
    }
    result = entry->second.identity();
    if (!result) pending = &entry->second;
    return S_OK;
}

HRESULT GraphicsState::rasterBindings()
{
    std::array<ObjectId, 8> identities{};
    for (UINT i = 0; i != targetCount; ++i) {
        if (!targets[i]) continue;
        auto status = targets[i]->resolve();
        if (SUCCEEDED(status)) status = device.keep(targets[i]->resource);
        if (FAILED(status)) return status;
        identities[i] = targets[i]->record.view[0];
    }
    ObjectId depthIdentity = 0;
    UINT depthAccess = 0;
    if (depthTarget) {
        auto status = depthTarget->resolve();
        if (SUCCEEDED(status)) status = device.keep(depthTarget->resource);
        if (FAILED(status)) return status;
        depthIdentity = depthTarget->record.view[0];
        depthAccess = RenderDepth;
        if (depthTarget->description.flags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH) depthAccess |= RenderReadOnlyDepth;
        if (depthTarget->description.format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
            depthTarget->description.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
            depthAccess |= RenderStencil;
            if (depthTarget->description.flags & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL) depthAccess |= RenderReadOnlyStencil;
        }
    }
    if (!recorded_.raster || recorded_.targetCount != targetCount || recorded_.targets != identities ||
        recorded_.depth != depthIdentity || recorded_.depthAccess != depthAccess) {
        auto &attachment = device.commands.reserveCommand<RenderTargetsCommand>(CommandOpcode::OMSetRenderTargets,
            sizeof(RenderTargetsCommand) + targetCount * sizeof(ObjectId));
        attachment.depth = depthIdentity;
        attachment.hasDepth = depthTarget != nullptr;
        attachment.count = targetCount;
        attachment.present = TRUE;
        attachment.depthAccess = depthAccess;
        std::memcpy(&attachment + 1, identities.data(), targetCount * sizeof(ObjectId));
        recorded_.targets = identities;
        recorded_.targetCount = targetCount;
        recorded_.depth = depthIdentity;
        recorded_.depthAccess = depthAccess;
    }
    const auto &geometry = stages[stageIndex(ShaderStage::Geometry)].shader;
    const auto &domain = stages[stageIndex(ShaderStage::Domain)].shader;
    const auto &vertex = stages[stageIndex(ShaderStage::Vertex)].shader;
    const auto &rasterShader = geometry && geometry->identity ? geometry : domain ? domain : vertex;
    const UINT rasterCount = rasterShader && rasterShader->writesViewportIndex ?
        static_cast<UINT>(viewports.size()) : viewportCount;
    std::array<D3D12_VIEWPORT, 16> nativeViewports{};
    std::copy_n(viewports.begin(), viewportCount, nativeViewports.begin());
    std::array<D3D12_RECT,16> rectangles{};
    for (UINT i = 0; i != viewportCount; ++i)
        rectangles[i] = raster.scissor ? (i < scissorCount ? scissors[i] : D3D12_RECT{}) :
            D3D12_RECT{D3D12_VIEWPORT_BOUNDS_MIN, D3D12_VIEWPORT_BOUNDS_MIN,
                D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX};
    const auto setRaster = [&](CommandOpcode opcode, const auto &values, auto &previous) {
        const auto bytes = rasterCount * sizeof(values[0]);
        if (!recorded_.raster || recorded_.rasterCount != rasterCount ||
            std::memcmp(previous.data(), values.data(), bytes)) {
            device.commands.SetRasterState(opcode, rasterCount, values.data());
            std::memcpy(previous.data(), values.data(), bytes);
        }
    };
    setRaster(CommandOpcode::RSSetViewports, nativeViewports, recorded_.viewports);
    setRaster(CommandOpcode::RSSetScissorRects, rectangles, recorded_.scissors);
    recorded_.rasterCount = rasterCount;
    if (!recorded_.raster || std::memcmp(recorded_.blendFactor, blendFactor, sizeof(blendFactor))) {
        auto &factor = device.commands.reserveCommand<BlendFactorCommand>(CommandOpcode::BlendFactor);
        std::memcpy(factor.factor, blendFactor, sizeof(blendFactor));
        std::memcpy(recorded_.blendFactor, blendFactor, sizeof(blendFactor));
    }
    if (!recorded_.raster || recorded_.stencilRef != stencilRef) {
        device.commands.OMSetStencilRef(stencilRef);
        recorded_.stencilRef = stencilRef;
    }
    if (!recorded_.raster || recorded_.topology != topology) {
        device.commands.IASetPrimitiveTopology(topology);
        recorded_.topology = topology;
    }
    std::array<D3D12_VERTEX_BUFFER_VIEW, VertexInputSlots> buffers{};
    UINT slots = 0;
    for (UINT i = 0; layout.count && i != vertices.size(); ++i) {
        const auto &binding = vertices[i];
        if (!binding.resource) continue;
        const auto &resource = *binding.resource;
        if (binding.offset >= resource.description.width ||
            resource.description.width - binding.offset < layout.minimumElementBytes[i]) continue;
        if (!resource.gpuAddress || resource.description.width - binding.offset > UINT_MAX) return E_INVALIDARG;
        buffers[i] = {resource.gpuAddress + binding.offset, static_cast<UINT>(resource.description.width - binding.offset), binding.stride};
        slots = i + 1;
        const auto status = device.keep(binding.resource);
        if (FAILED(status)) return status;
    }
    const auto vertexCount = std::max(slots, recorded_.slots);
    const auto vertexBytes = vertexCount * sizeof(buffers[0]);
    if (std::memcmp(recorded_.vertices.data(), buffers.data(), vertexBytes)) {
        device.commands.IASetVertexBuffers(0, vertexCount, buffers.data());
        std::memcpy(recorded_.vertices.data(), buffers.data(), vertexBytes);
        recorded_.slots = slots;
    }
    if (std::any_of(streamTargets.begin(), streamTargets.end(), [](const auto &res) { return bool(res); })) {
        std::array<StreamOutputView, D3D11_SO_BUFFER_SLOT_COUNT> output{};
        for (UINT i = 0; i != streamTargets.size(); ++i) {
            const auto &res = streamTargets[i];
            if (!res) continue;
            if (!res->streamCounter.object || !res->streamCounter.gpuAddress) return E_UNEXPECTED;
            auto status = device.keep(res);
            if (FAILED(status)) return status;
            output[i] = {res->gpuAddress, res->description.width, res->streamCounter.gpuAddress};
        }
        auto &packet = device.commands.reserveCommand<StreamOutputTargetsCommand>(CommandOpcode::StreamOutputTargets,
            sizeof(StreamOutputTargetsCommand) + sizeof(output));
        packet.count = static_cast<UINT>(output.size());
        packet.present = TRUE;
        std::memcpy(&packet + 1, output.data(), sizeof(output));
        recorded_.streamOutput = true;
    } else if (!recorded_.raster || recorded_.streamOutput) {
        auto &packet = device.commands.reserveCommand<StreamOutputTargetsCommand>(CommandOpcode::StreamOutputTargets);
        packet.count = static_cast<UINT>(streamTargets.size());
        recorded_.streamOutput = false;
    }
    D3D12_INDEX_BUFFER_VIEW view{};
    if (index.resource) {
        const auto &resource = *index.resource;
        if (index.offset >= resource.description.width) view = {0, 0, indexFormat};
        else {
            if (!resource.gpuAddress || resource.description.width - index.offset > UINT_MAX) return E_INVALIDARG;
            view = {resource.gpuAddress + index.offset, static_cast<UINT>(resource.description.width - index.offset), indexFormat};
            const auto status = device.keep(index.resource);
            if (FAILED(status)) return status;
        }
    }
    const UINT version = index.resource && !index.resource->indexWriters ? index.resource->indexVersion : 0;
    if (!recorded_.raster || recorded_.indexed != bool(index.resource) || recorded_.indexVersion != version ||
        std::memcmp(&view, &recorded_.index, sizeof(view))) {
        auto &packet = device.commands.reserveCommand<IndexBufferCommand>(CommandOpcode::IASetIndexBuffer);
        packet.present = index.resource != nullptr;
        packet.contentVersion = version;
        recorded_.indexVersion = version;
        packet.view = view;
        recorded_.index = view;
        recorded_.indexed = index.resource != nullptr;
    }
    recorded_.raster = true;
    return S_OK;
}

HRESULT GraphicsState::prepare(bool compute, UINT firstIndex, UINT indexCount)
{
    if (recorded_.operations > 512) {
        bool changed = compute != recorded_.compute;
        if (!compute && !changed) {
            changed = recorded_.targetCount != targetCount ||
                recorded_.depth != (depthTarget ? depthTarget->record.view[0] : 0);
            for (UINT i = 0; !changed && i != targetCount; ++i)
                changed = recorded_.targets[i] != (targets[i] ? targets[i]->record.view[0] : 0);
        }
        if (changed) {
            const auto status = device.flush();
            if (FAILED(status)) return status;
        }
    }
    const RootBinding *rootBinding = nullptr;
    ObjectId pipelineIdentity = 0;
    ddi::GraphicsPipelineBuild *pending = nullptr;
    auto status = root(compute, rootBinding);
    if (SUCCEEDED(status)) status = pipeline(compute, *rootBinding, pipelineIdentity, pending, firstIndex, indexCount);
    if (FAILED(status)) return status;
    const auto rootIdentity = rootBinding->identity;
    if (recorded_.pipeline != pipelineIdentity || recorded_.pending != pending) {
        if (pending) pendingPipelines_.emplace_back(pending, nullptr);
        try {
            auto &command = device.commands.SetPipelineState(pipelineIdentity);
            if (pending) pendingPipelines_.back().second = &command;
        } catch (...) {
            if (pending) pendingPipelines_.pop_back();
            throw;
        }
        recorded_.pending = pending;
        recorded_.pipeline = pipelineIdentity;
    }
    if (compute && recorded_.computeRoot != rootIdentity) {
        device.commands.SetComputeRootSignature(rootIdentity);
        recorded_.computeRoot = rootIdentity;
        invalidateResources(1u << stageIndex(ShaderStage::Compute));
        invalidateSamplers(1u << stageIndex(ShaderStage::Compute));
    } else if (!compute && recorded_.graphicsRoot != rootIdentity) {
        device.commands.SetGraphicsRootSignature(rootIdentity);
        recorded_.graphicsRoot = rootIdentity;
        recorded_.emptyStages = 0;
        invalidateResources(~(1u << stageIndex(ShaderStage::Compute)));
        invalidateSamplers(~(1u << stageIndex(ShaderStage::Compute)));
    }
    status = descriptors(compute);
    if (SUCCEEDED(status) && !compute) status = rasterBindings();
    if (SUCCEEDED(status)) {
        recorded_.compute = compute;
        ++recorded_.operations;
    }
    return status;
}

void fillGraphicsFunctions(D3DWDDM2_6DDI_DEVICEFUNCS &table)
{
    table.pfnCalcPrivateShaderSize = shaderSize;
    table.pfnCalcPrivateTessellationShaderSize = tessellationSize;
    table.pfnCreateVertexShader = createStandardShader<ShaderStage::Vertex>;
    table.pfnCreatePixelShader = createStandardShader<ShaderStage::Fragment>;
    table.pfnCreateGeometryShader = createStandardShader<ShaderStage::Geometry>;
    table.pfnCalcPrivateGeometryShaderWithStreamOutput = streamShaderSize;
    table.pfnCreateGeometryShaderWithStreamOutput = createStreamShader;
    table.pfnCreateHullShader = createTessellationShader<ShaderStage::Hull>;
    table.pfnCreateDomainShader = createTessellationShader<ShaderStage::Domain>;
    table.pfnCreateComputeShader = createComputeShader;
    table.pfnDestroyShader = destroyState<Shader, D3D10DDI_HSHADER>;
    table.pfnVsSetShader = bindShader<ShaderStage::Vertex>;
    table.pfnVsSetShaderWithIfaces = bindShaderWithIfaces<ShaderStage::Vertex>;
    table.pfnPsSetShader = bindShader<ShaderStage::Fragment>;
    table.pfnPsSetShaderWithIfaces = bindShaderWithIfaces<ShaderStage::Fragment>;
    table.pfnGsSetShader = bindShader<ShaderStage::Geometry>;
    table.pfnGsSetShaderWithIfaces = bindShaderWithIfaces<ShaderStage::Geometry>;
    table.pfnHsSetShader = bindShader<ShaderStage::Hull>;
    table.pfnHsSetShaderWithIfaces = bindShaderWithIfaces<ShaderStage::Hull>;
    table.pfnDsSetShader = bindShader<ShaderStage::Domain>;
    table.pfnDsSetShaderWithIfaces = bindShaderWithIfaces<ShaderStage::Domain>;
    table.pfnCsSetShader = bindShader<ShaderStage::Compute>;
    table.pfnCsSetShaderWithIfaces = bindShaderWithIfaces<ShaderStage::Compute>;
    table.pfnCalcPrivateShaderResourceViewSize = stateSize<View, D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW>;
    table.pfnCreateShaderResourceView = createSRV;
    table.pfnDestroyShaderResourceView = destroyState<View, D3D10DDI_HSHADERRESOURCEVIEW>;
    table.pfnCalcPrivateUnorderedAccessViewSize = stateSize<View, D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW>;
    table.pfnCreateUnorderedAccessView = createUAV;
    table.pfnDestroyUnorderedAccessView = destroyState<View, D3D11DDI_HUNORDEREDACCESSVIEW>;
    table.pfnCsSetUnorderedAccessViews = bindComputeUavs;
    table.pfnCopyStructureCount = copyStructureCount;
    table.pfnClearUnorderedAccessViewUint = clearUAV<UINT, CommandOpcode::ClearUnorderedAccessViewUint>;
    table.pfnClearUnorderedAccessViewFloat = clearUAV<FLOAT, CommandOpcode::ClearUnorderedAccessViewFloat>;
    table.pfnCalcPrivateRenderTargetViewSize = stateSize<View, D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW>;
    table.pfnCreateRenderTargetView = createRTV;
    table.pfnDestroyRenderTargetView = destroyState<View, D3D10DDI_HRENDERTARGETVIEW>;
    table.pfnCalcPrivateDepthStencilViewSize = stateSize<View, D3D11DDIARG_CREATEDEPTHSTENCILVIEW>;
    table.pfnCreateDepthStencilView = createDSV;
    table.pfnDestroyDepthStencilView = destroyState<View, D3D10DDI_HDEPTHSTENCILVIEW>;
    table.pfnCalcPrivateSamplerSize = stateSize<NativeSampler, D3D10_DDI_SAMPLER_DESC>;
    table.pfnCreateSampler = createSampler;
    table.pfnDestroySampler = destroyState<NativeSampler, D3D10DDI_HSAMPLER>;
    table.pfnShaderResourceViewReadAfterWriteHazard = shaderViewReadAfterWrite;
    table.pfnResourceReadAfterWriteHazard = resourceReadAfterWrite;
    table.pfnVsSetShaderResources = bindViews<ShaderStage::Vertex>;
    table.pfnPsSetShaderResources = bindViews<ShaderStage::Fragment>;
    table.pfnGsSetShaderResources = bindViews<ShaderStage::Geometry>;
    table.pfnHsSetShaderResources = bindViews<ShaderStage::Hull>;
    table.pfnDsSetShaderResources = bindViews<ShaderStage::Domain>;
    table.pfnCsSetShaderResources = bindViews<ShaderStage::Compute>;
    table.pfnVsSetConstantBuffers = bindConstants<ShaderStage::Vertex>;
    table.pfnPsSetConstantBuffers = bindConstants<ShaderStage::Fragment>;
    table.pfnGsSetConstantBuffers = bindConstants<ShaderStage::Geometry>;
    table.pfnHsSetConstantBuffers = bindConstants<ShaderStage::Hull>;
    table.pfnDsSetConstantBuffers = bindConstants<ShaderStage::Domain>;
    table.pfnCsSetConstantBuffers = bindConstants<ShaderStage::Compute>;
    table.pfnVsSetSamplers = bindSamplers<ShaderStage::Vertex>;
    table.pfnPsSetSamplers = bindSamplers<ShaderStage::Fragment>;
    table.pfnGsSetSamplers = bindSamplers<ShaderStage::Geometry>;
    table.pfnHsSetSamplers = bindSamplers<ShaderStage::Hull>;
    table.pfnDsSetSamplers = bindSamplers<ShaderStage::Domain>;
    table.pfnCsSetSamplers = bindSamplers<ShaderStage::Compute>;
    table.pfnCalcPrivateElementLayoutSize = stateSize<InputLayout, D3D10DDIARG_CREATEELEMENTLAYOUT>;
    table.pfnCreateElementLayout = createInputLayout;
    table.pfnDestroyElementLayout = destroyState<InputLayout, D3D10DDI_HELEMENTLAYOUT>;
    table.pfnIaSetInputLayout = bindInputLayout;
    table.pfnIaSetTopology = bindTopology;
    table.pfnIaSetVertexBuffers = bindVertices;
    table.pfnIaSetIndexBuffer = bindIndex;
    table.pfnSoSetTargets = bindStreamTargets;
    table.pfnCalcPrivateBlendStateSize = stateSize<BlendWire, D3D11_1_DDI_BLEND_DESC>;
    table.pfnCreateBlendState = createBlend;
    table.pfnDestroyBlendState = destroyState<BlendWire, D3D10DDI_HBLENDSTATE>;
    table.pfnSetBlendState = bindBlend;
    table.pfnCalcPrivateDepthStencilStateSize = stateSize<DepthStencilWire, D3D10_DDI_DEPTH_STENCIL_DESC>;
    table.pfnCreateDepthStencilState = createDepth;
    table.pfnDestroyDepthStencilState = destroyState<DepthStencilWire, D3D10DDI_HDEPTHSTENCILSTATE>;
    table.pfnSetDepthStencilState = bindDepth;
    table.pfnCalcPrivateRasterizerStateSize = stateSize<RasterizerWire, D3DWDDM2_0DDI_RASTERIZER_DESC>;
    table.pfnCreateRasterizerState = createRaster;
    table.pfnDestroyRasterizerState = destroyState<RasterizerWire, D3D10DDI_HRASTERIZERSTATE>;
    table.pfnSetRasterizerState = bindRaster;
    table.pfnSetViewports = bindViewports;
    table.pfnSetScissorRects = bindScissors;
    table.pfnSetRenderTargets = bindTargets;
    table.pfnClearRenderTargetView = clearRTV;
    table.pfnClearDepthStencilView = clearDSV;
    table.pfnClearView = clearView;
    table.pfnDiscard = discard;
    table.pfnGenMips = generateMips;
    table.pfnDraw = draw;
    table.pfnDrawAuto = drawAuto;
    table.pfnDrawInstanced = drawInstanced;
    table.pfnDrawIndexed = drawIndexed;
    table.pfnDrawIndexedInstanced = drawIndexedInstanced;
    table.pfnDrawInstancedIndirect = executeIndirect<D3D12_INDIRECT_ARGUMENT_TYPE_DRAW,D3D12_DRAW_ARGUMENTS>;
    table.pfnDrawIndexedInstancedIndirect = executeIndirect<D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED,D3D12_DRAW_INDEXED_ARGUMENTS>;
    table.pfnDispatchIndirect = executeIndirect<D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH,D3D12_DISPATCH_ARGUMENTS>;
    table.pfnDispatch = dispatch;
}

}
#endif
