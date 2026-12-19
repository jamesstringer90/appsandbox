#pragma once

#include <windows.h>
#include <future>
#include <string>
#include "../transport/worker-pipeline.h"

namespace asb {

struct WorkGraphNodeDefinition;

struct StorageBinding {
    enum class Kind { Buffer, Image, Sampler, AccelerationStructure };
    std::uint32_t parameter, tableOffset;
    std::uint32_t component = 0;
    bool writable = false;
    Kind kind = Kind::Buffer;
    bool atomic = false;
    std::uint32_t shape = 0;
    bool comparison = false;
    std::uint32_t count = 1;
    bool counter = false;
    std::uint32_t offsetBinding = UINT32_MAX;
    bool metadata = false;
    std::uint32_t logicalCount = 0;
    std::uint32_t elementBytes = 4;
    std::uint32_t stage = 0;
    bool gatherComparison = false;
    std::uint32_t metadataRegister = UINT32_MAX;
    bool sparseProbe = false;
    bool local = false;
    std::uint32_t localRange = 1;
    std::uint32_t rayLaunchOffset = UINT32_MAX;
    std::uint32_t writeOffset = 0;
};

inline constexpr std::uint32_t StripCutBias = UINT32_MAX - UINT16_MAX;
inline constexpr std::uint32_t StripCutBiasSpecId = UINT32_MAX;
inline constexpr std::uint32_t TexelConversion = 1u << 31;
inline constexpr std::uint32_t DirectHeapParameter = UINT32_MAX - 1;
inline constexpr std::uint32_t GraphBackingParameter = UINT32_MAX - 2;
inline constexpr std::uint32_t GraphControlParameter = UINT32_MAX - 3;
inline constexpr std::uint32_t GraphCounterParameter = UINT32_MAX - 4;
inline constexpr std::uint32_t PartitionedSubgroup = 0x100;

struct SpirvShader {
    std::vector<std::uint32_t> words;
    std::vector<std::size_t> bindingOperands;
    std::array<std::uint32_t, 3> groupSize{};
    struct Varying {
        std::string semantic;
        std::uint32_t index, location, component;
        bool primitive;
    };
    std::vector<Varying> varyings;
    std::uint32_t meshVertices = 0, meshPrimitives = 0, payloadBytes = 0;
    std::uint32_t meshVertexComponents = 0, meshPrimitiveComponents = 0;
    std::uint32_t geometryInput = 0, geometryVertices = 0, geometryInvocations = 0, geometryOutputComponents = 0;
    std::uint32_t geometryStreamMask = 0, rasterVertices = 0;
    std::uint32_t clipDistances = 0, cullDistances = 0;
    std::uint32_t patchInput = 0, patchOutput = 0, tessellationDomain = 0, tessellationPrimitive = 0;
    std::vector<StorageBinding> storageParameters;
    std::uint32_t pushBytes = 0;
    std::uint32_t subgroupOperations = 0, sharedMemoryBytes = 0;
    bool geometryCapability = false, multiViewport = false, untypedRead = false, untypedWrite = false;
    bool outputLayer = false, outputViewportIndex = false;
    bool readsFragmentDepth = false;
    bool sampleRateShading = false, replaySamples = false, standardSamplePositions = false, interpolationFunction = false;
    bool gatherExtended = false, programmableOffset = false, minLod = false;
    bool drawParameters = false;
    bool int64 = false, float64 = false, subgroupExtendedTypes = false;
    bool bufferInt64Atomics = false, sharedInt64Atomics = false, imageInt64Atomics = false;
    bool barycentrics = false;
    bool int16 = false, float16 = false, storage16 = false;
    bool stencilExport = false;
    bool pixelInterlock = false;
    bool demoteToHelper = false, computeDerivatives = false, quadControl = false;
    bool sparseResidency = false;
    bool rayQuery = false;
    std::uint32_t minWaveSize = 0, maxWaveSize = UINT32_MAX;
};

bool shaderCompilerAvailable();
HRESULT translateNodeShader(const std::vector<std::uint8_t> &dxil, const std::string &entry,
                            const WorkGraphNodeDefinition &node, const RootSignatureLayout &root,
                            SpirvShader &output, bool maximalReconvergence, bool nullDescriptors, UINT texelLimit);
HRESULT translateRayShader(const std::vector<std::uint8_t> &dxil, const std::string &entry, UINT kind,
                           const RootSignatureLayout &global, const RootSignatureLayout *local, SpirvShader &output,
                           bool maximalReconvergence, UINT firstBinding, bool nullDescriptors, UINT texelLimit);
SpirvShader queryReductionShader();
enum class WordTransform { StripCut, Depth24, OpaqueBgrx, Pack24, Unpack24, Pack32, Unpack32, Count };
SpirvShader transformWordsShader(WordTransform transform);
SpirvShader swizzleCopyShader();
SpirvShader videoPackShader(std::uint32_t format);
SpirvShader videoVertexShader();
SpirvShader videoRgbShader();
SpirvShader atomicCopy32Shader();
enum class ResolveType { Float, Uint, Sint, Srgb, Depth24, Rgb9e5 };
SpirvShader rgb9e5TransferShader(std::uint32_t shape, std::uint32_t samples, bool store);
SpirvShader multisampleResolveShader(ResolveType type, std::uint32_t samples, std::uint32_t mode);
SpirvShader feedbackResolveShader(bool encode, bool minMip, bool clear);
HRESULT translateShader(const ShaderSource &shader, const RootSignatureLayout &root, SpirvShader &output,
                        bool maximalReconvergence,
                        std::uint32_t firstBinding = 0, const StreamOutputWire *streamOutput = nullptr,
                        std::uint32_t sampleCount = 1, bool dualSource = false, bool nullDescriptors = false,
                        std::uint32_t texelLimit = 0, const SpirvShader *producer = nullptr, bool allowSampleReplay = false,
                        std::uint32_t packedTargets = 0, std::future<HRESULT> *pending = nullptr);

}
