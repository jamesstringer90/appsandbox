#include "../transport/command-stream.h"
#include "../transport/dxil-compiler.h"
#include "../transport/dxil-text.h"
#include "../transport/worker-graph.h"
#include "../transport/shader-cache.h"
#include "shader-cache-identity.h"
#include "spirv.h"
#include "vulkan-device.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <list>
#include <map>
#include <mutex>
#include <set>

namespace asb {
namespace {

using namespace dxil;
using Word = std::uint32_t;
using Words = std::vector<Word>;
using Text = std::string_view;

enum Op : Word {
    EmitMeshTasks = 5294, SetMeshOutputs = 5295,
    Undef = 1, Extension = 10, ExtInstImport = 11, ExtInst = 12, MemoryModel = 14, EntryPoint = 15, ExecutionMode = 16, Capability = 17,
    TypeVoid = 19, TypeBool = 20, TypeInt = 21, TypeFloat = 22, TypeVector = 23, TypeMatrix = 24,
    TypeImage = 25, TypeSampler = 26, TypeSampledImage = 27,
    TypeArray = 28, TypeRuntimeArray = 29, TypeStruct = 30, TypePointer = 32,
    TypeFunction = 33, ConstantTrue = 41, ConstantFalse = 42, Constant = 43, ConstantComposite = 44, ConstantNull = 46,
    SpecConstant = 50,
    Function = 54, FunctionParameter = 55, FunctionEnd = 56, FunctionCall = 57, Variable = 59,
    ImageTexelPointer = 60, Load = 61, Store = 62, AccessChain = 65, Decorate = 71, MemberDecorate = 72,
    VectorExtractDynamic = 77, VectorInsertDynamic = 78, CompositeConstruct = 80, CompositeExtract = 81,
    SampledImage = 86, ImageSampleImplicitLod = 87,
    ImageSampleExplicitLod = 88, ImageSampleDrefImplicitLod = 89, ImageSampleDrefExplicitLod = 90,
    ImageFetch = 95, ImageGather = 96, ImageDrefGather = 97, ImageRead = 98, ImageWrite = 99, ImageObject = 100,
    ImageSparseSampleImplicitLod = 305, ImageSparseTexelsResident = 316, ImageSparseRead = 320,
    ImageQuerySizeLod = 103, ImageQuerySize = 104, ImageQueryLod = 105, ImageQueryLevels = 106, ImageQuerySamples = 107,
    ConvertFToU = 109, ConvertFToS = 110, ConvertSToF = 111,
    ConvertUToF = 112, UConvert = 113, SConvert = 114, FConvert = 115, QuantizeToF16 = 116,
    Bitcast = 124, IAdd = 128, FAdd = 129, ISub = 130, FSub = 131,
    IMul = 132, FMul = 133, UDiv = 134, SDiv = 135, FDiv = 136, UMod = 137,
    SRem = 138, FRem = 140, Dot = 148, IAddCarry = 149, ISubBorrow = 150, UMulExtended = 151, SMulExtended = 152,
    IsNan = 156, IsInf = 157, LogicalEqual = 164, LogicalNotEqual = 165, LogicalOr = 166, LogicalAnd = 167, LogicalNot = 168,
    Select = 169, IEqual = 170, INotEqual = 171,
    UGreater = 172, SGreater = 173, UGreaterEqual = 174, SGreaterEqual = 175,
    ULess = 176, SLess = 177, ULessEqual = 178, SLessEqual = 179,
    FEqual = 180, FUnordEqual = 181, FNotEqual = 182, FUnordNotEqual = 183,
    FLess = 184, FUnordLess = 185, FGreater = 186, FUnordGreater = 187,
    FLessEqual = 188, FUnordLessEqual = 189, FGreaterEqual = 190, FUnordGreaterEqual = 191,
    BitFieldInsert = 201, BitFieldSExtract = 202, BitFieldUExtract = 203, BitReverse = 204, BitCount = 205,
    DPdx = 207, DPdy = 208, DPdxFine = 210, DPdyFine = 211, DPdxCoarse = 213, DPdyCoarse = 214,
    EmitVertex = 218, EndPrimitive = 219, EmitStreamVertex = 220, EndStreamPrimitive = 221,
    ControlBarrier = 224, MemoryBarrier = 225,
    AtomicLoad = 227, AtomicStore = 228, AtomicExchange = 229, AtomicCompareExchange = 230,
    AtomicIIncrement = 232, AtomicIDecrement = 233, AtomicIAdd = 234, AtomicSMin = 236, AtomicUMin = 237,
    AtomicSMax = 238, AtomicUMax = 239, AtomicAnd = 240, AtomicOr = 241, AtomicXor = 242,
    Phi = 245, LoopMerge = 246, SelectionMerge = 247, Branch = 249, BranchConditional = 250, Switch = 251,
    ShiftRightLogical = 194, ShiftRightArithmetic = 195, ShiftLeftLogical = 196,
    BitwiseOr = 197, BitwiseXor = 198, BitwiseAnd = 199, Label = 248, Kill = 252, Return = 253, ReturnValue = 254,
    GroupElect = 333, GroupAll = 334, GroupAny = 335, GroupAllEqual = 336, GroupBroadcastFirst = 338,
    GroupBallot = 339, GroupBallotBitCount = 342, GroupBallotFindLSB = 343,
    GroupShuffle = 345, GroupIAdd = 349, GroupFAdd = 350,
    GroupIMul = 351, GroupFMul = 352, GroupSMin = 353, GroupUMin = 354, GroupFMin = 355,
    GroupSMax = 356, GroupUMax = 357, GroupFMax = 358, GroupAnd = 359, GroupOr = 360, GroupXor = 361,
    GroupQuadBroadcast = 365, GroupQuadSwap = 366, GroupQuadAll = 5110, GroupQuadAny = 5111, GroupPartition = 5296,
    BeginInvocationInterlock = 5364, EndInvocationInterlock = 5365,
    DemoteToHelperInvocation = 5380, IsHelperInvocation = 5381,
    TypeAccelerationStructure = 5341, TypeRayQuery = 4472, RayQueryInitialize = 4473,
    RayQueryGenerateIntersection = 4475, RayQueryConfirmIntersection = 4476, RayQueryProceed = 4477,
    RayQueryIntersectionType = 4479, RayQueryTMin = 6016, RayQueryFlags = 6017, RayQueryIntersectionT = 6018,
    RayQueryInstanceCustomIndex = 6019, RayQueryInstanceId = 6020, RayQueryRecordOffset = 6021,
    RayQueryGeometryIndex = 6022, RayQueryPrimitiveIndex = 6023, RayQueryBarycentrics = 6024,
    RayQueryFrontFace = 6025, RayQueryCandidateAABBOpaque = 6026, RayQueryObjectDirection = 6027,
    RayQueryObjectOrigin = 6028, RayQueryWorldDirection = 6029, RayQueryWorldOrigin = 6030,
    RayQueryObjectToWorld = 6031, RayQueryWorldToObject = 6032,
    TraceRay = 4445, ExecuteCallable = 4446, IgnoreIntersection = 4448, TerminateRay = 4449, ReportIntersection = 5334,
};

struct Unsupported {
    UINT line;
    explicit Unsupported(UINT source = __builtin_LINE()) : line(source) {}
};

struct StageInfo {
    Text model;
    Word execution;
    D3D12_SHADER_VISIBILITY visibility;
};

constexpr StageInfo stages[] = {
    {"!\"vs\"", 0, D3D12_SHADER_VISIBILITY_VERTEX},
    {"!\"ps\"", 4, D3D12_SHADER_VISIBILITY_PIXEL},
    {"!\"cs\"", 5, D3D12_SHADER_VISIBILITY_ALL},
    {"!\"gs\"", 3, D3D12_SHADER_VISIBILITY_GEOMETRY},
    {"!\"hs\"", 1, D3D12_SHADER_VISIBILITY_HULL},
    {"!\"ds\"", 2, D3D12_SHADER_VISIBILITY_DOMAIN},
    {"!\"ms\"", 5365, D3D12_SHADER_VISIBILITY_MESH},
    {"!\"as\"", 5364, D3D12_SHADER_VISIBILITY_AMPLIFICATION},
};
constexpr auto RayStage = static_cast<ShaderStage>(std::size(stages));

void require(bool condition, UINT line = __builtin_LINE())
{
    if (!condition) throw Unsupported{line};
}

void emit(Words &section, Op op, std::initializer_list<Word> operands)
{
    section.push_back((Word(operands.size() + 1) << 16) | op);
    section.insert(section.end(), operands);
}

Text token(Text &line)
{
    line = trim(line);
    auto end = line.find_first_of(" \t,");
    auto part = line.substr(0, end);
    line = end == Text::npos ? Text{} : trim(line.substr(end + 1));
    return part;
}

Word integer(Text argument)
{
    Word value = 0;
    require(value32(argument, value) || value8(argument, value));
    return value;
}

class Compiler {
    const ModuleText &module;
    ShaderStage stage;
    Word firstBinding;
    const RootSignatureLayout &root;
    SpirvShader &output;
    const StreamOutputWire *streamOutput;
    Word sampleCount;
    bool dualSource;
    const SpirvShader *producer;
    Word packedTargets;
    Word rayKind = 0;
    const WorkGraphNodeDefinition *graphNode = nullptr;
    const RootSignatureLayout *localRoot = nullptr;
    Word shaderRecord = 0;
    StageInfo stageInfo() const
    {
        if (graphNode) return {"!\"lib\"", 5, D3D12_SHADER_VISIBILITY_ALL};
        if (rayKind) return {"!\"lib\"", 5313 + rayKind - state_object::rayGenerationKind, D3D12_SHADER_VISIBILITY_ALL};
        return stages[static_cast<Word>(stage)];
    }
    struct PackedOutput { Word variable, target, width; };
    std::vector<PackedOutput> packedOutputs;
    Word meshIndices = 0;
    bool workgroupStage() const
    {
        return stage == ShaderStage::Compute || stage == ShaderStage::Mesh || stage == ShaderStage::Amplification;
    }
    bool earlyFragmentTests = false;
    bool native16 = false;
    Word fragmentDepth = 0;
    Words decorations, types, globals, code;
    enum : Word { Void = 1, Uint, Float, Boolean, Vector3, Main, Signature, Sint, Uint64, Sint64, Double,
                  Uint16, Sint16, Half, FirstId };
    Word next = FirstId;
    Word scalarPointer = 0, push = 0, pushPointer = 0;
    std::map<Word, Word> storageBlocks;
    Word metadataVariable = 0, metadataIndex = 0, stripCutBias = 0;
    bool storageOffsets = false;
    bool compactArrays = false;
    Word texelLimit = 0;
    std::map<std::pair<Word, std::uint64_t>, Word> constants;
    std::map<Word, Word> builtins;
    struct Value {
        Word type, id;
    };
    using DescriptorKey = std::array<Word, 17>;
    struct Resource {
        Word kind, space, index, stride, parameter;
        bool constant;
        Word tableOffset = UINT32_MAX, component = 0, shape = 0, count = 1, logicalCount = 0;
        std::string indexOperand;
        bool hasCounter = false, ordered = false, coherent = false, comparisonSampler = false, unannotated = false;
        bool gatherComparison = false;
        Word imageFormat = 0;
        Word probeBytes = 0;
        bool local = false, relativeIndex = false;
        Word localRange = 1;

        Word metadataRegister() const { return space == descriptorMetadataSpace ? index : UINT32_MAX; }

        DescriptorKey key(bool counter = false, Word element = 0) const
        {
            return {parameter, tableOffset, kind, shape, component, count, counter, logicalCount, element,
                    coherent, comparisonSampler, gatherComparison, metadataRegister(), imageFormat, probeBytes, local, localRange};
        }
        bool multisampled() const { return shape == 3 || shape == 8; }
        bool integerTexelBuffer() const { return shape == 10 && (component == 4 || component == 5); }
        bool wideImage() const { return imageFormat == 40 || imageFormat == 41; }
        bool cube() const { return shape == 5 || shape == 9; }
        bool arrayed() const { return shape >= 6 && shape <= 9; }
        Word dimension() const
        {
            if (shape == 10) return 5;
            if (cube()) return 3;
            if (shape == 4) return 2;
            return shape == 1 || shape == 6 ? 0 : 1;
        }
        Word axes() const { return shape == 10 ? 1 : cube() ? 3 : dimension() + 1; }
        Word coordinates() const { return axes() + arrayed(); }
        Word sampleType() const { return component == 9 ? Float : component == 4 ? Sint : Uint; }
    };
    std::map<std::pair<Word, Word>, Resource> resources;
    std::map<std::string, Resource, std::less<>> libraryResources;
    std::map<std::string, Value, std::less<>> values;
    std::unordered_map<std::string, Resource> handles;
    std::unordered_map<std::string, Value> constantArrays;
    std::unordered_map<std::string, std::array<Value, 8>> vectors;
    struct Descriptor {
        Word variable = 0, offsetBinding = UINT32_MAX, updateCounter = 0, capacity = 0;
    };
    std::map<DescriptorKey, Descriptor> descriptors;
    std::map<Word, Word> imageAccess;
    std::map<Word, Word> sparseResultTypes;
    std::map<Text, Word> resultMasks;

    std::set<DescriptorKey> atomicImages, atomicBuffers64, comparisonBindings;
    std::map<std::array<Word, 5>, Word> imageTypes;
    std::map<std::pair<Word, Word>, Word> vectorTypes;
    Word samplerType = 0;
    Word accelerationType = 0, rayQueryType = 0, rayTransformType = 0;
    Word rayQueries = 0, queryFlagArray = 0, queryMaxima = 0, queryActive = 0;
    Word committedDistance = 0, proceedQuery = 0;
    Words queryFlags;
    std::map<Word, Word> sampledTypes;
    Word sampleOffsets = 0;
    Word integerPair = 0;
    Word discardFunction = 0;
    bool canDiscard = false;
    Word sampleIndex = 0, pixelCoverage = 0;
    Word glsl = 0;
    Word inputVertices = 0, inputMode = 0, outputMode = 0, rasterStream = 0;
    Word spacing = 0;
    std::string patchFunction;
    bool patchPhase = false;
    bool derivatives = false, computeQuads = false;
    bool preserveDenorms = false;
    std::set<Word> imageCapabilities;
    struct SignatureElement {
        Word type, pointer, variable, width, rows, vertices;
        Word firstRow = 0;
        bool arrayVariable = false;
        Word location = UINT32_MAX, component = 0, stream = 0;
        bool builtin = false;
        Word distanceOffset = UINT32_MAX;
        Word interpolation = UINT32_MAX;
        Word drawBase = 0;
    };
    struct CaptureCopy {
        const SignatureElement *source;
        Word index, destination;
    };
    std::vector<CaptureCopy> captureCopies;
    std::map<std::pair<Word, Word>, SignatureElement> signature;
    std::map<std::pair<Word, Word>, Word> pointers;
    std::map<std::pair<Word, Word>, Word> arrays;

    Word arrayType(Word type, Word count)
    {
        auto &array = arrays[{type, count}];
        if (!array) {
            array = id();
            emit(types, TypeArray, {array, type, constant(count)});
        }
        return array;
    }

    Word pointerType(Word type, Word storageClass)
    {
        auto &pointer = pointers[{type, storageClass}];
        if (!pointer) {
            pointer = id();
            emit(types, TypePointer, {pointer, storageClass, type});
        }
        return pointer;
    }

    void readGeometry(const std::string &key)
    {
        Fields state;
        require(!inputVertices && module.get(key, state) && state.size() == 5);
        output.geometryStreamMask = integer(state[2]);
        require(output.geometryStreamMask && output.geometryStreamMask <= 15 &&
                (output.geometryStreamMask == 1 || streamOutput));
        if (streamOutput && streamOutput->rasterizedStream != D3D12_SO_NO_RASTERIZED_STREAM)
            rasterStream = streamOutput->rasterizedStream;
        output.geometryInput = integer(state[0]);
        output.geometryCapability = true;
        output.geometryVertices = integer(state[1]);
        output.geometryInvocations = integer(state[4]);
        require(output.geometryVertices && output.geometryVertices <= 1024 &&
                output.geometryInvocations && output.geometryInvocations <= 32);
        switch (output.geometryInput) {
        case D3D_PRIMITIVE_POINT: inputMode = 19; inputVertices = 1; break;
        case D3D_PRIMITIVE_LINE: inputMode = 20; inputVertices = 2; break;
        case D3D_PRIMITIVE_LINE_ADJ: inputMode = 21; inputVertices = 4; break;
        case D3D_PRIMITIVE_TRIANGLE: inputMode = 22; inputVertices = 3; break;
        case D3D_PRIMITIVE_TRIANGLE_ADJ: inputMode = 23; inputVertices = 6; break;
        default: throw Unsupported{};
        }
        switch (integer(state[3])) {
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: outputMode = 27; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: outputMode = 28; break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: outputMode = 29; break;
        default: throw Unsupported{};
        }
        output.rasterVertices = outputMode - 26;
    }

    void readTessellation(const std::string &key)
    {
        Fields state;
        const bool hull = stage == ShaderStage::Hull;
        require(!inputVertices && module.get(key, state) && state.size() == (hull ? 7u : 2u));
        inputVertices = output.patchInput = integer(state[1]);
        require(inputVertices && inputVertices <= 32);
        output.tessellationDomain = integer(state[hull ? 3 : 0]);
        switch (output.tessellationDomain) {
        case D3D_TESSELLATOR_DOMAIN_TRI: inputMode = 22; break;
        case D3D_TESSELLATOR_DOMAIN_QUAD: inputMode = 24; break;
        case D3D_TESSELLATOR_DOMAIN_ISOLINE: inputMode = 25; break;
        default: throw Unsupported{};
        }
        if (!hull) return;
        patchFunction = state[0];
        output.patchOutput = integer(state[2]);
        require(output.patchOutput && output.patchOutput <= 32);
        switch (integer(state[4])) {
        case D3D_TESSELLATOR_PARTITIONING_INTEGER: spacing = 1; break;
        case D3D_TESSELLATOR_PARTITIONING_FRACTIONAL_EVEN: spacing = 2; break;
        case D3D_TESSELLATOR_PARTITIONING_FRACTIONAL_ODD: spacing = 3; break;
        default: throw Unsupported{};
        }
        const auto topology = integer(state[5]);
        outputMode = topology == D3D_TESSELLATOR_OUTPUT_TRIANGLE_CCW ? 5 : 4;
        switch (topology) {
        case D3D_TESSELLATOR_OUTPUT_POINT: output.tessellationPrimitive = D3D_PRIMITIVE_POINT; break;
        case D3D_TESSELLATOR_OUTPUT_LINE:
            require(output.tessellationDomain == D3D_TESSELLATOR_DOMAIN_ISOLINE);
            output.tessellationPrimitive = D3D_PRIMITIVE_LINE;
            break;
        case D3D_TESSELLATOR_OUTPUT_TRIANGLE_CW:
        case D3D_TESSELLATOR_OUTPUT_TRIANGLE_CCW:
            require(output.tessellationDomain != D3D_TESSELLATOR_DOMAIN_ISOLINE);
            output.tessellationPrimitive = D3D_PRIMITIVE_TRIANGLE;
            break;
        default: throw Unsupported{};
        }
    }

    Word coverageVariable(bool outputMask)
    {
        const Word storageClass = outputMask ? 3 : 1;
        Word variable = outputMask ? 0 : builtins[20];
        if (!variable) {
            variable = id();
            emit(globals, Variable, {pointerType(arrayType(Uint, 1), storageClass), variable, storageClass});
            emit(decorations, Decorate, {variable, 11, 20});
            if (!outputMask) {
                emit(decorations, Decorate, {variable, 14});
                builtins[20] = variable;
            }
        }
        return variable;
    }

    bool needsSampleReplay(const std::string &key) const
    {
        if (sampleCount < 2 || earlyFragmentTests || output.pixelInterlock || key == "null") return false;
        Fields groups;
        require(module.get(key, groups) && groups.size() == 3);
        for (Word side = 0; side < 2; ++side) {
            if (groups[side] == "null") continue;
            Fields elements;
            require(module.get(groups[side], elements) && elements.size() <= 128);
            for (const auto &element : elements) {
                Fields fields;
                require(module.get(element, fields) && fields.size() == 11);
                if (side ? integer(fields[3]) != 16 : integer(fields[5]) >= 6) return false;
            }
        }
        bool index = false, coverage = false;
        for (const auto &line : module.lines) {
            index |= line.find("call i32 @dx.op.sampleIndex.") != Text::npos;
            coverage |= line.find("call i32 @dx.op.coverage.") != Text::npos;
        }
        return index && coverage;
    }

    void readSignature(const std::string &key)
    {
        if (key == "null") return;
        std::set<Word> perVertexInputs;
        if (stage == ShaderStage::Fragment) {
            for (const auto &line : module.lines) {
                if (line.find("@dx.op.attributeAtVertex.") == Text::npos) continue;
                RawCall load;
                if (!rawCall(line, load)) continue;
                require(load.args.size() == 5 && integer(load.args[0]) == 137);
                perVertexInputs.insert(integer(load.args[1]));
            }
        }
        Fields groups;
        const bool mesh = stage == ShaderStage::Mesh;
        require(module.get(key, groups) && groups.size() == 3 && (mesh || groups[2] == "null" || output.patchInput));
        Word primitiveBase = 0;
        for (Word side = 0; side < groups.size(); ++side) {
            if (groups[side] == "null") continue;
            Fields elements;
            require(module.get(groups[side], elements) && elements.size() <= 128);
            const bool patch = !mesh && side == 2;
            const bool primitive = mesh && side == 2;
            const Word vertices = mesh && side ? (primitive ? output.meshPrimitives : output.meshVertices) :
                patch ? 0 : side ? output.patchOutput : inputVertices;
            const Word storageClass = primitive || side == 1 || (patch && stage == ShaderStage::Hull) ? 3 : 1;
            std::map<Word, SignatureElement *> distances[2];
            std::map<Word, SignatureElement *> isolines;
            std::map<std::array<Word, 3>, std::map<Word, SignatureElement *>> patchRows;
            for (const auto &element : elements) {
                Fields fields;
                require(module.get(element, fields) && fields.size() == 11);
                const auto rows = integer(fields[6]);
                require(rows && rows <= 32);
                const auto kind = integer(fields[3]), component = integer(fields[2]);
                const auto width = integer(fields[7]);
                auto location = integer(fields[8]);
                const auto interpolation = integer(fields[5]);
                const bool cull = primitive && kind == 30;
                require(width && width <= 4 && (component == 8 || component == 9 || (component >= 2 && component <= 5) ||
                        (cull && component == 1)));
                if (mesh && side) (primitive ? output.meshPrimitiveComponents : output.meshVertexComponents) += width * rows;
                const Word type = kind == 13 || cull ? Boolean : component == 8 || component == 9 ? Float :
                    (component == 2 || component == 4) && kind != 10 ? Sint : Uint;
                if (inputVertices && !side && kind == 10) continue;
                if (output.replaySamples && !side && kind == 12) continue;
                const auto keyId = std::make_pair(side, integer(fields[0]));
                if (stage == ShaderStage::Fragment && side && kind == 16 && location < 8 && (packedTargets & (1u << location))) {
                    require(rows == 1 && type == Float && !integer(fields[9]));
                    const auto variable = id(), target = id(), initial = id();
                    const auto vector = vectorType(Float, width);
                    emit(types, ConstantNull, {vector, initial});
                    emit(globals, Variable, {pointerType(vector, 6), variable, 6, initial});
                    emit(globals, Variable, {pointerType(Uint, 3), target, 3});
                    emit(decorations, Decorate, {target, 30, location});
                    SignatureElement record{Float, pointerType(Float, 6), variable, width == 1 ? 0u : width, 1, 0};
                    require(signature.emplace(keyId, record).second);
                    packedOutputs.push_back({variable, target, width});
                    continue;
                }
                if (stage == ShaderStage::Fragment && kind == 14) {
                    require(width == 1 && rows == 1 && type == Uint);
                    const auto variable = coverageVariable(side != 0);
                    SignatureElement record{Uint, pointerType(Uint, storageClass), variable, 0, 1, 0, 0, true};
                    require(signature.emplace(keyId, record).second);
                    continue;
                }
                if (patch && (kind == 25 || kind == 26)) {
                    Fields indices;
                    require(type == Float && width == 1 && module.get(fields[4], indices) && indices.size() == rows);
                    const bool isoline = kind == 25 && output.tessellationDomain == D3D_TESSELLATOR_DOMAIN_ISOLINE;
                    const auto first = isoline && rows == 2 ? 0u : integer(indices[0]);
                    const Word limit = kind == 25 ? output.tessellationDomain + 1 : output.tessellationDomain - 1;
                    require(rows <= limit && first <= limit - rows);
                    if (isoline && rows == 2) {
                        const auto density = integer(indices[0]);
                        require(density < 2 && integer(indices[1]) == 1 - density);
                    } else for (Word i = 1; i < rows; ++i) require(integer(indices[i]) == first + i);
                    const auto builtinId = kind == 25 ? 11u : 12u;
                    auto &variable = builtins[builtinId];
                    if (!variable) {
                        variable = id();
                        const auto array = arrayType(Float, kind == 25 ? 4 : 2);
                        emit(globals, Variable, {pointerType(array, storageClass), variable, storageClass});
                        emit(decorations, Decorate, {variable, 11, builtinId});
                        emit(decorations, Decorate, {variable, 15});
                    }
                    SignatureElement record{type, pointerType(type, storageClass), variable, 0, rows, 0, first, true};
                    const auto inserted = signature.emplace(keyId, record);
                    require(inserted.second);
                    if (isoline) require(isolines.emplace(location, &inserted.first->second).second);
                    continue;
                }
                if (patch && !kind) {
                    const auto start = integer(fields[9]);
                    require(location <= 32 - rows && start <= 4 - width);
                    SignatureElement record{type, pointerType(type, storageClass), 0, width == 1 ? 0u : width, rows, 0};
                    const auto inserted = signature.emplace(keyId, record);
                    require(inserted.second && patchRows[{type, width, start}].emplace(location, &inserted.first->second).second);
                    continue;
                }
                Word stream = 0;
                if (side == 1 && output.geometryStreamMask > 1) {
                    if (fields[10] != "null") {
                        Fields extensions;
                        require(module.get(fields[10], extensions) && !(extensions.size() & 1));
                        for (std::size_t i = 0; i < extensions.size(); i += 2)
                            if (!integer(extensions[i])) stream = integer(extensions[i + 1]);
                    }
                    require(stream < 4 && (output.geometryStreamMask & (1u << stream)));
                }
                if ((kind == 6 || kind == 7) && (!side || stream == rasterStream)) {
                    Fields indices;
                    require(!patch && type == Float && rows * width <= 8 &&
                            stage != (side ? ShaderStage::Fragment : ShaderStage::Vertex) &&
                            module.get(fields[4], indices) && indices.size() == rows);
                    const auto first = integer(indices[0]);
                    require(first <= UINT32_MAX - rows);
                    for (Word i = 1; i < rows; ++i) require(integer(indices[i]) == first + i);
                    SignatureElement record{type, pointerType(type, storageClass), 0, width == 1 ? 0u : width, rows, vertices};
                    record.builtin = true;
                    if (streamOutput && side) {
                        record.location = location;
                        record.component = integer(fields[9]);
                        record.stream = stream;
                    }
                    const auto inserted = signature.emplace(keyId, record);
                    require(inserted.second && distances[kind - 6].emplace(first, &inserted.first->second).second);
                    continue;
                }
                require(!kind || (!patch && rows == 1));
                const auto variable = id();
                if (side == 1 && output.geometryStreamMask > 1) emit(decorations, Decorate, {variable, 29, stream});
                bool perPrimitive = primitive || (producer && producer->meshVertices && !side && (kind == 4 || kind == 5 || kind == 10));
                const bool index = !side && stage == ShaderStage::Vertex && (kind == 1 || kind == 2);
                const bool perVertex = !side && !kind && perVertexInputs.count(keyId.second);
                const bool barycentric = !side && stage == ShaderStage::Fragment && kind == 28;
                const bool noPerspective = interpolation == 4 || interpolation == 5 || interpolation == 7;
                if (side == 1 && stream != rasterStream) {
                    require(stage == ShaderStage::Geometry);
                } else if (index) {
                    require(width == 1 && type != Float);
                    emit(decorations, Decorate, {variable, 11, kind == 1 ? 42u : 43u});
                } else if (kind == 3) {
                    require(type == Float && width == 4 && (mesh || inputVertices ||
                            (side ? stage == ShaderStage::Vertex : stage == ShaderStage::Fragment)));
                    emit(decorations, Decorate, {variable, 11, stage == ShaderStage::Fragment ? 15u : 0u});
                    if (stage == ShaderStage::Fragment) require(builtins.emplace(15, variable).second);
                } else if (barycentric) {
                    const auto builtinId = noPerspective ? 5287u : 5286u;
                    require(type == Float && width == 3 && interpolation >= 2 && builtins.emplace(builtinId, variable).second);
                    output.barycentrics = true;
                    emit(decorations, Decorate, {variable, 11, builtinId});
                } else if (!side && stage == ShaderStage::Fragment && kind == 12) {
                    require(width == 1 && type == Uint && builtins.emplace(18, variable).second);
                    output.sampleRateShading = true;
                    emit(decorations, Decorate, {variable, 11, 18});
                    emit(decorations, Decorate, {variable, 14});
                } else if (!side && stage == ShaderStage::Fragment && kind == 13) {
                    require(width == 1 && (component == 4 || component == 5) && builtins.emplace(17, variable).second);
                    emit(decorations, Decorate, {variable, 11, 17});
                    emit(decorations, Decorate, {variable, 14});
                } else if (side && stage == ShaderStage::Fragment && kind >= 17 && kind <= 19) {
                    require(width == 1 && type == Float && !fragmentDepth);
                    fragmentDepth = kind;
                    emit(decorations, Decorate, {variable, 11, 22});
                } else if (side && stage == ShaderStage::Fragment && kind == 20) {
                    require(width == 1 && type == Uint && !output.stencilExport);
                    output.stencilExport = true;
                    emit(decorations, Decorate, {variable, 11, 5014});
                } else if (cull) {
                    require(width == 1);
                    emit(decorations, Decorate, {variable, 11, 5299});
                } else if ((kind == 4 || kind == 5 || kind == 10) &&
                           (primitive || (side && stage == ShaderStage::Geometry) || (!side && stage == ShaderStage::Fragment) ||
                            (side && kind != 10 && (stage == ShaderStage::Vertex || stage == ShaderStage::Domain)))) {
                    require(type != Float && width == 1);
                    if (stage == ShaderStage::Vertex || stage == ShaderStage::Domain) {
                        if (kind == 4) output.outputLayer = true;
                        else output.outputViewportIndex = true;
                    } else if (!mesh && !(producer && producer->meshVertices)) output.geometryCapability = true;
                    if (kind == 5) output.multiViewport = true;
                    const auto builtinId = kind == 4 ? 9u : kind == 5 ? 10u : 7u;
                    emit(decorations, Decorate, {variable, 11, builtinId});
                    if (!side) {
                        require(builtins.emplace(builtinId, variable).second);
                        emit(decorations, Decorate, {variable, 14});
                    }
                } else {
                    auto start = integer(fields[9]);
                    const bool exports = side == 1 && (stage == ShaderStage::Vertex || stage == ShaderStage::Domain ||
                        stage == ShaderStage::Geometry || mesh);
                    if (!kind && (exports || primitive || (producer && !side))) {
                        Fields indices;
                        require(module.get(fields[4], indices) && indices.size() == rows);
                        if (mesh) {
                            require(location <= 32 - rows);
                            if (primitive) location += primitiveBase;
                            else primitiveBase = std::max(primitiveBase, location + rows);
                        }
                        for (Word i = 0; i < rows; ++i) {
                            const Word semanticIndex = integer(indices[i]);
                            if (side) {
                                output.varyings.push_back({fields[1], semanticIndex, location + i, start, primitive});
                                continue;
                            }
                            const auto &varyings = producer->varyings;
                            const auto match = std::find_if(varyings.begin(), varyings.end(), [&](const auto &varying) {
                                return varying.index == semanticIndex && !_stricmp(varying.semantic.c_str(), fields[1].c_str());
                            });
                            if (match == varyings.end() && !producer->meshVertices && !i) break;
                            require(match != varyings.end());
                            if (!i) {
                                location = match->location;
                                start = match->component;
                                perPrimitive = match->primitive;
                            } else require(location + i == match->location && start == match->component &&
                                           perPrimitive == match->primitive);
                        }
                    }
                    require((!kind || (kind == 16 && side && stage == ShaderStage::Fragment)) &&
                            location <= 32 - rows && start <= 4 - width);
                    if (dualSource && side && location == 1) {
                        require(rows == 1);
                        emit(decorations, Decorate, {variable, 30, 0});
                        emit(decorations, Decorate, {variable, 32, 1});
                    } else emit(decorations, Decorate, {variable, 30, location});
                    if (start) emit(decorations, Decorate, {variable, 31, start});
                }
                if (perPrimitive) emit(decorations, Decorate, {variable, 5271});
                if (perVertex) {
                    require(interpolation == 1);
                    output.barycentrics = true;
                    emit(decorations, Decorate, {variable, 5285});
                } else if (!side && stage == ShaderStage::Fragment && (!kind || barycentric)) {
                    require(interpolation <= 7);
                    if (type != Float || interpolation == 1 || perPrimitive) emit(decorations, Decorate, {variable, 14});
                    if (noPerspective && !barycentric) emit(decorations, Decorate, {variable, 13});
                    if (interpolation == 3 || interpolation == 5) emit(decorations, Decorate, {variable, 16});
                    if (interpolation >= 6) {
                        require(type == Float);
                        output.sampleRateShading = true;
                        emit(decorations, Decorate, {variable, 17});
                    }
                }
                auto valueType = vectorType(type, width);
                if (rows > 1) valueType = arrayType(valueType, rows);
                const Word vertexCount = perVertex ? 3 : vertices;
                if (vertexCount) valueType = arrayType(valueType, vertexCount);
                if (stage == ShaderStage::Geometry && side) output.geometryOutputComponents += width * rows;
                const auto pointer = pointerType(valueType, storageClass);
                if (side == 1 && stage == ShaderStage::Fragment && kind == 16) {
                    const auto initial = id();
                    emit(types, ConstantNull, {valueType, initial});
                    emit(globals, Variable, {pointer, variable, storageClass, initial});
                } else emit(globals, Variable, {pointer, variable, storageClass});
                SignatureElement record{type, pointerType(type, storageClass), variable, width == 1 ? 0u : width, rows, vertexCount};
                if (!side && !kind && stage == ShaderStage::Fragment) record.interpolation = interpolation;
                if (index) record.drawBase = kind == 1 ? 4424u : 4425u;
                if (streamOutput && side == 1) {
                    record.location = location;
                    record.component = integer(fields[9]);
                    record.builtin = kind != 0;
                    record.stream = stream;
                }
                require(signature.emplace(keyId, record).second);
            }
            if (isolines.size() > 1) {
                require(isolines.size() == 2 && isolines.begin()->second->rows == 1 && isolines.rbegin()->second->rows == 1);
                isolines.begin()->second->firstRow = 0;
                isolines.rbegin()->second->firstRow = 1;
            }
            for (const auto &[layout, fields] : patchRows) {
                const auto [type, width, start] = layout;
                for (auto it = fields.begin(); it != fields.end();) {
                    const auto location = it->first;
                    auto end = it;
                    Word rows = 0;
                    while (end != fields.end() && end->first == location + rows) {
                        rows += end->second->rows;
                        ++end;
                    }
                    const auto variable = id();
                    auto valueType = vectorType(type, width);
                    if (rows > 1) valueType = arrayType(valueType, rows);
                    emit(globals, Variable, {pointerType(valueType, storageClass), variable, storageClass});
                    emit(decorations, Decorate, {variable, 15});
                    emit(decorations, Decorate, {variable, 30, location});
                    if (start) emit(decorations, Decorate, {variable, 31, start});
                    for (; it != end; ++it) {
                        auto &field = *it->second;
                        field.variable = variable;
                        field.firstRow = it->first - location;
                        field.rows = rows - field.firstRow;
                        field.arrayVariable = rows > 1;
                    }
                }
            }
            Word combined = 0;
            for (Word i = 0; i < 2; ++i) {
                if (distances[i].empty()) continue;
                const auto variable = id();
                Word count = 0, nextSemantic = 0;
                for (const auto &[semantic, element] : distances[i]) {
                    require(semantic >= nextSemantic);
                    nextSemantic = semantic + element->rows;
                    element->variable = variable;
                    element->distanceOffset = count;
                    count += std::max(1u, element->width) * element->rows;
                }
                combined += count;
                require(combined <= 8);
                auto &limit = i ? output.cullDistances : output.clipDistances;
                limit = std::max(limit, count);
                auto type = arrayType(Float, count);
                if (vertices) type = arrayType(type, vertices);
                emit(globals, Variable, {pointerType(type, storageClass), variable, storageClass});
                emit(decorations, Decorate, {variable, 11, 3 + i});
                if (stage == ShaderStage::Geometry && side) {
                    output.geometryOutputComponents += count;
                    if (output.geometryStreamMask > 1) emit(decorations, Decorate, {variable, 29, rasterStream});
                }
            }
        }
    }

    void readStreamOutput()
    {
        const auto &wire = *streamOutput;
        require((stage == ShaderStage::Vertex || stage == ShaderStage::Domain || stage == ShaderStage::Geometry) &&
                wire.count && wire.count <= std::size(wire.entries) && wire.strideCount <= std::size(wire.strides) &&
                wire.signatureCount <= std::size(wire.signature) &&
                (wire.rasterizedStream == D3D12_SO_NO_RASTERIZED_STREAM ||
                 (rasterStream < 4 && wire.rasterizedStream == rasterStream &&
                  (!output.geometryStreamMask || (output.geometryStreamMask & (1u << rasterStream))))));
        struct Channel {
            const SignatureElement *source;
            Word index;
        };
        Channel channels[4][128]{};
        bool occupied[128]{};
        for (const auto &[key, element] : signature) {
            if (key.first != 1 || element.location == UINT32_MAX) continue;
            const auto width = std::max(element.width, 1u);
            require(element.location <= 32 - element.rows && element.component <= 4 - width);
            for (Word row = 0; row < element.rows; ++row) {
                for (Word lane = 0; lane < width; ++lane) {
                    const auto n = (element.location + row) * 4 + element.component + lane;
                    auto &channel = channels[element.stream][n];
                    require(!channel.source);
                    channel = {&element, row * width + lane};
                    if (element.stream == rasterStream && !element.builtin) occupied[n] = true;
                }
            }
        }
        const auto assignLocation = [&](Word variable, Word width, Word rows) {
            for (Word start = 0; start < 128; ++start) {
                if (start % 4 + width > 4 || start / 4 + rows > 32) continue;
                bool free = true;
                for (Word r = 0; r < rows; ++r)
                    for (Word c = 0; c < width; ++c) free &= !occupied[start + 4 * r + c];
                if (!free) continue;
                for (Word r = 0; r < rows; ++r)
                    for (Word c = 0; c < width; ++c) occupied[start + 4 * r + c] = true;
                emit(decorations, Decorate, {variable, 30, start / 4});
                if (start % 4) emit(decorations, Decorate, {variable, 31, start % 4});
                return;
            }
            throw Unsupported{};
        };
        for (const auto &[key, element] : signature)
            if (key.first == 1 && element.stream != rasterStream)
                assignLocation(element.variable, std::max(1u, element.width), element.rows);
        Word offsets[4]{}, streams[4]{};
        std::vector<Word> decorated;
        for (Word i = 0; i < wire.count; ++i) {
            const auto &entry = wire.entries[i];
            require(entry.stream < 4 && entry.slot < wire.strideCount && entry.mask && entry.mask <= 15);
            const auto stride = wire.strides[entry.slot];
            require(stride && !(stride & 3));
            auto &offset = offsets[entry.slot];
            require(!offset || streams[entry.slot] == entry.stream);
            streams[entry.slot] = entry.stream;
            for (Word lane = 0; lane < 4;) {
                if (!(entry.mask & (1u << lane))) {
                    ++lane;
                    continue;
                }
                require(offset < stride);
                if (entry.reg == D3D12_SO_DDI_REGISTER_INDEX_DENOTING_GAP) {
                    offset += 4;
                    ++lane;
                    continue;
                }
                require(entry.reg < 32);
                const auto &channel = channels[entry.stream][entry.reg * 4 + lane];
                require(channel.source != nullptr);
                const auto &source = *channel.source;
                const auto width = std::max(source.width, 1u);
                const auto mask = ((1u << width) - 1) << lane;
                const bool full = source.distanceOffset == UINT32_MAX && !channel.index && source.rows == 1 && (entry.mask & mask) == mask &&
                    std::find(decorated.begin(), decorated.end(), source.variable) == decorated.end();
                auto variable = source.variable;
                if (full) {
                    decorated.push_back(variable);
                } else {
                    variable = id();
                    emit(globals, Variable, {source.pointer, variable, 3});
                    assignLocation(variable, 1, 1);
                    if (output.geometryStreamMask > 1) emit(decorations, Decorate, {variable, 29, source.stream});
                    captureCopies.push_back({&source, channel.index, variable});
                    if (stage == ShaderStage::Geometry) ++output.geometryOutputComponents;
                }
                emit(decorations, Decorate, {variable, 36, entry.slot});
                emit(decorations, Decorate, {variable, 37, stride});
                emit(decorations, Decorate, {variable, 35, offset});
                const auto count = full ? width : 1u;
                require(count <= (stride - offset) / 4);
                lane += count;
                offset += count * 4;
            }
        }
    }

    Word signaturePointer(const SignatureElement &element, Word vertex, Word row, Word component)
    {
        Word axes[3], count = 0;
        if (vertex) axes[count++] = vertex;
        if (element.distanceOffset != UINT32_MAX) {
            auto offset = constant(element.distanceOffset + component);
            if (row) {
                if (element.width) row = operation(IMul, Uint, row, constant(element.width));
                offset = operation(IAdd, Uint, row, offset);
            }
            axes[count++] = offset;
        } else {
            if (row) axes[count++] = row;
            if (element.width) axes[count++] = constant(component);
        }
        if (!count) return element.variable;
        const auto pointer = id();
        code.insert(code.end(), {((4 + count) << 16) | AccessChain, element.pointer, pointer, element.variable});
        code.insert(code.end(), axes, axes + count);
        return pointer;
    }

    void captureVertex(Word stream = 0)
    {
        for (const auto &copy : captureCopies) {
            const auto &source = *copy.source;
            if (source.stream != stream) continue;
            const auto width = std::max(source.width, 1u);
            const auto row = source.rows > 1 ? constant(copy.index / width) : 0;
            const auto pointer = signaturePointer(source, 0, row, copy.index % width);
            emit(code, Store, {copy.destination, operation(Load, source.type, pointer)});
        }
    }

    Word vectorType(Word type, Word count)
    {
        if (count == 1) return type;
        if (count == 3 && type == Uint) return Vector3;
        auto &result = vectorTypes[{type, count}];
        if (!result) {
            result = id();
            emit(types, TypeVector, {result, type, count});
        }
        return result;
    }

    Word id()
    {
        require(next < 0x3fffff);
        return next++;
    }

    static bool wide(Word type) { return type == Uint64 || type == Sint64 || type == Double; }
    static bool narrow(Word type) { return type == Uint16 || type == Sint16 || type == Half; }
    static Word scalarBytes(Word type) { return wide(type) ? 8 : narrow(type) ? 2 : 4; }
    static Word family(Word type)
    {
        return type == Uint64 || type == Uint16 ? Uint : type == Double || type == Half ? Float : type;
    }
    static Word signedType(Word type) { return type == Uint64 ? Sint64 : type == Uint16 ? Sint16 : Sint; }

    Word constant(std::uint64_t bits, Word type = Uint)
    {
        if (narrow(type)) bits &= UINT16_MAX;
        auto &result = constants[{type, bits}];
        if (!result) {
            result = id();
            if (type == Boolean) emit(types, bits ? ConstantTrue : ConstantFalse, {type, result});
            else if (wide(type)) emit(types, Constant, {type, result, Word(bits), Word(bits >> 32)});
            else emit(types, Constant, {type, result, Word(bits)});
        }
        return result;
    }

    Word operation(Op op, Word type, Word a, Word b = 0)
    {
        auto result = id();
        if (b) emit(code, op, {type, result, a, b});
        else emit(code, op, {type, result, a});
        return result;
    }

    Word floatConstant(float value)
    {
        Word bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return constant(bits, Float);
    }

    Word selectFloat(Word condition, Word yes, Word no)
    {
        const auto result = id();
        emit(code, Select, {Float, result, condition, yes, no});
        return result;
    }

    Word floatPower(Word value, float power)
    {
        if (!glsl) glsl = id();
        const auto result = id();
        emit(code, ExtInst, {Float, result, glsl, 26, value, floatConstant(power)});
        return result;
    }

    Word srgbChannel(Word linear)
    {
        const auto low = operation(FLessEqual, Boolean, linear, floatConstant(0.0031308f));
        const auto power = floatPower(linear, 1.0f / 2.4f);
        const auto curve = operation(FSub, Float, operation(FMul, Float, power, floatConstant(1.055f)), floatConstant(0.055f));
        return selectFloat(low, operation(FMul, Float, linear, floatConstant(12.92f)), curve);
    }

    Word packRgb9e5(std::array<Word, 3> rgb)
    {
        if (!glsl) glsl = id();
        auto largest = constant(111u << 23);
        for (auto &value : rgb) {
            const auto positive = operation(FGreater, Boolean, value, constant(0, Float));
            const auto clamped = id(), bits = id(), maximum = id();
            emit(code, Select, {Uint, bits, positive, operation(Bitcast, Uint, value), constant(0)});
            emit(code, ExtInst, {Uint, clamped, glsl, 38, bits, constant(0x477f8000)});
            emit(code, ExtInst, {Uint, maximum, glsl, 41, largest, clamped});
            largest = maximum;
            value = operation(Bitcast, Float, clamped);
        }
        const auto exponent = operation(ISub, Uint, operation(ShiftRightLogical, Uint,
            operation(IAdd, Uint, largest, constant(0x4000)), constant(23)), constant(111));
        const auto scale = operation(Bitcast, Float, operation(ShiftLeftLogical, Uint,
            operation(ISub, Uint, constant(151), exponent), constant(23)));
        auto packed = operation(ShiftLeftLogical, Uint, exponent, constant(27));
        for (Word i = 0; i < 3; ++i) {
            const auto rounded = id();
            emit(code, ExtInst, {Float, rounded, glsl, 2, operation(FMul, Float, rgb[i], scale)});
            const auto field = operation(ConvertFToU, Uint, rounded);
            packed = operation(BitwiseOr, Uint, packed, i ? operation(ShiftLeftLogical, Uint, field, constant(9 * i)) : field);
        }
        return packed;
    }

    Word packRgb9e5(Word vector)
    {
        std::array<Word, 3> rgb{};
        for (Word i = 0; i < 3; ++i) {
            rgb[i] = id();
            emit(code, CompositeExtract, {Float, rgb[i], vector, i});
        }
        return packRgb9e5(rgb);
    }

    Word unpackRgb9e5(Word packed, Word alpha)
    {
        const auto exponent = operation(ShiftRightLogical, Uint, packed, constant(27));
        const auto scale = operation(Bitcast, Float, operation(ShiftLeftLogical, Uint,
            operation(IAdd, Uint, exponent, constant(103)), constant(23)));
        Word rgb[3];
        for (Word i = 0; i < 3; ++i) {
            const auto field = id();
            emit(code, BitFieldUExtract, {Uint, field, packed, constant(9 * i), constant(9)});
            rgb[i] = operation(FMul, Float, operation(ConvertUToF, Float, field), scale);
        }
        const auto color = id();
        emit(code, CompositeConstruct, {vectorType(Float, 4), color, rgb[0], rgb[1], rgb[2], alpha});
        return color;
    }

    Word joinWords(Word type, Word low, Word high)
    {
        const auto pair = operation(CompositeConstruct, vectorType(Uint, 2), low, high);
        return operation(Bitcast, type, pair);
    }

    std::array<Word, 2> splitWords(Word value)
    {
        const auto pair = operation(Bitcast, vectorType(Uint, 2), value);
        const auto low = id(), high = id();
        emit(code, CompositeExtract, {Uint, low, pair, 0});
        emit(code, CompositeExtract, {Uint, high, pair, 1});
        return {low, high};
    }

    Word scalar(Text spelling)
    {
        if (spelling == "i32") return Uint;
        if (spelling == "float") return Float;
        if (spelling == "i1") return Boolean;
        if (spelling == "half") {
            if (!native16) return Float;
            if (!output.float16) {
                output.float16 = true;
                emit(types, TypeFloat, {Half, 16});
            }
            return Half;
        }
        if (spelling == "i16") {
            if (!output.int16) {
                output.int16 = true;
                emit(types, TypeInt, {Uint16, 16, 0});
                emit(types, TypeInt, {Sint16, 16, 1});
            }
            return Uint16;
        }
        if (spelling == "i64") {
            if (!output.int64) {
                output.int64 = true;
                emit(types, TypeInt, {Uint64, 64, 0});
                emit(types, TypeInt, {Sint64, 64, 1});
            }
            return Uint64;
        }
        if (spelling == "double") {
            if (!output.float64) {
                output.float64 = true;
                emit(types, TypeFloat, {Double, 64});
            }
            return Double;
        }
        throw Unsupported{};
    }

    Word operand(Text text, Word type)
    {
        text = trim(text);
        if (text == "undef") {
            const auto result = id();
            emit(types, Undef, {type, result});
            return result;
        }
        if (begins(text, "%") || begins(text, "@")) {
            auto it = values.find(text);
            require(it != values.end() && it->second.type == type);
            return it->second.id;
        }
        if (type == Boolean) {
            require(text == "true" || text == "false");
            return constant(text == "true", Boolean);
        }
        if (wide(type)) {
            std::uint64_t bits = 0;
            const auto end = text.data() + text.size();
            if (type == Uint64) require(value64("i64 " + std::string(text), bits));
            else if (begins(text, "0x")) {
                const auto parsed = std::from_chars(text.data() + 2, end, bits, 16);
                require(parsed.ec == std::errc() && parsed.ptr == end);
            } else {
                double number;
                const auto parsed = std::from_chars(text.data(), end, number);
                require(parsed.ec == std::errc() && parsed.ptr == end);
                std::memcpy(&bits, &number, sizeof(bits));
            }
            return constant(bits, type);
        }
        Word bits = 0;
        if (type == Float || type == Half) {
            float f;
            if (begins(text, "0xH")) {
                std::uint16_t raw = 0;
                const auto end = text.data() + text.size();
                auto parsed = std::from_chars(text.data() + 3, end, raw, 16);
                require(parsed.ec == std::errc() && parsed.ptr == end);
                if (type == Half) return constant(raw, type);
                f = DirectX::PackedVector::XMConvertHalfToFloat(raw);
            } else if (begins(text, "0x")) {
                std::uint64_t raw = 0;
                const auto end = text.data() + text.size();
                auto parsed = std::from_chars(text.data() + 2, end, raw, 16);
                require(parsed.ec == std::errc() && parsed.ptr == end);
                double number;
                std::memcpy(&number, &raw, sizeof(number));
                f = static_cast<float>(number);
            } else {
                const auto end = text.data() + text.size();
                auto parsed = std::from_chars(text.data(), end, f);
                require(parsed.ec == std::errc() && parsed.ptr == end);
            }
            if (type == Half) return constant(DirectX::PackedVector::XMConvertFloatToHalf(f), type);
            std::memcpy(&bits, &f, sizeof(bits));
        } else {
            require((type == Uint || type == Uint16) && value32("i32 " + std::string(text), bits));
        }
        return constant(bits, type);
    }

    Value argument(Text text)
    {
        const auto spelling = token(text);
        const Word type = scalar(spelling);
        return {type, operand(text, type)};
    }

    Word indexValue(Text text)
    {
        auto value = argument(text);
        require(value.type == Uint);
        return value.id;
    }

    Word boundedIndex(Text text, Word limit)
    {
        Word axis = 0;
        if (value32(text, axis)) {
            require(axis < limit);
            return constant(axis);
        }
        const auto index = indexValue(text);
        const auto valid = operation(ULess, Boolean, index, constant(limit));
        axis = id();
        emit(code, Select, {Uint, axis, valid, index, constant(0)});
        return axis;
    }

    Word builtinVariable(Word kind, Word type)
    {
        auto &variable = builtins[kind];
        if (!variable) {
            variable = id();
            emit(globals, Variable, {pointerType(type, 1), variable, 1});
            emit(decorations, Decorate, {variable, 11, kind});
            if (stage == ShaderStage::Fragment && type == Uint) emit(decorations, Decorate, {variable, 14});
            if ((kind == 5326 && rayKind == state_object::intersectionKind) || (rayKind && kind == 41))
                emit(decorations, Decorate, {variable, 21});
        }
        return variable;
    }

    Word builtin(Word kind, Word component)
    {
        const Word type = kind == 13 ? vectorType(Float, 3) : kind == 23 ? Boolean :
            kind == 29 || kind == 7 || kind == 8 || kind == 18 || kind == 36 || kind == 41 ||
            kind == 4424 || kind == 4425 ? Uint : Vector3;
        require(component < (type == Uint || type == Boolean ? 1u : 3u));
        const auto variable = builtinVariable(kind, type);
        const auto value = operation(Load, type, variable);
        if (type == Uint || type == Boolean) return value;
        const auto result = id();
        emit(code, CompositeExtract, {kind == 13 ? Float : Uint, result, value, component});
        return result;
    }

    Word drawParameter(Word kind)
    {
        output.drawParameters = true;
        const auto base = builtin(kind, 0);
        if (kind == 4425) return base;
        if (!stripCutBias) {
            stripCutBias = id();
            emit(decorations, Decorate, {stripCutBias, 1, StripCutBiasSpecId});
            emit(types, SpecConstant, {Uint, stripCutBias, 0});
        }
        return operation(IAdd, Uint, base, stripCutBias);
    }

    void validateView(Resource &resource)
    {
        if (resource.shape == 16) {
            require(!resource.kind && !resource.component && !resource.hasCounter && !resource.ordered);
            return;
        }
        require(resource.shape && resource.shape <= 12);
        if (resource.shape <= 10) {
            require(!resource.kind || !resource.cube());
            if (resource.component == 8 || (resource.component >= 11 && resource.component <= 14))
                resource.component = 9;
            if (resource.component == 2 || resource.component == 3) resource.component += 2;
            require(resource.component == 4 || resource.component == 5 || resource.component == 9);
        }
        if (resource.shape == 12) require(resource.stride && !(resource.stride & 1));
        if (resource.hasCounter) require(resource.kind == 1 && resource.shape == 12);
        if (resource.ordered) {
            require(resource.kind == 1 && stage == ShaderStage::Fragment);
            output.pixelInterlock = true;
        }
    }

    void readResources(const std::string &key)
    {
        if (key == "null") return;
        Fields groups;
        require(module.get(key, groups) && groups.size() == 4);
        for (Word kind = 0; kind < 4; ++kind) {
            if (groups[kind] == "null") continue;
            Fields records;
            require(module.get(groups[kind], records));
            for (const auto &record : records) {
                Fields fields;
                require(module.get(record, fields) && fields.size() >= 8);
                Resource resource{kind, integer(fields[3]), integer(fields[4]), 0, UINT32_MAX, false};
                resource.count = integer(fields[5]);
                require(resource.count && (resource.count == UINT32_MAX || resource.count - 1 <= UINT32_MAX - resource.index));
                if (kind < 2) {
                    const auto shape = integer(fields[6]);
                    resource.shape = shape;
                    if (shape <= 10) {
                        Fields metadata;
                        require(module.get(fields.back(), metadata) && !(metadata.size() & 1));
                        for (std::size_t i = 0; i < metadata.size(); i += 2)
                            if (integer(metadata[i]) == 0) resource.component = integer(metadata[i + 1]);
                    }
                    if (kind == 1) {
                        require(fields.size() == 11);
                        resource.ordered = fields[9] == "i1 true";
                        require(resource.ordered || fields[9] == "i1 false");
                        require(fields[7] == "i1 false" || fields[7] == "i1 true");
                        resource.coherent = resource.ordered || fields[7] == "i1 true";
                        resource.hasCounter = fields[8] == "i1 true";
                        require(resource.hasCounter || fields[8] == "i1 false");
                    }
                    if (shape == 12) {
                        Fields metadata;
                        require(module.get(fields.back(), metadata) && !(metadata.size() & 1));
                        for (std::size_t i = 0; i < metadata.size(); i += 2)
                            if (integer(metadata[i]) == 1) resource.stride = integer(metadata[i + 1]);
                    }
                    validateView(resource);
                }
                if (rayKind || graphNode) {
                    const auto at = fields[1].find('@');
                    if (at != Text::npos) {
                        const auto symbol = fields[1].substr(at, fields[1].find(' ', at) - at);
                        require(libraryResources.emplace(symbol, resource).second);
                    }
                }
                require(resources.emplace(std::make_pair(kind, integer(fields[0])), resource).second);
            }
        }
    }

    void annotateHeap(Resource &resource, Text properties)
    {
        Fields parts;
        require(token(properties) == "%dx.types.ResourceProperties" &&
                tuple("!" + std::string(properties), parts) && parts.size() == 2);
        Word flags = 0, data = 0;
        require(value32(parts[0], flags) && value32(parts[1], data) && !(flags >> 16));
        const auto shape = flags & 0xff;
        const bool special = (flags & 0x8000) != 0;
        require((resource.kind == 3) == (shape == 14));
        resource.unannotated = false;
        if (shape == 14) {
            require(!(flags & 0x7f00) && !data);
            resource.comparisonSampler = special;
        } else if (shape == 13) {
            require(!(flags & 0xf000));
            resource.kind = 2;
        } else {
            resource.kind = (flags >> 12) & 1;
            resource.ordered = (flags & 0x2000) != 0;
            resource.coherent = resource.ordered || (flags & 0x4000) != 0;
            require(!resource.coherent || resource.kind == 1);
            resource.hasCounter = special;
            resource.shape = shape;
            if (shape <= 10) {
                const auto components = (data >> 8) & 0xff;
                require(components && components <= 4 && !(data >> 24));
                resource.component = data & 0xff;
            } else if (shape == 12) resource.stride = data;
            else if (shape == 16) require(!data || data == 4);
            else require(!data);
            validateView(resource);
        }
    }

    void descriptorRange(Resource &resource, Word slot, Word available = UINT32_MAX)
    {
        const Word limit = resource.kind == 3 ? root.samplerCapacity :
            D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
        if (resource.parameter == DirectHeapParameter) {
            require(slot < limit);
            available = limit - slot;
        }
        if (resource.count == UINT32_MAX && resource.kind != 3) {
            require(slot < limit);
            resource.logicalCount = limit - slot;
            resource.count = resource.logicalCount + 1;
        } else if (resource.count != 1 || (texelLimit && resource.shape == 10)) {
            require(slot < limit);
            if (resource.count == UINT32_MAX) resource.count = std::min(available, limit - slot);
            require(resource.count && resource.count <= available && resource.count <= limit - slot);
            if (compactArrays && resource.kind != 3) {
                resource.logicalCount = resource.count;
                ++resource.count;
            }
        }
        resource.tableOffset = slot;
    }

    Resource resolveBinding(Resource resource, Text operand)
    {
        Word index = 0;
        if (graphNode && resource.space == workGraphRecordSpace) {
            require(resource.kind == 1 && resource.shape == 12 && resource.stride == 4 && resource.count == 1);
            resource.parameter = GraphBackingParameter;
            return resource;
        }
        if (resource.space == descriptorMetadataSpace) {
            require(!resource.kind && resource.shape == 11 && resource.count == 1 &&
                    value32(operand, index) && index == resource.index);
            if (index < directViewMetadataRegister) {
                require(index < root.parameters.size());
                const auto &parameter = root.parameters[index];
                require(parameter.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && parameter.rangeCount &&
                        (!parameter.visibility || parameter.visibility == static_cast<Word>(stageInfo().visibility)));
                resource.parameter = index;
            } else {
                require(index == directViewMetadataRegister || index == directSamplerMetadataRegister);
                const auto flag = index == directViewMetadataRegister ? D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED :
                    D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
                require((root.header.flags & flag) != 0);
                resource.parameter = DirectHeapParameter;
            }
            resource.tableOffset = 0;
            return resource;
        }
        if (value32(operand, index)) {
            require(index >= resource.index && index - resource.index < resource.count);
            resource.index = index;
            resource.count = 1;
        } else {
            require(begins(operand, "i32 %"));
            resource.indexOperand = operand;
        }
        const auto kind = resource.kind;
        if (resource.parameter == DirectHeapParameter) {
            const auto flag = kind == 3 ? D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED :
                D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
            require((root.header.flags & flag) != 0);
            descriptorRange(resource, resource.index);
            return resource;
        }
        constexpr Word bindings[] = {D3D12_ROOT_PARAMETER_TYPE_SRV, D3D12_ROOT_PARAMETER_TYPE_UAV, D3D12_ROOT_PARAMETER_TYPE_CBV};
        const auto visibility = stageInfo().visibility;
        for (const auto *layout : {&root, localRoot}) {
            if (!layout) continue;
            if (kind == 3) {
                for (Word i = 0; i < layout->samplers.size(); ++i) {
                    const auto &s = layout->samplers[i];
                    if (s.ShaderRegister == resource.index && s.RegisterSpace == resource.space &&
                        (!s.ShaderVisibility || s.ShaderVisibility == visibility)) {
                        require(resource.tableOffset == UINT32_MAX);
                        resource.tableOffset = i;
                        if (resource.count == UINT32_MAX) resource.count = 1;
                        resource.local = layout == localRoot;
                    }
                }
            }
            for (Word i = 0; i < layout->parameters.size(); ++i) {
                const auto &parameter = layout->parameters[i];
                if (parameter.visibility && parameter.visibility != static_cast<Word>(visibility)) continue;
                if (parameter.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                    std::uint64_t nextOffset = 0;
                    for (Word j = 0; j < parameter.rangeCount; ++j) {
                        const auto &range = layout->ranges[parameter.firstRange + j];
                        const auto offset = range.offset == UINT32_MAX ? nextOffset : range.offset;
                        require(offset <= UINT32_MAX);
                        nextOffset = offset + range.count;
                        if (range.type != kind || range.registerSpace != resource.space ||
                            resource.index < range.shaderRegister || resource.index - range.shaderRegister >= range.count)
                            continue;
                        const auto slot = offset + (resource.index - range.shaderRegister);
                        require(resource.parameter == UINT32_MAX && resource.tableOffset == UINT32_MAX && slot < UINT32_MAX);
                        descriptorRange(resource, static_cast<Word>(slot), range.count - (resource.index - range.shaderRegister));
                        resource.parameter = i;
                        resource.local = layout == localRoot;
                    }
                    continue;
                }
                if (kind == 3 || parameter.registerSpace != resource.space || parameter.shaderRegister != resource.index)
                    continue;
                const bool literal = kind == 2 && parameter.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                if (!literal && parameter.type != bindings[kind]) continue;
                require(resource.parameter == UINT32_MAX);
                resource.parameter = i;
                resource.constant = literal;
                resource.local = layout == localRoot;
                if (!literal && resource.count == UINT32_MAX && !resource.component) resource.count = 1;
            }
        }
        require(resource.parameter != UINT32_MAX || (kind == 3 && resource.tableOffset != UINT32_MAX));
        if (resource.component || resource.count > 1) require(resource.tableOffset != UINT32_MAX);
        if (resource.count > 1) require(resource.parameter != UINT32_MAX);
        if (resource.local && !resource.constant && resource.parameter != UINT32_MAX) {
            resource.localRange = resource.logicalCount ? resource.logicalCount : resource.count;
            resource.logicalCount = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
            resource.count = resource.logicalCount + 1;
        }
        return resource;
    }

    const RootSignatureLayout &bindingRoot(const Resource &resource) const
    {
        return resource.local ? *localRoot : root;
    }

    Word recordPointer(Word index)
    {
        constexpr Word storage = 5343;
        if (!shaderRecord) {
            require(localRoot && localRoot->argumentBytes);
            const auto array = id(), block = id();
            emit(types, TypeArray, {array, Uint, constant(localRoot->argumentBytes / 4)});
            emit(types, TypeStruct, {block, array});
            emit(decorations, Decorate, {array, 6, 4});
            emit(decorations, Decorate, {block, 2});
            emit(decorations, MemberDecorate, {block, 0, 35, 0});
            shaderRecord = id();
            emit(globals, Variable, {pointerType(block, storage), shaderRecord, storage});
        }
        const auto pointer = id();
        emit(code, AccessChain, {pointerType(Uint, storage), pointer, shaderRecord, constant(0), index});
        return pointer;
    }

    Word nonUniform(Word value)
    {
        emit(decorations, Decorate, {value, 5300});
        return value;
    }

    struct DescriptorIndex {
        Word element = 0, valid = 0, prefix = 0, length = 0, texel = 0, convertTexel = 0;
    };

    Word metadataWord(Word offset)
    {
        const auto pointer = id();
        emit(code, AccessChain, {scalarPointer, pointer, metadataVariable, constant(0), offset});
        return operation(Load, Uint, pointer);
    }

    void descriptorIndex(const Resource &resource, Word storageClass, const Descriptor &slot, DescriptorIndex &selected)
    {
        imageCapabilities.insert(5301);
        imageCapabilities.insert(storageClass == 12 ? 5308 : resource.shape == 10 ?
            (resource.kind == 1 ? 5312 : 5311) : resource.kind == 1 ? 5309 : 5307);
        auto index = constant(0);
        if (!resource.indexOperand.empty()) {
            index = indexValue(resource.indexOperand);
            if (resource.index && !resource.relativeIndex) index = operation(ISub, Uint, index, constant(resource.index));
        }
        if (resource.local) {
            const auto &arg = localRoot->arguments[resource.parameter];
            const auto row = operation(Load, Uint, recordPointer(constant(arg.offset / 4)));
            const auto base = operation(IMul, Uint, row, constant(resource.localRange));
            index = operation(IAdd, Uint, base, index);
        }
        if (resource.logicalCount) {
            require(metadataVariable && slot.offsetBinding != UINT32_MAX);
            const auto start = metadataWord(constant(slot.offsetBinding));
            const auto count = metadataWord(constant(slot.offsetBinding + 1));
            const auto valid = operation(ULess, Boolean, index, count);
            const auto base = operation(IAdd, Uint, start, operation(IMul, Uint, index, constant(3)));
            const auto entry = [&](Word field) {
                const auto offset = id();
                emit(code, Select, {Uint, offset, valid, field ? operation(IAdd, Uint, base, constant(field)) : base,
                                    constant(slot.offsetBinding + 1)});
                return metadataWord(offset);
            };
            index = entry(0);
            if ((resource.component == 9 && resource.kind == 1) || (!resource.kind && resource.shape == 10 && !resource.probeBytes)) {
                selected.convertTexel = operation(UGreaterEqual, Boolean, index, constant(TexelConversion));
                index = operation(BitwiseAnd, Uint, index, constant(~TexelConversion));
            }
            require(slot.capacity);
            const auto physical = operation(ULess, Boolean, operation(ISub, Uint, index, constant(1)),
                                            operation(ISub, Uint, slot.capacity, constant(1)));
            selected.valid = operation(LogicalAnd, Boolean, valid, physical);
            if (storageClass == 12 || resource.shape == 10) {
                selected.prefix = entry(1);
                selected.length = id();
                emit(code, Select, {Uint, selected.length, selected.valid, entry(2), constant(0)});
                if (selected.texel) {
                    selected.valid = operation(ULess, Boolean, selected.texel, selected.length);
                    const auto expanded = operation(IAdd, Uint, selected.prefix, selected.texel);
                    selected.texel = id();
                    emit(code, Select, {Uint, selected.texel, selected.valid, expanded, constant(0)});
                    if (texelLimit && resource.shape == 10 && !resource.probeBytes) {
                        index = operation(IAdd, Uint, index, operation(UDiv, Uint, selected.texel, constant(texelLimit)));
                        selected.texel = operation(UMod, Uint, selected.texel, constant(texelLimit));
                        selected.valid = operation(LogicalAnd, Boolean, selected.valid,
                            operation(ULess, Boolean, index, slot.capacity));
                    }
                }
            }
        } else selected.valid = operation(ULess, Boolean, index, constant(resource.count));
        selected.element = id();
        emit(code, Select, {Uint, selected.element, selected.valid, index, constant(0)});
    }

    Word descriptorPointer(const Resource &resource, Word type, Word storageClass, const Descriptor &slot,
                           DescriptorIndex &selected)
    {
        if (resource.count == 1) {
            if (resource.tableOffset == UINT32_MAX && !resource.indexOperand.empty())
                selected.valid = operation(IEqual, Boolean, indexValue(resource.indexOperand), constant(resource.index));
            return slot.variable;
        }
        descriptorIndex(resource, storageClass, slot, selected);
        return nonUniform(operation(AccessChain, pointerType(type, storageClass), slot.variable, nonUniform(selected.element)));
    }

    struct StorageAccess {
        Word pointer, prefix = 0, words = 0, element = Uint;
    };

    void decorateBinding(Word target, Word decoration)
    {
        emit(decorations, Decorate, {target, decoration, firstBinding + static_cast<Word>(output.storageParameters.size())});
        if (stage != ShaderStage::Compute && stage != RayStage)
            output.bindingOperands.push_back(decorations.size() - 1);
    }

    Word descriptorType(const StorageBinding &binding, Word element, Descriptor *slot)
    {
        if (!binding.logicalCount) return binding.count == 1 ? element : arrayType(element, binding.count);
        require(slot && !slot->capacity);
        slot->capacity = id();
        const auto array = id();
        decorateBinding(slot->capacity, 1);
        emit(types, SpecConstant, {Uint, slot->capacity, 1});
        emit(types, TypeArray, {array, element, slot->capacity});
        return array;
    }

    Word declareStorage(const StorageBinding &binding, Word element = Uint, Descriptor *slot = nullptr)
    {
        auto &storageBlock = storageBlocks[element];
        if (!storageBlock) {
            const auto array = id();
            storageBlock = id();
            emit(types, TypeRuntimeArray, {array, element});
            emit(types, TypeStruct, {storageBlock, array});
            if (element == Uint) scalarPointer = pointerType(Uint, 12);
            else if (narrow(element)) output.storage16 = true;
            emit(decorations, Decorate, {array, 6, scalarBytes(element)});
            emit(decorations, Decorate, {storageBlock, 2});
            emit(decorations, MemberDecorate, {storageBlock, 0, 35, 0});
        }
        const auto variable = id();
        const auto type = descriptorType(binding, storageBlock, slot);
        emit(globals, Variable, {pointerType(type, 12), variable, 12});
        emit(decorations, Decorate, {variable, 34, 0});
        decorateBinding(variable, 33);
        if (!binding.writable) emit(decorations, Decorate, {variable, 24});
        output.storageParameters.push_back(binding);
        return variable;
    }

    Word reserveMetadata(UINT64 required)
    {
        if (!metadataVariable) {
            StorageBinding metadata{UINT32_MAX, UINT32_MAX};
            metadata.metadata = true;
            metadata.offsetBinding = 0;
            metadataIndex = static_cast<Word>(output.storageParameters.size());
            metadataVariable = declareStorage(metadata);
        }
        auto &words = output.storageParameters[metadataIndex].offsetBinding;
        require(required <= UINT32_MAX - words);
        const auto offset = words;
        words += static_cast<Word>(required);
        return offset;
    }

    void reserveMetadata(Descriptor &slot, StorageBinding &binding)
    {
        const auto required = binding.logicalCount ? 2u : UINT64(binding.count) * (binding.component ? 1u : 2u);
        slot.offsetBinding = binding.offsetBinding = reserveMetadata(required);
    }

    Descriptor &storageDescriptor(const Resource &resource, bool counter, Word element = Uint)
    {
        auto &slot = descriptors[resource.key(counter, element)];
        if (!slot.variable) {
            StorageBinding binding{resource.parameter, resource.tableOffset, 0, resource.kind == 1};
            binding.metadataRegister = resource.metadataRegister();
            binding.local = resource.local;
            binding.localRange = resource.localRange;
            if (resource.integerTexelBuffer()) {
                binding.shape = resource.shape;
                binding.atomic = true;
            }
            binding.count = resource.count;
            binding.counter = counter;
            binding.elementBytes = scalarBytes(element);
            binding.logicalCount = resource.logicalCount;
            if (resource.logicalCount || (storageOffsets && !counter)) reserveMetadata(slot, binding);
            slot.variable = declareStorage(binding, element, &slot);
            if (resource.coherent) emit(decorations, Decorate, {slot.variable, 23});
        }
        return slot;
    }

    StorageAccess storageVariable(const Resource &resource, bool counter = false, Word element = Uint)
    {
        if (graphNode && resource.parameter == GraphBackingParameter) {
            require(!counter && element == Uint);
            return {graphBuffer(GraphBackingParameter)};
        }
        const auto &slot = storageDescriptor(resource, counter, element);
        DescriptorIndex arrayIndex;
        StorageAccess access{descriptorPointer(resource, storageBlocks.at(element), 12, slot, arrayIndex)};
        access.element = element;
        if (resource.logicalCount) {
            access.prefix = arrayIndex.prefix;
            access.words = arrayIndex.length;
        } else if (slot.offsetBinding != UINT32_MAX) {
            auto offset = constant(slot.offsetBinding);
            if (arrayIndex.element) offset = operation(IAdd, Uint, offset, arrayIndex.element);
            access.prefix = metadataWord(offset);
            const auto length = metadataWord(operation(IAdd, Uint, offset, constant(resource.count)));
            if (arrayIndex.valid) {
                access.words = id();
                emit(code, Select, {Uint, access.words, arrayIndex.valid, length, constant(0)});
            } else access.words = length;
        } else if (arrayIndex.valid) {
            access.prefix = constant(0);
            access.words = id();
            emit(code, Select, {Uint, access.words, arrayIndex.valid, constant(1), constant(0)});
        }
        return access;
    }

    void declarePushConstants()
    {
        if (push) return;
        output.pushBytes = root.argumentBytes + (output.replaySamples ? Word(sizeof(Word)) : 0u);
        const auto array = id(), block = id(), pointer = id();
        pushPointer = id();
        push = id();
        emit(types, TypeArray, {array, Uint, constant(output.pushBytes / 4)});
        emit(types, TypeStruct, {block, array});
        emit(types, TypePointer, {pointer, 9, block});
        emit(types, TypePointer, {pushPointer, 9, Uint});
        emit(decorations, Decorate, {array, 6, 4});
        emit(decorations, Decorate, {block, 2});
        emit(decorations, MemberDecorate, {block, 0, 35, 0});
        emit(globals, Variable, {pointer, push, 9});
    }

    void selectSample()
    {
        declarePushConstants();
        const auto index = id();
        emit(code, AccessChain, {pushPointer, index, push, constant(0), constant(root.argumentBytes / 4)});
        sampleIndex = operation(Load, Uint, index);
        const auto mask = operation(ShiftLeftLogical, Uint, constant(1), sampleIndex);
        const auto input = operation(AccessChain, pointerType(Uint, 1), coverageVariable(false), constant(0));
        pixelCoverage = operation(Load, Uint, input);
        const auto outputMask = operation(AccessChain, pointerType(Uint, 3), coverageVariable(true), constant(0));
        emit(code, Store, {outputMask, mask});
        const auto uncovered = operation(IEqual, Boolean, operation(BitwiseAnd, Uint, pixelCoverage, mask), constant(0));
        if (!discardFunction) discardFunction = id();
        emit(code, FunctionCall, {Void, id(), discardFunction, uncovered});
        canDiscard = output.demoteToHelper = true;
    }

    Word address(const Resource &resource, Word index, const StorageAccess *selected = nullptr)
    {
        const auto result = id();
        if (resource.constant) {
            const auto &arg = bindingRoot(resource).arguments[resource.parameter];
            const auto valid = operation(ULess, Boolean, index, constant(arg.bytes / 4));
            const auto bounded = id();
            emit(code, Select, {Uint, bounded, valid, index, constant(0)});
            const auto offset = operation(IAdd, Uint, constant(arg.offset / 4), bounded);
            if (resource.local) return recordPointer(offset);
            declarePushConstants();
            emit(code, AccessChain, {pushPointer, result, push, constant(0), offset});
        } else {
            const auto access = selected ? *selected : storageVariable(resource);
            if (access.prefix) {
                const auto bounded = id();
                emit(code, Select, {Uint, bounded, operation(ULess, Boolean, index, access.words),
                                    operation(IAdd, Uint, access.prefix, index), constant(UINT32_MAX / scalarBytes(access.element))});
                index = bounded;
            }
            emit(code, AccessChain, {pointerType(access.element, 12), result, access.pointer, constant(0), index});
            if (resource.count > 1) nonUniform(result);
        }
        return result;
    }

    const Resource &handle(Text text, bool annotation = false)
    {
        require(token(text) == "%dx.types.Handle");
        const auto it = handles.find(std::string(text));
        require(it != handles.end() && (annotation || !it->second.unannotated));
        return it->second;
    }

    enum class ImageAccess { Query, Read, Write, Atomic };

    Word descriptor(const Resource &resource, Word type, StorageBinding::Kind kind, ImageAccess access = ImageAccess::Read,
                    DescriptorIndex *selected = nullptr)
    {
        auto &slot = descriptors[resource.key()];
        auto &variable = slot.variable;
        if (!variable) {
            StorageBinding binding{resource.parameter, resource.tableOffset, resource.component, resource.kind == 1,
                                   kind, atomicImages.count(resource.key()) != 0, resource.shape,
                                   resource.comparisonSampler || comparisonBindings.count(resource.key()) != 0, resource.count};
            binding.gatherComparison = resource.gatherComparison;
            binding.local = resource.local;
            binding.localRange = resource.localRange;
            if (resource.probeBytes) {
                binding.sparseProbe = true;
                binding.elementBytes = resource.probeBytes;
            }
            if (resource.wideImage()) {
                binding.atomic = true;
                binding.elementBytes = 8;
            }
            binding.logicalCount = resource.logicalCount;
            if (binding.logicalCount || resource.probeBytes || (resource.shape == 10 && !resource.kind) ||
                (storageOffsets && binding.writable && binding.component == 9 && !binding.atomic && !resource.imageFormat))
                reserveMetadata(slot, binding);
            variable = id();
            const auto element = descriptorType(binding, type, &slot);
            emit(globals, Variable, {pointerType(element, 0), variable, 0});
            emit(decorations, Decorate, {variable, 34, 0});
            decorateBinding(variable, 33);
            if (resource.coherent) emit(decorations, Decorate, {variable, 23});
            output.storageParameters.push_back(binding);
        }
        DescriptorIndex arrayIndex;
        const auto pointer = descriptorPointer(resource, type, 0, slot, selected ? *selected : arrayIndex);
        if (selected && !resource.logicalCount && slot.offsetBinding != UINT32_MAX) {
            auto offset = constant(slot.offsetBinding);
            if (resource.count > 1) offset = operation(IAdd, Uint, offset, selected->element);
            if (resource.probeBytes) selected->prefix = metadataWord(offset);
            else selected->convertTexel = operation(INotEqual, Boolean, metadataWord(offset), constant(0));
        }
        if (access == ImageAccess::Atomic) return pointer;
        if (resource.kind == 1 && !resource.imageFormat && !atomicImages.count(resource.key()))
            imageAccess[variable] |= access == ImageAccess::Write ? 2u : access == ImageAccess::Read ? 1u : 0u;
        const auto value = operation(Load, type, pointer);
        return resource.count == 1 ? value : nonUniform(value);
    }

    Value inputChannel(Word type, Word value, Text spelling)
    {
        if (type == Sint) {
            value = operation(Bitcast, Uint, value);
            type = Uint;
        }
        if (spelling == "half" || spelling == "%dx.types.ResRet.f16") {
            require(type == Float);
            if (native16) return {scalar("half"), operation(FConvert, Half, value)};
            return {Float, operation(QuantizeToF16, Float, value)};
        }
        if (spelling == "i16" || spelling == "%dx.types.ResRet.i16") {
            require(type == Uint);
            return {scalar("i16"), operation(UConvert, Uint16, value)};
        }
        return {type, value};
    }

    Word outputChannel(Word type, Value value)
    {
        if (value.type == type) return value.id;
        if (type == Float && value.type == Half) return operation(FConvert, Float, value.id);
        if (type == Uint && value.type == Uint16) return operation(UConvert, Uint, value.id);
        require(type == Sint && (value.type == Uint || value.type == Uint16));
        if (value.type == Uint16) return operation(SConvert, Sint, operation(Bitcast, Sint16, value.id));
        return operation(Bitcast, Sint, value.id);
    }

    void unpack(const RawCall &instruction, Word type, Word value, Word count = 4)
    {
        auto &components = vectors[instruction.result];
        for (Word i = 0; i < count; ++i) {
            const auto channel = id();
            emit(code, CompositeExtract, {type, channel, value, i});
            components[i] = inputChannel(type, channel, instruction.type);
        }
    }

    Word imageElement(const Resource &resource) const
    {
        if (resource.wideImage()) return resource.imageFormat == 41 ? Sint64 : Uint64;
        return resource.sampleType() == Float && atomicImages.count(resource.key()) ? Uint : resource.sampleType();
    }

    Word imageType(const Resource &resource)
    {
        const Word type = imageElement(resource);
        const Word format = atomicImages.count(resource.key()) ? (type == Sint ? 24 : 33) : resource.imageFormat;
        const Word depth = comparisonBindings.count(resource.key()) != 0;
        auto &image = imageTypes[{resource.shape, resource.kind, type, format, depth}];
        if (!image) {
            if (resource.multisampled() && resource.kind == 1) imageCapabilities.insert(27);
            if (resource.dimension() == 0) imageCapabilities.insert(resource.kind == 1 ? 44 : 43);
            if (resource.shape == 9) imageCapabilities.insert(45);
            if (resource.shape == 10) imageCapabilities.insert(resource.kind == 1 ? 47 : 46);
            if (resource.shape == 8) imageCapabilities.insert(48);
            image = id();
            emit(types, TypeImage, {image, type, resource.dimension(), depth, resource.arrayed(), resource.multisampled(),
                                    resource.kind == 1 ? 2u : 1u, format});
        }
        return image;
    }

    Word imageDescriptor(const Resource &resource, ImageAccess access, DescriptorIndex *selected = nullptr)
    {
        const auto kind = resource.shape == 10 ? StorageBinding::Kind::Buffer : StorageBinding::Kind::Image;
        return descriptor(resource, imageType(resource), kind, access, selected);
    }

    Word coordinates(const Fields &args, Word start, Word type, Word count)
    {
        require(count && count <= 4 && start + count <= args.size());
        Word parts[4];
        for (Word i = 0; i < count; ++i) {
            const auto value = argument(args[start + i]);
            require(value.type == type);
            parts[i] = value.id;
        }
        if (count == 1) return parts[0];
        const auto result = id();
        code.insert(code.end(), {((count + 3) << 16) | CompositeConstruct, vectorType(type, count), result});
        code.insert(code.end(), parts, parts + count);
        return result;
    }

    Word texelOffset(const Resource &resource, const Fields &args, Word start, bool *dynamic = nullptr, bool gather = false)
    {
        const auto count = resource.axes();
        Word offsets[3]{};
        bool active = false;
        for (Word i = 0; i < (gather ? 2u : 3u); ++i) {
            const auto &source = args[start + i];
            if (source == "i32 undef") continue;
            Word offset;
            if (!value32(source, offset)) {
                require(dynamic && !resource.cube() && i < count && (!gather || count == 2));
                *dynamic = true;
            } else {
                if (!offset) continue;
                require(i < count && !resource.cube() && (gather || offset + 8u < 16u));
                offsets[i] = offset;
            }
            active = true;
        }
        if (!active) return 0;
        if (dynamic && *dynamic) {
            output.gatherExtended = true;
            output.programmableOffset |= !gather;
            for (Word i = 0; i < count; ++i) {
                const auto &source = args[start + i];
                offsets[i] = source == "i32 undef" ? constant(0, Sint) : operation(Bitcast, Sint, indexValue(source));
            }
            if (count == 1) return offsets[0];
            const auto result = id();
            code.insert(code.end(), {((count + 3) << 16) | CompositeConstruct, vectorType(Sint, count), result});
            code.insert(code.end(), offsets, offsets + count);
            return result;
        }
        if (count == 1) return constant(offsets[0], Sint);
        for (Word i = 0; i < count; ++i) offsets[i] = constant(offsets[i], Sint);
        const auto result = id(), type = vectorType(Sint, count);
        types.insert(types.end(), {((count + 3) << 16) | ConstantComposite, type, result});
        types.insert(types.end(), offsets, offsets + count);
        return result;
    }

    void dimensions(const RawCall &instruction)
    {
        const auto &a = instruction.args;
        require(a.size() == 3);
        const auto &resource = handle(a[1]);
        require(resource.kind < 2);
        auto &components = vectors[instruction.result];
        if (resource.shape == 11 || resource.shape == 12) {
            const Word element = (resource.stride & 2) ? scalar("i16") : Uint;
            const auto length = storageVariable(resource, false, element).words;
            if (resource.stride) {
                components[0] = {Uint, operation(UDiv, Uint, length, constant(resource.stride / scalarBytes(element)))};
                components[1] = {Uint, constant(resource.stride)};
            } else components[0] = {Uint, operation(IMul, Uint, length, constant(4))};
            return;
        }
        DescriptorIndex selected;
        const auto object = imageDescriptor(resource, ImageAccess::Query, &selected);
        if (resource.logicalCount && resource.shape == 10) {
            components[0] = {Uint, selected.length};
            return;
        }
        imageCapabilities.insert(50);
        const auto count = resource.coordinates() - resource.cube();
        const auto type = vectorType(Uint, count);
        Word size, valid = selected.valid;
        if (!resource.kind && !resource.multisampled() && resource.shape != 10) {
            auto levels = operation(ImageQueryLevels, Uint, object);
            if (selected.valid) {
                const auto bounded = id();
                emit(code, Select, {Uint, bounded, selected.valid, levels, constant(0)});
                levels = bounded;
            }
            components[3] = {Uint, levels};
            auto level = a[2] == "i32 undef" ? constant(0) : indexValue(a[2]);
            if (level != constant(0)) {
                valid = operation(ULess, Boolean, level, levels);
                const auto bounded = id();
                emit(code, Select, {Uint, bounded, valid, level, constant(0)});
                level = bounded;
            }
            size = operation(ImageQuerySizeLod, type, object, level);
        } else {
            size = operation(ImageQuerySize, type, object);
            if (resource.multisampled()) {
                auto samples = operation(ImageQuerySamples, Uint, object);
                if (selected.valid) {
                    const auto bounded = id();
                    emit(code, Select, {Uint, bounded, selected.valid, samples, constant(0)});
                    samples = bounded;
                }
                components[3] = {Uint, samples};
            }
        }
        for (Word i = 0; i < count; ++i) {
            Word value = size;
            if (count > 1) {
                value = id();
                emit(code, CompositeExtract, {Uint, value, size, i});
            }
            if (valid) {
                const auto bounded = id();
                emit(code, Select, {Uint, bounded, valid, value, constant(0)});
                value = bounded;
            }
            components[i] = {Uint, value};
        }
    }

    void samplePosition(const RawCall &instruction, bool textureSample)
    {
        const auto &a = instruction.args;
        require(a.size() == (textureSample ? 3u : 2u));
        Word count;
        if (textureSample) {
            const auto &resource = handle(a[1]);
            require(resource.multisampled());
            imageCapabilities.insert(50);
            count = operation(ImageQuerySamples, Uint, imageDescriptor(resource, ImageAccess::Query));
        } else {
            require(stage == ShaderStage::Fragment);
            count = constant(sampleCount);
        }
        if (!sampleOffsets) {
            output.standardSamplePositions = true;
            constexpr std::int8_t offsets2[2][2] = {{4, 4}, {-4, -4}};
            std::array<Word, 32> offsets{};
            offsets[0] = constant(0);
            const auto append = [&](const auto &positions) {
                for (std::size_t i = 0; i < std::size(positions); ++i)
                    offsets[std::size(positions) + i] = constant((positions[i][0] & 15u) | ((positions[i][1] & 15u) << 4));
            };
            append(standardRasterSampleOffsets1);
            append(offsets2);
            append(standardRasterSampleOffsets4);
            append(standardRasterSampleOffsets8);
            append(projectedRasterSampleOffsets);
            const auto array = arrayType(Uint, static_cast<Word>(offsets.size())), initial = id();
            types.insert(types.end(), {((static_cast<Word>(offsets.size()) + 3) << 16) | ConstantComposite, array, initial});
            types.insert(types.end(), offsets.begin(), offsets.end());
            sampleOffsets = id();
            emit(globals, Variable, {pointerType(array, 6), sampleOffsets, 6, initial});
        }
        const auto index = indexValue(a.back());
        const auto valid = operation(ULess, Boolean, index, count);
        const auto slot = id(), bounded = id();
        emit(code, Select, {Uint, slot, valid, operation(IAdd, Uint, count, index), constant(0)});
        emit(code, Select, {Uint, bounded, operation(ULess, Boolean, slot, constant(32)), slot, constant(0)});
        const auto pointer = operation(AccessChain, pointerType(Uint, 6), sampleOffsets, bounded);
        const auto packed = operation(Load, Uint, pointer);
        auto &components = vectors[instruction.result];
        for (Word axis = 0; axis < 2; ++axis) components[axis] = {Float, sampleOffset(packed, 4 * axis)};
    }

    Word sampleOffset(Word packed, Word start)
    {
        const auto value = id();
        emit(code, BitFieldSExtract, {Uint, value, packed, constant(start), constant(4)});
        const auto offset = operation(ConvertSToF, Float, operation(Bitcast, Sint, value));
        return operation(FMul, Float, offset, constant(0x3d800000, Float));
    }

    void evaluateAttribute(const RawCall &instruction, Word op)
    {
        const auto &a = instruction.args;
        require(stage == ShaderStage::Fragment && a.size() == 93u - op &&
                (instruction.type == "float" || instruction.type == "half"));
        const auto found = signature.find({0, integer(a[1])});
        require(found != signature.end());
        const auto &element = found->second;
        const auto component = integer(a[3]), width = std::max(element.width, 1u);
        require(element.type == Float && element.interpolation <= 7 && component < width);
        const auto type = vectorType(Float, width);
        auto pointer = element.variable;
        if (element.vertices) {
            const auto vertexType = element.rows > 1 ? arrayType(type, element.rows) : type;
            pointer = operation(AccessChain, pointerType(vertexType, 1), pointer, constant(0));
        }
        if (element.rows > 1)
            pointer = operation(AccessChain, pointerType(type, 1), pointer, boundedIndex(a[2], element.rows));
        else require(!integer(a[2]));
        const auto result = id();
        if (element.interpolation == 1) emit(code, Load, {type, result, pointer});
        else {
            output.interpolationFunction = true;
            if (!glsl) glsl = id();
            if (op == 89) emit(code, ExtInst, {type, result, glsl, 76, pointer});
            else if (op == 88) {
                const auto sample = operation(Bitcast, Sint, boundedIndex(a[4], sampleCount));
                emit(code, ExtInst, {type, result, glsl, 77, pointer, sample});
            } else {
                const auto offset = id();
                emit(code, CompositeConstruct, {vectorType(Float, 2), offset, sampleOffset(indexValue(a[4]), 0),
                                                sampleOffset(indexValue(a[5]), 0)});
                emit(code, ExtInst, {type, result, glsl, 78, pointer, offset});
            }
        }
        auto scalarValue = result;
        if (width > 1) {
            scalarValue = id();
            emit(code, CompositeExtract, {Float, scalarValue, result, component});
        }
        values[instruction.result] = inputChannel(Float, scalarValue, instruction.type);
    }

    Word resultMask(const RawCall &instruction) const
    {
        const auto it = resultMasks.find(instruction.result);
        return it == resultMasks.end() ? 0 : it->second;
    }

    Word imageResult(Op opcode, Word type, Word result, const Words &operands, Word active)
    {
        Word nativeType = type, nativeResult = result;
        if (active) {
            output.sparseResidency = true;
            auto &structure = sparseResultTypes[type];
            if (!structure) {
                structure = id();
                emit(types, TypeStruct, {structure, Uint, type});
            }
            nativeType = structure;
            nativeResult = id();
            require(opcode >= ImageSampleImplicitLod && opcode <= ImageRead);
            opcode = opcode == ImageRead ? ImageSparseRead :
                static_cast<Op>(ImageSparseSampleImplicitLod + (opcode - ImageSampleImplicitLod));
        }
        code.insert(code.end(), {((3u + static_cast<Word>(operands.size())) << 16) | opcode, nativeType, nativeResult});
        code.insert(code.end(), operands.begin(), operands.end());
        if (!active) return 0;
        const auto status = id(), missing = id();
        emit(code, CompositeExtract, {Uint, status, nativeResult, 0});
        emit(code, CompositeExtract, {type, result, nativeResult, 1});
        const auto resident = operation(ImageSparseTexelsResident, Boolean, status);
        emit(code, Select, {Uint, missing, operation(LogicalAnd, Boolean, active,
            operation(LogicalEqual, Boolean, resident, constant(0, Boolean))), constant(1), constant(0)});
        return missing;
    }

    Word sparseAccess(const Resource &resource, Word object, const DescriptorIndex &selected, Word coord, Word level,
                      Word offset = 0)
    {
        imageCapabilities.insert(50);
        const auto count = resource.coordinates();
        const auto type = vectorType(Uint, count);
        Word valid = selected.valid ? selected.valid : constant(1, Boolean);
        const auto check = [&](Word test) { valid = operation(LogicalAnd, Boolean, valid, test); };
        Word extent;
        if (!resource.kind && !resource.multisampled() && resource.shape != 10) {
            check(operation(ULess, Boolean, level, operation(ImageQueryLevels, Uint, object)));
            const auto mip = id();
            emit(code, Select, {Uint, mip, valid, level, constant(0)});
            extent = operation(ImageQuerySizeLod, type, object, mip);
        } else {
            extent = operation(ImageQuerySize, type, object);
            if (resource.multisampled())
                check(operation(ULess, Boolean, level, operation(ImageQuerySamples, Uint, object)));
        }
        const auto channel = [&](Word value, Word width, Word axis, Word scalarType) {
            if (width == 1) return value;
            const auto lane = id();
            emit(code, CompositeExtract, {scalarType, lane, value, axis});
            return lane;
        };
        for (Word i = 0; i < count; ++i) {
            auto position = channel(coord, count, i, Uint);
            if (offset && i < resource.axes()) {
                const auto delta = channel(offset, resource.axes(), i, Sint);
                position = operation(IAdd, Uint, position, operation(Bitcast, Uint, delta));
            }
            check(operation(ULess, Boolean, position, channel(extent, count, i, Uint)));
        }
        return valid;
    }

    StorageAccess sparseBuffer(Resource resource, Word element)
    {
        resource.probeBytes = scalarBytes(element);
        resource.kind = 0;
        resource.shape = 10;
        resource.component = 5;
        DescriptorIndex selected;
        const auto object = imageDescriptor(resource, ImageAccess::Read, &selected);
        if (!selected.length) {
            imageCapabilities.insert(50);
            const auto size = operation(ImageQuerySize, Uint, object);
            auto valid = operation(UGreaterEqual, Boolean, size, selected.prefix);
            if (selected.valid) valid = operation(LogicalAnd, Boolean, valid, selected.valid);
            selected.length = id();
            emit(code, Select, {Uint, selected.length, valid, operation(ISub, Uint, size, selected.prefix), constant(0)});
        }
        return {object, selected.prefix, selected.length, element};
    }

    Word sparseWord(const StorageAccess &access, Word index, Word inStructure, Value &status)
    {
        auto valid = operation(ULess, Boolean, index, access.words);
        if (inStructure) valid = operation(LogicalAnd, Boolean, valid, inStructure);
        const auto addressId = id(), vector = id(), channel = id(), result = id();
        emit(code, Select, {Uint, addressId, valid, operation(IAdd, Uint, access.prefix, index), constant(0)});
        const auto missing = imageResult(ImageFetch, vectorType(Uint, 4), vector, {access.pointer, addressId}, valid);
        status = {Uint, status.id ? operation(BitwiseOr, Uint, status.id, missing) : missing};
        emit(code, CompositeExtract, {Uint, channel, vector, 0});
        emit(code, Select, {Uint, result, valid, channel, constant(0)});
        return access.element == Uint ? result : operation(UConvert, access.element, result);
    }

    Word sampledImage(const Resource &resource, const Resource &sampler, Word *active = nullptr)
    {
        require(sampler.kind == 3);
        if (!samplerType) {
            samplerType = id();
            emit(types, TypeSampler, {samplerType});
        }
        const auto image = imageType(resource);
        auto &sampledType = sampledTypes[image];
        if (!sampledType) {
            sampledType = id();
            emit(types, TypeSampledImage, {sampledType, image});
        }
        DescriptorIndex selected;
        const auto object = descriptor(resource, image, StorageBinding::Kind::Image, ImageAccess::Read, &selected);
        if (active) {
            imageCapabilities.insert(50);
            *active = operation(INotEqual, Boolean, operation(ImageQueryLevels, Uint, object), constant(0));
            if (selected.valid) *active = operation(LogicalAnd, Boolean, *active, selected.valid);
        }
        const auto state = descriptor(sampler, samplerType, StorageBinding::Kind::Sampler);
        const auto result = operation(SampledImage, sampledType, object, state);
        return resource.count > 1 || sampler.count > 1 ? nonUniform(result) : result;
    }

    void sampleTexture(const RawCall &instruction, Word op)
    {
        const auto &a = instruction.args;
        const bool gather = op == 73 || op == 74 || op == 223;
        const bool comparison = op == 64 || op == 65 || op == 74 || op == 224 || op == 254 || op == 255;
        const bool bias = op == 61 || op == 255;
        const bool gradients = op == 63 || op == 254;
        const bool level = op == 62 || op == 65 || op == 224;
        const auto extra = comparison ? 11u : 10u;
        if (gather) require(a.size() == (op == 223 ? 9u : extra));
        else if (op == 81) require(a.size() == 7);
        else require(a.size() == extra + (gradients ? 7u : bias ? 2u : op == 65 ? 0u : 1u));
        const auto &resource = handle(a[1]);
        auto sampler = handle(a[2]);
        require(!resource.kind && resource.shape && resource.shape <= 9 && !resource.multisampled());
        const auto type = resource.sampleType();
        const auto result = id();
        if (op == 81) {
            require((stage == ShaderStage::Fragment || computeQuads) && (a[6] == "i1 true" || a[6] == "i1 false"));
            if (computeQuads) output.computeDerivatives = true;
            imageCapabilities.insert(50);
            const auto coord = coordinates(a, 3, Float, resource.axes());
            const auto lod = operation(ImageQueryLod, vectorType(Float, 2), sampledImage(resource, sampler), coord);
            emit(code, CompositeExtract, {Float, result, lod, a[6] == "i1 true" ? 0u : 1u});
            values[instruction.result] = {Float, result};
            return;
        }
        require(!comparison || (type == Float && resource.shape != 4));
        if (sampler.parameter == DirectHeapParameter) require(sampler.comparisonSampler == comparison);
        require(type == Float ? instruction.type == "%dx.types.ResRet.f32" || instruction.type == "%dx.types.ResRet.f16" :
                                instruction.type == "%dx.types.ResRet.i32" || instruction.type == "%dx.types.ResRet.i16");
        require(op != 223 || type != Float);
        if (!gather && !level && !gradients) {
            require(stage == ShaderStage::Fragment || computeQuads);
            if (computeQuads) output.computeDerivatives = true;
        }
        require(!gather || resource.dimension() == 1 || resource.cube());
        const auto coord = coordinates(a, 3, Float, resource.coordinates());
        const auto floatValue = [&](Word index) {
            const auto value = argument(a[index]);
            require(value.type == Float);
            return value.id;
        };
        Word auxiliary = 0;
        if (comparison) {
            if (gather) require(a[9] == "i32 undef" || !integer(a[9]));
            auxiliary = floatValue(10);
            if (gather && sampler.parameter == UINT32_MAX) {
                require(sampler.tableOffset < bindingRoot(sampler).samplers.size());
                sampler.comparisonSampler = true;
                sampler.gatherComparison = true;
            }
        } else if (gather) {
            const auto channel = op == 223 ? 0u : integer(a[9]);
            require(channel < 4);
            auxiliary = constant(channel);
        }
        Word mask = 0;
        Words operands;
        if (level || bias) {
            mask = level ? 2u : 1u;
            operands.push_back(op == 65 ? constant(0, Float) : floatValue(extra));
        } else if (gradients) {
            mask = 4;
            operands.push_back(coordinates(a, extra, Float, resource.axes()));
            operands.push_back(coordinates(a, extra + 3, Float, resource.axes()));
        }
        bool dynamic = false;
        const auto offset = texelOffset(resource, a, 7, &dynamic, gather);
        if (!offset && (op == 60 || bias) && !comparison && resource.shape <= 2 &&
            (sampler.parameter != UINT32_MAX || (bindingRoot(sampler).samplerFlags.at(sampler.tableOffset) & SamplerNonNormalized))) {
            if (sampler.parameter == UINT32_MAX) {
                mask = 2;
                operands = {constant(0, Float)};
            } else {
                const auto vector = vectorType(Float, resource.axes());
                auto dx = operation(DPdx, vector, coord), dy = operation(DPdy, vector, coord);
                if (bias) {
                    if (!glsl) glsl = id();
                    auto scale = id();
                    emit(code, ExtInst, {Float, scale, glsl, 29, operands.front()});
                    if (resource.axes() == 2) scale = operation(CompositeConstruct, vector, scale, scale);
                    dx = operation(FMul, vector, dx, scale);
                    dy = operation(FMul, vector, dy, scale);
                }
                mask = 4;
                operands = {dx, dy};
            }
        }
        if (offset) {
            mask |= dynamic ? 16u : 8u;
            operands.push_back(offset);
        }
        if (!(mask & 2u) && !gather && a.back() != "float undef") {
            const auto minimum = floatValue(static_cast<Word>(a.size() - 1));
            if (minimum != constant(0, Float)) {
                output.minLod = true;
                mask |= 128;
                operands.push_back(minimum);
            }
        }
        Op opcode;
        if (gather) opcode = comparison && !sampler.gatherComparison ? ImageDrefGather : ImageGather;
        else if (mask & 6u) opcode = comparison ? ImageSampleDrefExplicitLod : ImageSampleExplicitLod;
        else opcode = comparison ? ImageSampleDrefImplicitLod : ImageSampleImplicitLod;
        const auto resultType = comparison && !gather ? type : vectorType(type, 4);
        Word active = 0;
        const auto sampled = sampledImage(resource, sampler, resultMask(instruction) & 16 ? &active : nullptr);
        Words inputs{sampled, coord};
        if (auxiliary) inputs.push_back(sampler.gatherComparison ? constant(0) : auxiliary);
        if (mask) inputs.push_back(mask);
        inputs.insert(inputs.end(), operands.begin(), operands.end());
        const auto status = imageResult(opcode, resultType, result, inputs, active);
        if (status) vectors[instruction.result][4] = {Uint, status};
        if (sampler.gatherComparison) {
            const auto comparisonFunc = bindingRoot(sampler).samplers[sampler.tableOffset].ComparisonFunc;
            const auto zero = constant(0, Float), one = constant(0x3f800000, Float);
            if (comparisonFunc == D3D12_COMPARISON_FUNC_NEVER || comparisonFunc == D3D12_COMPARISON_FUNC_ALWAYS) {
                const auto value = comparisonFunc == D3D12_COMPARISON_FUNC_ALWAYS ? one : zero;
                std::fill_n(vectors[instruction.result].begin(), 4, inputChannel(Float, value, instruction.type));
                return;
            }
            constexpr Op comparisons[] = {FLess, FEqual, FLessEqual, FGreater, FUnordNotEqual, FGreaterEqual};
            require(comparisonFunc >= D3D12_COMPARISON_FUNC_LESS && comparisonFunc <= D3D12_COMPARISON_FUNC_GREATER_EQUAL);
            const auto reference = id(), ones = id(), zeros = id(), compared = id();
            emit(code, CompositeConstruct, {resultType, reference, auxiliary, auxiliary, auxiliary, auxiliary});
            emit(code, CompositeConstruct, {resultType, ones, one, one, one, one});
            emit(code, CompositeConstruct, {resultType, zeros, zero, zero, zero, zero});
            const auto predicate = operation(comparisons[comparisonFunc - D3D12_COMPARISON_FUNC_LESS],
                                             vectorType(Boolean, 4), reference, result);
            emit(code, Select, {resultType, compared, predicate, ones, zeros});
            unpack(instruction, type, compared);
        } else if (comparison && !gather) {
            std::fill_n(vectors[instruction.result].begin(), 4, inputChannel(Float, result, instruction.type));
        } else unpack(instruction, type, result);
    }

    void texture(const RawCall &instruction, Word op)
    {
        const auto &a = instruction.args;
        require(a.size() == (op == 66 ? 9u : op == 67 ? 10u : 11u));
        const auto &resource = handle(a[1]);
        require(resource.shape >= 1 && resource.shape <= 9);
        if (resource.kind == 1) {
            require(op != 225 || resource.multisampled());
            texel(instruction, resource, op != 66);
            return;
        }
        require(!resource.kind && op == 66 && !resource.cube());
        const auto type = resource.sampleType();
        DescriptorIndex selected;
        const auto object = imageDescriptor(resource, ImageAccess::Read, &selected);
        const auto coord = coordinates(a, 3, Uint, resource.coordinates());
        bool dynamic = false;
        const auto offset = texelOffset(resource, a, 6, &dynamic);
        const Word offsetMask = dynamic ? 16u : 8u;
        const auto result = id(), vector = vectorType(type, 4);
        const auto level = indexValue(a[2]);
        const Word mask = resource.multisampled() ? 64 : 2;
        const auto active = resultMask(instruction) & 16 ? sparseAccess(resource, object, selected, coord, level, offset) : 0;
        Words operands{object, coord, mask | (offset ? offsetMask : 0u)};
        if (offset && resource.multisampled()) operands.push_back(offset);
        operands.push_back(level);
        if (offset && !resource.multisampled()) operands.push_back(offset);
        const auto status = imageResult(ImageFetch, vector, result, operands, active);
        if (status) vectors[instruction.result][4] = {Uint, status};
        unpack(instruction, type, result);
    }

    void texel(const RawCall &instruction, const Resource &resource, bool write)
    {
        const auto &args = instruction.args;
        const bool uav = resource.kind == 1;
        const auto type = imageElement(resource);
        const auto logicalType = resource.sampleType();
        const bool buffer = resource.shape == 10;
        DescriptorIndex selected;
        selected.texel = coordinates(args, buffer || write ? 2 : 3, Uint, resource.coordinates());
        Word sample = 0;
        if (buffer) require(args[3] == "i32 undef");
        else {
            require(uav);
            if (resource.multisampled()) {
                if (write) sample = args.size() == 11 ? indexValue(args[10]) : constant(0);
                else sample = args[2] == "i32 undef" ? constant(0) : indexValue(args[2]);
            } else if (!write) require(args[2] == "i32 undef" || !integer(args[2]));
            if (!write) require(!texelOffset(resource, args, 6));
        }
        const auto object = imageDescriptor(resource, write ? ImageAccess::Write : ImageAccess::Read, &selected);
        const auto index = selected.texel;
        const auto vector = vectorType(type, 4);
        const auto chooseTexel = [&](Word converted, Word raw) {
            const auto enabled = selected.valid ? operation(LogicalAnd, Boolean, selected.valid, selected.convertTexel) :
                                                 selected.convertTexel;
            const auto mask = id(), result = id();
            emit(code, CompositeConstruct, {vectorType(Boolean, 4), mask, enabled, enabled, enabled, enabled});
            emit(code, Select, {vector, result, mask, converted, raw});
            return result;
        };
        if (write) {
            const auto start = buffer ? 4u : 5u;
            const auto mask = integer(args[start + 4]);
            require(uav && mask && mask <= 15 && !(mask & (mask + 1)));
            Word channels[4];
            for (Word i = 0; i < 4; ++i) {
                if (!(mask & (1u << i))) {
                    channels[i] = constant(0, type);
                    continue;
                }
                channels[i] = outputChannel(logicalType, argument(args[start + i]));
                if (type != logicalType) channels[i] = operation(Bitcast, type, channels[i]);
            }
            auto value = id();
            emit(code, CompositeConstruct, {vector, value, channels[0], channels[1], channels[2], channels[3]});
            if (selected.convertTexel && type == Float) {
                const auto packed = packRgb9e5({channels[0], channels[1], channels[2]});
                const auto encoded = id();
                emit(code, ExtInst, {vector, encoded, glsl, 64, packed});
                value = chooseTexel(encoded, value);
            }
            if (sample) emit(code, ImageWrite, {object, index, value, 64, sample});
            else emit(code, ImageWrite, {object, index, value});
        } else {
            const auto value = id();
            const auto active = resultMask(instruction) & 16 ? sparseAccess(resource, object, selected, index, sample) : 0;
            Words inputs{object, index};
            if (sample) inputs.insert(inputs.end(), {64, sample});
            const auto status = imageResult(uav ? ImageRead : ImageFetch, vector, value, inputs, active);
            if (status) vectors[instruction.result][4] = {Uint, status};
            if (selected.convertTexel && uav && type == Float) {
                if (!glsl) glsl = id();
                const auto packed = id(), alpha = id();
                emit(code, ExtInst, {Uint, packed, glsl, 55, value});
                const auto inside = active ? active : sparseAccess(resource, object, selected, index, sample);
                emit(code, Select, {Float, alpha, inside, constant(0x3f800000, Float), constant(0, Float)});
                unpack(instruction, Float, chooseTexel(unpackRgb9e5(packed, alpha), value));
            } else if (selected.convertTexel && !uav) {
                unpack(instruction, type, value, 3);
                const auto alpha = id(), channel = id();
                emit(code, CompositeExtract, {type, channel, value, 3});
                emit(code, Select, {type, alpha, selected.convertTexel, constant(1, type), channel});
                vectors[instruction.result][3] = inputChannel(type, alpha, instruction.type);
            } else unpack(instruction, logicalType, type == logicalType ? value : operation(Bitcast, vectorType(logicalType, 4), value));
        }
    }

    Word scaledBufferIndex(Word index, Word stride, Word offset = 0, Word shift = 2)
    {
        auto valid = operation(ULessEqual, Boolean, index, constant(UINT32_MAX / stride));
        auto bytes = operation(IMul, Uint, index, constant(stride));
        if (offset && offset != constant(0)) {
            const auto sum = operation(IAdd, Uint, bytes, offset);
            valid = operation(LogicalAnd, Boolean, valid, operation(UGreaterEqual, Boolean, sum, bytes));
            bytes = sum;
        }
        const auto result = id();
        emit(code, Select, {Uint, result, valid, operation(ShiftRightLogical, Uint, bytes, constant(shift)), constant(UINT32_MAX >> shift)});
        return result;
    }

    Word bufferIndex(const Resource &resource, Text index, Text offset, Word shift = 2)
    {
        if (resource.stride) {
            require(!(resource.stride & ((1u << shift) - 1)));
            return scaledBufferIndex(indexValue(index), resource.stride, indexValue(offset), shift);
        }
        require(offset == "i32 undef");
        return operation(ShiftRightLogical, Uint, indexValue(index), constant(shift));
    }

    Word atomic(Op opcode, Word pointer, Word type, Word scope, Word value, Word compare = 0, bool ordered = false)
    {
        const auto result = id(), memory = scope == 1 ? 0x40u : 0x100u;
        const auto semantics = constant(ordered ? memory | 8 : 0);
        const bool signedOperand = type == Sint || type == Sint64;
        if (signedOperand) {
            value = operation(Bitcast, type, value);
            if (compare) compare = operation(Bitcast, type, compare);
        }
        if (compare)
            emit(code, opcode, {type, result, pointer, constant(scope), semantics, constant(ordered ? memory | 2 : 0), value, compare});
        else emit(code, opcode, {type, result, pointer, constant(scope), semantics, value});
        return signedOperand ? operation(Bitcast, type == Sint64 ? Uint64 : Uint, result) : result;
    }

    void atomicResource(const RawCall &instruction, bool exchange)
    {
        const auto &a = instruction.args;
        require(a.size() == 7 && (instruction.type == "i32" || instruction.type == "i64"));
        auto resource = handle(a[1]);
        const Word start = exchange ? 2 : 3;
        require(resource.kind == 1 && !resource.multisampled());
        constexpr Op operations[] = {AtomicIAdd, AtomicAnd, AtomicOr, AtomicXor, AtomicSMin, AtomicSMax,
                                     AtomicUMin, AtomicUMax, AtomicExchange};
        const auto kind = exchange ? 0 : integer(a[2]);
        require(kind < std::size(operations));
        const auto opcode = exchange ? AtomicCompareExchange : operations[kind];
        const auto valueType = scalar(instruction.type);
        Word pointer, type = valueType;
        const bool signedMinMax = opcode == AtomicSMin || opcode == AtomicSMax;
        if (type == Uint64 && (!resource.component || resource.integerTexelBuffer())) {
            require(resource.shape == 10 || resource.shape == 11 || resource.shape == 12);
            if (signedMinMax) type = Sint64;
            const auto access = storageVariable(resource, false, type);
            const auto index = resource.shape == 10 ? indexValue(a[start]) : bufferIndex(resource, a[start], a[start + 1], 3);
            pointer = address(resource, index, &access);
            output.bufferInt64Atomics = true;
        } else if (resource.integerTexelBuffer()) {
            pointer = address(resource, indexValue(a[start]));
        } else if (resource.component) {
            require(resource.component == 4 || resource.component == 5 ||
                    (resource.component == 9 && (exchange || opcode == AtomicExchange)));
            if (type == Uint64) {
                require(resource.shape < 10 && resource.component != 9);
                resource.component = signedMinMax ? 4 : 5;
                resource.imageFormat = signedMinMax ? 41 : 40;
                output.imageInt64Atomics = true;
            }
            type = imageElement(resource);
            DescriptorIndex selected;
            selected.texel = coordinates(a, start, Uint, resource.coordinates());
            const auto image = imageDescriptor(resource, ImageAccess::Atomic, &selected);
            pointer = id();
            emit(code, ImageTexelPointer, {pointerType(type, 11), pointer, image, selected.texel, constant(0)});
            if (resource.count > 1) nonUniform(pointer);
        } else {
            pointer = address(resource, bufferIndex(resource, a[start], a[start + 1]));
        }
        const auto input = argument(a[6]);
        const auto compare = exchange ? argument(a[5]) : Value{valueType, 0};
        require(input.type == valueType && compare.type == valueType);
        values[instruction.result] = {valueType, atomic(opcode, pointer, type, 1, input.id, compare.id)};
    }

    bool includeWaveHelpers = false;

    bool waveHelperAttribute() const
    {
        for (const auto &part : module.lines) {
            if (!begins(part, "attributes #") || part.find("\"waveops-include-helper-lanes\"") == Text::npos) continue;
            Text attributes = part;
            token(attributes);
            const auto group = token(attributes);
            Fields entries, entry;
            require(module.get("!dx.entryPoints", entries) && entries.size() == 1 &&
                    module.get(entries[0], entry) && entry.size() == 5);
            const auto symbol = entry[0].find('@');
            require(symbol != Text::npos);
            const auto prefix = "define void " + entry[0].substr(symbol) + "() ";
            for (const auto &source : module.lines) {
                auto line = rawCode(source);
                if (!begins(line, prefix)) continue;
                line.remove_prefix(prefix.size());
                if (token(line) == group) return true;
            }
        }
        return false;
    }

    Word waveIdentity(Op opcode, Word type)
    {
        const auto sign = 1ull << (scalarBytes(type) * 8 - 1);
        const auto infinity = type == Double ? 0x7ff0000000000000ull : type == Half ? 0x7c00ull : 0x7f800000ull;
        switch (opcode) {
            case GroupIMul: return constant(1, type);
            case GroupFMul: return operand("1.0", type);
            case GroupSMin: return constant(sign - 1, type);
            case GroupSMax: return constant(sign, type);
            case GroupAnd:
            case GroupUMin: return constant(sign | (sign - 1), type);
            case GroupFMin: return constant(infinity, type);
            case GroupFMax: return constant(sign | infinity, type);
            default: return constant(0, type);
        }
    }

    void wave(const RawCall &instruction, Word op)
    {
        enum : Word { Basic = 1, Vote = 2, Arithmetic = 4, Ballot = 8, Shuffle = 16, Quad = 128 };
        auto &features = output.subgroupOperations;
        if (!features && stage == ShaderStage::Fragment) includeWaveHelpers = waveHelperAttribute();
        features |= Basic;
        const auto &a = instruction.args;
        const auto &name = instruction.result;
        const auto scope = constant(3);
        Word helper = 0;
        if (stage == ShaderStage::Fragment && !includeWaveHelpers && op != 111 && op != 112 &&
            op != 122 && op != 123 && op != 222) {
            if (canDiscard) {
                output.demoteToHelper = true;
                helper = id();
                emit(code, IsHelperInvocation, {Boolean, helper});
            } else helper = builtin(23, 0);
        }
        const auto masked = [&](Word type, Word value, Word identity) {
            const auto result = id();
            emit(code, Select, {type, result, helper, identity, value});
            return result;
        };
        const auto firstLane = [&]() {
            features |= Ballot | Vote;
            const auto active = operation(LogicalEqual, Boolean, helper, constant(0, Boolean));
            const auto none = operation(GroupAll, Boolean, scope, helper);
            const auto eligible = operation(LogicalOr, Boolean, active, none);
            const auto mask = operation(GroupBallot, vectorType(Uint, 4), scope, eligible);
            return operation(GroupBallotFindLSB, Uint, scope, mask);
        };
        const auto readFirst = [&](Value value) {
            features |= Shuffle;
            const auto result = id();
            emit(code, GroupShuffle, {value.type, result, scope, value.id, firstLane()});
            return result;
        };
        if (op <= 112) {
            require(a.size() == 1);
            if (op == 110) values[name] = {Boolean, helper ?
                operation(IEqual, Boolean, builtin(41, 0), firstLane()) : operation(GroupElect, Boolean, scope)};
            else values[name] = {Uint, builtin(op == 111 ? 41 : 36, 0)};
            return;
        }
        require(a.size() >= 2);
        const auto x = argument(a[1]);
        if (wide(x.type) || narrow(x.type)) output.subgroupExtendedTypes = true;
        if (op >= 165 && op <= 167) {
            const auto maskType = vectorType(Uint, 4);
            features |= PartitionedSubgroup;
            const auto activeMask = [&](Word bits) {
                features |= Ballot;
                const auto active = helper ? operation(LogicalEqual, Boolean, helper, constant(0, Boolean))
                                           : constant(1, Boolean);
                const auto live = operation(GroupBallot, maskType, scope, active);
                return operation(BitwiseAnd, maskType, bits, live);
            };
            if (op == 165) {
                require(a.size() == 2);
                unpack(instruction, Uint, activeMask(operation(GroupPartition, maskType, x.id)));
                return;
            }
            require(a.size() == (op == 166 ? 8u : 6u));
            const auto mask = id();
            emit(code, CompositeConstruct, {maskType, mask, indexValue(a[2]), indexValue(a[3]), indexValue(a[4]), indexValue(a[5])});
            auto partition = activeMask(mask);
            if (helper) {
                const auto zero = constant(0);
                const auto empty = id();
                emit(code, CompositeConstruct, {maskType, empty, zero, zero, zero, zero});
                const auto key = id();
                const auto isHelper = id();
                const auto boolMask = vectorType(Boolean, 4);
                emit(code, CompositeConstruct, {boolMask, isHelper, helper, helper, helper, helper});
                emit(code, Select, {maskType, key, isHelper, empty, partition});
                partition = operation(GroupPartition, maskType, key);
            }
            features |= Arithmetic;
            Value input = x;
            Op opcode = GroupIAdd;
            if (op == 167) {
                require(x.type == Boolean);
                input = {Uint, id()};
                emit(code, Select, {Uint, input.id, x.id, constant(1), constant(0)});
            } else {
                constexpr Op operations[] = {GroupIAdd, GroupAnd, GroupOr, GroupXor, GroupIMul};
                const auto kind = integer(a[6]);
                require(kind < std::size(operations) && integer(a[7]) <= 1 && x.type != Boolean);
                if (family(x.type) == Float) {
                    require(kind == 0 || kind == 4);
                    opcode = kind == 0 ? GroupFAdd : GroupFMul;
                } else opcode = operations[kind];
            }
            const auto result = id();
            emit(code, opcode, {input.type, result, scope, 8, input.id, partition});
            values[name] = {input.type, result};
        } else if (op == 222) {
            require(a.size() == 3 && x.type == Boolean && instruction.type == "i1");
            const auto all = integer(a[2]);
            require(all <= 1);
            features |= Quad;
            output.quadControl = true;
            values[name] = {Boolean, operation(all ? GroupQuadAll : GroupQuadAny, Boolean, x.id)};
        } else if (op <= 115) {
            require(a.size() == 2 && (x.type == Boolean || op == 115));
            features |= Vote;
            const auto opcode = op == 113 ? GroupAny : op == 114 ? GroupAll : GroupAllEqual;
            const auto value = !helper ? x.id : masked(x.type, x.id, op == 115 ? readFirst(x) : constant(op == 114, Boolean));
            values[name] = {Boolean, operation(opcode, Boolean, scope, value)};
        } else if (op == 116 || op == 135 || op == 136) {
            require(a.size() == 2 && x.type == Boolean);
            features |= Ballot;
            const auto predicate = helper ? masked(Boolean, x.id, constant(0, Boolean)) : x.id;
            const auto mask = operation(GroupBallot, vectorType(Uint, 4), scope, predicate);
            if (op == 116) unpack(instruction, Uint, mask);
            else {
                const auto count = id();
                emit(code, GroupBallotBitCount, {Uint, count, scope, op == 135 ? 0u : 2u, mask});
                values[name] = {Uint, count};
            }
        } else if (op == 118) {
            require(a.size() == 2);
            features |= Ballot;
            values[name] = {x.type, helper ? readFirst(x) : operation(GroupBroadcastFirst, x.type, scope, x.id)};
        } else if (op == 117 || op == 122 || op == 123) {
            require(a.size() == 3);
            features |= op == 117 ? Shuffle : Quad;
            if (op == 123) require(integer(a[2]) <= 2);
            const auto lane = op == 123 ? constant(integer(a[2])) : indexValue(a[2]);
            const auto opcode = op == 117 ? GroupShuffle : op == 122 ? GroupQuadBroadcast : GroupQuadSwap;
            const auto result = id();
            const auto value = helper ? masked(x.type, x.id, constant(0, x.type)) : x.id;
            emit(code, opcode, {x.type, result, scope, value, lane});
            values[name] = {x.type, result};
        } else {
            features |= Arithmetic;
            require(a.size() == (op == 120 ? 3u : 4u) && x.type != Boolean);
            const auto kind = integer(a[2]);
            Op opcode;
            if (op == 120) {
                constexpr Op bitwise[] = {GroupAnd, GroupOr, GroupXor};
                require(family(x.type) == Uint && kind < std::size(bitwise));
                opcode = bitwise[kind];
            } else {
                constexpr Op functions[][3] = {
                    {GroupIAdd, GroupIAdd, GroupFAdd}, {GroupIMul, GroupIMul, GroupFMul},
                    {GroupSMin, GroupUMin, GroupFMin}, {GroupSMax, GroupUMax, GroupFMax}
                };
                const auto sign = integer(a[3]);
                require(kind < std::size(functions) && sign <= 1 && (op == 119 || kind < 2));
                opcode = functions[kind][family(x.type) == Float ? 2 : sign];
            }
            const auto result = id();
            const auto value = helper ? masked(x.type, x.id, waveIdentity(opcode, x.type)) : x.id;
            emit(code, opcode, {x.type, result, scope, op == 121 ? 2u : 0u, value});
            values[name] = {x.type, result};
        }
    }

    Value integerBits(Word op, Value x)
    {
        require(family(x.type) == Uint);
        const bool pair = x.type == Uint64;
        if (op == 34) {
            const auto sign = operation(ShiftRightArithmetic, x.type, x.id, constant(scalarBytes(x.type) * 8 - 1));
            x.id = operation(BitwiseXor, x.type, x.id, sign);
        }
        if (x.type == Uint16) x.id = operation(UConvert, Uint, x.id);
        auto parts = pair ? splitWords(x.id) : std::array<Word, 2>{x.id, 0};
        if (op == 30) {
            const auto low = operation(BitReverse, Uint, parts[0]);
            if (x.type == Uint16)
                return {Uint16, operation(UConvert, Uint16, operation(ShiftRightLogical, Uint, low, constant(16)))};
            return {x.type, pair ? joinWords(x.type, operation(BitReverse, Uint, parts[1]), low) : low};
        }
        if (op == 31) {
            const auto low = operation(BitCount, Uint, parts[0]);
            return {Uint, pair ? operation(IAdd, Uint, low, operation(BitCount, Uint, parts[1])) : low};
        }
        if (!glsl) glsl = id();
        const bool high = op != 32;
        const auto missing = constant(UINT32_MAX);
        for (auto &part : parts) {
            if (!part) break;
            const auto index = id();
            emit(code, ExtInst, {Uint, index, glsl, high ? 75u : 73u, part});
            if (high) {
                part = id();
                emit(code, Select, {Uint, part, operation(IEqual, Boolean, index, missing), missing,
                                    operation(ISub, Uint, constant(x.type == Uint16 ? 15 : 31), index)});
            } else part = index;
        }
        if (!pair) return {Uint, parts[0]};
        const auto first = parts[high], second = parts[!high];
        const auto fallback = id(), result = id();
        emit(code, Select, {Uint, fallback, operation(IEqual, Boolean, second, missing), missing,
                            operation(IAdd, Uint, second, constant(32))});
        emit(code, Select, {Uint, result, operation(IEqual, Boolean, first, missing), fallback, first});
        return {Uint, result};
    }

    Word unpackByte(Word packed, Word channel, bool sign)
    {
        const auto result = id();
        emit(code, sign ? BitFieldSExtract : BitFieldUExtract,
             {Uint, result, packed, constant(channel * 8), constant(8)});
        return result;
    }

    Word extendedInteger(Op opcode, Word x, Word y)
    {
        if (!integerPair) {
            integerPair = id();
            emit(types, TypeStruct, {integerPair, Uint, Uint});
        }
        return operation(opcode, integerPair, x, y);
    }

    bool libraryResource(Text line)
    {
        const auto name = token(line);
        if (!begins(name, "%") || token(line) != "=") return false;
        const auto opcode = token(line);
        if (opcode != "load" && opcode != "getelementptr") return false;
        if (begins(line, "inbounds ")) token(line);
        Fields parts;
        if (!tuple("!{" + std::string(line) + "}", parts) || parts.size() < 2) return false;
        auto pointer = Text(parts[1]);
        const auto indirect = pointer.find("getelementptr ");
        if (indirect != Text::npos) {
            auto expression = pointer.substr(indirect);
            token(expression);
            if (begins(expression, "inbounds ")) token(expression);
            if (!begins(expression, "(") || expression.back() != ')') return false;
            if (!tuple("!{" + std::string(expression.substr(1, expression.size() - 2)) + "}", parts) ||
                parts.size() < 2) return false;
            pointer = parts[1];
        }
        const auto at = pointer.rfind("* ");
        if (at == Text::npos) return false;
        const auto found = libraryResources.find(pointer.substr(at + 2));
        if (found == libraryResources.end()) return false;
        auto resource = found->second;
        if (opcode == "getelementptr" || indirect != Text::npos) {
            require(parts.size() == 4 && integer(parts[2]) == 0 && resource.indexOperand.empty());
            Word index = 0;
            if (value32(parts[3], index)) {
                require(index < resource.count);
                resource.index += index;
                resource.count = 1;
            } else {
                require(begins(parts[3], "i32 %"));
                resource.indexOperand = parts[3];
            }
        }
        require(libraryResources.emplace(std::string(name), std::move(resource)).second);
        return true;
    }

    Word accelerationStructure(Text argumentText)
    {
        const auto &resource = handle(argumentText);
        require(!resource.kind && resource.shape == 16);
        if (!accelerationType) {
            accelerationType = id();
            emit(types, TypeAccelerationStructure, {accelerationType});
        }
        return descriptor(resource, accelerationType, StorageBinding::Kind::AccelerationStructure);
    }

    void declareRayQueries()
    {
        if (queryFlags.empty()) return;
        output.rayQuery = true;
        if (!rayQueryType) {
            rayQueryType = id();
            emit(types, TypeRayQuery, {rayQueryType});
        }
        const auto count = static_cast<Word>(queryFlags.size());
        const auto state = [&](Word element) {
            const auto variable = id(), type = count == 1 ? element : arrayType(element, count);
            emit(globals, Variable, {pointerType(type, 6), variable, 6});
            return variable;
        };
        rayQueries = state(rayQueryType);
        queryMaxima = state(Float);
        queryActive = state(Boolean);
        if (std::all_of(queryFlags.begin(), queryFlags.end(), [&](Word flags) { return flags == queryFlags.front(); }))
            return;
        const auto flagsType = arrayType(Uint, count), initializer = id();
        for (auto &flags : queryFlags) flags = constant(flags);
        types.insert(types.end(), {((count + 3) << 16) | ConstantComposite, flagsType, initializer});
        types.insert(types.end(), queryFlags.begin(), queryFlags.end());
        queryFlagArray = id();
        emit(globals, Variable, {pointerType(flagsType, 6), queryFlagArray, 6, initializer});
    }

    Word transformType()
    {
        if (!rayTransformType) {
            rayTransformType = id();
            emit(types, TypeMatrix, {rayTransformType, vectorType(Float, 3), 4});
        }
        return rayTransformType;
    }

    Word queryElement(Word type, Word variable, Word index)
    {
        return queryFlags.size() == 1 ? variable : operation(AccessChain, pointerType(type, 6), variable, index);
    }

    void queryFunction(Word functionId, Word type)
    {
        if (!functionId) return;
        const auto functionType = id(), index = id(), read = id(), done = id(), start = id();
        emit(types, TypeFunction, {functionType, type, Uint});
        emit(code, Function, {type, functionId, 0, functionType});
        emit(code, FunctionParameter, {Uint, index});
        emit(code, Label, {start});
        const auto query = queryElement(rayQueryType, rayQueries, index);
        Word valid, fallback, active = 0;
        if (type == Boolean) {
            active = queryElement(Boolean, queryActive, index);
            valid = operation(Load, Boolean, active);
            fallback = constant(0, Boolean);
        } else {
            const auto kind = operation(RayQueryIntersectionType, Uint, query, constant(1));
            valid = operation(INotEqual, Boolean, kind, constant(0));
            fallback = operation(Load, Float, queryElement(Float, queryMaxima, index));
        }
        emit(code, SelectionMerge, {done, 0});
        emit(code, BranchConditional, {valid, read, done});
        emit(code, Label, {read});
        const auto value = active ? operation(RayQueryProceed, Boolean, query) :
            operation(RayQueryIntersectionT, Float, query, constant(1));
        if (active) emit(code, Store, {active, value});
        emit(code, Branch, {done});
        emit(code, Label, {done});
        const auto result = id();
        emit(code, Phi, {type, result, value, read, fallback, start});
        emit(code, ReturnValue, {result});
        emit(code, FunctionEnd, {});
    }

    void queryFunctions()
    {
        queryFunction(committedDistance, Float);
        queryFunction(proceedQuery, Boolean);
        committedDistance = proceedQuery = 0;
    }

    void rayQuery(const RawCall &instruction, Word op)
    {
        const auto &a = instruction.args;
        require(a.size() >= 2 && rayQueries);
        const auto index = indexValue(a[1]);
        if (op == 180 || op == 200) {
            const auto type = op == 180 ? Boolean : Float;
            require(a.size() == 2 && scalar(instruction.type) == type);
            auto &functionId = op == 180 ? proceedQuery : committedDistance;
            if (!functionId) functionId = id();
            const auto result = id();
            emit(code, FunctionCall, {type, result, functionId, index});
            values[instruction.result] = {type, result};
            return;
        }
        const auto query = queryElement(rayQueryType, rayQueries, index);
        if (op == 179) {
            require(a.size() == 13 && instruction.type == "void");
            const auto structure = accelerationStructure(a[2]);
            auto flags = indexValue(a[3]);
            if (queryFlagArray || queryFlags.front()) {
                const auto fixed = queryFlagArray ?
                    operation(Load, Uint, operation(AccessChain, pointerType(Uint, 6), queryFlagArray, index)) :
                    constant(queryFlags.front());
                flags = operation(BitwiseOr, Uint, flags, fixed);
            }
            const auto origin = coordinates(a, 5, Float, 3), direction = coordinates(a, 9, Float, 3);
            const auto minimum = argument(a[8]), maximum = argument(a[12]);
            require(minimum.type == Float && maximum.type == Float);
            emit(code, Store, {queryElement(Float, queryMaxima, index), maximum.id});
            emit(code, Store, {queryElement(Boolean, queryActive, index), constant(1, Boolean)});
            emit(code, RayQueryInitialize, {query, structure, flags, indexValue(a[4]), origin, minimum.id, direction, maximum.id});
            return;
        }
        if (op == 181 || op == 182) {
            require(a.size() == 2 && instruction.type == "void");
            if (op == 181) emit(code, Store, {queryElement(Boolean, queryActive, index), constant(0, Boolean)});
            else emit(code, RayQueryConfirmIntersection, {query});
            return;
        }
        if (op == 183) {
            require(a.size() == 3 && instruction.type == "void");
            const auto t = argument(a[2]);
            require(t.type == Float);
            emit(code, RayQueryGenerateIntersection, {query, t.id});
            return;
        }
        const auto type = scalar(instruction.type);
        const auto &name = instruction.result;
        if (op == 190) {
            require(a.size() == 2 && type == Boolean);
            const auto opaque = operation(RayQueryCandidateAABBOpaque, Boolean, query);
            values[name] = {Boolean, operation(LogicalNot, Boolean, opaque)};
            return;
        }
        if (op >= 186 && op <= 189) {
            require(a.size() == 4 && type == Float);
            const auto row = integer(a[2]), column = integer(a[3]);
            require(row < 3 && column < 4);
            const auto transform = operation(op & 1 ? RayQueryWorldToObject : RayQueryObjectToWorld,
                                             transformType(), query, constant(op >= 188));
            const auto result = id();
            emit(code, CompositeExtract, {Float, result, transform, column, row});
            values[name] = {Float, result};
            return;
        }
        Op opcode;
        Word component = Uint, width = 1, intersection = 0;
        switch (op) {
        case 184: case 185: opcode = RayQueryIntersectionType; intersection = constant(op == 184); break;
        case 191: case 192: opcode = RayQueryFrontFace; component = Boolean; intersection = constant(op == 192); break;
        case 193: case 194:
            opcode = RayQueryBarycentrics; component = Float; width = 2; intersection = constant(op == 194); break;
        case 195: opcode = RayQueryFlags; break;
        case 196: case 197:
            opcode = op == 196 ? RayQueryWorldOrigin : RayQueryWorldDirection; component = Float; width = 3; break;
        case 198: opcode = RayQueryTMin; component = Float; break;
        case 199: opcode = RayQueryIntersectionT; component = Float; intersection = constant(0); break;
        case 214: case 215: opcode = RayQueryRecordOffset; intersection = constant(op == 215); break;
        default: {
            require(op >= 201 && op <= 212);
            constexpr Op fields[] = {RayQueryInstanceId, RayQueryInstanceCustomIndex, RayQueryGeometryIndex,
                                     RayQueryPrimitiveIndex, RayQueryObjectOrigin, RayQueryObjectDirection};
            const auto field = (op - 201) % std::size(fields);
            opcode = fields[field];
            intersection = constant(op >= 207);
            if (field >= 4) { component = Float; width = 3; }
            break;
        }
        }
        require(type == component && a.size() == (width == 1 ? 2u : 3u));
        auto result = operation(opcode, vectorType(type, width), query, intersection);
        if (width > 1) {
            const auto channel = integer(a[2]);
            require(channel < width);
            const auto vector = result;
            result = id();
            emit(code, CompositeExtract, {type, result, vector, channel});
        }
        values[name] = {type, result};
    }

    struct NodeHandle {
        Word first = 0, slots = 0, slot = 0, valid = 0;
    };
    struct NodeRecords {
        Word base = 0, stride = 0, count = 0;
    };
    std::map<std::string, NodeHandle, std::less<>> nodeHandles;
    std::map<std::string, NodeRecords, std::less<>> nodeRecords;
    Word graphControl = 0, graphBacking = 0, graphCounters = 0, groupReserve = 0;

    Word graphBuffer(Word parameter)
    {
        const bool writable = parameter != GraphControlParameter;
        auto &variable = parameter == GraphCounterParameter ? graphCounters : writable ? graphBacking : graphControl;
        if (!variable) {
            variable = declareStorage({parameter, UINT32_MAX, 0, writable});
            if (writable) emit(decorations, Decorate, {variable, 23});
        }
        return variable;
    }

    Word graphAddress(Word parameter, Word index)
    {
        const auto variable = graphBuffer(parameter), result = id();
        emit(code, AccessChain, {scalarPointer, result, variable, constant(0), index});
        return result;
    }

    Word controlWord(Word offset, Word slot = 0)
    {
        const auto index = slot ? operation(IAdd, Uint, slot, constant(offset)) : constant(offset);
        return operation(Load, Uint, graphAddress(GraphControlParameter, index));
    }

    Word graphSelect(Word valid, Word accepted, Word rejected)
    {
        const auto result = id();
        emit(code, Select, {Uint, result, valid, accepted, rejected});
        return result;
    }

    Word graphSlots(Word outputIndex) const
    {
        require(outputIndex <= graphNode->outputs.size());
        std::uint64_t slots = 0;
        for (Word i = 0; i < outputIndex; ++i) slots += graphNode->outputs[i].targets.size();
        require(slots <= (UINT32_MAX - 8) / 4);
        return static_cast<Word>(slots);
    }

    Word nodeFirstRecord()
    {
        const auto &group = output.groupSize;
        const auto threads = group[0] * group[1] * group[2];
        auto index = operation(IAdd, Uint, builtin(26, 1), operation(IMul, Uint, builtin(26, 2), controlWord(5)));
        index = operation(IAdd, Uint, builtin(26, 0), operation(IMul, Uint, index, controlWord(4)));
        if (graphNode->wire.launch == 3)
            return operation(IAdd, Uint, operation(IMul, Uint, index, constant(threads)), builtin(29, 0));
        const auto records = graphNode->wire.inputMaxRecords;
        return operation(IMul, Uint, index, constant(records ? records : threads));
    }

    Word nodeReservation(Word counter, Word count, bool thread)
    {
        if (thread) return atomic(AtomicIAdd, graphAddress(GraphCounterParameter, counter), Uint, 1, count);
        if (!groupReserve) groupReserve = id();
        const auto result = id();
        emit(code, FunctionCall, {Uint, result, groupReserve, counter, count});
        return result;
    }

    void groupReservationFunction()
    {
        require(output.sharedMemoryBytes <= UINT32_MAX - 4);
        output.sharedMemoryBytes += 4;
        const auto reserveType = id(), counter = id(), count = id(), shared = id();
        emit(types, TypeFunction, {reserveType, Uint, Uint, Uint});
        emit(globals, Variable, {pointerType(Uint, 4), shared, 4});
        emit(code, Function, {Uint, groupReserve, 0, reserveType});
        emit(code, FunctionParameter, {Uint, counter});
        emit(code, FunctionParameter, {Uint, count});
        emit(code, Label, {id()});
        const auto first = operation(IEqual, Boolean, builtin(29, 0), constant(0));
        const auto leader = id(), done = id();
        emit(code, SelectionMerge, {done, 0});
        emit(code, BranchConditional, {first, leader, done});
        emit(code, Label, {leader});
        const auto previous = id();
        emit(code, AtomicIAdd, {Uint, previous, graphAddress(GraphCounterParameter, counter), constant(1), constant(0x48), count});
        emit(code, Store, {shared, previous});
        emit(code, Branch, {done});
        emit(code, Label, {done});
        emit(code, ControlBarrier, {constant(2), constant(1), constant(0x148)});
        const auto result = operation(Load, Uint, shared);
        emit(code, ControlBarrier, {constant(2), constant(2), constant(0x108)});
        emit(code, ReturnValue, {result});
        emit(code, FunctionEnd, {});
    }

    void nodeInstruction(const RawCall &instruction, Word op)
    {
        const auto &a = instruction.args;
        const auto &name = instruction.result;
        if (op == 253) {
            require(a.size() == 1 && instruction.type == "i32");
            values[name] = {Uint, controlWord(3)};
            return;
        }
        require(a.size() >= 2);
        if (op == 250) {
            require(a.size() == 2 && integer(a[1]) == 0);
            auto base = controlWord(0), count = constant(1);
            const auto stride = controlWord(1);
            if (graphNode->wire.launch != 1) {
                const auto index = nodeFirstRecord();
                if (graphNode->wire.launch == 2) {
                    const auto &group = output.groupSize;
                    const auto records = graphNode->wire.inputMaxRecords;
                    const auto limit = constant(records ? records : group[0] * group[1] * group[2]);
                    const auto remaining = operation(ISub, Uint, controlWord(2), index);
                    count = graphSelect(operation(ULess, Boolean, remaining, limit), remaining, limit);
                }
                const auto first = operation(IAdd, Uint, index, controlWord(7));
                base = operation(IAdd, Uint, base, operation(IMul, Uint, first, stride));
            }
            nodeRecords[name] = {base, stride, count};
            return;
        }
        if (op == 247) {
            require(a.size() == 2);
            const auto index = integer(a[1]), first = graphSlots(index);
            const auto slots = graphSlots(index + 1) - first;
            nodeHandles[name] = {first, slots, constant(first * 4), constant(slots != 0, Boolean)};
            return;
        }
        auto operandName = Text(a[1]);
        const auto kind = token(operandName);
        if (kind == "%dx.types.NodeRecordHandle") {
            const auto found = nodeRecords.find(operandName);
            require(found != nodeRecords.end());
            const auto &record = found->second;
            if (op == 251) {
                require(a.size() == 3);
                nodeRecords[name] = record;
            } else if (op == 239) {
                require(a.size() == 3 && instruction.type.find(" addrspace(6)*") != Text::npos);
                const auto index = indexValue(a[2]);
                const auto offset = operation(IAdd, Uint, record.base, operation(IMul, Uint, index, record.stride));
                const auto valid = operation(ULess, Boolean, index, record.count);
                values[name] = {Uint, graphSelect(valid, offset, constant(UINT32_MAX / 4))};
            } else if (op == 242) {
                require(a.size() == 2 && instruction.type == "i32");
                values[name] = {Uint, record.count};
            } else if (op == 241) {
                require(a.size() == 2 && instruction.type == "void");
                emit(code, MemoryBarrier, {constant(1), constant(0x44)});
            } else if (op == 243) {
                require(a.size() == 2 && graphNode->wire.launch == 1 && (graphNode->wire.inputFlags & 0x100));
                const auto counter = controlWord(8 + graphSlots(graphNode->wire.outputCount) * 4);
                emit(code, ControlBarrier, {constant(2), constant(1), constant(0x48)});
                const auto previous = nodeReservation(counter, constant(1), false);
                const auto groups = operation(IMul, Uint, controlWord(4), operation(IMul, Uint, controlWord(5), controlWord(6)));
                values[name] = {Boolean, operation(IEqual, Boolean, operation(IAdd, Uint, previous, constant(1)), groups)};
            } else throw Unsupported{};
            return;
        }
        require(kind == "%dx.types.NodeHandle");
        const auto found = nodeHandles.find(operandName);
        require(found != nodeHandles.end());
        auto handle = found->second;
        if (op == 248 || op == 249) {
            require(a.size() == 3);
            if (op == 248) {
                const auto index = indexValue(a[2]);
                handle.valid = operation(ULess, Boolean, index, constant(handle.slots));
                const auto bounded = graphSelect(handle.valid, index, constant(0));
                handle.slot = operation(IMul, Uint, operation(IAdd, Uint, bounded, constant(handle.first)), constant(4));
            }
            nodeHandles[name] = handle;
            return;
        }
        const auto capacity = handle.slots ? controlWord(11, handle.slot) : constant(0);
        const auto valid = operation(LogicalAnd, Boolean, handle.valid, operation(INotEqual, Boolean, capacity, constant(0)));
        if (op == 252) {
            require(a.size() == 2 && instruction.type == "i1");
            values[name] = {Boolean, valid};
            return;
        }
        require((op == 238 || op == 240) && a.size() == 4 && (a[3] == "i1 true" || a[3] == "i1 false"));
        if (!handle.slots) {
            if (op == 238) nodeRecords[name] = {constant(0), constant(0), constant(0)};
            return;
        }
        const auto count = graphSelect(valid, indexValue(a[2]), constant(0));
        const auto counter = graphSelect(valid, controlWord(8, handle.slot), constant(UINT32_MAX / 4));
        const auto previous = nodeReservation(counter, count, a[3] == "i1 true");
        if (op == 240) return;
        const auto stride = controlWord(10, handle.slot);
        const auto base = operation(IAdd, Uint, controlWord(9, handle.slot), operation(IMul, Uint, previous, stride));
        const auto remaining = operation(ISub, Uint, capacity, previous);
        const auto fits = operation(LogicalAnd, Boolean, operation(ULessEqual, Boolean, previous, capacity),
                                    operation(ULessEqual, Boolean, count, remaining));
        nodeRecords[name] = {base, stride, graphSelect(fits, count, constant(0))};
    }

    void call(const RawCall &instruction)
    {
        const auto &a = instruction.args;
        require(!a.empty());
        const auto op = integer(a[0]);
        const auto &name = instruction.result;
        if (graphNode && ((op >= 238 && op <= 243) || (op >= 247 && op <= 253))) {
            nodeInstruction(instruction, op);
            return;
        }
        if ((rayKind || graphNode) && op == 160) {
            require(a.size() == 2 && instruction.type == "%dx.types.Handle");
            const auto at = a[1].rfind(' ');
            require(at != Text::npos);
            const auto found = libraryResources.find(a[1].substr(at + 1));
            require(found != libraryResources.end());
            const auto &resource = found->second;
            const auto index = resource.indexOperand.empty() ? "i32 " + std::to_string(resource.index) : resource.indexOperand;
            auto binding = resolveBinding(resource, index);
            if (!resource.indexOperand.empty()) binding.relativeIndex = true;
            require(handles.emplace(name, std::move(binding)).second);
            return;
        }
        if (rayKind && ((op >= 141 && op <= 159) || op == 161 || op == 213)) {
            rayInstruction(instruction, op);
            return;
        }
        if (op >= 179 && op <= 215 && op != 213) {
            rayQuery(instruction, op);
            return;
        }
        if (op == 170) {
            require(stage == ShaderStage::Mesh && payload.id && name == payloadSymbol && values.emplace(name, payload).second);
            return;
        }
        if (op == 173) {
            require(stage == ShaderStage::Amplification && payload.id && a.size() == 5 && begins(instruction.name, "@dx.op.dispatchMesh."));
            if (begins(payloadSymbol, "%")) {
                const auto type = payloadTypes.at(payloadName).type;
                const auto source = operand(payloadSymbol, pointerType(type, 7));
                const auto &group = output.groupSize;
                Word done = 0;
                if (group[0] != 1 || group[1] != 1 || group[2] != 1) {
                    const auto first = operation(IEqual, Boolean, builtin(29, 0), constant(0));
                    const auto leader = id();
                    done = id();
                    emit(code, SelectionMerge, {done, 0});
                    emit(code, BranchConditional, {first, leader, done});
                    emit(code, Label, {leader});
                }
                emit(code, Store, {payload.id, operation(Load, type, source)});
                if (done) {
                    emit(code, Branch, {done});
                    emit(code, Label, {done});
                }
            } else require(operand(payloadSymbol, payload.type) == payload.id);
            taskGroups = {indexValue(a[1]), indexValue(a[2]), indexValue(a[3])};
            return;
        }
        if (op == 78 || op == 79) {
            atomicResource(instruction, op == 79);
            return;
        }
        if (op == 80 || op == 244 || op == 245 || (graphNode && op == 246)) {
            require(a.size() == (op == 80 ? 2u : 3u));
            const auto flags = integer(a.back());
            Word memory, semantics;
            if (op == 80) {
                require(flags && flags < 16 && (workgroupStage() || flags == 2));
                memory = (flags & 6 ? 1u : 0u) | (flags & 8 ? 2u : 0u);
                semantics = (flags & 1) | (flags & 2 ? 4u : 2u);
            } else {
                if (op == 245) require(handle(a[1]).kind == 1);
                memory = op == 244 ? integer(a[1]) : 1;
                if (graphNode && (memory & 12)) memory = (memory & ~12u) | 1;
                const auto available = workgroupStage() ? 3u : 1u;
                if (memory == 15) memory = available;
                require(!(memory & ~available) && flags <= 7 && (workgroupStage() || !(flags & 3)) &&
                        (!(flags & 2) || memory) && (!(flags & 4) || (memory & 1)));
                semantics = flags;
            }
            const auto scope = constant((semantics & 4) || !workgroupStage() ? 1 : 2);
            const auto order = constant((memory ? 8 : 0) | (memory & 1 ? 0x840 : 0) | (memory & 2 ? 0x100 : 0));
            if (semantics & 1) emit(code, ControlBarrier, {constant(2), scope, order});
            else if (memory) emit(code, MemoryBarrier, {scope, order});
            return;
        }
        if (op == 256 || op == 257) {
            require(stage == ShaderStage::Vertex && instruction.type == "i32" && a.size() == 1);
            values[name] = {Uint, drawParameter(op == 256 ? 4424 : 4425)};
            return;
        }
        if (op == 221) {
            require(a.size() == 1 && instruction.type == "i1");
            if (stage != ShaderStage::Fragment) values[name] = {Boolean, constant(0, Boolean)};
            else if (canDiscard) {
                output.demoteToHelper = true;
                const auto helper = id();
                emit(code, IsHelperInvocation, {Boolean, helper});
                values[name] = {Boolean, helper};
            } else values[name] = {Boolean, builtin(23, 0)};
            return;
        }
        if ((op >= 110 && op <= 123) || op == 135 || op == 136 || (op >= 165 && op <= 167) || op == 222) {
            if (op == 122 || op == 123 || op == 222) {
                if (canDiscard) output.demoteToHelper = true;
                const auto &size = output.groupSize;
                if (computeQuads && !(size[0] * size[1] * size[2] % 4)) output.computeDerivatives = true;
            }
            wave(instruction, op);
            return;
        }
        if (op >= 87 && op <= 89) {
            evaluateAttribute(instruction, op);
            return;
        }
        if (op == 138) {
            require(stage != ShaderStage::Compute && a.size() == 1 && instruction.type == "i32");
            values[name] = {Uint, constant(0)};
            return;
        }
        if (op == 168) {
            require(stage == ShaderStage::Mesh && a.size() == 3);
            emit(code, SetMeshOutputs, {indexValue(a[1]), indexValue(a[2])});
            return;
        }
        if (op == 169) {
            require(stage == ShaderStage::Mesh && a.size() == 5);
            const bool lines = outputMode == 5269;
            const Word type = vectorType(Uint, lines ? 2 : 3);
            if (!meshIndices) {
                meshIndices = id();
                const auto array = arrayType(type, output.meshPrimitives);
                emit(globals, Variable, {pointerType(array, 3), meshIndices, 3});
                emit(decorations, Decorate, {meshIndices, 11, lines ? 5295u : 5296u});
            }
            const auto pointer = id(), indices = id();
            emit(code, AccessChain, {pointerType(type, 3), pointer, meshIndices, boundedIndex(a[1], output.meshPrimitives)});
            if (lines) emit(code, CompositeConstruct, {type, indices, indexValue(a[2]), indexValue(a[3])});
            else emit(code, CompositeConstruct, {type, indices, indexValue(a[2]), indexValue(a[3]), indexValue(a[4])});
            emit(code, Store, {pointer, indices});
            return;
        }
        const bool meshStore = op == 171 || op == 172;
        if (op == 4 || op == 5 || op == 103 || op == 104 || op == 106 || op == 137 || meshStore) {
            require(stage != ShaderStage::Compute && a.size() == (meshStore ? 6u : op == 104 ? 4u : 5u));
            if (meshStore) require(stage == ShaderStage::Mesh);
            if (op == 5) require(!patchPhase);
            if (op == 103 || op == 106) require(patchPhase);
            if (op == 104) require(stage == ShaderStage::Domain || patchPhase);
            const Word side = op == 4 || op == 137 ? 0 : op == 5 || op == 103 || op == 171 ? 1 : 2;
            const auto entry = signature.find({side, integer(a[1])});
            require(entry != signature.end());
            const auto &element = entry->second;
            const auto component = integer(a[3]);
            require(component < std::max(1u, element.width));
            const bool fragmentPosition = stage == ShaderStage::Fragment && op == 4 &&
                builtins.count(15) && builtins.at(15) == element.variable;
            if (fragmentPosition && component == 2) output.readsFragmentDepth = true;
            Word vertex = 0, row = 0;
            if (op == 137) {
                require(stage == ShaderStage::Fragment && element.vertices == 3);
                const auto index = integer(a[4]);
                require(index < element.vertices);
                vertex = constant(index);
            } else if (stage == ShaderStage::Fragment && element.vertices) {
                require(op == 4 && a[4] == "i32 undef");
                vertex = constant(0);
            } else if (element.vertices)
                vertex = op == 5 ? builtin(8, 0) : boundedIndex(a[meshStore ? 5 : 4], element.vertices);
            else if (op == 4) require(a[4] == "i32 undef");
            if (element.rows > 1 || element.arrayVariable) {
                row = boundedIndex(a[2], element.rows);
                if (element.firstRow) row = operation(IAdd, Uint, row, constant(element.firstRow));
            } else require(!integer(a[2]));
            const auto pointer = signaturePointer(element, vertex, row, component);
            if (op != 5 && op != 106 && !meshStore) {
                auto value = operation(Load, element.type, pointer);
                if (fragmentPosition && component == 3)
                    value = operation(FDiv, Float, constant(0x3f800000, Float), value);
                if (element.type == Boolean) {
                    require(instruction.type == "i32");
                    const auto mask = id();
                    emit(code, Select, {Uint, mask, value, constant(UINT32_MAX), constant(0)});
                    values[name] = {Uint, mask};
                } else {
                    auto channel = inputChannel(element.type, value, instruction.type);
                    if (element.drawBase) {
                        require(channel.type == Uint);
                        channel.id = operation(ISub, Uint, channel.id, drawParameter(element.drawBase));
                    }
                    values[name] = channel;
                }
            } else {
                const auto value = argument(a[4]);
                const auto channel = element.type == Boolean && value.type == Uint ?
                    operation(INotEqual, Boolean, value.id, constant(0)) : outputChannel(element.type, value);
                emit(code, Store, {pointer, channel});
            }
            return;
        }
        if (op == 75 || op == 76) {
            samplePosition(instruction, op == 75);
            return;
        }
        if (op == 77 || op == 90 || op == 91) {
            require(stage == ShaderStage::Fragment && a.size() == 1);
            if (op == 77) values[name] = {Uint, constant(sampleCount)};
            else if (output.replaySamples) values[name] = {Uint, op == 90 ? sampleIndex : pixelCoverage};
            else if (op == 90) {
                output.sampleRateShading = true;
                values[name] = {Uint, builtin(18, 0)};
            } else {
                const auto pointer = operation(AccessChain, pointerType(Uint, 1), coverageVariable(false), constant(0));
                values[name] = {Uint, operation(Load, Uint, pointer)};
            }
            return;
        }
        if (op == 82) {
            require(stage == ShaderStage::Fragment && a.size() == 2);
            const auto condition = argument(a[1]);
            require(condition.type == Boolean);
            if (!discardFunction) discardFunction = id();
            emit(code, FunctionCall, {Void, id(), discardFunction, condition.id});
            return;
        }
        if (op == 101) {
            require(a.size() == 3);
            const auto type = scalar("double");
            values[name] = {type, joinWords(type, indexValue(a[1]), indexValue(a[2]))};
            return;
        }
        if (op == 102) {
            require(a.size() == 2);
            const auto value = argument(a[1]);
            require(value.type == Double);
            unpack(instruction, Uint, operation(Bitcast, vectorType(Uint, 2), value.id), 2);
            return;
        }
        if (op >= 124 && op <= 129) {
            require(a.size() == 2);
            const auto value = argument(a[1]);
            const Word type = scalar(instruction.type);
            require(scalarBytes(type) == (2u << ((op - 124) / 2)) && scalarBytes(value.type) == scalarBytes(type));
            require(family(value.type) == (op & 1 ? Float : Uint) && family(type) == (op & 1 ? Uint : Float));
            values[name] = {type, operation(Bitcast, type, value.id)};
            return;
        }
        if (op >= 132 && op <= 134) {
            require(a.size() == 2);
            const auto value = argument(a[1]);
            require(value.type == Double);
            if (op == 132) values[name] = {Float, operation(FConvert, Float, value.id)};
            else {
                if (!glsl) glsl = id();
                const auto finite = id(), bounded = id();
                emit(code, Select, {Double, finite, operation(IsNan, Boolean, value.id), constant(0, Double), value.id});
                emit(code, ExtInst, {Double, bounded, glsl, 43, finite, operand(op == 133 ? "-2147483648" : "0", Double),
                                     operand(op == 133 ? "2147483647" : "4294967295", Double)});
                values[name] = {Uint, op == 133 ? operation(Bitcast, Uint, operation(ConvertFToS, Sint, bounded)) :
                                                  operation(ConvertFToU, Uint, bounded)};
            }
            return;
        }
        if (op == 131) {
            require(a.size() == 2 && instruction.type == "float");
            if (!glsl) glsl = id();
            const auto pair = id(), value = id();
            emit(code, ExtInst, {vectorType(Float, 2), pair, glsl, 62, indexValue(a[1])});
            emit(code, CompositeExtract, {Float, value, pair, 0});
            values[name] = {Float, value};
            return;
        }
        if ((op >= 6 && op <= 29) || (op >= 83 && op <= 86)) {
            require(a.size() == 2);
            const auto x = argument(a[1]);
            require(x.type == Float || x.type == Half || (x.type == Double && (op <= 11 || op == 22 || (op >= 24 && op <= 29))));
            if (op >= 83) {
                constexpr Op gradients[] = {DPdxCoarse, DPdyCoarse, DPdxFine, DPdyFine};
                require(stage == ShaderStage::Fragment || computeQuads);
                if (computeQuads) output.computeDerivatives = true;
                derivatives = true;
                values[name] = {x.type, operation(gradients[op - 83], x.type, x.id)};
            } else if (op == 8 || op == 9) {
                values[name] = {Boolean, operation(op == 8 ? IsNan : IsInf, Boolean, x.id)};
            } else if (op == 10 || op == 11) {
                const auto bits = x.type == Double ? splitWords(x.id)[1] : operation(Bitcast, Uint, x.type == Half ?
                    operation(CompositeConstruct, vectorType(Half, 2), x.id, constant(0, Half)) : x.id);
                const Word mask = x.type == Double ? 0x7ff00000 : x.type == Half ? 0x7c00 : 0x7f800000;
                const auto exponent = operation(BitwiseAnd, Uint, bits, constant(mask));
                const auto finite = operation(ULess, Boolean, exponent, constant(mask));
                values[name] = {Boolean, op == 10 ? finite :
                    operation(ULess, Boolean, operation(ISub, Uint, exponent, constant(1)), constant(mask - 1))};
            } else {
                if (!glsl) glsl = id();
                constexpr Word unary[] = {4, 81, 0, 0, 0, 0, 14, 13, 15, 17, 16, 18, 20, 19, 21,
                                          29, 10, 30, 31, 32, 2, 8, 9, 3};
                const auto result = id();
                if (op == 7)
                    emit(code, ExtInst, {x.type, result, glsl, unary[op - 6], x.id, constant(0, x.type), operand("1", x.type)});
                else {
                    auto input = x.id;
                    if (x.type == Float && !preserveDenorms && (op == 22 || op >= 26)) {
                        const auto bits = operation(Bitcast, Uint, input);
                        const auto magnitude = operation(BitwiseAnd, Uint, bits, constant(0x7fffffff));
                        const auto denorm = operation(ULess, Boolean, magnitude, constant(0x00800000));
                        const auto sign = operation(BitwiseAnd, Uint, bits, constant(0x80000000));
                        const auto flushed = id();
                        emit(code, Select, {Uint, flushed, denorm, sign, bits});
                        input = operation(Bitcast, Float, flushed);
                    }
                    emit(code, ExtInst, {x.type, result, glsl, unary[op - 6], input});
                }
                values[name] = {x.type, result};
            }
            return;
        }
        if (op >= 30 && op <= 34) {
            require(a.size() == 2);
            const auto result = integerBits(op, argument(a[1]));
            require(result.type == scalar(instruction.type));
            values[name] = result;
            return;
        }
        if (op >= 35 && op <= 40) {
            require(a.size() == 3);
            const auto x = argument(a[1]), y = argument(a[2]);
            require(x.type == y.type && family(x.type) == (op <= 36 ? Float : Uint));
            if (!glsl) glsl = id();
            constexpr Word binary[] = {80, 79, 42, 39, 41, 38};
            const auto result = id();
            if (op == 37 || op == 38) {
                const auto type = signedType(x.type);
                const auto left = operation(Bitcast, type, x.id), right = operation(Bitcast, type, y.id);
                emit(code, ExtInst, {type, result, glsl, binary[op - 35], left, right});
                values[name] = {x.type, operation(Bitcast, x.type, result)};
            } else {
                emit(code, ExtInst, {x.type, result, glsl, binary[op - 35], x.id, y.id});
                values[name] = {x.type, result};
            }
            return;
        }
        if (op >= 41 && op <= 45) {
            require(a.size() == 3);
            const auto x = indexValue(a[1]), y = indexValue(a[2]);
            auto &pair = vectors[name];
            if (op == 43) {
                const auto zero = operation(IEqual, Boolean, y, constant(0));
                const auto divisor = id();
                emit(code, Select, {Uint, divisor, zero, constant(1), y});
                for (Word i = 0; i < 2; ++i) {
                    const auto value = operation(i ? UMod : UDiv, Uint, x, divisor);
                    pair[i] = {Uint, id()};
                    emit(code, Select, {Uint, pair[i].id, zero, constant(UINT32_MAX), value});
                }
            } else {
                const auto opcode = op == 41 ? SMulExtended : op == 42 ? UMulExtended : op == 44 ? IAddCarry : ISubBorrow;
                unpack(instruction, Uint, extendedInteger(opcode, x, y), 2);
                if (op <= 42) std::swap(pair[0], pair[1]);
                else pair[1] = {Boolean, operation(INotEqual, Boolean, pair[1].id, constant(0))};
            }
            return;
        }
        if (op == 50) {
            require(a.size() == 4 && instruction.type == "i32");
            const auto reference = indexValue(a[1]), source = indexValue(a[2]);
            auto sum = indexValue(a[3]);
            for (Word shift = 0; shift < 32; shift += 8) {
                const auto x = id(), y = id(), difference = id(), masked = id();
                emit(code, BitFieldUExtract, {Uint, x, reference, constant(shift), constant(8)});
                emit(code, BitFieldUExtract, {Uint, y, source, constant(shift), constant(8)});
                emit(code, Select, {Uint, difference, operation(UGreater, Boolean, x, y),
                                    operation(ISub, Uint, x, y), operation(ISub, Uint, y, x)});
                emit(code, Select, {Uint, masked, operation(IEqual, Boolean, x, constant(0)), constant(0), difference});
                sum = operation(IAdd, Uint, sum, masked);
            }
            values[name] = {Uint, sum};
            return;
        }
        if (op >= 51 && op <= 53) {
            require(a.size() == (op == 53 ? 5u : 4u));
            const auto width = operation(BitwiseAnd, Uint, indexValue(a[1]), constant(31));
            const auto offset = operation(BitwiseAnd, Uint, indexValue(a[2]), constant(31));
            const auto available = operation(ISub, Uint, constant(32), offset);
            const auto fits = operation(ULess, Boolean, width, available);
            const auto count = id(), result = id();
            emit(code, Select, {Uint, count, fits, width, available});
            const auto value = indexValue(a[3]);
            if (op == 53)
                emit(code, BitFieldInsert, {Uint, result, indexValue(a[4]), value, offset, count});
            else emit(code, op == 51 ? BitFieldSExtract : BitFieldUExtract, {Uint, result, value, offset, count});
            values[name] = {Uint, result};
            return;
        }
        if (op >= 54 && op <= 56) {
            const Word count = op - 52;
            require(a.size() == count * 2 + 1);
            const auto type = scalar(instruction.type);
            require(type == Float || type == Half);
            const auto vector = vectorType(type, count);
            const Word vectorsIn[] = {id(), id()};
            for (Word j = 0; j < 2; ++j) {
                code.insert(code.end(), {((count + 3) << 16) | CompositeConstruct, vector, vectorsIn[j]});
                for (Word i = 0; i < count; ++i) {
                    const auto channel = argument(a[1 + j * count + i]);
                    require(channel.type == type);
                    code.push_back(channel.id);
                }
            }
            values[name] = {type, operation(Dot, type, vectorsIn[0], vectorsIn[1])};
            return;
        }
        if (op == 162) {
            require(a.size() == 6 && instruction.type == "float");
            const auto accumulator = argument(a[1]);
            require(accumulator.type == Float);
            Word products[2];
            for (Word i = 0; i < 2; ++i) {
                const auto x = argument(a[2 + i]), y = argument(a[4 + i]);
                require(x.type == Half && y.type == Half);
                const auto product = operation(FMul, Half, x.id, y.id);
                emit(decorations, Decorate, {product, 42});
                products[i] = operation(FConvert, Float, product);
            }
            const auto dot = operation(FAdd, Float, products[0], products[1]);
            const auto sum = operation(FAdd, Float, accumulator.id, dot);
            emit(decorations, Decorate, {dot, 42});
            emit(decorations, Decorate, {sum, 42});
            values[name] = {Float, sum};
            return;
        }
        if (op == 163 || op == 164) {
            require(a.size() == 4 && instruction.type == "i32");
            auto sum = indexValue(a[1]);
            const auto x = indexValue(a[2]), y = indexValue(a[3]);
            for (Word i = 0; i < 4; ++i) {
                const auto left = unpackByte(x, i, op == 163), right = unpackByte(y, i, op == 163);
                sum = operation(IAdd, Uint, sum, operation(IMul, Uint, left, right));
            }
            values[name] = {Uint, sum};
            return;
        }
        if (op == 219) {
            require(a.size() == 3 && (instruction.type == "%dx.types.fouri16" || instruction.type == "%dx.types.fouri32"));
            const auto mode = integer(a[1]);
            require(mode <= 1);
            const auto packed = indexValue(a[2]);
            const auto type = instruction.type == "%dx.types.fouri16" ? scalar("i16") : Uint;
            auto &channels = vectors[name];
            for (Word i = 0; i < 4; ++i) {
                const auto value = unpackByte(packed, i, mode == 1);
                channels[i] = {type, type == Uint ? value : operation(UConvert, type, value)};
            }
            return;
        }
        if (op == 220) {
            require(a.size() == 6 && instruction.type == "i32");
            const auto mode = integer(a[1]);
            require(mode <= 2);
            if (mode && !glsl) glsl = id();
            auto packed = constant(0);
            for (Word i = 0; i < 4; ++i) {
                const auto channel = argument(a[2 + i]);
                require(channel.type == Uint || channel.type == Uint16);
                auto value = outputChannel(mode ? Sint : Uint, channel);
                if (mode) {
                    const auto clamped = id();
                    emit(code, ExtInst, {Sint, clamped, glsl, 45, value, constant(mode == 1 ? 0u : 0xffffff80u, Sint),
                                        constant(mode == 1 ? 255u : 127u, Sint)});
                    value = operation(Bitcast, Uint, clamped);
                }
                const auto result = id();
                emit(code, BitFieldInsert, {Uint, result, packed, value, constant(i * 8), constant(8)});
                packed = result;
            }
            values[name] = {Uint, packed};
            return;
        }
        if (op >= 46 && op <= 49) {
            require(a.size() == 4);
            const auto x = argument(a[1]), y = argument(a[2]), z = argument(a[3]);
            const Word type = x.type;
            require(family(type) == (op <= 47 ? Float : Uint) && y.type == type && z.type == type);
            if (op == 47) {
                if (!glsl) glsl = id();
                const auto result = id();
                emit(code, ExtInst, {type, result, glsl, 50, x.id, y.id, z.id});
                values[name] = {type, result};
            } else {
                const auto product = operation(op == 46 ? FMul : IMul, type, x.id, y.id);
                values[name] = {type, operation(op == 46 ? FAdd : IAdd, type, product, z.id)};
            }
            return;
        }
        if (op >= 93 && op <= 96) {
            require(workgroupStage());
            constexpr Word kinds[] = {28, 26, 27, 29};
            require(a.size() == (op == 96 ? 1u : 2u));
            values[name] = {Uint, builtin(kinds[op - 93], op == 96 ? 0 : integer(a[1]))};
            return;
        }
        if (op >= 97 && op <= 99) {
            require(stage == ShaderStage::Geometry && a.size() == 2);
            const auto stream = integer(a[1]);
            require(stream < 4 && (output.geometryStreamMask & (1u << stream)));
            if (op != 98) {
                captureVertex(stream);
                if (output.geometryStreamMask > 1) emit(code, EmitStreamVertex, {constant(stream)});
                else emit(code, EmitVertex, {});
            }
            if (op != 97) {
                if (output.geometryStreamMask > 1) emit(code, EndStreamPrimitive, {constant(stream)});
                else emit(code, EndPrimitive, {});
            }
            return;
        }
        if (op == 105) {
            require(stage == ShaderStage::Domain && a.size() == 2);
            values[name] = {Float, builtin(13, integer(a[1]))};
            return;
        }
        if (op == 100 || op == 107 || op == 108) {
            require(a.size() == 1 && (inputVertices || (op == 108 && stage == ShaderStage::Fragment)));
            if (stage == ShaderStage::Fragment) output.geometryCapability = true;
            if (op == 100) require(stage == ShaderStage::Geometry);
            if (op == 107) require(stage == ShaderStage::Hull && !patchPhase);
            values[name] = {Uint, builtin(op == 108 ? 7 : 8, 0)};
            return;
        }
        if (op == 57) {
            require(a.size() == 5);
            const auto it = resources.find({integer(a[1]), integer(a[2])});
            require(it != resources.end());
            handles.emplace(name, resolveBinding(it->second, a[3]));
            return;
        }
        if (op == 217) {
            require(a.size() == 4);
            Text binding = a[1];
            require(token(binding) == "%dx.types.ResBind");
            Fields parts;
            if (binding == "zeroinitializer") parts = {"i32 0","i32 0","i32 0","i8 0"};
            else require(tuple("!" + std::string(binding), parts) && parts.size() == 4);
            const auto first = integer(parts[0]);
            const auto last = integer(parts[1]);
            const auto space = integer(parts[2]), kind = integer(parts[3]);
            for (const auto &entry : resources) {
                const auto &r = entry.second;
                if (kind == r.kind && r.space == space && first == r.index) {
                    require(last == (r.count == UINT32_MAX ? UINT32_MAX : r.index + r.count - 1));
                    handles.emplace(name, resolveBinding(r, a[2]));
                    return;
                }
            }
            throw Unsupported{};
        }
        if (op == 218) {
            require(a.size() == 4 && instruction.type == "%dx.types.Handle" &&
                    (a[2] == "i1 true" || a[2] == "i1 false") && (a[3] == "i1 true" || a[3] == "i1 false"));
            Resource resource{a[2] == "i1 true" ? 3u : 0u, 0, 0, 0, DirectHeapParameter, false};
            resource.count = UINT32_MAX;
            resource.unannotated = true;
            require(handles.emplace(name, resolveBinding(resource, a[1])).second);
            return;
        }
        if (op == 216) {
            require(a.size() == 3);
            auto resource = handle(a[1], true);
            if (resource.unannotated) annotateHeap(resource, a[2]);
            require(handles.emplace(name, std::move(resource)).second);
            return;
        }
        if (op == 71) {
            require(a.size() == 2 && instruction.type == "i1");
            values[name] = {Boolean, operation(IEqual, Boolean, indexValue(a[1]), constant(0))};
            return;
        }
        if (op == 70) {
            require(a.size() == 3 && instruction.type == "i32");
            const auto &resource = handle(a[1]);
            require(resource.hasCounter && resource.tableOffset != UINT32_MAX);
            const bool increment = a[2] == "i8 1";
            require(increment || a[2] == "i8 -1" || a[2] == "i8 255");
            if (resource.count > 1) {
                auto &slot = storageDescriptor(resource, true);
                if (!slot.updateCounter) slot.updateCounter = id();
                DescriptorIndex selected;
                descriptorIndex(resource, 12, slot, selected);
                const auto valid = selected.length ? operation(INotEqual, Boolean, selected.length, constant(0)) : selected.valid;
                const auto result = id();
                emit(code, FunctionCall, {Uint, result, slot.updateCounter, selected.element,
                                          selected.prefix ? selected.prefix : constant(0), valid,
                                          constant(increment ? 1u : UINT32_MAX)});
                values[name] = {Uint, result};
                return;
            }
            const auto counter = storageVariable(resource, true);
            const auto pointer = address(resource, constant(0), &counter);
            const auto previous = id();
            emit(code, increment ? AtomicIIncrement : AtomicIDecrement, {Uint, previous, pointer, constant(1), constant(0x48)});
            values[name] = {Uint, increment ? previous : operation(ISub, Uint, previous, constant(1))};
            return;
        }
        if (op == 72) {
            dimensions(instruction);
            return;
        }
        if ((op >= 60 && op <= 65) || op == 73 || op == 74 || op == 81 || op == 223 || op == 224 || op == 254 || op == 255) {
            sampleTexture(instruction, op);
            return;
        }
        if (op == 66 || op == 67 || op == 225) {
            texture(instruction, op);
            return;
        }
        const bool write = op == 69 || op == 140;
        const bool cbv = op == 58 || op == 59;
        require((write && a.size() == (op == 69 ? 9u : 10u)) || (cbv && a.size() == (op == 58 ? 4u : 3u)) ||
                (op == 68 && a.size() == 4) || (op == 139 && a.size() == 6));
        const auto &resource = handle(a[1]);
        require((resource.kind == 2) == cbv && (!write || resource.kind == 1));
        if (resource.component) {
            require(resource.shape == 10 && (op == 68 || op == 69));
            texel(instruction, resource, write);
            return;
        }
        const auto suffix = instruction.name.substr(instruction.name.rfind('.') + 1);
        const auto type = scalar(suffix == "f32" ? "float" : suffix == "f64" ? "double" : suffix == "f16" ? "half" : suffix);
        require(type != Boolean);
        const auto consumed = resultMask(instruction);
        const bool sparse = !write && !cbv && (consumed & 16);
        const bool native64 = !sparse && type == Uint64 && (op == 139 || op == 140) && atomicBuffers64.count(resource.key()) &&
            integer(a.back()) >= 8;
        const Word shift = native64 ? 3 : narrow(type) ? 1 : 2;
        Word base;
        if (op == 58) {
            const auto alignment = integer(a[3]);
            require(alignment >= (1u << shift) && !(alignment & (alignment - 1)));
            base = operation(ShiftRightLogical, Uint, indexValue(a[2]), constant(shift));
        } else if (op == 59) base = scaledBufferIndex(indexValue(a[2]), 16, 0, shift);
        else base = bufferIndex(resource, a[2], a[3], shift);
        const Word width = wide(type) && !native64 ? 2 : 1;
        const Word lanes = op == 59 ? 16 / scalarBytes(type) : 4;
        const auto mask = write ? integer(a[8]) : op == 139 ? integer(a[4]) : op == 58 ? 1u : sparse ? std::max(1u, consumed & 15u) :
            (1u << lanes) - 1;
        require(mask && mask < (1u << lanes));
        const Word element = sparse && narrow(type) ? scalar("i16") : native64 || (narrow(type) && !cbv) ? type : Uint;
        const auto access = sparse ? sparseBuffer(resource, element) :
            resource.constant ? StorageAccess{} : storageVariable(resource, false, element);
        for (Word i = 0; i < lanes; ++i) {
            if (!(mask & (1u << i))) continue;
            std::array<Word, 2> bits{};
            Word lane = 0;
            if (write) {
                const auto value = argument(a[4 + i]);
                require(value.type == type);
                if (width == 2) bits = splitWords(value.id);
                else bits[0] = type == element ? value.id : operation(Bitcast, element, value.id);
            }
            for (Word j = 0; j < width; ++j) {
                const auto offset = i * width + j;
                auto index = offset ? operation(IAdd, Uint, base, constant(offset)) : base;
                if (sparse) {
                    Word within = 0;
                    if (resource.stride) {
                        const auto end = (offset + 1) * scalarBytes(element);
                        within = end <= resource.stride ?
                            operation(ULessEqual, Boolean, indexValue(a[3]), constant(resource.stride - end)) : constant(0, Boolean);
                    }
                    bits[j] = sparseWord(access, index, within, vectors[name][4]);
                    continue;
                }
                if (cbv && narrow(type)) {
                    lane = operation(BitwiseAnd, Uint, index, constant(1));
                    index = operation(ShiftRightLogical, Uint, index, constant(1));
                }
                const auto pointer = address(resource, index, &access);
                if (write) {
                    emit(code, Store, {pointer, bits[j]});
                    continue;
                }
                bits[j] = operation(Load, element, pointer);
                if (resource.constant) {
                    const auto count = bindingRoot(resource).parameters[resource.parameter].constants;
                    const auto valid = operation(ULess, Boolean, index, constant(count));
                    const auto selected = id();
                    emit(code, Select, {Uint, selected, valid, bits[j], constant(0)});
                    bits[j] = selected;
                }
            }
            if (!write) {
                Value value{type, bits[0]};
                if (width == 2) value.id = joinWords(type, bits[0], bits[1]);
                else if (lane) {
                    const auto pair = operation(Bitcast, vectorType(type, 2), bits[0]);
                    value.id = operation(VectorExtractDynamic, type, pair, lane);
                } else if (type != element) value.id = operation(Bitcast, type, bits[0]);
                if (op == 58) values[name] = value;
                else vectors[name][i] = value;
            }
        }
    }

    std::pair<Word, Word> arrayShape(Text shape, bool *byteAddressed = nullptr)
    {
        require(shape.size() > 2 && shape.front() == '[' && shape.back() == ']');
        shape = shape.substr(1, shape.size() - 2);
        Word count = 0;
        require(number(token(shape), count) && count && token(shape) == "x");
        if (shape == "i8" && byteAddressed) {
            require(!(count & 3) && count <= 65536);
            *byteAddressed = true;
            return {Uint, count / 4};
        }
        require(count <= 16384);
        const auto type = scalar(shape);
        require(type != Boolean);
        return {type, count};
    }

    static constexpr Word TaskPayload = 5402;
    struct PayloadType {
        Word type = 0, count = 0, bytes = 0, alignment = 1;
        Fields members;
        Words offsets;
    };
    std::map<std::string, PayloadType> payloadTypes;
    std::string payloadName, payloadSymbol;
    Value payload{};
    std::array<Word, 3> taskGroups{};

    const PayloadType &payloadType(const std::string &shape)
    {
        const auto [it, inserted] = payloadTypes.try_emplace(shape);
        auto &layout = it->second;
        if (!inserted) {
            require(layout.type != 0);
            return layout;
        }
        if (begins(shape, "%")) {
            const auto prefix = shape + " = type ";
            for (const auto &part : module.lines) {
                const auto line = rawCode(part);
                if (!begins(line, prefix)) continue;
                require(tuple("!" + std::string(trim(line.substr(prefix.size()))), layout.members));
                break;
            }
            require(!layout.members.empty() && layout.members.size() <= UINT16_MAX - 2);
            Words fields;
            std::uint64_t bytes = 0;
            for (const auto &member : layout.members) {
                const auto &child = payloadType(member);
                fields.push_back(child.type);
                layout.alignment = std::max(layout.alignment, child.alignment);
                bytes = (bytes + child.alignment - 1) / child.alignment * child.alignment;
                if (graphNode) {
                    require(bytes <= UINT32_MAX);
                    layout.offsets.push_back(static_cast<Word>(bytes));
                }
                bytes += child.bytes;
            }
            bytes = (bytes + layout.alignment - 1) / layout.alignment * layout.alignment;
            require(bytes <= (rayKind || graphNode ? UINT32_MAX : output.payloadBytes));
            layout.bytes = static_cast<Word>(bytes);
            layout.type = id();
            types.insert(types.end(), {((2 + Word(fields.size())) << 16) | TypeStruct, layout.type});
            types.insert(types.end(), fields.begin(), fields.end());
        } else if ((begins(shape, "[") && shape.back() == ']') || (begins(shape, "<") && shape.back() == '>')) {
            Text body = Text(shape).substr(1, shape.size() - 2);
            require(number(token(body), layout.count) && layout.count && token(body) == "x");
            layout.members.emplace_back(body);
            const auto &child = payloadType(layout.members.front());
            require(child.bytes && layout.count <= (rayKind || graphNode ? UINT32_MAX : output.payloadBytes) / child.bytes);
            layout.bytes = child.bytes * layout.count;
            layout.alignment = child.alignment;
            if (shape.front() == '<') {
                require(layout.count >= 2 && layout.count <= 4 && child.members.empty());
                layout.type = vectorType(child.type, layout.count);
            } else layout.type = arrayType(child.type, layout.count);
        } else {
            layout.type = scalar(shape);
            require(layout.type != Boolean);
            layout.bytes = layout.alignment = scalarBytes(layout.type);
        }
        return layout;
    }

    static constexpr Word CallableData = 5328, IncomingCallableData = 5329, RayPayload = 5338,
                          HitAttribute = 5339, IncomingRayPayload = 5342;
    std::map<std::pair<Word, Word>, Word> outgoingPayloads;

    Word rayArguments(Text parameters)
    {
        Word unnamed = 0;
        Fields fields;
        require(tuple("!{" + std::string(parameters) + "}", fields));
        const auto expected = rayKind == state_object::rayGenerationKind || rayKind == state_object::intersectionKind ?
            0u : rayKind == state_object::closestHitKind || rayKind == state_object::anyHitKind ? 2u : 1u;
        require(fields.size() == expected);
        for (Word i = 0; i < expected; ++i) {
            const auto &field = fields[i];
            const auto star = field.find('*'), name = field.rfind(" %");
            require(star != Text::npos && (name == Text::npos || name > star));
            const auto &layout = payloadType(field.substr(0, star));
            const auto space = i ? HitAttribute : rayKind == state_object::callableKind ? IncomingCallableData : IncomingRayPayload;
            if (i) require(layout.bytes <= D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES);
            const Value value{pointerType(layout.type, space), id()};
            emit(globals, Variable, {value.type, value.id, space});
            const auto symbol = name == Text::npos ? "%" + std::to_string(unnamed++) : field.substr(name + 1);
            require(values.emplace(symbol, value).second);
        }
        return unnamed;
    }

    void rayInstruction(const RawCall &instruction, Word op)
    {
        const auto &a = instruction.args;
        const auto &name = instruction.result;
        if (op >= 157 && op <= 159) {
            require(a.size() == (op == 157 ? 16u : op == 158 ? 4u : 3u));
            const auto &argumentText = a.back();
            const auto star = argumentText.find('*'), begin = argumentText.rfind(" %");
            require(star != Text::npos && begin != Text::npos && begin > star);
            const auto &layout = payloadType(argumentText.substr(0, star));
            const auto source = values.find(argumentText.substr(begin + 1));
            require(source != values.end() && payloadSpace(source->second.type, layout.type));
            const auto storage = op == 157 ? RayPayload : op == 158 ? HitAttribute : CallableData;
            if (storage == HitAttribute) {
                const auto existing = outgoingPayloads.lower_bound({storage, 0});
                require(layout.bytes <= D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES &&
                        (existing == outgoingPayloads.end() || existing->first.first != storage || existing->first.second == layout.type));
            }
            auto &variable = outgoingPayloads[{storage, layout.type}];
            if (!variable) {
                variable = id();
                emit(globals, Variable, {pointerType(layout.type, storage), variable, storage});
            }
            emit(code, Store, {variable, operation(Load, layout.type, source->second.id)});
            if (op == 158) {
                const auto t = argument(a[1]);
                require(rayKind == state_object::intersectionKind && instruction.type == "i1" && t.type == Float);
                values[name] = {Boolean, operation(ReportIntersection, Boolean, t.id, indexValue(a[2]))};
                return;
            }
            require(instruction.type == "void" && rayKind != state_object::intersectionKind && rayKind != state_object::anyHitKind);
            if (op == 157) {
                const auto origin = coordinates(a, 7, Float, 3), direction = coordinates(a, 11, Float, 3);
                const auto minimum = argument(a[10]), maximum = argument(a[14]);
                require(minimum.type == Float && maximum.type == Float);
                emit(code, TraceRay, {accelerationStructure(a[1]), indexValue(a[2]), indexValue(a[3]), indexValue(a[4]),
                                      indexValue(a[5]), indexValue(a[6]), origin, minimum.id, direction, maximum.id, variable});
            } else emit(code, ExecuteCallable, {indexValue(a[1]), variable});
            emit(code, Store, {source->second.id, operation(Load, layout.type, variable)});
            return;
        }
        const auto type = scalar(instruction.type);
        if (op == 151 || op == 152) {
            require(a.size() == 3 && type == Float);
            const auto row = integer(a[1]), column = integer(a[2]);
            require(row < 3 && column < 4);
            const auto transform = builtinVariable(op == 151 ? 5330 : 5331, transformType());
            const auto pointer = id();
            emit(code, AccessChain, {pointerType(Float, 1), pointer, transform, constant(column), constant(row)});
            values[name] = {Float, operation(Load, Float, pointer)};
            return;
        }
        if (op >= 145 && op <= 150) {
            require(a.size() == 2 && type == (op < 147 ? Uint : Float));
            const auto component = integer(a[1]);
            require(component < 3);
            Word origin = 0;
            if (op == 145 || op == 146) {
                if (!metadataVariable || output.storageParameters[metadataIndex].rayLaunchOffset == UINT32_MAX) {
                    const auto offset = reserveMetadata(6);
                    output.storageParameters[metadataIndex].rayLaunchOffset = offset;
                }
                const auto offset = output.storageParameters[metadataIndex].rayLaunchOffset + component;
                if (op == 146) {
                    values[name] = {Uint, metadataWord(constant(offset + 3))};
                    return;
                }
                origin = metadataWord(constant(offset));
            }
            const auto vector = vectorType(type, 3);
            const auto value = operation(Load, vector, builtinVariable(5319 + op - 145, vector));
            const auto result = id();
            emit(code, CompositeExtract, {type, result, value, component});
            values[name] = {type, origin ? operation(IAdd, Uint, result, origin) : result};
            return;
        }
        require(a.size() == 1 && type == (op == 153 || op == 154 ? Float : Uint));
        Word kind;
        switch (op) {
        case 141: kind = 5327; break;
        case 142: kind = 6; break;
        case 143: kind = 5333; break;
        case 144: kind = 5351; break;
        case 153: kind = 5325; break;
        case 154: kind = 5326; break;
        case 161: kind = 7; break;
        case 213: kind = 5352; break;
        default: throw Unsupported{};
        }
        const auto variable = builtinVariable(kind, type);
        values[name] = {type, operation(Load, type, variable)};
    }

    void readPayload()
    {
        const bool task = stage == ShaderStage::Amplification;
        for (const auto &line : module.lines) {
            RawCall access;
            if (!rawCall(line, access) || !begins(access.name, task ? "@dx.op.dispatchMesh." : "@dx.op.getMeshPayload.")) continue;
            require(!payload.id && access.args.size() == (task ? 5u : 1u) && integer(access.args[0]) == (task ? 173u : 170u));
            Text pointer = task ? access.args[4] : access.type;
            const auto star = pointer.find('*');
            require(star != Text::npos);
            auto shape = pointer.substr(0, star);
            const auto space = shape.find(" addrspace(");
            if (space != Text::npos) {
                require(task && shape.substr(space) == " addrspace(3)");
                shape = shape.substr(0, space);
            }
            payloadName = shape;
            pointer = trim(pointer.substr(star + 1));
            if (begins(pointer, "nonnull ")) token(pointer);
            payloadSymbol = task ? pointer : Text(access.result);
            require(begins(payloadSymbol, space == Text::npos ? "%" : "@"));
            const auto &layout = payloadType(payloadName);
            require(layout.bytes == output.payloadBytes);
            payload = {pointerType(layout.type, TaskPayload), id()};
            emit(globals, Variable, {payload.type, payload.id, TaskPayload});
        }
        require(!task || payload.id);
    }

    void readGlobals()
    {
        constexpr Text marker = " addrspace(3) global ";
        constexpr Text privateMarker = " = internal global ";
        for (const auto &part : module.lines) {
            const auto line = rawCode(part);
            if (!begins(line, "@")) continue;
            const auto internal = line.find(privateMarker);
            if (internal != Text::npos) {
                auto declaration = line.substr(internal + privateMarker.size());
                const auto spelling = token(declaration);
                if (spelling != "i32" && spelling != "float" && spelling != "i1" && spelling != "i64" &&
                    spelling != "double" && spelling != "half" && spelling != "i16") continue;
                const auto type = scalar(spelling);
                const auto initial = token(declaration);
                const Value variable{pointerType(type, 6), id()};
                require(values.emplace(std::string(line.substr(0, internal)), variable).second);
                if (initial == "undef") emit(globals, Variable, {variable.type, variable.id, 6});
                else emit(globals, Variable, {variable.type, variable.id, 6, operand(initial, type)});
                continue;
            }
            if (!workgroupStage()) continue;
            const auto addressSpace = line.find(marker);
            if (addressSpace == Text::npos) continue;
            const auto end = line.find(" = ");
            require(end < addressSpace);
            auto declaration = line.substr(addressSpace + marker.size());
            if (payload.id && line.substr(0, end) == payloadSymbol) {
                require(token(declaration) == payloadName && values.emplace(payloadSymbol, payload).second);
                continue;
            }
            Word type, count = 1;
            const bool array = begins(declaration, "[");
            if (array) {
                const auto bracket = declaration.find(']');
                require(bracket != Text::npos);
                bool byteAddressed = false;
                const auto shape = arrayShape(declaration.substr(0, bracket + 1), &byteAddressed);
                declaration = trim(declaration.substr(bracket + 1));
                count = shape.second;
                type = shape.first;
            } else {
                type = scalar(token(declaration));
                require(type != Boolean);
            }
            if (begins(declaration, ",")) declaration = trim(declaration.substr(1));
            if (begins(declaration, "undef")) token(declaration);
            require(declaration.empty() || begins(declaration, "align "));
            const Word bytes = scalarBytes(type);
            require(count <= (UINT32_MAX - output.sharedMemoryBytes) / bytes);
            output.sharedMemoryBytes += count * bytes;
            if (type == Float) type = Uint;
            if (array) type = arrayType(type, count);
            const Value variable{pointerType(type, 4), id()};
            require(values.emplace(std::string(line.substr(0, end)), variable).second);
            emit(globals, Variable, {variable.type, variable.id, 4});
        }
    }

    Word arrayInitializer(Text data, Word type, Word count)
    {
        const auto array = arrayType(type, count);
        const auto composite = id();
        if (data == "zeroinitializer") emit(types, ConstantNull, {array, composite});
        else {
            require(data.size() >= 2 && data.front() == '[' && data.back() == ']');
            Fields fields;
            require(tuple("!{" + std::string(data.substr(1, data.size() - 2)) + "}", fields) && fields.size() == count);
            Words elements;
            for (const auto &field : fields) {
                Text literal = field;
                require(scalar(token(literal)) == type && !begins(literal, "%"));
                elements.push_back(operand(literal, type));
            }
            types.insert(types.end(), {((count + 3) << 16) | ConstantComposite, array, composite});
            types.insert(types.end(), elements.begin(), elements.end());
        }
        return composite;
    }

    Word constantArray(const std::string &symbol, const std::string &shape, Word type, Word count)
    {
        const auto array = arrayType(type, count);
        auto &variable = constantArrays[symbol];
        if (!variable.id) {
            const auto definition = symbol + " = internal ";
            const auto declaration = "constant " + shape + " ";
            for (const auto &part : module.lines) {
                auto data = rawCode(part);
                if (!begins(data, definition)) continue;
                data.remove_prefix(definition.size());
                if (begins(data, "unnamed_addr ")) token(data);
                if (begins(data, "addrspace(5) ")) token(data);
                require(begins(data, declaration));
                data.remove_prefix(declaration.size());
                const auto alignment = data.rfind(", align ");
                if (alignment != Text::npos) {
                    Word bytes = 0;
                    require(number(data.substr(alignment + 8), bytes) && bytes && !(bytes & (bytes - 1)));
                    data = data.substr(0, alignment);
                }
                const auto composite = arrayInitializer(data, type, count);
                variable = {array, id()};
                emit(globals, Variable, {pointerType(array, 6), variable.id, 6, composite});
                break;
            }
        }
        require(variable.id && variable.type == array);
        return variable.id;
    }

    Word payloadSpace(Word pointer, Word element) const
    {
        for (Word space : {7u, TaskPayload, IncomingRayPayload, IncomingCallableData, HitAttribute}) {
            const auto found = pointers.find({element, space});
            if (found != pointers.end() && found->second == pointer) return space;
        }
        return 0;
    }

    Value arrayElement(Text line)
    {
        if (begins(line, "inbounds ")) token(line);
        if (begins(line, "(") && line.back() == ')') line = line.substr(1, line.size() - 2);
        Fields parts;
        require(tuple("!{" + std::string(line) + "}", parts) && parts.size() >= 4 &&
                (parts[2] == "i32 0" || parts[2] == "i64 0"));
        if (graphNode && begins(parts[1], parts[0] + " addrspace(6)* ")) {
            const auto prefix = parts[0] + " addrspace(6)* ";
            const auto base = operand(Text(parts[1]).substr(prefix.size()), Uint);
            auto offset = base;
            const auto *layout = &payloadType(parts[0]);
            for (std::size_t i = 3; i < parts.size(); ++i) {
                if (layout->count) {
                    const auto index = boundedIndex(parts[i], layout->count);
                    layout = &payloadTypes.at(layout->members.front());
                    require(!(layout->bytes % 4));
                    offset = operation(IAdd, Uint, offset, operation(IMul, Uint, index, constant(layout->bytes / 4)));
                } else {
                    const auto member = integer(parts[i]);
                    require(member < layout->offsets.size() && !(layout->offsets[member] % 4));
                    if (layout->offsets[member]) offset = operation(IAdd, Uint, offset, constant(layout->offsets[member] / 4));
                    layout = &payloadTypes.at(layout->members[member]);
                }
            }
            const auto limit = constant(UINT32_MAX / 4);
            return {Uint, graphSelect(operation(ULess, Boolean, offset, limit), offset, limit)};
        }
        if ((payload.id || rayKind) && payloadTypes.count(parts[0]) && !begins(parts[1], parts[0] + " addrspace(5)* ")) {
            const auto prefix = parts[0] + (begins(parts[1], parts[0] + "* ") ? "* " : " addrspace(3)* ");
            require(begins(parts[1], prefix));
            const auto base = values.find(parts[1].substr(prefix.size()));
            auto layout = &payloadTypes.at(parts[0]);
            const auto space = base != values.end() ? payloadSpace(base->second.type, layout->type) : 0;
            if (space) {
                Words indices;
                for (std::size_t i = 3; i < parts.size(); ++i) {
                    Word member = 0;
                    if (layout->count) {
                        if (begins(parts[i], "i64 ")) {
                            std::uint64_t index;
                            require(value64(parts[i], index) && index < layout->count);
                            indices.push_back(constant(index));
                        } else indices.push_back(boundedIndex(parts[i], layout->count));
                    }
                    else {
                        require(value32(parts[i], member) && member < layout->members.size());
                        indices.push_back(constant(member));
                    }
                    layout = &payloadTypes.at(layout->members[member]);
                }
                require(indices.size() <= UINT16_MAX - 4);
                Value result{pointerType(layout->type, space), id()};
                code.insert(code.end(), {((4 + Word(indices.size())) << 16) | AccessChain, result.type, result.id, base->second.id});
                code.insert(code.end(), indices.begin(), indices.end());
                return result;
            }
        }
        require(parts.size() == 4);
        const bool local = begins(parts[1], parts[0] + "* %");
        const bool shared = begins(parts[1], parts[0] + " addrspace(3)* @");
        bool byteAddressed = false;
        const auto [sourceType, count] = arrayShape(parts[0], shared ? &byteAddressed : nullptr);
        const auto type = shared && sourceType == Float ? Uint : sourceType;
        const auto prefix = parts[0] + (shared ? " addrspace(3)* " : begins(parts[1], parts[0] + "* ") ? "* " : " addrspace(5)* ");
        require(local || begins(parts[1], prefix + "@"));
        const auto symbol = parts[1].substr(prefix.size());
        const Word storageClass = shared ? 4 : local ? 7 : 6;
        const auto variable = local || shared ? operand(symbol, pointerType(arrayType(type, count), storageClass)) :
            constantArray(symbol, parts[0], type, count);
        Value result{pointerType(type, storageClass), id()};
        auto index = boundedIndex(parts[3], byteAddressed ? count * 4 : count);
        if (byteAddressed) index = operation(ShiftRightLogical, Uint, index, constant(2));
        emit(code, AccessChain, {result.type, result.id, variable, index});
        return result;
    }

    Word memoryPointer(Text &line, Word type, Word storageClass, Word *storedType = nullptr)
    {
        if (graphNode && storageClass == 12) {
            require(type == Uint || (type == Float && storedType));
            if (storedType) *storedType = Uint;
            return graphAddress(GraphBackingParameter, operand(token(line), Uint));
        }
        if ((payload.id || rayKind) && !begins(line, "getelementptr ")) {
            auto source = line;
            const auto pointer = values.find(token(source));
            if (pointer != values.end() && payloadSpace(pointer->second.type, type)) {
                line = source;
                return pointer->second.id;
            }
        }
        if (storageClass == 4 && type == Float && storedType && !begins(line, "getelementptr ")) *storedType = type = Uint;
        const Text cast = begins(line, "bitcast (float ") ? "bitcast (float addrspace(3)* " : "bitcast (i8 addrspace(3)* ";
        if (begins(line, cast)) {
            const Text target = line.find(" to float addrspace(3)*)") != Text::npos ?
                " to float addrspace(3)*)" : " to i32 addrspace(3)*)";
            line.remove_prefix(cast.size());
            const auto end = line.find(target);
            require(storageClass == 4 && (type == Uint || (type == Float && storedType)) &&
                    end != Text::npos && begins(line, "getelementptr "));
            auto source = line.substr(0, end);
            const auto pointer = memoryPointer(source, Uint, storageClass);
            require(source.empty());
            if (storedType) *storedType = Uint;
            line = trim(line.substr(end + target.size()));
            if (begins(line, ",")) line = trim(line.substr(1));
            return pointer;
        }
        if (!begins(line, "getelementptr ")) {
            const auto symbol = token(line);
            return operand(symbol, pointerType(type, storageClass));
        }
        token(line);
        const auto end = line.rfind(')');
        require(end != Text::npos);
        const auto element = arrayElement(line.substr(0, end + 1));
        line = trim(line.substr(end + 1));
        if (begins(line, ",")) line = trim(line.substr(1));
        if ((payload.id || rayKind) && payloadSpace(element.type, type)) return element.id;
        if (storageClass == 4 && type == Float && storedType) *storedType = type = Uint;
        require(element.type == pointerType(type, storageClass));
        return element.id;
    }

    Word aggregate(Text text, const PayloadType &layout)
    {
        if (text == "zeroinitializer") {
            const auto result = id();
            emit(types, ConstantNull, {layout.type, result});
            return result;
        }
        if (!begins(text, "<")) return operand(text, layout.type);
        Fields channels;
        require(text.back() == '>' && layout.count && layout.count <= 4 &&
                tuple("!{" + std::string(text.substr(1, text.size() - 2)) + "}", channels) && channels.size() == layout.count);
        const auto result = id();
        Words elements;
        for (const auto &channel : channels) {
            const auto value = argument(channel);
            require(value.type == payloadTypes.at(layout.members.front()).type);
            elements.push_back(value.id);
        }
        code.insert(code.end(), {((layout.count + 3) << 16) | CompositeConstruct, layout.type, result});
        code.insert(code.end(), elements.begin(), elements.end());
        return result;
    }

    void instruction(Text line)
    {
        RawCall intrinsic;
        if (rawCall(line, intrinsic, rayKind || graphNode)) {
            call(intrinsic);
            return;
        }
        const auto name = token(line);
        const bool store = name == "store";
        require(store || (begins(name, "%") && token(line) == "="));
        const auto op = store ? name : token(line);
        bool fast = false;
        while (begins(line, "nuw ") || begins(line, "nsw ") || begins(line, "fast ") || begins(line, "exact "))
            fast |= token(line) == "fast";
        const auto metadata = line.find(", !");
        if (metadata != Text::npos) line = line.substr(0, metadata);
        Value result{};
        if (op == "alloca") {
            const auto comma = line.find(',');
            require(comma == Text::npos || begins(trim(line.substr(comma + 1)), "align "));
            const auto shape = line.substr(0, comma);
            Word type;
            if (payload.id && name == payloadSymbol) {
                require(stage == ShaderStage::Amplification && shape == payloadName);
                type = payloadTypes.at(payloadName).type;
            } else if (rayKind && (begins(shape, "%") || begins(shape, "[") || begins(shape, "<"))) {
                type = payloadType(std::string(shape)).type;
            } else if (begins(shape, "[")) {
                const auto [element, count] = arrayShape(shape);
                type = arrayType(element, count);
            } else type = scalar(shape);
            result = {pointerType(type, 7), id()};
            emit(code, Variable, {result.type, result.id, 7});
        } else if (op == "getelementptr") {
            result = arrayElement(line);
        } else if (op == "bitcast" && line.find(" to i8*") != Text::npos) {
            const auto pointer = line.find("* %");
            require(pointer != Text::npos);
            line.remove_prefix(pointer + 2);
            const auto source = values.find(token(line));
            require(line == "to i8*" && source != values.end());
            result = source->second;
        } else if (op == "bitcast" && (begins(line, "i8 addrspace(3)* ") || begins(line, "float addrspace(3)* "))) {
            token(line);
            token(line);
            const auto end = line.rfind(" to ");
            require(end != Text::npos && (line.substr(end) == " to i32 addrspace(3)*" ||
                                          line.substr(end) == " to float addrspace(3)*"));
            line = line.substr(0, end);
            result.type = pointerType(Uint, 4);
            result.id = memoryPointer(line, Uint, 4);
            require(line.empty());
        } else if (op == "atomicrmw" || op == "cmpxchg") {
            const bool compare = op == "cmpxchg";
            Op opcode = AtomicCompareExchange;
            if (!compare) {
                static constexpr std::pair<Text, Op> operations[] = {
                    {"add", AtomicIAdd}, {"and", AtomicAnd}, {"or", AtomicOr}, {"xor", AtomicXor},
                    {"min", AtomicSMin}, {"max", AtomicSMax}, {"umin", AtomicUMin}, {"umax", AtomicUMax},
                    {"xchg", AtomicExchange}
                };
                const auto key = token(line);
                for (const auto &item : operations) if (item.first == key) opcode = item.second;
                require(opcode != AtomicCompareExchange);
            }
            const auto spelling = token(line);
            const auto space = token(line);
            const bool record = graphNode && space == "addrspace(6)*" && spelling == "i32";
            require(workgroupStage() && (spelling == "i32" || spelling == "i64") && (space == "addrspace(3)*" || record));
            const auto type = scalar(spelling);
            if (type == Uint64) output.sharedInt64Atomics = true;
            const auto pointer = memoryPointer(line, type, record ? 12 : 4);
            require(token(line) == spelling);
            const auto first = operand(token(line), type);
            if (compare) require(token(line) == spelling);
            const auto value = compare ? operand(token(line), type) : first;
            const auto order = token(line);
            require((order == "seq_cst" || order == "monotonic") && (!compare || token(line) == order));
            result = {type, atomic(opcode, pointer, type, record ? 1 : 2, value, compare ? first : 0, order == "seq_cst")};
            if (compare) {
                auto &pair = vectors[std::string(name)];
                pair[0] = result;
                pair[1] = {Boolean, operation(IEqual, Boolean, result.id, first)};
                return;
            }
        } else if (rayKind && (op == "load" || store) && (begins(line, "<") || begins(line, "%") || begins(line, "["))) {
            Fields fields;
            require(tuple("!{" + std::string(line) + "}", fields) && fields.size() >= 2);
            const auto end = fields[1].find('*');
            require(end != Text::npos);
            const auto shape = fields[1].substr(0, end);
            const auto &layout = payloadType(shape);
            auto source = trim(Text(fields[1]).substr(end + 1));
            const auto pointer = memoryPointer(source, layout.type, 7);
            require(source.empty());
            if (store) {
                require(begins(fields[0], shape + " "));
                const auto data = trim(Text(fields[0]).substr(shape.size()));
                if (data != "undef") emit(code, Store, {pointer, aggregate(data, layout)});
                return;
            }
            require(fields[0] == shape);
            result = {layout.type, operation(Load, layout.type, pointer)};
        } else if (rayKind && (op == "extractelement" || op == "insertelement")) {
            Fields fields;
            require(tuple("!{" + std::string(line) + "}", fields) &&
                    fields.size() == (op == "extractelement" ? 2u : 3u) && begins(fields[0], "<"));
            const auto end = fields[0].find('>');
            require(end != Text::npos);
            const auto &layout = payloadType(fields[0].substr(0, end + 1));
            const auto vector = aggregate(trim(Text(fields[0]).substr(end + 1)), layout);
            const auto type = payloadTypes.at(layout.members.front()).type;
            const auto &lane = fields.back();
            Word index;
            if (begins(lane, "i64 ")) {
                std::uint64_t literal;
                require(value64(lane, literal) && literal < layout.count);
                index = constant(literal);
            } else index = boundedIndex(lane, layout.count);
            if (op == "extractelement") result = {type, operation(VectorExtractDynamic, type, vector, index)};
            else {
                const auto value = argument(fields[1]);
                require(value.type == type);
                result = {layout.type, id()};
                emit(code, VectorInsertDynamic, {result.type, result.id, vector, value.id, index});
            }
        } else if (store && begins(line, "[")) {
            const auto end = line.find(']');
            require(end != Text::npos);
            const auto shape = line.substr(0, end + 1);
            const auto [type, count] = arrayShape(shape);
            Fields fields;
            require(tuple("!{" + std::string(line.substr(end + 1)) + "}", fields) && fields.size() >= 2);
            Text destination = fields[1];
            require(begins(destination, shape));
            destination.remove_prefix(shape.size());
            require(token(destination) == "*");
            const auto pointer = operand(destination, pointerType(arrayType(type, count), 7));
            if (fields[0] != "undef")
                emit(code, Store, {pointer, arrayInitializer(fields[0], type, count)});
            return;
        } else if (op == "load" || store) {
            const auto spelling = token(line);
            const auto type = scalar(spelling);
            const auto value = store ? operand(token(line), type) : 0;
            const auto pointee = token(line);
            const bool local = pointee == std::string(spelling) + "*";
            Word storageClass = 7;
            if (!local) {
                require(pointee == spelling);
                const auto space = token(line);
                require(space == "addrspace(3)*" || (!store && space == "addrspace(5)*") ||
                        (graphNode && space == "addrspace(6)*"));
                storageClass = space == "addrspace(3)*" ? 4 : space == "addrspace(6)*" ? 12 : 6;
            } else {
                auto source = line;
                const auto symbol = token(source);
                const auto pointer = values.find(symbol);
                if ((!store && symbol == "getelementptr") || (pointer != values.end() && pointer->second.type == pointerType(type, 6)))
                    storageClass = 6;
            }
            auto storedType = type;
            const auto pointer = memoryPointer(line, type, storageClass, &storedType);
            if (store) {
                emit(code, Store, {pointer, storedType == type ? value : operation(Bitcast, storedType, value)});
                return;
            }
            const auto loaded = operation(Load, storedType, pointer);
            result = {type, storedType == type ? loaded : operation(Bitcast, type, loaded)};
        } else if (op == "extractvalue") {
            if (begins(line, "{")) {
                const auto end = line.find('}');
                require(end != Text::npos);
                line = trim(line.substr(end + 1));
            } else token(line);
            const auto source = vectors.find(std::string(token(line)));
            Word index = 0;
            require(source != vectors.end() && number(line, index) && index < source->second.size());
            result = source->second[index];
            require(result.id != 0);
        } else if (op == "select") {
            Fields operands;
            require(tuple("!{" + std::string(line) + "}", operands) && operands.size() == 3);
            const auto condition = argument(operands[0]), a = argument(operands[1]), b = argument(operands[2]);
            require(condition.type == Boolean && a.type == b.type);
            result = {a.type, id()};
            emit(code, Select, {result.type, result.id, condition.id, a.id, b.id});
        } else if (op == "sext" || op == "zext" || op == "trunc") {
            const auto from = scalar(token(line));
            const auto value = operand(token(line), from);
            require(token(line) == "to");
            const auto to = scalar(line);
            if (from == Boolean) {
                require(op != "trunc" && family(to) == Uint);
                const auto set = op == "sext" ? (to == Uint64 ? UINT64_MAX : UINT32_MAX) : 1;
                result = {to, id()};
                emit(code, Select, {to, result.id, value, constant(set, to), constant(0, to)});
            } else if (to == Boolean) {
                require(op == "trunc" && family(from) == Uint);
                const auto bit = operation(BitwiseAnd, from, value, constant(1, from));
                result = {Boolean, operation(INotEqual, Boolean, bit, constant(0, from))};
            } else {
                require(family(from) == Uint && family(to) == Uint);
                require(op == "trunc" ? scalarBytes(from) > scalarBytes(to) : scalarBytes(from) < scalarBytes(to));
                if (op == "sext") {
                    const auto extended = operation(SConvert, signedType(to), operation(Bitcast, signedType(from), value));
                    result = {to, operation(Bitcast, to, extended)};
                } else result = {to, operation(UConvert, to, value)};
            }
        } else if (op == "fptrunc" || op == "fpext") {
            const auto source = token(line);
            const Word from = scalar(source);
            const auto value = operand(token(line), from);
            require(token(line) == "to");
            const Word to = scalar(line);
            require(family(from) == Float && family(to) == Float);
            require(op == "fptrunc" ? source != "half" && to != Double : from != Double && line != "half");
            result = {to, from == to ? value : operation(FConvert, to, value)};
            if (line == "half" && !native16) result.id = operation(QuantizeToF16, Float, result.id);
        } else if (op == "uitofp" || op == "sitofp" || op == "fptoui" || op == "fptosi" || op == "bitcast") {
            const auto from = scalar(token(line));
            const auto value = operand(token(line), from);
            require(token(line) == "to");
            const auto to = scalar(line);
            if (from == Boolean && (op == "uitofp" || op == "sitofp")) {
                require(family(to) == Float);
                result = {to, id()};
                emit(code, Select, {to, result.id, value, operand(op == "sitofp" ? "-1" : "1", to), constant(0, to)});
            } else {
                require((family(from) == Float && family(to) == Uint) || (family(from) == Uint && family(to) == Float));
                const auto convert = op == "uitofp" ? ConvertUToF : op == "sitofp" ? ConvertSToF :
                    op == "fptoui" ? ConvertFToU : op == "fptosi" ? ConvertFToS : Bitcast;
                require(convert == Bitcast ? scalarBytes(from) == scalarBytes(to) :
                    (family(from) == Float) == (convert == ConvertFToS || convert == ConvertFToU));
                if (convert == ConvertFToS)
                    result = {to, operation(Bitcast, to, operation(convert, signedType(to), value))};
                else if (convert == ConvertSToF)
                    result = {to, operation(convert, to, operation(Bitcast, signedType(from), value))};
                else result = {to, operation(convert, to, value)};
            }
        } else {
            const bool comparison = op == "icmp" || op == "fcmp";
            if (op == "fcmp" && begins(line, "fast ")) token(line);
            const auto key = comparison ? token(line) : op;
            const auto spelling = token(line);
            const Word type = scalar(spelling);
            struct Binary { Text name; Op opcode; Word input, output; };
            static constexpr Binary binary[] = {
                {"and", LogicalAnd, Boolean, Boolean}, {"or", LogicalOr, Boolean, Boolean},
                {"xor", LogicalNotEqual, Boolean, Boolean}, {"eq", LogicalEqual, Boolean, Boolean},
                {"ne", LogicalNotEqual, Boolean, Boolean},
                {"oeq", FEqual, Float, Boolean}, {"ueq", FUnordEqual, Float, Boolean},
                {"one", FNotEqual, Float, Boolean}, {"une", FUnordNotEqual, Float, Boolean},
                {"olt", FLess, Float, Boolean}, {"ult", FUnordLess, Float, Boolean},
                {"ogt", FGreater, Float, Boolean}, {"ugt", FUnordGreater, Float, Boolean},
                {"ole", FLessEqual, Float, Boolean}, {"ule", FUnordLessEqual, Float, Boolean},
                {"oge", FGreaterEqual, Float, Boolean}, {"uge", FUnordGreaterEqual, Float, Boolean},
                {"add", IAdd, Uint, Uint}, {"sub", ISub, Uint, Uint}, {"mul", IMul, Uint, Uint},
                {"udiv", UDiv, Uint, Uint}, {"sdiv", SDiv, Uint, Uint}, {"urem", UMod, Uint, Uint},
                {"srem", SRem, Uint, Uint}, {"and", BitwiseAnd, Uint, Uint}, {"xor", BitwiseXor, Uint, Uint},
                {"or", BitwiseOr, Uint, Uint}, {"lshr", ShiftRightLogical, Uint, Uint},
                {"ashr", ShiftRightArithmetic, Uint, Uint}, {"shl", ShiftLeftLogical, Uint, Uint},
                {"fadd", FAdd, Float, Float}, {"fsub", FSub, Float, Float}, {"fmul", FMul, Float, Float},
                {"fdiv", FDiv, Float, Float}, {"frem", FRem, Float, Float}, {"eq", IEqual, Uint, Boolean},
                {"ne", INotEqual, Uint, Boolean}, {"slt", SLess, Uint, Boolean}, {"ult", ULess, Uint, Boolean},
                {"sle", SLessEqual, Uint, Boolean}, {"ule", ULessEqual, Uint, Boolean},
                {"sgt", SGreater, Uint, Boolean}, {"ugt", UGreater, Uint, Boolean},
                {"sge", SGreaterEqual, Uint, Boolean}, {"uge", UGreaterEqual, Uint, Boolean}
            };
            for (const auto &item : binary) {
                if (item.name != key || family(type) != item.input || (type != Boolean && comparison != (item.output == Boolean))) continue;
                const auto a = operand(token(line), type);
                const auto b = operand(line, type);
                result.type = item.output == Boolean ? Boolean : type;
                if (item.opcode == SDiv || item.opcode == SRem) {
                    const auto arithmetic = signedType(type);
                    const auto dividend = operation(Bitcast, arithmetic, a), divisor = operation(Bitcast, arithmetic, b);
                    auto value = operation(SDiv, arithmetic, dividend, divisor);
                    if (item.opcode == SRem)
                        value = operation(ISub, arithmetic, dividend, operation(IMul, arithmetic, value, divisor));
                    result.id = operation(Bitcast, type, value);
                } else result.id = operation(item.opcode, result.type, a, b);
                if (item.output == Float && !fast) emit(decorations, Decorate, {result.id, 42});
                if (spelling == "half" && !native16 && item.output == Float)
                    result.id = operation(QuantizeToF16, Float, result.id);
                break;
            }
            require(result.id != 0);
        }
        require(values.emplace(std::string(name), result).second);
    }

    void passthroughControlPoints(const std::string &key)
    {
        Fields groups;
        require(output.patchInput == output.patchOutput && module.get(key, groups) &&
                groups.size() == 3 && groups[0] == groups[1]);
        emit(code, Label, {id()});
        const auto vertex = builtin(8, 0);
        for (const auto &[index, target] : signature) {
            if (index.first != 1) continue;
            const auto source = signature.find({0, index.second});
            require(source != signature.end());
            for (Word i = 0; i < target.rows; ++i) {
                const auto row = target.rows > 1 ? constant(i) : 0;
                for (Word component = 0; component < std::max(1u, target.width); ++component) {
                    const auto from = signaturePointer(source->second, vertex, row, component);
                    const auto to = signaturePointer(target, vertex, row, component);
                    const auto value = operation(Load, target.type, from);
                    emit(code, Store, {to, value});
                }
            }
        }
        emit(code, Return, {});
    }

    void function(const std::string &entry)
    {
        struct LoopPhi {
            Word type, result;
            std::vector<std::pair<Text, Word>> inputs;
        };
        struct Block {
            Word label = 0, merge = 0, yes = 0, no = 0, latch = 0;
            Op terminal = Return;
            Word innerLabel = 0, innerMerge = 0;
            Word selectHeader = UINT32_MAX, firstIncoming = UINT32_MAX, lastIncoming = 0;
            Word foldedInto = UINT32_MAX, routedBreak = UINT32_MAX;
            Word continuation = 0, loopExit = 0, outerMerge = 0;
            Word switchHeader = UINT32_MAX, bypass = 0;
            bool switchBreak = false;
            Words joins;
            Word splitMerge = 0, splitParent = UINT32_MAX, splitEntry = UINT32_MAX;
            Word splitIndex = UINT32_MAX, selections = 0;
            Text guard;
            bool invertGuard = false;
            Word guardEnd = 0, returnLabel = 0, shortCircuit = 0;
            bool returnOnTrue = false;
            Words splitHeaders;
            Text condition;
            std::vector<Text> instructions;
            std::vector<std::pair<Word, Word>> cases;
            std::vector<LoopPhi> backEdges;
            bool reaches(Word target) const
            {
                if (yes == target || no == target) return true;
                return std::any_of(cases.begin(), cases.end(), [target](auto edge) { return edge.second == target; });
            }
        };
        const auto symbol = entry.find('@');
        require(symbol != std::string::npos);
        const auto prefix = "define void " + entry.substr(symbol) + "(";
        std::vector<Block> blocks;
        std::vector<Text> declarations;
        std::map<Text, Word> labels;
        resultMasks.clear();
        queryFlags.clear();
        rayQueries = queryFlagArray = 0;
        std::string initialLabel = "0";
        bool started = false, ended = false;
        for (const auto &part : module.lines) {
            const auto line = rawCode(part);
            auto raw = trim(part);
            const bool numbered = begins(raw, "; <label>:");
            if (line.empty() && !numbered) continue;
            if (!started) {
                started = begins(line, prefix);
                if (started) {
                    const auto end = rayKind ? line.rfind(')') : line.find(')', prefix.size());
                    require(end != Text::npos && end >= prefix.size());
                    if (rayKind) initialLabel = std::to_string(rayArguments(line.substr(prefix.size(), end - prefix.size())));
                    else require(end == prefix.size());
                }
                if (started) preserveDenorms = hasFloatMode(line, preserveFloatDenorms,
                    floatModeAttributes(module, preserveFloatDenorms));
                continue;
            }
            if (line == "}") {
                ended = true;
                break;
            }
            if (numbered || line.back() == ':' || blocks.empty()) {
                require(blocks.size() < 65536);
                Text label = initialLabel;
                if (numbered) {
                    raw.remove_prefix(10);
                    label = token(raw);
                } else if (line.back() == ':') label = line.substr(0, line.size() - 1);
                require(labels.emplace(label, static_cast<Word>(blocks.size())).second);
                blocks.push_back({id()});
                if (numbered || line.back() == ':') continue;
            }
            if (begins(line, "call void @llvm.lifetime.start(") || begins(line, "call void @llvm.lifetime.end(") ||
                begins(line, "call void @llvm.lifetime.start.p0i8(") || begins(line, "call void @llvm.lifetime.end.p0i8(")) continue;
            if (stage == ShaderStage::Fragment && line.find("@dx.op.discard(") != Text::npos) canDiscard = true;
            const auto extract = line.find(" = extractvalue %dx.types.ResRet.");
            if (extract != Text::npos) {
                auto tail = line.substr(extract + 3);
                token(tail);
                token(tail);
                const auto source = token(tail);
                Word lane;
                require(number(token(tail), lane) && lane <= 4);
                resultMasks[source] |= 1u << lane;
            }
            if (line.find("@dx.op.allocateRayQuery(") != Text::npos) {
                RawCall allocation;
                require(rawCall(line, allocation) && allocation.type == "i32" && allocation.args.size() == 2 &&
                        integer(allocation.args[0]) == 178 && queryFlags.size() < UINT16_MAX - 3);
                const auto flags = integer(allocation.args[1]);
                require(flags < 0x400 && values.emplace(allocation.result, Value{Uint, constant(queryFlags.size())}).second);
                queryFlags.push_back(flags);
                continue;
            }
            if ((rayKind || graphNode) && libraryResource(line)) continue;
            if (line.find("@dx.op.createHandle") != Text::npos || line.find("@dx.op.annotateHandle") != Text::npos ||
                ((rayKind || graphNode) && line.find("@\"dx.op.createHandleForLib.") != Text::npos)) {
                RawCall create;
                require(rawCall(line, create, rayKind || graphNode));
                call(create);
                continue;
            }
            if (line.find("@dx.op.sampleCmp") != Text::npos || line.find("@dx.op.textureGatherCmp") != Text::npos) {
                RawCall sample;
                require(rawCall(line, sample) && sample.args.size() >= 3);
                const auto &image = handle(sample.args[1]), &sampler = handle(sample.args[2]);
                require(!image.kind && image.sampleType() == Float && sampler.kind == 3);
                if (sampler.parameter != UINT32_MAX || line.find("@dx.op.textureGatherCmp") == Text::npos) {
                    comparisonBindings.insert(image.key());
                    comparisonBindings.insert(sampler.key());
                }
            }
            if (line.find("@dx.op.atomic") != Text::npos) {
                RawCall access;
                require(rawCall(line, access) && access.args.size() == 7);
                const auto &resource = handle(access.args[1]);
                if (access.type == "i64") atomicBuffers64.insert(resource.key());
                else if (resource.component && !resource.integerTexelBuffer()) atomicImages.insert(resource.key());
            }
            if (line.find(" = alloca ") != Text::npos) {
                require(blocks.size() == 1);
                declarations.push_back(line);
            } else blocks.back().instructions.push_back(line);
        }
        require(ended && !blocks.empty());
        if (output.pixelInterlock) {
            const auto body = id();
            emit(code, Label, {id()});
            emit(code, BeginInvocationInterlock, {});
            emit(code, FunctionCall, {Void, id(), body});
            emit(code, EndInvocationInterlock, {});
            emit(code, Return, {});
            emit(code, FunctionEnd, {});
            emit(code, Function, {Void, body, 0, Signature});
        }
        const auto lookup = [&](Text name) {
            require(begins(name, "%"));
            const auto found = labels.find(name.substr(1));
            require(found != labels.end());
            return found->second;
        };
        const auto parseBranch = [&](Text line) {
            struct Targets { Text condition; Word yes, no; };
            Targets targets{};
            require(token(line) == "br");
            if (begins(line, "i1 ")) {
                token(line);
                targets.condition = token(line);
            }
            require(token(line) == "label");
            targets.yes = lookup(token(line));
            require(targets.yes);
            if (!targets.condition.empty()) {
                require(token(line) == "label");
                targets.no = lookup(token(line));
                require(targets.no && targets.no != targets.yes);
            }
            return targets;
        };
        const auto moveAfter = [&](Word from, Word to) {
            std::rotate(blocks.begin() + from, blocks.begin() + from + 1, blocks.begin() + to + 1);
            for (auto &entryLabel : labels) {
                auto &index = entryLabel.second;
                if (index == from) index = to;
                else if (index > from && index <= to) --index;
            }
        };
        const auto moveBefore = [&](Word from, Word to) {
            std::rotate(blocks.begin() + to, blocks.begin() + from, blocks.begin() + from + 1);
            for (auto &entryLabel : labels) {
                auto &index = entryLabel.second;
                if (index == from) index = to;
                else if (index >= to && index < from) ++index;
            }
        };
        const auto exitBridge = [&](Word source, Word target) {
            const auto &lines = blocks[target].instructions;
            if (lines.size() != 1 || !begins(lines.front(), "br label ") || parseBranch(lines.front()).yes <= target)
                return false;
            for (Word i = 0; i < blocks.size(); ++i) {
                if (i == source) continue;
                for (auto edge : blocks[i].instructions) {
                    for (;;) {
                        const auto at = edge.find("label %");
                        if (at == Text::npos) break;
                        edge.remove_prefix(at + 6);
                        if (lookup(token(edge)) == target) return false;
                    }
                }
            }
            return true;
        };
        for (Word i = 1; i < blocks.size(); ++i) {
            if (blocks[i].instructions.empty()) continue;
            const auto branch = blocks[i].instructions.back();
            if (!begins(branch, "br ")) continue;
            const auto targets = parseBranch(branch);
            Word exit;
            if (targets.no) {
                exit = std::min(targets.yes, targets.no);
                const auto other = std::max(targets.yes, targets.no);
                if (exit >= i && exit <= i + 1 && other > exit + 1) {
                    const auto &latch = blocks[exit].instructions;
                    if ((exit == i || (!latch.empty() && begins(latch.back(), "br label ") &&
                         parseBranch(latch.back()).yes < i)) && exitBridge(i, other))
                        moveBefore(other, exit + 1);
                    continue;
                }
                if (exit < i && other > i + 1) {
                    bool convergent = true;
                    for (Word j = i + 1; j < other && convergent; ++j) {
                        const auto &arm = blocks[j].instructions;
                        if (arm.empty() || !begins(arm.back(), "br ")) {
                            convergent = false;
                            break;
                        }
                        const auto edges = parseBranch(arm.back());
                        const auto converges = [&](Word target) { return target >= i && target < other; };
                        convergent = converges(edges.yes) && (!edges.no || converges(edges.no));
                    }
                    if (convergent) {
                        moveAfter(i, other - 1);
                        i = other - 1;
                    }
                    continue;
                }
                if (other < i && other > exit + 1) {
                    const auto &bridge = blocks[exit].instructions;
                    const auto &previous = blocks[exit - 1].instructions;
                    if (bridge.size() == 1 && begins(bridge.front(), "br label ") &&
                        parseBranch(bridge.front()).yes == exit + 1 && !previous.empty() &&
                        begins(previous.back(), "br label ") && parseBranch(previous.back()).yes == exit + 1)
                        moveAfter(exit, i);
                    else if (other + 1 < i && exitBridge(i, other) &&
                             parseBranch(blocks[other].instructions.front()).yes == other + 1 &&
                             !blocks[other + 1].instructions.empty() && blocks[other + 1].instructions.back() == "ret void") {
                        moveAfter(other, i);
                        moveAfter(other, i);
                    }
                    continue;
                }
                if (other != i) continue;
            } else {
                exit = targets.yes;
                if (exit >= i || blocks[exit - 1].instructions.empty()) continue;
                const auto entryBranch = blocks[exit - 1].instructions.back();
                if (!begins(entryBranch, "br i1 ")) continue;
                const auto edges = parseBranch(entryBranch);
                if (std::min(edges.yes, edges.no) != exit || std::max(edges.yes, edges.no) != i) continue;
            }
            moveBefore(i, exit);
        }
        std::map<Word, Word> redirects;
        for (Word i = 1; i < blocks.size(); ++i) {
            const auto &instructions = blocks[i].instructions;
            if (instructions.size() != 1 || !begins(instructions[0], "br label ")) continue;
            const auto nextBlock = parseBranch(instructions[0]).yes;
            const auto &body = blocks[nextBlock].instructions;
            if (nextBlock >= i || body.empty() || !begins(body.back(), "br i1 ") ||
                body.front().find(" = phi ") != Text::npos) continue;
            const auto targets = parseBranch(body.back());
            if (std::min(targets.yes, targets.no) < nextBlock && std::max(targets.yes, targets.no) > i)
                redirects[i] = nextBlock;
        }
        if (!redirects.empty()) {
            for (Word i = 1; i < blocks.size(); ++i) {
                const auto &instructions = blocks[i].instructions;
                if (instructions.size() != 1) continue;
                const auto branch = instructions[0];
                if (begins(branch, "br label ") && instructions == blocks[i - 1].instructions)
                    redirects[i] = i - 1;
                if (!begins(branch, "br i1 true, ") && !begins(branch, "br i1 false, ")) continue;
                const auto targets = parseBranch(branch);
                const auto target = targets.condition == "true" ? targets.yes : targets.no;
                const auto &body = blocks[target].instructions;
                if (target > i && !body.empty() && body.front().find(" = phi ") == Text::npos)
                    redirects[i] = target;
            }
            Words packed(blocks.size());
            Word count = 0;
            for (Word i = 0; i < blocks.size(); ++i) {
                if (redirects.count(i)) continue;
                packed[i] = count;
                if (count != i) blocks[count] = std::move(blocks[i]);
                ++count;
            }
            for (auto &label : labels) {
                auto &index = label.second;
                for (std::size_t n = 0; redirects.count(index); ++n) {
                    require(n < redirects.size());
                    index = redirects.at(index);
                }
                index = packed[index];
            }
            blocks.resize(count);
        }
        std::vector<bool> merges(blocks.size());
        const auto join = [&](Word left, Word right) {
            while (left != right) {
                auto &cursor = left < right ? left : right;
                if (!blocks[cursor].yes) return std::max(left, right);
                const auto &block = blocks[cursor];
                if (block.merge == cursor && block.no && std::max(block.yes, block.no) == std::max(left, right)) {
                    const auto arm = std::min(block.yes, block.no);
                    require(arm > cursor);
                    cursor = arm;
                } else {
                    require(block.merge > cursor);
                    cursor = block.merge;
                }
            }
            return left;
        };
        const auto caseTest = [](const Block &block, Text &selector, Word &literal) {
            if (!block.no || block.instructions.empty() || block.latch) return false;
            auto line = block.instructions.back();
            if (token(line) != block.condition || token(line) != "=" || token(line) != "icmp" ||
                token(line) != "eq" || token(line) != "i32") return false;
            selector = token(line);
            return begins(selector, "%") && value32("i32 " + std::string(line), literal);
        };
        const auto armTail = [&](Word index, Word merge) {
            while (index && index < merge) {
                const auto next = blocks[index].merge;
                if (next <= index || next >= merge) break;
                index = next;
            }
            return index;
        };
        const auto splitJoin = [&](Word i, Word merge) {
            auto &block = blocks[i];
            auto &end = blocks[merge];
            if (!end.selections || merge <= i + 1 || end.latch || !end.guard.empty() ||
                std::max(block.yes, block.no) != merge || std::min(block.yes, block.no) != i + 1 ||
                (!end.instructions.empty() && end.instructions.front().find(" = phi ") != Text::npos)) return false;
            const auto &nested = blocks[armTail(i + 1, merge)];
            if (nested.merge != merge || (!nested.no && nested.cases.empty()) || nested.latch || nested.switchBreak) return false;
            block.outerMerge = id();
            end.joins.push_back(block.outerMerge);
            return true;
        };
        const auto registerSelection = [&](Word header) {
            const auto &outer = blocks[header];
            const auto merge = outer.innerMerge ? outer.innerMerge : outer.merge;
            auto &end = blocks[merge];
            require(!merges[merge] || end.selections);
            merges[merge] = true;
            ++end.selections;
            if (end.no && std::min(end.yes, end.no) <= header && blocks[std::min(end.yes, end.no)].latch == merge) {
                require(!end.latch && !end.innerMerge);
                if (!end.innerLabel) end.innerLabel = id();
            }
            const auto split = [&](Word first) {
                if (!first || first == merge) return;
                const auto index = armTail(first, merge);
                auto &child = blocks[index];
                if (child.merge != merge || (!child.no && child.cases.empty()) || child.outerMerge || child.switchBreak) return;
                if (child.splitParent == header) return;
                require(!child.latch && !child.splitMerge && child.foldedInto == UINT32_MAX);
                child.splitParent = header;
                child.splitEntry = first;
                child.splitMerge = id();
                child.splitIndex = static_cast<Word>(end.splitHeaders.size());
                end.splitHeaders.push_back(index);
                const auto arm = [&](Word target) {
                    if (!target || target == merge) return;
                    auto &source = blocks[armTail(target, merge)];
                    if (!source.yes || source.splitParent == index) return;
                    require(source.yes == merge && !source.no && !source.latch && source.cases.empty() &&
                            source.foldedInto == UINT32_MAX && !source.splitMerge);
                    source.splitParent = index;
                    source.splitEntry = target;
                    source.splitMerge = child.splitMerge;
                    source.splitIndex = child.splitIndex;
                };
                arm(child.yes);
                arm(child.no);
                for (auto edge : child.cases) arm(edge.second);
            };
            split(outer.yes);
            split(outer.no);
            for (auto edge : outer.cases) split(edge.second);
        };
        for (Word i = static_cast<Word>(blocks.size()); i-- > 0;) {
            auto &block = blocks[i];
            require(!block.instructions.empty());
            auto last = block.instructions.back();
            block.instructions.pop_back();
            if (last == "ret void" || (rayKind == state_object::anyHitKind && last == "unreachable")) {
                if (last == "unreachable") {
                    RawCall terminal;
                    require(!block.instructions.empty() && rawCall(block.instructions.back(), terminal, true) &&
                            terminal.args.size() == 1 && terminal.type == "void");
                    const auto opcode = integer(terminal.args[0]);
                    require(opcode == 155 || opcode == 156);
                    block.terminal = opcode == 155 ? IgnoreIntersection : TerminateRay;
                    block.instructions.pop_back();
                }
                block.merge = i;
                continue;
            }
            if (last == "]") {
                auto &lines = block.instructions;
                const auto start = std::find_if(lines.begin(), lines.end(), [](Text value) { return begins(value, "switch "); });
                require(start != lines.end());
                auto header = *start;
                require(token(header) == "switch" && token(header) == "i32");
                block.condition = token(header);
                require(token(header) == "label");
                block.merge = block.yes = lookup(token(header));
                require(block.yes > i && header == "[");
                for (auto part = start + 1; part != lines.end(); ++part) {
                    auto item = *part;
                    const auto comma = item.find(',');
                    Word literal = 0;
                    require(comma != Text::npos && value32(item.substr(0, comma), literal));
                    item.remove_prefix(comma + 1);
                    require(token(item) == "label");
                    const auto target = lookup(item);
                    require(target > i);
                    block.cases.emplace_back(literal, target);
                    block.merge = join(block.merge, target);
                }
                require(!block.cases.empty() && block.cases.size() <= 32766);
                if (block.latch) {
                    require(block.merge <= block.latch && !merges[block.merge] && block.latch + 1 < blocks.size() &&
                            !merges[block.latch + 1] && !block.continuation);
                    if (block.merge == block.latch) {
                        auto &latch = blocks[block.latch];
                        require(latch.no && !latch.innerLabel && !latch.latch);
                        latch.innerLabel = id();
                    }
                    block.innerLabel = id();
                    block.innerMerge = block.merge;
                    merges[block.innerMerge] = true;
                    block.merge = block.latch + 1;
                    merges[block.merge] = true;
                } else registerSelection(i);
                lines.erase(start, lines.end());
                continue;
            }
            const auto targets = parseBranch(last);
            block.condition = targets.condition;
            block.yes = targets.yes;
            block.no = targets.no;
            if (block.yes == i || (block.no && block.no == i)) {
                require(block.no && !block.latch && std::max(block.yes, block.no) == i + 1 && !merges[i + 1]);
                block.latch = i;
                block.merge = i + 1;
                merges[i + 1] = true;
                continue;
            }
            if (block.yes < i || (block.no && block.no < i)) {
                const auto back = block.yes < i ? block.yes : block.no;
                auto &header = blocks[back];
                require(!block.no || std::max(block.yes, block.no) == i + 1);
                if (block.no && !header.instructions.empty() && header.instructions.back() == "]") {
                    for (auto line : header.instructions) {
                        if (!begins(line, "switch ")) continue;
                        const auto at = line.find("label %");
                        require(at != Text::npos);
                        line.remove_prefix(at + 6);
                        if (lookup(token(line)) == i) block.switchHeader = back;
                        break;
                    }
                }
                if (header.latch) {
                    require(!blocks[header.latch].no);
                    if (!header.continuation) header.continuation = id();
                    if (block.no) {
                        block.merge = i + 1;
                        require(!merges[block.merge]);
                        merges[block.merge] = true;
                        continue;
                    }
                } else header.latch = i;
                block.merge = i;
                continue;
            }
            if (block.no && !block.latch) {
                const auto bridge = std::min(block.yes, block.no), target = std::max(block.yes, block.no);
                const auto &edge = blocks[bridge];
                if (edge.yes == target && !edge.no && !edge.latch && edge.instructions.empty() && edge.cases.empty() &&
                    !edge.bypass && !edge.returnLabel && edge.guard.empty() && !blocks[target].instructions.empty() &&
                    blocks[target].instructions.front().find(" = phi ") != Text::npos) {
                    for (Word j = 0; j < i; ++j) {
                        const auto &lines = blocks[j].instructions;
                        if (lines.empty() || !begins(lines.back(), "br ")) continue;
                        const auto prior = parseBranch(lines.back());
                        if ((prior.yes != bridge && prior.no != bridge) || prior.yes == target || prior.no == target) continue;
                        block.bypass = bridge;
                        block.invertGuard = block.no == bridge;
                        block.yes = target;
                        block.no = 0;
                        break;
                    }
                }
            }
            if (i && block.no && !block.latch && std::min(block.yes, block.no) == i + 1) {
                const auto joinTarget = std::max(block.yes, block.no);
                auto &body = blocks[i + 1];
                const auto &previous = blocks[i - 1].instructions;
                const auto hasPhi = [](const Block &b) {
                    return !b.instructions.empty() && b.instructions.front().find(" = phi ") != Text::npos;
                };
                const auto entersBody = [&] {
                    if (previous.empty() || !begins(previous.back(), "br ")) return false;
                    const auto edges = parseBranch(previous.back());
                    if (!edges.no) return edges.yes == i + 1;
                    return std::min(edges.yes, edges.no) == i && std::max(edges.yes, edges.no) == i + 1;
                };
                if (stage == ShaderStage::Geometry && joinTarget == blocks.size() - 1 &&
                    blocks[joinTarget].instructions.empty() && !blocks[joinTarget].yes &&
                    !hasPhi(body)) {
                    block.returnLabel = id();
                    block.returnOnTrue = block.yes == joinTarget;
                    block.yes = i + 1;
                    block.no = 0;
                } else if (stage == ShaderStage::Geometry && joinTarget == i + 2 && body.no &&
                           std::min(body.yes, body.no) == joinTarget && std::max(body.yes, body.no) == body.merge &&
                           body.merge > joinTarget && !body.innerLabel && !body.latch && !body.switchBreak &&
                           blocks[joinTarget].returnLabel && !hasPhi(blocks[joinTarget])) {
                    block.merge = i + 1;
                    block.shortCircuit = body.innerLabel = id();
                    continue;
                } else if (body.yes == joinTarget && !body.returnLabel && !body.no && !body.latch &&
                           body.cases.empty() && !hasPhi(body) && !hasPhi(blocks[joinTarget]) && entersBody()) {
                    body.guard = block.condition;
                    body.invertGuard = block.no == i + 1;
                    block.yes = i + 1;
                    block.no = 0;
                }
            }
            block.merge = block.yes;
            if (block.no && !block.latch) {
                const auto target = std::max(block.yes, block.no);
                const auto &early = blocks[std::min(block.yes, block.no)];
                if (blocks[target].switchHeader < i) {
                    block.switchBreak = true;
                    block.merge = std::min(block.yes, block.no);
                    continue;
                }
                if (!early.no && early.yes && early.yes < i && blocks[early.yes].continuation &&
                    target <= blocks[early.yes].latch) {
                    require(!merges[target]);
                    merges[target] = true;
                    block.merge = target;
                    continue;
                }
                const auto isContinue = [&](Word label) {
                    const auto header = blocks[label].yes;
                    return header && header < i && blocks[header].latch == label;
                };
                const auto &exit = blocks[armTail(std::min(block.yes, block.no), target)];
                if (!exit.no && !exit.latch && exit.cases.empty() && exit.yes > target + 1 &&
                    isContinue(exit.yes - 1) && !blocks[exit.yes - 1].no && !merges[target]) {
                    block.merge = target;
                    registerSelection(i);
                    continue;
                }
                if ((isContinue(target) && !blocks[target].no) || isContinue(target - 1)) {
                    block.merge = i;
                    continue;
                }
            }
            if (block.latch || block.no) {
                if (block.latch) {
                    block.merge = block.latch + 1;
                    require(block.merge < blocks.size());
                    if (merges[block.latch] && !blocks[block.latch].no && !block.continuation)
                        block.continuation = id();
                    if (block.no) {
                        const auto foldExit = [&](Word &target) {
                            if (target >= block.latch) return;
                            auto &bridge = blocks[target];
                            if (!bridge.instructions.empty() || bridge.no || bridge.latch || merges[target] ||
                                bridge.yes != block.merge || !bridge.cases.empty()) return;
                            bridge.foldedInto = i;
                            target = block.merge;
                        };
                        if (block.yes != block.merge && block.no != block.merge) {
                            foldExit(block.yes);
                            if (block.yes != block.merge) foldExit(block.no);
                        }
                        const auto target = std::max(block.yes, block.no);
                        const auto body = i + 1 + (blocks[i + 1].foldedInto == i);
                        require(std::min(block.yes, block.no) == body);
                        if (target != block.merge && (target != block.latch || merges[target])) {
                            require(target <= block.latch);
                            block.innerMerge = join(block.yes, block.no);
                            require(block.innerMerge < block.latch ||
                                    (block.innerMerge == block.latch && blocks[block.latch].no));
                            block.innerLabel = id();
                            if (!splitJoin(i, block.innerMerge)) registerSelection(i);
                        }
                    } else
                        require(block.yes == i + 1 && blocks[block.latch].no);
                } else {
                    block.merge = join(block.merge, block.no);
                    if (blocks[block.merge].switchHeader < i) {
                        const auto &arm = blocks[std::min(block.yes, block.no)];
                        if (arm.yes == block.merge && !arm.no && !arm.latch && arm.cases.empty())
                            block.merge = std::max(block.yes, block.no);
                    }
                    if (merges[block.merge] && block.merge > i + 1) {
                        auto &loop = blocks[block.merge - 1];
                        if (loop.latch == block.merge - 1 && !loop.loopExit) {
                            loop.loopExit = id();
                            continue;
                        }
                    }
                    if (merges[block.merge]) {
                        if (splitJoin(i, block.merge)) continue;
                        auto &child = blocks[block.no];
                        Text selector, nested;
                        Word literal = 0, other = 0;
                        const auto &joinLines = blocks[block.merge].instructions;
                        const bool mergePhi = !joinLines.empty() && joinLines.front().find(" = phi ") != Text::npos;
                        const bool switchCase = (!mergePhi || block.yes != block.merge) &&
                            caseTest(block, selector, literal) && child.merge == block.merge &&
                            !merges[block.no] && child.foldedInto == UINT32_MAX &&
                            !blocks[child.yes].splitMerge && !blocks[child.no].splitMerge &&
                            std::none_of(child.cases.begin(), child.cases.end(),
                                [&](auto edge) { return blocks[edge.second].splitMerge; }) &&
                            (child.cases.empty() ? child.instructions.size() == 1 && caseTest(child, nested, other) &&
                                                   nested == selector && literal != other :
                                                   child.instructions.empty() && child.condition == selector);
                        if (!switchCase) {
                            registerSelection(i);
                            continue;
                        }
                        const auto target = block.yes;
                        if (child.cases.empty()) {
                            block.cases.emplace_back(other, child.yes);
                            block.yes = child.no;
                        } else {
                            require(child.cases.size() < 32766);
                            for (const auto &item : child.cases) require(item.first != literal);
                            block.cases = std::move(child.cases);
                            block.yes = child.yes;
                        }
                        block.cases.emplace_back(literal, target);
                        block.instructions.pop_back();
                        block.condition = selector;
                        block.no = 0;
                        child.foldedInto = i;
                        continue;
                    }
                    registerSelection(i);
                    continue;
                }
                require(!merges[block.merge]);
                merges[block.merge] = true;
            }
        }
        const auto phiInput = [&](Text &line) {
            const auto end = line.find(']');
            require(end != Text::npos);
            auto pair = trim(line.substr(1, end - 1));
            const auto value = token(pair);
            line = trim(line.substr(end + 1));
            if (begins(line, ",")) line = trim(line.substr(1));
            return std::pair{value, lookup(pair)};
        };
        const auto incomingValue = [&](Text line, Word source) -> Text {
            const auto start = line.find('[');
            if (start == Text::npos) return {};
            line.remove_prefix(start);
            while (begins(line, "[")) {
                const auto [value, predecessor] = phiInput(line);
                if (predecessor == source) return value;
            }
            return {};
        };
        for (Word i = 1; i < blocks.size(); ++i) {
            const auto &loop = blocks[i];
            if (!loop.latch || loop.latch <= i || loop.merge != loop.latch + 1) continue;
            const auto &exit = blocks[loop.merge];
            if (!exit.instructions.empty() || exit.no || exit.latch || exit.yes <= loop.merge || !exit.cases.empty()) continue;
            const auto &joinBlock = blocks[exit.yes];
            if (joinBlock.no || joinBlock.latch || joinBlock.yes <= exit.yes || !joinBlock.cases.empty() ||
                !std::all_of(joinBlock.instructions.begin(), joinBlock.instructions.end(),
                    [](Text line) { return line.find(" = phi ") != Text::npos; })) continue;
            for (Word j = i + 1; j < loop.latch; ++j) {
                auto &edge = blocks[j];
                if (edge.yes != joinBlock.yes || edge.no || !edge.cases.empty() || edge.latch ||
                    !edge.instructions.empty() || edge.foldedInto != UINT32_MAX || edge.splitMerge) continue;
                const auto &destination = blocks[edge.yes];
                for (auto line : destination.instructions) {
                    if (line.find(" = phi ") == Text::npos) break;
                    const auto value = incomingValue(line, j);
                    auto normal = incomingValue(line, exit.yes);
                    for (auto phi : joinBlock.instructions) {
                        if (token(phi) != normal) continue;
                        normal = incomingValue(phi, loop.merge);
                        break;
                    }
                    require(!value.empty() && value == normal);
                }
                edge.routedBreak = edge.yes;
                edge.yes = edge.merge = loop.merge;
            }
        }
        for (Word i = 0; i < blocks.size(); ++i) {
            const auto incoming = [&](Word index) {
                if (!index) return;
                auto &target = blocks[index];
                target.firstIncoming = std::min(target.firstIncoming, i);
                target.lastIncoming = std::max(target.lastIncoming, i);
            };
            incoming(blocks[i].yes);
            incoming(blocks[i].no);
            for (const auto &edge : blocks[i].cases) incoming(edge.second);
        }
        struct ForwardValue { Text name; Word type; std::size_t offset; };
        std::vector<ForwardValue> forward;
        std::map<std::pair<Word, Text>, Word> bypassValues;
        const auto emitPhi = [](Words &out, Word type, Word result, const Words &pairs) {
            require(!pairs.empty() && pairs.size() < 65532);
            out.push_back((static_cast<Word>(pairs.size() + 3) << 16) | Phi);
            out.insert(out.end(), {type, result});
            out.insert(out.end(), pairs.begin(), pairs.end());
        };
        for (Word i = 0; i < blocks.size(); ++i) {
            auto &block = blocks[i];
            if (block.foldedInto != UINT32_MAX) continue;
            require(blocks[block.yes].foldedInto == UINT32_MAX && blocks[block.no].foldedInto == UINT32_MAX &&
                    blocks[block.merge].foldedInto == UINT32_MAX);
            const auto entersArm = [&](Word target) {
                const auto &arm = blocks[target];
                return !arm.splitMerge || arm.splitParent == i || (arm.splitEntry <= i && i < target);
            };
            require(entersArm(block.yes) && entersArm(block.no));
            for (const auto &edge : block.cases)
                require(blocks[edge.second].foldedInto == UINT32_MAX && entersArm(edge.second));
            require(!block.selections || block.splitHeaders.size() + 1 == block.selections);
            std::vector<Words> splitPhis(block.splitHeaders.size());
            const auto beginBlock = code.size();
            emit(code, Label, {block.label});
            for (const auto label : block.joins) {
                emit(code, Branch, {label});
                emit(code, Label, {label});
            }
            if (!i) {
                declareRayQueries();
                for (const auto line : declarations) instruction(line);
                if (output.replaySamples) selectSample();
            }
            if (!block.guard.empty()) {
                require(!block.latch && !block.splitMerge && block.splitHeaders.empty());
                Words inputs;
                for (Word j = 0; j < blocks.size(); ++j) {
                    const auto &source = blocks[j];
                    if (source.foldedInto != UINT32_MAX || !source.reaches(i)) continue;
                    require(j < i && !source.splitMerge && !source.innerLabel && !source.loopExit);
                    const auto value = j == i - 1 ? operand(block.guard, Boolean) : constant(!block.invertGuard, Boolean);
                    inputs.insert(inputs.end(), {value, source.guardEnd ? source.guardEnd :
                        source.joins.empty() ? source.label : source.joins.back()});
                }
                const auto predicate = id(), body = id();
                block.guardEnd = id();
                emitPhi(code, Boolean, predicate, inputs);
                emit(code, SelectionMerge, {block.guardEnd, 0});
                emit(code, BranchConditional, {predicate, block.invertGuard ? block.guardEnd : body, block.invertGuard ? body : block.guardEnd});
                emit(code, Label, {body});
            }
            for (auto line : block.instructions) {
                if (line.find(" = phi ") == Text::npos) {
                    instruction(line);
                    continue;
                }
                const auto name = token(line);
                require(token(line) == "=" && token(line) == "phi");
                const Word type = scalar(token(line));
                Word result = block.selectHeader == UINT32_MAX ? id() : 0;
                Words pairs;
                std::vector<Words> splitInputs(block.splitHeaders.size());
                LoopPhi back{type, 0};
                while (begins(line, "[")) {
                    auto [value, predecessor] = phiInput(line);
                    if (blocks[predecessor].routedBreak == i) continue;
                    while (blocks[predecessor].foldedInto != UINT32_MAX) predecessor = blocks[predecessor].foldedInto;
                    require(blocks[predecessor].reaches(i));
                    require(predecessor < i || block.splitHeaders.empty());
                    if (predecessor >= i && block.continuation) {
                        require(predecessor <= block.latch);
                        if (!back.result) {
                            back.result = id();
                            pairs.insert(pairs.end(), {back.result, block.continuation});
                        }
                        back.inputs.emplace_back(value, blocks[predecessor].label);
                    } else if (predecessor >= i) {
                        require(predecessor == block.latch);
                        forward.push_back({value, type, code.size() + 3 + pairs.size()});
                        const auto &latch = blocks[predecessor];
                        pairs.insert(pairs.end(), {0, latch.innerLabel ? latch.innerLabel : latch.label});
                    } else {
                        const auto &parent = blocks[predecessor];
                        const auto source = parent.loopExit ? parent.loopExit : parent.innerLabel ? parent.innerLabel :
                            parent.joins.empty() ? parent.label : parent.joins.back();
                        const bool bypass = parent.bypass || (predecessor && blocks[predecessor - 1].shortCircuit);
                        const auto selected = bypass ? bypassValues.find({predecessor, name}) : bypassValues.end();
                        require(!bypass || selected != bypassValues.end());
                        const auto incoming = bypass ? selected->second : operand(value, type);
                        require(!parent.splitMerge || (parent.merge == i && parent.splitIndex < splitInputs.size()));
                        auto &inputs = parent.splitMerge ? splitInputs[parent.splitIndex] : pairs;
                        if (!redirects.empty() && !inputs.empty() && inputs.back() == source)
                            require(inputs[inputs.size() - 2] == incoming);
                        else inputs.insert(inputs.end(), {incoming, source});
                    }
                }
                if (back.result) block.backEdges.push_back(std::move(back));
                for (std::size_t j = 0; j < splitInputs.size(); ++j) {
                    const auto intermediate = id();
                    emitPhi(splitPhis[j], type, intermediate, splitInputs[j]);
                    const auto &child = blocks[block.splitHeaders[j]];
                    const auto &outer = blocks[child.splitParent];
                    require(!outer.splitMerge || (outer.splitIndex > j && outer.splitIndex < splitInputs.size()));
                    auto &dest = outer.splitMerge ? splitInputs[outer.splitIndex] : pairs;
                    dest.insert(dest.end(), {intermediate, child.splitMerge});
                }
                if (block.selectHeader == UINT32_MAX) emitPhi(code, type, result, pairs);
                else {
                    const auto &header = blocks[block.selectHeader];
                    const auto input = [&](Word index) {
                        const auto label = blocks[index == i ? block.selectHeader : index].label;
                        for (std::size_t p = 0; p < pairs.size(); p += 2)
                            if (pairs[p + 1] == label) return pairs[p];
                        throw Unsupported{};
                    };
                    const auto selector = operand(header.condition, Uint);
                    result = input(header.yes);
                    for (const auto &[literal, target] : header.cases) {
                        const auto match = operation(IEqual, Boolean, selector, constant(literal));
                        const auto selected = id();
                        emit(code, Select, {type, selected, match, input(target), result});
                        result = selected;
                    }
                }
                require(values.emplace(std::string(name), Value{type, result}).second);
            }
            if (block.guardEnd) {
                emit(code, Branch, {block.guardEnd});
                emit(code, Label, {block.guardEnd});
            }
            if (!block.splitHeaders.empty()) {
                const auto endBlock = code.size();
                for (std::size_t j = 0; j < block.splitHeaders.size(); ++j) {
                    const auto &child = blocks[block.splitHeaders[j]];
                    const auto &outer = blocks[child.splitParent];
                    emit(code, Label, {child.splitMerge});
                    code.insert(code.end(), splitPhis[j].begin(), splitPhis[j].end());
                    emit(code, Branch, {outer.splitMerge ? outer.splitMerge : block.label});
                }
                std::rotate(code.begin() + beginBlock, code.begin() + endBlock, code.end());
            }
            if (block.bypass) {
                const auto condition = operand(block.condition, Boolean);
                for (auto line : blocks[block.yes].instructions) {
                    if (line.find(" = phi ") == Text::npos) break;
                    const auto direct = incomingValue(line, i), via = incomingValue(line, block.bypass);
                    const auto name = token(line);
                    require(!direct.empty() && !via.empty() && token(line) == "=" && token(line) == "phi");
                    const auto type = scalar(token(line));
                    auto yes = operand(via, type), no = operand(direct, type);
                    if (block.invertGuard) std::swap(yes, no);
                    const auto selected = id();
                    emit(code, Select, {type, selected, condition, yes, no});
                    bypassValues.emplace(std::pair{i, name}, selected);
                }
            }
            if (block.latch) {
                const auto &latch = blocks[block.latch];
                const auto target = block.continuation ? block.continuation : latch.innerLabel && !latch.innerMerge ?
                    latch.innerLabel : latch.label;
                emit(code, LoopMerge, {block.loopExit ? block.loopExit : blocks[block.merge].label, target, 0});
            }
            Word joinedCondition = 0;
            if (block.innerLabel) {
                emit(code, Branch, {block.innerLabel});
                emit(code, Label, {block.innerLabel});
                if (i && blocks[i - 1].shortCircuit) {
                    const auto &previous = blocks[i - 1];
                    require(block.firstIncoming == i - 1 && block.lastIncoming == i - 1 &&
                            block.joins.empty() && previous.joins.empty() && !previous.innerLabel);
                    joinedCondition = id();
                    emitPhi(code, Boolean, joinedCondition, {constant(block.yes == i + 1, Boolean), previous.label,
                                                            operand(block.condition, Boolean), block.label});
                    for (auto line : blocks[block.merge].instructions) {
                        if (line.find(" = phi ") == Text::npos) break;
                        const auto direct = incomingValue(line, i), name = token(line);
                        require(!direct.empty() && token(line) == "=" && token(line) == "phi");
                        const auto type = scalar(token(line)), merged = id();
                        emitPhi(code, type, merged, {operand("undef", type), previous.label, operand(direct, type), block.label});
                        bypassValues.emplace(std::pair{i, name}, merged);
                    }
                }
                if (block.innerMerge) emit(code, SelectionMerge, {block.outerMerge ? block.outerMerge : blocks[block.innerMerge].label, 0});
            }
            if (!block.yes) {
                if (stage == ShaderStage::Amplification) {
                    require(taskGroups[0]);
                    emit(code, EmitMeshTasks, {taskGroups[0], taskGroups[1], taskGroups[2], payload.id});
                    continue;
                }
                if (stage != ShaderStage::Geometry) captureVertex();
                for (const auto &packedOutput : packedOutputs) {
                    const auto color = operation(Load, vectorType(Float, packedOutput.width), packedOutput.variable);
                    std::array<Word, 3> rgb{};
                    for (Word c = 0; c < 3; ++c) {
                        if (c >= packedOutput.width) rgb[c] = constant(0, Float);
                        else if (packedOutput.width == 1) rgb[c] = color;
                        else {
                            rgb[c] = id();
                            emit(code, CompositeExtract, {Float, rgb[c], color, c});
                        }
                    }
                    emit(code, Store, {packedOutput.target, packRgb9e5(rgb)});
                }
                emit(code, block.terminal, {});
            } else if (!block.cases.empty()) {
                auto &end = blocks[block.merge];
                if (!block.latch && !block.splitMerge && block.merge > i && block.yes == block.merge &&
                    end.splitHeaders.empty() && end.joins.empty() && !end.latch && end.guard.empty() &&
                    end.firstIncoming == i && end.lastIncoming < block.merge &&
                    std::all_of(block.cases.begin(), block.cases.end(), [&](auto edge) {
                        return edge.second > i && edge.second <= block.merge;
                    }) &&
                    std::all_of(blocks.begin() + i + 1, blocks.begin() + block.merge, [&](const auto &arm) {
                        return arm.firstIncoming == i && arm.lastIncoming == i && arm.yes == block.merge && !arm.no &&
                               arm.instructions.empty() && arm.cases.empty() && !arm.latch && !arm.splitMerge &&
                               arm.foldedInto == UINT32_MAX && arm.guard.empty() && arm.joins.empty();
                    })) {
                    end.selectHeader = i;
                    emit(code, Branch, {blocks[block.merge].label});
                    i = block.merge - 1;
                    continue;
                }
                const auto selector = operand(block.condition, Uint);
                if (!block.innerMerge)
                    emit(code, SelectionMerge, {block.splitMerge ? block.splitMerge : blocks[block.merge].label, 0});
                const auto destination = [&](Word target) {
                    return block.splitMerge && target == block.merge ? block.splitMerge : blocks[target].label;
                };
                code.insert(code.end(), {((3 + 2 * Word(block.cases.size())) << 16) | Switch, selector, destination(block.yes)});
                for (const auto &[literal, target] : block.cases)
                    code.insert(code.end(), {literal, destination(target)});
            } else if (!block.no) {
                if (block.returnLabel) {
                    const auto condition = operand(block.condition, Boolean), resume = id();
                    emit(code, SelectionMerge, {resume, 0});
                    emit(code, BranchConditional, {condition, block.returnOnTrue ? block.returnLabel : resume,
                        block.returnOnTrue ? resume : block.returnLabel});
                    emit(code, Label, {block.returnLabel});
                    emit(code, Return, {});
                    emit(code, Label, {resume});
                }
                const auto &target = blocks[block.yes];
                if (block.yes < i && target.continuation) {
                    emit(code, Branch, {target.continuation});
                    if (target.latch != i) continue;
                    emit(code, Label, {target.continuation});
                    for (const auto &back : target.backEdges) {
                        Words pairs;
                        for (const auto &[value, label] : back.inputs)
                            pairs.insert(pairs.end(), {operand(value, back.type), label});
                        emitPhi(code, back.type, back.result, pairs);
                    }
                }
                emit(code, Branch, {block.splitMerge ? block.splitMerge : target.label});
            } else if (block.shortCircuit) {
                const auto condition = operand(block.condition, Boolean), body = blocks[i + 1].label;
                emit(code, SelectionMerge, {block.shortCircuit, 0});
                emit(code, BranchConditional, {condition, block.yes == i + 1 ? body : block.shortCircuit,
                                               block.no == i + 1 ? body : block.shortCircuit});
            } else {
                const auto condition = joinedCondition ? joinedCondition : operand(block.condition, Boolean);
                const auto destination = [&](Word index) {
                    if (block.outerMerge && index == (block.innerMerge ? block.innerMerge : block.merge)) return block.outerMerge;
                    if (block.loopExit && index == block.merge) return block.loopExit;
                    if (block.splitMerge && index == block.merge) return block.splitMerge;
                    const auto &target = blocks[index];
                    return index < i && target.continuation ? target.continuation : target.label;
                };
                if (!block.latch && block.merge != i && !block.switchBreak)
                    emit(code, SelectionMerge, {block.outerMerge ? block.outerMerge :
                        block.splitMerge ? block.splitMerge : blocks[block.merge].label, 0});
                emit(code, BranchConditional, {condition, destination(block.yes), destination(block.no)});
                if (block.loopExit) {
                    emit(code, Label, {block.loopExit});
                    emit(code, Branch, {blocks[block.merge].label});
                }
            }
        }
        for (const auto &value : forward)
            code[value.offset] = operand(value.name, value.type);
    }

    void baseTypes()
    {
        emit(types, TypeVoid, {Void});
        emit(types, TypeBool, {Boolean});
        emit(types, TypeInt, {Uint, 32, 0});
        emit(types, TypeInt, {Sint, 32, 1});
        emit(types, TypeFloat, {Float, 32});
        emit(types, TypeVector, {Vector3, Uint, 3});
        emit(types, TypeFunction, {Signature, Void});
    }

public:
    Compiler(const ModuleText &doc, ShaderStage shaderStage, Word baseBinding, const RootSignatureLayout &layout,
             SpirvShader &shader, const StreamOutputWire *capture, Word samples = 1, bool dual = false,
             const SpirvShader *previous = nullptr, Word packed = 0)
        : module(doc), stage(shaderStage), firstBinding(baseBinding), root(layout), output(shader), streamOutput(capture),
          sampleCount(samples), dualSource(dual), producer(previous), packedTargets(packed) {}

    void queryReduction()
    {
        output.groupSize = {1, 1, 1};
        baseTypes();
        emit(code, Function, {Void, Main, 0, Signature});
        const auto entry = id(), loop = id(), body = id(), resolve = id();
        emit(code, Label, {entry});
        const Resource params{2, 0, 0, 0, 1, true}, buffer{1, 0, 0, 0, 0, false};
        const auto zero = constant(0), one = constant(1), two = constant(2);
        const auto field = builtin(28, 0);
        const auto first = operation(IMul, Uint, field, two);
        const auto stride = operation(IMul, Uint, operation(Load, Uint, address(params, zero)), two);
        const auto count = operation(Load, Uint, address(params, one));
        const auto mode = operation(Load, Uint, address(params, two));
        const auto meshStart = operation(Load, Uint, address(params, constant(3)));
        const auto binary = operation(INotEqual, Boolean, mode, zero);
        const auto meshField = operation(UGreaterEqual, Boolean, field, constant(LegacyPipelineStatisticsFields));
        const auto pixel = operation(IEqual, Boolean, field,
            constant(offsetof(D3D12_QUERY_DATA_PIPELINE_STATISTICS, PSInvocations) / sizeof(UINT64)));
        const auto start = id(), end = id(), meshOffset = id();
        emit(code, Select, {Uint, start, meshField, meshStart, zero});
        emit(code, Select, {Uint, end, operation(LogicalOr, Boolean, meshField, pixel), count, meshStart});
        emit(code, Select, {Uint, meshOffset, meshField,
            operation(ISub, Uint, first, constant(2 * (LegacyPipelineStatisticsFields - 1))), zero});
        emit(code, Branch, {loop});
        emit(code, Label, {loop});
        const auto index = id(), low = id(), high = id(), nextIndex = id(), nextLow = id(), nextHigh = id();
        emit(code, Phi, {Uint, index, start, entry, nextIndex, body});
        emit(code, Phi, {Uint, low, zero, entry, nextLow, body});
        emit(code, Phi, {Uint, high, zero, entry, nextHigh, body});
        const auto active = operation(ULess, Boolean, index, end);
        emit(code, LoopMerge, {resolve, body, 0});
        emit(code, BranchConditional, {active, body, resolve});
        emit(code, Label, {body});
        const auto column = id();
        emit(code, Select, {Uint, column, operation(ULess, Boolean, index, meshStart), first, meshOffset});
        emit(code, IAdd, {Uint, nextIndex, index, one});
        const auto offset = operation(IAdd, Uint, column, operation(IMul, Uint, nextIndex, stride));
        const auto sampleLow = operation(Load, Uint, address(buffer, offset));
        const auto sampleHigh = operation(Load, Uint, address(buffer, operation(IAdd, Uint, offset, one)));
        const auto sum = extendedInteger(IAddCarry, low, sampleLow), carry = id();
        emit(code, CompositeExtract, {Uint, nextLow, sum, 0});
        emit(code, CompositeExtract, {Uint, carry, sum, 1});
        emit(code, IAdd, {Uint, nextHigh, operation(IAdd, Uint, high, sampleHigh), carry});
        emit(code, Branch, {loop});
        emit(code, Label, {resolve});
        const auto visible = operation(INotEqual, Boolean, operation(BitwiseOr, Uint, low, high), zero);
        const auto normalized = id(), resultLow = id(), resultHigh = id();
        emit(code, Select, {Uint, normalized, visible, one, zero});
        emit(code, Select, {Uint, resultLow, binary, normalized, low});
        emit(code, Select, {Uint, resultHigh, binary, zero, high});
        emit(code, Store, {address(buffer, first), resultLow});
        emit(code, Store, {address(buffer, operation(IAdd, Uint, first, one)), resultHigh});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void transformWords(WordTransform transform)
    {
        output.groupSize = {64, 1, 1};
        baseTypes();
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        const Resource buffer{1, 0, 0, 0, 0, false}, params{2, 0, 0, 0, 1, true};
        const auto count = operation(Load, Uint, address(params, constant(0)));
        const auto pitch = operation(Load, Uint, address(params, constant(1)));
        const auto index = operation(IAdd, Uint, builtin(28, 0), operation(IMul, Uint, pitch, builtin(28, 1)));
        const auto active = operation(ULess, Boolean, index, count), body = id(), done = id();
        emit(code, SelectionMerge, {done, 0});
        emit(code, BranchConditional, {active, body, done});
        emit(code, Label, {body});
        if (transform == WordTransform::StripCut || transform == WordTransform::Depth24 || transform == WordTransform::OpaqueBgrx) {
            const auto element = address(buffer, index), value = operation(Load, Uint, element);
            emit(code, Store, {element, transform == WordTransform::StripCut ? operation(IAdd, Uint, value, constant(StripCutBias)) :
                transform == WordTransform::OpaqueBgrx ? operation(BitwiseOr, Uint, value, constant(0xff000000)) :
                operation(BitwiseAnd, Uint, value, constant(0x00ffffff))});
        } else {
            const bool pack = transform == WordTransform::Pack24 || transform == WordTransform::Pack32;
            const bool wide = transform == WordTransform::Pack32 || transform == WordTransform::Unpack32;
            const auto depthBase = operation(IMul, Uint, count, constant(wide ? 8 : 4));
            const auto stencilBase = operation(IMul, Uint, count, constant(wide ? 12 : 8));
            const auto stencil = address(buffer, operation(IAdd, Uint, stencilBase, index));
            auto stamps = pack ? operation(Load, Uint, stencil) : constant(0);
            const auto first = operation(IMul, Uint, index, constant(4));
            for (Word lane = 0; lane < 4; ++lane) {
                const auto pixel = operation(IAdd, Uint, first, constant(lane));
                const auto depth = address(buffer, operation(IAdd, Uint, depthBase, pixel));
                const auto offset = wide ? operation(IMul, Uint, pixel, constant(2)) : pixel;
                const auto packed = address(buffer, offset);
                const auto extra = wide ? address(buffer, operation(IAdd, Uint, offset, constant(1))) : packed;
                const auto shift = constant(lane * 8);
                auto value = operation(Load, Uint, pack ? depth : packed);
                if (!wide) value = operation(BitwiseAnd, Uint, value, constant(0x00ffffff));
                if (pack) {
                    const auto byte = operation(BitwiseAnd, Uint, operation(ShiftRightLogical, Uint, stamps, shift), constant(255));
                    if (wide) emit(code, Store, {extra, byte});
                    else value = operation(BitwiseOr, Uint, value, operation(ShiftLeftLogical, Uint, byte, constant(24)));
                    emit(code, Store, {packed, value});
                } else {
                    const auto raw = operation(Load, Uint, extra);
                    const auto byte = wide ? operation(BitwiseAnd, Uint, raw, constant(255)) :
                        operation(ShiftRightLogical, Uint, raw, constant(24));
                    stamps = operation(BitwiseOr, Uint, stamps, operation(ShiftLeftLogical, Uint, byte, shift));
                    emit(code, Store, {depth, value});
                }
            }
            if (!pack) emit(code, Store, {stencil, stamps});
        }
        emit(code, Branch, {done});
        emit(code, Label, {done});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void swizzleCopy()
    {
        output.groupSize = {64, 1, 1};
        baseTypes();
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        const Resource canonical{1, 0, 0, 0, 0, false}, linear{1, 0, 0, 0, 1, false}, params{2, 0, 0, 0, 2, true};
        const auto parameter = [&](Word index) { return operation(Load, Uint, address(params, constant(index))); };
        const auto tilesX = parameter(0), tileWidth = parameter(1), tileHeight = parameter(2);
        const auto xMask = parameter(3), yMask = parameter(4);
        const auto store = operation(INotEqual, Boolean, parameter(5), constant(0));
        const auto x = operation(ShiftLeftLogical, Uint, builtin(28, 0), constant(2)), y = builtin(28, 1);
        const auto xBits = operation(BitCount, Uint, xMask), yBits = operation(BitCount, Uint, yMask);
        const auto tileX = operation(ShiftRightLogical, Uint, x, xBits);
        const auto tileY = operation(ShiftRightLogical, Uint, y, yBits);
        const auto tile = operation(IAdd, Uint, operation(IMul, Uint, tileY, tilesX), tileX);
        const auto localX = operation(BitwiseAnd, Uint, x, operation(ISub, Uint, tileWidth, constant(1)));
        const auto localY = operation(BitwiseAnd, Uint, y, operation(ISub, Uint, tileHeight, constant(1)));
        const auto lowXBits = operation(ISub, Uint, xBits, constant(4));
        const auto lowYBits = operation(ISub, Uint, yBits, constant(4));
        const auto lowX = operation(BitwiseAnd, Uint, operation(ShiftLeftLogical, Uint, localX, lowYBits),
                                    operation(BitwiseAnd, Uint, xMask, constant(0xf0)));
        const auto lowY = operation(BitwiseAnd, Uint, operation(ShiftLeftLogical, Uint, localY, constant(4)),
                                    operation(BitwiseAnd, Uint, yMask, constant(0xf0)));
        const auto low = operation(BitwiseOr, Uint, operation(BitwiseAnd, Uint, localX, constant(0xf)),
                                   operation(BitwiseOr, Uint, lowX, lowY));
        const auto spread = [&](Word coordinate, Word shift) {
            const auto nibble = operation(ShiftRightLogical, Uint, coordinate, shift);
            const auto pairs = operation(BitwiseOr, Uint, nibble, operation(ShiftLeftLogical, Uint, nibble, constant(2)));
            const auto split = operation(BitwiseAnd, Uint, pairs, constant(0x33));
            const auto bits = operation(BitwiseOr, Uint, split, operation(ShiftLeftLogical, Uint, split, constant(1)));
            return operation(BitwiseAnd, Uint, bits, constant(0x55));
        };
        const auto highX = operation(ShiftLeftLogical, Uint, spread(localX, lowXBits), constant(9));
        const auto highY = operation(ShiftLeftLogical, Uint, spread(localY, lowYBits), constant(8));
        const auto offset = operation(BitwiseOr, Uint, low, operation(BitwiseOr, Uint, highX, highY));
        const auto swizzled = operation(BitwiseOr, Uint, operation(ShiftLeftLogical, Uint, tile, constant(16)), offset);
        const auto pitch = operation(IMul, Uint, tilesX, tileWidth);
        const auto rowMajor = operation(IAdd, Uint, operation(IMul, Uint, y, pitch), x);
        const auto tiledWord = address(canonical, operation(ShiftRightLogical, Uint, swizzled, constant(2)));
        const auto linearWord = address(linear, operation(ShiftRightLogical, Uint, rowMajor, constant(2)));
        const auto encode = id(), decode = id(), done = id();
        emit(code, SelectionMerge, {done, 0});
        emit(code, BranchConditional, {store, encode, decode});
        emit(code, Label, {encode});
        emit(code, Store, {tiledWord, operation(Load, Uint, linearWord)});
        emit(code, Branch, {done});
        emit(code, Label, {decode});
        emit(code, Store, {linearWord, operation(Load, Uint, tiledWord)});
        emit(code, Branch, {done});
        emit(code, Label, {done});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void feedbackResolve(bool encode, bool minMip, bool clear)
    {
        require(!clear || encode);
        output.groupSize = {8, 8, 1};
        baseTypes();
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        Resource map{1, 0, 0, 0, 0, false, UINT32_MAX, 5, 7};
        Resource data{1, 0, 0, 0, 1, false, UINT32_MAX, 5, 10};
        map.imageFormat = 33;
        data.imageFormat = 39;
        const Resource params{2, 0, 0, 0, 2, true};
        const auto parameter = [&](Word index) { return operation(Load, Uint, address(params, constant(index))); };
        const auto x = builtin(28, 0), y = builtin(28, 1);
        const auto inside = operation(LogicalAnd, Boolean, operation(ULess, Boolean, x, parameter(3)),
                                      operation(ULess, Boolean, y, parameter(4)));
        const auto body = id(), done = id();
        emit(code, SelectionMerge, {done, 0});
        emit(code, BranchConditional, {inside, body, done});
        emit(code, Label, {body});
        const auto image = imageDescriptor(map, encode ? ImageAccess::Write : ImageAccess::Read);
        const auto px = operation(IAdd, Uint, parameter(0), x), py = operation(IAdd, Uint, parameter(1), y);
        const auto slice = parameter(2), zero = constant(0), one = constant(1), full = constant(255);
        const auto vector = vectorType(Uint, 4);
        const auto coord = [&](Word u, Word v) {
            const auto result = id();
            emit(code, CompositeConstruct, {Vector3, result, u, v, slice});
            return result;
        };
        const auto read = [&](Word object, Word addressId) {
            const auto texelValue = id(), channel = id();
            emit(code, ImageRead, {vector, texelValue, object, addressId});
            emit(code, CompositeExtract, {Uint, channel, texelValue, 0});
            return channel;
        };
        const auto select = [&](Word condition, Word yes, Word no) {
            const auto result = id();
            emit(code, Select, {Uint, result, condition, yes, no});
            return result;
        };
        const auto location = coord(px, py);
        Word buffer = 0, index = 0;
        if (!clear) {
            imageCapabilities.insert(49);
            buffer = imageDescriptor(data, encode ? ImageAccess::Read : ImageAccess::Write);
            index = operation(IAdd, Uint, parameter(12), operation(IAdd, Uint, operation(IMul, Uint, y, parameter(5)), x));
        }
        const auto mask = minMip ? 0 : operation(ShiftLeftLogical, Uint, one, parameter(6));
        Word value;
        if (encode) {
            const auto source = clear ? (minMip ? full : zero) : read(buffer, index);
            if (minMip) {
                const auto valid = operation(ULess, Boolean, source, constant(15));
                value = operation(ShiftLeftLogical, Uint, select(valid, operation(ISub, Uint, full, source), zero), constant(16));
            } else {
                const auto previous = read(image, location);
                const auto preserved = operation(BitwiseAnd, Uint, previous, operation(BitwiseXor, Uint, mask, constant(UINT32_MAX)));
                value = operation(BitwiseOr, Uint, preserved, select(operation(INotEqual, Boolean, source, zero), mask, zero));
            }
        } else if (!minMip) {
            const auto bit = operation(BitwiseAnd, Uint, read(image, location), mask);
            value = select(operation(INotEqual, Boolean, bit, zero), full, zero);
        } else {
            const auto encoded = operation(ShiftRightLogical, Uint, read(image, location), constant(16));
            const auto initial = operation(ISub, Uint, full, operation(BitwiseAnd, Uint, encoded, full));
            const auto levels = parameter(11);
            Word paired[2], begin[2], end[2], divisor[2];
            for (Word axis = 0; axis < 2; ++axis) {
                const auto region = parameter(9 + axis);
                paired[axis] = parameter(7 + axis);
                begin[axis] = operation(IMul, Uint, axis ? py : px, region);
                const auto limit = operation(IAdd, Uint, begin[axis], region);
                end[axis] = select(operation(ULess, Boolean, limit, paired[axis]), limit, paired[axis]);
                divisor[axis] = operation(IMul, Uint, paired[axis], region);
            }
            const auto loop = id(), scan = id(), advance = id(), resolved = id();
            const auto mip = id(), nextMip = id(), minimum = id(), nextMinimum = id();
            emit(code, Branch, {loop});
            emit(code, Label, {loop});
            emit(code, Phi, {Uint, mip, zero, body, nextMip, advance});
            emit(code, Phi, {Uint, minimum, initial, body, nextMinimum, advance});
            const auto active = operation(LogicalAnd, Boolean, operation(ULess, Boolean, mip, levels),
                                          operation(ULess, Boolean, mip, minimum));
            emit(code, LoopMerge, {resolved, advance, 0});
            emit(code, BranchConditional, {active, scan, resolved});
            emit(code, Label, {scan});
            const auto bit = operation(ShiftLeftLogical, Uint, one, mip);
            Word lo[2], hi[2];
            for (Word axis = 0; axis < 2; ++axis) {
                const auto reduced = operation(ShiftRightLogical, Uint, paired[axis], mip);
                const auto extent = select(operation(IEqual, Boolean, reduced, zero), one, reduced);
                lo[axis] = operation(UDiv, Uint, operation(IMul, Uint, begin[axis], extent), divisor[axis]);
                const auto last = operation(ISub, Uint, operation(IMul, Uint, end[axis], extent), one);
                hi[axis] = operation(UDiv, Uint, last, divisor[axis]);
            }
            const auto taps = id(), step = id(), endTaps = id();
            const auto u = id(), v = id(), nextU = id(), nextV = id();
            emit(code, Branch, {taps});
            emit(code, Label, {taps});
            emit(code, Phi, {Uint, u, lo[0], scan, nextU, step});
            emit(code, Phi, {Uint, v, lo[1], scan, nextV, step});
            const auto bits = read(image, coord(u, v));
            const auto used = operation(INotEqual, Boolean, operation(BitwiseAnd, Uint, bits, bit), zero);
            emit(code, LoopMerge, {endTaps, step, 0});
            emit(code, BranchConditional, {used, endTaps, step});
            emit(code, Label, {step});
            const auto endRow = operation(IEqual, Boolean, u, hi[0]);
            emit(code, Select, {Uint, nextU, endRow, lo[0], operation(IAdd, Uint, u, one)});
            emit(code, IAdd, {Uint, nextV, v, select(endRow, one, zero)});
            emit(code, BranchConditional, {operation(UGreater, Boolean, nextV, hi[1]), endTaps, taps});
            emit(code, Label, {endTaps});
            emit(code, Branch, {advance});
            emit(code, Label, {advance});
            emit(code, Select, {Uint, nextMinimum, used, mip, minimum});
            emit(code, IAdd, {Uint, nextMip, mip, one});
            emit(code, Branch, {loop});
            emit(code, Label, {resolved});
            value = minimum;
        }
        const auto result = id();
        emit(code, CompositeConstruct, {vector, result, value, zero, zero, zero});
        emit(code, ImageWrite, {encode ? image : buffer, encode ? location : index, result});
        emit(code, Branch, {done});
        emit(code, Label, {done});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void videoVertex()
    {
        baseTypes();
        const auto vec = vectorType(Float, 4), position = id();
        emit(globals, Variable, {pointerType(vec, 3), position, 3});
        emit(decorations, Decorate, {position, 11, 0});
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        const auto vertex = operation(Load, Uint, builtinVariable(42, Uint));
        const auto coordinate = [&](Word index) {
            return selectFloat(operation(IEqual, Boolean, vertex, constant(index)), floatConstant(3), floatConstant(-1));
        };
        const auto value = id();
        emit(code, CompositeConstruct, {vec, value, coordinate(1), coordinate(2), floatConstant(0), floatConstant(1)});
        emit(code, Store, {position, value});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void videoRgb()
    {
        baseTypes();
        declarePushConstants();
        glsl = id();
        const auto vec = vectorType(Float, 4), xy = vectorType(Float, 2), color = id();
        emit(globals, Variable, {pointerType(vec, 3), color, 3});
        emit(decorations, Decorate, {color, 30, 0});
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        const auto field = [&](Word index) {
            const auto pointer = id();
            emit(code, AccessChain, {pushPointer, pointer, push, constant(0), constant(index)});
            return operation(Load, Uint, pointer);
        };
        const auto channel = [&](Word vector, Word index) {
            const auto result = id();
            emit(code, CompositeExtract, {Float, result, vector, index});
            return result;
        };
        const auto outputPixel = [&](Word red, Word green, Word blue, Word alpha) {
            const auto value = id();
            emit(code, CompositeConstruct, {vec, value, red, green, blue, alpha});
            emit(code, Store, {color, value});
            emit(code, Return, {});
        };
        const auto add = [&](Word a, Word b) { return operation(FAdd, Float, a, b); };
        const auto sub = [&](Word a, Word b) { return operation(FSub, Float, a, b); };
        const auto mul = [&](Word a, Word b) { return operation(FMul, Float, a, b); };
        const auto divide = [&](Word a, Word b) { return operation(FDiv, Float, a, b); };
        const auto clamp = [&](Word value, Word lo, Word hi) {
            const auto result = id();
            emit(code, ExtInst, {Float, result, glsl, 43, value, lo, hi});
            return result;
        };
        const auto zero = floatConstant(0), half = floatConstant(0.5f), one = floatConstant(1);
        Word source[4], destination[4], background[4];
        for (Word i = 0; i < 4; ++i) {
            source[i] = operation(Bitcast, Float, field(i));
            destination[i] = operation(Bitcast, Float, field(i + 4));
            background[i] = operation(Bitcast, Float, field(i + 8));
        }
        const auto coord = operation(Load, vec, builtinVariable(15, vec));
        const Word pos[] = {channel(coord, 0), channel(coord, 1)};
        const auto contains = [&](Word axis) {
            return operation(LogicalAnd, Boolean, operation(FGreaterEqual, Boolean, pos[axis], destination[axis]),
                             operation(FLess, Boolean, pos[axis], destination[axis + 2]));
        };
        const auto inside = operation(LogicalAnd, Boolean, contains(0), contains(1));
        const auto draw = id(), fill = id();
        emit(code, SelectionMerge, {draw, 0});
        emit(code, BranchConditional, {inside, draw, fill});
        emit(code, Label, {fill});
        outputPixel(background[0], background[1], background[2], background[3]);
        emit(code, Label, {draw});

        const auto mode = field(12), ten = operation(INotEqual, Boolean, field(13), constant(0));
        const auto limited = operation(INotEqual, Boolean, mode, constant(Word(VideoConversion::Bt709Full)));
        const auto pq = operation(UGreaterEqual, Boolean, mode, constant(Word(VideoConversion::Pq2020Left)));
        const auto scRgb = operation(UGreaterEqual, Boolean, mode, constant(Word(VideoConversion::PqScRgbLeft)));
        const auto top = operation(LogicalOr, Boolean,
            operation(IEqual, Boolean, mode, constant(Word(VideoConversion::Pq2020TopLeft))),
            operation(IEqual, Boolean, mode, constant(Word(VideoConversion::PqScRgbTopLeft))));
        const Resource plane{0, 0, 0, 0, 0, false, UINT32_MAX, 9, 2};
        const auto texture = imageType(plane), combined = id();
        emit(types, TypeSampledImage, {combined, texture});
        const auto binding = [&](Word index) {
            const auto variable = id();
            emit(globals, Variable, {pointerType(combined, 0), variable, 0});
            emit(decorations, Decorate, {variable, 34, 0});
            emit(decorations, Decorate, {variable, 33, index});
            return operation(Load, combined, variable);
        };
        const auto luma = binding(0), chroma = binding(1);
        imageCapabilities.insert(50);
        const auto size = operation(ImageQuerySizeLod, vectorType(Uint, 2), operation(ImageObject, texture, luma), constant(0));
        const auto dimensions = operation(ConvertUToF, xy, size);
        Word position[2];
        for (Word axis = 0; axis < 2; ++axis) {
            const auto low = source[axis], high = source[axis + 2];
            const auto t = divide(sub(pos[axis], destination[axis]), sub(destination[axis + 2], destination[axis]));
            const auto mixed = id();
            emit(code, ExtInst, {Float, mixed, glsl, 46, low, high, t});
            position[axis] = clamp(mixed, add(low, half), sub(high, half));
        }
        const auto sample = [&](Word planeSampler, Word x, Word y) {
            const auto point = id(), value = id();
            emit(code, CompositeConstruct, {xy, point, x, y});
            const auto normalized = operation(FDiv, xy, point, dimensions);
            emit(code, ImageSampleExplicitLod, {vec, value, planeSampler, normalized, 2, zero});
            return value;
        };
        const auto ySample = sample(luma, position[0], position[1]);
        const auto uv = sample(chroma, add(position[0], half), add(position[1], selectFloat(top, half, zero)));
        const auto scale = selectFloat(ten, floatConstant(65535.0f / 64.0f), floatConstant(255));
        const auto depth = selectFloat(ten, floatConstant(4), one);
        const auto high = selectFloat(ten, floatConstant(1023), floatConstant(255));
        const auto bias = selectFloat(limited, mul(floatConstant(16), depth), zero);
        const auto y = divide(sub(mul(channel(ySample, 0), scale), bias), selectFloat(limited, mul(floatConstant(219), depth), high));
        const auto neutral = mul(floatConstant(128), depth);
        const auto range = selectFloat(limited, mul(floatConstant(224), depth), high);
        const auto u = divide(sub(mul(channel(uv, 0), scale), neutral), range);
        const auto v = divide(sub(mul(channel(uv, 1), scale), neutral), range);
        const auto kr = selectFloat(pq, floatConstant(0.2627f), floatConstant(0.2126f));
        const auto kb = selectFloat(pq, floatConstant(0.0593f), floatConstant(0.0722f));
        const auto r = add(y, mul(mul(floatConstant(2), sub(one, kr)), v));
        const auto b = add(y, mul(mul(floatConstant(2), sub(one, kb)), u));
        const auto g = divide(sub(sub(y, mul(kr, r)), mul(kb, b)), sub(sub(one, kr), kb));
        const auto hdr = id(), sdr = id(), pass = id(), convert = id();
        emit(code, SelectionMerge, {sdr, 0});
        emit(code, BranchConditional, {pq, hdr, sdr});
        emit(code, Label, {hdr});
        emit(code, SelectionMerge, {convert, 0});
        emit(code, BranchConditional, {scRgb, convert, pass});
        emit(code, Label, {pass});
        outputPixel(r, g, b, background[3]);
        emit(code, Label, {convert});
        const auto pqLinear = [&](Word value) {
            const auto p = floatPower(clamp(value, zero, one), 32.0f / 2523.0f);
            const auto numerator = id();
            emit(code, ExtInst, {Float, numerator, glsl, 40, sub(p, floatConstant(3424.0f / 4096.0f)), zero});
            const auto denominator = sub(floatConstant(2413.0f / 128.0f), mul(floatConstant(2392.0f / 128.0f), p));
            return mul(floatConstant(125), floatPower(divide(numerator, denominator), 16384.0f / 2610.0f));
        };
        const auto lr = pqLinear(r), lg = pqLinear(g), lb = pqLinear(b);
        const auto transform = [&](float cr, float cg, float cb) {
            return add(add(mul(lr, floatConstant(cr)), mul(lg, floatConstant(cg))), mul(lb, floatConstant(cb)));
        };
        outputPixel(transform(1.660491f, -0.587641f, -0.072850f), transform(-0.124550f, 1.132900f, -0.008349f),
                    transform(-0.018151f, -0.100579f, 1.118730f), background[3]);
        emit(code, Label, {sdr});
        const auto bt709 = [&](Word value) {
            const auto gamma = clamp(value, zero, one);
            const auto linear = floatPower(divide(add(gamma, floatConstant(0.099f)), floatConstant(1.099f)), 1.0f / 0.45f);
            return srgbChannel(selectFloat(operation(FLess, Boolean, gamma, floatConstant(0.081f)),
                                           divide(gamma, floatConstant(4.5f)), linear));
        };
        outputPixel(bt709(r), bt709(g), bt709(b), background[3]);
        emit(code, FunctionEnd, {});
        finish();
    }

    void videoPack(Word format)
    {
        output.groupSize = {8, 8, 1};
        baseTypes();
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        const Resource luma{0, 0, 0, 0, 0, false, UINT32_MAX, 9, 2};
        const Resource chroma{0, 0, 1, 0, 1, false, UINT32_MAX, 9, 2};
        Resource target{1, 0, 0, 0, 2, false, UINT32_MAX, 9, 2};
        target.imageFormat = format == DXGI_FORMAT_Y210 ? 10 : format == DXGI_FORMAT_Y410 ? 11 : 4;
        if (target.imageFormat != 4) imageCapabilities.insert(49);
        const Resource params{2, 0, 0, 0, 3, true};
        const auto width = operation(Load, Uint, address(params, constant(0)));
        const auto height = operation(Load, Uint, address(params, constant(1)));
        const auto x = builtin(28, 0), y = builtin(28, 1);
        const auto inside = operation(LogicalAnd, Boolean, operation(ULess, Boolean, x, width),
                                      operation(ULess, Boolean, y, height));
        const auto body = id(), done = id();
        emit(code, SelectionMerge, {done, 0});
        emit(code, BranchConditional, {inside, body, done});
        emit(code, Label, {body});
        const auto planeY = imageDescriptor(luma, ImageAccess::Read);
        const auto planeUV = imageDescriptor(chroma, ImageAccess::Read);
        const auto packed = imageDescriptor(target, ImageAccess::Write);
        const auto vec = vectorType(Float, 4);
        const auto coord = [&](Word column) {
            const auto at = id();
            emit(code, CompositeConstruct, {vectorType(Uint, 2), at, column, y});
            return at;
        };
        const auto fetch = [&](Word image, Word position) {
            const auto pixel = id();
            emit(code, ImageFetch, {vec, pixel, image, position, 2, constant(0)});
            return pixel;
        };
        const auto channel = [&](Word pixel, Word component) {
            const auto result = id();
            emit(code, CompositeExtract, {Float, result, pixel, component});
            return result;
        };
        const auto pos = coord(x), uv = fetch(planeUV, pos), u = channel(uv, 0), v = channel(uv, 1);
        auto value = id();
        if (format == DXGI_FORMAT_YUY2 || format == DXGI_FORMAT_Y210) {
            const auto left = operation(IAdd, Uint, x, x);
            const auto a = channel(fetch(planeY, coord(left)), 0);
            const auto b = channel(fetch(planeY, coord(operation(IAdd, Uint, left, constant(1)))), 0);
            emit(code, CompositeConstruct, {vec, value, a, u, b, v});
            if (format == DXGI_FORMAT_Y210) {
                const float scale = 65472.0f / 65535.0f;
                Word bits;
                std::memcpy(&bits, &scale, sizeof(bits));
                const auto factor = constant(bits, Float), factors = id();
                emit(code, CompositeConstruct, {vec, factors, factor, factor, factor, factor});
                value = operation(FMul, vec, value, factors);
            }
        } else {
            const auto a = channel(fetch(planeY, pos), 0), one = constant(0x3f800000, Float);
            if (format == DXGI_FORMAT_AYUV) emit(code, CompositeConstruct, {vec, value, v, u, a, one});
            else emit(code, CompositeConstruct, {vec, value, u, a, v, one});
        }
        emit(code, ImageWrite, {packed, pos, value});
        emit(code, Branch, {done});
        emit(code, Label, {done});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void rgb9e5Transfer(Word shape, bool store)
    {
        output.groupSize = shape == 6 ? std::array<Word, 3>{64, 1, 1} : std::array<Word, 3>{8, 8, 1};
        baseTypes();
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        Resource packed{1, 0, 0, 0, 0, false, UINT32_MAX, 5, shape};
        Resource linear{1, 0, 1, 0, 1, false, UINT32_MAX, 9, shape};
        packed.imageFormat = 33;
        linear.imageFormat = 1;
        const auto src = imageDescriptor(packed, store ? ImageAccess::Write : ImageAccess::Read);
        const auto dst = imageDescriptor(linear, store ? ImageAccess::Read : ImageAccess::Write);
        const auto coord = id(), x = builtin(28, 0), z = builtin(28, 2);
        if (shape == 6) emit(code, CompositeConstruct, {vectorType(Uint, 2), coord, x, z});
        else emit(code, CompositeConstruct, {Vector3, coord, x, builtin(28, 1), z});
        const auto inside = sparseAccess(linear, dst, {}, coord, constant(0));
        const auto body = id(), done = id();
        emit(code, SelectionMerge, {done, 0});
        emit(code, BranchConditional, {inside, body, done});
        emit(code, Label, {body});
        const auto zero = constant(0), one = constant(0x3f800000, Float);
        for (Word sample = 0; sample < sampleCount; ++sample) {
            const auto input = id(), outputValue = id();
            const auto inputType = vectorType(store ? Float : Uint, 4);
            const auto read = store ? dst : src, write = store ? src : dst;
            if (sampleCount > 1) emit(code, ImageRead, {inputType, input, read, coord, 64, constant(sample)});
            else emit(code, ImageRead, {inputType, input, read, coord});
            Word value, merge = 0;
            if (store) {
                const auto alpha = id(), update = id();
                emit(code, CompositeExtract, {Float, alpha, input, 3});
                const auto touched = operation(FUnordNotEqual, Boolean, alpha, one);
                merge = id();
                emit(code, SelectionMerge, {merge, 0});
                emit(code, BranchConditional, {touched, update, merge});
                emit(code, Label, {update});
                emit(code, CompositeConstruct, {vectorType(Uint, 4), outputValue, packRgb9e5(input), zero, zero, zero});
                value = outputValue;
            } else {
                emit(code, CompositeExtract, {Uint, outputValue, input, 0});
                value = unpackRgb9e5(outputValue, one);
            }
            if (sampleCount > 1) emit(code, ImageWrite, {write, coord, value, 64, constant(sample)});
            else emit(code, ImageWrite, {write, coord, value});
            if (merge) {
                emit(code, Branch, {merge});
                emit(code, Label, {merge});
            }
        }
        emit(code, Branch, {done});
        emit(code, Label, {done});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void multisampleResolve(ResolveType format, Word mode)
    {
        output.groupSize = {8, 8, 1};
        baseTypes();
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        const Word component = format == ResolveType::Sint ? 4 : format == ResolveType::Uint ? 5 : 9;
        const Resource source{0, 0, 0, 0, 0, false, UINT32_MAX, component, 8};
        const bool pack = format == ResolveType::Depth24 || format == ResolveType::Rgb9e5;
        const Resource target{1, 0, 0, 0, 1, false, UINT32_MAX, pack ? 5u : component, 10};
        const Resource params{2, 0, 0, 0, 2, true};
        const auto parameter = [&](Word index) { return operation(Load, Uint, address(params, constant(index))); };
        const auto x = builtin(28, 0), y = builtin(28, 1), width = parameter(3), height = parameter(4);
        const auto inside = operation(LogicalAnd, Boolean, operation(ULess, Boolean, x, width), operation(ULess, Boolean, y, height));
        const auto body = id(), done = id();
        emit(code, SelectionMerge, {done, 0});
        emit(code, BranchConditional, {inside, body, done});
        emit(code, Label, {body});
        const auto image = imageDescriptor(source, ImageAccess::Read), coord = id();
        emit(code, CompositeConstruct, {Vector3, coord, operation(IAdd, Uint, x, parameter(0)),
                                        operation(IAdd, Uint, y, parameter(1)), parameter(2)});
        const auto type = source.sampleType(), vector = vectorType(type, 4);
        const bool average = mode == D3D12_RESOLVE_MODE_AVERAGE;
        const Word minimum = type == Float ? 79 : type == Uint ? 38 : 39;
        const Word maximum = type == Float ? 80 : type == Uint ? 41 : 42;
        if (!average || format == ResolveType::Srgb || format == ResolveType::Depth24) glsl = id();
        Word value = 0;
        for (Word i = 0; i < sampleCount; ++i) {
            const auto sample = id();
            emit(code, ImageFetch, {vector, sample, image, coord, 64, constant(i)});
            if (!i) value = sample;
            else if (average) value = operation(type == Float ? FAdd : IAdd, vector, value, sample);
            else {
                const auto result = id();
                emit(code, ExtInst, {vector, result, glsl, mode == D3D12_RESOLVE_MODE_MIN ? minimum : maximum, value, sample});
                value = result;
            }
        }
        if (average) {
            const auto n = type == Float ? floatConstant(float(sampleCount)) : constant(sampleCount, type);
            const auto divisor = id();
            emit(code, CompositeConstruct, {vector, divisor, n, n, n, n});
            value = operation(type == Float ? FDiv : type == Sint ? SDiv : UDiv, vector, value, divisor);
        }
        if (format == ResolveType::Srgb) {
            Word channels[4];
            for (Word i = 0; i < 4; ++i) {
                const auto linear = id();
                emit(code, CompositeExtract, {Float, linear, value, i});
                if (i == 3) { channels[i] = linear; continue; }
                channels[i] = srgbChannel(linear);
            }
            value = id();
            emit(code, CompositeConstruct, {vector, value, channels[0], channels[1], channels[2], channels[3]});
        } else if (pack) {
            Word result;
            if (format == ResolveType::Depth24) {
                const auto depth = id(), rounded = id();
                emit(code, CompositeExtract, {Float, depth, value, 0});
                emit(code, ExtInst, {Float, rounded, glsl, 2, operation(FMul, Float, depth, floatConstant(16777215.0f))});
                result = operation(ConvertFToU, Uint, rounded);
            } else result = packRgb9e5(value);
            value = id();
            emit(code, CompositeConstruct, {vectorType(Uint, 4), value, result, constant(0), constant(0), constant(0)});
        }
        const auto index = operation(IAdd, Uint, operation(IMul, Uint, y, width), x);
        emit(code, ImageWrite, {imageDescriptor(target, ImageAccess::Write), index, value});
        emit(code, Branch, {done});
        emit(code, Label, {done});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void atomicCopy32()
    {
        storageOffsets = true;
        output.groupSize = {1, 1, 1};
        baseTypes();
        emit(code, Function, {Void, Main, 0, Signature});
        emit(code, Label, {id()});
        const Resource source{0, 0, 0, 0, 0, false}, destination{1, 0, 0, 0, 1, false};
        const auto input = address(source, constant(0));
        const auto target = address(destination, constant(0));
        const auto device = constant(1), value = id();
        emit(code, AtomicLoad, {Uint, value, input, device, constant(0x42)});
        emit(code, AtomicStore, {target, device, constant(0x44), value});
        emit(code, Return, {});
        emit(code, FunctionEnd, {});
        finish();
    }

    void compile(bool maximalReconvergence, bool nullDescriptors, Word maxTexels, bool allowSampleReplay,
                 Text exportName = {}, Word kind = 0, const RootSignatureLayout *local = nullptr,
                 const WorkGraphNodeDefinition *node = nullptr)
    {
        graphNode = node;
        rayKind = node ? 0 : kind;
        localRoot = local;
        texelLimit = nullDescriptors ? maxTexels : 0;
        storageOffsets = true;
        compactArrays = nullDescriptors;
        Fields names, model, entries, entry, properties;
        const auto info = stageInfo();
        require(module.get("!dx.shaderModel", names) && names.size() == 1 &&
                module.get(names[0], model) && model.size() == 3 && model[0] == info.model);
        require(module.get("!dx.entryPoints", entries) && !entries.empty() && (kind || entries.size() == 1));
        if (kind) {
            Fields selected;
            std::string resourcesKey = "null";
            for (const auto &key : entries) {
                Fields candidate;
                require(module.get(key, candidate) && candidate.size() == 5);
                if (candidate[0] == "null") {
                    resourcesKey = candidate[3];
                    if (candidate[4] != "null") require(module.get(candidate[4], properties));
                    continue;
                }
                Text name = candidate[1];
                require(begins(name, "!\"") && name.size() >= 3 && name.back() == '"');
                name = name.substr(2, name.size() - 3);
                if (begins(name, "\\01")) name.remove_prefix(3);
                if (name != exportName) {
                    if (!begins(name, "?") || name.substr(1, name.find('@') - 1) != exportName) continue;
                }
                require(selected.empty());
                selected = std::move(candidate);
            }
            require(!selected.empty() && !(properties.size() & 1));
            entry = std::move(selected);
            if (entry[3] == "null") entry[3] = resourcesKey;
            Fields details;
            require(module.get(entry[4], details) && !(details.size() & 1));
            bool matched = false;
            for (std::size_t i = 0; i < details.size(); i += 2)
                if (integer(details[i]) == 8) matched = integer(details[i + 1]) == kind;
            require(matched);
            properties.insert(properties.end(), details.begin(), details.end());
        } else {
            require(module.get(entries.front(), entry) && entry.size() == 5 &&
                    (entry[4] == "null" || module.get(entry[4], properties)) && !(properties.size() & 1));
        }
        computeQuads = workgroupStage() && integer(model[1]) == 6 && integer(model[2]) >= 6;
        readResources(entry[3]);
        for (std::size_t i = 0; i < properties.size(); i += 2) {
            const auto tag = integer(properties[i]);
            if (tag == 0) {
                std::uint64_t flags;
                require(value64(properties[i + 1], flags));
                earlyFragmentTests = stage == ShaderStage::Fragment && (flags & 8) != 0;
                native16 = (flags & (1ull << 23)) != 0;
            }
            if (tag == 1 && stage == ShaderStage::Geometry) readGeometry(properties[i + 1]);
            if ((tag == 3 && stage == ShaderStage::Hull) || (tag == 2 && stage == ShaderStage::Domain))
                readTessellation(properties[i + 1]);
            if (tag == 11 || tag == 23) {
                require(computeQuads && (tag == 23) == (integer(model[2]) >= 8));
                Fields size;
                require(!output.minWaveSize && module.get(properties[i + 1], size) && size.size() == (tag == 11 ? 1u : 3u));
                const auto valid = [](Word n) { return n >= 4 && n <= 128 && !(n & (n - 1)); };
                const auto minimum = integer(size[0]);
                const auto maximum = tag == 23 ? integer(size[1]) : 0;
                const auto preferred = tag == 23 ? integer(size[2]) : 0;
                require(valid(minimum) && (!maximum || (valid(maximum) && maximum > minimum)) &&
                        (!preferred || (valid(preferred) && preferred >= minimum && preferred <= maximum)));
                output.minWaveSize = minimum;
                output.maxWaveSize = maximum ? maximum : minimum;
            }
            auto threads = properties[i + 1];
            if ((tag == 9 && stage == ShaderStage::Mesh) || (tag == 10 && stage == ShaderStage::Amplification)) {
                Fields details;
                require(module.get(threads, details) && details.size() == (tag == 9 ? 5u : 2u));
                threads = details.front();
                output.payloadBytes = integer(details.back());
                if (tag == 9) {
                    output.meshVertices = std::max(1u, integer(details[1]));
                    output.meshPrimitives = std::max(1u, integer(details[2]));
                    const Word topology = integer(details[3]);
                    require(topology == 1 || topology == 2);
                    output.rasterVertices = topology + 1;
                    outputMode = topology == 1 ? 5269 : 5298;
                }
            } else if (tag != 4) continue;
            Fields dimensions;
            require(module.get(threads, dimensions) && dimensions.size() == 3);
            for (Word n = 0; n < 3; ++n) output.groupSize[n] = integer(dimensions[n]);
        }
        if (graphNode && graphNode->wire.launch == 3 && !output.groupSize[0]) output.groupSize = {1, 1, 1};
        const auto &group = output.groupSize;
        require(!workgroupStage() || (group[0] && group[1] && group[2]));
        require((stage != ShaderStage::Geometry && stage != ShaderStage::Hull && stage != ShaderStage::Domain) || inputVertices);
        baseTypes();
        if (stage == ShaderStage::Mesh) require(outputMode && output.meshVertices <= 256 && output.meshPrimitives <= 256);
        output.replaySamples = allowSampleReplay && stage == ShaderStage::Fragment && needsSampleReplay(entry[2]);
        if (!rayKind && stage != ShaderStage::Compute && stage != ShaderStage::Amplification) readSignature(entry[2]);
        if (stage == ShaderStage::Mesh || stage == ShaderStage::Amplification) readPayload();
        readGlobals();
        if (streamOutput) readStreamOutput();
        emit(code, Function, {Void, Main, 0, Signature});
        if (stage == ShaderStage::Hull) {
            const auto control = id(), patch = id(), leader = id(), done = id();
            emit(code, Label, {id()});
            emit(code, FunctionCall, {Void, id(), control});
            emit(code, ControlBarrier, {constant(2), constant(2), constant(0)});
            const auto first = operation(IEqual, Boolean, builtin(8, 0), constant(0));
            emit(code, SelectionMerge, {done, 0});
            emit(code, BranchConditional, {first, leader, done});
            emit(code, Label, {leader});
            emit(code, FunctionCall, {Void, id(), patch});
            emit(code, Branch, {done});
            emit(code, Label, {done});
            emit(code, Return, {});
            emit(code, FunctionEnd, {});
            emit(code, Function, {Void, control, 0, Signature});
            if (entry[0] == "null") passthroughControlPoints(entry[2]);
            else function(entry[0]);
            emit(code, FunctionEnd, {});
            queryFunctions();
            values.clear();
            vectors.clear();
            handles.clear();
            patchPhase = true;
            emit(code, Function, {Void, patch, 0, Signature});
            function(patchFunction);
        } else {
            if (graphNode && graphNode->wire.launch != 1) {
                const auto body = id(), active = id(), done = id();
                emit(code, Label, {id()});
                const auto valid = operation(ULess, Boolean, nodeFirstRecord(), controlWord(2));
                emit(code, SelectionMerge, {done, 0});
                emit(code, BranchConditional, {valid, active, done});
                emit(code, Label, {active});
                emit(code, FunctionCall, {Void, id(), body});
                emit(code, Branch, {done});
                emit(code, Label, {done});
                emit(code, Return, {});
                emit(code, FunctionEnd, {});
                emit(code, Function, {Void, body, 0, Signature});
            }
            function(entry[0]);
        }
        emit(code, FunctionEnd, {});
        if (groupReserve) groupReservationFunction();
        queryFunctions();
        Word counterType = 0;
        for (const auto &entrySlot : descriptors) {
            const auto &slot = entrySlot.second;
            if (!slot.updateCounter) continue;
            if (!counterType) {
                counterType = id();
                emit(types, TypeFunction, {counterType, Uint, Uint, Uint, Boolean, Uint});
            }
            const auto element = id(), offset = id(), valid = id(), delta = id();
            emit(code, Function, {Uint, slot.updateCounter, 0, counterType});
            emit(code, FunctionParameter, {Uint, element});
            emit(code, FunctionParameter, {Uint, offset});
            emit(code, FunctionParameter, {Boolean, valid});
            emit(code, FunctionParameter, {Uint, delta});
            const auto start = id(), access = id(), loop = id(), retry = id(), success = id(), done = id();
            emit(code, Label, {start});
            emit(code, SelectionMerge, {done, 0});
            emit(code, BranchConditional, {valid, access, done});
            emit(code, Label, {access});
            const auto pointer = id(), initial = id(), expected = id(), previous = id();
            const auto device = constant(1), acquire = constant(0x42);
            emit(code, AccessChain, {scalarPointer, nonUniform(pointer), slot.variable, nonUniform(element), constant(0), offset});
            emit(code, AtomicLoad, {Uint, initial, pointer, device, acquire});
            emit(code, Branch, {loop});
            emit(code, Label, {loop});
            emit(code, Phi, {Uint, expected, initial, access, previous, retry});
            const auto nextValue = operation(IAdd, Uint, expected, delta);
            emit(code, AtomicCompareExchange, {Uint, previous, pointer, device, constant(0x48), acquire, nextValue, expected});
            const auto changed = operation(IEqual, Boolean, expected, previous);
            emit(code, LoopMerge, {success, retry, 0});
            emit(code, BranchConditional, {changed, success, retry});
            emit(code, Label, {retry});
            emit(code, Branch, {loop});
            emit(code, Label, {success});
            const auto value = id(), result = id();
            emit(code, Select, {Uint, value, operation(IEqual, Boolean, delta, constant(1)), previous, nextValue});
            emit(code, Branch, {done});
            emit(code, Label, {done});
            emit(code, Phi, {Uint, result, constant(0), start, value, success});
            emit(code, ReturnValue, {result});
            emit(code, FunctionEnd, {});
        }
        if (discardFunction) {
            if (derivatives || output.pixelInterlock) output.demoteToHelper = true;
            const auto signatureId = id(), condition = id(), discard = id(), done = id();
            emit(types, TypeFunction, {signatureId, Void, Boolean});
            emit(code, Function, {Void, discardFunction, 0, signatureId});
            emit(code, FunctionParameter, {Boolean, condition});
            emit(code, Label, {id()});
            emit(code, SelectionMerge, {done, 0});
            emit(code, BranchConditional, {condition, discard, done});
            emit(code, Label, {discard});
            if (output.demoteToHelper) {
                emit(code, DemoteToHelperInvocation, {});
                emit(code, Branch, {done});
            } else emit(code, Kill, {});
            emit(code, Label, {done});
            emit(code, Return, {});
            emit(code, FunctionEnd, {});
        }
        finish(maximalReconvergence && output.subgroupOperations);
    }

private:
    void finish(bool reconverge = false)
    {
        const auto info = stageInfo();
        const auto &group = output.groupSize;
        for (const auto &[variable, access] : imageAccess) {
            if (access & 1) output.untypedRead = true;
            else emit(decorations, Decorate, {variable, 25});
            if (access & 2) output.untypedWrite = true;
            else emit(decorations, Decorate, {variable, 24});
        }
        auto &words = output.words;
        const bool mesh = stage == ShaderStage::Mesh || stage == ShaderStage::Amplification || (producer && producer->meshVertices);
        const bool spirv15 = mesh || rayKind || output.rayQuery || output.outputLayer || output.outputViewportIndex || imageCapabilities.count(5301);
        words = {0x07230203, spirv15 ? 0x00010500u : 0x00010300u, 0, next, 0};
        emit(words, Capability, {1});
        if (output.rayQuery) emit(words, Capability, {4472});
        if (rayKind) emit(words, Capability, {4479});
        if (rayKind || output.rayQuery) emit(words, Capability, {4478});
        if (mesh) emit(words, Capability, {5283});
        if (output.float16) emit(words, Capability, {9});
        if (output.int16) emit(words, Capability, {22});
        if (output.storage16) emit(words, Capability, {4433});
        if (output.float64) emit(words, Capability, {10});
        if (output.int64) emit(words, Capability, {11});
        if (output.bufferInt64Atomics || output.sharedInt64Atomics || output.imageInt64Atomics) emit(words, Capability, {12});
        if (output.imageInt64Atomics) emit(words, Capability, {5016});
        if (output.gatherExtended) emit(words, Capability, {25});
        if (output.sparseResidency) emit(words, Capability, {41});
        if (output.clipDistances) emit(words, Capability, {32});
        if (output.cullDistances) emit(words, Capability, {33});
        if (output.sampleRateShading) emit(words, Capability, {35});
        if (output.minLod) emit(words, Capability, {42});
        if (output.geometryCapability) emit(words, Capability, {2});
        if (output.multiViewport) emit(words, Capability, {57});
        if (output.outputLayer) emit(words, Capability, {69});
        if (output.outputViewportIndex) emit(words, Capability, {70});
        if (output.patchInput) emit(words, Capability, {3});
        for (const auto capability : imageCapabilities) emit(words, Capability, {capability});
        if (derivatives) emit(words, Capability, {51});
        const bool quads = !(group[0] & 1) && !(group[1] & 1);
        if (output.computeDerivatives) {
            require(!(group[0] * group[1] * group[2] % 4));
            emit(words, Capability, {quads ? 5288u : 5350u});
        }
        if (output.quadControl) emit(words, Capability, {5087});
        if (output.interpolationFunction) emit(words, Capability, {52});
        if (output.barycentrics) emit(words, Capability, {5284});
        if (output.demoteToHelper) emit(words, Capability, {5379});
        if (output.stencilExport) emit(words, Capability, {5013});
        if (output.subgroupOperations & PartitionedSubgroup) emit(words, Capability, {5297});
        if (output.pixelInterlock) emit(words, Capability, {5378});
        if (output.drawParameters) emit(words, Capability, {4427});
        if (streamOutput) emit(words, Capability, {53});
        if (output.geometryStreamMask > 1) emit(words, Capability, {54});
        if (output.untypedRead) emit(words, Capability, {55});
        if (output.untypedWrite) emit(words, Capability, {56});
        for (Word bit = 0; bit < 8; ++bit)
            if (output.subgroupOperations & (1u << bit)) emit(words, Capability, {61 + bit});
        const auto extension = [&](Text name) {
            const auto length = static_cast<Word>(name.size() / 4 + 1);
            words.push_back(((length + 1) << 16) | Extension);
            const auto start = words.size();
            words.resize(start + length);
            std::memcpy(words.data() + start, name.data(), name.size());
        };
        if (output.subgroupOperations & PartitionedSubgroup) extension("SPV_NV_shader_subgroup_partitioned");
        if (mesh) extension("SPV_EXT_mesh_shader");
        if (output.rayQuery) extension("SPV_KHR_ray_query");
        if (rayKind) extension("SPV_KHR_ray_tracing");
        if (output.computeDerivatives) extension("SPV_KHR_compute_shader_derivatives");
        if (output.stencilExport) extension("SPV_EXT_shader_stencil_export");
        if (output.imageInt64Atomics) extension("SPV_EXT_shader_image_int64");
        if (output.pixelInterlock) extension("SPV_EXT_fragment_shader_interlock");
        if (output.quadControl) extension("SPV_KHR_quad_control");
        if (reconverge) extension("SPV_KHR_maximal_reconvergence");
        if (output.barycentrics) extension("SPV_KHR_fragment_shader_barycentric");
        if (output.demoteToHelper) extension("SPV_EXT_demote_to_helper_invocation");
        if (glsl) emit(words, ExtInstImport, {glsl, 0x4c534c47, 0x6474732e, 0x3035342e, 0});
        emit(words, MemoryModel, {0, 1});
        const auto entry = words.size();
        emit(words, EntryPoint, {info.execution, Main, 0x6e69616d, 0});
        for (std::size_t i = 0; i < globals.size(); i += globals[i] >> 16) {
            const auto storageClass = globals[i + 3];
            if (spirv15 || storageClass == 1 || storageClass == 3) words.push_back(globals[i + 2]);
        }
        require(words.size() - entry <= UINT16_MAX);
        words[entry] = (Word(words.size() - entry) << 16) | EntryPoint;
        if (output.quadControl && stage == ShaderStage::Fragment) {
            emit(words, ExecutionMode, {Main, 5089});
            emit(words, ExecutionMode, {Main, 5088});
        }
        if (reconverge) emit(words, ExecutionMode, {Main, 6023});
        if (stage == ShaderStage::Mesh) {
            emit(words, ExecutionMode, {Main, 26, output.meshVertices});
            emit(words, ExecutionMode, {Main, 5270, output.meshPrimitives});
            emit(words, ExecutionMode, {Main, outputMode});
        }
        if (workgroupStage()) emit(words, ExecutionMode, {Main, 17, group[0], group[1], group[2]});
        if (output.computeDerivatives) emit(words, ExecutionMode, {Main, quads ? 5289u : 5290u});
        if (stage == ShaderStage::Fragment) emit(words, ExecutionMode, {Main, 7});
        if (output.stencilExport) emit(words, ExecutionMode, {Main, 5027});
        if (output.pixelInterlock) emit(words, ExecutionMode, {Main, 5366});
        if (fragmentDepth) emit(words, ExecutionMode, {Main, 12});
        if (fragmentDepth == 18 || fragmentDepth == 19) emit(words, ExecutionMode, {Main, fragmentDepth == 18 ? 15u : 14u});
        if (earlyFragmentTests) emit(words, ExecutionMode, {Main, 9});
        if (streamOutput) emit(words, ExecutionMode, {Main, 11});
        if (stage == ShaderStage::Domain) emit(words, ExecutionMode, {Main, inputMode});
        if (stage == ShaderStage::Hull) {
            emit(words, ExecutionMode, {Main, 26, output.patchOutput});
            emit(words, ExecutionMode, {Main, spacing});
            emit(words, ExecutionMode, {Main, outputMode});
            if (output.tessellationPrimitive == D3D_PRIMITIVE_POINT) emit(words, ExecutionMode, {Main, 10});
        }
        if (stage == ShaderStage::Geometry) {
            emit(words, ExecutionMode, {Main, inputMode});
            emit(words, ExecutionMode, {Main, outputMode});
            emit(words, ExecutionMode, {Main, 26, output.geometryVertices});
            emit(words, ExecutionMode, {Main, 0, output.geometryInvocations});
        }
        for (auto &operand : output.bindingOperands) operand += words.size();
        for (const auto *section : {&decorations, &types, &globals, &code})
            words.insert(words.end(), section->begin(), section->end());
    }
};

}

bool shaderCompilerAvailable()
{
    return dxil::assemblerFactory<true>() != nullptr;
}

SpirvShader queryReductionShader()
{
    SpirvShader shader;
    RootSignatureLayout layout;
    layout.argumentBytes = 16;
    layout.arguments = {{D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0}, {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, 0, 16}};
    Compiler(dxil::ModuleText(""), ShaderStage::Compute, 0, layout, shader, nullptr).queryReduction();
    return shader;
}

SpirvShader transformWordsShader(WordTransform transform)
{
    SpirvShader shader;
    RootSignatureLayout layout;
    layout.argumentBytes = 8;
    layout.arguments = {{D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0}, {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, 0, 8}};
    Compiler(dxil::ModuleText(""), ShaderStage::Compute, 0, layout, shader, nullptr).transformWords(transform);
    return shader;
}

SpirvShader swizzleCopyShader()
{
    SpirvShader shader;
    RootSignatureLayout layout;
    layout.argumentBytes = 24;
    layout.arguments = {{D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0}, {D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0},
                        {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, 0, 24}};
    Compiler(dxil::ModuleText(""), ShaderStage::Compute, 0, layout, shader, nullptr).swizzleCopy();
    return shader;
}

SpirvShader feedbackResolveShader(bool encode, bool minMip, bool clear)
{
    SpirvShader shader;
    RootSignatureLayout layout;
    layout.argumentBytes = 13 * sizeof(Word);
    layout.arguments = {{D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0}, {D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0},
                        {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, 0, layout.argumentBytes}};
    Compiler(dxil::ModuleText(""), ShaderStage::Compute, 0, layout, shader, nullptr).feedbackResolve(encode, minMip, clear);
    return shader;
}

SpirvShader videoVertexShader()
{
    SpirvShader shader;
    RootSignatureLayout layout;
    Compiler(dxil::ModuleText(""), ShaderStage::Vertex, 0, layout, shader, nullptr).videoVertex();
    return shader;
}

SpirvShader videoRgbShader()
{
    SpirvShader shader;
    RootSignatureLayout layout;
    layout.argumentBytes = 16 * sizeof(Word);
    Compiler(dxil::ModuleText(""), ShaderStage::Fragment, 0, layout, shader, nullptr).videoRgb();
    return shader;
}

SpirvShader videoPackShader(Word format)
{
    SpirvShader shader;
    RootSignatureLayout layout;
    layout.argumentBytes = 8;
    layout.arguments = {{D3D12_ROOT_PARAMETER_TYPE_SRV, 0, 0}, {D3D12_ROOT_PARAMETER_TYPE_SRV, 0, 0},
                        {D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0}, {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, 0, 8}};
    Compiler(dxil::ModuleText(""), ShaderStage::Compute, 0, layout, shader, nullptr).videoPack(format);
    return shader;
}

SpirvShader rgb9e5TransferShader(Word shape, Word samples, bool store)
{
    SpirvShader shader;
    RootSignatureLayout layout;
    layout.arguments = {{D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0}, {D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0}};
    Compiler(dxil::ModuleText(""), ShaderStage::Compute, 0, layout, shader, nullptr, samples).rgb9e5Transfer(shape, store);
    return shader;
}

SpirvShader multisampleResolveShader(ResolveType type, Word samples, Word mode)
{
    SpirvShader shader;
    RootSignatureLayout layout;
    layout.argumentBytes = 20;
    layout.arguments = {{D3D12_ROOT_PARAMETER_TYPE_SRV, 0, 0}, {D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0},
                        {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, 0, 20}};
    Compiler(dxil::ModuleText(""), ShaderStage::Compute, 0, layout, shader, nullptr, samples).multisampleResolve(type, mode);
    return shader;
}

SpirvShader atomicCopy32Shader()
{
    SpirvShader shader;
    RootSignatureLayout layout;
    Compiler(dxil::ModuleText(""), ShaderStage::Compute, 0, layout, shader, nullptr).atomicCopy32();
    return shader;
}

static HRESULT translateModule(const std::vector<std::uint8_t> &bytecode, ShaderStage stage,
                               const RootSignatureLayout &root, SpirvShader &output, bool maximalReconvergence,
                               Word firstBinding, bool nullDescriptors, Word texelLimit, Text entry, Word kind,
                               const RootSignatureLayout *local, const StreamOutputWire *streamOutput = nullptr,
                               Word sampleCount = 1, bool dualSource = false, const SpirvShader *producer = nullptr,
                               bool allowSampleReplay = false, Word packedTargets = 0,
                               const WorkGraphNodeDefinition *node = nullptr)
{
    std::unique_ptr<IDxcBlobUtf8, dxil::ReleaseCom<IDxcBlobUtf8>> text;
    const auto status = dxil::disassemble<true>(bytecode, text);
    if (FAILED(status)) return status;
    try {
        const std::string_view source(text->GetStringPointer(), text->GetStringLength());
        std::string half;
        dxil::ModuleText doc(dxil::rewriteLegacyHalf(source, half) ? std::string_view(half) : source);
        SpirvShader translated;
        Compiler(doc, stage, firstBinding, root, translated, streamOutput, sampleCount, dualSource, producer, packedTargets)
            .compile(maximalReconvergence, nullDescriptors, texelLimit, allowSampleReplay, entry, kind, local, node);
        output = std::move(translated);
        return S_OK;
    } catch (const Unsupported &error) {
        TraceLoggingWrite(vulkanDiagnostics, "UnsupportedShader", TraceLoggingLevel(2),
            TraceLoggingUInt32(static_cast<UINT>(stage), "Stage"),
            TraceLoggingUInt64(bytecode.size(), "Bytes"), TraceLoggingUInt32(error.line, "Line"));
        return E_NOTIMPL;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}

namespace {

struct StageRecord {
    std::vector<std::uint8_t> data;
    std::size_t offset = sizeof(RuntimeShaderKey);

    template<bool reading, class T>
    bool transfer(T *ptr, std::size_t count)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        if constexpr (reading) {
            if (count > (data.size() - offset) / sizeof(T)) return false;
            if (count) std::memcpy(ptr, data.data() + offset, count * sizeof(T));
            offset += count * sizeof(T);
        } else {
            const auto first = reinterpret_cast<const std::uint8_t *>(ptr);
            if (count) data.insert(data.end(), first, first + count * sizeof(T));
        }
        return true;
    }

    template<bool reading, class T>
    bool scalar(T &value)
    {
        if constexpr (std::is_same_v<std::remove_cv_t<T>, bool>) {
            std::uint8_t bit = value;
            if (!transfer<reading>(&bit, 1) || bit > 1) return false;
            if constexpr (reading) value = bit != 0;
            return true;
        } else {
            return transfer<reading>(&value, 1);
        }
    }

    template<bool reading, class... T>
    bool fields(T &...values)
    {
        return (scalar<reading>(values) && ...);
    }

    template<bool reading, class T>
    bool sequence(T &values)
    {
        auto count = values.size();
        if (!scalar<reading>(count)) return false;
        if constexpr (reading) {
            if (count > (data.size() - offset) / sizeof(typename T::value_type)) return false;
            values.resize(count);
        }
        return transfer<reading>(values.data(), count);
    }

    template<bool reading, class Shader>
    bool stage(Shader &shader)
    {
        auto &[words, operands, groupSize, varyings, meshVertices, meshPrimitives, payloadBytes,
               meshVertexComponents, meshPrimitiveComponents, geometryInput, geometryVertices, geometryInvocations,
               geometryOutputComponents, geometryStreamMask, rasterVertices, clipDistances, cullDistances, patchInput,
               patchOutput, domain, primitive, storage, pushBytes, subgroupOperations, sharedMemoryBytes,
               geometryCapability, multiViewport, untypedRead, untypedWrite, outputLayer, outputViewportIndex,
               readsFragmentDepth, sampleRateShading, replaySamples, standardSamplePositions, interpolationFunction,
               gatherExtended, programmableOffset, minLod, drawParameters, int64, float64, subgroupExtendedTypes,
               bufferInt64Atomics, sharedInt64Atomics, imageInt64Atomics, barycentrics, int16, float16, storage16,
               stencilExport, pixelInterlock, demoteToHelper, computeDerivatives, quadControl, sparseResidency,
               rayQuery, minWaveSize, maxWaveSize] = shader;
        auto inputs = varyings.size(), bindings = storage.size();
        if (!fields<reading>(groupSize, meshVertices, meshPrimitives, payloadBytes, meshVertexComponents,
                meshPrimitiveComponents, geometryInput, geometryVertices, geometryInvocations, geometryOutputComponents,
                geometryStreamMask, rasterVertices, clipDistances, cullDistances, patchInput, patchOutput, domain,
                primitive, pushBytes, subgroupOperations, sharedMemoryBytes, geometryCapability, multiViewport,
                untypedRead, untypedWrite, outputLayer, outputViewportIndex, readsFragmentDepth, sampleRateShading,
                replaySamples, standardSamplePositions, interpolationFunction, gatherExtended, programmableOffset,
                minLod, drawParameters, int64, float64, subgroupExtendedTypes, bufferInt64Atomics, sharedInt64Atomics,
                imageInt64Atomics, barycentrics, int16, float16, storage16, stencilExport, pixelInterlock, demoteToHelper,
                computeDerivatives, quadControl, sparseResidency, rayQuery, minWaveSize, maxWaveSize, inputs, bindings) ||
            !sequence<reading>(words) || !sequence<reading>(operands)) return false;
        if constexpr (reading) {
            if (words.size() < 5 || words[0] != 0x07230203 || inputs > (data.size() - offset) / (sizeof(std::size_t) + 3 * sizeof(Word) + 1) ||
                bindings > (data.size() - offset) / (14 * sizeof(Word) + 8)) return false;
            for (auto operand : operands)
                if (operand >= words.size()) return false;
            varyings.resize(inputs);
            storage.resize(bindings);
        }
        for (auto &[semantic, index, location, component, perPrimitive] : varyings)
            if (!sequence<reading>(semantic) || !fields<reading>(index, location, component, perPrimitive)) return false;
        for (auto &[parameter, tableOffset, component, writable, kind, atomic, shape, comparison, count, counter,
                    offsetBinding, metadata, logicalCount, elementBytes, flags, gather, metadataRegister, sparseProbe,
                    local, localRange, launchOffset, writeOffset] : storage)
            if (!fields<reading>(parameter, tableOffset, component, writable, kind, atomic, shape, comparison, count,
                    counter, offsetBinding, metadata, logicalCount, elementBytes, flags, gather, metadataRegister,
                    sparseProbe, local, localRange, launchOffset, writeOffset) ||
                static_cast<Word>(kind) > static_cast<Word>(StorageBinding::Kind::AccelerationStructure) || !count) return false;
        return true;
    }

    static bool load(const RuntimeShaderKey &key, SpirvShader &shader)
    {
        StageRecord record;
        if (!ShaderDiskCache<true>::read(key, record.data, record.offset, ASB_GPU_RPC_DATA_CAP)) return false;
        RuntimeShaderKey digest{};
        if (!runtimeShaderDigest({{key.data(), key.size()},
                {record.data.data() + record.offset, record.data.size() - record.offset}}, digest) ||
            std::memcmp(record.data.data(), digest.data(), digest.size())) return false;
        SpirvShader cached;
        if (!record.stage<true>(cached) || record.offset != record.data.size()) return false;
        shader = std::move(cached);
        return true;
    }

    static void save(const RuntimeShaderKey &key, const SpirvShader &shader)
    {
        StageRecord record;
        record.data.reserve(sizeof(RuntimeShaderKey) + shader.words.size() * sizeof(Word) + 1024);
        record.data.resize(record.offset);
        if (!record.stage<false>(shader) || record.data.size() > ASB_GPU_RPC_DATA_CAP) return;
        RuntimeShaderKey digest{};
        if (!runtimeShaderDigest({{key.data(), key.size()},
                {record.data.data() + record.offset, record.data.size() - record.offset}}, digest)) return;
        std::memcpy(record.data.data(), digest.data(), digest.size());
        ShaderDiskCache<true>::write(key, record.data);
    }
};

struct GraphicsShaderCache {
    using Order = std::list<const std::string *>;
    struct Entry {
        std::shared_ptr<const SpirvShader> shader;
        std::size_t bytes;
        Order::iterator position;
    };
    std::mutex mutex;
    std::unordered_map<std::string, Entry> stages;
    std::size_t bytes = 0;
    Order order;
    const std::size_t budget = dxil::shaderCacheBudget();

    std::shared_ptr<const SpirvShader> find(const std::string &key)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = stages.find(key);
        if (it == stages.end()) return {};
        order.splice(order.end(), order, it->second.position);
        return it->second.shader;
    }

    void store(std::string key, const SpirvShader &shader)
    {
        if (!budget) return;
        const auto cost = [&](const SpirvShader &s) {
            auto size = sizeof(Entry) + sizeof(s) + sizeof(key) + sizeof(void *) * 3 + key.capacity() +
                s.words.capacity() * sizeof(Word) +
                s.storageParameters.capacity() * sizeof(StorageBinding) + s.bindingOperands.capacity() * sizeof(std::size_t) +
                s.varyings.capacity() * sizeof(SpirvShader::Varying);
            for (const auto &varying : s.varyings) size += varying.semantic.capacity();
            return size;
        };
        if (cost(shader) > budget) return;
        auto copy = std::make_shared<const SpirvShader>(shader);
        const auto size = cost(*copy);
        if (size > budget) return;
        std::lock_guard<std::mutex> lock(mutex);
        const auto [it, inserted] = stages.emplace(std::move(key), Entry{std::move(copy), size, {}});
        if (!inserted) return;
        try {
            it->second.position = order.insert(order.end(), &it->first);
        } catch (...) {
            stages.erase(it);
            throw;
        }
        bytes += size;
        while (bytes > budget) {
            const auto oldest = stages.find(*order.front());
            order.pop_front();
            bytes -= oldest->second.bytes;
            stages.erase(oldest);
        }
    }
};

}

HRESULT translateShader(const ShaderSource &shader, const RootSignatureLayout &root, SpirvShader &output,
                        bool maximalReconvergence, Word firstBinding,
                        const StreamOutputWire *streamOutput, Word sampleCount, bool dualSource, bool nullDescriptors,
                        Word texelLimit, const SpirvShader *producer, bool allowSampleReplay, Word packedTargets,
                        std::future<HRESULT> *pending)
{
    if (static_cast<Word>(shader.stage) >= std::size(stages) || shader.usesAtomic64) return E_NOTIMPL;
    const auto compile = [=, &shader, &root, &output] {
        return translateModule(shader.bytecode, shader.stage, root, output, maximalReconvergence, firstBinding,
                               nullDescriptors, texelLimit, {}, 0, nullptr, streamOutput, sampleCount, dualSource,
                               producer, allowSampleReplay, packedTargets);
    };
    if (shader.stage == ShaderStage::Compute) return compile();
    static GraphicsShaderCache cache;
    std::string key;
    try {
        key.reserve(shader.bytecode.size() + 256);
        const auto append = [&](const auto &v) { key.append(reinterpret_cast<const char *>(&v), sizeof(v)); };
        const auto sequence = [&](const auto &v) {
            append(v.size());
            if (!v.empty()) key.append(reinterpret_cast<const char *>(v.data()), v.size() * sizeof(*v.data()));
        };
        append(shader.stage);
        append(maximalReconvergence);
        append(firstBinding);
        append(sampleCount);
        append(dualSource);
        append(nullDescriptors);
        append(texelLimit);
        append(allowSampleReplay);
        append(packedTargets);
        append(root.header);
        append(root.argumentBytes);
        append(root.samplerCapacity);
        sequence(root.parameters);
        sequence(root.ranges);
        sequence(root.arguments);
        sequence(root.samplers);
        sequence(root.samplerFlags);
        append(streamOutput != nullptr);
        if (streamOutput) append(*streamOutput);
        append(producer != nullptr);
        if (producer) {
            append(producer->meshVertices);
            append(producer->varyings.size());
            for (const auto &v : producer->varyings) {
                sequence(v.semantic);
                append(v.index);
                append(v.location);
                append(v.component);
                append(v.primitive);
            }
        }
        sequence(shader.bytecode);
        if (auto cached = cache.find(key)) {
            output = *cached;
            return S_OK;
        }
    } catch (const std::bad_alloc &) {
        return compile();
    }
    static constexpr char build[] = ASB_SHADER_CACHE_IDENTITY;
    RuntimeShaderKey diskKey{};
    const bool persistent = runtimeShaderDigest({{build, sizeof(build) - 1}, {key.data(), key.size()}}, diskKey);
    if (persistent) {
        try {
            if (StageRecord::load(diskKey, output)) {
                try {
                    cache.store(std::move(key), output);
                } catch (const std::bad_alloc &) {}
                return S_OK;
            }
        } catch (const std::bad_alloc &) {}
    }
    const auto translate = [compile, &output, persistent, diskKey](std::string identity) {
        const auto status = compile();
        if (SUCCEEDED(status)) {
            try {
                cache.store(std::move(identity), output);
                if (persistent) StageRecord::save(diskKey, output);
            } catch (const std::bad_alloc &) {}
        }
        return status;
    };
    if (pending) {
        try {
            *pending = std::async(std::launch::async, translate, std::move(key));
            return S_OK;
        } catch (const std::system_error &) {
            return compile();
        } catch (const std::bad_alloc &) {
            return compile();
        }
    }
    return translate(std::move(key));
}

HRESULT translateNodeShader(const std::vector<std::uint8_t> &dxil, const std::string &entry,
                            const WorkGraphNodeDefinition &node, const RootSignatureLayout &root,
                            SpirvShader &output, bool maximalReconvergence, bool nullDescriptors, UINT texelLimit)
{
    if (entry.empty() || node.wire.launch < 1 || node.wire.launch > 3) return E_INVALIDARG;
    return translateModule(dxil, ShaderStage::Compute, root, output, maximalReconvergence, 0, nullDescriptors, texelLimit,
                           entry, state_object::nodeKind, nullptr, nullptr, 1, false, nullptr, false, 0, &node);
}

HRESULT translateRayShader(const std::vector<std::uint8_t> &dxil, const std::string &entry, UINT kind,
                           const RootSignatureLayout &global, const RootSignatureLayout *local, SpirvShader &output,
                           bool maximalReconvergence, UINT firstBinding, bool nullDescriptors, UINT texelLimit)
{
    if (entry.empty() || kind < state_object::rayGenerationKind || kind > state_object::callableKind) return E_INVALIDARG;
    return translateModule(dxil, RayStage, global, output, maximalReconvergence, firstBinding, nullDescriptors, texelLimit,
                           entry, kind, local);
}

}
